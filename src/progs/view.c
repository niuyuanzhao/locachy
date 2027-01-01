/*
 * view [PATH]: documents on the screen, as Okular shows them (PDF, XPS,
 * EPUB, MOBI, FictionBook, Markdown, text, HTML, OpenDocument text, CHM,
 * comic books, DjVu, PostScript, DVI, fax and images), and folders of
 * images as Gwenview browses them. Documents are read by view-render
 * (view-proto.h) as the user in a sandbox; this program owns the screen,
 * keys, pointer, clipboard and PDF UI (view-pdf-ui.inc). One request is
 * out at a time (visible pages, neighbours, sidebar thumbnails; stale work
 * is cancelled with SIGUSR1). Shortcuts and menus live in view_command_rows.
 * Per-document state (place, zoom, rotation, mode, bookmarks) is saved to
 * ~/.local/state/locachy/view as the user after a 1s idle debounce.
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
#include "save.h"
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
#define VIEW_QUERY_COUNT 65536
#define VIEW_SEARCH_CACHE (64u << 20)
#define WHOLE_MAX   (8u << 20)
#define TILE        1024
#define HISTORY     100   /* Okular's OKULAR_HISTORY_MAXSTEPS */
#define STATE_LINES 200   /* documents remembered */
#define EM_DEFAULT  11.0f /* MuPDF's FZ_DEFAULT_LAYOUT_EM, points */
#define EM_MIN      6.0f  /* and its viewer's limits */
#define EM_MAX      36.0f
#define STATE_FILE  ".local/state/locachy/view"

/* Okular's mouse modes (okular.kcfg MouseMode, Tools menu, Ctrl+1 to Ctrl+6;
 * pageview.cpp setupViewerActions and setupActions). */
enum { TOOL_BROWSE, TOOL_TEXT, TOOL_ZOOM, TOOL_AREA, TOOL_TABLE, TOOL_MAGNIFIER };
enum { FOCUS_DOC, FOCUS_SIDEBAR, FOCUS_FIND };
enum { TAB_CONTENTS, TAB_THUMBNAILS, TAB_BOOKMARKS, TAB_ANNOTATIONS, TAB_SIGNATURES, TAB_INFO };
enum { J_NONE, J_OPEN, J_AUTH, J_PAGE, J_RENDER, J_THUMB, J_LINKS, J_HITS, J_SELECT, J_OUTLINE,
       J_INFO, J_EXPORT, J_EMBEDDED, J_SAVE, J_LAYOUT, J_RESOLVE, J_TOPTEXT, J_REFIND, J_BBOX,
       J_PDF_STATUS, J_PDF_ANNOTS, J_PDF_FIELDS, J_PDF_SIGS, J_PDF_EDIT, J_PDF_WRITE, J_WORDS, J_MAGNIFY,
       J_MARK, J_FIND_MARK, J_SLIDE, J_GRID, J_META, J_COUNT };
enum { P_NONE, P_GOTO, P_PASSWORD, P_EXPORT, P_SAVE, P_OVERWRITE, P_BOOKMARK,
       P_PDF_TEXT, P_PDF_SAVE_AS, P_PDF_CONSENT, P_COLOR, P_IMAGE, P_COUNT };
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
       A_SIDEBAR, A_INFO_PANEL, A_WARN_TABS,
       A_FOLLOW_LINK, A_COPY_LINK, A_COPY_TEXT, A_NEXT_TAB, A_PREV_TAB, A_ANNOT_OPEN, A_ANNOT_COPY,
       A_ANNOT_DELETE, A_ANNOT_PROPERTIES, A_AREA_COPY, A_AREA_COPY_FLAT, A_AREA_SEARCH, A_AREA_IMAGE_COPY,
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

struct save_target { struct base_save file; char path[PATH_MAX]; };

struct job {
    struct save_target *target; /* owned by the question, the queue, or the in-flight request */
    int kind, page, tx, ty, seq, gen; /* seq: the magnifier place asked for */
    struct view_request req;
};

enum page_query { PG_NONE, PG_SIZE, PG_LINKS, PG_HITS, PG_BOUNDS, PG_ANNOTS, PG_FIELDS, PG_COUNT };
enum { QUERY_IDLE, QUERY_SENT, QUERY_READY, QUERY_FAILED };
struct page {
    unsigned char failed, deaths, text;
    unsigned char query[PG_COUNT]; /* 0 not asked, 1 asked, ready or failed */
    struct vl_crop bbox;
    float bbox_failed;        /* the display zoom whose raster could not be scanned (0: none) */
    uint64_t raster_blocked, raster_kinds;
    struct view_link *link;
    struct view_rect *hit;
    struct view_annot *annot;
    struct view_field *field;
    struct view_option *option;
    int nlink, nhit, nannot, nfield, noption;
};

static struct {
    int open, opening, gen, pages, full_w, full_h, noutline, with_password, size_next, nbpend, bpend_cap;
    int layout_failed, have_page_size;
    int held; /* taken up again in the renderer that kept it, its changes not told yet */
    struct stat st; /* the file as it was opened or saved last; another program's changes show */
    size_t reply_bytes, search_bytes; /* separate budgets for records and search results */
    unsigned flags;
    char path[PATH_MAX], format[64], title[256], password[VIEW_TEXT];
    struct page *page;
    float *pw, *ph, em, lw, lh; /* page sizes, and reflowed font size and page, points */
    struct vl_item *item;
    struct vl_crop *crop;
    struct view_outline *outline;
    char **bookmark, **bmark; /* per-page title and reflowed MuPDF bookmark (VIEW_MARK) */
    struct bpend { char *title, *mark; int page; } *bpend; /* bookmarks being placed (VIEW_FIND_MARK) */
} doc;

/* Kept across documents and runs, as Okular keeps its settings. */
static struct {
    int sidebar, invert, tool, facing; /* invert: Okular's ChangeColors, in render_mode */
    int side_width, trim_margins; /* logical pixels, and the persistent trim mode */
    int paged;
    int render_mode, bw_threshold, bw_contrast;
    uint32_t paper, recolor_fg, recolor_bg;
    int columns, rtl;         /* okular.kcfg ViewColumns (1 to 8), rtlReadingDirection */
    int warn_tabs;            /* Okular's ShowTabWarning: ask before several tabs are closed */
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
    int on, folder, sel, top, nname, nitem, info_page, info_asked, info_more;
    char dir[PATH_MAX], want[NAME_MAX + 1]; /* folder path; item to select once listed */
    char **name, *info;       /* each page's name (OPEN's list); Information panel VIEW_META */
    struct gal_item *item;    /* the folder's folders and archives, shown first */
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
static int ax, ay, aw, ah, side_cols, side_px, splitter_px, bar_w, scroll_w; /* scroll_w: bar_w, or 0 without a scrollbar */
static struct { struct ui_scrollbar_drag drag; int hover; } sb;
static struct {
    int on, page, bar, black, playing, press, press_link;
    double overlay_until, next_at;
} pres;                       /* the presentation */
static double scale = 1, z100 = 96.0 / 72.0; /* pixels a point at 100%: 96 dpi at the screen's scale */
static int col_margin, row_margin;
static uint32_t *scratch;
static int scratch_size;

/* The rendered pictures. */
struct pix {
    uint64_t used, recol_gen; /* used 0: empty slot; recol_gen: colour generation */
    int kind, page, rotate, tx, ty, w, h; /* kind 1: thumbnail; tx -1: whole page */
    float zoom;
    uint32_t *px, *recol_px;  /* decoded pixels and recoloured copy */
    size_t size, recol_size;
};
static struct pix *cache;
static int ncache;
static uint64_t cache_used_bytes, ticks, frame_start, color_gen = 1;
/* Changes to available raster memory or the visible area permit another attempt. */
static uint64_t raster_epoch = 1;
static struct color_sig {
    int valid, invert, render_mode, bw_threshold, bw_contrast;
    uint32_t recolor_fg, recolor_bg;
} color_sig;
/* Prefix sums of the sidebar thumbnails' vertical offsets (pages + 1 entries). */
static long long *thumb_y;
static int thumb_y_cap, thumb_y_valid, thumb_y_pages, thumb_y_rotate, thumb_y_w, thumb_y_ch;
static int *scaled_sx_lut, scaled_sx_cap;

static struct {
    int active, started, mode, pa, pb, pending, final;
    double xa, ya, xb, yb;
    int round, next, waiting, from, to, npart, nstaged, staged_cap;
    size_t staged_bytes;
    struct sel_part { int page; struct view_rect *rect; int nrect; char *text; size_t len; } *part, *staged;
} sel;

struct line { char text[VIEW_TEXT]; struct ui_edit edit; };
static void line_notice(int status, const char *msg, void *arg);
static struct ui_edit_spec prompt_edit;

static struct {
    int bar, gen, cur_page, cur_hit, dir, step_page, after, done, failed, incomplete;
    struct line in;           /* what is typed */
    double typed;             /* when (find as you type, 700 ms later) */
    char active[256];         /* what the hits are of */
} find = { .cur_page = -1 };
static const struct ui_edit_spec find_edit = {
    .flags = UI_EDIT_RANGE | UI_EDIT_PASTE | UI_EDIT_PRIMARY_PASTE | UI_EDIT_IME,
    .max_bytes = sizeof find.active - 1, .ime = ui_ime_line_callback, .notice = line_notice,
};

static struct {
    int kind;
    char question[600];
    struct line in;           /* the answer, typed as in the find bar */
    union {
        int then;             /* bookmark page or colour */
        struct job edit;      /* PDF text edit, ready except for the answer */
    };
} prompt;

enum save_event { SAVE_NAME, SAVE_YES, SAVE_NO, SAVE_WRITE, SAVE_REPLY, SAVE_CONSENT, SAVE_ASK };
static struct view_save {
    int kind;
    struct job job;
    char dir[PATH_MAX];
} save;
static struct job consent_job;
static int pdf_writes, pdf_unpublished, pdf_published;
static int save_step(struct view_save *s, enum save_event event, const struct view_reply *rep, int fd);
static void prompt_open(int kind, const char *question, const char *initial, const struct ui_edit_spec *spec);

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
    unsigned errors; /* told so far */
    int cursor;
    double changed;           /* when the place or a setting last changed (0: saved) */
} ui = { .cursor = -1 };

static void cursor_shape(int shape);

enum drag_mode { D_NONE, D_SCROLL, D_SPLIT, D_TRIM, D_MIDDLE, D_PAN, D_TEXT,
                 D_RECT, D_MAG, D_RIGHT, D_SELECT, D_DRAW, D_LINE, D_POLYGON, D_COUNT };
enum { DF_PDF = 1, DF_DRAW = 2, DF_PERSIST = 4 };
static const unsigned char drag_flags[D_COUNT] = {
    [D_SELECT] = DF_PDF, [D_DRAW] = DF_PDF | DF_DRAW,
    [D_LINE] = DF_PDF | DF_DRAW | DF_PERSIST, [D_POLYGON] = DF_PDF | DF_DRAW | DF_PERSIST,
};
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

struct pixel_rect { int x0, y0, x1, y1; };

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
    size_t bytes;
    char *text;               /* Area Selection's text */
} words;
static unsigned words_round;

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
enum { TOOL_MARKUP = 1, TOOL_POINTS = 2, TOOL_ANGLE = 4, TOOL_SQUARE = 8 };
static const struct tool {
    const char *name;
    int type;
    uint32_t rgb;
    float width;
    char alt;
    unsigned gesture;
    int click_half;
    const char *question;
} tools[T_COUNT] = {
    [T_HIGHLIGHT] = { N_("Highlighter"), VIEW_ANNOT_HIGHLIGHT, 0xFFFF00, 1, '1', TOOL_MARKUP, 0, NULL },
    [T_UNDERLINE] = { N_("Underline"), VIEW_ANNOT_UNDERLINE, 0xFF0000, 1, '2', TOOL_MARKUP, 0, NULL },
    [T_SQUIGGLE] = { N_("Squiggle"), VIEW_ANNOT_SQUIGGLY, 0xFF0000, 1, '3', TOOL_MARKUP, 0, NULL },
    [T_STRIKE] = { N_("Strike Out"), VIEW_ANNOT_STRIKE_OUT, 0xFF0000, 1, '4', TOOL_MARKUP, 0, NULL },
    [T_TYPEWRITER] = { N_("Typewriter"), VIEW_ANNOT_FREE_TEXT, 0x000000, 0, '5', 0, 0, N_("Typewriter text:") },
    [T_INLINE] = { N_("Inline Note"), VIEW_ANNOT_FREE_TEXT, 0x000000, 1, '6', 0, 0, N_("Inline Note text:") },
    [T_POPUP] = { N_("Popup Note"), VIEW_ANNOT_TEXT, 0xFFFF00, 1, '7', 0, 10, N_("Pop-up Note text:") },
    [T_INK] = { N_("Freehand Line"), VIEW_ANNOT_INK, 0x00FF00, 2, '8', TOOL_POINTS, 0, NULL },
    [T_LINE] = { N_("Straight Line"), VIEW_ANNOT_LINE, 0x000000, 2, 0, TOOL_POINTS | TOOL_ANGLE, 0, NULL },
    [T_RECT] = { N_("Rectangle"), VIEW_ANNOT_SQUARE, 0xFF0000, 3, '0', TOOL_SQUARE, 0, NULL },
    [T_ELLIPSE] = { N_("Ellipse"), VIEW_ANNOT_CIRCLE, 0x00FFFF, 3, 0, TOOL_SQUARE, 0, NULL },
    [T_POLYGON] = { N_("Polygon"), VIEW_ANNOT_POLYGON, 0x007EEE, 2, 0, TOOL_POINTS | TOOL_ANGLE, 0, NULL },
    [T_STAMP] = { N_("Stamp"), VIEW_ANNOT_STAMP, 0xFF0000, 1, 0, 0, 32, NULL },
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

enum { PDF_BAR_FORMS = 1, PDF_BAR_SIG = 2 };
enum { H_L = 1, H_R = 2, H_T = 4, H_B = 8 };
static const int handles[8] = { H_L | H_T, H_T, H_R | H_T, H_R, H_R | H_B, H_B, H_L | H_B, H_L };

static struct {
    int attached, nsig_fields, nsig, sigs; /* sigs: 0 not asked, 1 asked, 2 here */
    unsigned flags, closed_bars;  /* VIEW_PDF_* of its last answer; dismissed info bars */
    uint64_t revision;
    struct view_signature *sig;
    int toolbar, tool, keep;      /* annotation toolbar */
    char stamp[32];
    struct { uint32_t rgb; float width, opacity; } set[T_COUNT];
    int dpage, handle, npts; /* drag state on pages */
    double ax, ay, bx, by;        /* page points: where it began, where it is */
    struct view_rect orig, pending_rect;
    float pts[2 * VIEW_PDF_POINTS];
    int spage, sobject, sgen, pending; /* selected annotation and pending move */
    int forms, fpage, fobject, fgen; /* forms mode and focused field */
    int asel, atop, ssel, stop;   /* sidebar panels */
} pdf;

static int pdf_on(void) { return doc.open && pdf.attached; }
static int pdf_modified(void) { return doc.held || (pdf_on() && ((pdf.flags & VIEW_PDF_DIRTY) || pdf_unpublished)); }
/* The sidebar's panels: Okular's Annotations and Signatures row tables. */
struct arow { int page, index; }; /* index -1: the page's heading */
static struct arow *arows;
static int narows, arows_size;
#define SIG_LINES 4096
struct sline { int sig; char text[300]; };
static struct sline *slines;
static int nslines, slines_cap;

/* There is a Browse mode: a folder, a comic book, an image (its folder's); info_only: a picture's Information panel. */
static int gal_able(int info_only) { return (doc.open && (gal.name || (doc.flags & VIEW_IS_IMAGE))) || (!info_only && gal.folder); }

struct gallery_layout { int w, h, box_w, box_h, cols, count, max, first, last; };

/* A cell holds a 3:2 thumbnail and its name. place: -1 read only,
 * 0 clamp placement, 1 also reveal the selected item. */
static struct gallery_layout gallery_layout(int place)
{
    struct gallery_layout g = { .box_w = (int)lround(settings.thumbnail_size * scale), .count = (gal.nitem + (doc.open && gal.name ? (doc.pages < gal.nname ? doc.pages : gal.nname) : 0)) };
    g.box_h = g.box_w * 2 / 3;
    g.w = (g.box_w + 2 * col_margin + cw - 1) / cw * cw;
    g.h = (g.box_h + 2 * col_margin + ch - 1) / ch * ch + ch;
    g.cols = aw >= g.w ? aw / g.w : 1;
    int excess = (g.count + g.cols - 1) / g.cols * g.h - ah;
    g.max = excess > 0 ? (excess + g.h - 1) / g.h * g.h : 0;
    int top_y = gal.top;
    if (place >= 0) {
        gal.sel = base_clamp(gal.sel, 0, g.count > 0 ? g.count - 1 : 0);
        int y = gal.sel / g.cols * g.h;
        if (place && y < top_y) top_y = y;
        else if (place && y + g.h > top_y + ah) top_y = y + g.h - ah;
    }
    top_y = base_clamp(top_y / g.h * g.h, 0, g.max);
    if (place >= 0) gal.top = top_y;
    g.first = top_y / g.h * g.cols;
    g.last = ((top_y + ah + g.h - 1) / g.h + 1) * g.cols;
    if (g.last > g.count) g.last = g.count;
    return g;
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
    ui.errors += !!error;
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
    bar_w = (int)lround(12 * scale);
    if (bar_w < 8) bar_w = 8;
    scroll_w = (!pres.on && (doc.open || gal.on)) ? bar_w : 0;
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
    if (W > 0 && H > 0 && !base_grow(&scratch, &scratch_size, (uint64_t)W * H, sizeof *scratch))
        toast(1, "%s", _("Out of memory drawing the document."));
}

static int scratch_fits(int w, int h)
{
    return scratch && w > 0 && h > 0 && (uint64_t)w * h <= (unsigned)scratch_size;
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
        if (settings.trim_margins && doc.page[i].query[PG_BOUNDS] == QUERY_READY) b = vl_crop_box(doc.page[i].bbox, v.rotate, 1);
        else if (trim.selection && !trim.picking) b = vl_crop_box(trim.box, v.rotate, 0);
        doc.crop[i] = b;
    }
    if (vl_layout_crop(&p, doc.pages, doc.pw, doc.ph, doc.crop, doc.item, &doc.full_w, &doc.full_h) < 0) {
        if (!doc.layout_failed)
            toast(1, _("Cannot display the document layout: %s. Try a smaller zoom or turn off Continuous."), strerror(errno));
        doc.layout_failed = 1;
        for (int i = 0; i < doc.pages; i++) doc.item[i] = (struct vl_item){ .w = 1, .h = 1, .zoom = 1, .hidden = 1 };
    } else doc.layout_failed = 0;
    clamp_scroll();
}

/* A screen point and the page's point under it, to keep there. */
static struct pixel_rect viewport(void) { return (struct pixel_rect){ ax, ay, ax + aw, ay + ah }; }

static struct pixel_rect intersect(struct pixel_rect a, struct pixel_rect b)
{
    return (struct pixel_rect){ a.x0 > b.x0 ? a.x0 : b.x0, a.y0 > b.y0 ? a.y0 : b.y0,
        a.x1 < b.x1 ? a.x1 : b.x1, a.y1 < b.y1 ? a.y1 : b.y1 };
}

struct anchor { int page, X, Y; double px, py; };

static int page_point(int X, int Y, int page, double *px, double *py)
{
    if (!doc.open || doc.layout_failed) return -1;
    return vl_screen_to_page(&(struct vl_params){ .rotate = v.rotate }, doc.pages, doc.item, doc.pw, doc.ph, ax, ay, v.sx, v.sy, X, Y, page, px, py);
}

static int box_hit(double x, double y, double x0, double y0, double x1, double y1, double pad)
{
    return x >= fmin(x0, x1) - pad && x <= fmax(x0, x1) + pad &&
           y >= fmin(y0, y1) - pad && y <= fmax(y0, y1) + pad;
}

static void to_screen(int page, double x, double y, double *X, double *Y)
{
    vl_page_to_screen(&(struct vl_params){ .rotate = v.rotate }, &doc.item[page],
                      doc.pw[page], doc.ph[page], ax, ay, v.sx, v.sy, x, y, X, Y);
}

static double screen_coord(double x)
{
    return fmax(-VL_COORD_LIMIT, fmin(VL_COORD_LIMIT, x));
}

static struct pixel_rect screen_box(int page, double x0, double y0, double x1, double y1)
{
    double a, b, c, d;
    to_screen(page, x0, y0, &a, &b);
    to_screen(page, x1, y1, &c, &d);
    return (struct pixel_rect){ (int)floor(screen_coord(fmin(a, c))), (int)floor(screen_coord(fmin(b, d))),
        (int)ceil(screen_coord(fmax(a, c))), (int)ceil(screen_coord(fmax(b, d))) };
}

static struct anchor anchor_at(int X, int Y)
{
    struct anchor a = { -1, X, Y, 0, 0 };
    a.page = page_point(X, Y, PAGE_NEAREST, &a.px, &a.py);
    return a;
}

/* Laid out again (geo: the screen's geometry read again first), keeping anchor a in place. */
enum layout_flags { L_GEOMETRY = 1, L_REFLOW = 2, L_PERSIST = 4, L_TOP_LEFT = 8 };
static void changed(void);
static void reflow(int delta);

static void relayout_keep(const struct anchor *a, int flags)
{
    raster_epoch++;
    struct anchor middle;
    int implicit = !a && !(flags & L_TOP_LEFT);
    if (!a) { middle = anchor_at(ax + (implicit ? aw / 2 : 0), ay + (implicit ? ah / 2 : 0)); a = &middle; }
    if (flags & L_GEOMETRY) geometry();
    layout();
    if (a->page >= 0 && a->page < doc.pages) {
        double X, Y;
        to_screen(a->page, a->px, a->py, &X, &Y);
        v.sx += (int)round(screen_coord(X - a->X));
        v.sy += (int)round(screen_coord(Y - a->Y));
    }
    clamp_scroll();
    if (implicit) { ui.follow_thumbs = 1; changed(); }
    if (flags & L_REFLOW) {
        if (!implicit && !(flags & L_PERSIST)) ui.cursor = -1;
        reflow(0);
    }
    if (!implicit && (flags & L_PERSIST)) changed();
    else if (flags & L_GEOMETRY) ui.dirty = 1;
}

/* The page at the middle of the area: Okular's current page; of facing
 * pages, the row's first. */
static int current_page(void)
{
    if (!doc.open) return 0;
    if (settings.paged) return base_clamp(v.current, 0, doc.pages - 1);
    int i = vl_item_at(doc.pages, doc.item, v.sx + aw / 2, v.sy + ah / 2, 1);
    struct vl_grid g = vl_grid(params(), doc.pages);
    return i < 0 ? 0 : vl_grid_step(g, vl_grid_step(g, i, 0), doc.pages);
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

/* A page point at the viewport's top-left. Negative y shows the page
 * centred with Okular's 10-pixel top margin. */
static struct pos pos_point(int page, double x, double y)
{
    page = base_clamp(page, 0, doc.pages - 1);
    if (settings.paged && doc.open && (v.current != page || doc.item[page].hidden)) { v.current = page; layout(); }
    const struct vl_item *it = &doc.item[page];
    if (!isfinite(y) || y < 0) return (struct pos){ page, (it->w / 2 - aw / 2) / (double)it->w, -10 * scale / it->h };
    double ix, iy;
    vl_point(VL_TO_ITEM, v.rotate, doc.pw[page], doc.ph[page], it->zoom, isfinite(x) && x > 0 ? x : 0, y, &ix, &iy);
    return (struct pos){ page, (ix - it->ox) / it->w, (iy - it->oy) / it->h };
}

static void cancel_render(int preempt);
enum { NAV_SLIDE = 2, NAV_LEAVE_SLIDES, NAV_RESTORE };
#define PRES_ADVANCE 5 /* okular_core.kcfg SlidesAdvanceTime */
static void tab_keep(int index, int restore);

enum drag_reset { DR_SCROLL = 1, DR_SELECT = 2, DR_DRAW = 4, DR_TEXT = 8, DR_TABLE = 16, DR_WORDS = 32, DR_TOOLS = 64, DR_AREA_TOOL = 128 };
static int drag_cancel(unsigned reset);
static void copy_clip(int mode, const char *text);
static int utf8_count(const char *s);
static void words_done(int is_table);
static void magnify(const struct pointer_event *e);

/* The place, the zoom or a setting changed: draw, drop work no longer wanted, save in a while. */
static void changed(void) { raster_epoch++; ui.dirty = 1; ui.changed = base_monotonic(); cancel_render(0); }

/* Okular's history (Document::setViewport): the current entry follows the
 * place; going to another page adds an entry after it, dropping those
 * forward of it. */
static void nav_go(int step, struct pos to)
{
    if (step == NAV_LEAVE_SLIDES) {
        pres.on = 0;
        if (prompt.kind) prompt_open(P_NONE, NULL, NULL, NULL);
        screen_fill_px(0, 0, W, H, BG);
        screen_fill(0, 0, ncols, nrows, BG); /* its top bar's row too */
        if (doc.open) nav_go(0, pos_point(pres.page, 0, -1));
        relayout_keep(NULL, L_GEOMETRY | L_REFLOW | L_TOP_LEFT);
        return;
    }
    if (!doc.open) return;
    if (step == NAV_SLIDE) {
        int page = base_clamp(to.page, 0, doc.pages - 1);
        if (page != pres.page) {
            pres.page = page; raster_epoch++;
            if (pres.playing) pres.next_at = base_monotonic() + PRES_ADVANCE;
            cancel_render(0);
        }
        pres.overlay_until = base_monotonic() + 2.5; /* the overlay again, also at either end */
        ui.dirty = 1;
        return;
    }
    if (step == NAV_RESTORE) goto position;
    if (hist.n == 0) hist.n = 1;
    hist.at[hist.i] = pos_now();
    if (step) {
        if (hist.i + step < 0 || hist.i + step >= hist.n) return;
        to = hist.at[hist.i += step];
    } else {
        if (hist.at[hist.i].page != to.page) {
            hist.n = hist.i + 1;
            if (hist.n == HISTORY) { memmove(hist.at, hist.at + 1, sizeof hist.at[0] * (HISTORY - 1)); hist.n--; }
            hist.i = hist.n++;
        }
        hist.at[hist.i] = to;
    }
position:;
    int page = base_clamp(to.page, 0, doc.pages - 1);
    if (settings.paged) { v.current = page; layout(); }
    const struct vl_item *it = &doc.item[page];
    v.sx = (int)fmax(0, fmin(doc.full_w - (double)aw, it->x + round(to.nx * it->w)));
    v.sy = (int)fmax(0, fmin(doc.full_h - (double)ah, it->y + round(to.ny * it->h)));
    if (step == NAV_RESTORE) return;
    ui.follow_thumbs = 1;
    changed();
}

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
    if (bytes) raster_epoch++;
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
    if (need > CACHE_LIMIT) return -1;
    if (cache_used_bytes <= CACHE_LIMIT - need) return 0;
    uint64_t originals = cache_used_bytes;
    for (int i = 0; i < ncache; i++) if (cache[i].recol_px) {
        originals -= cache[i].recol_size;
        if (apply) pix_drop(i, 1);
    }
    if (originals <= CACHE_LIMIT - need) return 0;
    struct vl_lru *e = calloc((size_t)ncache + 1, sizeof *e);
    int *out = calloc((size_t)ncache + 1, sizeof *out);
    int n = -1;
    if (e && out) {
        for (int i = 0; i < ncache; i++) e[i] = (struct vl_lru){ cache[i].size, cache[i].used };
        n = vl_evict(e, ncache, CACHE_LIMIT, need, keep, out);
        for (int k = 0; apply && k < n; k++) pix_drop(out[k], 0);
    }
    free(e); free(out);
    return n < 0 ? -1 : 0;
}

enum { RENDER_STOP, RENDER_START, RENDER_RESTART };
/* The renderer a document is opened in: a new one, whichever runs, or the one that kept it open. */
enum renderer_use { RENDERER_FRESH, RENDERER_ANY, RENDERER_HELD };
static void renderer_read(void);
static void pdf_lost(void);
static int tab_held(int index);

static void release_target(struct job *j)
{
    if (!j->target) return;
    base_save_close(&j->target->file);
    free(j->target);
    j->target = NULL;
}

static void clear_queue(void)
{
    while (nqueue) release_target(&queue[--nqueue]);
}

/* Queue a job, first or after the others: 0 if it is queued. */
static int push_job(const struct job *j, int first)
{
    if (nqueue == 4096) { toast(1, "%s", _("The document renderer has too many requests waiting; try again in a moment.")); return -1; }
    if (!base_grow(&queue, &qcap, nqueue + 1, sizeof *queue)) {
        toast(1, "%s", _("Out of memory queuing request to the document renderer.")); return -1;
    }
    if (first) { memmove(queue + 1, queue, sizeof queue[0] * (size_t)nqueue); queue[0] = *j; }
    else queue[nqueue] = *j;
    nqueue++;
    cancel_render(1);
    return 0;
}

static const struct { uint8_t op, query; } job_types[J_COUNT] = {
    [J_OPEN] = { .op = VIEW_OPEN }, [J_SELECT] = { .op = VIEW_SELECT }, [J_HITS] = { VIEW_SEARCH, PG_HITS },
    [J_PAGE] = { VIEW_PAGE, PG_SIZE }, [J_LINKS] = { VIEW_LINKS, PG_LINKS }, [J_BBOX] = { VIEW_BBOX, PG_BOUNDS },
    [J_PDF_SIGS] = { .op = VIEW_PDF_SIGNATURES }, [J_META] = { .op = VIEW_META }, [J_FIND_MARK] = { .op = VIEW_FIND_MARK },
    [J_OUTLINE] = { .op = VIEW_OUTLINE }, [J_TOPTEXT] = { .op = VIEW_SELECT }, [J_AUTH] = { .op = VIEW_AUTH },
    [J_REFIND] = { .op = VIEW_SEARCH }, [J_LAYOUT] = { .op = VIEW_LAYOUT }, [J_EXPORT] = { .op = VIEW_EXPORT },
    [J_SAVE] = { .op = VIEW_SAVE }, [J_NONE] = { .op = 0 }, [J_PDF_WRITE] = { .op = VIEW_PDF_WRITE },
    [J_RESOLVE] = { .op = VIEW_RESOLVE }, [J_MARK] = { .op = VIEW_MARK }, [J_MAGNIFY] = { .op = VIEW_RENDER },
    [J_WORDS] = { .op = VIEW_WORDS }, [J_PDF_STATUS] = { .op = VIEW_PDF_STATUS }, [J_RENDER] = { .op = VIEW_RENDER },
    [J_THUMB] = { .op = VIEW_RENDER }, [J_GRID] = { .op = VIEW_RENDER }, [J_SLIDE] = { .op = VIEW_RENDER },
    [J_PDF_FIELDS] = { VIEW_PDF_FIELDS, PG_FIELDS }, [J_PDF_ANNOTS] = { VIEW_PDF_ANNOTS, PG_ANNOTS }, [J_INFO] = { .op = VIEW_INFO },
    [J_EMBEDDED] = { .op = VIEW_EMBEDDED }, [J_PDF_EDIT] = { .op = 0 },
};

/* A request for the renderer (page < 0: document-level). */
static struct job job_at(int kind, int page)
{
    struct job j = { .kind = kind, .gen = doc.gen, .page = page, .req = { .op = job_types[kind].op, .page = page >= 0 ? page : 0 } };
    if (job_types[kind].query) doc.page[page].query[job_types[kind].query] = QUERY_SENT;
    if (kind == J_OPEN) {
        base_copy_z(j.req.text, sizeof j.req.text, doc.path);
        j.req.ax = doc.lw; j.req.ay = doc.lh; j.req.bx = doc.em;
        if (!doc.held) {
            int entered = base_user_enter();
            if (entered < 0 || stat(doc.path, &doc.st) < 0) doc.st = (struct stat){ 0 };
            if (entered >= 0) base_user_leave(entered, 0);
        }
        j.req.mode = settings.sort | (settings.sort_desc ? VIEW_SORT_DESCENDING : 0) | (gal.folder ? VIEW_GALLERY : 0) |
                     (doc.held ? VIEW_HELD : 0);
    } else if (kind == J_BBOX) j.req.zoom = (float)doc.item[page].zoom;
    else if (kind == J_PDF_SIGS) pdf.sigs = 1;
    else if (kind == J_META) gal.info_asked = 1;
    else if (j.req.op == VIEW_RENDER) {
        j.req.rotate = v.rotate;
        if (settings.invert && settings.render_mode == CM_PAPER) j.req.paper = VIEW_PAPER | settings.paper;
    }
    else if (kind == J_AUTH) {
        base_copy_z(j.req.text, sizeof j.req.text, doc.password);
        doc.opening = 1;
    }
    else if (kind == J_HITS || kind == J_REFIND) {
        if (kind == J_HITS) j.tx = find.gen;
        base_copy_z(j.req.text, sizeof j.req.text, kind == J_HITS ? find.active : font.needle);
    }
    return j;
}

static void renderer_end(int *fd, pid_t *pid)
{
    if (*fd >= 0) close(*fd);
    if (*pid > 0) { kill(*pid, SIGKILL); waitpid(*pid, NULL, 0); }
    *fd = -1; *pid = -1;
}

/* view-render has gone (ended, or said something it should not): start it
 * again and open the document where it was. Twice on the same page, and
 * that page is not drawn again; three times in a row with no answer at
 * all, and the document is closed. */
static void renderer_ctl(int event)
{
    int was = fly.busy ? fly.job.kind : J_NONE, page = fly.job.page;
    if (event != RENDER_START) {
        renderer_end(&sock, &render_pid);
        fly.busy = 0;
        release_target(&fly.job);
        clear_queue();
        release_target(&consent_job);
        consent_job.kind = 0;
        pdf_writes = pdf_published = 0;
    }
    if (event == RENDER_STOP) return;
    if (event == RENDER_RESTART) {
        if (was == J_RENDER && page >= 0 && page < doc.pages && doc.gen == fly.job.gen &&
            ++doc.page[page].deaths >= 2) {
            doc.page[page].failed = 1;
        }
        if (save.kind && save.job.kind == J_PDF_WRITE) {
            prompt_open(P_NONE, NULL, NULL, NULL);
            release_target(&save.job);
            save.kind = 0;
        }
        sel.pending = sel.pending || sel.round; /* a round cut short is asked again */
        sel.waiting = sel.round = gal.info_asked = font.busy = mag.asked = 0;
        if (words.pending) drag_cancel(DR_WORDS); /* collected words stay, for a table on screen */
        find.dir = 0;
        /* Deaths count against it when they come within ten seconds of each other. */
        if (base_monotonic() - last_death > 10) restarts = 0;
        last_death = base_monotonic();
        int over = ++restarts > 3, lost = pdf_modified();
        toast(1, "%s", over ? _("The document renderer keeps stopping; the document is closed.") :
                              _("The document renderer stopped; it was started again."));
        /* Known from now on: nothing is left to save, and no save may say it was. */
        if (lost) pdf_lost();
        doc.held = pdf_unpublished = 0; pdf.flags &= ~(unsigned)VIEW_PDF_DIRTY;
        if (over) { doc.open = doc.opening = 0; return; }
    }
    if ((render_pid = view_spawn(&sock)) < 0) {
        sock = -1;
        /* TRANSLATORS: %s is the system error message (strerror). */
        toast(1, _("Cannot start the document renderer: %s."), strerror(errno));
    }
    if (event == RENDER_RESTART && sock >= 0 && (doc.open || doc.opening)) {
        doc.opening = 1;
        struct job j = job_at(J_OPEN, -1);
        j.tx = 1;
        push_job(&j, 1); /* a password given is given again (opened) */
    }
}

/* The sidebar's thumbnails: each page's picture there. */
enum { RASTER_PAGE, RASTER_THUMB, RASTER_SLIDE };
static const struct { int enabled, cache; } raster_jobs[J_COUNT] = {
    [J_RENDER] = { 1, RASTER_PAGE }, [J_THUMB] = { 1, RASTER_THUMB },
    [J_GRID] = { 1, RASTER_THUMB }, [J_SLIDE] = { 1, RASTER_SLIDE },
};
struct preview { int kind, w, h, current; };

static struct vl_item preview_layout(struct preview *p, int page)
{
    if (!p->w) switch (p->kind) {
    case J_SLIDE: p->w = W; p->h = H - screen_window_top(); break;
    case J_THUMB: p->w = side_cols * cw - 3 * cw > 8 ? side_cols * cw - 3 * cw : 8; break;
    case J_GRID: {
        struct gallery_layout g = gallery_layout(-1);
        /* Browse never enlarges a small image and requests the document crop. */
        p->w = g.box_w; p->h = g.box_h;
        break;
    }
    default: break;
    }
    if (page < 0 || page >= doc.pages) return (struct vl_item){0};
    if (p->kind == J_RENDER) return doc.item[page];
    int turned = v.rotate == 90 || v.rotate == 270;
    float pw = doc.pw[page] > 0 ? doc.pw[page] : 1, ph = doc.ph[page] > 0 ? doc.ph[page] : 1;
    float rw = turned ? ph : pw, rh = turned ? pw : ph;
    double z = fmin(p->w / (double)rw, VL_RASTER_EDGE / fmax(rw, rh));
    if (p->kind != J_THUMB) z = fmin(z, fmax(0, p->h) / rh);
    int grid = p->kind == J_GRID;
    if (grid) z = fmin(z, z100);
    if (p->kind == J_SLIDE) {
        float f = (float)z;
        int w = (int)(rw * f + .5f), h = (int)(rh * f + .5f);
        return (struct vl_item){ .x = (p->w - w) / 2, .y = H - p->h + (p->h - h) / 2, .w = w, .h = h, .zoom = f };
    }
    int w = (int)(rw * z + .5), h = (int)(rh * z + .5);
    return (struct vl_item){ .w = grid && w < 1 ? 1 : w, .h = grid && h < 1 ? 1 : h, .zoom = z };
}

/* A thumbnail's entry: the picture, its number under it, a gap. */
/* Prefix offsets are only rebuilt when page sizes or thumbnail geometry change. */
static long long thumb_off(int i)
{
    struct preview p = { .kind = J_THUMB };
    preview_layout(&p, -1);
    if (!thumb_y_valid || thumb_y_pages != doc.pages || thumb_y_rotate != v.rotate || thumb_y_w != p.w || thumb_y_ch != ch) {
        if (!base_grow(&thumb_y, &thumb_y_cap, (size_t)doc.pages + 1, sizeof *thumb_y)) {
            thumb_y_valid = 0;
            return 0;
        }
        thumb_y[0] = 0;
        for (int k = 0; k < doc.pages; k++) thumb_y[k + 1] = thumb_y[k] + preview_layout(&p, k).h + ch + ch / 2;
        thumb_y_pages = doc.pages; thumb_y_rotate = v.rotate; thumb_y_w = p.w; thumb_y_ch = ch; thumb_y_valid = 1;
    }
    return thumb_y[i];
}

/* Intersect a pixel interval with the variable-height thumbnail rows. */
struct thumb_range { int first, last; long long y; };

static struct thumb_range thumb_range(int overscan)
{
    int rows = nrows - 3 - !!(find.bar || prompt.kind);
    long long top_y = ui.thumb_top, end = top_y + (long long)(rows + overscan) * ch;
    (void)thumb_off(0);
    if (!thumb_y_valid || end <= top_y) return (struct thumb_range){0};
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
enum { PRIO_MAX = 64 };
static int compute_prio(int out[PRIO_MAX], int *visible)
{
    *visible = 0;
    return doc.open ? vl_priority(doc.pages, doc.item, vl_grid(params(), doc.pages).cols,
                                  v.sx, v.sy, aw, ah, out, PRIO_MAX, visible) : 0;
}

static int whole(int i) { return (uint64_t)doc.item[i].w * (uint64_t)doc.item[i].h <= WHOLE_MAX; }

/* Build a render/preview job for page (whole or nearest missing tile): 1 if needed. */
static int preview_job(struct job *j, struct preview *p, int page)
{
    const struct page *pg = &doc.page[page];
    if (pg->query[PG_SIZE] != QUERY_READY || pg->failed ||
        (pg->raster_blocked == raster_epoch && (pg->raster_kinds & (UINT64_C(1) << p->kind)))) return 0;
    struct vl_item it = preview_layout(p, page);
    float z = (float)it.zoom;
    int tx = -1, ty = -1;
    if (p->kind == J_RENDER && !whole(page)) {
        struct pixel_rect area = intersect((struct pixel_rect){0, 0, it.w, it.h},
            (struct pixel_rect){v.sx - it.x, v.sy - it.y, v.sx + aw - it.x, v.sy + ah - it.y});
        if (!p->current || area.x0 >= area.x1 || area.y0 >= area.y1) return 0;
        int best = -1;
        int mx = v.sx + aw / 2 - it.x, my = v.sy + ah / 2 - it.y;
        for (int r = area.y0 / TILE; r <= (area.y1 - 1) / TILE; r++)
            for (int c = area.x0 / TILE; c <= (area.x1 - 1) / TILE; c++) {
                if (pix_find(0, page, v.rotate, z, c, r) >= 0) continue;
                int d = abs(c * TILE + TILE / 2 - mx) + abs(r * TILE + TILE / 2 - my);
                if (best < 0 || d < best) { best = d; tx = c; ty = r; }
            }
        if (best < 0) return 0;
    } else if (pix_find(raster_jobs[p->kind].cache, page, v.rotate, z, -1, -1) >= 0 ||
               (!p->current && pix_room((uint64_t)it.w * (uint64_t)it.h * sizeof(uint32_t), frame_start, 0) < 0))
        return 0;
    *j = job_at(p->kind, page);
    j->req.zoom = z; j->tx = tx; j->ty = ty;
    if (p->kind == J_RENDER || p->kind == J_GRID) {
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
        if (j->req.rotate != v.rotate) return 0;
        if (j->kind == J_GRID) {
            if (!gal.on || !gal.name) return 0;
            struct gallery_layout g = gallery_layout(-1);
            if (gal.nitem + j->page < g.first || gal.nitem + j->page >= g.last) return 0;
        } else if (j->kind == J_SLIDE) { if (!pres.on || abs(j->page - pres.page) > 1) return 0; }
        else {
            if (!(side_cols > 0 && doc.open && ui.tab == TAB_THUMBNAILS)) return 0;
            struct thumb_range r = thumb_range(3);
            if (j->page < r.first || j->page >= r.last) return 0;
        }
        struct preview p = { .kind = j->kind, .current = 0 };
        return (float)preview_layout(&p, j->page).zoom == j->req.zoom;
    }
    if (j->kind != J_RENDER) return 1;
    if (!doc.open || j->page < 0 || j->page >= doc.pages || j->req.rotate != v.rotate ||
        (float)doc.item[j->page].zoom != j->req.zoom) return 0;
    int prio[PRIO_MAX], nvis, nprio = compute_prio(prio, &nvis), k = 0;
    while (k < nprio && prio[k] != j->page) k++;
    if (k == nprio) return 0;
    const struct vl_item *it = &doc.item[j->page];
    if (j->req.x != it->ox + (j->tx >= 0 ? j->tx * TILE : 0) || j->req.y != it->oy + (j->ty >= 0 ? j->ty * TILE : 0)) return 0;
    if (j->tx < 0) return j->req.w == it->w && j->req.h == it->h;
    int x = it->x + j->tx * TILE, y = it->y + j->ty * TILE;
    struct pixel_rect area = intersect((struct pixel_rect){x, y, x + TILE, y + TILE},
        (struct pixel_rect){v.sx, v.sy, v.sx + aw, v.sy + ah});
    area = intersect(area, (struct pixel_rect){it->x, it->y, it->x + it->w, it->y + it->h});
    return area.x0 < area.x1 && area.y0 < area.y1;
}

static void cancel_render(int preempt)
{
    if (!fly.busy || fly.cancelled || render_pid <= 0) return;
    int kind = fly.job.kind;
    if (!raster_jobs[kind].enabled && (kind != J_HITS || preempt)) return;
    if (preempt || !still_wanted(&fly.job)) { kill(render_pid, SIGUSR1); fly.cancelled = 1; }
}

/* Reset a selection buffer, or dispose of it when its owner closes. */
static void sel_free(struct sel_part *p, int n, int retire)
{
    for (int k = 0; k < n; k++) { free(p[k].rect); free(p[k].text); }
    if (retire) free(p);
}

/* Selection, focused search, and background work follow the explicit queue. */
static void schedule(void)
{
    if (sock < 0 || fly.busy) return;
    if (consent_job.kind) {
        /* A second PDF write cannot replace the job waiting for consent. */
        if (consent_job.target && !prompt.kind) save_step(&save, SAVE_ASK, NULL, -1);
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
            sel_free(sel.staged, sel.nstaged, 0);
            sel.nstaged = 0; sel.staged_bytes = 0;
        }
        int k = sel.next, first = sel.pa <= sel.pb;
        j = job_at(J_SELECT, k); j.req.mode = sel.mode;
        j.req.ax = sel.from == sel.to ? (float)sel.xa : k == sel.from ? (float)(first ? sel.xa : sel.xb) : 0;
        j.req.ay = sel.from == sel.to ? (float)sel.ya : k == sel.from ? (float)(first ? sel.ya : sel.yb) : 0;
        j.req.bx = sel.from == sel.to ? (float)sel.xb : k == sel.to ? (float)(first ? sel.xb : sel.xa) : doc.pw[k];
        j.req.by = sel.from == sel.to ? (float)sel.yb : k == sel.to ? (float)(first ? sel.yb : sel.ya) : doc.ph[k];
        sel.waiting = 1;
        goto send;
    }
    if (find.dir && find.step_page >= 0 && find.step_page < doc.pages && !doc.page[find.step_page].query[PG_HITS]) {
        j = job_at(J_HITS, find.step_page); goto send;
    }
    /* Ranges are visited in order. Slides and sidebar thumbnails interleave
     * sizes and pictures; the gallery and page view ask sizes first. */
    enum { PREVIEW = -1, PDF_VISIBLE = -2, PDF_ALL = -3, THUMBNAILS = -4 };
    struct phase { int task, from, to, kind, current; const int *order; };
    const int slides[] = { pres.page, pres.page + 1, pres.page - 1 };
    if (gal.on && !pres.on && !gal.name) return;
    struct gallery_layout g = gal.on && !pres.on ? gallery_layout(-1) : (struct gallery_layout){0};
    int from = base_clamp(g.first - gal.nitem, 0, doc.pages), to = g.last - gal.nitem;
    int prio[PRIO_MAX], nvis = 0, nprio = 0;
    if (!pres.on && !gal.on) nprio = compute_prio(prio, &nvis);
    int hits = VIEW_SEARCH_CACHE / (VIEW_QUERY_COUNT * sizeof(struct view_rect));
    int pdf_work = pdf_on();
    const struct phase plan[] = {
        { J_PAGE, 0, nprio, J_NONE, 0, prio },
        { J_BBOX, 0, settings.trim_margins ? nvis : 0, J_NONE, 0, prio },
        { PREVIEW, 0, nvis, J_RENDER, 1, prio }, { J_LINKS, 0, nvis, J_NONE, 0, prio },
        { PDF_VISIBLE, 0, pdf_work ? nvis : 0, J_NONE, 0, prio }, { PDF_ALL, 0, pdf_work ? doc.pages : 0, J_NONE, 0, NULL },
        { J_HITS, 0, find.active[0] ? (nvis < hits ? nvis : hits) : 0, J_NONE, 0, prio },
        { PREVIEW, nvis, nprio, J_RENDER, 0, prio }, { THUMBNAILS, 0, 0, J_THUMB, 0, NULL },
    }, gallery[] = {
        { J_PAGE, from, to, J_NONE, 0, NULL }, { PREVIEW, from, to, J_GRID, 0, NULL },
    }, slides_plan[] = { { PREVIEW, 0, 3, J_SLIDE, 1, slides } };
    const struct phase *steps = pres.on ? slides_plan : gal.on ? gallery : plan;
    size_t n = pres.on ? sizeof slides_plan / sizeof *slides_plan : gal.on ? sizeof gallery / sizeof *gallery : sizeof plan / sizeof *plan;
    for (size_t t = 0; t < n; t++) {
        struct phase step = steps[t];
        if (step.task == THUMBNAILS) {
            if (side_cols <= 0 || ui.tab != TAB_THUMBNAILS) continue;
            struct thumb_range r = thumb_range(3);
            step.task = PREVIEW; step.from = r.first; step.to = r.last;
        }
        if (step.task == PDF_VISIBLE && pdf_work && pdf.nsig_fields && !pdf.sigs) { j = job_at(J_PDF_SIGS, -1); goto send; }
        struct preview p = { .kind = step.kind };
        for (int k = step.from; k < step.to; k++) {
            int i = step.order ? step.order[k] : k;
            if (i < 0 || i >= doc.pages) continue;
            const struct page *pg = &doc.page[i];
            int job = J_NONE;
            switch (step.task) {
            case PREVIEW:
                if (step.kind == J_SLIDE || step.kind == J_THUMB) {
                    if (pg->query[PG_SIZE] < QUERY_READY) { if (!pg->query[PG_SIZE]) job = J_PAGE; break; }
                }
                p.current = step.current && (step.kind != J_SLIDE || k == 0);
                if (preview_job(&j, &p, i)) goto send;
                if (step.kind == J_SLIDE && p.current && !pg->query[PG_LINKS]) job = J_LINKS;
                break;
            case PDF_VISIBLE: case PDF_ALL: {
                int visible = step.task == PDF_VISIBLE;
                int fields = (visible ? !!(pdf.flags & VIEW_PDF_HAS_FORMS) : pdf.forms) && !pg->query[PG_FIELDS];
                int annots = (visible || (side_cols && ui.tab == TAB_ANNOTATIONS)) && !pg->query[PG_ANNOTS];
                if (visible && annots) job = J_PDF_ANNOTS;
                else if (fields) job = J_PDF_FIELDS;
                else if (annots) job = J_PDF_ANNOTS;
                break;
            }
            default:
                if (!pg->query[job_types[step.task].query] &&
                    (step.task != J_LINKS || pg->query[PG_SIZE] >= QUERY_READY) &&
                    (step.task != J_BBOX || (pg->query[PG_SIZE] >= QUERY_READY && pg->bbox_failed != (float)doc.item[i].zoom))) job = step.task;
                break;
            }
            if (job != J_NONE) { j = job_at(job, i); goto send; }
        }
    }
    if (pres.on || gal.on) return;
    if (side_cols && ui.tab == TAB_INFO && gal_able(1) && !gal.info_asked && gal.info_page != current_page()) {
        j = job_at(J_META, current_page()); goto send;
    }
    for (; doc.size_next < doc.pages; doc.size_next++)
        if (!doc.page[doc.size_next].query[PG_SIZE]) { j = job_at(J_PAGE, doc.size_next++); goto send; }
    return;
send:
    fly.busy = 1; fly.cancelled = 0; fly.job = j;
    int fd = (j.kind == J_SAVE || j.kind == J_PDF_WRITE) && j.target ? j.target->file.fd : -1;
    if (j.kind == J_PDF_WRITE && pdf_published) fly.job.req.mode |= VIEW_PDF_PREVIOUS_PUBLISHED;
    if (view_send(sock, &fly.job.req, fd) < 0) renderer_ctl(RENDER_RESTART);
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
    int fd = base_user_open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK, 0);
    ssize_t n = fd >= 0 ? base_read_regular_fd(fd, data, cap) : -1;
    base_close(fd);
    if (n < 0 && errno != ENOENT) say("view: cannot read state as the desktop user: %s", strerror(errno));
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
    { "warn_tabs", SET_FLAG, 0, 0, &settings.warn_tabs },
};

static void bookmarks_place(void);

/* Settings and the document's saved place (s != NULL; at startup, also recent),
 * or this document's bookmarks (s == NULL). */
static void state_load(const char *path, struct saved *s, int load_recent)
{
    if (s) {
        memset(s, 0, sizeof *s);
        s->zoom = 1;
        s->mode = VL_FIT_WIDTH;
    } else {
        for (int k = 0; k < doc.nbpend; k++) { free(doc.bpend[k].title); free(doc.bpend[k].mark); }
        free(doc.bpend); doc.bpend = NULL; doc.nbpend = doc.bpend_cap = 0;
    }
    char *data = state_read();
    struct state_record r;
    const char *at = data;
    int type;
    while ((type = state_record_next(&at, &r, path))) {
        if (!s) {
            if (type != STATE_BOOKMARK || !r.matches) continue;
            int p = atoi(r.line + 9);
            const char *tab = r.path - 1;
            size_t payload = (size_t)(tab - r.line);
            const char *hex = memmem(r.line, payload, " title=", 7);
            if (!hex) continue;
            hex += 7;
            const char *mark = memmem(hex, (size_t)(tab - hex), " mark=", 6);
            size_t digits = (size_t)((mark ? mark : tab) - hex);
            char *encoded = strndup(hex, digits), *title = calloc(digits / 2 + 1, 1);
            int valid = encoded && title && base_hex_decode(encoded, (uint8_t *)title, digits / 2) == 0;
            free(encoded);
            if (!valid) { free(title); continue; }
            char *m = mark ? strndup(mark + 6, (size_t)(tab - mark - 6)) : NULL;
            if (p >= 0 && p < doc.pages && doc.bookmark[p]) { free(doc.bookmark[p]); free(doc.bmark[p]); doc.bookmark[p] = doc.bmark[p] = NULL; }
            if (base_grow(&doc.bpend, &doc.bpend_cap, doc.nbpend + 1, sizeof *doc.bpend))
                doc.bpend[doc.nbpend++] = (struct bpend){ title, m, p };
            else { free(title); free(m); }
            continue;
        }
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
    if (!s) bookmarks_place();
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
            size_t len = strlen(title);
            char *hex = len <= (SIZE_MAX - 1) / 2 ? malloc(2 * len + 1) : NULL;
            if (!hex) { fclose(f); free(text); return -1; }
            base_hex_encode((const uint8_t *)title, len, hex);
            fprintf(f, "bookmark=%d title=", i < doc.pages ? i : doc.bpend[i - doc.pages].page);
            fputs(hex, f); free(hex);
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
    int entered = base_user_enter();
    int failed = entered < 0 || base_path_parent(path, dir, sizeof dir) < 0 || base_mkdir_p(dir, 0700) < 0 ||
                 conf_transaction_mode(path, 0600, state_transform, NULL) < 0;
    if (entered >= 0) base_user_leave(entered, 0);
    if (failed) say("view: cannot write %s: %s", path, strerror(errno));
}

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
            struct job j = job_at(J_FIND_MARK, -1);
            base_copy_z(j.req.text, sizeof j.req.text, b->mark);
            j.tx = k;
            push_job(&j, 0);
        } else if (b->page >= 0 && b->page < doc.pages && !doc.bookmark[b->page]) {
            doc.bookmark[b->page] = b->title; doc.bmark[b->page] = b->mark;
            b->title = b->mark = NULL;
        }
    }
}

/* Release the previous page generation before opening or reflowing. */
#define VIEW_META_MAX (1u << 20)
static int reset_pages(int pages)
{
    drag_set(D_NONE, 0);
    drag_cancel(DR_TEXT | DR_TOOLS | DR_SELECT | DR_AREA_TOOL);
    sel.waiting = mag.asked = pdf.sobject = pdf.pending = pdf.fobject = 0;
    mag.page = pres.press_link = -1;
    pres.press = 0;
    pres.page = pages > 0 ? base_clamp(pres.page, 0, pages - 1) : 0;
    doc.reply_bytes = doc.search_bytes = 0; doc.layout_failed = doc.have_page_size = 0;
    free(doc.outline); doc.outline = NULL; doc.noutline = 0;
    free(pdf.sig); pdf.sig = NULL; pdf.nsig = pdf.sigs = nslines = 0;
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
    if (pages > VIEW_MAX_PAGES) return -1;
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



static int drag_cancel(unsigned reset)
{
    if ((reset & DR_SCROLL) && ptr.drag == D_SCROLL) drag_set(ptr.saved_drag, 0);
    enum drag_mode active = ptr.drag == D_SCROLL ? ptr.saved_drag : ptr.drag;
    int pdf_drag = ((reset & DR_DRAW) && (drag_flags[active] & DF_DRAW)) || ((reset & DR_SELECT) && (drag_flags[active] & DF_PDF));
    if (reset & (DR_SELECT | DR_DRAW)) {
        if (pdf_drag) {
            if (ptr.drag == D_SCROLL) ptr.saved_drag = D_NONE;
            else drag_set(D_NONE, 0);
        }
        if (pdf_drag || (reset & DR_SELECT)) pdf.npts = 0;
    }
    if (reset & DR_TEXT) {
        sel_free(sel.part, sel.npart, 1); sel_free(sel.staged, sel.nstaged, 1);
        int waiting = sel.waiting;
        if (active == D_TEXT) drag_set(D_NONE, 0);
        memset(&sel, 0, sizeof sel);
        sel.waiting = waiting; /* its answer is still to come */
        ui.dirty = 1;
    }
    if (reset & DR_AREA_TOOL) {
        if (rsel.prev_tool >= 0) settings.tool = rsel.prev_tool;
        rsel.prev_tool = -1;
    }
    if (reset & DR_TOOLS) {
        if (active == D_RECT || active == D_MAG) drag_set(D_NONE, 0);
        rsel.prev_tool = -1;
        reset |= DR_WORDS | DR_TABLE;
    }
    if (reset & DR_WORDS) {
        words_round++;
        for (int k = 0; k < words.n; k++) free(words.w[k].text);
        free(words.w); free(words.text); memset(&words, 0, sizeof words);
    }
    if (reset & DR_TABLE) {
        if (table.on) ui.dirty = 1;
        memset(&table, 0, sizeof table);
    }
    return pdf_drag;
}

static void find_reset(int page)
{
    if (page >= 0) {
        struct page *p = &doc.page[page];
        doc.search_bytes -= (size_t)p->nhit * sizeof *p->hit;
        free(p->hit); p->hit = NULL; p->nhit = 0; p->query[PG_HITS] = 0;
        return;
    }
    find.gen++; find.active[0] = '\0'; find.cur_page = find.cur_hit = -1; find.dir = find.failed = find.incomplete = 0;
    for (int i = 0; i < doc.pages; i++) find_reset(i);
    cancel_render(0);
    ui.dirty = 1;
}

static void list_close(void)
{
    for (int i = 0; i < list.rows.count; i++) free(list.row[i].label);
    free(list.row);
    memset(&list, 0, sizeof list);
    ui.dirty = 1;
}

static void layout_reset(int opening, const struct pos *previous, int page)
{
    clear_queue();
    doc.gen++; doc.open = 1;
    if (opening) state_load(doc.path, NULL, 0);
    if (doc.flags & VIEW_HAS_OUTLINE) { struct job j = job_at(J_OUTLINE, -1); push_job(&j, 0); }
    if (opening) geometry(); else bookmarks_place();
    layout();
    if (previous) nav_go(NAV_RESTORE, *previous);
    else if (!opening || saved.found) {
        struct pos p = pos_point(opening ? saved.page : page, 0, -1);
        if (opening) p.ny = saved.ny;
        nav_go(NAV_RESTORE, p);
    } else v.sx = v.sy = 0;
    hist.n = 1; hist.i = 0; hist.at[0] = pos_now();
}

static void close_document(void)
{
    pdf.nsig_fields = pdf.attached = 0;
    pdf.flags = 0; pdf.revision = 0;
    pdf.forms = pdf.closed_bars = pdf.asel = pdf.atop = pdf.ssel = pdf.stop = 0;
    ui.bm_page = ui.bm_top = save.kind = consent_job.kind = pdf_writes = pdf_unpublished = pdf_published = 0;
    release_target(&save.job); release_target(&consent_job); clear_queue();
    pres.on = pres.playing = 0;
    memset(&trim, 0, sizeof trim);
    /* The toolbar and its tool stay, as Okular's, for the next document. */
    for (int i = 0; i < gal.nname; i++) free(gal.name[i]);
    free(gal.name); gal.name = NULL; gal.nname = 0;
    for (int i = 0; i < gal.nitem; i++) free(gal.item[i].name);
    free(gal.item); gal.item = NULL; gal.nitem = 0;
    free(gal.info); gal.info = NULL;
    gal.info_page = -1; gal.info_asked = gal.info_more = gal.on = gal.folder = 0;
    reset_pages(0);
    for (int k = 0; k < doc.nbpend; k++) { free(doc.bpend[k].title); free(doc.bpend[k].mark); }
    free(doc.bpend); doc.bpend = NULL; doc.nbpend = doc.bpend_cap = 0;
    doc.open = doc.opening = doc.held = 0; doc.gen++;
    font.busy = 0;
    find_reset(-1); list_close(); pix_flush();
    hist.n = hist.i = 0; v.sx = v.sy = v.current = 0;
    sb.hover = 0;
    ui.toc_sel = ui.toc_top = ui.thumb_sel = ui.thumb_top = 0;
    if (ui.focus != FOCUS_FIND) ui.focus = FOCUS_DOC;
}

static void gal_list(const char *dir);

static void open_document(const char *path, enum renderer_use use, int browse)
{
    if (use == RENDERER_FRESH) renderer_ctl(RENDER_STOP);
    char real[PATH_MAX];
    if (doc.open) state_save();
    close_document();
    if (!tabs.n) { tabs.path[0] = strdup(path); tabs.n = tabs.path[0] ? 1 : 0; tabs.current = 0; }
    struct stat st;
    int entered = base_user_enter();
    if (entered < 0) { toast(1, _("Could not open %.200s. Reason: %.200s"), basename(path), strerror(errno)); return; }
    int ok = use != RENDERER_HELD && realpath(path, real) != NULL; /* a kept one: its own file, whatever has its name now */
    int folder = ok && stat(real, &st) == 0 && S_ISDIR(st.st_mode);
    base_user_leave(entered, 0);
    gal.folder = folder;
    gal.on = browse < 0 ? 0 : folder || browse;
    gal.want[0] = '\0';
    gal.sel = gal.top = 0;
    geometry();
    if (!ok) {
        if (path[0] == '/') {
            base_copy_z(real, sizeof real, path);
        } else {
            char cwd[PATH_MAX];
            if (!getcwd(cwd, sizeof cwd) || base_path_join(real, sizeof real, cwd, path) < 0) {
                toast(1, _("Could not open %.200s. Reason: %.200s"), basename(path), strerror(errno));
                return;
            }
        }
    }
    base_copy_z(doc.path, sizeof doc.path, real);
    if (folder) gal_list(real);
    doc.format[0] = doc.title[0] = '\0';
    doc.with_password = 0;
    memset(doc.password, 0, sizeof doc.password);
    state_load(doc.path, &saved, 0);
    doc.em = saved.found && saved.em >= EM_MIN && saved.em <= EM_MAX ? (float)saved.em : EM_DEFAULT;
    int open_aw = W - ax - bar_w; /* the area once it is open */
    doc.lw = (float)(((open_aw > 1 ? open_aw : 1) - col_margin) / z100);
    doc.lh = (float)((ah - row_margin) / z100);
    doc.held = use == RENDERER_HELD;
    struct job j = job_at(J_OPEN, -1);
    if (sock < 0) renderer_ctl(RENDER_START);
    if (sock >= 0) {
        doc.opening = 1;
        push_job(&j, 1);
    }
    ui.dirty = 1;
}

/* The tab in front is this file's now. */
static void tab_rename(const char *path)
{
    char *name = tabs.n && tabs.current < tabs.n ? strdup(path) : NULL;
    if (name) { free(tabs.path[tabs.current]); tabs.path[tabs.current] = name; }
}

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
    /* A changed document stays open in its own renderer (pid > 0) until its
     * tab is in front again; answer: what that renderer may still be sending. */
    int sock, unpublished, published;
    struct stat st;
    pid_t pid;
    struct view_request answer;
};

/* Text after the validated record prefix. */
static const char *reply_text(const struct view_reply *rep, const void *data)
{
    return data ? (const char *)data + (size_t)rep->count * sizeof(struct view_rect) : NULL;
}

/* Frame and coordinate limits are enforced here, before an answer reaches UI state. */
#define VIEW_QUERY_TEXT (4u << 20)
#define VIEW_QUERY_CACHE (64u << 20)
#define VIEW_EXPORT_LIMIT (1ull << 30)
/* ends: past each text field of a record kept after its answer (none: not kept), where its copy is terminated. */
#define TEXT_END(type, field) (offsetof(struct type, field) + sizeof ((struct type *)0)->field)
struct reply_records {
    unsigned limit, stride, trailer_limit, trailer_stride;
    size_t ends[7];
    size_t page_count;
};
static const struct reply_records reply_records[] = {
    [VIEW_BBOX] = { 1, sizeof(struct view_rect), 0, 0, {0}, 0 },
    [VIEW_SEARCH] = { VIEW_QUERY_COUNT, sizeof(struct view_rect), 0, 0, {0}, 0 },
    [VIEW_SELECT] = { VIEW_QUERY_COUNT, sizeof(struct view_rect), VIEW_QUERY_TEXT, 1, {0}, 0 },
    [VIEW_WORDS] = { VIEW_QUERY_COUNT, sizeof(struct view_rect), VIEW_QUERY_TEXT, 1, {0}, 0 },
    [VIEW_LINKS] = { VIEW_QUERY_COUNT, sizeof(struct view_link), 0, 0, { TEXT_END(view_link, uri) }, offsetof(struct page, nlink) },
    [VIEW_OUTLINE] = { VIEW_QUERY_COUNT, sizeof(struct view_outline), 0, 0, { TEXT_END(view_outline, title) }, 0 },
    [VIEW_PDF_ANNOTS] = { VIEW_PDF_ITEMS, sizeof(struct view_annot), 0, 0,
        { TEXT_END(view_annot, subtype), TEXT_END(view_annot, icon), TEXT_END(view_annot, author), TEXT_END(view_annot, contents) }, offsetof(struct page, nannot) },
    [VIEW_PDF_FIELDS] = { VIEW_PDF_ITEMS, sizeof(struct view_field), VIEW_PDF_OPTIONS, sizeof(struct view_option),
        { TEXT_END(view_field, name), TEXT_END(view_field, on_value), TEXT_END(view_field, value) }, offsetof(struct page, nfield) },
    [VIEW_PDF_SIGNATURES] = { VIEW_PDF_ITEMS, sizeof(struct view_signature), 0, 0,
        { TEXT_END(view_signature, field), TEXT_END(view_signature, name), TEXT_END(view_signature, reason),
          TEXT_END(view_signature, location), TEXT_END(view_signature, date), TEXT_END(view_signature, error) }, 0 },
};
static const struct reply_records option_records = { VIEW_PDF_OPTIONS, sizeof(struct view_option), 0, 0,
    { TEXT_END(view_option, label), TEXT_END(view_option, value) }, 0 };

static int reply_frame(const struct job *j, const struct view_reply *r)
{
    if (r->status) return r->size || r->count ? EPROTO : 0;
    switch (r->op) {
    case VIEW_OPEN: case VIEW_AUTH:
        if (r->pages <= 0 || r->pages > VIEW_MAX_PAGES) return r->size ? EPROTO : 0;
        return r->flags & VIEW_HAS_NAMES ? (r->size > VIEW_QUERY_CACHE ? EFBIG : 0) : r->size ? EPROTO : 0;
    case VIEW_LAYOUT: case VIEW_RESOLVE: case VIEW_FIND_MARK: case VIEW_MARK: case VIEW_PDF_STATUS:
    case VIEW_PAGE: case VIEW_SAVE: case VIEW_PDF_CREATE: case VIEW_PDF_UPDATE: case VIEW_PDF_MOVE:
    case VIEW_PDF_DELETE: case VIEW_PDF_UNDO: case VIEW_PDF_REDO: case VIEW_PDF_SET: case VIEW_PDF_WRITE:
        return r->size ? EPROTO : 0;
    case VIEW_RENDER:
        if (r->w <= 0 || r->h <= 0 || r->w > VL_RASTER_EDGE || r->h > VL_RASTER_EDGE ||
            (j->req.w && (r->w > j->req.w || r->h > j->req.h))) return EPROTO;
        if ((uint64_t)r->w * r->h > VIEW_MAX_PIXELS || r->size > CACHE_LIMIT) return EFBIG;
        return r->size == (uint64_t)r->w * r->h * sizeof(uint32_t) ? 0 : EPROTO;
    case VIEW_META: return r->size > VIEW_META_MAX ? EFBIG : 0;
    case VIEW_EXPORT: return r->size > VIEW_EXPORT_LIMIT ? EFBIG : 0;
    case VIEW_INFO: return r->size > (uint64_t)LIST_ROWS_MAX * VIEW_TEXT ? EFBIG : 0;
    case VIEW_EMBEDDED:
        if (r->count < 0) return EPROTO;
        return r->count > LIST_ROWS_MAX || r->size > (uint64_t)LIST_ROWS_MAX * VIEW_TEXT ? EFBIG : 0;
    default: break;
    }
    if (r->op >= sizeof reply_records / sizeof *reply_records || !reply_records[r->op].stride) return EPROTO;
    const struct reply_records *s = &reply_records[r->op];
    if (r->count < 0 || (s->trailer_stride && r->w < 0)) return EPROTO;
    if ((unsigned)r->count > s->limit || (s->trailer_stride && (unsigned)r->w > s->trailer_limit)) return EFBIG;
    uint64_t size = (uint64_t)r->count * s->stride + (uint64_t)(s->trailer_stride ? r->w : 0) * s->trailer_stride;
    if (r->size != size) return EPROTO;
    size_t replaced = 0;
    if (s->page_count && j->page >= 0 && j->page < doc.pages) {
        const struct page *p = &doc.page[j->page];
        replaced = (size_t)*(const int *)((const char *)p + s->page_count) * s->stride;
        if (s->trailer_stride) replaced += (size_t)p->noption * s->trailer_stride;
    } else if (r->op == VIEW_OUTLINE) replaced = (size_t)doc.noutline * s->stride;
    else if (r->op == VIEW_PDF_SIGNATURES) replaced = (size_t)pdf.nsig * s->stride;
    return s->ends[0] && size > VIEW_QUERY_CACHE - (doc.reply_bytes - replaced) ? EFBIG : 0;
}

static int wire_coords(int n, const float *c)
{
    for (int i = 0; i < n; i++) if (!(c[i] >= -VL_COORD_LIMIT && c[i] <= VL_COORD_LIMIT)) return 0;
    return 1;
}

static int wire_decimal(const char *s, const char **end, long long *result)
{
    char *tail;
    errno = 0;
    long long value = strtoll(s, &tail, 10);
    if (errno || tail == s) return 0;
    *end = tail; *result = value;
    return 1;
}

static int wire_strings(const char *text, size_t size, int count)
{
    for (int i = 0; i < count; i++) {
        const char *end = size ? memchr(text, '\0', size) : NULL;
        if (!end) return 0;
        size_t n = (size_t)(end - text) + 1;
        text += n; size -= n;
    }
    return size == 0;
}

static int reply_values(const struct job *j, const struct view_reply *r, const void *data)
{
    if (r->status) return 1;
    switch (r->op) {
    case VIEW_OPEN: case VIEW_AUTH:
        return r->pages <= 0 || r->pages > VIEW_MAX_PAGES || !(r->flags & VIEW_HAS_NAMES) || wire_strings(data, r->size, r->pages);
    case VIEW_LAYOUT: return r->pages <= 0 || r->pages > VIEW_MAX_PAGES || (r->page >= 0 && r->page < r->pages);
    case VIEW_PAGE:
        return r->page == j->page && r->pw >= .01f && r->ph >= .01f && r->pw <= VL_RASTER_EDGE && r->ph <= VL_RASTER_EDGE;
    case VIEW_RESOLVE: return r->page >= -1 && r->page < doc.pages && wire_coords(2, (const float[]){ r->x, r->y });
    case VIEW_FIND_MARK: return r->page >= 0 && r->page < doc.pages;
    case VIEW_MARK: {
        const char *end;
        long long mark;
        return r->page == j->page && wire_decimal(r->text, &end, &mark) && !*end;
    }
    case VIEW_PDF_STATUS: return r->count >= 0;
    case VIEW_PDF_ANNOTS:
        for (int k = 0; k < r->count; k++) {
            const struct view_annot *a = (const struct view_annot *)data + k;
            if (!wire_coords(5, (const float[]){ a->x0, a->y0, a->x1, a->y1, a->width }) || a->type < 0 || a->type > VIEW_ANNOT_OTHER ||
                !(a->opacity >= 0 && a->opacity <= 1)) return 0;
            for (int c = 0; c < 4; c++) if (!isfinite(a->color[c])) return 0;
        }
        break;
    case VIEW_PDF_FIELDS:
        if (!r->count && r->w) return 0;
        for (int k = 0; k < r->count; k++) {
            const struct view_field *f = (const struct view_field *)data + k;
            if (!wire_coords(4, (const float[]){ f->x0, f->y0, f->x1, f->y1 }) || f->type < 0 || f->type > VIEW_FIELD_OTHER || f->max_length < 0 ||
                f->first_option < 0 || f->first_option > r->w || f->options < 0 || f->options > r->w - f->first_option) return 0;
        }
        break;
    case VIEW_PDF_SIGNATURES:
        for (int k = 0; k < r->count; k++) {
            int p = ((const struct view_signature *)data)[k].page;
            if (p < -1 || p >= doc.pages) return 0;
        }
        break;
    case VIEW_LINKS:
        for (int k = 0; k < r->count; k++) {
            const struct view_link *l = (const struct view_link *)data + k;
            if (l->page < -1 || l->page >= doc.pages || !wire_coords(6, (const float[]){ l->x0, l->y0, l->x1, l->y1, l->x, l->y })) return 0;
        }
        break;
    case VIEW_OUTLINE:
        for (int k = 0; k < r->count; k++) {
            const struct view_outline *o = (const struct view_outline *)data + k;
            if (o->page < -1 || o->page >= doc.pages || !wire_coords(1, &o->y) || o->level < 0 || o->level >= 64) return 0;
        }
        break;
    case VIEW_BBOX: case VIEW_SEARCH: case VIEW_SELECT: case VIEW_WORDS:
        for (int k = 0; k < r->count; k++) {
            const struct view_rect *b = (const struct view_rect *)data + k;
            if (!wire_coords(4, (const float[]){ b->x0, b->y0, b->x1, b->y1 }) || b->hit < 0 ||
                (r->op == VIEW_SEARCH && b->hit >= r->count) ||
                (r->op == VIEW_BBOX && (b->x0 < 0 || b->y0 < 0 || b->x1 > 1 || b->y1 > 1 || b->x0 > b->x1 || b->y0 > b->y1))) return 0;
        }
        if (r->op == VIEW_WORDS) return wire_strings(reply_text(r, data), r->w, r->count);
        if (r->op == VIEW_SELECT && r->w > 0) {
            const char *text = reply_text(r, data);
            return !memchr(text, '\0', r->w) && base_utf8_valid(text, r->w);
        }
        break;
    }
    return 1;
}

/* An answer's records, copied for keeping: *n of them (NULL and 0 for none, an error, or no memory). */
static void *reply_copy(const struct reply_records *s, void *old, int *n, const void *data, int count)
{
    doc.reply_bytes -= s->stride * (size_t)*n;
    free(old);
    *n = 0;
    size_t bytes = s->stride * (size_t)count;
    if (!bytes) return NULL;
    unsigned char *p = malloc(bytes);
    if (!p) { toast(1, "%s", _("Out of memory.")); return NULL; }
    doc.reply_bytes += bytes; *n = count;
    memcpy(p, data, bytes);
    for (unsigned char *row = p; row < p + bytes; row += s->stride)
        for (size_t i = 0; s->ends[i]; i++) row[s->ends[i] - 1] = '\0';
    return p;
}

/* A nonzero direction starts from the current match/page; a reply resumes it. */
static void find_go(int dir)
{
    if (dir) {
        if (!doc.open || !find.in.text[0]) return;
        find.typed = 0;
        if (strcmp(find.active, find.in.text) != 0) { find_reset(-1); snprintf(find.active, sizeof find.active, "%.255s", find.in.text); }
        find.step_page = find.cur_page >= 0 ? find.cur_page : current_page();
        find.after = find.cur_page >= 0 ? find.cur_hit : -1;
        find.dir = dir; find.done = find.failed = find.incomplete = 0;
    }
    while (find.dir && doc.open) {
        struct page *pg = &doc.page[find.step_page];
        if (pg->query[PG_HITS] < QUERY_READY) return; /* resume on the answer */
        if (pg->query[PG_HITS] == QUERY_FAILED) find.incomplete = 1;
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
                vl_point(VL_TO_ITEM, v.rotate, doc.pw[find.cur_page], doc.ph[find.cur_page], it->zoom, r->x0, r->y0, &x0, &y0);
                vl_point(VL_TO_ITEM, v.rotate, doc.pw[find.cur_page], doc.ph[find.cur_page], it->zoom, r->x1, r->y1, &x1, &y1);
                double lx = fmin(x0, x1), rx = fmax(x0, x1), ty = fmin(y0, y1), by = fmax(y0, y1);
                if (!(it->x + lx - mx >= v.sx && it->x + rx + mx <= v.sx + aw && it->y + ty - my >= v.sy && it->y + by + my <= v.sy + ah))
                    nav_go(0, (struct pos){ find.cur_page, ((lx + rx) / 2 - aw / 2.0) / it->w, ((ty + by) / 2 - ah / 2.0) / it->h });
            }
            ui.dirty = 1; return;
        }
        if (++find.done > doc.pages) { find.dir = 0; find.failed = ui.dirty = 1; return; }
        find.step_page += find.dir; find.after = -1;
        if (find.step_page >= doc.pages) { find.step_page = 0; toast(0, "%s", _("Continuing search from beginning")); }
        else if (find.step_page < 0) { find.step_page = doc.pages - 1; toast(0, "%s", _("Continuing search from bottom")); }
    }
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
    int page = page_point(ax, ay, PAGE_NEAREST, &px, &py);
    font.page = page < 0 ? 0 : page;
    struct job j = job_at(J_TOPTEXT, font.page);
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

/* A signature heading or an indented detail. */
__attribute__((format(printf, 3, 4)))
static void sig_line(int sig, int detail, const char *fmt, ...)
{
    if (nslines == SIG_LINES || !base_grow(&slines, &slines_cap, nslines + 1, sizeof *slines)) return;
    char *text = slines[nslines].text;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text + 2 * detail, sizeof slines[nslines].text - 2 * detail, fmt, ap);
    va_end(ap);
    if (detail) memcpy(text, "  ", 2);
    slines[nslines++].sig = sig;
}

static void pdf_state(const struct view_reply *rep);
static const struct view_annot *selected(void);
static void select_annot(int page, const struct view_annot *a);

/* An answer: 1 if it keeps the mapping (a picture). */
static int reply(struct job *j, const struct view_reply *rep, void *data, size_t size)
{
    if (j->kind == J_OPEN || j->kind == J_AUTH) {
        doc.opening = 0;
        if (rep->status == EACCES && (rep->flags & VIEW_NEEDS_PASSWORD)) {
            if (j->kind == J_OPEN && doc.with_password) {
                struct job a = job_at(J_AUTH, -1);
                a.tx = j->tx;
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
        const int failed = rep->status != 0 || rep->pages < 1 || rep->pages > VIEW_MAX_PAGES;
        if (failed) {
            doc.open = 0;
            if (gal.folder) {
                gal.on = 1; gal.sel = 0;
                for (int k = 0; gal.want[0] && k < gal.nitem; k++) if (!strcmp(gal.item[k].name, gal.want)) gal.sel = k;
                gal.want[0] = '\0';
                geometry(); gallery_layout(1);
                /* TRANSLATORS: the first %.200s is the file name; the second is the reason from the renderer. */
                if (!(rep->flags & VIEW_EMPTY_GALLERY)) toast(1, _("Could not open %.200s. Reason: %.200s"), basename(doc.path), rep->text);
                ui.dirty = 1;
                return 0;
            }
            /* TRANSLATORS: the first %.200s is the file name; the second is the reason from the renderer. */
            toast(1, _("Could not open %.200s. Reason: %.200s"), basename(doc.path),
                  rep->status ? rep->text : rep->pages > VIEW_MAX_PAGES ? _("the document exceeds the page limit") : _("it has no pages"));
            goto recent_update;
        }
        if (j->tx && doc.page && rep->pages == doc.pages) {
            /* Started again: what was asked and not answered is asked again. */
            for (int i = 0; i < doc.pages; i++) {
                struct page *pg = &doc.page[i];
                for (int k = 0; k < PG_COUNT; k++) if (pg->query[k] == QUERY_SENT) pg->query[k] = QUERY_IDLE;
            }
            doc.size_next = 0; doc.open = ui.dirty = 1;
            pdf_state(NULL);
            return 0;
        }
        struct pos keep = pos_now();
        int again = j->tx && doc.open;
        const char *tab = strchr(rep->text, '\t');
        snprintf(doc.format, sizeof doc.format, "%.*s", tab ? (int)(tab - rep->text) : (int)strlen(rep->text), rep->text);
        base_copy_z(doc.title, sizeof doc.title, tab ? tab + 1 : "");
        doc.flags = rep->flags;
        if (reset_pages(rep->pages) < 0) {
            /* TRANSLATORS: %.200s is the file name; %d is the page count. */
            toast(1, P_("Could not open %.200s. Reason: no memory for %d page",
                        "Could not open %.200s. Reason: no memory for %d pages", (unsigned long)rep->pages),
                  basename(doc.path), rep->pages);
            doc.open = 0;
            return 0;
        }
        say("view: opened %s: %s, %d pages", doc.path, doc.format, rep->pages);
        if (!again) {
            v.mode = saved.found ? saved.mode : VL_FIT_WIDTH;
            v.zoom = saved.found ? saved.zoom : 1;
            v.rotate = saved.found ? saved.rotate : 0;
            v.facing = saved.found ? saved.facing : settings.facing;
            ui.tab = doc.flags & VIEW_HAS_OUTLINE ? TAB_CONTENTS : TAB_THUMBNAILS;
        }
        layout_reset(1, again ? &keep : NULL, 0);
        if (!again && tabs.n) tab_keep(tabs.current, 1);
        ui.follow_thumbs = ui.dirty = 1; ui.changed = 0;
        if (doc.flags & VIEW_HAS_NAMES) {
            for (int i = 0; i < gal.nname; i++) free(gal.name[i]);
            free(gal.name);
            gal.name = calloc((size_t)doc.pages, sizeof *gal.name);
            gal.nname = gal.name ? doc.pages : 0;
            const char *name = data;
            for (int i = 0; i < gal.nname; i++) {
                gal.name[i] = strdup(name);
                name += strlen(name) + 1;
            }
            if (!again && gal.folder && !saved.found) { v.mode = VL_FIT_PAGE; layout(); v.sx = v.sy = 0; }
            gal.sel = again ? gal.sel : gal.nitem;
            for (int g = 0, ng = gallery_layout(-1).count; gal.want[0] && g < ng; g++) {
                const char *name = g < gal.nitem ? gal.item[g].name : gal.name ? gal.name[g - gal.nitem] : NULL;
                if (name && !strcmp(name, gal.want)) {
                    gal.sel = g;
                    if (g >= gal.nitem) nav_go(0, pos_point(g - gal.nitem, 0, -1));
                    break;
                }
            }
            gal.want[0] = '\0';
            geometry(); layout(); gallery_layout(1); ui.dirty = 1;
        }
        pdf_state(NULL);
        if (doc.flags & VIEW_MARKDOWN_FALLBACK)
            toast(0, "%s", _("Markdown formatting is unavailable. Opened as plain text."));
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
    if (j->kind == J_MAGNIFY) mag.asked = 0;
    if (j->page >= doc.pages) return 0;
    struct page *pg = j->page < 0 ? NULL : &doc.page[j->page]; /* NULL: a request about the document */
    switch (j->kind) {
    case J_PAGE: {
        int first = !doc.have_page_size;
        doc.have_page_size = 1;
        pg->query[PG_SIZE] = rep->status ? QUERY_FAILED : QUERY_READY;
        if (rep->status) {
            /* TRANSLATORS: %d is the page number; %.200s is the reason from the renderer. */
            if (!pg->failed) toast(1, _("Page %d cannot be shown: %.200s"), j->page + 1,
                                   rep->status && rep->text[0] ? rep->text : _("invalid page size"));
            pg->failed = ui.dirty = 1;
            break;
        }
        pg->text = (rep->flags & VIEW_HAS_TEXT) != 0;
        int resized = first || doc.pw[j->page] != rep->pw || doc.ph[j->page] != rep->ph;
        if (resized) {
            struct anchor a = anchor_at(ax, ay);
            for (int i = first ? 0 : j->page; i < (first ? doc.pages : j->page + 1); i++)
                if (i == j->page || doc.page[i].query[PG_SIZE] < QUERY_READY) { doc.pw[i] = rep->pw; doc.ph[i] = rep->ph; }
            thumb_y_valid = 0; relayout_keep(&a, 0);
            int prio[PRIO_MAX], nvis, nprio = compute_prio(prio, &nvis);
            for (int k = 0; k < nprio; k++) if (prio[k] == j->page) ui.dirty = 1;
        }
        if (first || (resized && side_cols > 0 && doc.open && ui.tab == TAB_THUMBNAILS) || gal.on) ui.dirty = 1;
        break;
    }
    case J_RENDER: case J_THUMB: case J_SLIDE: case J_GRID: {
        if (rep->status == ECANCELED) break;
        if (rep->status) {
            /* TRANSLATORS: %d is the page number; %.200s is the reason from the renderer. */
            if (!pg->failed) toast(1, _("Page %d cannot be shown: %.200s"), j->page + 1, rep->text);
            pg->failed = ui.dirty = 1;
            break;
        }
        const int kind = raster_jobs[j->kind].cache;
        if (j->req.rotate != v.rotate || (kind != RASTER_THUMB && !still_wanted(j))) break;
        ui.dirty = 1;
        const int urgent = kind == RASTER_PAGE || (kind == RASTER_SLIDE && j->page == pres.page);
        uint32_t *px = data;
        if (pix_room(size, frame_start, 1) < 0) {
            if (pg->raster_blocked != raster_epoch) pg->raster_kinds = 0;
            pg->raster_blocked = raster_epoch; pg->raster_kinds |= UINT64_C(1) << j->kind;
            if (urgent)
                toast(1, _("Page %d cannot be shown: %.200s"), j->page + 1, _("the visible images exceed the raster cache limit"));
            return 0;
        }
        int slot = -1;
        for (int i = 0; i < ncache && slot < 0; i++) if (!cache[i].used) slot = i;
        if (slot < 0) {
            slot = ncache;
            if (!base_grow(&cache, &ncache, slot + 1, sizeof *cache)) { munmap(px, size); return 1; }
            memset(cache + slot, 0, (size_t)(ncache - slot) * sizeof *cache);
        }
        cache[slot] = (struct pix){ .used = ++ticks, .kind = kind, .page = j->page, .rotate = j->req.rotate,
            .tx = j->tx, .ty = j->ty, .zoom = j->req.zoom, .w = rep->w, .h = rep->h, .px = px, .size = size };
        cache_used_bytes += size;
        return 1;
    }
    case J_BBOX: {
        struct anchor a = anchor_at(ax, ay);
        if (rep->status == ECANCELED) { pg->query[PG_BOUNDS] = 0; break; }
        if (rep->status) {
            pg->query[PG_BOUNDS] = 0; pg->bbox_failed = j->req.zoom;
            /* TRANSLATORS: %d is the page number; %.200s is the reason from the renderer. */
            toast(1, _("Cannot find the margins of page %d: %.200s"), j->page + 1, rep->text);
            break;
        }
        pg->query[PG_BOUNDS] = QUERY_READY; pg->bbox = (struct vl_crop){ 0, 0, 1, 1 };
        if (rep->count) {
            const struct view_rect *b = data;
            pg->bbox = (struct vl_crop){ b->x0, b->y0, b->x1, b->y1 };
        }
        pix_flush(); relayout_keep(&a, L_PERSIST);
        break;
    }
    case J_LINKS:
        pg->link = reply_copy(&reply_records[VIEW_LINKS], pg->link, &pg->nlink, data, rep->count);
        pg->query[job_types[j->kind].query] = QUERY_READY;
        break;
    case J_HITS: {
        find_reset(j->page);
        if (rep->status == ECANCELED) break;
        const char *reason = rep->status ? rep->text : NULL;
        if (!reason && size) {
            pg->hit = malloc(size);
            if (!pg->hit) reason = _("Out of memory.");
            else {
                /* Drop the least useful old results first, without touching other queries. */
                for (int i = 0; doc.search_bytes + size > VIEW_SEARCH_CACHE && i < doc.pages; i++) {
                    int page = (j->page + doc.pages / 2 + (i & 1 ? -(i + 1) / 2 : i / 2) + doc.pages) % doc.pages;
                    if (page != j->page && doc.page[page].nhit) find_reset(page);
                }
                memcpy(pg->hit, data, size);
                pg->nhit = rep->count; doc.search_bytes += size;
            }
        }
        pg->query[PG_HITS] = reason ? QUERY_FAILED : QUERY_READY;
        if (reason) toast(1, _("Cannot search page %d: %.200s"), j->page + 1, reason);
        ui.dirty = 1;
        if (find.dir && j->page == find.step_page) find_go(0);
        break;
    }
    case J_SELECT: {
        if (!sel.round) break;
        size_t len = rep->status ? 0 : (size_t)rep->w, rects = (size_t)rep->count * sizeof(struct view_rect);
        struct sel_part part = { .page = j->page, .len = len, .nrect = rep->count };
        int error = rep->status;
        if (!error && size > VIEW_QUERY_CACHE - sel.staged_bytes) error = EFBIG;
        if (!error && (!base_grow(&sel.staged, &sel.staged_cap, sel.nstaged + 1, sizeof *sel.staged) ||
            (rects && !(part.rect = malloc(rects))) || (len && !(part.text = strndup(reply_text(rep, data), len))))) error = ENOMEM;
        if (error) {
            free(part.rect); free(part.text);
            drag_cancel(DR_TEXT);
            toast(1, _("Cannot collect the selected text: %s."), rep->status ? rep->text : strerror(error));
            break;
        }
        if (rects) memcpy(part.rect, data, rects);
        sel.staged[sel.nstaged++] = part; sel.staged_bytes += size;
        if (++sel.next <= sel.to) break;
        sel_free(sel.part, sel.npart, 1);
        sel.part = sel.staged; sel.npart = sel.nstaged; sel.staged = NULL; sel.nstaged = sel.staged_cap = sel.round = 0;
        sel.active = ui.dirty = 1;
        if (!sel.pending && sel.final) { sel.final = 0; copy_clip(1, NULL); }
        break;
    }
    case J_OUTLINE:
        doc.outline = reply_copy(&reply_records[VIEW_OUTLINE], doc.outline, &doc.noutline, data, rep->count);
        if (!doc.noutline && ui.tab == TAB_CONTENTS) ui.tab = TAB_THUMBNAILS;
        ui.dirty = 1;
        break;
    case J_META:
        gal.info_asked = 0; gal.info_page = j->page;
        free(gal.info); gal.info = data ? strndup(data, size) : NULL;
        ui.dirty = 1;
        break;
    /* Properties list fonts last; embedded-file rows retain names and indices. */
    case J_INFO:
    case J_EMBEDDED: {
        int kind = j->kind == J_INFO ? L_INFO : L_EMBEDDED;
        if (rep->status) { toast(1, kind == L_INFO ? _("No properties: %.200s") : _("No embedded files: %.200s"), rep->text); break; }
        if (kind == L_EMBEDDED && (!data || !size)) { toast(0, "%s", _("This document has no embedded files.")); break; }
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
                size_t n = strlen(labels[k]) + 1, extra = name ? strlen(name) + 1 : 0;
                char *label = base_grow(&list.row, &capacity, list.rows.count + 1, sizeof *list.row) ? malloc(n + extra) : NULL;
                if (!label) { toast(1, "%s", _("Out of memory.")); goto list_ready; }
                memcpy(label, labels[k], n);
                if (extra) memcpy(label + n, name, extra);
                list.row[list.rows.count++] = (struct document_row){ label, extra ? label + n : NULL, index };
            }
        }
    list_ready:
        free(text);
        list.kind = kind; list.rows.hit_base = HIT_LINE;
        drag_cancel(DR_SCROLL);
        find.in.edit.dragging = prompt.in.edit.dragging = 0;
        cursor_shape(CURSOR_ARROW);
        ui.focus = FOCUS_DOC; ui.dirty = 1;
        break;
    }
    case J_LAYOUT:
        font.busy = 0;
        if (rep->status == VIEW_LAYOUT_RESTORED) {
            /* TRANSLATORS: %.200s is the reason the renderer kept the old layout. */
            toast(1, _("Cannot lay the document out again: %.200s"), rep->text);
            break;
        }
        if (rep->status || rep->pages < 1 || rep->pages > VIEW_MAX_PAGES) {
            const char *reason = rep->status ? rep->text : rep->pages > VIEW_MAX_PAGES ?
                _("the document exceeds the page limit") : _("it has no pages");
            /* Either side may have moved to the rejected layout. Do not send work for the old one. */
            renderer_ctl(RENDER_STOP); close_document();
            prompt_open(P_NONE, NULL, NULL, NULL);
            /* TRANSLATORS: %.200s is why the new layout is unusable. */
            toast(1, _("Cannot lay the document out again: %.200s. The document was closed."), reason);
            break;
        }
        doc.em = (float)font.em; doc.lw = font.lw; doc.lh = font.lh;
        if (find.bar && find.in.text[0] && (find.active[0] || find.typed)) find.typed = base_monotonic();
        find_reset(-1); pix_flush();
        for (int i = 0; doc.bookmark && i < doc.pages; i++) {
            if (doc.bookmark[i]) {
                if (base_grow(&doc.bpend, &doc.bpend_cap, doc.nbpend + 1, sizeof *doc.bpend))
                    doc.bpend[doc.nbpend++] = (struct bpend){ doc.bookmark[i], doc.bmark[i], i };
                else { free(doc.bookmark[i]); free(doc.bmark[i]); }
            }
            doc.bookmark[i] = doc.bmark[i] = NULL;
        }
        if (reset_pages(rep->pages) < 0) {
            toast(1, P_("No memory for %d page.", "No memory for %d pages.", (unsigned long)rep->pages), rep->pages);
            close_document();
            break;
        }
        font.page = base_clamp(rep->page, 0, doc.pages - 1); font.tries = 0;
        layout_reset(0, NULL, font.page);
        if (font.needle[0]) { struct job j = job_at(J_REFIND, font.page); push_job(&j, 0); }
        reflow(0); changed();
        break;
    case J_RESOLVE:
        if (!rep->status && rep->page >= 0) nav_go(0, pos_point(rep->page, rep->x, rep->y));
        /* TRANSLATORS: %.200s is the link URI. */
        else toast(1, _("Cannot follow the link %.200s."), j->req.text);
        break;
    case J_TOPTEXT: {
        size_t len = rep->status ? 0 : (size_t)rep->w, n = 0;
        const char *t = reply_text(rep, data);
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
        struct job lj = job_at(J_LAYOUT, font.page);
        lj.req.ax = font.lw; lj.req.ay = font.lh; lj.req.bx = (float)font.em;
        if (push_job(&lj, 0) < 0) font.busy = 0;
        break;
    }
    case J_REFIND:
        if (rep->count) {
            const struct view_rect *r = data;
            struct pos p = pos_point(j->page, 0, fmin(r->y0, r->y1));
            p.nx = pos_now().nx;
            nav_go(NAV_RESTORE, p); hist.at[hist.i] = pos_now(); changed();
        } else if (++font.tries < 3 && j->page + 1 < doc.pages) {
            { struct job rj = job_at(J_REFIND, j->page + 1); push_job(&rj, 0); }
        }
        break;
    case J_WORDS: {
        if (!words.pending || (unsigned)j->tx != words_round) break;
        const char *t = reply_text(rep, data);
        const struct view_rect *r = data;
        size_t bytes = (size_t)rep->count * sizeof *words.w + (rep->status ? 0u : (unsigned)rep->w);
        int error = rep->status;
        if (!error && bytes > VIEW_QUERY_CACHE - words.bytes) error = EFBIG;
        for (int k = 0; !error && k < rep->count; k++) {
            char *text = base_grow(&words.w, &words.size, words.n + 1, sizeof *words.w) ? strdup(t) : NULL;
            if (!text) { error = ENOMEM; break; }
            words.w[words.n++] = (struct word){ j->page, r[k].hit, r[k].x0, r[k].y0, r[k].x1, r[k].y1, text };
            t += strlen(t) + 1;
        }
        if (error) {
            drag_cancel(DR_TOOLS | DR_AREA_TOOL);
            toast(1, _("Cannot collect the selected text: %s."), rep->status ? rep->text : strerror(error));
            break;
        }
        words.bytes += bytes;
        if (!--words.pending) words_done(words.purpose == 2);
        break;
    }
    case J_MARK:
        if (doc.bookmark[j->page] && !doc.bmark[j->page]) {
            if (!rep->status) doc.bmark[j->page] = strdup(rep->text);
            if (!doc.bmark[j->page])
                toast(1, _("Cannot anchor the bookmark on page %d: %.200s"), j->page + 1,
                      rep->status ? rep->text : _("Out of memory."));
            changed();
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
        if (!rep->status) {
            /* Okular's PagePainter fills the rest with the paper (white). */
            uint32_t paper = settings.invert && settings.render_mode == CM_PAPER ? settings.paper : PAPER;
            for (size_t k = 0; k < (size_t)mag.w * (size_t)mag.h; k++) mag.px_buf[k] = paper;
            const uint32_t *px = data;
            for (int y = 0; y < rep->h && j->ty + y < mag.h; y++)
                for (int x = 0; x < rep->w && j->tx + x < mag.w; x++)
                    mag.px_buf[(size_t)(j->ty + y) * (size_t)mag.w + (size_t)(j->tx + x)] = px[(size_t)y * (size_t)rep->w + (size_t)x] & 0xFFFFFF;
            mag.done_seq = j->seq; ui.dirty = 1;
        }
        if (j->seq != mag.seq) magnify(NULL);
        break;
    case J_PDF_STATUS: case J_PDF_ANNOTS: case J_PDF_FIELDS: case J_PDF_SIGS:
        if (!doc.open) break;
        if (j->kind == J_PDF_STATUS) {
            doc.held = 0;
            if (rep->status) pdf.attached = 0;
            else { pdf.nsig_fields = rep->count > 0 ? rep->count : 0; pdf_state(rep); }
            break;
        }
        if (j->kind != J_PDF_SIGS && !rep->status) pdf_state(rep);
        if (rep->flags & VIEW_PDF_MORE) toast(1, _("Only the first %d entries are listed."), rep->count);
        ui.dirty = 1;
        if (j->kind == J_PDF_SIGS) {
            pdf.sig = reply_copy(&reply_records[VIEW_PDF_SIGNATURES], pdf.sig, &pdf.nsig, data, rep->count);
            pdf.sigs = QUERY_READY; nslines = 0;
            for (int k = 0, rev = 0, placeholder = 0; k < pdf.nsig; k++) {
                const struct view_signature *s = &pdf.sig[k];
                char page[64];
                /* TRANSLATORS: %d is the page number where the signature field is located. */
                if (s->page >= 0) snprintf(page, sizeof page, _("on page %d"), s->page + 1);
                else base_copy_z(page, sizeof page, _("not on a page"));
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
        } else if (j->kind == J_PDF_ANNOTS) {
            pg->annot = reply_copy(&reply_records[VIEW_PDF_ANNOTS], pg->annot, &pg->nannot, data, rep->count);
            pg->query[job_types[j->kind].query] = QUERY_READY;
            if (pdf.sobject && pdf.spage == j->page && !selected()) select_annot(0, NULL);
        } else {
            pg->field = reply_copy(&reply_records[VIEW_PDF_FIELDS], pg->field, &pg->nfield, data, rep->count);
            int options = rep->status || !pg->nfield ? 0 : rep->w;
            const void *trailer = options ? (const char *)data + (size_t)rep->count * sizeof *pg->field : NULL;
            pg->option = reply_copy(&option_records, pg->option, &pg->noption, trailer, options);
            if (options && !pg->option)
                for (int k = 0; k < pg->nfield; k++) { pg->field[k].options = 0; pg->field[k].truncated = 1; }
            pg->query[job_types[j->kind].query] = QUERY_READY;
        }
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
            drag_cancel(DR_DRAW);
            pdf.tool = T_NONE;
        }
        break;
    }
    }
    return 0;
}

struct overlay {
    struct pixel_rect box;
    int alpha;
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
            if (!base_grow(&ovl, &ovl_size, novl + 1, sizeof *ovl)) return;
            ovl[novl++] = (struct overlay){ b, alpha, rgb };
        }
    }
}

/* Okular's Change Colors (gui/pagepainter.cpp: recolor, blackWhite,
 * invertLightness, invertLuma, invertLumaPixel, hueShiftPositive and
 * Negative), applied to the drawn page before its highlights. */
static void recolor_span(uint32_t *dst, const uint32_t *src, size_t n)
{
    int mode = settings.render_mode;
    if (mode == CM_INVERTED) {
        for (size_t k = 0; k < n; k++) dst[k] = ~src[k] & 0xFFFFFF;
        return;
    }
    if (mode == CM_RECOLOR || mode == CM_BLACK_WHITE) {
        uint32_t lut[256];
        for (int l = 0; l < 256; l++) {
            if (mode == CM_RECOLOR) {
                uint32_t fg = settings.recolor_fg, bg = settings.recolor_bg, out = 0;
                for (int sh = 16; sh >= 0; sh -= 8) {
                    float slope = (float)((bg >> sh & 0xFF) - (fg >> sh & 0xFF)) / 255;
                    out |= (uint32_t)base_clamp((int)(slope * l + (float)(fg >> sh & 0xFF)), 0, 255) << sh;
                }
                lut[l] = out;
            } else {
                int val = l, con = settings.bw_contrast, thr = 255 - settings.bw_threshold;
                if (val > thr) val = 128 + (127 * (val - thr)) / (255 - thr);
                else if (val < thr) val = (128 * val) / thr;
                if (con > 2) val = base_clamp(thr + (val - thr) * con / 2, 0, 255);
                lut[l] = (uint32_t)val * 0x010101;
            }
        }
        for (size_t k = 0; k < n; k++) {
            uint32_t p = src[k];
            dst[k] = lut[((p >> 16 & 0xFF) * 11 + (p >> 8 & 0xFF) * 16 + (p & 0xFF) * 5) >> 5]; /* Qt's qGray */
        }
        return;
    }
    int sym = mode == CM_INVERT_LUMA_SYMMETRIC;
    float Y_R = sym ? 0.3333f : 0.2126f, Y_G = sym ? 0.3334f : 0.7152f, Y_B = sym ? 0.3333f : 0.0722f;
    for (size_t k = 0; k < n; k++) {
        uint32_t p = src[k] & 0xFFFFFF;
        int r = p >> 16 & 0xFF, g = p >> 8 & 0xFF, b = p & 0xFF;
        if (mode == CM_INVERT_LIGHTNESS) {
            int m = r < g ? (r < b ? r : b) : (g < b ? g : b);
            r -= m; g -= m; b -= m;
            int c = r > g ? (r > b ? r : b) : (g > b ? g : b), m_ = 255 - c - m;
            dst[k] = (uint32_t)(r + m_) << 16 | (uint32_t)(g + m_) << 8 | (uint32_t)(b + m_);
        } else if (mode == CM_INVERT_LUMA || mode == CM_INVERT_LUMA_SYMMETRIC) {
            if (r == g && g == b) { dst[k] = (uint32_t)(255 - r) * 0x010101; continue; }
            float Y = r * Y_R + g * Y_G + b * Y_B, Y_inv = 255 - Y;
            int m = r < g ? (r < b ? r : b) : (g < b ? g : b), R = r - m, G = g - m, B = b - m;
            float Y_full_C = R >= B && B >= G ? 255 * Y_R + 255 * Y_B * B / R :
                             R >= G && G >= B ? 255 * Y_R + 255 * Y_G * G / R :
                             G >= R && R >= B ? 255 * Y_G + 255 * Y_R * R / G :
                             G >= B && B >= R ? 255 * Y_G + 255 * Y_B * B / G :
                             B >= G && G >= R ? 255 * Y_B + 255 * Y_G * G / B : 255 * Y_B + 255 * Y_R * R / B;
            float C_max = Y >= Y_full_C ? Y_inv / (255 - Y_full_C) : Y / Y_full_C;
            float C_inv_max = Y_inv >= Y_full_C ? Y / (255 - Y_full_C) : Y_inv / Y_full_C;
            float C_scale = C_inv_max / C_max, R_ = R * C_scale, G_ = G * C_scale, B_ = B * C_scale;
            float m_inv = Y_inv - (Y_R * R_ + Y_G * G_ + Y_B * B_);
            dst[k] = (uint32_t)base_clamp((int)(R_ + m_inv + 0.5f), 0, 255) << 16 |
                     (uint32_t)base_clamp((int)(G_ + m_inv + 0.5f), 0, 255) << 8 |
                     (uint32_t)base_clamp((int)(B_ + m_inv + 0.5f), 0, 255);
        } else if (mode == CM_HUE_POSITIVE) dst[k] = (uint32_t)b << 16 | (uint32_t)r << 8 | (uint32_t)g;
        else if (mode == CM_HUE_NEGATIVE) dst[k] = (uint32_t)g << 16 | (uint32_t)b << 8 | (uint32_t)r;
        else dst[k] = p; /* CM_PAPER: drawn on the paper by view-render */
    }
}

/* The pictures being kept of what is drawn (Area Selection's image). */
static struct {
    int on, failed, x0, y0, w, h;
    uint32_t *px;
} capture;

/* The scratch picture (w by h, for screen pixel x0, y0): colours changed
 * unless recolored, the highlights over it, onto the screen. */
static void finish(int x0, int y0, int w, int h, int recolored)
{
    size_t n = (size_t)w * (size_t)h;
    if (!recolored) recolor_span(scratch, scratch, n);
    for (int k = 0; k < novl; k++) {
        const struct overlay *o = &ovl[k];
        struct pixel_rect hit = intersect(o->box, (struct pixel_rect){x0, y0, x0 + w, y0 + h});
        int alpha = (o->alpha * 255 + 128) / 256;
        for (int y = hit.y0; y < hit.y1; y++) {
            uint32_t *row = scratch + (size_t)(y - y0) * (size_t)w;
            for (int x = hit.x0; x < hit.x1; x++) row[x - x0] = theme_mix(row[x - x0], o->rgb, alpha);
        }
    }
    if (capture.on) {
        struct pixel_rect box = intersect((struct pixel_rect){x0, y0, x0 + w, y0 + h},
            (struct pixel_rect){capture.x0, capture.y0, capture.x0 + capture.w, capture.y0 + capture.h});
        for (int y = box.y0; box.x0 < box.x1 && y < box.y1; y++)
            memcpy(capture.px + (size_t)(y - capture.y0) * capture.w + (box.x0 - capture.x0),
                   scratch + (size_t)(y - y0) * w + (box.x0 - x0), (size_t)(box.x1 - box.x0) * sizeof *scratch);
    }
    screen_blit(x0, y0, w, h, scratch, w);
}

enum { RASTER_PAPER = -2 };

/* One raster path: exact pixels when available, otherwise a scaled preview. */
static int put_raster(int slot, int i, int X, int Y, int iw, int ih, struct pixel_rect clip)
{
    int recolored = !settings.invert || settings.render_mode == CM_PAPER;
    if (slot == RASTER_PAPER) {
        int w = clip.x1 - clip.x0, h = clip.y1 - clip.y0;
        if (w <= 0 || h <= 0) return 1;
        uint32_t paper = settings.invert && settings.render_mode == CM_PAPER ? settings.paper : PAPER;
        if (!scratch_fits(w, h) && capture.on) { capture.failed = 1; return 0; }
        if ((!novl && !capture.on) || !scratch_fits(w, h)) {
            uint32_t fill = paper;
            if (!recolored) recolor_span(&fill, &fill, 1);
            screen_fill_px(clip.x0, clip.y0, w, h, fill);
        } else {
            for (size_t k = 0; k < (size_t)w * h; k++) scratch[k] = paper;
            finish(clip.x0, clip.y0, w, h, recolored);
        }
        return 1;
    }
    struct vl_crop crop = { 0, 0, 1, 1 };
    int exact = slot >= 0;
    if (exact) {
        cache[slot].used = ++ticks;
        clip = intersect(clip, (struct pixel_rect){X, Y, X + cache[slot].w, Y + cache[slot].h});
        if (clip.x0 >= clip.x1 || clip.y0 >= clip.y1) return 1;
    } else {
        for (int k = 0; k < ncache; k++) {
            const struct pix *c = &cache[k];
            if (!c->used || c->page != i || c->rotate != v.rotate || c->tx >= 0) continue;
            if (slot < 0 || c->kind < cache[slot].kind || (c->kind == cache[slot].kind && c->w > cache[slot].w)) slot = k;
        }
        if (slot < 0 || clip.x0 >= clip.x1 || clip.y0 >= clip.y1) return 0;
        /* Don't stretch a cropped cache entry into the uncropped sidebar. */
        if (X < ax && cache[slot].kind == 0 && (doc.crop[i].x0 != 0 || doc.crop[i].y0 != 0 ||
            doc.crop[i].x1 != 1 || doc.crop[i].y1 != 1)) return 0;
        if (X >= ax && cache[slot].kind == 1) crop = doc.crop[i];
    }
    const struct pix *c = &cache[slot];
    const uint32_t *src = c->px;
    int x0 = clip.x0, y0 = clip.y0, w = clip.x1 - x0, h = clip.y1 - y0;
    if (!recolored) {
        struct pix *p = &cache[slot];
        struct color_sig now = { 1, settings.invert, settings.render_mode, settings.bw_threshold, settings.bw_contrast,
                                 settings.recolor_fg, settings.recolor_bg };
        if (memcmp(&now, &color_sig, sizeof now)) { color_gen++; color_sig = now; }
        size_t n = (size_t)p->w * (size_t)p->h;
        if (!p->recol_px && n * sizeof *p->recol_px <= CACHE_LIMIT - cache_used_bytes &&
            (p->recol_px = malloc(n * sizeof *p->recol_px))) {
            p->recol_size = n * sizeof *p->recol_px;
            cache_used_bytes += p->recol_size;
        }
        if (p->recol_px) {
            if (p->recol_gen != color_gen) {
                recolor_span(p->recol_px, src, n);
                p->recol_gen = color_gen;
            }
            src = p->recol_px;
            recolored = 1;
        }
    }
    if (exact && recolored && !novl && !capture.on) {
        screen_blit(x0, y0, w, h, src + (size_t)(y0 - Y) * (size_t)c->w + (size_t)(x0 - X), c->w);
    } else if (scratch_fits(w, h)) {
        int lut = !exact && base_grow(&scaled_sx_lut, &scaled_sx_cap, w, sizeof *scaled_sx_lut);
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
        finish(x0, y0, w, h, recolored);
    } else {
        if (capture.on) capture.failed = 1;
        return 0;
    }
    return 1;
}

/* A page, tile or preview first asks for its exact raster, then compatible
 * cache pixels, then its paper. */
static int paint_raster(int kind, struct vl_item it, int page, int tx, int ty, struct pixel_rect clip)
{
    struct pixel_rect area = intersect(clip, (struct pixel_rect){it.x, it.y, it.x + it.w, it.y + it.h});
    if (area.x1 <= area.x0 || area.y1 <= area.y0) return -1;
    if (doc.page[page].failed) {
        if (kind == J_GRID) screen_fill_px(area.x0, area.y0, area.x1 - area.x0, area.y1 - area.y0, ERROR);
        else put_raster(RASTER_PAPER, page, 0, 0, 0, 0, area);
        return -1;
    }
    int c = pix_find(raster_jobs[kind].cache, page, v.rotate, (float)it.zoom, tx, ty);
    int x = it.x + (c >= 0 && tx >= 0 ? tx * TILE : 0), y = it.y + (c >= 0 && ty >= 0 ? ty * TILE : 0);
    if (!put_raster(c, page, x, y, it.w, it.h, c >= 0 && kind == J_SLIDE ? clip : area))
        put_raster(RASTER_PAPER, page, 0, 0, 0, 0, area);
    return c;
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

/* A tab's label at (col, row), on the accent when on, clickable as hit. */
static int tab_label(int col, int row, const char *text, int on, int hit)
{
    int w = ui_cells(text);
    screen_text(col, row, text, on ? ON_ACCENT : FG, on ? ACCENT : BG);
    ui_hit(col, row, w, 1, hit);
    return col + w + 1;
}

static void bookmark_set(int page, const char *title)
{
    if (page < 0 || page >= doc.pages || !doc.bookmark) return;
    char *name = title ? strdup(title) : NULL;
    if (title && !name) return;
    if (!title && !doc.bookmark[page]) return;
    free(doc.bookmark[page]); doc.bookmark[page] = name;
    if (!title) { free(doc.bmark[page]); doc.bmark[page] = NULL; changed(); }
}

/* Sidebar input and painting share the same selection, viewport and hit table. */
enum side_event { SIDE_DRAW, SIDE_KEY, SIDE_WHEEL, SIDE_CLICK };
static void sidebar_event(enum side_event event, int a, int mods);

#define HIT_PROMPT_INPUT 1351

enum input_owner { INPUT_DOC, INPUT_PRESENTATION, INPUT_CONFIRM, INPUT_PROMPT, INPUT_FIND, INPUT_LIST, INPUT_SIDEBAR };

static const struct prompt_desc {
    int confirm, show_count;
    char yes;
    enum save_event yes_event;
    int save_job;
} prompts[P_COUNT] = {
    [P_OVERWRITE] = { .confirm = 1, .yes = 'y', .yes_event = SAVE_YES },
    [P_PDF_CONSENT] = { .confirm = 1, .yes = 'y', .yes_event = SAVE_CONSENT },
    [P_PDF_TEXT] = { .show_count = 1 },
    [P_EXPORT] = { .save_job = J_EXPORT }, [P_SAVE] = { .save_job = J_SAVE },
    [P_PDF_SAVE_AS] = { .save_job = J_PDF_WRITE },
};

static enum input_owner input_owner(void)
{
    if (prompt.kind) return prompts[prompt.kind].confirm ? INPUT_CONFIRM : INPUT_PROMPT;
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
        int pdf_text = prompts[prompt.kind].show_count;
        int typed = !prompts[prompt.kind].confirm;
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
        focused = 1;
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
    else if (find.failed) screen_text(col + 1, row, find.incomplete ? _("Some pages could not be searched") : _("No matches found"), ERROR, BG);
}

static void side_draw_row(int k, struct ui_rect area, int selected, void *arg);

static int save_named(int kind, const char *what, const char *question, const char *initial);

static int modal_input(enum input_owner owner, const struct ui_input *in)
{
    if (owner == INPUT_LIST) {
        struct ui_input step = *in;
        step.mods = 0;
        int used = ui_list_step(&list.rows, &step);
        int activate = used ? in->pointer_kind == UI_POINTER_DOUBLE : in->key == '\n';
        if (activate && list.kind == L_EMBEDDED) save_named(P_SAVE, NULL, NULL, NULL);
        else if (!used && (activate || key_list_action(in->key, in->mods) == ACT_CANCEL)) list_close();
        if (used || in->key) ui.dirty = 1;
        return used;
    }
    struct line *l = owner == INPUT_FIND ? &find.in : &prompt.in;
    char before[sizeof find.active];
    if (owner == INPUT_FIND) base_copy_z(before, sizeof before, l->text);
    struct ui_ime_line_state ime = {0};
    l->edit.arg = &ime;
    int used = ui_edit_step(&l->edit, in);
    l->edit.arg = NULL;
    if (ime.passthrough) {
        const struct ui_edit_spec *spec = l->edit.spec;
        struct ui_edit_spec raw = *spec;
        raw.flags &= ~UI_EDIT_IME;
        l->edit.spec = &raw;
        used = ui_edit_step(&l->edit, in);
        l->edit.spec = spec;
        ui.dirty = 1;
    }
    if (owner == INPUT_FIND && strcmp(before, l->text)) {
        find.failed = 0;
        find.typed = base_monotonic();
        ui.dirty = 1;
    }
    if (used) ui.dirty = 1;
    return used;
}

struct scroll_model {
    int pos, max, cell, slot, row;
    struct vl_grid grid;
    struct ui_scrollbar_geom bar;
};

static struct scroll_model scroll_model(const struct scroll_model *current, int pos)
{
    if (current) {
        struct scroll_model m = *current;
        pos = base_clamp(pos, 0, m.max);
        if (m.cell) {
            int snapped = (pos + m.cell / 2) / m.cell * m.cell;
            if (gal.top == snapped) return m;
            gal.top = snapped;
            gallery_layout(0);
            cancel_render(0);
            ui.dirty = 1;
        } else if (doc.open) {
            int relayout = 0;
            if (m.grid.rows) {
                int row = m.slot > ah ? base_clamp(pos / m.slot, 0, m.grid.rows - 1) :
                    m.max ? (int)(((int64_t)pos * (m.grid.rows - 1) + m.max / 2) / m.max) : 0;
                int page = vl_grid_step(m.grid, row, doc.pages);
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
        return m;
    }
    struct scroll_model m = {0};
    if (pres.on || scroll_w <= 0 || ah <= 0) return m;
    if (gal.on) {
        if (!doc.open && !gal.folder) return m;
        struct gallery_layout g = gallery_layout(-1);
        m.cell = g.h;
        m.max = g.max;
        m.pos = base_clamp(gal.top, 0, m.max);
    } else if (doc.open) {
        m.slot = doc.full_h > ah ? doc.full_h : ah;
        m.pos = base_clamp(v.sy, 0, m.slot - ah);
        m.max = m.slot - ah;
        if (settings.paged) {
            m.grid = vl_grid(params(), doc.pages);
            m.row = vl_grid_step(m.grid, base_clamp(v.current, 0, doc.pages - 1), 0);
            int64_t total = (int64_t)m.grid.rows * m.slot, pos = (int64_t)m.row * m.slot + m.pos;
            m.max = (total > INT_MAX ? INT_MAX : (int)total) - ah;
            m.pos = pos > m.max ? m.max : (int)pos;
        }
    }
    if (doc.open || (gal.on && gal.folder)) {
        int min_t = (int)lround(28 * scale);
        m.bar = ui_scrollbar_layout(ay, ah, ah, ah + m.max, m.pos, min_t < 16 ? 16 : min_t);
    }
    return m;
}

static const struct view_menu { int first; char key; const char *label; } menus[] = {
    { A_OPEN, 'f', N_("File") }, { A_UNDO, 'e', N_("Edit") }, { A_ZOOM_IN, 'v', NULL },
    { A_PREV_PAGE, 'g', NULL }, { A_BROWSE, 't', N_("Tools") }, { A_SIDEBAR, 's', N_("Settings") },
};
enum { MENUS = sizeof menus / sizeof *menus };
static int menu_col(int m, int draw_menu);

#define HIT_PRES 1500         /* + 0 previous, 1 the page, 2 next, 3 play, 4 exit */
static int toolbar(int row, int draw);
static const struct view_field *focused_field(int *page, int *index);
static double zoom_now(void);

static void paint(void)
{
    ui.dirty = 0; frame_start = ++ticks; ui_hits_clear();
    if (pres.on && doc.open) {
        screen_fill_px(0, 0, W, H, 0); /* SlidesBackgroundColor: black */
        if (!pres.black) {
            struct preview p = { .kind = J_SLIDE, .current = 1 };
            novl = 0;
            paint_raster(J_SLIDE, preview_layout(&p, pres.page), pres.page, -1, -1, (struct pixel_rect){ 0, 0, W, H });
            /* generateOverlay: a ring of the pages, those up to this one lit, and its number. */
            int side = W / 16, x0 = W - side - 4, y0 = screen_window_top() + 4;
            if (base_monotonic() < pres.overlay_until && side >= 8 && scratch_fits(side, side)) {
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
        return;
    }
    if (gal.on && (doc.open || gal.folder)) {
        screen_fill_px(ax, ay, aw, ah, DESK);
        struct gallery_layout g = gallery_layout(0);
        int cell_w = g.w, cell_h = g.h, bw = g.box_w, bh = g.box_h;
        novl = 0;
        int row0 = (ay - top) / ch, row1 = (ay + ah - top) / ch;
        struct preview p = { .kind = J_GRID, .current = 0 };
        for (int k = g.first; k < g.last; k++) {
            int X = ax + k % g.cols * cell_w, Y = ay + k / g.cols * cell_h - gal.top;
            int on = k == gal.sel, cy0 = Y > ay ? Y : ay, cy1 = Y + cell_h < ay + ah ? Y + cell_h : ay + ah;
            if (on && cy1 > cy0) screen_fill_px(X, cy0, cell_w, cy1 - cy0, SELECTED); /* Breeze's selection */
            int bx = X + (cell_w - bw) / 2, by = Y + col_margin;
            const char *name = NULL;
            if (k < gal.nitem) {
                int archive = gal.item[k].archive, s = (bw < bh ? bw : bh) * 3 / 4;
                int ix = bx + (bw - s) / 2, iy = by + (bh - s) / 2;
                struct pixel_rect clip = intersect((struct pixel_rect){ix, iy, ix + s, iy + s}, viewport());
                int icx0 = clip.x0, icy0 = clip.y0, icx1 = clip.x1, icy1 = clip.y1;
                if (icx0 < icx1 && icy0 < icy1) {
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
                if (doc.page[i].query[PG_SIZE] >= QUERY_READY) {
                    struct vl_item it = preview_layout(&p, i);
                    it.x = bx + (bw - it.w) / 2; it.y = by + bh - it.h; /* on the box's bottom, as Gwenview's */
                    paint_raster(J_GRID, it, i, -1, -1, viewport());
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
        int prio[PRIO_MAX], nvis, n = 0;
        compute_prio(prio, &nvis);
        struct pixel_rect cov[PRIO_MAX];
        if (!scratch_fits(W, H)) goto wipe;
        for (int k = 0; k < nvis; k++) {
            const struct vl_item *it = &doc.item[prio[k]];
            struct pixel_rect r = { ax - v.sx + it->x, ay - v.sy + it->y, ax - v.sx + it->x + it->w, ay - v.sy + it->y + it->h };
            r = intersect(r, viewport());
            if (r.x0 >= r.x1 || r.y0 >= r.y1) continue;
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
            int X = ax - v.sx + it->x, Y = ay - v.sy + it->y;
            struct pixel_rect r = intersect((struct pixel_rect){X, Y, X + it->w, Y + it->h}, viewport());
            int cx0 = r.x0, cy0 = r.y0, cx1 = r.x1, cy1 = r.y1;
            if (cx0 >= cx1 || cy0 >= cy1) continue;
            novl = 0;
            for (int h = 0; find.active[0] && pg->query[PG_HITS] == QUERY_READY && h < pg->nhit; h++)
                paint_box(screen_box(i, pg->hit[h].x0, pg->hit[h].y0, pg->hit[h].x1, pg->hit[h].y1), 0, FIND_HIT,
                          i == find.cur_page && pg->hit[h].hit == find.cur_hit ? 170 : 90);
            if (ptr.drag == D_TRIM && i == trim.page)
                paint_box(screen_box(i, (float)trim.xa, (float)trim.ya, (float)trim.xb, (float)trim.yb), 0, SELECTED, 90);
            for (int sp = 0; sel.active && sp < sel.npart; sp++)
                for (int r = 0; sel.part[sp].page == i && r < sel.part[sp].nrect; r++)
                    paint_box(screen_box(i, sel.part[sp].rect[r].x0, sel.part[sp].rect[r].y0, sel.part[sp].rect[r].x1, sel.part[sp].rect[r].y1), 0, SELECTED, 110);
            pdf_overlays(i);
            if (pg->failed) {
                novl = 0; put_raster(RASTER_PAPER, i, 0, 0, 0, 0, (struct pixel_rect){cx0, cy0, cx1, cy1});
                int col = (cx0 + cw - 1) / cw, row = (cy0 - top + ch - 1) / ch;
                if (row >= 2 && row < nrows && col < ncols) screen_text(col, row, _("This page cannot be shown."), ERROR, PAPER);
                continue;
            }
            struct vl_item screen_item = *it;
            screen_item.x = X; screen_item.y = Y;
            int tiled = !whole(i);
            int tx0 = tiled ? (cx0 - X) / TILE : -1, ty0 = tiled ? (cy0 - Y) / TILE : -1;
            int tx1 = tiled ? (cx1 - 1 - X) / TILE : -1, ty1 = tiled ? (cy1 - 1 - Y) / TILE : -1;
            for (int ty = ty0; ty <= ty1; ty++) for (int tx = tx0; tx <= tx1; tx++) {
                int x = X + (tiled ? tx * TILE : 0), y = Y + (tiled ? ty * TILE : 0);
                struct pixel_rect clip = intersect((struct pixel_rect){cx0, cy0, cx1, cy1},
                    (struct pixel_rect){ x, y, tiled ? x + TILE : cx1, tiled ? y + TILE : cy1 });
                int c = paint_raster(J_RENDER, screen_item, i, tx, ty, clip);
                if (c < 0) continue;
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
        else base_copy_z(text, sizeof text, _("No document.   Ctrl+O: open a file   Ctrl+Q: quit"));
        screen_text(side_cols + 2, 3, text, FG, DESK);
    }
    if (doc.open && !gal.on) {
        if (ptr.drag == D_RECT) {
            struct pixel_rect b = { rsel.x0 < rsel.x1 ? rsel.x0 : rsel.x1, rsel.y0 < rsel.y1 ? rsel.y0 : rsel.y1, rsel.x0 < rsel.x1 ? rsel.x1 : rsel.x0, rsel.y0 < rsel.y1 ? rsel.y1 : rsel.y0 };
            b.x0 += ax - v.sx; b.x1 += ax - v.sx;
            b.y0 += ay - v.sy; b.y1 += ay - v.sy;
            b = intersect(b, viewport());
            if (b.x0 < b.x1 && b.y0 < b.y1) paint_box(b, -1, SELECTED, 0);
        }
        for (int k = 0; table.on && k < table.nparts; k++) {
            int page = table.part_page[k];
            if (page < 0 || page >= doc.pages) { drag_cancel(DR_TABLE | DR_WORDS); break; }
            const struct vl_item *was = &table.item[k], *now_ = &doc.item[page];
            if (was->x != now_->x || was->y != now_->y || was->w != now_->w || was->h != now_->h) { drag_cancel(DR_TABLE | DR_WORDS); break; }
        }
        for (int k = 0; table.on && k < table.nparts; k++) {
            const int *p = table.part[k];
            struct pixel_rect r = intersect((struct pixel_rect){ax - v.sx + p[0], ay - v.sy + p[1],
                ax - v.sx + p[2], ay - v.sy + p[3]}, viewport());
            int x0 = r.x0, y0 = r.y0, x1 = r.x1, y1 = r.y1;
            if (x0 >= x1 || y0 >= y1) continue;
            paint_box(r, -1, SELECTED, 0);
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
            int x = base_clamp(mag.X - mag.w / 2, ax, ax + (int)fmax(0, aw - mag.w - 1));
            int y = base_clamp(mag.Y - mag.h / 2, ay, ay + (int)fmax(0, ah - mag.h - 1));
            int t = (int)lround(10 * scale), ps = MAG_SCALE * 5;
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
        struct ui_scrollbar_geom g = scroll_model(NULL, 0).bar;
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
        screen_fill(0, 1, ncols, 1, BG);
        int col = menu_col(MENUS, 1);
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
            snprintf(zoom, sizeof zoom, "%d%%", (int)lround(zoom_now() * 100));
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
            char label[PATH_MAX + 2];
            int edited = i == tabs.current ? pdf_modified() : tab_held(i); /* Okular's " *" */
            fit(label, PATH_MAX, basename(tabs.path[i]), room > 3 + 2 * edited ? room - 3 - 2 * edited : 1);
            if (edited) strcat(label, " *");
            uint32_t bg = i == tabs.current ? ACCENT : BG, fg = i == tabs.current ? ON_ACCENT : FG;
            screen_fill(col, 2, room, 1, bg); screen_text(col, 2, label, fg, bg);
            ui_hit(col, 2, room, 1, HIT_DOCUMENT_TAB + i);
            if (room >= 3) { screen_text(col + room - 2, 2, "x", fg, bg); ui_hit(col + room - 2, 2, 2, 1, HIT_CLOSE_TAB + i); }
        }
    }
    unsigned bars;
    int pdf_rows = !gal.on ? pdf_bars(&bars) : 0;
    if (pdf_rows) {
        static const char *const kinds[] = {
            N_("text"), N_("check box"), N_("radio button"), N_("combo box"), N_("list box"),
            N_("push button"), N_("signature"), N_("field"),
        };
        int start = (ax + cw - 1) / cw, row = 2 + (tabs.n > 1);
        if (ax > side_px) screen_fill_px(side_px, top + row * ch, ax - side_px, pdf_rows * ch, BG);
        screen_fill(start, row, ncols - start, pdf_rows, BG);
        if (pdf.toolbar) row += toolbar(row, 1);
        for (int bar = 0; bar < 2; bar++) {
            if (!(bars & (1u << bar))) continue;
            char text[700], shown[700];
            int col;
            if (bar == 0) {
                /* Okular's View > Show Forms, a toggle: shown pressed when on. */
                const char *flab = _("Show Forms");
                int fn = ui_cells(flab) + 2;
                col = start + fn > ncols ? start + fn + 1 : pdf.forms ? ui_button_colored(start, row, flab, HIT_PDF_BAR + 0, ON_ACCENT, ACCENT) : ui_button(start, row, flab, HIT_PDF_BAR + 0);
                col = ui_button(col, row, "x", HIT_PDF_BAR + 1);
                int page, index;
                const struct view_field *f = focused_field(&page, &index);
                if (pdf.flags & VIEW_PDF_HAS_XFA) base_copy_z(text, sizeof text, _("This document has XFA forms, which are currently unsupported."));
                else if (pdf.forms && f) {
                    const struct page *pg = &doc.page[page];
                    char value[600] = "", more[64] = "";
                    int type = f->type >= 0 && f->type <= VIEW_FIELD_OTHER ? f->type : VIEW_FIELD_OTHER;
                    if (type == VIEW_FIELD_CHECKBOX || type == VIEW_FIELD_RADIO) {
                        int on = !strcmp(f->value, f->on_value);
                        base_copy_z(value, sizeof value, type == VIEW_FIELD_CHECKBOX ? (on ? _("checked") : _("not checked")) :
                                     (on ? _("selected") : _("not selected")));
                    } else {
                        if (type == VIEW_FIELD_COMBO || type == VIEW_FIELD_LIST)
                            for (int k = 0; k < f->options; k++) {
                                const struct view_option *o = &pg->option[f->first_option + k];
                                if (o->selected && strlen(value) + 2 < sizeof value)
                                    base_append(value, sizeof value, ", ", "%.200s", o->label[0] ? o->label : o->value);
                            }
                        if (!value[0]) snprintf(value, sizeof value, "%.500s", f->value);
                    }
                    if (f->max_length)
                        snprintf(more, sizeof more, P_(", at most %d character", ", at most %d characters", (unsigned long)f->max_length), f->max_length);
                    snprintf(text, sizeof text, "%.200s (%s%s%s%s): %.300s", f->name, _(kinds[type]),
                             f->required ? _(", required") : "", f->readonly ? _(", read-only") : "", more, value);
                } else base_copy_z(text, sizeof text, _("This document has forms. Click on the button to interact with them, or use View -> Show Forms."));
            } else {
                col = ui_button(start, row, _("Show Signatures Panel"), HIT_PDF_BAR + 2);
                col = ui_button(col, row, "x", HIT_PDF_BAR + 3);
                /* Okular's text when not every signature is valid and trusted: none
                 * is, with no verifier here. */
                base_copy_z(text, sizeof text, pdf.flags & VIEW_PDF_HAS_SIGNED ?
                         _("This document is digitally signed. Some of the signatures could not be validated properly.") :
                         _("This document has signature placeholder fields."));
            }
            if (col < ncols - 1) {
                fit(shown, sizeof shown, text, ncols - col - 1);
                screen_text(col, row, shown, FG, BG);
            }
            row++;
        }
    }
    if (find.bar || prompt.kind) draw_bottom();
    if (list.kind && !prompt.kind) {
        ui_hits_clear();
        int c0 = side_cols + 2, c1 = ncols - 2, r0 = 3, r1 = nrows - 2 - !!find.bar;
        if (c1 - c0 >= 10 && r1 - r0 >= 4) {
            screen_fill(c0, r0, c1 - c0, r1 - r0 + 1, BG);
            screen_text(c0 + 1, r0, list.kind == L_INFO ? _("Properties") : _("Embedded Files"), LINK, BG);
            list.rows.area = (struct ui_rect){ c0 + 1, r0 + 2, c1 - c0 - 2, r1 - r0 - 3 };
            list.rows.draw = side_draw_row;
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
    enum input_owner owner = input_owner();
    int typing = owner == INPUT_FIND || (owner == INPUT_PROMPT && !(prompt_edit.flags & UI_EDIT_PASSWORD));
    if (typing) ui_ime_draw_overlay(&(struct ui_ime_overlay){ .row = nrows - 2, .fixed_rows = 1,
        .preedit_fg = FG, .candidates_fg = FG, .bg = BG });
    screen_bar("view", typing ? ime_mode_label() : NULL);
}

static void draw(void) { paint(); screen_flush(); }

/* Zooming: Okular's factor of the current page, the fit factors, and a new
 * zoom keeping what is at screen point (X, Y) there. */
static double zoom_now(void) { return doc.open ? doc.item[current_page()].zoom / z100 : v.zoom; }

static void zoom_to(int mode, double factor, int X, int Y)
{
    if (!doc.open) return;
    struct anchor a = anchor_at(X, Y);
    v.mode = mode;
    if (mode == VL_FIXED) v.zoom = factor < VL_ZOOM_MIN ? VL_ZOOM_MIN : factor > VL_ZOOM_MAX ? VL_ZOOM_MAX : factor;
    relayout_keep(&a, L_PERSIST);
}

enum scroll_edge { SCROLL_PAN, SCROLL_STEP, SCROLL_EDGE_WHEEL };
/* At a paged edge, a screen step centers the next row; the wheel lands at
 * its entering edge. Pan and line scrolling stay in the current row. */
static void scroll_by(int dx, int dy, int dir, enum scroll_edge edge)
{
    if (!doc.open) return;
    if (edge != SCROLL_PAN && settings.paged && doc.pages && (dir > 0 ? v.sy >= doc.full_h - ah : dir < 0 && v.sy <= 0)) {
        struct vl_grid g = vl_grid(params(), doc.pages);
        int page = vl_grid_step(g, vl_grid_step(g, current_page(), 0) + dir, doc.pages);
        if (edge == SCROLL_STEP || doc.item[page].hidden) {
            struct pos to = pos_point(page, 0, -1);
            const struct vl_item *it = &doc.item[page];
            if (edge == SCROLL_EDGE_WHEEL) to.ny = ((dir < 0 && doc.full_h > ah ? doc.full_h - ah : 0) - it->y) / (double)it->h;
            nav_go(0, to);
        }
        if (!dx) return;
        dy = 0;
    }
    v.sx += dx;
    v.sy += edge == SCROLL_STEP ? dir * (int)(ah * 0.9) : dy; /* Okular's ScrollOverlap is 10%. */
    clamp_scroll(); ui.follow_thumbs = 1; changed();
}

enum { PANEL_FIND, PANEL_SIDE };
static void panel_show(int panel, int on)
{
    int side = panel == PANEL_SIDE;
    struct anchor a = anchor_at(ax + (side ? aw / 2 : 0), ay + (side ? ah / 2 : 0));
    if (side) {
        settings.sidebar = on;
        if (!on && ui.focus == FOCUS_SIDEBAR) ui.focus = FOCUS_DOC;
        ui.follow_thumbs = 1;
    } else {
        find.bar = on;
        find.in.edit.dragging = prompt.in.edit.dragging = 0;
        if (on) {
            ui_edit_init(&find.in.edit, &find_edit, find.in.text, sizeof find.in.text, NULL);
            find.in.edit.anchor = 0;
            ui.focus = FOCUS_FIND;
        } else {
            find.typed = 0;
            find_reset(-1);
            if (ui.focus == FOCUS_FIND) ui.focus = FOCUS_DOC;
        }
    }
    relayout_keep(&a, L_GEOMETRY | L_REFLOW | L_PERSIST);
}

static void prompt_open(int kind, const char *question, const char *initial, const struct ui_edit_spec *spec)
{
    struct anchor a = anchor_at(ax, ay);
    if (prompt_edit.flags & UI_EDIT_PASSWORD) ui_edit_wipe(&prompt.in.edit);
    prompt.kind = kind;
    if (kind == P_NONE) {
        prompt.in.edit.dragging = 0;
        ui.focus = !list.kind && find.bar ? FOCUS_FIND : FOCUS_DOC;
        goto apply;
    }
    drag_cancel(DR_SCROLL);
    find.in.edit.dragging = 0;
    cursor_shape(CURSOR_ARROW);
    base_copy_z(prompt.question, sizeof prompt.question, question);
    prompt_edit = spec ? *spec : (struct ui_edit_spec){0};
    prompt_edit.flags |= UI_EDIT_RANGE | UI_EDIT_PASTE | UI_EDIT_IME | (prompt_edit.flags & UI_EDIT_PASSWORD ? 0 : UI_EDIT_PRIMARY_PASTE);
    prompt_edit.notice = line_notice;
    prompt_edit.ime = ui_ime_line_callback;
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
    ui.focus = FOCUS_DOC;
apply:
    relayout_keep(&a, L_GEOMETRY);
}

static void gallery_open(int item); /* -1: enter Browse from View */
static void gal_go(const char *path, const char *want, int browse);
static void do_action(int a, const struct pointer_event *e);

/* Choose a folder as in home's file manager: the document's own selected in its parent. */
static int pick_path(const char *dir, const char *keep, const char *mime, const char *question, char out[PATH_MAX])
{
    int picked = files_pick(dir, keep, mime, question, out, PATH_MAX);
    relayout_keep(NULL, L_GEOMETRY | L_REFLOW | L_TOP_LEFT);
    if (!picked && files_close_asked()) { do_action(A_QUIT, NULL); if (!ui.quit) key_close_kept(); }
    return picked;
}

static int save_named(int kind, const char *what, const char *question, const char *initial)
{
    if (kind == P_NONE) {
        if (!pdf_modified() || pdf_writes) return 0;
        if (save.kind) save_step(&save, SAVE_NO, NULL, -1);
        save = (struct view_save){ .kind = P_OVERWRITE, .job = job_at(J_PDF_WRITE, -1) };
        return save_step(&save, SAVE_WRITE, NULL, -1);
    }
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
    if (!pick_path(parent, keep, "inode/directory", what, dir)) return 0;
    release_target(&save.job);
    save.kind = kind;
    save.job = job_at(prompts[kind].save_job, -1);
    save.job.req.page = index;
    save.job.tx = kind == P_PDF_SAVE_AS;
    base_copy_z(save.dir, sizeof save.dir, dir);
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
struct pdf_style { uint32_t rgb; float width, opacity; const char *icon; int has_rgb; };
static struct job pdf_edit(int op, int page, int object, int generation,
                           const struct view_rect *box, unsigned mask, const struct pdf_style *style);

static void prompt_done(int key)
{
    int kind = prompt.kind, ok = key == '\n';
    const struct prompt_desc *p = &prompts[kind];
    if (p->confirm) {
        int ch = key > 0 && key < 128 ? tolower(key) : 0;
        if (ch == p->yes) save_step(&save, p->yes_event, NULL, -1);
        else save_step(&save, SAVE_NO, NULL, -1);
        return;
    }
    if (save.kind && kind == save.kind) { save_step(&save, ok ? SAVE_NAME : SAVE_NO, NULL, -1); return; }
    char answer[VIEW_TEXT];
    if (ok) base_copy_z(answer, sizeof answer, prompt.in.text);
    prompt_open(P_NONE, NULL, NULL, NULL);
    if (!ok) {
        /* TRANSLATORS: %.200s is the file name. */
        if (kind == P_PASSWORD) toast(0, _("%.200s was not opened."), basename(doc.path));
        return;
    }
    switch (kind) {
    case P_PDF_TEXT: {
        struct job j = prompt.edit;
        if (j.kind != J_PDF_EDIT) break;
        /* What exists already is asked of the document as it is now: its own generation says whether it is still that. */
        if (j.req.op != VIEW_PDF_CREATE) j.gen = doc.gen;
        else if (j.gen != doc.gen) break;
        if (j.req.mask & VIEW_SET_AUTHOR)
            base_copy_z(j.req.author, ui_cut(answer, INT_MAX, sizeof j.req.author - 1) + 1, answer);
        else base_copy_z(j.req.text, sizeof j.req.text, answer);
        push_job(&j, 0);
        break;
    }
    case P_BOOKMARK:
        bookmark_set(base_clamp(prompt.then, 0, doc.pages - 1), answer);
        changed();
        break;
    case P_GOTO: {
        int n = atoi(answer);
        if (n >= 1 && n <= doc.pages) nav_go(pres.on ? NAV_SLIDE : 0,
            pres.on ? (struct pos){ .page = n - 1 } : pos_point(n - 1, 0, -1));
        /* TRANSLATORS: %.20s is the page number typed; %d is the total page count. */
        else if (answer[0]) toast(1, _("There is no page %.20s (1 to %d)."), answer, doc.pages);
        break;
    }
    case P_PASSWORD: {
        base_copy_z(doc.password, sizeof doc.password, answer);
        explicit_bzero(answer, sizeof answer);
        doc.with_password = 1;
        struct job j = job_at(J_AUTH, -1);
        push_job(&j, 1);
        break;
    }
    case P_COLOR: {
        char text[64], *end;
        snprintf(text, sizeof text, "%.63s", answer);
        const struct color_setting *c = &color_settings[prompt.then];
        const char *t = text[0] == '#' ? text + 1 : text;
        long x = strtol(t, &end, c->rgb ? 16 : 10);
        if (end == t || *end || x < c->min || x > c->max || (c->rgb && strlen(t) != 6)) {
            /* TRANSLATORS: %.100s is the invalid value typed by the user. */
            toast(1, c->rgb ? _("%.100s is not a colour (#RRGGBB).") : _("%.100s is not a value in the range."), text);
            return;
        }
        if (c->rgb) *c->rgb = (uint32_t)x; else *c->number = (int)x;
        if (c->rgb == &settings.paper && settings.invert && settings.render_mode == CM_PAPER) pix_flush();
        changed();
        break;
    }
    }
}

static struct { int page, link; } ctx = { -1, -1 };

/* The link under screen (X, Y) (in presentation mode when page is NULL): its index, or -1. */
static int link_at(int X, int Y, int *page)
{
    double px = 0, py = 0;
    int i;
    if (page) i = *page = page_point(X, Y, PAGE_HIT, &px, &py);
    else {
        i = pres.page;
        struct preview p = { .kind = J_SLIDE, .current = 1 };
        struct vl_item it = preview_layout(&p, i);
        if (X < it.x || Y < it.y || X >= it.x + it.w || Y >= it.y + it.h) return -1;
        vl_point(VL_TO_PAGE, v.rotate, doc.pw[i], doc.ph[i], it.zoom, X - it.x, Y - it.y, &px, &py);
    }
    for (int k = 0; i >= 0 && doc.page[i].query[PG_LINKS] == QUERY_READY && k < doc.page[i].nlink; k++) {
        const struct view_link *l = &doc.page[i].link[k];
        if (box_hit(px, py, l->x0, l->y0, l->x1, l->y1, 0)) return k;
    }
    return -1;
}

static void follow_link(int page, int k)
{
    if (page < 0 || page >= doc.pages || k < 0 || k >= doc.page[page].nlink) return;
    const struct view_link *l = &doc.page[page].link[k];
    if (l->page >= 0) nav_go(0, pos_point(l->page, l->x, l->y));
    else if (url_has_scheme(l->uri) && strchr(l->uri, ':') - l->uri > 1) {
        if (strncasecmp(l->uri, "http://", 7) && strncasecmp(l->uri, "https://", 8) && strncasecmp(l->uri, "mailto:", 7)) {
            toast(1, _("Refused link with unsupported scheme: %.200s."), l->uri);
            return;
        }
        /* TRANSLATORS: %.200s is the external URL or target. */
        if (open_in_home(NULL, l->uri) < 0) toast(1, _("Cannot open %.200s."), l->uri);
    } else if (l->uri[0]) {
        struct job j = job_at(J_RESOLVE, -1);
        base_copy_z(j.req.text, sizeof j.req.text, l->uri);
        push_job(&j, 0);
    }
}

/* The menus: Okular's, with what view has of them. */
#define MENU_ITEMS 40

enum { POPUP_CHECKED = 1 << 16 };
static char menu_projection, key_projection; /* command-set context tokens */

enum { WITHOUT_DOC = 1, IN_BROWSE = 2, BOTH = WITHOUT_DOC | IN_BROWSE };
enum { AC_CHECK, AC_ZOOM, AC_FACING, AC_ROTATE, AC_TOOL, AC_PAGE, AC_TAB, AC_HISTORY, AC_FONT,
       AC_BOOKMARK, AC_FIND, AC_ZOOM_STEP, AC_REQUEST, TOGGLE_LAYOUT, TOGGLE_SIDE, TOGGLE_ANNOTATE, TOGGLE_FORMS };
static const struct action_setting {
    int *var;
    int value, effect;
    unsigned flags;
    const char *notice;
} action_settings[A_COUNT] = {
    [A_ZOOM_100] = { NULL, VL_FIXED, AC_ZOOM, 0, NULL },
    [A_FIT_WIDTH] = { &v.mode, VL_FIT_WIDTH, AC_ZOOM, 0, NULL },
    [A_FIT_PAGE] = { &v.mode, VL_FIT_PAGE, AC_ZOOM, 0, NULL },
    [A_FIT_AUTO] = { &v.mode, VL_FIT_AUTO, AC_ZOOM, 0, NULL },
    [A_SINGLE] = { &v.facing, VL_SINGLE, AC_FACING, 0, NULL },
    [A_FACING] = { &v.facing, VL_FACING, AC_FACING, 0, NULL },
    [A_FIRST_CENTERED] = { &v.facing, VL_FIRST_CENTERED, AC_FACING, 0, NULL },
    [A_OVERVIEW] = { &v.facing, VL_OVERVIEW, AC_FACING, 0, NULL },
    [A_ROTATE_NONE] = { &v.rotate, 0, AC_ROTATE, 0, NULL },
    [A_ROTATE_RIGHT] = { NULL, 90, AC_ROTATE, 0, NULL },
    [A_ROTATE_LEFT] = { NULL, 270, AC_ROTATE, 0, NULL },
    [A_BROWSE] = { &settings.tool, TOOL_BROWSE, AC_TOOL, WITHOUT_DOC, NULL },
    [A_ZOOM_TOOL] = { &settings.tool, TOOL_ZOOM, AC_TOOL, WITHOUT_DOC, N_("Select zooming area. Right-click to zoom out.") },
    [A_AREA_TOOL] = { &settings.tool, TOOL_AREA, AC_TOOL, WITHOUT_DOC, N_("Draw a rectangle around the text/graphics to copy.") },
    [A_TEXT_SELECT] = { &settings.tool, TOOL_TEXT, AC_TOOL, WITHOUT_DOC, N_("Select text") },
    /* TRANSLATORS: Esc is the Escape key; keep it. */
    [A_TABLE_TOOL] = { &settings.tool, TOOL_TABLE, AC_TOOL, WITHOUT_DOC, N_("Draw a rectangle around the table, then click near edges to divide up; press Esc to clear.") },
    [A_MAGNIFIER] = { &settings.tool, TOOL_MAGNIFIER, AC_TOOL, WITHOUT_DOC, N_("Click to see the magnified view.") },
    [A_INVERT] = { &settings.invert, -1, AC_CHECK, BOTH, NULL },
    [A_COLOR_MENU] = { &settings.invert, -1, AC_CHECK, BOTH, NULL },
    [A_CHANGE_COLORS] = { &settings.invert, -1, AC_CHECK, BOTH, NULL },
    [A_TRIM_MARGINS] = { &settings.trim_margins, -1, AC_CHECK, 0, NULL },
    [A_TRIM_SELECTION] = { &trim.selection, -1, AC_CHECK, 0, NULL },
    [A_CONTINUOUS] = { &settings.paged, 0, TOGGLE_LAYOUT, 0, NULL },
    [A_SIDEBAR] = { &settings.sidebar, -1, TOGGLE_SIDE, BOTH, NULL },
    [A_RTL] = { &settings.rtl, -1, TOGGLE_LAYOUT, WITHOUT_DOC, NULL },
    [A_WARN_TABS] = { &settings.warn_tabs, -1, TOGGLE_LAYOUT, BOTH, NULL },
    [A_ANNOTATE] = { &pdf.toolbar, -1, TOGGLE_ANNOTATE, 0, NULL },
    [A_SHOW_FORMS] = { &pdf.forms, -1, TOGGLE_FORMS, 0, NULL },
    [A_PREV_PAGE] = { NULL, -1, AC_PAGE, 0, NULL },
    [A_NEXT_PAGE] = { NULL, 1, AC_PAGE, 0, NULL },
    [A_PREV_TAB] = { NULL, -1, AC_TAB, BOTH, NULL },
    [A_NEXT_TAB] = { NULL, 1, AC_TAB, BOTH, NULL },
    [A_BACK] = { NULL, -1, AC_HISTORY, 0, NULL },
    [A_FORWARD] = { NULL, 1, AC_HISTORY, 0, NULL },
    [A_FONT_DOWN] = { NULL, -1, AC_FONT, 0, NULL },
    [A_FONT_UP] = { NULL, 1, AC_FONT, 0, NULL },
    [A_BOOKMARK_PREV] = { NULL, -1, AC_BOOKMARK, 0, NULL },
    [A_BOOKMARK_NEXT] = { NULL, 1, AC_BOOKMARK, 0, NULL },
    [A_FIND_PREV] = { NULL, -1, AC_FIND, 0, NULL },
    [A_FIND_NEXT] = { NULL, 1, AC_FIND, 0, NULL },
    [A_ZOOM_OUT] = { NULL, -1, AC_ZOOM_STEP, 0, NULL },
    [A_ZOOM_IN] = { NULL, 1, AC_ZOOM_STEP, 0, NULL },
    [A_PROPERTIES] = { NULL, J_INFO, AC_REQUEST, IN_BROWSE, NULL },
    [A_EMBEDDED] = { NULL, J_EMBEDDED, AC_REQUEST, 0, NULL },
    [A_OPEN] = { .flags = BOTH },
    [A_QUIT] = { .flags = BOTH },
    [A_RECENT] = { .flags = BOTH },
    [A_REOPEN_TAB] = { .flags = BOTH },
    [A_CLOSE_TAB] = { .flags = BOTH },
    [A_GAL_BROWSE] = { .flags = BOTH },
    [A_GAL_VIEW] = { .flags = BOTH },
    [A_SORT_MENU] = { .flags = BOTH },
    [A_RELOAD] = { .flags = BOTH },
    [A_COLUMNS_MENU] = { .flags = WITHOUT_DOC },
    [A_FIND] = { .flags = WITHOUT_DOC },
    [A_CONTAINING] = { .flags = IN_BROWSE },
};

static const struct action_setting *action_setting(int action)
{
    if (action <= A_NONE || action >= A_COUNT) return NULL;
    const struct action_setting *s = &action_settings[action];
    return (doc.open || (s->flags & WITHOUT_DOC)) && (!gal.on || (s->flags & IN_BROWSE)) ? s : NULL;
}

static unsigned view_command_state(int id, void *arg)
{
    if (!arg) return id & POPUP_CHECKED ? UI_CMD_CHECKED : 0;
    int keys = arg == &key_projection, menu = arg == &menu_projection, checked = 0;
    const struct action_setting *s = id > A_NONE && id < A_COUNT ? &action_settings[id] : NULL;
    if (s && s->var) checked = s->value < 0 ? *s->var != 0 : *s->var == s->value;
    switch (id) {
    case A_UNDO: case A_REDO:
        if (keys && ui.focus == FOCUS_FIND) return UI_CMD_DISABLED;
        /* fall through */
    case A_SAVE: case A_SAVE_AS: if (!pdf_on()) return keys ? UI_CMD_DISABLED : menu ? UI_CMD_HIDDEN : 0; break;
    case A_ANNOTATE:
        if (keys && !doc.open) return UI_CMD_DISABLED;
        if (menu && !pdf_on()) return UI_CMD_HIDDEN;
        break;
    case A_INFO_PANEL:
        if (!gal_able(1)) return keys ? UI_CMD_DISABLED : menu ? UI_CMD_HIDDEN : 0;
        checked = settings.sidebar && ui.tab == TAB_INFO; break;
    case A_ROTATE_RIGHT: case A_ROTATE_LEFT: if (keys && !gal_able(1)) return UI_CMD_DISABLED; break;
    case A_FONT_UP: case A_FONT_DOWN: if (menu && !(doc.open && (doc.flags & VIEW_REFLOWABLE))) return UI_CMD_HIDDEN; break;
    case A_SHOW_FORMS:
        if (menu && !(pdf_on() && (pdf.flags & VIEW_PDF_HAS_FORMS))) return UI_CMD_HIDDEN;
        break;
    case A_GAL_BROWSE: case A_GAL_VIEW: case A_SORT_MENU:
        if (menu && !gal_able(0)) return UI_CMD_HIDDEN;
        checked = id != A_SORT_MENU && (gal.on != (id == A_GAL_VIEW)); break;
    case A_BOOKMARK: checked = doc.open && doc.bookmark && doc.bookmark[current_page()]; break;
    }
    return (checked ? UI_CMD_CHECKED : 0) | (!action_setting(id) ? UI_CMD_DISABLED : 0);
}

static int invoke_view_command(int id, void *arg)
{
    if (!arg) return id & ~POPUP_CHECKED; /* a contextual menu returns its choice */
    if (arg == &menu_projection) relayout_keep(NULL, L_GEOMETRY | L_REFLOW | L_TOP_LEFT);
    do_action(id, NULL);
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
    [A_GAL_VIEW] = { .id = A_GAL_VIEW, .projections = UI_CMD_MENU, .state = view_command_state },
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
    [A_WARN_TABS] = { .id = A_WARN_TABS, .projections = UI_CMD_MENU, .name = N_("Warn Before Closing Several Tabs"), .state = view_command_state },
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

static int menu_col(int m, int draw_menu)
{
    const char *side = settings.sidebar ? _("Hide Sidebar") : _("Show Sidebar");
    int col = gal.on ? 1 : draw_menu ? ui_button(0, 1, side, HIT_SIDEBAR) : ui_cells(side) + 3;
    const char *const special[] = { C_("menu", "View"), C_("menu", "Go") };
    for (int k = 0; k < m; k++) {
        const char *label = menus[k].label ? _(menus[k].label) : special[menus[k].first == A_PREV_PAGE];
        int len = ui_cells(label);
        if (draw_menu) { screen_text(col, 1, label, FG, BG); ui_hit(col - 1, 1, len + 2, 1, HIT_MENU + k); }
        col += len + 2;
    }
    return col;
}

/* Run a popup menu (items != NULL) or top-level menu index n (items == NULL). */
static int run_menu(int col, int row, struct ui_command *items, int n)
{
    struct ui_command_set set;
    struct ui_command projected[A_COUNT];
    if (items) {
        for (int k = 0; k < n; k++) items[k].projections = UI_CMD_MENU;
        set = (struct ui_command_set){ items, (size_t)n, invoke_view_command, NULL };
    } else {
        if (n < 0 || n >= MENUS) return A_NONE;
        col = menu_col(n, 0); row = 2;
        int first = menus[n].first, end = n + 1 < MENUS ? menus[n + 1].first : A_FOLLOW_LINK;
        size_t count = (size_t)(end - first);
        memcpy(projected, view_command_rows + first, count * sizeof *projected);
        for (size_t k = 0; k < count; k++) {
            projected[k].state = view_command_state;
            if (projected[k].id == A_GAL_VIEW) projected[k].name = C_("mode", "View");
        }
        set = (struct ui_command_set){ projected, count, invoke_view_command, &menu_projection };
    }
    if (ui.dirty) draw();
    cursor_shape(CURSOR_ARROW);
    int result = ui_command_menu(&set, col, row);
    if (set.arg != &menu_projection || result <= 0) relayout_keep(NULL, L_GEOMETRY | L_REFLOW | L_TOP_LEFT);
    if (result == UI_FORM_QUIT) ui_command_invoke(&view_commands, A_QUIT);
    return result > 0 ? result : A_NONE;
}

/* Item k is checked when bit k of checked is set. */
static int menu_pick(int col, int row, const char *const *labels, int n, unsigned checked)
{
    struct ui_command items[MENU_ITEMS];
    if (n > MENU_ITEMS) n = MENU_ITEMS;
    for (int k = 0; k < n; k++) items[k] = (struct ui_command){ .name = labels[k],
        .id = (k + 1) | (k < 32 && (checked >> k & 1) ? POPUP_CHECKED : 0), .state = view_command_state };
    return run_menu(col, row, items, n) - 1;
}

static void tab_keep(int index, int restore)
{
    struct tab_keep *k = tabs.keep[index];
    if (!k) return;
    if (k->pid > 0) renderer_end(&k->sock, &k->pid);
    if (restore) {
        if (doc.held) { pdf_unpublished = k->unpublished; pdf_published = k->published; }
        base_copy_z(find.active, sizeof find.active, k->find_active);
        find.cur_page = k->find_active[0] && k->cur_page < doc.pages ? k->cur_page : -1;
        find.cur_hit = find.cur_page >= 0 ? k->cur_hit : -1;
        if (k->hist_n > 0) { memcpy(hist.at, k->at, sizeof hist.at); hist.n = k->hist_n; hist.i = k->hist_i; }
        int ok = 1;
        for (int i = 0; i < k->npart; i++) ok &= k->part[i].page < doc.pages;
        if (ok && k->npart) { sel.part = k->part; sel.npart = k->npart; sel.active = 1; k->part = NULL; k->npart = 0; }
    }
    sel_free(k->part, k->npart, 1); free(k); tabs.keep[index] = NULL;
}

static int pdf_settle(int closing);
static int pdf_release(void);
static void quit_asked(void);

/* A changed document that is not in front. */
static int tab_held(int index) { return index != tabs.current && tabs.keep[index] && tabs.keep[index]->pid > 0; }

static void tab_switch(int index)
{
    if (index < 0 || index >= tabs.n || index == tabs.current) return;
    if (pdf_settle(0) <= 0 || (doc.held && !doc.open && !pdf_release())) return;
    if (doc.open) {
        struct tab_keep *k = calloc(1, sizeof *k);
        if (!k && pdf_modified()) { toast(1, "%s", _("Out of memory.")); return; }
        if (k) {
            k->find_in = find.in; k->find_in.edit.dragging = 0;
            base_copy_z(k->find_active, sizeof k->find_active, find.active);
            k->find_bar = find.bar; k->cur_page = find.cur_page; k->cur_hit = find.cur_hit;
            if (hist.n == 0) hist.n = 1;
            hist.at[hist.i] = pos_now();
            memcpy(k->at, hist.at, sizeof k->at);
            k->hist_n = hist.n; k->hist_i = hist.i;
            if (sel.active && !sel.round) { k->part = sel.part; k->npart = sel.npart; sel.part = NULL; sel.npart = 0; }
            if (pdf_modified()) {
                k->sock = sock; k->pid = render_pid;
                k->unpublished = pdf_unpublished; k->published = pdf_published; k->st = doc.st;
                tab_rename(doc.path); /* by a link's name, another file might be taken for it */
                if (fly.busy) { k->answer = fly.job.req; release_target(&fly.job); }
                sock = -1; render_pid = -1;
            }
            tab_keep(tabs.current, 0);
            tabs.keep[tabs.current] = k;
        }
    }
    tabs.current = index;
    struct tab_keep *k = tabs.keep[index];
    find_reset(-1); find.typed = 0;
    if (k) { find.in = k->find_in; find.in.edit.text = find.in.text; find.bar = k->find_bar; }
    else { memset(&find.in, 0, sizeof find.in); find.bar = 0; }
    if (ui.focus == FOCUS_FIND && !find.bar) ui.focus = FOCUS_DOC;
    renderer_ctl(RENDER_STOP);
    int held = k && k->pid > 0;
    if (held) {
        sock = k->sock; render_pid = k->pid;
        k->sock = -1; k->pid = -1;
        doc.st = k->st;
        /* An answer still on its way is for the past: taken in, and dropped (receive_answer). */
        if (k->answer.op) { fly.busy = fly.cancelled = 1; fly.job = (struct job){ .gen = -1, .req = k->answer }; }
    }
    open_document(tabs.path[index], held ? RENDERER_HELD : RENDERER_FRESH, 0);
}

static void open_in_tab(const char *path)
{
    for (int i = 0; i < tabs.n; i++) if (!strcmp(tabs.path[i], path)) {
        if (i != tabs.current) tab_switch(i);
        else if (!doc.open && !doc.opening && pdf_release()) open_document(path, RENDERER_FRESH, 0);
        return;
    }
    if (tabs.n == TABS_MAX) { toast(1, "%s", _("Close a document tab before opening another.")); return; }
    char *name = strdup(path);
    if (!name) return;
    tabs.keep[tabs.n] = NULL; tabs.path[tabs.n++] = name;
    if (tabs.n == 1) { tabs.current = 0; open_document(path, RENDERER_FRESH, 0); }
    else tab_switch(tabs.n - 1);
}

static void tab_close(int index)
{
    if (index < 0) index = tabs.current;
    if (index >= tabs.n) return;
    if (tab_held(index)) {
        tab_switch(index);
        if (index != tabs.current) return; /* asked about only in front */
    }
    const int front = index == tabs.current;
    if (front) {
        if (!pdf_release()) return;
        if (doc.open) state_save();
    }
    if (tabs.nclosed == TABS_MAX) {
        free(tabs.closed[0]);
        memmove(tabs.closed, tabs.closed + 1, sizeof tabs.closed[0] * (TABS_MAX - 1));
        tabs.nclosed--;
    }
    tabs.closed[tabs.nclosed++] = tabs.path[index];
    tab_keep(index, 0);
    memmove(tabs.path + index, tabs.path + index + 1, sizeof tabs.path[0] * (size_t)(tabs.n - index - 1));
    memmove(tabs.keep + index, tabs.keep + index + 1, sizeof tabs.keep[0] * (size_t)(tabs.n - index - 1));
    tabs.keep[--tabs.n] = NULL;
    if (!front) { tabs.current -= index < tabs.current; ui.dirty = 1; return; }
    renderer_ctl(RENDER_STOP); close_document();
    if (!tabs.n) { doc.path[0] = 0; geometry(); ui.dirty = 1; return; }
    tabs.current = -1;
    tab_switch(index < tabs.n ? index : tabs.n - 1);
}

/* Presentation (Okular's View > Presentation, Ctrl+Shift+P; part/presentationwidget.cpp). */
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

static char *selection_words(int grid);

static void edit_selected(int what);
static int annot_can(const struct view_annot *a, unsigned capability);
static void pdf_style_menu(int col, int row, int slot);

static void gal_size(int size);
static void choose_tool(int t);

static void do_action(int a, const struct pointer_event *e)
{
    if (e) {
        int id = a;
        static const struct { int hit, action; } actions[] = {
            { HIT_MODE, A_GAL_BROWSE }, { HIT_MODE + 1, A_GAL_VIEW }, { HIT_PDF_BAR, A_SHOW_FORMS },
            { HIT_SIDEBAR, A_SIDEBAR }, { HIT_GOTO, A_GOTO },
        };
        for (size_t k = 0; k < sizeof actions / sizeof *actions; k++)
            if (actions[k].hit == id) { ui.dirty = 1; do_action(actions[k].action, NULL); return; }
        if (id == HIT_GAL_SMALLER || id == HIT_GAL_LARGER) gal_size(settings.thumbnail_size + (id == HIT_GAL_LARGER ? GAL_STEP : -GAL_STEP));
        else if (id == HIT_INFO_MORE) gal.info_more = !gal.info_more;
        else if (id >= HIT_PDF_TOOL && id < HIT_PDF_TOOL + T_COUNT) choose_tool(id - HIT_PDF_TOOL);
        else if (id >= HIT_PDF_SET && id < HIT_PDF_SET + 6) pdf_style_menu(e->col, e->row + 1, id - HIT_PDF_SET);
        else if (id >= HIT_PDF_BAR && id < HIT_PDF_BAR + 4) {
            if (id == HIT_PDF_BAR + 2) { if (!settings.sidebar) panel_show(PANEL_SIDE, 1); ui.tab = TAB_SIGNATURES; ui.focus = FOCUS_SIDEBAR; }
            else { pdf.closed_bars |= id == HIT_PDF_BAR + 1 ? PDF_BAR_FORMS : PDF_BAR_SIG; relayout_keep(NULL, L_GEOMETRY | L_REFLOW | L_TOP_LEFT); }
        } else if (id >= HIT_TOC && id < HIT_PDF_SIG + 500000) sidebar_event(SIDE_CLICK, id, 0);
        else if (id >= HIT_CLOSE_TAB && id < HIT_CLOSE_TAB + TABS_MAX) tab_close(id - HIT_CLOSE_TAB);
        else if (id >= HIT_DOCUMENT_TAB && id < HIT_DOCUMENT_TAB + TABS_MAX) tab_switch(id - HIT_DOCUMENT_TAB);
        else if (id == HIT_LIST || id == HIT_LIST + 1) { if (id == HIT_LIST) save_named(P_SAVE, NULL, NULL, NULL); else list_close(); }
        else if (id == HIT_FIND_INPUT || id == HIT_PROMPT_INPUT) {
            struct line *l = id == HIT_FIND_INPUT ? &find.in : &prompt.in;
            if (id == HIT_FIND_INPUT) ui.focus = FOCUS_FIND;
            struct ui_input in = { .key = K_POINTER, .mods = keys_modifiers(), .pointer_kind = UI_POINTER_PRESS, .pointer.event = e };
            if (e->button == BTN_LEFT && e->clicks >= 2) { l->edit.anchor = 0; l->edit.caret = strlen(l->text); }
            else modal_input(id == HIT_FIND_INPUT ? INPUT_FIND : INPUT_PROMPT, &in);
        } else if (id >= HIT_FIND && id <= HIT_FIND + 2) {
            if (id == HIT_FIND + 2) panel_show(PANEL_FIND, 0); else find_go(id == HIT_FIND ? 1 : -1);
        }
        else if (id >= HIT_TAB && id <= HIT_TAB + TAB_INFO) { ui.focus = FOCUS_SIDEBAR; ui.tab = id - HIT_TAB; }
        else if (id == HIT_ZOOM) {
            char lines[18][32];
            const char *ptrs[18];
            base_copy_z(lines[0], sizeof lines[0], _("Fit Width"));
            base_copy_z(lines[1], sizeof lines[1], _("Fit Page"));
            for (int k = 0; k < 16; k++) snprintf(lines[k + 2], sizeof lines[k + 2], "%g%%", vl_zoom_values[k] * 100);
            for (int k = 0; k < 18; k++) ptrs[k] = lines[k];
            int k = menu_pick(e->col, 2, ptrs, 18, 0);
            if (k >= 0) zoom_to(k == 0 ? VL_FIT_WIDTH : k == 1 ? VL_FIT_PAGE : VL_FIXED, k >= 2 ? vl_zoom_values[k - 2] : 1, ax + aw / 2, ay + ah / 2);
        } else if (id >= HIT_MENU && id < HIT_MENU + MENUS) run_menu(0, 0, NULL, id - HIT_MENU);
        ui.dirty = 1;
        return;
    }
    if ((a == A_SAVE || a == A_SAVE_AS) && !pdf_on()) { toast(0, "%s", _("Only a PDF's changes can be saved.")); return; }
    const struct action_setting *s = action_setting(a);
    if (!s) return;
    int step = s->value;
    switch (s->effect) {
    case AC_TAB: if (tabs.n) tab_switch((tabs.current + tabs.n + step) % tabs.n); return;
    case AC_PAGE: {
        int to = current_page() + step;
        if (to >= 0 && to < doc.pages) nav_go(0, pos_point(to, 0, -1));
        return;
    }
    case AC_HISTORY: nav_go(step, (struct pos){0}); return;
    case AC_FONT: reflow(step); return;
    case AC_BOOKMARK:
        for (int p = current_page() + step; p >= 0 && p < doc.pages; p += step)
            if (doc.bookmark[p]) { nav_go(0, pos_point(p, 0, -1)); break; }
        return;
    case AC_FIND:
        if (!find.bar || !find.in.text[0]) panel_show(PANEL_FIND, 1);
        else find_go(step);
        return;
    case AC_REQUEST:
        if (a == A_EMBEDDED && !(doc.flags & VIEW_HAS_EMBEDDED)) toast(0, "%s", _("This document has no embedded files."));
        else { struct job j = job_at(step, -1); push_job(&j, 0); }
        return;
    case AC_ZOOM_STEP: {
        if (!doc.open) return;
        int i = current_page(), mode;
        struct vl_params p = params();
        int turned = v.rotate == 90 || v.rotate == 270;
        float pw = doc.pw[i] > 0 ? doc.pw[i] : 1, ph = doc.ph[i] > 0 ? doc.ph[i] : 1;
        float w = (turned ? ph : pw) * (doc.crop[i].x1 - doc.crop[i].x0);
        float h = (turned ? pw : ph) * (doc.crop[i].y1 - doc.crop[i].y0);
        struct vl_fit fit = vl_fit(&p, vl_grid(p, doc.pages).cols, w, h);
        double f = vl_zoom_step(zoom_now(), fit.width / z100, fit.page / z100, step > 0, &mode);
        if (mode >= 0) zoom_to(mode, f, ax + aw / 2, ay + ah / 2);
        return;
    }
    case TOGGLE_LAYOUT:
        if (s->var == &settings.paged) v.current = current_page();
        *s->var = !*s->var;
        relayout_keep(NULL, 0); return;
    case TOGGLE_SIDE: panel_show(PANEL_SIDE, !*s->var); return;
    case TOGGLE_ANNOTATE:
        if (!pdf_on()) { toast(0, "%s", _("Annotations can be added to PDF documents.")); return; }
        *s->var = !*s->var; drag_cancel(DR_SELECT);
        if (!pdf.toolbar) pdf.tool = T_NONE;
        else if (settings.tool != TOOL_BROWSE) do_action(A_BROWSE, NULL); /* Okular: annotating is in Browse */
        relayout_keep(NULL, L_GEOMETRY | L_REFLOW | L_TOP_LEFT); return;
    case TOGGLE_FORMS:
        if (!(pdf.flags & VIEW_PDF_HAS_FORMS)) { toast(0, "%s", _("This document has no forms.")); return; }
        *s->var = !*s->var;
        if (!pdf.forms) pdf.fobject = 0;
        if (pdf.closed_bars & PDF_BAR_FORMS) { pdf.closed_bars &= ~PDF_BAR_FORMS; relayout_keep(NULL, L_GEOMETRY | L_REFLOW | L_TOP_LEFT); }
        ui.dirty = 1; return;
    case AC_ZOOM: zoom_to(step, 1, ax + aw / 2, ay + ah / 2); return;
    case AC_FACING:
        v.current = current_page(); v.facing = settings.facing = step;
        relayout_keep(NULL, L_REFLOW); return;
    case AC_ROTATE:
        v.rotate = step ? (v.rotate + step) % 360 : 0;
        relayout_keep(NULL, 0); return;
    case AC_TOOL:
        drag_cancel(DR_TOOLS | DR_TEXT); settings.tool = step; cursor_shape(CURSOR_ARROW);
        if (s->notice) toast(0, "%s", _(s->notice));
        changed(); return;
    default: break;
    }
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
        if (pick_path(dir, keep, "", _("Choose a document to open."), path)) open_in_tab(path);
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
        int k = menu_pick(menu_col(0, 0) + 4, 3, labels, recent.n + 1, 0);
        if (k == recent.n) { while (recent.n) free(recent.path[--recent.n]); changed(); }
        else if (k >= 0) { char path[PATH_MAX]; base_copy_z(path, sizeof path, recent.path[k]); open_in_tab(path); }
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
    case A_CLOSE_TAB: tab_close(-1); break;
    case A_REOPEN_TAB:
        if (tabs.nclosed && tabs.n < TABS_MAX) { char *p = tabs.closed[--tabs.nclosed]; open_in_tab(p); free(p); }
        break;
    case A_RELOAD: {
        if (!pdf_release()) break;
        char path[PATH_MAX];
        base_copy_z(path, sizeof path, doc.path);
        open_document(path, RENDERER_FRESH, 0); break;
    }
    case A_BOOKMARK: {
        int p = current_page();
        if (doc.bookmark[p]) bookmark_set(p, NULL);
        else {
            if ((doc.flags & VIEW_REFLOWABLE) && fly.busy && fly.job.kind == J_LAYOUT) {
                toast(1, "%s", _("Wait for the document to finish reflowing before adding a bookmark."));
                break;
            }
            if (doc.flags & VIEW_REFLOWABLE) {
                struct job mark = job_at(J_MARK, p);
                if (push_job(&mark, 1) < 0) break; /* The old layout must supply the mark. */
            }
            char title[64];
            /* TRANSLATORS: %d is the page number (default bookmark title). */
            snprintf(title, sizeof title, _("Page %d"), p + 1);
            bookmark_set(p, title);
            changed();
        }
        break;
    }
    case A_BOOKMARK_RENAME:
        if (doc.bookmark[current_page()]) { prompt_open(P_BOOKMARK, _("Bookmark name:"), doc.bookmark[current_page()], NULL); prompt.then = current_page(); }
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
    case A_QUIT: quit_asked(); break;
    case A_COPY: case A_COPY_TEXT: copy_clip(0, NULL); break;
    case A_FIND: panel_show(PANEL_FIND, 1); break;
    case A_PRESENTATION:
        memset(&pres, 0, sizeof pres);
        drag_cancel(DR_SCROLL);
        sb.hover = 0;
        pres.on = 1; pres.page = current_page(); pres.overlay_until = base_monotonic() + 2.5; pres.press_link = -1;
        geometry();
        cursor_shape(CURSOR_ARROW);
        ui.dirty = 1; cancel_render(0);
        break;
    case A_INVERT: color_mode(CM_INVERTED); break; /* Okular's color_mode_inverted */
    case A_COLOR_MENU: {
        const char *labels[CM_COUNT + 2] = { _("Normal Colors") };
        for (int k = 0; k < CM_COUNT; k++) labels[k + 1] = _(color_modes[k]);
        labels[CM_COUNT + 1] = _("Configure Color Modes...");
        int k = menu_pick(menu_col(2, 0) + 4, 3, labels, CM_COUNT + 2, settings.invert ? 2u << settings.render_mode : 1u);
        if (k == 0) color_mode(-1);
        else if (k > 0 && k <= CM_COUNT) color_mode(k - 1);
        else if (k == CM_COUNT + 1) {
            enum { N = sizeof color_settings / sizeof color_settings[0] };
            char label[N][64], value[16];
            const char *labels[N];
            for (int c = 0; c < N; c++) {
                const struct color_setting *cfg = &color_settings[c];
                snprintf(label[c], sizeof label[c], _(cfg->label), cfg->rgb ? *cfg->rgb : (uint32_t)*cfg->number);
                labels[c] = label[c];
            }
            int c = menu_pick(menu_col(2, 0) + 4, 3, labels, N, 0);
            if (c >= 0) {
                const struct color_setting *cfg = &color_settings[c];
                snprintf(value, sizeof value, cfg->rgb ? "#%06X" : "%u", cfg->rgb ? *cfg->rgb : (uint32_t)*cfg->number);
                prompt_open(P_COLOR, _(cfg->question), value, NULL);
                prompt.then = c;
            }
        }
        break;
    }
    case A_CHANGE_COLORS: color_mode(settings.render_mode); break;
    case A_COLUMNS_MENU: {
        static const char *const names[8] = { "1", "2", "3", "4", "5", "6", "7", "8" };
        int k = menu_pick(menu_col(2, 0) + 4, 3, names, 8, 1u << (settings.columns - 1));
        if (k >= 0) { settings.columns = k + 1; v.current = current_page(); relayout_keep(NULL, L_REFLOW); }
        break;
    }
    case A_FIRST: case A_LAST: {
        struct pos p = pos_point(a == A_FIRST ? 0 : doc.pages - 1, 0, -1);
        if (a == A_LAST) p.ny = 1; /* Okular: the last page's bottom at the top, as far as it goes */
        nav_go(0, p); break;
    }
    case A_GOTO: {
        char q[64];
        /* TRANSLATORS: %d is the total page count. */
        snprintf(q, sizeof q, _("Go to page (1 to %d):"), doc.pages);
        prompt_open(P_GOTO, q, "", NULL);
        break;
    }
    case A_AREA_COPY: case A_AREA_COPY_FLAT: case A_AREA_SEARCH: case A_AREA_IMAGE_COPY: case A_AREA_IMAGE_SAVE: {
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
            panel_show(PANEL_FIND, 1);
            ui_edit_reset(&find.in.edit, words.text);
            find_go(1);
        } else {
#ifndef CONFIG_PNG
            if (a == A_AREA_IMAGE_COPY) {
                toast(1, "%s", _("Image copying is unavailable: PNG support is not built in."));
                break;
            }
#endif
            struct pixel_rect r = intersect((struct pixel_rect){ax - v.sx + words.x0, ay - v.sy + words.y0,
                ax - v.sx + words.x1, ay - v.sy + words.y1}, viewport());
            if (r.x0 >= r.x1 || r.y0 >= r.y1) return;
            free(capture.px);
            capture.w = r.x1 - r.x0; capture.h = r.y1 - r.y0;
            capture.px = reallocarray(NULL, (size_t)capture.w, (size_t)capture.h * sizeof *capture.px);
            if (!capture.px) { toast(1, _("Could not capture the image: %s"), strerror(errno)); break; }
            capture.x0 = r.x0; capture.y0 = r.y0;
            /* Export padding outside pages is independent of the desktop color. */
            for (size_t k = 0; k < (size_t)capture.w * (size_t)capture.h; k++) capture.px[k] = 0x2E3238;
            capture.failed = 0; capture.on = 1; draw(); capture.on = 0;
            if (capture.failed) {
                toast(1, _("Could not capture the image: %s"), strerror(ENOMEM));
                free(capture.px); capture.px = NULL;
                break;
            }
#ifdef CONFIG_PNG
            if (a == A_AREA_IMAGE_COPY) {
                if (base_screenshot_copy_rgb(capture.px, capture.w, capture.w, capture.h) == 0)
                    toast(0, "%s", _("Image copied to the clipboard."));
                else toast(1, _("Image not copied: %s"), strerror(errno));
                free(capture.px);
                capture.px = NULL;
                break;
            }
#endif
            /* TRANSLATORS: o is the key in the file manager; keep it. */
            if (!save_named(P_IMAGE, _("Choose the folder to save the image into (o on it)."),
                            _("Save the image as:"), "selection.png")) toast(1, "%s", _("File not saved."));
        }
        break;
    }
    case A_TABLE_COPY: { char *t = selection_words(1); if (t) copy_clip(0, t); free(t); break; }
    case A_TRIM_MARGINS: case A_TRIM_SELECTION: {
        struct anchor at = anchor_at(ax + aw / 2, ay + ah / 2);
        if (ptr.drag == D_TRIM) drag_set(D_NONE, 0);
        int sel_on = a == A_TRIM_SELECTION && !trim.selection;
        memset(&trim, 0, sizeof trim);
        if (a == A_TRIM_MARGINS) settings.trim_margins = !settings.trim_margins;
        else { trim.selection = trim.picking = sel_on; settings.trim_margins = 0; if (sel_on) toast(0, "%s", _("Draw a rectangle on the page to trim to selection. Escape cancels.")); }
        drag_cancel(DR_TEXT); pix_flush(); relayout_keep(&at, L_PERSIST);
        break;
    }
    case A_GAL_BROWSE: gallery_open(-1); break;
    case A_GAL_VIEW: if (gal.on && gal.sel >= gal.nitem) gallery_open(gal.sel); break;
    case A_SORT_MENU: {
        /* In VIEW_SORT_NAME, _DATE, _SIZE's order, then Descending. */
        const char *const labels[4] = { _("Name"), _("Date"), _("Size"), _("Descending") };
        int pick = menu_pick(menu_col(2, 0) + 4, 3, labels, 4, 1u << settings.sort | (settings.sort_desc ? 8u : 0));
        if (pick < 0) return;
        if (pick <= 2) settings.sort = pick;
        else settings.sort_desc = !settings.sort_desc;
        changed();
        char want[NAME_MAX + 1] = "";
        int k = gal.on ? gal.sel : gal.nitem + current_page();
        if (k < gal.nitem && k < gallery_layout(-1).count) base_copy_z(want, sizeof want, gal.item[k].name);
        else if (gal.name && k - gal.nitem < gal.nname && gal.name[k - gal.nitem]) base_copy_z(want, sizeof want, gal.name[k - gal.nitem]);
        if (gal.folder && !doc.open) {
            gal_list(gal.dir);
            for (int i = 0; i < gal.nitem; i++) if (!strcmp(gal.item[i].name, want)) gal.sel = i;
            ui.dirty = 1;
        } else if (doc.open && (gal.folder || gal.name)) {
            char path[PATH_MAX];
            base_copy_z(path, sizeof path, doc.path);
            gal_go(path, want, gal.on ? 1 : -1);
        }
        break;
    }
    case A_INFO_PANEL:
        if (settings.sidebar && ui.tab == TAB_INFO) panel_show(PANEL_SIDE, 0);
        else { ui.tab = TAB_INFO; if (!settings.sidebar) panel_show(PANEL_SIDE, 1); ui.dirty = 1; }
        break;
    case A_FOLLOW_LINK: follow_link(ctx.page, ctx.link); break;
    case A_COPY_LINK:
        if (ctx.page >= 0 && ctx.link >= 0 && ctx.link < doc.page[ctx.page].nlink) copy_clip(2, doc.page[ctx.page].link[ctx.link].uri);
        break;
    case A_SAVE: save_named(P_NONE, NULL, NULL, NULL); break;
    case A_SAVE_AS:
        /* TRANSLATORS: o is the key in the file manager; keep it. */
        save_named(P_PDF_SAVE_AS, _("Choose the folder to save the document into (o on it)."),
                   _("Save As, the file's name:"), basename(doc.path));
        break;
    case A_UNDO: case A_REDO:
        if (!pdf_on()) break;
        if (!(pdf.flags & (a == A_UNDO ? VIEW_PDF_CAN_UNDO : VIEW_PDF_CAN_REDO)))
            toast(0, "%s", a == A_UNDO ? _("There is nothing to undo.") : _("There is nothing to redo."));
        else {
            struct job j = job_at(J_PDF_EDIT, -1);
            j.req.op = a == A_UNDO ? VIEW_PDF_UNDO : VIEW_PDF_REDO;
            push_job(&j, 0);
        }
        break;
    case A_ANNOT_OPEN: edit_selected(0); break;
    case A_ANNOT_COPY: { const struct view_annot *s = selected(); if (s && s->contents[0]) copy_clip(0, s->contents); break; }
    case A_ANNOT_DELETE: {
        const struct view_annot *a = selected();
        if (!a) break;
        if (!annot_can(a, 0)) { toast(1, "%s", _("This annotation cannot be deleted.")); break; }
        struct job j = pdf_edit(VIEW_PDF_DELETE, pdf.spage, a->object, a->generation, NULL, 0, NULL);
        push_job(&j, 0); break;
    }
    case A_ANNOT_PROPERTIES: pdf_style_menu(ptr.x / cw, (ptr.y - top) / ch, -1); break;
    default: break;
    }
}

static void handle(int key);
#include "view-pdf-ui.inc"

/* Quit, and the window's close: Okular's Shell::queryClose. Several tabs are
 * asked about first; then each changed document, its tab in front. Cancel
 * stops there, and nothing is lost: what was given up before is still open. */
static void quit_asked(void)
{
    if (tabs.n > 1 && settings.warn_tabs) {
        char text[200];
        snprintf(text, sizeof text, P_("You are about to close %d tab. Are you sure you want to continue?",
                                       "You are about to close %d tabs. Are you sure you want to continue?", tabs.n), tabs.n);
        int r = view_ask(_("Confirm Close"), text,
                         (const char *const[]){ _("Close &Tabs"), _("Close Tabs, &Do Not Warn Again"), _("&Cancel") }, 3, 0, 2, NULL);
        if (r == 2) return;
        if (r == 1) { settings.warn_tabs = 0; state_save(); }
    }
    for (int i = 0; !i || i < tabs.n; i++) { /* without a tab (no memory for one): the document all the same */
        if (tabs.n && i != tabs.current) {
            if (!tab_held(i)) continue;
            tab_switch(i);
            if (i != tabs.current) return;
        }
        if (!pdf_release()) return;
    }
    ui.quit = 1;
}

static void key_doc(int key, int mods)
{
    int shift = mods & KEYS_SHIFT, act = key_action(key, mods);
    if (pdf_on()) {
        if (act == ACT_CANCEL && !mods) {
            if (drag_cancel(DR_DRAW)) { ui.dirty = 1; return; }
            if (pdf.tool) pdf.tool = T_NONE; /* Okular: Esc stops annotating */
            else if (pdf.sobject) select_annot(0, NULL);
            else if (pdf.fobject) pdf.fobject = 0;
            else goto document_keys;
            ui.dirty = 1; return;
        }
        if (act == ACT_DELETE && pdf.sobject) { do_action(A_ANNOT_DELETE, NULL); return; }
        if (pdf.toolbar && !mods && key >= '1' && key <= '9') { choose_tool(key - '0'); return; }
        if (pdf.forms && (act == ACT_NEXT_FIELD || act == ACT_PREV_FIELD)) {
            /* The first field in this direction, unless one follows the focused field. */
            int dir = act == ACT_PREV_FIELD ? -1 : 1, fpage = -1, findex = -1, pick_page = 0, at_focus = 0;
            const struct view_field *pick = NULL;
            focused_field(&fpage, &findex);
            for (int i = dir > 0 ? 0 : doc.pages - 1; i >= 0 && i < doc.pages; i += dir)
                for (int n = doc.page[i].nfield, k = dir > 0 ? 0 : n - 1; k >= 0 && k < n; k += dir) {
                    const struct view_field *f = &doc.page[i].field[k];
                    if (f->readonly || f->type == VIEW_FIELD_OTHER) continue;
                    if (!pick || at_focus) { pick = f; pick_page = i; }
                    at_focus = i == fpage && k == findex;
                }
            if (pick) focus_field(pick_page, pick);
            else toast(0, "%s", _("No fields to fill in yet."));
            return;
        }
        if (pdf.forms && pdf.fobject) {
            int page, index;
            const struct view_field *f = focused_field(&page, &index);
            if (!f) goto document_keys;
            int plain = !(mods & (KEYS_CTRL | KEYS_ALT));
            if (f->type == VIEW_FIELD_TEXT) {
                if (key == '\n' || key == K_F1 + 1) { field_activate(page, index); return; }
                const char *typed = keys_typed(key);
                if (plain && (typed || key == '\b' || key == K_DEL)) {
                    /* Tabbed into, a line edit has its text selected: typing replaces it. */
                    field_activate(page, index);
                    if (prompt.kind == P_PDF_TEXT) ui_edit_reset(&prompt.in.edit, typed);
                    return;
                }
                goto document_keys;
            }
            if (key == ' ' || (key == '\n' && f->type != VIEW_FIELD_CHECKBOX && f->type != VIEW_FIELD_RADIO)) {
                field_activate(page, index);
                return;
            }
            if ((key == K_UP || key == K_DOWN) && (f->type == VIEW_FIELD_COMBO || (f->type == VIEW_FIELD_LIST && !f->multiselect))) {
                /* Qt's combo box: the previous or next option. */
                const struct page *pg = &doc.page[page];
                int cur = -1;
                for (int k = 0; k < f->options; k++) if (pg->option[f->first_option + k].selected) cur = k;
                int next = base_clamp(cur + (key == K_DOWN ? 1 : -1), 0, f->options - 1);
                if (f->options && next != cur && pdf_allow(1) && !f->truncated) {
                    const struct view_option *option = &pg->option[f->first_option + next];
                    const char *values[] = { option->value };
                    if (!option->truncated) field_set(page, f, 1, values);
                }
                return;
            }
        }
    }
document_keys:;
    if (act == ACT_UP && gal_able(0)) { /* Gwenview's Up in View mode: Browse */
        gallery_open(-1);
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
        if (trim.picking) do_action(A_TRIM_SELECTION, NULL);
        else if (find.bar) panel_show(PANEL_FIND, 0);
        else if (table.on && table.guessed) { /* Okular: the guessed dividers first, then the table */
            table.ncols = table.nrows = table.guessed = 0;
            ui.dirty = 1;
        } else if (table.on) drag_cancel(DR_TABLE);
        else if (sel.active || ptr.drag == D_TEXT) drag_cancel(DR_TEXT);
        else if (gal_able(0)) gallery_open(-1); /* Gwenview's Browse, Esc */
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
            do_action(key == K_BOL ? A_FIRST : A_LAST, NULL);
            return;
        }
    }
    switch (key) {
    case ' ': scroll_by(0, 0, shift ? -1 : 1, SCROLL_STEP); break;
    case K_PGDN: scroll_by(0, 0, 1, SCROLL_STEP); break;
    case K_PGUP:
    case '\b': scroll_by(0, 0, -1, SCROLL_STEP); break;
    case K_DOWN: case K_UP: case 'j': case 'J': case 'k': case 'K': {
        if ((key == K_DOWN || key == K_UP) && shift) break; /* Shift+Down is Okular's auto scroll. */
        int steps = key == 'J' ? 10 : key == 'K' ? -10 : key == K_UP || key == 'k' ? -1 : 1;
        scroll_by(0, (int)lround(100 * scale * steps), 0, SCROLL_PAN);
        break;
    }
    case K_LEFT: case 'h': case 'H':
    case K_RIGHT: case 'l': case 'L':
        if (doc.open) {
            int dir = (key == K_LEFT || key == 'h' || key == 'H') ? -1 : 1;
            int steps = (key == 'H' || key == 'L') ? 10 : 1;
            if (doc.full_w > aw) scroll_by((int)lround(20 * scale * steps) * dir, 0, 0, SCROLL_PAN);
            else nav_go(0, pos_point(current_page() + dir * vl_grid(params(), doc.pages).cols, 0, -1));
        }
        break;
    case '<': do_action(A_FONT_DOWN, NULL); break;
    case '>': do_action(A_FONT_UP, NULL); break;
    case '/': do_action(A_FIND, NULL); break;
    }
}

static void cursor_shape(int shape)
{
    if (shape != ui.cursor) {
        ui.cursor = shape;
        screen_cursor(shape);
    }
}

/* Central inclusion for table cells; any overlapping pixel for Area Selection. */
static char *selection_words(int grid)
{
    char *out = NULL;
    size_t size = 0;
    FILE *m = open_memstream(&out, &size);
    if (!m) goto failed;
    int x = grid ? table.x0 : words.x0, y = grid ? table.y0 : words.y0;
    int right = grid ? table.x1 : words.x1, bottom = grid ? table.y1 : words.y1;
    int rows = grid ? table.nrows : 0, cols = grid ? table.ncols : 0;
    struct pixel_rect *boxes = words.n ? calloc((size_t)words.n, sizeof *boxes) : NULL;
    if (words.n && !boxes) goto write_failed;
    for (int k = 0; k < words.n; k++) {
        const struct word *w = &words.w[k];
        if (!w->text) continue;
        struct pixel_rect b = screen_box(w->page, w->x0, w->y0, w->x1, w->y1);
        boxes[k] = (struct pixel_rect){ b.x0 - ax + v.sx, b.y0 - ay + v.sy, b.x1 - ax + v.sx, b.y1 - ay + v.sy };
    }
    for (int r = 0, y0 = y; r <= rows; r++) {
        int y1 = r < rows ? y + (int)lround(table.rows[r] * (bottom - y)) : bottom;
        for (int c = 0, x0 = x; c <= cols; c++) {
            int x1 = c < cols ? x + (int)lround(table.cols[c] * (right - x)) : right;
            const struct word *last = NULL;
            if (c && fputc('\t', m) == EOF) { free(boxes); goto write_failed; }
            for (int k = 0; k < words.n; k++) {
                const struct word *w = &words.w[k];
                if (!w->text) continue;
                struct pixel_rect b = boxes[k];
                int cx = (b.x0 + b.x1) / 2, cy = (b.y0 + b.y1) / 2;
                if (grid ? cx < x0 || cx >= x1 || cy < y0 || cy >= y1 :
                           b.x0 >= x1 || b.x1 <= x0 || b.y0 >= y1 || b.y1 <= y0) continue;
                if (last && fputc(!grid && (last->page != w->page || last->line != w->line) ? '\n' : ' ', m) == EOF) { free(boxes); goto write_failed; }
                if (fputs(w->text, m) == EOF) { free(boxes); goto write_failed; }
                last = w;
            }
            x0 = x1;
        }
        if (grid && fputc('\n', m) == EOF) { free(boxes); goto write_failed; }
        y0 = y1;
    }
    free(boxes);
    if (ferror(m)) goto write_failed;
    if (fclose(m) == 0) return out;
    goto failed;
write_failed: {
    int error = errno ? errno : EIO;
    fclose(m);
    errno = error;
}
failed:
    toast(1, _("Cannot collect the selected text: %s."), strerror(errno));
    free(out);
    return NULL;
}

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

/* Okular's Area Selection popup or guessTableDividers once VIEW_WORDS finishes. */
struct tick { double at; int d; };

static int by_tick(const void *a, const void *b)
{
    const struct tick *x = a, *y = b;
    return x->at < y->at ? -1 : x->at > y->at ? 1 : x->d - y->d;
}

static void words_done(int is_table)
{
    if (!is_table) {
        char title_text[64], title_image[64], search[160];
        struct ui_command it[8];
        int n = 0, w = words.x1 - words.x0, h = words.y1 - words.y0;
        free(words.text);
        words.text = selection_words(0);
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
        drag_cancel(DR_AREA_TOOL);
        do_action(a, NULL);
        ui.dirty = 1;
        return;
    }
    /* The ticks of one direction: the parts' ends (s), the words' ends (t). */
    size_t n = 2 * (size_t)(words.n + 2 * table.nparts + 2);
    struct tick *s = calloc(n, sizeof *s), *t = calloc(n, sizeof *t);
    table.ncols = table.nrows = 0;
    for (int axis = 0; s && t && axis < 2; axis++) {
        int ns = 0, nt = 0, *count = axis ? &table.nrows : &table.ncols, from = axis ? table.y0 : table.x0;
        double *lines = axis ? table.rows : table.cols, size = axis ? table.y1 - table.y0 : table.x1 - table.x0;
        for (int k = 0; k < table.nparts; k++) {
            s[ns++] = (struct tick){ (table.part[k][axis] - from) / size, +1 };
            s[ns++] = (struct tick){ (table.part[k][axis + 2] - from) / size, -1 };
        }
        for (int k = 0; k < words.n; k++) {
            const struct word *w = &words.w[k];
            struct pixel_rect b = screen_box(w->page, w->x0, w->y0, w->x1, w->y1);
            int x0 = b.x0 - ax + v.sx, x1 = b.x1 - ax + v.sx;
            int y0 = b.y0 - ay + v.sy, y1 = b.y1 - ay + v.sy;
            int cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
            if (cx < table.x0 || cx >= table.x1 || cy < table.y0 || cy >= table.y1 || !w->text || !w->text[0]) continue;
            t[nt++] = (struct tick){ ((axis ? y0 : x0) - from) / size, +1 };
            t[nt++] = (struct tick){ ((axis ? y1 : x1) - from) / size, -1 };
        }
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
    free(s); free(t);
    ui.dirty = 1;
    /* To the primary selection on release (Okular's QClipboard::Selection). */
    char *text = selection_words(1);
    if (text) copy_clip(1, text);
    free(text);
}

/* The magnifier: around the pointer, the page under it at ten times. */
static void magnify(const struct pointer_event *e)
{
    if (e) {
        int X = e->x, Y = e->y;
        double px, py;
        int page = page_point(X, Y, PAGE_HIT, &px, &py), sx = 0, sy = 0, w = mag.w / 2, h = mag.h / 2;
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
        ui.dirty = 1;
        if (page < 0) return;
        mag.page = page; mag.px = px; mag.py = py; mag.seq++;
    }
    if (ptr.drag != D_MAG || mag.asked || mag.page < 0) return;
    double z = MAG_SCALE * z100, ix, iy;
    vl_point(VL_TO_ITEM, v.rotate, doc.pw[mag.page], doc.ph[mag.page], z, mag.px, mag.py, &ix, &iy);
    int turned = v.rotate == 90 || v.rotate == 270;
    float rw = turned ? doc.ph[mag.page] : doc.pw[mag.page], rh = turned ? doc.pw[mag.page] : doc.ph[mag.page];
    int W_ = (int)(rw * z + .5), H_ = (int)(rh * z + .5);
    int x0 = (int)lround(ix) - mag.w / 2, y0 = (int)lround(iy) - mag.h / 2;
    int cx0 = base_clamp(x0, 0, W_ - 1), cy0 = base_clamp(y0, 0, H_ - 1);
    int cx1 = base_clamp(x0 + mag.w, 1, W_), cy1 = base_clamp(y0 + mag.h, 1, H_);
    if (cx1 <= cx0 || cy1 <= cy0) return;
    struct job j = job_at(J_MAGNIFY, mag.page);
    j.req.zoom = (float)z;
    j.req.x = cx0; j.req.y = cy0; j.req.w = cx1 - cx0; j.req.h = cy1 - cy0;
    j.tx = cx0 - x0; j.ty = cy0 - y0; j.seq = mag.seq;
    push_job(&j, 1); mag.asked = 1;
}

static void gal_size(int size) { settings.thumbnail_size = base_clamp(size, GAL_SIZE_MIN, GAL_SIZE_MAX); gallery_layout(1); changed(); }

static void drag_rectangle(const struct pointer_event *e, int release)
{
    rsel.x1 = base_clamp(e->x, ax, ax + aw) - ax + v.sx;
    rsel.y1 = base_clamp(e->y, ay, ay + ah) - ay + v.sy;
    ui.dirty = 1;
    if (release) {
        /* The rectangle let go (pageview.cpp mouseReleaseEvent): <= 8x8 is nothing. */
        drag_set(D_NONE, 0);
        struct pixel_rect b = { rsel.x0 < rsel.x1 ? rsel.x0 : rsel.x1, rsel.y0 < rsel.y1 ? rsel.y0 : rsel.y1, rsel.x0 < rsel.x1 ? rsel.x1 : rsel.x0, rsel.y0 < rsel.y1 ? rsel.y1 : rsel.y0 };
        int x0 = b.x0, y0 = b.y0, x1 = b.x1, y1 = b.y1;
        int tool = settings.tool;
        if (x1 - x0 <= 8 && y1 - y0 <= 8) drag_cancel(DR_AREA_TOOL);
        else if (tool == TOOL_ZOOM) {
            double zoom = fmin(aw / (double)(x1 - x0 > 0 ? x1 - x0 : 1), ah / (double)(y1 - y0 > 0 ? y1 - y0 : 1));
            double nx = (x0 + x1) / (2.0 * (doc.full_w > 0 ? doc.full_w : 1)), ny = (y0 + y1) / (2.0 * (doc.full_h > 0 ? doc.full_h : 1));
            double f = zoom_now();
            if (f <= VL_ZOOM_MAX || zoom <= 1) f *= zoom;
            v.mode = VL_FIXED; v.zoom = fmin(fmax(f, VL_ZOOM_MIN), VL_ZOOM_MAX);
            layout();
            v.sx = (int)(nx * doc.full_w) - aw / 2; v.sy = (int)(ny * doc.full_h) - ah / 2;
            clamp_scroll(); ui.follow_thumbs = 1; changed();
        } else if (tool == TOOL_TABLE || tool == TOOL_AREA) {
            drag_cancel(DR_WORDS | (tool == TOOL_TABLE ? DR_TABLE : 0));
            words.purpose = tool == TOOL_TABLE ? 2 : 1;
            words.x0 = x0; words.y0 = y0; words.x1 = x1; words.y1 = y1;
            if (tool == TOOL_TABLE) { table.on = 1; table.x0 = x0; table.y0 = y0; table.x1 = x1; table.y1 = y1; }
            for (int i = 0; i < doc.pages; i++) {
                const struct vl_item *it = &doc.item[i];
                if (it->hidden) continue;
                struct pixel_rect part = intersect((struct pixel_rect){x0, y0, x1, y1},
                    (struct pixel_rect){it->x, it->y, it->x + it->w, it->y + it->h});
                int ix0 = part.x0, iy0 = part.y0, ix1 = part.x1, iy1 = part.y1;
                if (ix0 >= ix1 || iy0 >= iy1) continue;
                if (tool == TOOL_TABLE && table.nparts < 16) {
                    int *tp = table.part[table.nparts];
                    table.item[table.nparts] = *it; table.part_page[table.nparts++] = i;
                    tp[0] = ix0; tp[1] = iy0; tp[2] = ix1; tp[3] = iy1;
                }
                if (!doc.page[i].text) continue;
                double ax_, ay_, bx_, by_;
                vl_point(VL_TO_PAGE, v.rotate, doc.pw[i], doc.ph[i], it->zoom, ix0 - it->x + it->ox, iy0 - it->y + it->oy, &ax_, &ay_);
                vl_point(VL_TO_PAGE, v.rotate, doc.pw[i], doc.ph[i], it->zoom, ix1 - it->x + it->ox, iy1 - it->y + it->oy, &bx_, &by_);
                struct job j = job_at(J_WORDS, i);
                j.tx = (int)words_round;
                j.req.ax = (float)fmin(ax_, bx_); j.req.ay = (float)fmin(ay_, by_);
                j.req.bx = (float)fmax(ax_, bx_); j.req.by = (float)fmax(ay_, by_);
                if (push_job(&j, 0) == 0) words.pending++;
            }
            if (!words.pending) words_done(tool == TOOL_TABLE);
        }
    }
}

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
        if (!ptr.button || e->button != ptr.button || (drag_flags[ptr.drag] & DF_PERSIST)) return;
        if (ptr.drag == D_TEXT) sel.started = sel.final = 0;
        else if (ptr.drag == D_SELECT) { pdf.bx = pdf.ax; pdf.by = pdf.ay; }
        else if (ptr.drag == D_RECT) drag_cancel(DR_AREA_TOOL);
        if (drag_flags[ptr.drag] & DF_PDF) drag_cancel(DR_SELECT);
        else if (ptr.drag == D_SCROLL) drag_cancel(DR_SCROLL);
        else drag_set(D_NONE, 0);
        ui.dirty = 1;
        return;
    }
    enum input_owner owner = input_owner();
    if (owner == INPUT_PRESENTATION) {
        int y_top = screen_window_top();
        if (e->wheel) {
            for (int k = 0, n = base_clamp(abs(e->wheel), 0, 3); k < n; k++) nav_go(NAV_SLIDE, (struct pos){ .page = pres.page + (e->wheel > 0 ? -1 : 1) });
            return;
        }
        if (e->hwheel) return;
        int side = W / 16, y0 = y_top + 4;
        int ring_hit = side >= 8 && base_monotonic() < pres.overlay_until &&
                       e->x >= W - side - 4 && e->x < W - 4 && e->y >= y0 && e->y < y0 + side;
        if (!e->button) {
            if (pres.bar && e->y > y_top + ch + 1) { pres.bar = 0; ui.dirty = 1; }
            else if (!pres.bar && e->y >= y_top && e->y <= y_top + 1) { pres.bar = 1; ui.dirty = 1; }
            else if ((e->buttons & 1) && ring_hit) goto ring;
            return;
        }
        if (e->pressed) {
            int id = pres.bar ? ui_hit_at(e->col, e->row) : -1;
            pres.press = 0; pres.press_link = -1;
            if (id >= HIT_PRES && id <= HIT_PRES + 4 && e->button == BTN_LEFT) {
                if (id == HIT_PRES + 0 || id == HIT_PRES + 2) nav_go(NAV_SLIDE, (struct pos){ .page = pres.page + (id == HIT_PRES ? -1 : 1) });
                else if (id == HIT_PRES + 1) do_action(A_GOTO, NULL);
                else if (id == HIT_PRES + 3) { pres.playing = !pres.playing; pres.next_at = pres.playing ? base_monotonic() + PRES_ADVANCE : 0; ui.dirty = 1; }
                else nav_go(NAV_LEAVE_SLIDES, (struct pos){0});
                return;
            }
            if (e->button == BTN_LEFT) {
                if ((pres.press_link = link_at(e->x, e->y, NULL)) >= 0) return;
                if (ring_hit) goto ring;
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
                if (to >= 0) nav_go(NAV_SLIDE, (struct pos){ .page = to });
            }
        }
        if (pres.press) { nav_go(NAV_SLIDE, (struct pos){ .page = pres.page + pres.press }); pres.press = 0; }
        return;
ring: {
            int x = e->x - (W - side - 4) - side / 2, y = side / 2 - (e->y - y0);
            if (x || y) nav_go(NAV_SLIDE, (struct pos){ .page = (int)((0.5 + 0.5 * atan2(-x, -y) / M_PI) * (doc.pages - 1) + 0.5) });
        }
        return;
    }
    int mods = keys_modifiers(), page, id = ui_hit_at(e->col, e->row);
    int in_area = e->x >= ax && e->x < ax + aw && e->y >= ay && e->y < ay + ah;
    int motion = !e->button && !e->wheel && !e->hwheel && !e->gesture;
    double px, py;
    ptr.x = e->x; ptr.y = e->y;
    if (!in_area || prompt.kind || list.kind || gal.on) cursor_shape(CURSOR_ARROW);
    /* The focused line editor owns its own standard UI drag. */
    enum input_owner editor = prompt.in.edit.dragging ? INPUT_PROMPT : find.in.edit.dragging ? INPUT_FIND : INPUT_DOC;
    if (editor != INPUT_DOC) {
        if (motion || (e->button == BTN_LEFT && !e->pressed))
            modal_input(editor, &(struct ui_input){ .key = K_POINTER, .mods = mods, .pointer.event = e,
                .pointer_kind = motion ? UI_POINTER_MOTION : UI_POINTER_RELEASE });
        return;
    }
    int prompt_owner = owner == INPUT_CONFIRM || owner == INPUT_PROMPT;
    if (e->pressed && (e->button == BTN_LEFT || e->button == BTN_MIDDLE) &&
        (prompt_owner ? owner == INPUT_PROMPT && id == HIT_PROMPT_INPUT && e->row == nrows - 1 :
         owner != INPUT_LIST && find.bar && id == HIT_FIND_INPUT && (ptr.drag == D_NONE || (drag_flags[ptr.drag] & DF_PERSIST)))) {
        do_action(id, e);
        return;
    }
    if (prompt_owner) return;
    if (owner == INPUT_LIST) {
        if (e->pressed && e->button == BTN_LEFT && id >= HIT_LIST && id < HIT_LIST + 2) do_action(id, e);
        else if (e->wheel || id >= HIT_LINE) {
            enum ui_pointer_kind kind = e->wheel ? UI_POINTER_SCROLL : !e->pressed || e->button != BTN_LEFT ? UI_POINTER_NONE :
                                        e->clicks == 2 ? UI_POINTER_DOUBLE : UI_POINTER_CLICK;
            modal_input(owner, &(struct ui_input){ .pointer_kind = kind, .pointer = { .event = e, .hit = id } });
        }
        return;
    }
    struct scroll_model model = scroll_model(NULL, 0);
    struct ui_scrollbar_geom g = model.bar;
    int in_sb = scroll_w > 0 && e->x >= ax + aw && e->x < ax + aw + scroll_w && e->y >= ay && e->y < ay + ah;
    if ((in_sb && g.max > 0) != sb.hover) { sb.hover = in_sb && g.max > 0; ui.dirty = 1; }
    if (ptr.drag == D_SCROLL) {
        cursor_shape(CURSOR_ARROW);
        if (motion || release) scroll_model(&model, ui_scrollbar_drag_move(&sb.drag, &g, e->y));
        if (release) { drag_cancel(DR_SCROLL); ui.dirty = 1; state_save(); }
        return;
    }
    if (in_sb) {
        cursor_shape(CURSOR_ARROW);
        if (e->wheel && g.max > 0) {
            if (!gal.on) goto document_wheel;
            scroll_model(&model, model.pos - model.cell * e->wheel);
            return;
        }
        if (ptr.drag == D_RIGHT && e->button == BTN_RIGHT && !e->pressed) { drag_set(D_NONE, 0); return; }
        if (ptr.drag == D_NONE || ptr.drag == D_RIGHT || (drag_flags[ptr.drag] & DF_PERSIST)) {
            if (e->button == BTN_LEFT && e->pressed && g.max > 0) {
                enum drag_mode resume = (drag_flags[ptr.drag] & DF_PERSIST) ? ptr.drag : D_NONE;
                int np = ui_scrollbar_drag_begin(&sb.drag, &g, e->y, model.pos);
                drag_set(D_SCROLL, BTN_LEFT); ptr.saved_drag = resume; scroll_model(&model, np); ui.dirty = 1;
            }
            return;
        }
    }
    if (gal.on) {
        struct gallery_layout gl = gallery_layout(-1);
        if (e->gesture == GESTURE_PINCH) { if (e->scale > 0) gal_size((int)lround(settings.thumbnail_size * e->scale)); return; }
        if (e->wheel) {
            /* Ctrl: the thumbnails' size, 4 pixels a step (thumbnailview.cpp). */
            if (mods & KEYS_CTRL) gal_size(settings.thumbnail_size + GAL_WHEEL * e->wheel);
            else scroll_model(&model, model.pos - gl.h * e->wheel);
            ui.dirty = 1; return;
        }
        if (e->pressed && e->button == BTN_LEFT) {
            if (in_area && e->x - ax < gl.cols * gl.w) {
                int k = (e->y - ay + gal.top) / gl.h * gl.cols + (e->x - ax) / gl.w;
                if (k < gl.count) { gal.sel = k; ui.focus = FOCUS_DOC; if (e->clicks == 2) gallery_open(k); ui.dirty = 1; }
            } else if ((id >= HIT_GAL_SMALLER && id <= HIT_MODE + 1) || (id >= HIT_MENU && id < HIT_MENU + MENUS)) do_action(id, e);
        }
        return;
    }
    switch (ptr.drag) {
    case D_SPLIT:
        if (motion || release) {
            struct anchor a = anchor_at(ax + aw / 2, ay + ah / 2);
            settings.side_width = base_clamp((int)lround((e->x - ptr.split_offset) / scale), 90, 600);
            relayout_keep(&a, L_GEOMETRY | L_REFLOW | L_PERSIST);
        }
        if (release) { drag_set(D_NONE, 0); state_save(); }
        return;
    case D_TRIM:
        if (motion || release) { page_point(e->x, e->y, trim.page, &trim.xb, &trim.yb); ui.dirty = 1; }
        if (release) {
            drag_set(D_NONE, 0);
            if (page_point(e->x, e->y, PAGE_HIT, &px, &py) != trim.page || fabs(trim.xa - trim.xb) < 1 || fabs(trim.ya - trim.yb) < 1) return;
            trim.box = (struct vl_crop){ fmin(trim.xa, trim.xb) / doc.pw[trim.page], fmin(trim.ya, trim.yb) / doc.ph[trim.page],
                                         fmax(trim.xa, trim.xb) / doc.pw[trim.page], fmax(trim.ya, trim.yb) / doc.ph[trim.page] };
            struct anchor a = anchor_at(ax + aw / 2, ay + ah / 2);
            trim.picking = 0; pix_flush(); relayout_keep(&a, L_PERSIST); ui.toast[0] = 0;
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
            int text_drag = ptr.drag == D_TEXT && sel.started;
            int k = text_drag ? -1 : link_at(e->x, e->y, &page);
            int follow = k >= 0 && k == ptr.press_link && page == ptr.press_page && ptr.moved < 10 * scale;
            drag_set(D_NONE, 0);
            if (text_drag) {
                sel.final = sel.pending || sel.round || sel.waiting;
                if (!sel.final) copy_clip(1, NULL);
            } else if (follow) follow_link(page, k);
        } else if (motion && ptr.drag == D_PAN) {
            int dx = e->x - ptr.last_x, dy = e->y - ptr.last_y;
            ptr.moved += abs(dx) + abs(dy); ptr.last_x = e->x; ptr.last_y = e->y;
            scroll_by(-dx, -dy, 0, SCROLL_PAN);
        } else if (motion) {
            if (!sel.started && abs(e->x - ptr.press_x) + abs(e->y - ptr.press_y) > 5 * scale) sel.started = 1;
            int i = sel.started ? page_point(e->x, e->y, PAGE_NEAREST, &px, &py) : -1;
            if (i >= 0) { sel.pb = i; sel.xb = px; sel.yb = py; sel.mode = VIEW_SELECT_CHARS; sel.pending = 1; }
        }
        return;
    case D_MAG:
        if (motion) magnify(e);
        else if (release) { drag_set(D_NONE, 0); ui.dirty = 1; }
        return;
    case D_RECT:
        if (e->wheel || e->hwheel || e->gesture || (e->button && e->button != ptr.button)) return;
        drag_rectangle(e, release);
        return;
    case D_SELECT: case D_DRAW: case D_LINE: case D_POLYGON:
        if (drag_flags[ptr.drag] & DF_PERSIST) {
            /* A pending vertex must not swallow the controls above the page. */
            if (e->button && e->pressed && id >= 0) goto document_pointer;
            if ((e->button && !in_area) || (!e->button && e->x == -1 && e->y == -1)) { ui.dirty = 1; return; }
        }
        if (e->wheel || e->hwheel || e->gesture) goto document_pointer;
        page_point(e->x, e->y, pdf.dpage, &pdf.bx, &pdf.by);
        int m = abs(e->x - ptr.press_x), dy = abs(e->y - ptr.press_y);
        if (dy > m) m = dy;
        if (m > ptr.moved) ptr.moved = m;
        if (!e->button) {
            if (ptr.drag == D_DRAW && pdf.tool == T_INK && pdf.npts) {
                double lx, ly, X, Y;
                to_screen(pdf.dpage, pdf.pts[2 * pdf.npts - 2], pdf.pts[2 * pdf.npts - 1], &lx, &ly);
                to_screen(pdf.dpage, pdf.bx, pdf.by, &X, &Y);
                if (fabs(X - lx) + fabs(Y - ly) >= 2) {
                    if (pdf.npts == VIEW_PDF_POINTS) {
                        for (int k = 1; k < VIEW_PDF_POINTS / 2; k++) {
                            pdf.pts[2 * k] = pdf.pts[4 * k]; pdf.pts[2 * k + 1] = pdf.pts[4 * k + 1];
                        }
                        pdf.npts /= 2;
                    }
                    pdf.pts[2 * pdf.npts] = (float)pdf.bx;
                    pdf.pts[2 * pdf.npts++ + 1] = (float)pdf.by;
                }
            }
            ui.dirty = 1; return;
        }
        if (e->button != BTN_LEFT) { ui.dirty = 1; return; }
        if (e->pressed) {
            if (drag_flags[ptr.drag] & DF_PERSIST) {
                double bx = pdf.bx, by = pdf.by, fx, fy;
                constrained(&bx, &by);
                int line = ptr.drag == D_LINE;
                /* Okular's polygon closes by a click on its first corner. */
                to_screen(pdf.dpage, pdf.pts[0], pdf.pts[1], &fx, &fy);
                if (line || (pdf.npts >= 3 && fabs(e->x - fx) <= 8 * scale && fabs(e->y - fy) <= 8 * scale)) {
                    drag_set(D_NONE, 0);
                    if (line) { pdf.npts = 2; memcpy(pdf.pts, (float[]){ pdf.ax, pdf.ay, bx, by }, 4 * sizeof *pdf.pts); }
                    struct job j = pdf_edit(VIEW_PDF_CREATE, pdf.dpage, line ? T_LINE : T_POLYGON, 0, NULL, 0, NULL);
                    push_job(&j, 0); pdf.npts = 0; ui.dirty = 1; return;
                }
                if (pdf.npts < VIEW_PDF_POINTS) {
                    pdf.pts[2 * pdf.npts] = (float)bx; pdf.pts[2 * pdf.npts++ + 1] = (float)by;
                }
                pdf.ax = bx; pdf.ay = by;
            }
            ui.dirty = 1; return;
        }
        if (ptr.drag == D_SELECT) {
            drag_set(D_NONE, 0);
            const struct view_annot *a = selected();
            if (!a || ptr.moved < 3 * scale) { ui.dirty = 1; return; }
            struct view_rect r = annot_bounds(a, 1);
            struct job j = pdf_edit(VIEW_PDF_MOVE, pdf.dpage, a->object, a->generation, &r, 0, NULL);
            push_job(&j, 0); pdf.pending = 1; pdf.pending_rect = r;
        } else if (ptr.drag == D_DRAW) {
            drag_set(D_NONE, 0);
            if (pdf.tool) {
                int tool = pdf.tool, moved = ptr.moved >= 3 * scale;
                const struct tool *t = &tools[tool];
                double bx = pdf.bx, by = pdf.by;
                constrained(&bx, &by);
                int centered = !moved || tool == T_POPUP ? t->click_half : 0;
                struct view_rect box = { (float)(pdf.ax - centered), (float)(pdf.ay - centered),
                    (float)(centered ? pdf.ax + centered : bx), (float)(centered ? pdf.ay + centered : by), 0 };
                int markup = t->gesture & TOOL_MARKUP;
                if (tool == T_LINE) {
                    if (!moved) { drag_set(D_LINE, 0); ui.dirty = 1; return; }
                    pdf.npts = 2; memcpy(pdf.pts, (float[]){ pdf.ax, pdf.ay, bx, by }, 4 * sizeof *pdf.pts);
                }
                if (tool == T_POPUP || (tool == T_INK ? pdf.npts >= 2 : moved || centered)) {
                    struct job j = pdf_edit(VIEW_PDF_CREATE, pdf.dpage, tool, 0,
                                            t->gesture & (TOOL_POINTS | TOOL_MARKUP) ? NULL : &box, 0, NULL);
                    if (markup) { j.req.ax = box.x0; j.req.ay = box.y0; j.req.bx = box.x1; j.req.by = box.y1; }
                    if (t->question) {
                        pdf_text_ask(_(t->question), "", &(struct ui_edit_spec){ .flags = UI_EDIT_SHIFT_ENTER,
                                                                                 .max_bytes = VIEW_TEXT - 1 }, &j);
                    } else push_job(&j, 0);
                } else if (t->question) toast(0, "%s", _("Drag to place the text's corners."));
                pdf.npts = 0;
            }
        }
        ui.dirty = 1; return;
    default: break;
    }
    if (pdf_on() && in_area && e->pressed && e->button == BTN_LEFT && id < 0) {
        int i = page_point(e->x, e->y, PAGE_HIT, &px, &py);
        /* The fields first: Okular's widgets are over the page. */
        int f = pdf.forms && i >= 0 ? pdf_hit(i, px, py, 1) : -1;
        if (f >= 0) { ui.focus = FOCUS_DOC; field_activate(i, f); ui.dirty = 1; return; }
        if (pdf.tool) {
            ui.focus = FOCUS_DOC; select_annot(0, NULL);
            if (pdf_allow(0) && i >= 0) {
                pdf.dpage = i; pdf.ax = pdf.bx = px; pdf.ay = pdf.by = py;
                ptr.press_x = e->x; ptr.press_y = e->y; ptr.moved = pdf.npts = 0;
                drag_set(pdf.tool == T_POLYGON ? D_POLYGON : D_DRAW, BTN_LEFT);
                if (pdf.tool == T_POLYGON || pdf.tool == T_INK) { pdf.pts[0] = (float)px; pdf.pts[1] = (float)py; pdf.npts = 1; }
            }
            ui.dirty = 1; return;
        }
        if (settings.tool == TOOL_BROWSE) {
            int h = 0, annot_page = i, k = -1;
            const struct view_annot *sel_a = pdf.sobject ? selected() : NULL;
            if (sel_a && annot_can(sel_a, AN_RESIZE)) {
                struct view_rect r = annot_bounds(sel_a, 0);
                for (int j = 0; j < 8; j++) {
                    int fl = handles[j];
                    double sx, sy;
                    handle_point(pdf.spage, r, fl, &sx, &sy);
                    if (fabs(e->x - sx) <= 5 * scale + 1 && fabs(e->y - sy) <= 5 * scale + 1) { h = fl; break; }
                }
            }
            if (h) { annot_page = pdf.spage; k = (int)(sel_a - doc.page[pdf.spage].annot); }
            else if (i >= 0) k = pdf_hit(i, px, py, 0);
            if (k >= 0) {
                const struct view_annot *a = &doc.page[annot_page].annot[k];
                ui.focus = FOCUS_DOC; select_annot(annot_page, a);
                if (e->clicks >= 2) { edit_selected(0); ui.dirty = 1; return; }
                if (annot_can(a, h ? AN_RESIZE : AN_MOVE)) {
                    drag_set(D_SELECT, BTN_LEFT); pdf.dpage = annot_page; pdf.handle = h; pdf.orig = annot_bounds(a, 0);
                    page_point(e->x, e->y, annot_page, &pdf.ax, &pdf.ay);
                    pdf.bx = pdf.ax; pdf.by = pdf.ay; ptr.press_x = e->x; ptr.press_y = e->y; ptr.moved = 0;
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
            int step = 3 * ch * (mods & KEYS_SHIFT ? 10 : 1);
            scroll_by(step * e->hwheel, -step * e->wheel, (e->wheel < 0) - (e->wheel > 0), SCROLL_EDGE_WHEEL);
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
            drag_rectangle(e, 0); return;
        }
        cursor_shape(settings.tool == TOOL_TEXT && in_area && !list.kind && !prompt.kind &&
                     page_point(e->x, e->y, PAGE_HIT, &px, &py) >= 0 ? CURSOR_TEXT : CURSOR_ARROW);
        return;
    }
    if (ptr.drag == D_RIGHT && release) {
        drag_set(D_NONE, 0);
        if (!in_area || !doc.open || abs(e->x - ptr.press_x) + abs(e->y - ptr.press_y) >= 10 * scale) return;
        int ak = -1, ap = -1;
        if (pdf_on() && settings.tool == TOOL_BROWSE && !pdf.tool && (ap = page_point(e->x, e->y, PAGE_HIT, &px, &py)) >= 0)
            ak = pdf_hit(ap, px, py, 0);
        if (ak >= 0) {
            const struct view_annot *a = &doc.page[ap].annot[ak];
            select_annot(ap, a);
            struct ui_command it[4];
            int n = 0;
            it[n++] = (struct ui_command){ .name = _("Open Pop-up Note"), .id = A_ANNOT_OPEN };
            if (a->contents[0]) it[n++] = (struct ui_command){ .name = _("Copy Text to Clipboard"), .id = A_ANNOT_COPY };
            it[n++] = (struct ui_command){ .name = _("Delete"), .id = A_ANNOT_DELETE, .shortcut = "Del" };
            it[n++] = (struct ui_command){ .name = _("Properties"), .id = A_ANNOT_PROPERTIES };
            do_action(run_menu(e->col, e->row, it, n), NULL);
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
            if (n) do_action(run_menu(e->col, e->row, it, n), NULL);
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
        } else if (k == 1) bookmark_set(bpage, NULL);
        ui.dirty = 1; return;
    }
    if (e->button == BTN_LEFT && id >= 0) { do_action(id, e); return; }
    if (e->button == BTN_MIDDLE && id >= HIT_DOCUMENT_TAB && id < HIT_DOCUMENT_TAB + TABS_MAX) { tab_close(id - HIT_DOCUMENT_TAB); return; }
    if (!in_area || !doc.open) return;
    if (trim.picking && e->button == BTN_LEFT) {
        int i = page_point(e->x, e->y, PAGE_HIT, &px, &py);
        if (i >= 0) { drag_set(D_TRIM, BTN_LEFT); trim.page = i; trim.xa = trim.xb = px; trim.ya = trim.yb = py; }
        return;
    }
    int t = settings.tool;
    if (t == TOOL_ZOOM && e->button == BTN_RIGHT) { do_action(A_ZOOM_OUT, NULL); return; }
    if (e->button == BTN_LEFT && (t == TOOL_ZOOM || t == TOOL_AREA || (t == TOOL_TABLE && !table.on))) {
        drag_set(D_RECT, BTN_LEFT); rsel.x0 = e->x - ax + v.sx; rsel.y0 = e->y - ay + v.sy;
        drag_rectangle(e, 0); return;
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
        do_action(run_menu(e->col, e->row + 1, it, 1), NULL); return;
    }
    if (t == TOOL_MAGNIFIER && e->button != BTN_MIDDLE) {
        drag_set(D_MAG, e->button);
        mag.w = (int)lround(MAG_W * scale); mag.h = (int)lround(MAG_H * scale);
        free(mag.px_buf); mag.px_buf = malloc(sizeof *mag.px_buf * (size_t)mag.w * (size_t)mag.h);
        mag.done_seq = -1; mag.page = -1;
        if (!mag.px_buf) drag_set(D_NONE, 0);
        else magnify(e);
        return;
    }
    if (e->button == BTN_MIDDLE) { drag_set(D_MIDDLE, BTN_MIDDLE); ptr.last_y = e->y; return; }
    if (e->button == BTN_RIGHT) { ptr.press_x = e->x; ptr.press_y = e->y; drag_set(D_RIGHT, BTN_RIGHT); return; }
    if (e->button == BTN_LEFT) {
        ptr.press_link = link_at(e->x, e->y, &ptr.press_page);
        ptr.press_x = ptr.last_x = e->x; ptr.press_y = ptr.last_y = e->y; ptr.moved = 0;
        if (t == TOOL_BROWSE) { drag_set(D_PAN, BTN_LEFT); return; }
        int i = page_point(e->x, e->y, PAGE_HIT, &px, &py);
        if (e->clicks >= 2 && i >= 0) {
            /* A double click selects a word, a triple one a line (Okular's Text Selection). */
            sel.pa = sel.pb = i; sel.xa = sel.xb = px; sel.ya = sel.yb = py;
            sel.mode = e->clicks == 2 ? VIEW_SELECT_WORDS : VIEW_SELECT_LINES;
            sel.pending = sel.final = 1; return;
        }
        drag_cancel(DR_TEXT);
        if (i >= 0) { drag_set(D_TEXT, BTN_LEFT); sel.started = 0; sel.pa = sel.pb = i; sel.xa = sel.xb = px; sel.ya = sel.yb = py; }
    }
}
static void handle(int key)
{
    if (key == K_REPAINT) { ui.dirty = 1; return; }
    if (key == K_SHOWN) { relayout_keep(NULL, L_GEOMETRY | L_REFLOW | L_TOP_LEFT); return; }
    if (key == K_POINTER) { pointer(pointer_last()); return; }
    int mods = keys_modifiers(), act = key_action(key, mods);
    if (act == ACT_QUIT) {
        ui_command_invoke(&view_commands, A_QUIT);
        if (key == K_CLOSE && !ui.quit) key_close_kept();
        return;
    }
    enum input_owner owner = input_owner();
    if (owner == INPUT_PRESENTATION) {
        if (act == ACT_CANCEL) { if (pres.bar) { pres.bar = 0; ui.dirty = 1; } else nav_go(NAV_LEAVE_SLIDES, (struct pos){0}); return; }
        if (act == ACT_BACK || act == ACT_FORWARD) { nav_go(act == ACT_BACK ? -1 : 1, (struct pos){0}); nav_go(NAV_SLIDE, (struct pos){ .page = current_page() }); return; }
        if ((mods & (KEYS_CTRL | KEYS_ALT)) && !(mods == KEYS_CTRL && (key == K_BOL || key == K_EOL))) return;
        static const struct { int key, step; } slides[] = {
            { K_LEFT, -1 }, { '\b', -1 }, { K_PGUP, -1 }, { K_UP, -1 },
            { K_RIGHT, 1 }, { ' ', 1 }, { K_PGDN, 1 }, { K_DOWN, 1 },
        };
        int page = key == K_BOL ? 0 : key == K_EOL ? doc.pages - 1 : -1;
        for (size_t k = 0; k < sizeof slides / sizeof *slides; k++)
            if (key == slides[k].key) { page = base_clamp(pres.page + slides[k].step, 0, doc.pages - 1); break; }
        if (page >= 0) nav_go(NAV_SLIDE, (struct pos){ .page = page });
        else if (key == 'b' || key == 'B') { pres.black = !pres.black; ui.dirty = 1; }
        return;
    }
    int typing = owner == INPUT_FIND || (owner == INPUT_PROMPT && !(prompt_edit.flags & UI_EDIT_PASSWORD));
    ime_set_focus(typing);
    struct ui_input edit_input = ui_input_decode(key, mods, 0);
    /* Keep global modified shortcuts out of the find editor, except IME/clipboard keys. */
    int edit_action = act == ACT_COPY || act == ACT_CUT || act == ACT_PASTE || act == ACT_SELECT_ALL;
    int find_editable = owner == INPUT_FIND && (!(mods & (KEYS_CTRL | KEYS_ALT)) || mods & KEYS_ALTGR ||
        edit_action || key == K_CTRL_SPACE || key == K_ACT_IME_CN || key == K_ACT_IME_RAW || key == K_ACT_IME_WIDTH ||
        (key >= K_CTRL_0 && key <= K_CTRL_0 + 9) || (ime_mode() == IME_MODE_CN && ime_width_key(key, mods)));
    if ((owner == INPUT_PROMPT || find_editable) && modal_input(owner, &edit_input)) return;
    if (trim.picking && act == ACT_CANCEL && owner != INPUT_CONFIRM) { do_action(A_TRIM_SELECTION, NULL); return; }
    if (act == ACT_HELP) {
        cursor_shape(CURSOR_ARROW);
        struct ui_command_set help = view_commands; help.arg = NULL;
        if (ui_command_help(&help, _("View keys")) == ACT_QUIT) ui_command_invoke(&view_commands, A_QUIT);
        ui.dirty = 1; return;
    }
    if (owner == INPUT_CONFIRM || owner == INPUT_PROMPT || (owner == INPUT_FIND && edit_action)) goto handle_bottom;
    if (owner == INPUT_LIST) { modal_input(owner, &(struct ui_input){ .key = key, .mods = mods }); return; }
    if (gal.on && owner != INPUT_FIND) {
        struct gallery_layout g = gallery_layout(-1);
        int n = g.count, cols = g.cols, rows = ah / g.h > 0 ? ah / g.h : 1, list_act = key_list_action(key, mods);
        if (list_act == ACT_UP) {
            char dir[PATH_MAX];
            const char *path = gal.folder ? gal.dir : doc.path, *want = basename(path);
            if (*want && base_path_parent(path, dir, sizeof dir) == 0) gal_go(dir, want, 1);
            return;
        }
        if (mods & (KEYS_CTRL | KEYS_ALT)) goto global_keys;
        if (list_act == ACT_CANCEL) return;
        if (key == '\n') { gallery_open(gal.sel); return; }
        struct ui_list grid = { .area = { 0, 0, cols, rows }, .layout = UI_LIST_ROW_GRID,
                                .columns = cols, .count = n, .selected = gal.sel };
        if (!ui_list_step(&grid, &(struct ui_input){ .key = key })) goto global_keys;
        if (n) { gal.sel = grid.selected; gallery_layout(1); cancel_render(0); }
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
    if (mods == KEYS_ALT)
        for (int m = 0; m < MENUS; m++) if (key == menus[m].key) { run_menu(0, 0, NULL, m); return; }
    if (owner == INPUT_SIDEBAR) { sidebar_event(SIDE_KEY, key, mods); return; }
    if (owner != INPUT_FIND) { key_doc(key, mods); return; }
handle_bottom:
    if (key == K_ACT_HOME) return; /* process 1: keep the question in place */
    if (owner == INPUT_FIND) {
        if (key == '\n') { find.in.edit.anchor = find.in.edit.caret; find_go(mods & KEYS_SHIFT ? -1 : 1); }
        else if (act == ACT_CANCEL) panel_show(PANEL_FIND, 0);
        else if (key == K_PGUP || key == K_PGDN) scroll_by(0, 0, key == K_PGDN ? 1 : -1, SCROLL_STEP);
        else if (key == '\t') ui.focus = FOCUS_DOC;
    } else if (owner == INPUT_CONFIRM || key == '\n' || act == ACT_CANCEL) prompt_done(key);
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
    if (dir != gal.dir) base_copy_z(gal.dir, sizeof gal.dir, dir);
    int cap = 0;
    int entered = base_user_enter();
    if (entered < 0) { toast(1, _("Could not open %.200s. Reason: %.200s"), basename(dir), strerror(errno)); return; }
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
        if (!base_grow(&gal.item, &cap, gal.nitem + 1, sizeof *gal.item)) break;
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
    base_user_leave(entered, 0);
    if (gal.nitem) qsort(gal.item, (size_t)gal.nitem, sizeof *gal.item, gal_item_order);
}

/* Open path in this tab (browse: in Browse mode; -1: in View mode), want selected once listed. */
static void gal_go(const char *path, const char *want, int browse)
{
    if (!pdf_release()) return;
    char copy[PATH_MAX], keep[NAME_MAX + 1];
    base_copy_z(copy, sizeof copy, path);
    base_copy_z(keep, sizeof keep, want ? want : "");
    tab_rename(copy);
    open_document(copy, RENDERER_FRESH, browse);
    base_copy_z(gal.want, sizeof gal.want, keep);
}

/* Open a gallery item, or return to Browse with the current image selected. */
static void gallery_open(int item)
{
    int browse = item < 0;
    if (browse) {
        if (gal.on || !doc.open) return;
        if (!gal.name) {
            char dir[PATH_MAX];
            if ((doc.flags & VIEW_IS_IMAGE) && base_path_parent(doc.path, dir, sizeof dir) == 0)
                gal_go(dir, basename(doc.path), 1);
            return;
        }
        gal.sel = gal.nitem + current_page();
    } else {
        if (item >= gallery_layout(-1).count) return;
        if (item < gal.nitem) {
            char path[PATH_MAX];
            if (base_path_join(path, sizeof path, gal.dir, gal.item[item].name) == 0) gal_go(path, NULL, 1);
            return;
        }
        if (!doc.open || item - gal.nitem >= doc.pages) return;
    }
    drag_cancel(DR_SCROLL); sb.hover = 0;
    gal.on = browse; geometry(); ui.focus = FOCUS_DOC;
    if (browse) { gallery_layout(1); cancel_render(0); ui.dirty = 1; }
    else { layout(); nav_go(0, pos_point(item - gal.nitem, 0, -1)); }
}

static const char *const info_preferred[] = { "Name", "Image Size", "Exif.Photo.ExposureTime", "Exif.Photo.Flash" };

static const struct side_list {
    int hit, *sel, *first, *count;
    const char *full, *med, *brief, *empty;
} side_lists[] = {
    [TAB_CONTENTS] = { HIT_TOC, &ui.toc_sel, &ui.toc_top, &doc.noutline, N_("Contents"), N_("Contents"), "C", NULL },
    [TAB_THUMBNAILS] = { HIT_THUMB, &ui.thumb_sel, &ui.thumb_top, &doc.pages, N_("Thumbnails"), N_("Thumbs"), "T", NULL },
    [TAB_BOOKMARKS] = { HIT_BOOKMARK, NULL, &ui.bm_top, NULL, N_("Bookmarks"), NULL, "B", N_("No bookmarks") },
    [TAB_ANNOTATIONS] = { HIT_PDF_ANNOT, &pdf.asel, &pdf.atop, NULL, N_("Annotations"), NULL, "A", N_("No annotations") },
    [TAB_SIGNATURES] = { HIT_PDF_SIG, &pdf.ssel, &pdf.stop, &nslines, N_("Signatures"), NULL, "S", N_("No signatures") },
    [TAB_INFO] = { .full = N_("Information"), .brief = "I" },
};

static int bookmark_page_at(int row)
{
    for (int p = 0; doc.bookmark && p < doc.pages; p++) if (doc.bookmark[p] && row-- == 0) return p;
    return -1;
}

struct side_draw { int tab, current, cur, bookmark_page; };
static void side_draw_row(int k, struct ui_rect area, int selected, void *arg)
{
    struct side_draw *draw = arg;
    int tab = draw ? draw->tab : -1, indent = 0, mark = 0;
    char line[700], text[1200], flat[600], num[16] = "";
    const char *label = line;
    if (!draw) { label = list.row[k].label; indent = 1; }
    else if (tab == TAB_CONTENTS) {
        const struct view_outline *o = &doc.outline[k];
        if (o->page >= 0) snprintf(num, sizeof num, "%d", o->page + 1);
        indent = 1 + 2 * base_clamp(o->level, 0, 6); base_copy_z(line, sizeof line, o->title); mark = k == draw->cur;
    } else if (tab == TAB_BOOKMARKS) {
        int bookmark_page = draw->bookmark_page;
        while (++bookmark_page < doc.pages && !doc.bookmark[bookmark_page]) {}
        if (bookmark_page >= doc.pages) return;
        snprintf(line, sizeof line, "%d %s", bookmark_page + 1, doc.bookmark[bookmark_page]);
        mark = bookmark_page == draw->current;
        ui_hit(area.col, area.row, side_cols, 1, HIT_BOOKMARK + bookmark_page);
        draw->bookmark_page = bookmark_page;
    } else if (tab == TAB_ANNOTATIONS) {
        const struct arow *ar = &arows[k];
        if (ar->index < 0) snprintf(line, sizeof line, _("Page %d"), ar->page + 1);
        else {
            const struct view_annot *an = &doc.page[ar->page].annot[ar->index];
            size_t len = 0; int space = 0;
            for (const char *c = an->contents; *c && len + 2 < sizeof flat; c++) {
                if ((unsigned char)*c <= ' ') space = len > 0;
                else { if (space) flat[len++] = ' '; flat[len++] = *c; space = 0; }
            }
            flat[len] = '\0';
            snprintf(line, sizeof line, "  %s", len ? flat : annot_caption(an));
            mark = pdf.sobject == an->object && pdf.sgen == an->generation && pdf.spage == ar->page;
        }
    } else base_copy_z(line, sizeof line, slines[k].text);
    int on = selected && (!draw || ui.focus == FOCUS_SIDEBAR), width = draw ? side_cols - 1 : area.cols;
    int room = width - indent - (tab == TAB_CONTENTS ? (int)strlen(num) + 1 : 0);
    uint32_t bg = on ? ACCENT : BG;
    fit(text, draw ? 600 : sizeof text, label, tab == TAB_CONTENTS && room < 1 ? 1 : room);
    screen_fill(area.col, area.row, width, area.rows, bg); screen_text(area.col + indent, area.row, text, on ? ON_ACCENT : mark ? LINK : FG, bg);
    if (num[0]) screen_text(area.col + width - (int)strlen(num), area.row, num, on ? ON_ACCENT : DIM, bg);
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
        static const int order[] = { TAB_CONTENTS, TAB_THUMBNAILS, TAB_BOOKMARKS, TAB_INFO, TAB_ANNOTATIONS, TAB_SIGNATURES };
        char label[64];
        int col = 1;
        for (size_t i = 0; i < sizeof order / sizeof *order; i++) {
            int t = order[i];
            if ((t == TAB_CONTENTS && !doc.noutline) || (t == TAB_INFO && !gal_able(1)) ||
                (t == TAB_ANNOTATIONS && !pdf_on()) || (t == TAB_SIGNATURES && (!pdf_on() || !pdf.nsig_fields))) continue;
            const char *name;
            if (t <= TAB_BOOKMARKS) name = side_cols >= 38 ? _(side_lists[t].full) : side_cols >= 20 && side_lists[t].med ? _(side_lists[t].med) : side_lists[t].brief;
            else if (t == TAB_INFO) name = side_cols >= 50 ? _(side_lists[t].full) : side_lists[t].brief;
            else {
                const char *f = _(side_lists[t].full);
                name = col + ui_cells(f) + 2 <= side_cols ? f : col + ui_cells(side_lists[t].brief) + 2 <= side_cols ? side_lists[t].brief : NULL;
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
                char *info = strdup(gal.info), *cursor = info, *fields[2];
                int nf;
                while (row <= last && (nf = base_tsv_next(&cursor, fields, 2)) > 0) {
                    const int count = sizeof info_preferred / sizeof *info_preferred;
                    if (nf != 2 || (base_text_index(info_preferred, 0, count, fields[0]) >= 0) == pass) continue;
                    const char *key = fields[0], *raw = fields[1];
                    long long w, h;
                    const char *end;
                    if (!strcmp(key, "File Size") && wire_decimal(raw, &end, &w) && !*end && w >= 0)
                        text_human_size(w, value, sizeof value);
                    else if (!strcmp(key, "Image Size") && wire_decimal(raw, &end, &w) && *end == 'x' &&
                             wire_decimal(end + 1, &end, &h) && !*end && w > 0 && w <= INT_MAX && h > 0 && h <= INT_MAX) {
                        double mp = w * (double)h / 1e6;
                        /* TRANSLATORS: an image's size in pixels and its megapixels. */
                        if (mp > 0.1) snprintf(value, sizeof value, _("%dx%d (%.1fMP)"), (int)w, (int)h, mp);
                        else snprintf(value, sizeof value, "%dx%d", (int)w, (int)h);
                    } else if (!strcmp(key, "Exif.Photo.Flash") && wire_decimal(raw, &end, &w) && !*end && w >= 0 && w <= INT_MAX) {
                        int f = (int)w;
                        if (f & 0x20) base_copy_z(value, sizeof value, _("No flash function"));
                        else {
                            base_copy_z(value, sizeof value, f & 1 ? _("Fired") : _("No flash"));
                            const char *parts[3] = { (f & 0x18) == 0x18 ? _("auto") : (f & 0x18) == 0x08 ? _("compulsory") : NULL,
                                                     f & 0x40 ? _("red-eye reduction") : NULL,
                                                     (f & 6) == 6 ? _("return light detected") : (f & 6) == 4 ? _("return light not detected") : NULL };
                            for (int k = 0; k < 3; k++) {
                                size_t used = strlen(value);
                                if (parts[k] && used < sizeof value) snprintf(value + used, sizeof value - used, ", %s", parts[k]);
                            }
                        }
                    } else base_copy_z(value, sizeof value, raw);
                    const char *l = base_label_lookup(info_labels, sizeof info_labels / sizeof *info_labels, key, NULL);
                    snprintf(line, sizeof line, "%s: %s", l ? _(l) : key, value);
                    fit(text, sizeof text, line, side_cols - 1);
                    screen_text(0, row++, text, FG, BG);
                }
                free(info);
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
    if (list_desc->count) n = *list_desc->count;
    else if (tab == TAB_BOOKMARKS) {
        for (int p = 0; doc.bookmark && p < doc.pages; p++)
            if (doc.bookmark[p]) { if (p < (event == SIDE_CLICK ? a : ui.bm_page)) bookmark_row++; n++; }
    } else if (tab == TAB_ANNOTATIONS) n = annot_rows(&loading);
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
        if (tab == TAB_BOOKMARKS && act == ACT_DELETE && n) { bookmark_set(bookmark_page_at(panel.selected), NULL); panel.count = --n; }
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
    int visible_first = 0;
    if (tab != TAB_THUMBNAILS) { ui_list_visible(&panel, &visible_first, NULL); *first = panel.top; }
    *selection = panel.selected < 0 ? 0 : panel.selected;
    if (tab == TAB_BOOKMARKS) ui.bm_page = n ? bookmark_page_at(panel.selected) : -1;

    if (activate && *selection >= 0 && *selection < n) {
        int k = *selection, page = -1;
        double y = -1;
        const struct view_annot *annot = NULL;
        if (tab == TAB_CONTENTS) { page = doc.outline[k].page; y = doc.outline[k].y; }
        else if (tab == TAB_THUMBNAILS) page = k;
        else if (tab == TAB_BOOKMARKS) page = ui.bm_page;
        else if (tab == TAB_SIGNATURES) page = pdf.sig[slines[k].sig].page;
        else {
            const struct arow *r = &arows[k];
            page = r->page;
            if (r->index >= 0) { annot = &doc.page[page].annot[r->index]; y = fmax(0, fmin(annot->y0, annot->y1) - 24); }
        }
        if (page >= 0 && page < doc.pages) nav_go(0, pos_point(page, 0, y));
        if (annot) select_annot(page, annot);
    }
    if (event != SIDE_DRAW) {
        if (event == SIDE_KEY && ui.tab == TAB_THUMBNAILS && doc.pages) {
            long long at = thumb_off(ui.thumb_sel);
            if (at < ui.thumb_top) ui.thumb_top = (int)at;
            else {
                long long end = thumb_off(ui.thumb_sel + 1);
                if (end > (long long)ui.thumb_top + y1 - y0) ui.thumb_top = (int)fmin(max_top, end - (y1 - y0));
            }
        }
        ui.dirty = 1; return;
    }
    if (tab == TAB_THUMBNAILS) {
        int cur = current_page();
        if (ui.follow_thumbs) {
            long long at = thumb_off(cur);
            if (at < ui.thumb_top || thumb_off(cur + 1) > (long long)ui.thumb_top + (y1 - y0))
                ui.thumb_top = (int)fmin(max_top, fmax(0, at - (y1 - y0) / 3));
            ui.follow_thumbs = 0; ui.thumb_sel = cur;
        }
        if (ui.thumb_top > max_top) ui.thumb_top = max_top;
        novl = 0;
        struct thumb_range r = thumb_range(0);
        long long y_off = r.y;
        struct preview p = { .kind = J_THUMB, .current = 0 };
        for (int i = r.first; i < r.last; i++) {
            struct vl_item it = preview_layout(&p, i);
            int y = (int)(y0 + y_off - ui.thumb_top), e = it.h + ch + ch / 2, X = (side_px - it.w) / 2;
            it.x = X; it.y = y;
            if (i == cur || (focus && i == ui.thumb_sel)) {
                int fy0 = y - 2 > y0 ? y - 2 : y0, fy1 = y + it.h + 2 < y1 ? y + it.h + 2 : y1;
                if (fy1 > fy0) screen_fill_px(X - 2, fy0, it.w + 4, fy1 - fy0, focus && i == ui.thumb_sel ? FG : ACCENT);
            }
            paint_raster(J_THUMB, it, i, -1, -1, (struct pixel_rect){ X, y0, X + it.w, y1 });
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
        const char *empty = tab == TAB_SIGNATURES && pdf.sigs != 2 ? N_("Reading the signatures...") :
                            tab == TAB_ANNOTATIONS && loading ? N_("Looking for annotations...") : list_desc->empty;
        if (empty) screen_text(0, 3, _(empty), DIM, BG);
        return;
    }
    struct side_draw draw = { .tab = tab, .current = current_page(), .cur = -1,
        .bookmark_page = tab == TAB_BOOKMARKS ? bookmark_page_at(visible_first) - 1 : -1 };
    if (tab == TAB_CONTENTS)
        for (int k = 0; k < n; k++) if (doc.outline[k].page >= 0 && doc.outline[k].page <= draw.current) draw.cur = k;
    panel.area = (struct ui_rect){ 0, 3, side_cols - (tab != TAB_BOOKMARKS), rows };
    panel.hit_base = list_desc->hit;
    panel.draw = side_draw_row;
    panel.arg = &draw;
    ui_list_draw(&panel);
}

/* The only entrance from the renderer: bound the frame before a map, then
 * validate its values before handing it to any UI consumer. Takes the fd. */
static void receive_answer(struct view_reply r, int fd)
{
    if (!fly.busy || r.serial != fly.job.req.serial || r.op != fly.job.req.op) {
        base_close(fd);
        renderer_ctl(RENDER_RESTART);
        return;
    }
    struct job j = fly.job;
    fly.busy = 0; fly.job.target = NULL;
    if (j.gen != doc.gen || (j.kind == J_HITS && j.tx != find.gen)) goto done;
    int error = reply_frame(&j, &r);
    void *data = NULL;
    if (!error && ((fd >= 0) != (r.size > 0))) error = EPROTO;
    if (!error && fd >= 0) {
        if (r.op != VIEW_EXPORT) {
            data = base_memfd_map_sealed(fd, (size_t)r.size, F_SEAL_WRITE, 0);
            if (!data) error = errno;
        } else if (base_memfd_check(fd, (size_t)r.size, F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW, 0) < 0)
            error = errno;
    }
    if (!error && !reply_values(&j, &r, data)) error = EPROTO;
    size_t size = error ? 0 : (size_t)r.size;
    if (error) {
        if (data) munmap(data, r.size);
        data = NULL;
        const char *why = error == EFBIG ? (r.op == VIEW_INFO || r.op == VIEW_EMBEDDED ?
            _("The document list is too large.") : _("The renderer result exceeds the viewer's limits.")) :
            r.op == VIEW_PAGE ? _("invalid page size") : _("The renderer returned invalid data.");
        toast(1, "%s", why);
        r.status = r.op == VIEW_LAYOUT && error == VIEW_LAYOUT_RESTORED ? EPROTO : error;
        r.size = 0; r.count = 0;
        base_copy_z(r.text, sizeof r.text, why);
    }
    if (j.kind == J_EXPORT || j.kind == J_SAVE || j.kind == J_PDF_WRITE) {
        struct view_save result = { .job = j };
        j.target = NULL;
        save_step(&result, SAVE_REPLY, &r, fd);
        release_target(&result.job);
    } else if (!reply(&j, &r, data, size) && data) munmap(data, size);
done:
    release_target(&j);
    base_close(fd);
}

static void renderer_read(void)
{
    struct view_reply rep;
    int fd = -1;
    if (view_recv(sock, &rep, &fd) < 0) renderer_ctl(RENDER_RESTART);
    else receive_answer(rep, fd);
}

/* Everything back to how it starts (for the tests, which run it again). */
static void forget(void)
{
    renderer_ctl(RENDER_STOP); close_document();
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
    settings = (typeof(settings)){ .sidebar = 1, .warn_tabs = 1, .tool = TOOL_BROWSE, .render_mode = CM_INVERTED, .bw_threshold = 127,
        .bw_contrast = 2, .paper = 0xFFFFFF, .recolor_fg = 0x600000, .recolor_bg = 0xF0F0F0, .columns = 3,
        .thumbnail_size = GAL_SIZE, .sort = VIEW_SORT_NAME };
    memset(&font, 0, sizeof font); memset(&pres, 0, sizeof pres);
    free(mag.px_buf); free(capture.px);
    memset(&mag, 0, sizeof mag); memset(&capture, 0, sizeof capture);
    for (int i = 0; i < tabs.n; i++) { free(tabs.path[i]); tab_keep(i, 0); }
    for (int i = 0; i < tabs.nclosed; i++) free(tabs.closed[i]);
    for (int k = 0; k < recent.n; k++) free(recent.path[k]);
    recent.n = 0; memset(&tabs, 0, sizeof tabs);
    restarts = 0; last_death = 0;
    free(arows); free(slines);
    arows = NULL; slines = NULL;
    narows = arows_size = nslines = slines_cap = 0;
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
    renderer_ctl(RENDER_START);
    if (argc > 1) open_document(argv[1], RENDERER_ANY, 0);
    else {
        do_action(A_OPEN, NULL);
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
        if (sock >= 0 && (p.revents & (POLLIN | POLLHUP | POLLERR))) renderer_read();
        if (key) handle(key);
        at = base_monotonic();
        if (ui.toast[0] && at >= ui.toast_until) ui.dirty = 1;
        if (find.typed && at >= find.typed + 0.7) { find.typed = 0; if (find.in.text[0]) find_go(1); else find_reset(-1); }
        if (ui.changed && at >= ui.changed + 1) state_save();
        if (pres.on && pres.overlay_until && at >= pres.overlay_until) { pres.overlay_until = 0; ui.dirty = 1; }
        if (pres.on && pres.playing && at >= pres.next_at) {
            if (pres.page + 1 < doc.pages) nav_go(NAV_SLIDE, (struct pos){ .page = pres.page + 1 }); else pres.playing = 0;
            pres.next_at = at + PRES_ADVANCE;
        }
    }
    state_save(); ime_done(); forget();
    return 0;
}
