/*
 * The file manager of home: the user's home (uid 1000), with its shared
 * folders and the Trash as places, laid out as KDE's Dolphin is. Files open
 * in the container of the user's rule for their type, the only one that can
 * open them, or the one picked (o, or a rule of "ask"): the same rules as
 * xdg-open in containers (open.c). Every file operation runs with the user's
 * file permissions (fsuid 1000), so what it creates is the user's and it
 * cannot touch what the user could not.
 *
 * Dolphin's views and keys:
 *   Ctrl+1 Icons, Ctrl+2 Compact, Ctrl+3 Details (the default; its column
 *   headers sort, folders first); Ctrl++ Ctrl+= Ctrl+- Ctrl+0 and Ctrl+wheel
 *   zoom; F3 split view; Ctrl+T, Ctrl+W, Ctrl+Tab, Ctrl+Shift+Tab: tabs
 *   Alt+Left, Alt+Right: back, forward; Alt+Up, Backspace (and Left in the
 *   Details view): up, as far as /; Ctrl+L: the location (trash:// too)
 *   Enter: open (a folder: go in)   Tab: places, the panes   o: open with...
 *   (a folder too, with what lists inode/directory; it is never the default)
 *   Ctrl+C, Ctrl+X, Ctrl+V: copy, cut, paste   Ctrl+A: select all
 *   Space: mark   F2: rename   Ctrl+Shift+N: new folder   Ctrl+Alt+N: new file
 *   Delete: move to the Trash   Shift+Delete: delete permanently
 *   Ctrl+Z: undo (Trash, rename, new folder, copy, move)
 *   Alt+Return: properties   Alt+. .: hidden files   / Ctrl+F: filter
 *   F5: reload   q/Esc, the home key: back   e: eject (a drive in ~/Drives, which the
 *   drives service mounts there)   w: the image as the wallpaper of the
 *   shared display (rc.conf wallpaper)
 * In trash:// (the FreeDesktop.org Trash 1.0 directories: ~/.local/share/
 * Trash, and a drive's .Trash-1000): r restores, Delete deletes permanently,
 * e empties the Trash.
 * The pointer: a click selects (Ctrl: marks, Shift: marks a range), a double
 * click opens, dragging from empty space marks what the rectangle touches
 * (scrolling at the edges), dragging items drops them into a folder, a
 * place or the other pane (Ctrl: copies), the right button gives a menu, the
 * wheel scrolls; the toolbar, the path, the places, the tabs and the buttons
 * click.
 *
 * files_view_at shows a folder (files-main's argument), its newest file
 * selected, or a file's folder with it selected. A request for home to run
 * one of its programs (files_program_request) is home's: the file manager
 * leaves it, and goes back to home's list for it.
 *
 * files_pick is the same browser for choosing one file of a type (settings:
 * the wallpaper): Enter on such a file chooses it; nothing is changed there.
 * Of the type inode/directory (packages: a container's directories), o chooses
 * the selected folder, Enter still goes in.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <ftw.h>
#include <grp.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <linux/openat2.h>
#include <poll.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include "base.h"
#include "exec.h"
#include "file-io.h"
#include "ui-app.h"
#include "ui-form.h"
#include "own-tor.h"
#include "sandbox.h"
#include "archive-proto.h"
#include "clipboard.h"
#include "wayland-data.h"
#include "wayland-backend.h"
#include "files.h"
#include "files-cloud.h"
#include "docs-proto.h"

/* The active canvas scale (screen.c). */
double screen_scale(void);

/* In a window (LOCACHY_BACKEND=wayland) there is no process 1 to ask: the
 * document viewer opens through the seat's window requests, containers
 * through the top bar's open socket (xdg-open's protocol). */
#ifndef SEAT_CLIENT
#define SEAT_CLIENT "/usr/local/bin/locachy-seat"
#endif
#ifndef BAR_OPEN_SOCKET
#define BAR_OPEN_SOCKET BASE_OPEN_HOST_SOCKET
#endif

#ifndef CLOUD_STATUS
#define CLOUD_STATUS "/run/locachy/cloud/status"
#endif
#ifndef CLOUD_CLIENT
#define CLOUD_CLIENT "/usr/local/lib/locachy/rclone-client"
#endif
#ifndef CLOUD_LIST
#define CLOUD_LIST "/usr/local/lib/locachy/files-cloud-list"
#endif
#ifndef DRIVES_CONTROL
#define DRIVES_CONTROL "/run/locachy/drives/control" /* drives.c's */
#endif

#define FG           theme_rgb(THEME_FG, 0xD0D0D0)
#define BG           theme_rgb(THEME_BG, 0x101820)
#define ACCENT       theme_rgb(THEME_ACCENT, 0x80C0FF)
#define ACCENT_TEXT  theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF)
#define ON_ACCENT    theme_rgb(THEME_ON_ACCENT, 0x101820)
#define DIM          theme_rgb(THEME_DIM, 0x808890)
#define ERROR        theme_rgb(THEME_ERROR, 0xFF9090)
#define BORDER       theme_rgb(THEME_BORDER, 0x80C0FF)
#define MARK         theme_rgb(THEME_SELECTION, 0x2C4A68) /* a marked item's background */
#define PANE_BG      theme_rgb(THEME_INACTIVE, 0x141E28) /* the inactive pane's */
#define BAR_BG       theme_rgb(THEME_SURFACE, 0x1C2836) /* the toolbar's, the headers', the tabs' */
#define SIDE   18 /* sidebar width, columns */
#define VFS_CACHE_TTL 1.0 /* draw bursts stat the filesystem at most once a second */
#define MAX_PLACES 24
#define MAX_CLIP 256
#define MAX_TABS 12
#define MAX_HISTORY 64
#define MAX_UNDO 16
#define USER 1000
#define TRASH_URL "trash://"
#define SEARCH_URL "search://"
/* What the drawing registers for the pointer. */
#define HIT_FILE  0       /* + the file's index (+ HIT_PANE in the second pane) */
#define HIT_PANE  100000
#define MAX_FILES HIT_PANE
#define HIT_AREA  (2 * HIT_PANE)  /* + the pane: its empty space */
#define HIT_PLACE 300000  /* + the place's index */
#define HIT_PATH  400000  /* + the length of the folder's path (0: /) */
#define HIT_SORT  500000  /* + the pane * 16 + the column */
#define HIT_TAB   600000  /* + the tab */
#define HIT_VIEW  700000  /* + the view mode */
#define HIT_COMMAND 0x1000000 /* + command ID */
#define HIT_PROPERTY 0x2000000 /* + local property button ID */

enum files_cmd {
    CMD_NONE, CMD_SORT_MENU, CMD_COLS_MENU, CMD_TOGGLE_SIDE, CMD_ZOOM_IN, CMD_ZOOM_OUT, CMD_ZOOM_RESET,
    CMD_RELOAD, CMD_SPLIT, CMD_TERMINAL, CMD_FIND_FILES, CMD_BOOKMARK, CMD_COPY_PATHS, CMD_INVERT,
    CMD_NEW_TAB, CMD_CLOSE_TAB, CMD_NEXT_TAB, CMD_PREV_TAB, CMD_BACK, CMD_FORWARD, CMD_UP,
    CMD_LOCATION, CMD_FILTER, CMD_HIDDEN, CMD_PROPS, CMD_FOLDER_PROPS, CMD_SELECT_ALL, CMD_DESELECT,
    CMD_COPY, CMD_CUT, CMD_PASTE, CMD_UNDO, CMD_NEW_FOLDER, CMD_NEW_FILE, CMD_SYMLINK, CMD_DUPLICATE,
    CMD_RESTORE, CMD_RENAME, CMD_DELETE_PERM, CMD_DELETE, CMD_WALLPAPER, CMD_EJECT,
    CMD_OPEN, CMD_OPEN_WITH, CMD_CANCEL, CMD_QUIT,
    CMD_EXTRACT_HERE, CMD_EXTRACT_TRASH, CMD_EXTRACT_TO, CMD_COMPRESS_TGZ, CMD_COMPRESS_ZIP,
    CMD_COMPRESS_TO, CMD_EXTRACT_MENU, CMD_COMPRESS_MENU,
    CMD_VIEW_ICONS, CMD_VIEW_COMPACT, CMD_VIEW_DETAILS,
};

enum { VIEW_ICONS, VIEW_COMPACT, VIEW_DETAILS, VIEWS };
enum {
    SORT_NAME, SORT_SIZE, SORT_MTIME, SORT_TYPE, SORT_ORIGIN, SORT_DELETED,
    SORT_EXT, SORT_PERM, SORT_OWNER
};
enum {
    COL_SIZE  = 1 << 0,
    COL_MTIME = 1 << 1,
    COL_TYPE  = 1 << 2,
    COL_EXT   = 1 << 3,
    COL_PERM  = 1 << 4,
    COL_OWNER = 1 << 5,
};
enum { DETAIL_LOCATION = 5 };
static const struct detail_column {
    int bit, sort, min, width, gap;
    const char *menu, *heading, *prefix;
} detail_columns[] = {
    { COL_SIZE, SORT_SIZE, 24, 12, 0, N_("Size / folder item count"), N_("Size"), "" },
    { COL_MTIME, SORT_MTIME, 28, 16, 0, N_("Modified time"), N_("Modified"), "" },
    { COL_EXT, SORT_EXT, 22, 9, 0, N_("Extension"), N_("Ext"), " " },
    { COL_PERM, SORT_PERM, 24, 12, 0, N_("Permissions (rwx)"), N_("Perms"), " " },
    { COL_OWNER, SORT_OWNER, 26, 14, 0, N_("Owner (user:group)"), N_("Owner"), " " },
    [DETAIL_LOCATION] = { COL_TYPE, SORT_TYPE, 28, 24, 2, N_("Type / Location"), N_("Type"), "" },
};
enum { DETAIL_COLS = sizeof detail_columns / sizeof *detail_columns };
enum { KIND_FOLDER, KIND_FILE, KIND_TEXT, KIND_IMAGE, KIND_AUDIO, KIND_VIDEO, KIND_PDF, KIND_ARCHIVE, KIND_EXEC };
static const int zoom_default[VIEWS] = { 2, 0, 0 };
static const struct view_geometry {
    int zoom_max, horizontal, wheel_step;
    int width[7], height[7];  /* width 0: use the entire pane */
} view_geometry[VIEWS] = {
    [VIEW_ICONS]   = { 6, 0, 1, { 10, 12, 14, 16, 20, 24, 28 }, { 4, 4, 5, 5, 6, 7, 8 } },
    [VIEW_COMPACT] = { 2, 1, 1, { 22, 30, 38 }, { 1, 1, 2 } },
    [VIEW_DETAILS] = { 2, 0, 3, { 0 }, { 1, 2, 3 } },
};

struct file {
    char name[256];   /* in trash://: its name in the Trash's files */
    int dir, marked, exec, link, items; /* items: child count for folders (-1 until counted) */
    mode_t mode;
    uid_t uid;
    gid_t gid;
    long long size;
    time_t mtime;
    char type[OPEN_TYPE]; /* "" until it is needed */
    char *troot;      /* trash://: the Trash directory it is in */
    char *origin;     /* trash:// or search://: where it is / was */
    time_t deleted;   /* trash://: .trashinfo's DeletionDate */
};

struct place_visit {
    char *path, *keep; /* a folder and the name selected in it */
};

/* A view of a folder: a tab has one, or two side by side (split). */
struct pane {
    char cwd[PATH_MAX];    /* a folder, TRASH_URL, or SEARCH_URL */
    char search_root[PATH_MAX];
    char search_query[128];
    struct file *list;
    int nlist, nhidden, cap, sel, top, follow_sel, view, sort, desc;
    int zoom[VIEWS];
    char filter[128];
    struct place_visit back[MAX_HISTORY], fwd[MAX_HISTORY];
    int nback, nfwd;
    int mark_valid, mark_count;
    long long mark_bytes;
    char vfs_dir[PATH_MAX];
    double vfs_time;
    int vfs_valid, vfs_ok;
    long long vfs_free;
};

struct tab {
    struct pane pane[2];
    int split, active;
};

static struct tab tabs[MAX_TABS];
static int ntabs, cur_tab;
#define P (&tabs[cur_tab].pane[tabs[cur_tab].active]) /* shown tab's active pane */
static int side, side_sel, side_hidden, hidden, error, msg_sticky;
/* Bumped by report(), and by any change of a pane's list or marks: a frame
 * drawn with other values is not redrawn only in part. */
static unsigned msg_gen, list_epoch;
static int cols_mask = COL_SIZE | COL_MTIME | COL_TYPE;
static int mingle_dirs, sort_case;
static char home[256], dirs[256], msg[512];
static char places[MAX_PLACES][PATH_MAX];
static int nplaces;
static char *clip[MAX_CLIP];
static int nclip, clip_cut;
static uint64_t clip_published, clip_stale_revision, clip_stale_uri;
static const char *pick_type; /* files_pick: the type a file must have to be chosen */
/* Quitting was asked for (the window's close, Ctrl+Q, Alt+F4: ACT_QUIT):
 * files leaves, once nothing unfinished (a copy) holds it; files_close_asked
 * tells the caller. */
static int close_asked;
/* files-main's program of its own, not home's file manager (files.h). */
static int standalone;

struct cloud_mount {
    char name[256], path[PATH_MAX], state[32], reason[32];
};
static struct cloud_mount clouds[32];
static int nclouds;
static struct stat cloud_status_stat;
static struct {
    struct base_child child;
    int fd, stage, top, hidden;
    unsigned pass; /* the reload_all that began this read; 0: none */
    char path[PATH_MAX], keep[256];
} cloud_job;
/* reload_all's passes (after an operation, whose result stays on the line:
 * its reads report a failure only), and whether one is reading. */
static unsigned cloud_passes, cloud_reloading;
enum { CLOUD_REFRESH = 1, CLOUD_READ, CLOUD_UNMOUNT };
/* A drive being ejected by the drives service: its answers, and its name. */
static struct {
    int fd;
    char name[256];
} drive_job = { .fd = -1 };
/* Pull to refresh: a finger scroll that began at the top of a pane. */
#define PULL_STEPS 3
static struct { int on, pane, steps; } pull;
static void cloud_cancel(void);
static void cloud_begin(struct pane *p, const char *path, int stage);
struct frame_key {
    int output, cols, rows, cell_w, cell_h, top_px;
    int cur_tab, ntabs, split, active;
    int side, side_sel, side_hidden, hidden, cols_mask;
    int nclip, clip_cut, standalone, pick_on, pick_dir, drag_mode;
    int nlist, nhidden, top, view, zoom, sort, desc, nback, nfwd;
    unsigned epoch;
    uint32_t colors[11];
    char cwd[PATH_MAX], filter[128];
};
static struct { int valid, sel; struct frame_key key; } last_frame;

/* The pointer's press, held: on an item (it may become a drag of the marked
 * items), or a rubberband from empty space. */
enum { DRAG_NONE, DRAG_PENDING, DRAG_ITEMS, DRAG_BAND };
static struct {
    int mode, pane, item, mods, clear;
    int ax, ay;          /* item press cell, or band anchor in document pixels */
    int apx, apy;        /* item press in canvas pixels */
    int x, y, col, row;  /* the pointer now */
    char *base;          /* the marks at the press */
    int nbase, base_sel;
} drag;
/* A drag to other programs with private files (tools/DOCUMENTS.md): the
 * document service's connection until the drag ends, and its session. */
static struct { int fd; char session[32]; } docs_drag = { .fd = -1 };

/* The undo stack (Dolphin's Ctrl+Z: KIO's FileUndoManager). */
enum { UNDO_TRASH, UNDO_RENAME, UNDO_MKDIR, UNDO_COPY, UNDO_MOVE, UNDO_CREATE };
struct undo_path {
    const char *from, *to, *info;
    char paths[];
};
struct undo {
    int kind, n;
    struct undo_path **items;
};
static struct undo undos[MAX_UNDO];
static int nundo;

static int is_trash(const struct pane *p) { return strcmp(p->cwd, TRASH_URL) == 0; }
static int is_search(const struct pane *p) { return strcmp(p->cwd, SEARCH_URL) == 0; }

static void mark_touch(struct pane *p, int reset)
{
    if (!p) {
        for (int t = 0; t < ntabs; t++) tabs[t].pane[0].vfs_valid = tabs[t].pane[1].vfs_valid = 0;
        return;
    }
    p->mark_valid = reset;
    if (reset) { p->mark_count = 0; p->mark_bytes = 0; }
    list_epoch++;
}

/* The line above the buttons: what the last key did. */
__attribute__((format(printf, 2, 3)))
static void report(int is_error, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    error = is_error;
    msg_sticky = 1;
    msg_gen++;
}

static const char *display_path_name(const char *path)
{
    const char *name = base_path_name(path);
    return *name ? name : path; /* Keep the full path for display when it ends in '/'. */
}

static const char *place_label(const char *path)
{
    return !strcmp(path, home) ? _("Home") : !strcmp(path, TRASH_URL) ? _("Trash") :
           !strcmp(path, SEARCH_URL) ? _("Search") : display_path_name(path);
}

/* Root-owned metadata only: neither discovery nor drawing opens the remote. */
static void cloud_discover(void)
{
    last_frame.valid = 0;
    nclouds = 0;
    cloud_status_stat.st_mode = 0;
    int fd = open(CLOUD_STATUS, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    struct stat st;
    if (fd < 0) return;
    /* Written by the root service; home runs as root (tests: as their user). */
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 022)) { close(fd); return; }
    cloud_status_stat = st;
    FILE *in = fdopen(fd, "r");
    if (!in) { close(fd); return; }
    char line[PATH_MAX + 512], drives[PATH_MAX], expected[PATH_MAX];
    if (base_path_join(drives, sizeof drives, home, "Drives") == 0) {
        while (fgets(line, sizeof line, in) && nclouds < 32) {
            /* name, path, state, last success, and a reason category */
            char *fields[5];
            int n = base_split_tsv(line, fields, 5);
            if (n < 4 || !fields[0][0] || strpbrk(fields[0], "/\\") || !strcmp(fields[0], ".") || !strcmp(fields[0], "..") ||
                base_path_join(expected, sizeof expected, drives, fields[0]) < 0 || strcmp(expected, fields[1])) continue;
            struct cloud_mount *c = &clouds[nclouds++];
            snprintf(c->name, sizeof c->name, "%.255s", fields[0]);
            base_copy_z(c->path, sizeof c->path, expected);
            snprintf(c->state, sizeof c->state, "%.31s", fields[2]);
            snprintf(c->reason, sizeof c->reason, "%.31s", n > 4 ? fields[4] : "");
        }
    }
    fclose(in);
}

static const struct cloud_mount *cloud_at(const char *path)
{
    for (int i = 0; i < nclouds; i++) if (base_path_has_prefix(path, clouds[i].path)) return &clouds[i];
    return NULL;
}

static const char *cloud_state(const struct cloud_mount *c)
{
    if (!strcmp(c->state, "failed"))
        return !strcmp(c->reason, "authentication") ? _("sign in again") :
               !strcmp(c->reason, "network") ? _("offline") : _("needs attention");
    return !strcmp(c->state, "ready") ? _("online") : !strcmp(c->state, "mounting") ? _("connecting") :
           !strcmp(c->state, "refreshing") ? _("refreshing") : !strcmp(c->state, "unmounted") ? _("unmounted") : _("needs attention");
}

static void mode_string(mode_t m, char *out)
{
    static const char rwx[] = "rwx";
    out[0] = S_ISDIR(m) ? 'd' : S_ISLNK(m) ? 'l' : '-';
    for (int i = 0; i < 9; i++) out[1 + i] = (m & (1 << (8 - i))) ? rwx[i % 3] : '-';
    out[10] = '\0';
}

/* A user's (group: a group's) name, or its number; the last 16 of each kept. */
static const char *id_name(unsigned int id, int group)
{
    static struct { unsigned int id; int set; char name[32]; } cache[2][16];
    static int next[2];
    for (int i = 0; i < 16; i++)
        if (cache[group][i].set && cache[group][i].id == id) return cache[group][i].name;
    struct passwd *pw = group ? NULL : getpwuid((uid_t)id);
    struct group *gr = group ? getgrgid((gid_t)id) : NULL;
    const char *name = pw ? pw->pw_name : gr ? gr->gr_name : NULL;
    int slot = next[group]++ % 16;
    cache[group][slot].id = id;
    cache[group][slot].set = 1;
    if (name && name[0]) snprintf(cache[group][slot].name, sizeof cache[group][slot].name, "%.31s", name);
    else snprintf(cache[group][slot].name, sizeof cache[group][slot].name, "%u", id);
    return cache[group][slot].name;
}



/*
 * A copy, or a move across filesystems, in progress (copy_begin to
 * copy_end). Each item is written under a hidden name in the destination
 * folder (temp) and renamed to its own name only once it is whole (on a
 * drive without the no-replace rename, written under its own name, created
 * exclusively: copy_item); what is unfinished is removed when it fails, when
 * it is stopped (Esc, the window's close) and when the program is asked to
 * end (SIGTERM, home's Stop: the copy stops at the next chunk, its temp
 * goes, then the program ends as the signal would have ended it). Between
 * chunks the window keeps answering: its progress is drawn, new sizes are
 * taken, Esc and the close are asked about.
 */
enum { COPY_GOING, COPY_STOPPED, COPY_TERMINATED };
#define COPY_TEMP ".locachy-copy-" /* + the process id and a number */
static struct {
    int active, moving, stop;
    long long done, total;     /* of the item being copied */
    double shown, drawn;       /* when the keys were last looked at, the progress drawn */
    char name[256];            /* its name, for the progress */
    char temp[PATH_MAX];       /* what it is written under; "" when none */
} copying;
static unsigned copy_serial;   /* for the hidden names */
static double copy_tick_interval = 0.05; /* seconds between looks at the keys */
static volatile sig_atomic_t copy_terminated;
static int copy_wake[2] = { -1, -1 };     /* SIGTERM wakes a question waiting for a key */
static struct sigaction copy_saved_term;
static void draw(void);
static void select_output(int output);
static void drag_stop(void);

static void modal_underlay(void *arg) { (void)arg; last_frame.valid = 0; draw(); }

static int repaint_key(int key)
{
    if (key == K_SHOWN) { drag_stop(); pull.on = 0; select_output(-1); }
    if (key != K_SHOWN && key != K_REPAINT) return 0;
    last_frame.valid = 0;
    return 1;
}

/* Unified modal key wait: when arg points to copy_wake[0], aborts on SIGTERM
 * and keeps the window open on K_CLOSE so copy cleanup runs first. */
static int modal_wait_key(void *arg)
{
    int is_copy = arg == &copy_wake[0];
    int key = key_poll_timeout(is_copy ? copy_wake[0] : -1, -1);
    if (key == K_ACT_HOME) return 0; /* process 1's: the modal waits */
    repaint_key(key);
    if (is_copy) {
        if (copy_terminated) return 27;
        if (key == K_CLOSE) key_close_kept();
    }
    return key;
}

enum confirm_mode { CONFIRM, STOP_COPY, CLOSE_COPY };
static int confirm(enum confirm_mode mode, const char *question)
{
    const char *btns[] = { _("Y: yes"), _("N: no"), _("Esc: stay") };
    static const int keys[] = { 'y', 'n', 27 };
    int closing = mode == CLOSE_COPY;
    int r = ui_ask_buttons_run(&(struct ui_buttons){
        .title = mode == CONFIRM ? _("Confirm") : closing ? _("Copy in progress") : _("Stop copying?"),
        .text = question, .buttons = btns, .n = closing ? 3 : 2, .def = 1, .cancel = closing ? 2 : 1,
        .keys = keys, .arg = mode == CONFIRM ? NULL : &copy_wake[0],
        .modal = { .wait = modal_wait_key, .underlay = modal_underlay },
    });
    if (mode == CONFIRM) {
        last_frame.valid = 0;
        if (r == UI_FORM_QUIT) close_asked = 1;
    }
    return r;
}

/* The copy already holds the user scope when it draws progress or a prompt. */
static int file_user(void)
{
    int user = copying.active ? 0 : base_user_enter();
    if (user < 0) report(1, _("Cannot use the user's file permissions: %s."), strerror(errno));
    return user;
}

static void copy_on_term(int sig)
{
    (void)sig;
    int saved = errno;
    copy_terminated = 1;
    if (copy_wake[1] >= 0) { ssize_t r = write(copy_wake[1], "", 1); (void)r; }
    errno = saved;
}

/* Copies (moving >= 0: begin copy/move; moving < 0: end and re-raise SIGTERM if
 * one arrived meanwhile). Returns 1 if stopped when ending, else 0. */
static int copy_state(int moving)
{
    if (moving >= 0) {
        memset(&copying, 0, sizeof copying);
        copying.active = 1;
        copying.moving = moving;
        copying.shown = copying.drawn = base_monotonic();
        copy_terminated = 0;
        if (copy_wake[0] < 0 && pipe2(copy_wake, O_CLOEXEC | O_NONBLOCK) < 0)
            copy_wake[0] = copy_wake[1] = -1;
        struct sigaction sa = { .sa_handler = copy_on_term };
        sigemptyset(&sa.sa_mask);
        sigaction(SIGTERM, &sa, &copy_saved_term);
        return 0;
    }
    int stopped = copying.stop != COPY_GOING;
    char byte;
    copying.active = 0;
    copying.stop = COPY_GOING;
    sigaction(SIGTERM, &copy_saved_term, NULL);
    while (copy_wake[0] >= 0 && read(copy_wake[0], &byte, 1) == 1) {}
    if (copy_terminated) {
        copy_terminated = 0;
        say("files: asked to end during a copy: the unfinished copy was removed");
        raise(SIGTERM);
    }
    return stopped;
}

/* Between chunks: SIGTERM or a stop seen; at most every
 * copy_tick_interval, the progress drawn and the keys looked at. -1: stop. */
static int copy_tick(void)
{
    if (copy_terminated) copying.stop = COPY_TERMINATED;
    if (copying.stop != COPY_GOING || !copying.active) return copying.stop != COPY_GOING ? -1 : 0;
    double now = base_monotonic();
    if (now - copying.shown < copy_tick_interval) return 0;
    int redraw = now - copying.drawn >= 5 * copy_tick_interval;
    if (redraw) copying.drawn = now;
    copying.shown = now;
    for (int i = 0; i <= 16; i++) {
        if (redraw) {
            char done[32], total[32];
            text_human_size(copying.done, done, sizeof done);
            text_human_size(copying.total, total, sizeof total);
            /* TRANSLATORS: %s are a file name, the bytes copied and the bytes in all; Esc is the key. */
            report(0, copying.moving ? _("Moving %s: %s of %s. Esc: stop.") : _("Copying %s: %s of %s. Esc: stop."),
                   copying.name, done, total);
            draw();
            redraw = 0;
        }
        if (i == 16 || copying.stop != COPY_GOING) break;
        int key = key_poll_timeout(copy_wake[0], 0);
        if (copy_terminated) copying.stop = COPY_TERMINATED;
        else if (key == 0) break;
        else if (repaint_key(key)) redraw = 1;
        else {
            int act = key_action(key, keys_modifiers());
            if (act == ACT_QUIT || act == ACT_CANCEL) {
                int closing = act == ACT_QUIT;
                if (closing) {
                    if (key == K_CLOSE) key_close_kept(); /* stays open until copy cleanup */
                    close_asked = 1;
                }
                /* TRANSLATORS: y, n and Esc are keys; keep them. */
                int r = confirm(closing ? CLOSE_COPY : STOP_COPY,
                                closing ? _("The copy is not finished. y: stop it now and close, n: close when it is done, Esc: stay.")
                                        : _("Stop copying? What is not copied yet is not kept. y/N"));
                if (copy_terminated) copying.stop = COPY_TERMINATED;
                else if (r == UI_FORM_QUIT) { close_asked = 1; copying.stop = COPY_STOPPED; }
                else if (r == 0) copying.stop = COPY_STOPPED;
                else if (closing && r == 2) close_asked = 0;
                redraw = 1;
            }
        }
    }
    return copying.stop != COPY_GOING ? -1 : 0;
}

/* Read directory entries without the two navigation names. */
static struct dirent *next_dir_entry(DIR *d)
{
    if (!d) return NULL;
    struct dirent *e;
    do {
        errno = 0;
        e = readdir(d);
    } while (e && (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")));
    return e;
}

/* nftw has no callback context. Copy counts all regular bytes; Properties
 * skips the root, counts the children too, and stops after its work budget. */
static struct tree_usage { long long bytes; int files, dirs, max_children; } usage;

static int count_one(const char *path, const struct stat *st, int flag, struct FTW *ftw)
{
    (void)path;
    if (usage.max_children && !ftw->level) return 0;
    if (flag == FTW_F && S_ISREG(st->st_mode) && st->st_size > 0)
        usage.bytes += st->st_size > LLONG_MAX - usage.bytes ? LLONG_MAX - usage.bytes : st->st_size;
    if (!usage.max_children) return 0;
    if (flag == FTW_D || flag == FTW_DP) usage.dirs++; else usage.files++;
    return usage.files + usage.dirs > usage.max_children;
}

/* A path below a checked folder, without resolving a link in any component;
 * and what shows that a source changed while it was copied. */
enum { BENEATH = RESOLVE_NO_SYMLINKS | RESOLVE_BENEATH, COPY_VERSION = BASE_STAT_SIZE | BASE_STAT_CTIME };

struct copied_entry { char *rel; struct stat st; };
struct move_copy { struct copied_entry *entries; int n, cap; size_t prefix; };

/* Validate the pathname, not just the open (possibly renamed) objects. Before
 * deleting each leaf, recheck its version. Directory metadata changes as we
 * remove our own children; rmdir must still find the same, empty directory. */
static int check_move(const struct move_copy *m, int root, const char *from, int *removed)
{
    for (int i = m->n - 1; i >= 0; i--) {
        const struct copied_entry *e = &m->entries[i];
        char parent[PATH_MAX];
        const char *name = i ? e->rel : from;
        if (base_path_parent(name, parent, sizeof parent) < 0) return -1;
        int fd = i ? base_openat2(root, parent, O_PATH | O_DIRECTORY, BENEATH) : open(parent, O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) return -1;
        name = base_path_name(name);
        int dir = S_ISDIR(e->st.st_mode);
        struct stat st;
        int rc = fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW);
        if (!rc && !base_stat_matches(&st, &e->st, removed && dir ? 0 : COPY_VERSION)) {
            /* Removing another name of a hard link changes only its link count
             * and ctime; a data change still changes size or modification time. */
            if (!(removed && S_ISREG(st.st_mode) && st.st_nlink < e->st.st_nlink &&
                  base_stat_matches(&st, &e->st, BASE_STAT_SIZE | BASE_STAT_MTIME))) {
                errno = ESTALE;
                rc = -1;
            }
        }
        if (!rc && removed) {
            if (copy_terminated) { errno = ECANCELED; rc = -1; }
            else if (!(rc = unlinkat(fd, name, dir ? AT_REMOVEDIR : 0))) (*removed)++;
        }
        base_close(fd);
        if (rc < 0) return -1;
    }
    return 0;
}

/* Copy the opened object, creating the destination exclusively. When moving
 * between filesystems, sync bottom-up before the caller can remove the source.
 * Unlink a failed regular copy before closing it: a FUSE cache may upload on
 * close, but will not upload a file removed while open. */
static int copy_tree(int source, const char *to, struct move_copy *move)
{
    struct stat st, after;
    if (copy_tick() < 0) { errno = ECANCELED; return -1; }
    if (fstat(source, &st) < 0) return -1;
    if (move) {
        if (!base_grow(&move->entries, &move->cap, (size_t)move->n + 1, sizeof *move->entries)) return -1;
        char *rel = strdup(to + move->prefix + (move->n != 0));
        if (!rel) return -1;
        move->entries[move->n++] = (struct copied_entry){ rel, st };
    }
    if (S_ISLNK(st.st_mode)) {
        char link[PATH_MAX];
        ssize_t n = readlinkat(source, "", link, sizeof link);
        if (n < 0) return -1;
        if (n == sizeof link) { errno = ENAMETOOLONG; return -1; }
        link[n] = '\0';
        return symlink(link, to);
    }
    if (S_ISDIR(st.st_mode)) {
        int fd = openat(source, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) return -1;
        DIR *d = fdopendir(fd);
        if (!d) { base_close(fd); return -1; }
        if (mkdir(to, (st.st_mode & 0777) | 0700) < 0) { int e = errno; closedir(d); errno = e; return -1; }
        int failed = 0;
        struct dirent *de;
        while (!failed && (de = next_dir_entry(d))) {
            char dst[PATH_MAX];
            int child = openat(fd, de->d_name, O_PATH | O_NOFOLLOW | O_CLOEXEC);
            failed = child < 0 || base_path_join(dst, sizeof dst, to, de->d_name) < 0 || copy_tree(child, dst, move) < 0;
            base_close(child);
        }
        int saved = errno;
        failed |= saved != 0;
        if (closedir(d) < 0 && !failed) { failed = 1; saved = errno; }
        if (!failed && move) {
            fd = open(to, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (fd < 0 || fsync(fd) != 0 || fstat(source, &after) < 0) { failed = 1; saved = errno; }
            else if (!base_stat_matches(&st, &after, COPY_VERSION)) { failed = 1; saved = ESTALE; }
            base_close(fd);
        }
        if (failed) { base_remove_tree(to); errno = saved == EEXIST ? EIO : saved; return -1; }
        return 0;
    }
    if (!S_ISREG(st.st_mode)) { errno = ENOTSUP; return -1; }
    char proc[64], buf[65536];
    snprintf(proc, sizeof proc, "/proc/self/fd/%d", source);
    int in = open(proc, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (in < 0) return -1;
    /* Like cp without -p: no setuid, setgid or sticky bit. */
    int out = open(to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, st.st_mode & 0777);
    int saved = out < 0 ? errno : 0;
    off_t bytes = 0;
    while (!saved) {
        ssize_t n = read(in, buf, sizeof buf);
        if (!n) break;
        if (n < 0 && errno == EINTR && !copy_terminated) continue;
        if (n < 0 || base_write_all_cancel(out, buf, (size_t)n, 0, &copy_terminated) != 0) { saved = errno; break; }
        if (move) {
            if (n > st.st_size - bytes) { saved = ESTALE; break; }
            bytes += n;
        }
        copying.done += n > LLONG_MAX - copying.done ? LLONG_MAX - copying.done : n;
        if (copy_tick() < 0) saved = ECANCELED;
    }
    if (!saved && move) {
        if (fstat(in, &after) < 0 || fsync(out) < 0) saved = errno;
        else if (bytes != st.st_size || !base_stat_matches(&st, &after, COPY_VERSION)) saved = ESTALE;
    }
    base_close(in);
    if (out >= 0) {
        if (saved) unlink(to);
        if (close(out) < 0 && !saved) { saved = errno; unlink(to); }
    }
    errno = saved;
    return saved ? -1 : 0;
}

/* Never replace a name created meanwhile. A drive without the atomic
 * primitive allows the exclusive copy path, but cannot safely rename/move
 * on the same drive. EINVAL for a folder into itself is not that. */
static int rename_unprotected;

static int rename_new(const char *from, const char *to)
{
    size_t n = strlen(from);
    int r = renameat2(AT_FDCWD, from, AT_FDCWD, to, RENAME_NOREPLACE);
    rename_unprotected = r != 0 && (errno == EINVAL || errno == EOPNOTSUPP || errno == ENOSYS) &&
                         !(strncmp(to, from, n) == 0 && to[n] == '/');
    return r;
}

/* Has dir's drive no atomic no-replace rename (as with FUSE drives without
 * rename2, including rclone's mounts)? Asked of the drive
 * itself, never by a racy look: an empty file of ours under a hidden name is
 * so renamed to another, then removed before it is closed (nothing of it
 * reaches a cloud). 0 too when that file cannot be made: the copy says why. */
static int no_rename2(const char *dir)
{
    char a[PATH_MAX], b[PATH_MAX];
    const char *d = strcmp(dir, "/") == 0 ? "" : dir;
    unsigned k = copy_serial++;
    if (snprintf(a, sizeof a, "%s/" COPY_TEMP "%d-%u", d, (int)getpid(), k) >= (int)sizeof a ||
        snprintf(b, sizeof b, "%s-probe", a) >= (int)sizeof b) return 0;
    int fd = open(a, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return 0;
    int was = rename_unprotected;
    int r = rename_new(a, b), missing = rename_unprotected;
    rename_unprotected = was;
    unlink(r == 0 ? b : a);
    close(fd);
    return missing;
}

#define UNPROTECTED_NOTICE N_("This drive cannot rename without overwrite protection: nothing was changed.")
#define MOVE_UNPROTECTED_NOTICE N_("This drive cannot move within itself without overwrite protection: nothing was moved.")

/* from copied whole to to (not there): written under a hidden name in to's
 * folder, then renamed. On a drive without the no-replace rename it is
 * written under its own name instead, created exclusively as the hidden one
 * is (rclone's VFS keeps O_EXCL and mkdir, and uploads a file once it is
 * closed, whole), so a name created meanwhile is still never replaced.
 * 0, -1 with no published copy (errno), or MOVE_* with a full copy left.
 * A device or
 * a socket is not copied (-1, ENOTSUP). A move first tries exclusive rename,
 * and copies only on EXDEV. Restoring from Trash also creates missing parent
 * directories and removes the metadata only once the move succeeds. */
enum { MOVE_COPY_RETAINED = -2, MOVE_REMOVAL_FAILED = -3 };

static int copy_item(const char *from, const char *to, int move, const char *trash_info, int pinned)
{
    char dir[PATH_MAX];
    struct stat st;
    int r = 0;
    if (base_path_parent(to, dir, sizeof dir) < 0 || (trash_info && base_mkdir_p(dir, 0755) < 0)) return -1;
    if (move) {
        if (rename_new(from, to) == 0) goto finished;
        if (errno != EXDEV) return -1;
    }
    int in_place = no_rename2(dir);
    base_copy_z(copying.name, sizeof copying.name, base_path_name(to));
    copying.done = copying.total = 0;
    int source = pinned < 0 ? open(from, O_PATH | O_NOFOLLOW | O_CLOEXEC) : pinned;
    struct stat version, dest;
    struct move_copy snapshot = { 0 };
    if (source < 0 || fstat(source, &version) < 0) { r = -1; goto cleanup; }
    if (S_ISDIR(version.st_mode)) {
        char proc[64];
        snprintf(proc, sizeof proc, "/proc/self/fd/%d/.", source);
        usage = (struct tree_usage){ 0 };
        nftw(proc, count_one, 16, FTW_PHYS);
        copying.total = usage.bytes;
    } else if (S_ISREG(version.st_mode)) copying.total = version.st_size;
    do {
        if (in_place) base_copy_z(copying.temp, sizeof copying.temp, to);
        else if (snprintf(copying.temp, sizeof copying.temp, "%s/" COPY_TEMP "%d-%u", strcmp(dir, "/") ? dir : "",
                          (int)getpid(), copy_serial++) >= (int)sizeof copying.temp) {
            errno = ENAMETOOLONG;
            r = -1;
            goto cleanup;
        }
        snapshot.prefix = strlen(copying.temp);
        r = copy_tree(source, copying.temp, move ? &snapshot : NULL);
        if (r < 0 && errno == EEXIST && !in_place && snapshot.n) free(snapshot.entries[--snapshot.n].rel);
    } while (r < 0 && errno == EEXIST && !in_place && !copy_terminated);
    if (r < 0) goto cleanup;
    int published = in_place, dest_known = lstat(copying.temp, &dest) == 0;
    if (!dest_known) r = in_place ? MOVE_COPY_RETAINED : -1;
    else if (copy_tick() < 0) { errno = ECANCELED; r = -1; }
    else if ((move && check_move(&snapshot, source, from, NULL) < 0) ||
        (!in_place && rename_new(copying.temp, to) < 0)) r = -1;
    else published = 1;
    if (r == 0 && move) {
        int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC), removed = 0;
        if (fd < 0 || fsync(fd) < 0 || check_move(&snapshot, source, from, NULL) < 0) r = -1;
        else if (check_move(&snapshot, source, from, &removed) < 0) r = removed ? MOVE_REMOVAL_FAILED : -1;
        base_close(fd);
    }
    if (r == -1 && dest_known) {
        int saved = errno;
        const char *owned = published ? to : copying.temp;
        if (lstat(owned, &st) == 0 && base_stat_matches(&st, &dest, 0)) {
            if (base_remove_tree(owned) < 0 && published) r = MOVE_COPY_RETAINED;
        } else if (published) r = MOVE_COPY_RETAINED;
        errno = saved;
    }
cleanup:
    copying.temp[0] = '\0';
    while (snapshot.n) free(snapshot.entries[--snapshot.n].rel);
    free(snapshot.entries);
    if (pinned < 0) base_close(source);
finished:
    mark_touch(NULL, 0);
    if (r == 0 && trash_info) unlink(trash_info);
    if (r < -1) {
        int saved = errno;
        report(1, r == MOVE_COPY_RETAINED ? _("The source %s was kept; a copy remains at %s: %s.") :
                  _("A complete copy is at %2$s; removing the source %1$s did not finish: %3$s."), from, to, strerror(saved));
        errno = saved;
    }
    return r;
}

/*
 * The Trash, as the FreeDesktop.org Trash specification 1.0 has it: the home
 * trash ~/.local/share/Trash (XDG_DATA_HOME's), and on a drive in ~/Drives,
 * $topdir/.Trash/1000 (where $topdir/.Trash is a sticky folder, not a link)
 * or else $topdir/.Trash-1000. Each holds files/NAME and info/NAME.trashinfo
 * (Path, URL-escaped, absolute in the home trash and relative to $topdir in
 * a drive's; DeletionDate, local time). All of it the user's (fsuid 1000).
 */
struct trash_root { char path[PATH_MAX]; int files, info, is_home; };

/* The home data directory can live on a separate filesystem or behind a
 * user-owned link; pin that directory, then require a real Trash under it. */
static int open_trash(int top, const char *rel, const char *path, struct trash_root *out, int create)
{
    int is_home = top == AT_FDCWD;
    int parent = top;
    if (is_home) {
        char data[PATH_MAX];
        if (base_path_parent(path, data, sizeof data) < 0 || (create && base_mkdir_p(data, 0700) < 0)) return 0;
        parent = open(data, O_PATH | O_DIRECTORY | O_CLOEXEC);
        rel = "Trash";
    } else if (!strncmp(rel, ".Trash/", 7)) {
        parent = openat(top, ".Trash", O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        struct stat st;
        if (parent >= 0 && (fstat(parent, &st) != 0 || !(st.st_mode & S_ISVTX))) {
            close(parent);
            errno = EPERM;
            return 0;
        }
        rel += 7;
    }
    if (parent < 0) return 0;
    int flags = O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    if (create && mkdirat(parent, rel, 0700) < 0 && errno != EEXIST) {
        if (parent != top) base_close(parent);
        return 0;
    }
    int root = openat(parent, rel, O_PATH | flags);
    if (parent != top) base_close(parent);
    if (root < 0) return 0;
    struct stat st, volume;
    int files = -1, info = -1;
    if (fstat(is_home ? root : top, &volume) == 0 && fstat(root, &st) == 0) {
        if (st.st_dev != volume.st_dev) errno = EXDEV;
        else if (!create || ((mkdirat(root, "files", 0700) == 0 || errno == EEXIST) &&
                             (mkdirat(root, "info", 0700) == 0 || errno == EEXIST))) {
            files = openat(root, "files", O_RDONLY | flags);
            if (files >= 0) info = openat(root, "info", O_RDONLY | flags);
        }
    }
    base_close(root);
    int ok = files >= 0 && info >= 0 && fstat(files, &st) == 0 && st.st_dev == volume.st_dev &&
             fstat(info, &st) == 0 && st.st_dev == volume.st_dev;
    if (!ok) { base_close(files); base_close(info); return 0; }
    *out = (struct trash_root){ .files = files, .info = info, .is_home = is_home };
    base_copy_z(out->path, sizeof out->path, path);
    return 1;
}

static int trash_roots(struct trash_root *out, int max)
{
    int n = 0;
    char path[PATH_MAX];
    if (base_path_join(path, sizeof path, home, ".local/share/Trash") == 0)
        n += open_trash(AT_FDCWD, "Trash", path, &out[n], 0);
    if (base_path_join(path, sizeof path, home, "Drives") < 0) return n;
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    DIR *drives = fd < 0 ? NULL : fdopendir(fd);
    if (!drives) { base_close(fd); return n; }
    struct dirent *e;
    while (n < max && (e = next_dir_entry(drives))) {
        if (e->d_name[0] == '.') continue;
        int top = openat(fd, e->d_name, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (top < 0) continue;
        for (int k = 0; k < 2 && n < max; k++) {
            char rel[32];
            snprintf(rel, sizeof rel, k ? ".Trash-%d" : ".Trash/%d", USER);
            if (snprintf(path, sizeof path, "%s/Drives/%s/%s", home, e->d_name, rel) < (int)sizeof path)
                n += open_trash(top, rel, path, &out[n], 0);
        }
        close(top);
    }
    closedir(drives);
    return n;
}

/* Where the trashed file of a .trashinfo is: root/files/NAME, root/info/NAME.trashinfo. */
static int trash_paths(const char *root, const char *name, char *file, char *info, size_t size)
{
    return (!file || snprintf(file, size, "%s/files/%s", root, name) < (int)size) &&
           (!info || snprintf(info, size, "%s/info/%s.trashinfo", root, name) < (int)size) ? 0 : -1;
}

static const char *shown_name(const struct file *f) { return f->origin ? display_path_name(f->origin) : f->name; }

static const char *file_ext(const struct file *f)
{
    if (f->dir) return "";
    const char *base = shown_name(f), *dot = strrchr(base, '.');
    return dot && dot != base && dot[1] ? dot + 1 : "";
}

/* Where item i is: in its folder, in the Trash's files, or at its found path. */
static int item_path(const struct pane *p, int i, char *out, size_t size)
{
    const struct file *f = &p->list[i];
    if (f->troot) return trash_paths(f->troot, f->name, out, NULL, size);
    if (is_search(p) && f->origin) {
        size_t len = strlen(f->origin);
        base_copy_z(out, size, f->origin);
        return len < size ? 0 : -1;
    }
    return base_path_join(out, size, p->cwd, f->name);
}

static void item_size(const struct pane *p, struct file *f, int i, char *out, size_t size)
{
    if (!f->dir) { text_human_size(f->size, out, size); return; }
    int cnt = -1;
    if (!cloud_at(p->cwd)) { /* A painted row must not list its remote children. */
        if (f->items < 0) {
            char path[PATH_MAX];
            int count = 0;
            if (item_path(p, i, path, sizeof path) == 0) {
                int user = file_user();
                DIR *d = user < 0 ? NULL : opendir(path);
                for (struct dirent *e; count < 99999 && (e = next_dir_entry(d));)
                    if (hidden || e->d_name[0] != '.') count++;
                if (d) closedir(d); else count = -1;
                if (user >= 0) base_user_leave(user, 0);
            }
            f->items = count;
        }
        cnt = f->items;
    }
    if (cnt >= 0) snprintf(out, size, P_("%d item", "%d items", cnt), cnt);
    else base_copy_z(out, size, _("Folder"));
}

/* The type of item i (open_type, as the user sees it), looked up once. */
static const char *item_type(struct pane *p, int i)
{
    struct file *f = &p->list[i];
    if (!f->type[0]) {
        char path[PATH_MAX];
        int ok = 1;
        if (f->dir) snprintf(f->type, sizeof f->type, "inode/directory");
        else {
            int user = file_user();
            ok = user >= 0 && item_path(p, i, path, sizeof path) == 0 && open_type(path, f->type, sizeof f->type) == 0;
            if (user >= 0) base_user_leave(user, 0);
        }
        if (!ok || !f->type[0]) snprintf(f->type, sizeof f->type, "application/octet-stream");
    }
    return f->type;
}

/* Free a pane's entries; with whole, also free its array and history stacks. */
static void pane_clear(struct pane *p, int whole)
{
    while (p->nlist > 0) {
        struct file *f = &p->list[--p->nlist];
        free(f->troot);
        free(f->origin);
        f->troot = f->origin = NULL;
    }
    if (!whole) return;
    free(p->list);
    for (int i = 0; i < p->nback; i++) { free(p->back[i].path); free(p->back[i].keep); }
    for (int i = 0; i < p->nfwd; i++) { free(p->fwd[i].path); free(p->fwd[i].keep); }
    memset(p, 0, sizeof *p);
}

static struct file *new_entry(struct pane *p, const char *name, int dir, int link, mode_t mode,
                              uid_t uid, gid_t gid, long long size, time_t mtime, int exec)
{
    if (p->nlist >= MAX_FILES || !base_grow(&p->list, &p->cap, (size_t)p->nlist + 1, sizeof *p->list)) return NULL;
    struct file *f = &p->list[p->nlist++];
    *f = (struct file){ .dir = dir, .link = link, .mode = mode, .uid = uid, .gid = gid,
                        .size = size, .mtime = mtime, .exec = exec, .items = -1 };
    base_copy_z(f->name, sizeof f->name, name);
    return f;
}

static int shown(const char *name, const char *filter)
{
    return (hidden || name[0] != '.') && (!filter[0] || strcasestr(name, filter));
}

static struct file *stat_entry(struct pane *p, const char *name, const char *path)
{
    if (strlen(name) >= sizeof p->list[0].name) return NULL;
    struct stat st = { 0 }, lst = { 0 };
    int link = 0;
    if (lstat(path, &lst) == 0) {
        link = S_ISLNK(lst.st_mode);
        if (!link || stat(path, &st) < 0) st = lst;
    }
    return new_entry(p, name, S_ISDIR(st.st_mode), link, link ? lst.st_mode : st.st_mode,
                     st.st_uid, st.st_gid, st.st_size, st.st_mtime, S_ISREG(st.st_mode) && (st.st_mode & 0111));
}

static struct pane *search_pane;
static int search_glob;

static int search_visit(const char *path, const struct stat *st, int flag, struct FTW *ftw)
{
    (void)st;
    if (ftw->level == 0) return 0;
    const char *base = path + ftw->base;
    if (!hidden && base[0] == '.') {
        return flag == FTW_D ? FTW_SKIP_SUBTREE : 0;
    }
    if (search_pane->nlist >= 5000) return 1;
    int match = search_glob ? fnmatch(search_pane->search_query, base, FNM_CASEFOLD) == 0 :
                              strcasestr(base, search_pane->search_query) != NULL;
    if (!match || !shown(base, search_pane->filter) || strlen(base) >= sizeof search_pane->list[0].name) return 0;
    struct file *f = stat_entry(search_pane, base, path);
    if (!f) return 1;
    if (!(f->origin = strdup(path))) search_pane->nlist--;
    return 0;
}

/* The sort of a pane where it is: the Trash's columns are the deletion
 * date and the original location in place of the date and the type. */
static int sort_key(const struct pane *p, int sort)
{
    if (is_trash(p)) return sort == SORT_MTIME ? SORT_DELETED : sort == SORT_TYPE ? SORT_ORIGIN : sort;
    if (is_search(p) && sort == SORT_TYPE) return SORT_ORIGIN;
    return sort == SORT_DELETED ? SORT_MTIME : sort == SORT_ORIGIN ? SORT_TYPE : sort;
}

/* Folders first unless mingle_dirs is on, then the sort's key, then the name. */
static int compare(const void *a, const void *b, void *arg)
{
    const int *sort = arg;
    int sort_by = sort[0];
    const struct file *x = a, *y = b;
    if (!mingle_dirs && x->dir != y->dir) return y->dir - x->dir;
    int c = 0;
    if (sort_by == SORT_SIZE) c = (x->size > y->size) - (x->size < y->size);
    else if (sort_by == SORT_MTIME) c = (x->mtime > y->mtime) - (x->mtime < y->mtime);
    else if (sort_by == SORT_DELETED) c = (x->deleted > y->deleted) - (x->deleted < y->deleted);
    else if (sort_by == SORT_TYPE) c = strcmp(x->type, y->type);
    else if (sort_by == SORT_ORIGIN) c = natural_cmp(x->origin ? x->origin : "", y->origin ? y->origin : "", sort_case);
    else if (sort_by == SORT_EXT) c = natural_cmp(file_ext(x), file_ext(y), sort_case);
    else if (sort_by == SORT_PERM) {
        char pa[16], pb[16];
        mode_string(x->mode, pa); mode_string(y->mode, pb);
        c = strcmp(pa, pb);
    } else if (sort_by == SORT_OWNER) {
        char oa[64], ob[64];
        snprintf(oa, sizeof oa, "%.20s:%.20s", id_name(x->uid, 0), id_name(x->gid, 1));
        snprintf(ob, sizeof ob, "%.20s:%.20s", id_name(y->uid, 0), id_name(y->gid, 1));
        c = strcmp(oa, ob);
    }
    if (!c) c = natural_cmp(shown_name(x), shown_name(y), sort_case);
    if (!c) c = strcmp(x->name, y->name);
    return sort[1] ? -c : c;
}

/* p sorted, keep (a name) selected if it is there. */
static void sort_pane(struct pane *p, const char *keep)
{
    int sort[] = { sort_key(p, p->sort), p->desc };
    for (int i = 0; sort[0] == SORT_TYPE && i < p->nlist; i++) item_type(p, i);
    qsort_r(p->list, (size_t)p->nlist, sizeof *p->list, compare, sort);
    list_epoch++;
    p->sel = 0;
    for (int i = 0; keep && keep[0] && i < p->nlist; i++)
        if (strcmp(p->list[i].name, keep) == 0) p->sel = i;
}

/* p's folder (or Trash, or Search) as the user sees it, the filter applied;
 * keep (a name) selected if it is there. */
static void load_pane(struct pane *p, const char *keep, int reset_top)
{
    char name[256];
    base_copy_z(name, sizeof name, keep ? keep : "");
    p->vfs_valid = 0;
    if (!is_trash(p) && !is_search(p) && cloud_at(p->cwd)) { cloud_begin(p, p->cwd, CLOUD_READ); return; }
    if (drag.mode != DRAG_NONE && p == &tabs[cur_tab].pane[drag.pane]) drag_stop();
    pane_clear(p, 0);
    p->nhidden = p->sel = 0;
    mark_touch(p, 1);
    if (is_trash(p)) {
        struct trash_root roots[16];
        int user = file_user();
        if (user < 0) return;
        int n = trash_roots(roots, sizeof roots / sizeof *roots);
        for (int r = 0; r < n; r++) {
            struct trash_root *root = &roots[r];
            DIR *d = fdopendir(root->info);
            for (struct dirent *e; (e = next_dir_entry(d));) {
                char tname[256], file[PATH_MAX], origin[PATH_MAX], line[PATH_MAX * 3 + 16], path[PATH_MAX] = "";
                size_t len = strlen(e->d_name);
                time_t deleted = 0;
                struct stat st;
                if (len <= 10 || len - 10 >= sizeof tname || strcmp(e->d_name + len - 10, ".trashinfo") != 0) continue;
                snprintf(tname, sizeof tname, "%.*s", (int)(len - 10), e->d_name);
                if (!archive_plain_name(tname) || fstatat(root->files, tname, &st, AT_SYMLINK_NOFOLLOW) < 0) continue;
                int fd = openat(dirfd(d), e->d_name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
                FILE *in = fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size <= (off_t)sizeof line ? fdopen(fd, "r") : NULL;
                if (!in) { base_close(fd); continue; }
                int head = 0;
                while (fgets(line, sizeof line, in)) {
                    line[strcspn(line, "\r\n")] = '\0';
                    if (strcmp(line, "[Trash Info]") == 0) head = 1;
                    else if (head && strncmp(line, "Path=", 5) == 0) {
                        if (base_percent_path_decode(line + 5, path, sizeof path) < 0) path[0] = '\0';
                    } else if (head && strncmp(line, "DeletionDate=", 13) == 0) {
                        struct tm tm = { 0 };
                        if (sscanf(line + 13, "%d-%d-%dT%d:%d:%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) == 6) {
                            tm.tm_year -= 1900; tm.tm_mon -= 1; tm.tm_isdst = -1;
                            deleted = mktime(&tm);
                        }
                    } else if (line[0] == '[') head = 0;
                }
                int read_error = ferror(in);
                fclose(in);
                if (read_error) continue;
                int orig_ok = 0;
                int bad_dotdot = 0;
                for (const char *pp = path; *pp;) {
                    size_t clen = strcspn(pp, "/");
                    if (clen == 2 && pp[0] == '.' && pp[1] == '.') { bad_dotdot = 1; break; }
                    pp += clen;
                    while (*pp == '/') pp++;
                }
                if (bad_dotdot) continue;
                if (path[0] == '/') {
                    if (root->is_home) { base_copy_z(origin, sizeof origin, path); orig_ok = 1; }
                } else if (path[0]) {
                    char top[PATH_MAX], up[PATH_MAX];
                    base_path_parent(root->path, top, sizeof top);
                    if (strcmp(base_path_name(top), ".Trash") == 0) { base_path_parent(top, up, sizeof up); base_copy_z(top, sizeof top, up); }
                    orig_ok = base_path_join(origin, sizeof origin, top, path) == 0;
                }
                if (!orig_ok || !shown(display_path_name(origin), p->filter)) continue;
                snprintf(file, sizeof file, "/proc/self/fd/%d/%s", root->files, tname);
                struct file *f = stat_entry(p, tname, file);
                if (!f) continue;
                f->troot = strdup(root->path); f->origin = strdup(origin); f->deleted = deleted;
                if (!f->troot || !f->origin) { free(f->troot); free(f->origin); p->nlist--; }
            }
            if (d) closedir(d); else close(root->info);
            close(root->files);
        }
        base_user_leave(user, 0);
    } else if (is_search(p)) {
        if (p->search_root[0] && p->search_query[0]) {
            search_pane = p;
            search_glob = strpbrk(p->search_query, "*?[") != NULL;
            int user = file_user();
            if (user >= 0) base_user_leave(user, nftw(p->search_root, search_visit, 16, FTW_PHYS | FTW_ACTIONRETVAL));
            search_pane = NULL;
        }
    } else {
        int user = file_user();
        if (user < 0) return;
        DIR *d = opendir(p->cwd);
        for (struct dirent *e; d && (e = next_dir_entry(d));) {
            char path[PATH_MAX];
            if (!hidden && e->d_name[0] == '.') { p->nhidden++; continue; }
            if (shown(e->d_name, p->filter) && base_path_join(path, sizeof path, p->cwd, e->d_name) == 0)
                stat_entry(p, e->d_name, path);
        }
        if (d) closedir(d);
        else report(1, _("Cannot read %s."), p->cwd);
        base_user_leave(user, 0);
    }
    sort_pane(p, name);
    if (reset_top) {
        if (!name[0]) p->top = 0;
        p->follow_sel = name[0] != '\0';
    }
}

static const char *selected_name(const struct pane *p)
{
    return p->nlist ? p->list[p->sel].name : "";
}

static void cloud_cancel(void)
{
    if (!cloud_job.child.pid) return;
    base_child_close(&cloud_job.child);
    close(cloud_job.fd);
    memset(&cloud_job, 0, sizeof cloud_job);
}

static void cloud_begin(struct pane *p, const char *path, int stage)
{
    unsigned pass = stage == CLOUD_READ ? cloud_reloading : 0;
    if (cloud_job.child.pid) {
        /* The folder's read goes on, unless it began before this pass's operation. */
        if (!strcmp(cloud_job.path, path) && stage == CLOUD_READ && (!pass || cloud_job.pass == pass)) return;
        cloud_cancel();
    }
    struct passwd *pw = getpwuid(USER);
    if (!pw) return;
    int fd = memfd_create("files-cloud", MFD_CLOEXEC);
    if (fd < 0) { report(1, _("Cannot start the cloud drive operation.")); return; }
    char env_home[PATH_MAX + 8], env_user[128];
    snprintf(env_home, sizeof env_home, "HOME=%s", pw->pw_dir);
    snprintf(env_user, sizeof env_user, "USER=%.120s", pw->pw_name);
    char *const env[] = { env_home, env_user, "PATH=/usr/bin", "LANG=C.UTF-8", NULL };
    char *const read_args[] = { CLOUD_LIST, (char *)path, NULL };
    char *const control_args[] = { CLOUD_CLIENT, stage == CLOUD_REFRESH ? "--refresh" : "--unmount", (char *)path, NULL };
    char *const *argv = stage == CLOUD_READ ? read_args : control_args;
    unsigned flags = BASE_SANDBOX_NNP;
    if (geteuid() == 0)
        flags |= BASE_SANDBOX_NEWNET | BASE_SANDBOX_IDS | BASE_SANDBOX_CLEAR_GROUPS | BASE_SANDBOX_CLEAR_CAPS;
    struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 40000 };
    sigset_t none;
    sigemptyset(&none);
    if (((flags & BASE_SANDBOX_IDS) && (!pw->pw_uid || !pw->pw_gid)) ||
        base_child_start(&cloud_job.child, &(struct base_child_spec){
        .path = argv[0], .argv = argv, .envp = env, .mask = &none,
        .map = &(struct base_fd_map){ fd, STDOUT_FILENO }, .nmaps = 1,
        .sandbox = &(struct base_child_sandbox){ .flags = flags, .uid = pw->pw_uid, .gid = pw->pw_gid },
        .flags = BASE_CHILD_SESSION | BASE_CHILD_CLOSE_FDS | BASE_CHILD_DEFAULT_NULL,
        .deadline = &deadline, .grace_ms = 20,
    }) < 0) {
        cloud_job.child.pid = 0;
        close(fd);
        report(1, _("Cannot start the cloud drive operation."));
        return;
    }
    cloud_job.fd = fd;
    cloud_job.stage = stage;
    cloud_job.top = p ? p->top : 0;
    cloud_job.hidden = hidden;
    cloud_job.pass = pass;
    base_copy_z(cloud_job.path, sizeof cloud_job.path, path);
    base_copy_z(cloud_job.keep, sizeof cloud_job.keep, p ? selected_name(p) : "");
    if (!pass) {
        report(0, "%s", stage == CLOUD_REFRESH ? _("Refreshing cloud drive...") :
               stage == CLOUD_READ ? _("Reading cloud drive...") : _("Unmounting cloud drive..."));
    }
}

/* A quiet reload keeps the operation's notice, unless the cloud read fails.
 * On an explicit refresh, the cloud worker refreshes first. */
static void reload_all(int refresh)
{
    cloud_discover();
    if (refresh && cloud_at(P->cwd)) { cloud_begin(P, P->cwd, CLOUD_REFRESH); return; }
    mark_touch(NULL, 0);
    if (++cloud_passes == 0) cloud_passes = 1;
    cloud_reloading = cloud_passes;
    for (int t = 0; t < ntabs; t++)
        for (int k = 0; k <= tabs[t].split; k++) {
            struct pane *p = &tabs[t].pane[k];
            load_pane(p, selected_name(p), 0);
        }
    cloud_reloading = 0;
}

static void visit_push(struct place_visit *stack, int *n, const char *path, const char *keep)
{
    if (*n == MAX_HISTORY) {
        free(stack[0].path); free(stack[0].keep);
        memmove(stack, stack + 1, (MAX_HISTORY - 1) * sizeof *stack);
        (*n)--;
    }
    stack[*n].path = strdup(path);
    stack[*n].keep = strdup(keep);
    if (stack[*n].path && stack[*n].keep) (*n)++;
    else { free(stack[*n].path); free(stack[*n].keep); stack[*n].path = stack[*n].keep = NULL; }
}

/* p shows dir (a folder, or TRASH_URL), keep selected; the place it leaves
 * goes into its history (record). 0, or -1 if the user cannot open it. */
static int go_pane(struct pane *p, const char *dir, const char *keep, int record)
{
    char real[PATH_MAX];
    if (strcmp(dir, TRASH_URL) == 0 || strcmp(dir, SEARCH_URL) == 0) {
        base_copy_z(real, sizeof real, dir);
    } else if (cloud_at(dir)) {
        /* The user worker validates/reads the FUSE directory, never the UI. */
        if (strlen(dir) >= sizeof real || strstr(dir, "/../") || strstr(dir, "/./") ||
            !strcmp(display_path_name(dir), "..") || !strcmp(display_path_name(dir), ".")) return -1;
        base_copy_z(real, sizeof real, dir);
    } else {
        int user = file_user();
        if (user < 0) return -1;
        DIR *d = realpath(dir, real) ? opendir(real) : NULL;
        int saved = errno;
        if (d) closedir(d);
        base_user_leave(user, 0);
        if (!d) {
            /* TRANSLATORS: first %s is a folder path, second %s is the system error. */
            report(1, _("Cannot open %s: %s."), dir, strerror(saved));
            return -1;
        }
    }
    if (record && p->cwd[0] && (strcmp(real, p->cwd) != 0 || strcmp(real, SEARCH_URL) == 0)) {
        visit_push(p->back, &p->nback, p->cwd, selected_name(p));
        while (p->nfwd > 0) { free(p->fwd[--p->nfwd].path); free(p->fwd[p->nfwd].keep); p->fwd[p->nfwd].path = p->fwd[p->nfwd].keep = NULL; }
    }
    if (cloud_job.child.pid && strcmp(cloud_job.path, real)) cloud_cancel();
    if (strcmp(p->cwd, real) && cloud_at(real)) {
        pane_clear(p, 0);
        p->sel = p->nhidden = 0;
        mark_touch(p, 1);
    }
    base_copy_z(p->cwd, sizeof p->cwd, real);
    p->filter[0] = '\0';
    msg_sticky = 0;
    load_pane(p, keep, 0);
    p->top = 0;
    p->follow_sel = keep && keep[0];
    return 0;
}

static void open_place(void)
{
    const char *path = places[side_sel];
    if (strcmp(path, TRASH_URL) != 0 && !cloud_at(path)) {
        int user = file_user();
        if (user < 0) return;
        base_user_leave(user, mkdir(path, 0755));
    }
    go_pane(P, path, NULL, 1);
    side = 0;
}

/* A new pane like p: its place, view, sort and zoom; its own history. */
static void pane_like(struct pane *to, const struct pane *p)
{
    memset(to, 0, sizeof *to);
    to->view = p->view; to->sort = p->sort; to->desc = p->desc;
    base_copy_z(to->search_root, sizeof to->search_root, p->search_root);
    base_copy_z(to->search_query, sizeof to->search_query, p->search_query);
    memcpy(to->zoom, p->zoom, sizeof to->zoom);
    if (go_pane(to, p->cwd, selected_name(p), 0) < 0) base_copy_z(to->cwd, sizeof to->cwd, p->cwd);
    to->sel = p->sel < to->nlist ? p->sel : 0;
    to->top = p->top;
    to->follow_sel = 1;
}

/* Switch to tab which (close == 0) or close tab which (close == 1). */
static void tab_select(int which, int close)
{
    if (close) {
        if (ntabs == 1) { report(0, _("This is the only tab.")); return; }
        pane_clear(&tabs[which].pane[0], 1);
        pane_clear(&tabs[which].pane[1], 1);
        memmove(&tabs[which], &tabs[which + 1], (size_t)(ntabs - which - 1) * sizeof *tabs);
        memset(&tabs[--ntabs], 0, sizeof *tabs);
        if (cur_tab > which || cur_tab >= ntabs) cur_tab = cur_tab > 0 ? cur_tab - 1 : 0;
        /* TRANSLATORS: first %d is the current tab number, second %d is the total number of tabs. */
        report(0, _("Tab closed; tab %d of %d."), cur_tab + 1, ntabs);
        return;
    }
    cur_tab = (which + ntabs) % ntabs;
    load_pane(P, selected_name(P), 0);
}

static int marked(struct pane *p)
{
    if (!p->mark_valid) {
        p->mark_count = 0;
        p->mark_bytes = 0;
        for (int i = 0; i < p->nlist; i++) {
            const struct file *f = &p->list[i];
            if (!f->marked) continue;
            p->mark_count++;
            if (!f->dir) p->mark_bytes += f->size;
        }
        p->mark_valid = 1;
    }
    return p->mark_count;
}

/* An unmarked dragged item is independent of the selection; otherwise use
 * the marked items, or the cursor if none are marked. */
static int targets(const struct pane *p, int *idx, int item)
{
    if (item >= 0 && item < p->nlist && !p->list[item].marked) { idx[0] = item; return 1; }
    int n = 0;
    for (int i = 0; i < p->nlist && n < MAX_CLIP; i++)
        if (p->list[i].marked) idx[n++] = i;
    if (!n && p->sel >= 0 && p->sel < p->nlist) idx[n++] = p->sel;
    return n;
}

static void undo_discard(struct undo *u)
{
    while (u->n > 0) free(u->items[--u->n]);
    free(u->items);
    *u = (struct undo){ 0 };
    nundo--;
}

/* A new record on the undo stack (u == NULL), or append a path entry to u. */
static struct undo *undo_push(struct undo *u, int kind, const char *from, const char *to, const char *info)
{
    if (!u) {
        if (nundo == MAX_UNDO) {
            undo_discard(&undos[0]);
            memmove(undos, undos + 1, (size_t)nundo * sizeof *undos);
        }
        undos[nundo] = (struct undo){ .kind = kind };
        return &undos[nundo++];
    }
    const char *paths[] = { from ? from : "", to ? to : "", info ? info : "" };
    size_t a = strlen(paths[0]) + 1, b = strlen(paths[1]) + 1, c = strlen(paths[2]) + 1;
    struct undo_path **items = realloc(u->items, (size_t)(u->n + 1) * sizeof *items);
    if (!items) return NULL;
    u->items = items;
    struct undo_path *item = malloc(sizeof *item + a + b + c);
    if (!item) return NULL;
    item->from = memcpy(item->paths, paths[0], a);
    item->to = memcpy(item->paths + a, paths[1], b);
    item->info = memcpy(item->paths + a + b, paths[2], c);
    u->items[u->n++] = item;
    return u;
}

/* Compare a local-only clipboard with the files that were already public.
 * A Wayland clipboard manager may re-offer the same bytes under a new offer. */
static uint64_t file_clip_hash(char *const *paths, size_t count, int cut)
{
    uint64_t hash = base_fnv1a(UINT64_C(14695981039346656037), &cut, sizeof cut);
    for (size_t i = 0; i < count; i++) hash = base_fnv1a(hash, paths[i], strlen(paths[i]) + 1);
    return hash ? hash : 1;
}

/* paths copied (or moved: cut) into dir, each under a free name; recorded
 * for undo. */
static void transfer(char *const *paths, int n, const char *dir, int cut, const int *pinned)
{
    int done = 0, failed = 0, unprotected = 0, why = 0, retained = 0;
    int user = file_user();
    if (user < 0) return;
    struct undo *u = undo_push(NULL, cut ? UNDO_MOVE : UNDO_COPY, NULL, NULL, NULL);
    copy_state(cut);
    for (int i = 0; i < n && copying.stop == COPY_GOING; i++) {
        const char *base = display_path_name(paths[i]);
        char to[PATH_MAX], from_dir[PATH_MAX];
        int ok;
        rename_unprotected = 0;
        base_path_parent(paths[i], from_dir, sizeof from_dir);
        if (base_path_has_prefix(dir, paths[i])) { errno = EINVAL; ok = 0; } /* into itself */
        else if (cut && strcmp(from_dir, dir) == 0) ok = 1; /* moved to where it is */
        else {
            struct stat st;
            const char *dot = strrchr(base, '.');
            if (!dot || dot == base) dot = base + strlen(base);
            int named = base_path_join(to, sizeof to, dir, base) == 0;
            for (int k = 2; named && lstat(to, &st) == 0; k++) {
                if (k == 1000 || snprintf(to, sizeof to, "%s/%.*s (%d)%s", strcmp(dir, "/") == 0 ? "" : dir,
                                          (int)(dot - base), base, k, dot) >= (int)sizeof to) named = 0;
            }
            if (!named) { errno = ENAMETOOLONG; ok = 0; }
            else {
                int moved = copy_item(paths[i], to, cut, NULL, pinned ? pinned[i] : -1);
                if (moved < -1) { retained = 1; break; } /* said by copy_item */
                ok = moved == 0;
                if (ok) undo_push(u, 0, paths[i], to, NULL);
            }
        }
        done += ok;
        if (!ok && copying.stop == COPY_GOING) { failed++; why = errno; }
        unprotected += !ok && rename_unprotected;
    }
    base_user_leave(user, 0);
    if (u->n == 0) undo_discard(u);
    int stopped = copy_state(-1);
    if (retained) return;
    if (unprotected && !done && unprotected == failed) {
        report(1, "%s", cut ? _(MOVE_UNPROTECTED_NOTICE) : _(UNPROTECTED_NOTICE));
    } else if (unprotected) {
        /* TRANSLATORS: %d is the count of items left as they were. */
        report(1, P_("This drive cannot rename without overwrite protection: %d item was left as it was.",
                     "This drive cannot rename without overwrite protection: %d items were left as they were.",
                     unprotected), unprotected);
    } else if (stopped) {
        /* TRANSLATORS: %d is the count of items finished before the stop. */
        report(1, cut ? P_("Move stopped after %d item; the unfinished one is where it was.",
                           "Move stopped after %d items; the unfinished one is where it was.", done) :
                        P_("Copy stopped after %d item; the unfinished copy was removed.",
                           "Copy stopped after %d items; the unfinished copy was removed.", done), done);
    } else if (cut) {
        /* TRANSLATORS: Ctrl+Z is the key; keep it. */
        report(failed != 0, failed ? P_("Moved %d item; some could not be.", "Moved %d items; some could not be.", done)
                                   : P_("Moved %d item (Ctrl+Z to undo).", "Moved %d items (Ctrl+Z to undo).", done), done);
    } else {
        /* TRANSLATORS: Ctrl+Z is the key; keep it. */
        report(failed != 0, failed ? P_("Copied %d item; some could not be.", "Copied %d items; some could not be.", done)
                                   : P_("Copied %d item (Ctrl+Z to undo).", "Copied %d items (Ctrl+Z to undo).", done), done);
    }
    if (failed && !stopped && !unprotected && why) base_append(msg, sizeof msg, " ", "%s", strerror(why));
}

/* Delete outside the Trash, without prompting (Dolphin), and record undo. */
static void trash_items(struct pane *p, const int *idx, int n)
{
    char what[300], why[128] = "";
    int done = 0;
    if (n == 0) return;
    int user = file_user();
    if (user < 0) return;
    if (n == 1) base_copy_z(what, sizeof what, shown_name(&p->list[idx[0]]));
    else snprintf(what, sizeof what, P_("the %d item", "the %d items", n), n);
    struct undo *u = undo_push(NULL, UNDO_TRASH, NULL, NULL, NULL);
    copy_state(1); /* into the home's Trash from another filesystem: whole or not at all */
    char home_trash[PATH_MAX];
    struct trash_root local;
    if (base_path_join(home_trash, sizeof home_trash, home, ".local/share/Trash") < 0 ||
        !open_trash(AT_FDCWD, "Trash", home_trash, &local, 1)) {
        base_user_leave(user, 0);
        copy_state(-1);
        undo_discard(u);
        report(1, _("Cannot move %s to Trash: %s."), what, strerror(errno));
        return;
    }
    struct stat hs;
    int have_home_device = fstat(local.files, &hs) == 0, retained = 0;
    for (int i = 0; i < n && copying.stop == COPY_GOING; i++) {
        char path[PATH_MAX], to[PATH_MAX], info[PATH_MAX], top[PATH_MAX] = "", actual[PATH_MAX];
        struct stat st;
        if (item_path(p, idx[i], path, sizeof path) < 0 || lstat(path, &st) < 0) {
            base_copy_z(why, sizeof why, strerror(errno));
            continue;
        }
        if (base_path_has_prefix(home_trash, path) || (realpath(home_trash, actual) && base_path_has_prefix(actual, path))) {
            base_copy_z(why, sizeof why, strerror(EINVAL));
            continue;
        }
        struct trash_root drive, *root = &local;
        char drives[PATH_MAX];
        if (have_home_device && st.st_dev != hs.st_dev && base_path_join(drives, sizeof drives, home, "Drives") == 0 &&
            base_path_has_prefix(path, drives) && path[strlen(drives)] == '/') {
            const char *slash = strchr(path + strlen(drives) + 1, '/');
            if (slash) {
                snprintf(top, sizeof top, "%.*s", (int)(slash - path), path);
                int fd = open(top, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                struct stat volume;
                for (int k = 0; fd >= 0 && k < 2 && fstat(fd, &volume) == 0 && volume.st_dev == st.st_dev; k++) {
                    char rel[32], want[PATH_MAX];
                    snprintf(rel, sizeof rel, k ? ".Trash-%d" : ".Trash/%d", USER);
                    if (base_path_join(want, sizeof want, top, rel) == 0 && open_trash(fd, rel, want, &drive, 1)) {
                        root = &drive;
                        break;
                    }
                }
                base_close(fd);
            }
        }
        if (base_path_has_prefix(root->path, path)) {
            if (root == &drive) { close(drive.files); close(drive.info); }
            base_copy_z(why, sizeof why, strerror(EINVAL));
            continue;
        }
        char escaped[PATH_MAX * 3], name[NAME_MAX + 1], entry[NAME_MAX + 1], date[32];
        int result = -1;
        if (base_percent_path_encode(root->is_home ? path : path + strlen(top) + 1, escaped, sizeof escaped) == 0) {
            time_t now = time(NULL);
            strftime(date, sizeof date, "%Y-%m-%dT%H:%M:%S", localtime(&now));
            const char *base = display_path_name(path), *dot = strrchr(base, '.');
            if (!dot || dot == base) dot = base + strlen(base);
            for (int k = 1; k < 1000; k++) {
                int len = k == 1 ? snprintf(name, sizeof name, "%s", base) :
                          snprintf(name, sizeof name, "%.*s.%d%s", (int)(dot - base), base, k, dot);
                if (len < 0 || len >= (int)sizeof name || snprintf(entry, sizeof entry, "%s.trashinfo", name) >= (int)sizeof entry ||
                    trash_paths(root->path, name, to, info, sizeof to) < 0) { errno = ENAMETOOLONG; break; }
                int fd = openat(root->info, entry, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
                if (fd < 0 && errno == EEXIST) continue;
                if (fd < 0) break;
                if (fstatat(root->files, name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
                    close(fd);
                    unlinkat(root->info, entry, 0);
                    continue;
                }
                int wok = dprintf(fd, "[Trash Info]\nPath=%s\nDeletionDate=%s\n", escaped, date) > 0 && fsync(fd) == 0;
                if (close(fd) != 0) wok = 0;
                if (wok && fsync(root->info) == 0) {
                    snprintf(actual, sizeof actual, "/proc/self/fd/%d/%s", root->files, name);
                    result = copy_item(path, actual, 1, NULL, -1);
                }
                if (result == -1) {
                    int saved = errno;
                    unlinkat(root->info, entry, 0);
                    errno = saved;
                }
                break;
            }
        }
        int saved = errno;
        if (root == &drive) { close(drive.files); close(drive.info); }
        if (result == 0) { undo_push(u, 0, path, to, info); done++; }
        else if (result < -1) {
            retained = 1;
            report(1, _("Could not finish moving %s; its copy and record are in Trash: %s."), path, strerror(saved));
            break;
        } else base_copy_z(why, sizeof why, strerror(saved));
    }
    close(local.files);
    close(local.info);
    base_user_leave(user, 0);
    if (u->n == 0) undo_discard(u);
    copy_state(-1);
    if (retained) { reload_all(0); return; }
    if (done == n)
        /* TRANSLATORS: %s is a file name or "the N items"; Ctrl+Z is the key; keep it. */
        report(0, _("Moved %s to Trash (Ctrl+Z to undo)."), what);
    else if (done)
        /* TRANSLATORS: %d is the count moved, first %s is "the N items", second %s is the system error; Ctrl+Z is the key. */
        report(1, _("Moved %d of %s to Trash (Ctrl+Z to undo); the others could not be: %s."), done, what, why);
    else
        /* TRANSLATORS: first %s is a file name or "the N items", second %s is the system error. */
        report(1, _("Cannot move %s to Trash: %s."), what, why);
    reload_all(0);
}

/* Dropped (a drag of items) or Duplicate (dir == NULL): moved (copy: copied)
 * into dir (or from->cwd when dir == NULL), or into the Trash for TRASH_URL. */
static void drop(struct pane *from, int item, const char *dir, int copy)
{
    int idx[MAX_CLIP], n = targets(from, idx, item);
    if (pick_type || n == 0) return;
    if (dir && strcmp(dir, TRASH_URL) == 0) { if (!is_trash(from)) trash_items(from, idx, n); return; }
    /* TRANSLATORS: r is the key; keep it. */
    if (is_trash(from)) { report(1, _("Items in the Trash are restored (r), not moved.")); return; }
    static char paths[MAX_CLIP][PATH_MAX];
    char *list[MAX_CLIP] = { 0 };
    int k = 0;
    for (int i = 0; i < n && k < MAX_CLIP; i++)
        if (item_path(from, idx[i], paths[k], PATH_MAX) == 0) list[k] = paths[k], k++;
    if (!k && !dir) return; /* Duplicate has nothing to copy. */
    transfer(list, k, dir ? dir : from->cwd, !copy, NULL);
    reload_all(0);
}

/* A managed window on the shared display, not a screen of home's.
 * With argv != NULL, asks process 1 (base_open_on) and returns PROGRAM_*.
 * With argv == NULL, asks locachy-seat --window program target and returns
 * PROGRAM_OPEN on ok or PROGRAM_FAILED with the reason in why. */
enum { PROGRAM_FAILED, PROGRAM_OPEN, PROGRAM_ENDED };
static int run_program(char *const argv[], const char *program, const char *target, char *why, size_t size)
{
    if (!argv) {
        char *sargv[5] = { SEAT_CLIENT, "--window", (char *)program, target && target[0] ? (char *)target : NULL, NULL };
        char text[512];
        int rc = base_run_capture(sargv, NULL, 0, text, sizeof text, 5000);
        if (rc == 0) return PROGRAM_OPEN;
        if (rc < 0) {
            base_copy_z(why, size, errno == ETIMEDOUT ? _("no answer from locachy-seat") : strerror(errno));
            return PROGRAM_FAILED;
        }
        text[strcspn(text, "\n")] = '\0';
        const char *said = strncmp(text, "locachy-seat: ", 14) == 0 ? text + 14 : text;
        base_copy_z(why, size, said[0] ? said : _("locachy-seat failed"));
        return PROGRAM_FAILED;
    }
    last_frame.valid = 0;
    base_open_on(NULL, argv, why, size);
    if (strncmp(why, "no process 1", 12) == 0) return PROGRAM_FAILED;
    if (strncmp(why, "shown ", 6) == 0 || strncmp(why, "back ", 5) == 0) return PROGRAM_OPEN;
    const char *status = strrchr(why, ' ');
    if (strncmp(why, "ended ", 6) == 0 && (strcmp(status, " -1") == 0 || strcmp(status, " 127") == 0))
        return PROGRAM_FAILED;
    return PROGRAM_ENDED;
}

static void file_prefs(struct pane *p, int save)
{
    char dir[PATH_MAX], path[PATH_MAX], values[7][16], data[256];
    if (!home[0] || base_path_join(dir, sizeof dir, home, ".config/locachy") < 0 ||
        base_path_join(path, sizeof path, dir, "files.conf") < 0) return;
    const struct { const char *name; int *value, max, mask; } prefs[] = {
        { "view", &p->view, VIEWS - 1, 0 }, { "sort", &p->sort, SORT_OWNER, 0 },
        { "desc", &p->desc, 0, 0 }, { "cols_mask", &cols_mask, 0, 0x3F },
        { "mingle_dirs", &mingle_dirs, 0, 0 }, { "sort_case", &sort_case, 0, 0 },
        { "side_hidden", &side_hidden, 0, 0 },
    };
    size_t count = sizeof prefs / sizeof *prefs;
    if (save) {
        size_t len = 0;
        for (size_t i = 0; i < count; i++) {
            int n = snprintf(data + len, sizeof data - len, "%s=%d\n", prefs[i].name, *prefs[i].value);
            if (n < 0 || (size_t)n >= sizeof data - len) return;
            len += (size_t)n;
        }
        int user = file_user();
        if (user >= 0) base_user_leave(user, base_mkdir_p(dir, 0700) == 0 ? conf_write_atomic(path, data, len, 0600) : -1);
    } else {
        struct conf_field fields[sizeof prefs / sizeof *prefs];
        for (size_t i = 0; i < count; i++)
            fields[i] = (struct conf_field){ prefs[i].name, values[i], sizeof values[i], 0 };
        int user = file_user();
        if (user < 0) return;
        int rc = base_user_leave(user, conf_read_fields(path, fields, count));
        for (size_t i = 0; rc >= 0 && i < count; i++) if (fields[i].found) {
            int value = atoi(values[i]);
            *prefs[i].value = prefs[i].max ? base_clamp(value, 0, prefs[i].max) :
                              prefs[i].mask ? value & prefs[i].mask : value != 0;
        }
    }
}

static void rebuild_places(void)
{
    last_frame.valid = 0;
    nplaces = 0;
    if (!home[0]) return;
    cloud_discover();
    base_copy_z(places[nplaces++], PATH_MAX, home);
    char copy[256];
    base_copy_z(copy, sizeof copy, dirs);
    for (char *d = strtok(copy, " "); d && nplaces < MAX_PLACES - 1; d = strtok(NULL, " "))
        snprintf(places[nplaces++], PATH_MAX, "%s/%s", home, d);
    for (int i = 0; i < nclouds && nplaces < MAX_PLACES - 1; i++)
        base_copy_z(places[nplaces++], PATH_MAX, clouds[i].path);
    char bpath[PATH_MAX], line[PATH_MAX + 128];
    if (base_path_join(bpath, sizeof bpath, home, ".config/gtk-3.0/bookmarks") == 0) {
        int fd = base_user_open(bpath, O_RDONLY | O_CLOEXEC, 0);
        FILE *bf = fd < 0 ? NULL : fdopen(fd, "r");
        if (!bf) base_close(fd);
        while (bf && fgets(line, sizeof line, bf) && nplaces < MAX_PLACES - 1) {
            line[strcspn(line, "\r\n")] = '\0';
            char *sp = strchr(line, ' ');
            if (sp) *sp = '\0';
            char dec[PATH_MAX];
            if (strncmp(line, "file://", 7) != 0 || base_percent_path_decode(line + 7, dec, sizeof dec) < 0 || dec[0] != '/') continue;
            if (base_text_index(places, sizeof *places, nplaces, dec) < 0) base_copy_z(places[nplaces++], PATH_MAX, dec);
        }
        if (bf) fclose(bf);
    }
    base_copy_z(places[nplaces++], PATH_MAX, TRASH_URL);
    if (side_sel >= nplaces) side_sel = nplaces - 1;
}

struct bookmark_edit {
    const char *cwd;
    int removed;
};

static int bookmark_transform(const char *original, size_t length, int exists,
                              char **replacement, size_t *replacement_length, void *arg)
{
    (void)exists;
    struct bookmark_edit *ed = arg;
    struct conf_buf out = { 0 };
    ed->removed = 0;
    size_t at = 0;
    int newline = 1;
    while (at < length) {
        size_t end = at;
        while (end < length && original[end] != '\n') end++;
        size_t line_end = end < length ? end + 1 : end;
        size_t ulen = 0;
        while (at + ulen < end && original[at + ulen] != ' ' && original[at + ulen] != '\r') ulen++;
        char uri[PATH_MAX * 3 + 8], dec[PATH_MAX];
        if (ulen < sizeof uri) {
            memcpy(uri, original + at, ulen);
            uri[ulen] = '\0';
            if (strncmp(uri, "file://", 7) == 0 && base_percent_path_decode(uri + 7, dec, sizeof dec) == 0 &&
                strcmp(dec, ed->cwd) == 0) {
                ed->removed = 1;
                at = line_end;
                continue;
            }
        }
        if (conf_buf_add(&out, original + at, line_end - at) < 0) { free(out.data); return -1; }
        newline = line_end > at && original[line_end - 1] == '\n';
        at = line_end;
    }
    if (!ed->removed) {
        char esc[PATH_MAX * 3], add[PATH_MAX * 3 + 16];
        if (base_percent_path_encode(ed->cwd, esc, sizeof esc) < 0) { free(out.data); errno = ENAMETOOLONG; return -1; }
        int n = snprintf(add, sizeof add, "%sfile://%s\n", newline ? "" : "\n", esc);
        if (n < 0 || (size_t)n >= sizeof add || conf_buf_add(&out, add, (size_t)n) < 0) { free(out.data); return -1; }
    }
    *replacement = out.data;
    *replacement_length = out.len;
    return 0;
}

static void toggle_bookmark(void)
{
    if (is_trash(P) || is_search(P) || !home[0]) {
        report(1, _("Only a folder on disk can be bookmarked."));
        return;
    }
    char dir[PATH_MAX], bpath[PATH_MAX];
    struct bookmark_edit ed = { P->cwd, 0 };
    int ok = base_path_join(dir, sizeof dir, home, ".config/gtk-3.0") == 0 &&
             base_path_join(bpath, sizeof bpath, dir, "bookmarks") == 0;
    int user = file_user();
    if (user < 0) return;
    ok = base_user_leave(user, ok && base_mkdir_p(dir, 0700) == 0 && conf_transaction_mode(bpath, 0600, bookmark_transform, &ed) == 0);
    rebuild_places();
    if (!ok) report(1, _("Cannot update bookmarks."));
    else if (ed.removed) report(0, _("Removed bookmark: %s."), display_path_name(P->cwd));
    /* TRANSLATORS: Ctrl+D is the key; keep it. */
    else report(0, _("Bookmarked %s (Ctrl+D removes it)."), display_path_name(P->cwd));
}

/*
 * The screen's layout:
 *   row 0:   screen_bar ("files")
 *   row 1:   [<] [>] [^]  location (breadcrumbs, or trash://)  [Icons][Compact][Details]
 *   row 2:   the tabs, when there are two or more
 *   rows:    places at the left (SIDE columns); one pane, or two with a
 *            divider column between them; a pane in Details view has its
 *            column header on its top row
 *   rows-3:  the status message (or a prompt, or a question)
 *   rows-2, rows-1: the buttons
 */
static int cell_w, cell_h, top_px;
static int files_output;
static char files_output_name[32];

static int rows(void) { int r = screen_rows() - 3 - (ntabs > 1 ? 3 : 2); return r > 1 ? r : 1; }

/* A negative index restores the input target by connector name after hotplug,
 * falling back to the first surviving output. */
static void select_output(int output)
{
    if (!screen_is_extended()) { files_output = 0; files_output_name[0] = '\0'; return; }
    struct screen_output info;
    if (output < 0) {
        int count = screen_output_count();
        if (count <= 0) return;
        output = 0;
        for (int i = 0; i < count; i++)
            if (screen_output_get(i, &info) == 0 && !strcmp(info.name, files_output_name)) { output = i; break; }
    }
    if (screen_output_select(output) >= 0 && screen_output_get(output, &info) == 0) {
        files_output = output;
        base_copy_z(files_output_name, sizeof files_output_name, info.name);
    }
}

/* Unified view-mode layout descriptor for Icons, Compact, and Details:
 * horizontal (Compact: column-major) vs vertical (Icons/Details: row-major). */
struct view_layout {
    int col, row, cols, nrows;
    int tc, tr, horiz;
    int unit, span;     /* items per scroll unit, visible scroll units */
    int name_limit;
    int name_w, detail_w[DETAIL_COLS];
};

static void pane_layout(const struct pane *p, int which, struct view_layout *l)
{
    memset(l, 0, sizeof *l);
    int sw = side_hidden ? 0 : SIDE, w = screen_cols() - sw;
    if (w < 4) w = 4;
    int split = tabs[cur_tab].split, half = (w - 1) / 2;
    l->col = split && which ? sw + half + 1 : sw;
    l->cols = base_clamp(split ? (which ? w - 1 - half : half) : w, 2, w);
    int body = rows(), head = p->view == VIEW_DETAILS && body > 2;
    l->row = (ntabs > 1 ? 3 : 2) + head;
    l->nrows = body - head;
    const struct view_geometry *g = &view_geometry[p->view];
    int z = base_clamp(p->zoom[p->view], 0, g->zoom_max);
    l->tc = g->width[z] ? base_clamp(g->width[z], 1, l->cols) : l->cols;
    l->tr = g->height[z];
    int columns = base_clamp(l->cols / l->tc, 1, l->cols);
    int lines = base_clamp(l->nrows / l->tr, 1, l->nrows);
    l->horiz = g->horizontal;
    l->unit = l->horiz ? lines : columns;
    l->span = l->horiz ? columns : lines;
    l->name_limit = l->tc > 6 ? l->tc - 5 : l->tc > 3 ? l->tc - 3 : 1;

    int rem = l->cols - 3;
    for (size_t i = 0; i < DETAIL_COLS; i++) {
        const struct detail_column *col = &detail_columns[i];
        if (!(cols_mask & col->bit) || rem < col->min) continue;
        int width = col->bit == COL_TYPE ? base_clamp(rem - 20, 8, col->width) : col->width;
        l->detail_w[i] = width;
        rem -= width + col->gap;
    }
    l->name_w = rem >= 6 ? rem : (l->cols > 3 ? l->cols - 3 : 1);
}

/* Scroll by whole tiles; a partial tile is never drawn or hit. */
static struct view_layout scroll_pane_units(struct pane *p, int which, int delta)
{
    struct view_layout l;
    pane_layout(p, which, &l);
    p->sel = base_clamp(p->sel, 0, p->nlist > 0 ? p->nlist - 1 : 0);
    int first = p->top / l.unit + delta;
    int total = p->nlist > 0 ? (p->nlist - 1) / l.unit + 1 : 0;
    int follow = !delta && p->follow_sel && (drag.mode != DRAG_BAND || drag.pane != which);
    if (delta || follow) p->follow_sel = 0;
    ui_scroll_to_entry(follow ? p->sel / l.unit : -1, total, l.span, &first, NULL, NULL);
    p->top = first * l.unit;
    return l;
}

/* Document origin in viewport cells. */
static struct ui_rect pane_document(const struct view_layout *l, int top)
{
    int offset = top / l->unit;
    return (struct ui_rect){ l->col - (l->horiz ? offset * l->tc : 0),
                             l->row - (l->horiz ? 0 : offset * l->tr), l->cols, l->nrows };
}

/* The 1 pixel frame of (x, y, w, h). */
static void frame_px(int x, int y, int w, int h, uint32_t rgb)
{
    if (w <= 0 || h <= 0) return;
    screen_fill_px(x, y, w, 1, rgb);
    screen_fill_px(x, y + h - 1, w, 1, rgb);
    screen_fill_px(x, y, 1, h, rgb);
    screen_fill_px(x + w - 1, y, 1, h, rgb);
}

/* An icon drawn in the cell box (col, row, cols, rows): a folder with its
 * tab, or a page with its folded corner and a badge of its kind. */
static void draw_icon(int col, int row, int cols, int rows_box, const struct file *f, uint32_t bg, int on)
{
    /* Keep the file-kind artwork distinct from the surrounding UI chrome. */
    static const uint32_t ink[] = {
        [KIND_FOLDER] = 0x58A8F0, [KIND_FILE] = 0x90A0B0,  [KIND_TEXT] = 0x78B890,
        [KIND_IMAGE] = 0x68C088,  [KIND_AUDIO] = 0xB088E8, [KIND_VIDEO] = 0xE088B8,
        [KIND_PDF] = 0xE06868,    [KIND_ARCHIVE] = 0xE0A850,[KIND_EXEC] = 0x70D070,
    };
    int kind = f->dir ? KIND_FOLDER : f->exec ? KIND_EXEC : KIND_FILE;
    if (kind == KIND_FILE) {
        const char *dot = strrchr(shown_name(f), '.'), *ext = dot ? dot + 1 : "";
        if (ext[0]) {
            static const struct { int kind; const char *exts; } map[] = {
                { KIND_IMAGE,   "|png|jpg|jpeg|gif|webp|svg|bmp|jxl|heic|avif|xcf|" },
                { KIND_PDF,     "|pdf|epub|djvu|ps|" },
                { KIND_ARCHIVE, "|zip|tar|gz|xz|zst|bz2|7z|rar|iso|" },
                { KIND_AUDIO,   "|mp3|flac|ogg|opus|wav|m4a|" },
                { KIND_VIDEO,   "|mp4|mkv|webm|mov|avi|" },
                { KIND_TEXT,    "|txt|md|c|h|py|sh|js|ts|rs|go|json|toml|yaml|yml|xml|html|css|conf|ini|" },
            };
            char key[16];
            int n = snprintf(key, sizeof key, "|%s|", ext);
            if (n > 2 && n < (int)sizeof key) {
                for (size_t i = 0; i < sizeof map / sizeof *map; i++)
                    if (str_find_ci(map[i].exts, key)) { kind = map[i].kind; break; }
            }
        }
    }
    uint32_t c = ink[kind];
    int bx = col * cell_w, by = top_px + row * cell_h, bw = cols * cell_w, bh = rows_box * cell_h;
    int h = bh - 4, w = h * 5 / 4;
    if (w > bw - 4) { w = bw - 4; h = w * 4 / 5; }
    if (w < 6 || h < 6) return;
    if (kind == KIND_FOLDER) {
        int x = bx + (bw - w) / 2, y = by + (bh - h) / 2, tab_h = h / 5 > 2 ? h / 5 : 2;
        screen_fill_px(x, y, w * 2 / 5, tab_h, 0x3C7CC0);
        screen_fill_px(x, y + tab_h, w, h - tab_h, c);
        screen_fill_px(x + 1, y + tab_h + 1, w - 2, 1, 0xA8D8FF);
        frame_px(x, y + tab_h, w, h - tab_h, 0x285888);
    } else {
        int pw = h * 4 / 5 < bw - 4 ? h * 4 / 5 : bw - 4;
        int x = bx + (bw - pw) / 2, y = by + (bh - h) / 2, fold = pw / 4 > 2 ? pw / 4 : 2;
        screen_fill_px(x, y, pw, h, 0xD8E0E8);
        frame_px(x, y, pw, h, 0x506070);
        screen_fill_px(x + pw - fold, y, fold, fold, bg);
        screen_fill_px(x + pw - fold, y + fold - 1, fold, 1, 0x90A0B0);
        screen_fill_px(x + pw - fold, y, 1, fold, 0x90A0B0);
        int band = h / 4 > 3 ? h / 4 : 3;
        screen_fill_px(x + 1, y + h - band - 1, pw - 2, band, c);
        for (int l = 0; kind == KIND_TEXT && l < 3 && y + 4 + l * 3 < y + h - band - 2; l++)
            screen_fill_px(x + 3, y + 4 + l * 3, pw - fold - 4, 1, 0x607080);
        if (kind == KIND_IMAGE && h > 12)
            screen_fill_px(x + 3, y + 3, pw - fold - 3, h - band - 5, 0xB8E0C8);
    }
    if (cols >= 6 && (f->marked || f->link))
        screen_text(f->marked ? col : col + cols - 1, f->marked ? row : row + rows_box - 1,
                    f->marked ? "*" : "@", on ? ON_ACCENT : ACCENT_TEXT, bg);
}

/* Active content in document cells; the label fit that determines its hit
 * area is also used to draw it. Details' background still spans the pane. */
struct item_text { char name[300], sub[32]; int icon_rows; };

static struct ui_rect item_box(struct pane *p, const struct view_layout *l, int i, struct item_text *text)
{
    struct file *f = &p->list[i];
    int major = i / l->unit, minor = i % l->unit;
    struct ui_rect box = { (l->horiz ? major : minor) * l->tc,
                           (l->horiz ? minor : major) * l->tr, l->tc, l->tr };
    char label[300], fit[300];
    snprintf(label, sizeof label, "%s%s", shown_name(f), f->dir ? "/" : "");
    if (p->view == VIEW_ICONS) {
        int pad = l->tc >= 6, icon_rows = l->tr > 3 ? l->tr - 3 : 1;
        box.col += pad; box.cols -= 2 * pad;
        size_t split = ui_cut(label, box.cols, (size_t)-1);
        box.rows = icon_rows + (label[split] && icon_rows + 2 <= l->tr - 1 ? 2 : 1);
        if (text) { text->icon_rows = icon_rows; base_copy_z(text->name, sizeof text->name, label); }
    } else {
        int limit = l->horiz ? l->name_limit : l->name_w, max_w = l->horiz && l->tc > 2 ? l->tc - 2 : l->tc;
        ui_fit(fit, sizeof fit, label, limit, 0);
        int width = ui_cells(fit);
        if (l->horiz && l->tr > 1) {
            char sub[32], scut[32];
            item_size(p, f, i, sub, sizeof sub);
            ui_fit(scut, sizeof scut, sub, limit, 0);
            int sw = ui_cells(scut);
            if (sw > width) width = sw;
            if (text) base_copy_z(text->sub, sizeof text->sub, scut);
        }
        box.cols = base_clamp(4 + width, 4 < max_w ? 4 : max_w, max_w);
        if (text) {
            if (l->horiz) base_copy_z(text->name, sizeof text->name, fit);
            else ui_fit(text->name, sizeof text->name, label, limit, 1);
        }
    }
    return box;
}

static void draw_item(struct pane *p, int which, int i, int active, uint32_t pane_bg,
                      const struct view_layout *l, int reg_hit)
{
    struct file *f = &p->list[i];
    struct item_text text = { 0 };
    struct ui_rect box = item_box(p, l, i, &text), doc = pane_document(l, p->top);
    int x = doc.col + box.col, y = doc.row + box.row;
    int on = active && i == p->sel, details = p->view == VIEW_DETAILS;
    uint32_t bg = on ? ACCENT : f->marked ? MARK : pane_bg;
    uint32_t fg = on ? ON_ACCENT : f->dir ? ACCENT_TEXT : f->exec ? theme_rgb(THEME_SUCCESS, 0x90E890) : FG;
    int paint_w = details ? l->cols : box.cols;
    char cut[300], line[1024];
    screen_fill(x, y, paint_w, box.rows, bg);
    if (text.icon_rows) {
        draw_icon(x, y, box.cols, text.icon_rows, f, bg, on);
        char *label = text.name;
        int n = box.rows - text.icon_rows;
        for (int j = 0; j < n; j++) {
            if (j == 0 && n == 2) {
                size_t split = ui_cut(label, box.cols, (size_t)-1);
                memcpy(cut, label, split);
                cut[split] = '\0';
                label += split;
            } else ui_fit(cut, sizeof cut, label, box.cols, 0);
            screen_text(x + (box.cols - ui_cells(cut)) / 2, y + text.icon_rows + j, cut, fg, bg);
        }
    } else {
        char mark = f->marked ? '*' : !details && f->link ? '@' : ' ';
        size_t len = (size_t)snprintf(line, sizeof line, "%c %s", mark, text.name);
        if (l->horiz) {
            draw_icon(x, y, box.cols > 2 ? 2 : box.cols, l->tr, f, bg, on);
            screen_text(x + 2, y, line, fg, bg);
            if (l->tr > 1) screen_text(x + 3, y + 1, text.sub, on ? ON_ACCENT : DIM, bg);
        } else {
            const char *location = "";
            char rel[PATH_MAX];
            if (l->detail_w[DETAIL_LOCATION] || l->tr > 1) {
                if (is_trash(p)) location = f->origin ? f->origin : "";
                else if (!is_search(p)) location = item_type(p, i);
                else if (f->origin) {
                    base_path_parent(f->origin, rel, sizeof rel);
                    size_t rlen = strlen(p->search_root);
                    const char *sub = rel + rlen;
                    location = rlen > 1 && strncmp(rel, p->search_root, rlen) == 0
                             ? (*sub == '/' ? sub + 1 : *sub ? sub : ".") : rel;
                }
            }
            for (size_t c = 0; c < DETAIL_COLS; c++) {
                int width = l->detail_w[c];
                if (!width) continue;
                char buf[64] = "", fit[256];
                const char *value = buf, *sep = detail_columns[c].prefix;
                switch (detail_columns[c].bit) {
                case COL_SIZE: {
                    char size[32], shown[32];
                    item_size(p, f, i, size, sizeof size);
                    ui_fit(shown, sizeof shown, size, width - 2, 0);
                    len += (size_t)snprintf(line + len, sizeof line - len, " %*s%s ",
                                            base_clamp(width - 2 - ui_cells(shown), 0, width - 2), "", shown);
                    continue;
                }
                case COL_MTIME: {
                    time_t when = is_trash(p) && f->deleted ? f->deleted : f->mtime;
                    strftime(buf, sizeof buf, "%Y-%m-%d %H:%M", localtime(&when));
                    break;
                }
                case COL_EXT: value = file_ext(f); break;
                case COL_PERM: mode_string(f->mode, buf); break;
                case COL_OWNER:
                    snprintf(buf, sizeof buf, "%.20s:%.20s", id_name(f->uid, 0), id_name(f->gid, 1));
                    break;
                default: value = location; sep = "  "; break;
                }
                ui_fit(fit, sizeof fit, value, width - ui_cells(detail_columns[c].prefix), 1);
                len += (size_t)snprintf(line + len, sizeof line - len, "%s%s", sep, fit);
            }
            screen_text(x + 1, y, line, fg, bg);
            if (l->tr > 1)
                ui_put_fit(x + 3, y + 1, is_trash(p) && !f->origin ? item_type(p, i) : location,
                           l->cols - 4, 0, on ? ON_ACCENT : DIM, bg);
        }
    }
    if (!active && i == p->sel)
        frame_px(x * cell_w, top_px + y * cell_h, paint_w * cell_w, box.rows * cell_h, BORDER);
    if (reg_hit) ui_hit(x, y, box.cols, box.rows, HIT_FILE + which * HIT_PANE + i);
}

static void draw_toolbar(void)
{
    static const char *const vname[VIEWS] = { N_("Icons"), N_("Compact"), N_("Details") };
    int cols = screen_cols(), c = 1, right = cols;
    screen_fill(0, 1, cols, 1, BAR_BG);
    const struct { const char *glyph; int on, cmd; } nav[] = {
        { "<", P->nback != 0, CMD_BACK }, { ">", P->nfwd != 0, CMD_FORWARD },
        { "^", !is_trash(P) && strcmp(P->cwd, "/") != 0, CMD_UP },
    };
    for (int i = 0; i < 3; i++, c += 2) {
        screen_text(c, 1, nav[i].glyph, nav[i].on ? ACCENT_TEXT : DIM, BAR_BG);
        ui_hit(c, 1, 1, 1, HIT_COMMAND + nav[i].cmd);
    }
    for (int v = VIEWS - 1; v >= 0 && right > c + 24; v--) {
        const char *label = _(vname[v]);
        int len = ui_cells(label) + 2, on = P->view == v;
        right -= len + 1;
        screen_fill(right, 1, len, 1, on ? ACCENT : BAR_BG);
        screen_text(right + 1, 1, label, on ? ON_ACCENT : FG, on ? ACCENT : BAR_BG);
        ui_hit(right, 1, len, 1, HIT_VIEW + v);
    }
    /* F5's button, where the path keeps its room: the views come first. */
    const char *refresh = _("Refresh");
    int refresh_len = ui_cells(refresh) + 3;
    if (right - refresh_len > c + 24) ui_button(right -= refresh_len, 1, refresh, HIT_COMMAND + CMD_RELOAD);

    int path_col = c, max_path = right - path_col - 1;
    char raw[PATH_MAX + 512], prefix[128] = "", search[PATH_MAX + 256], line[sizeof raw];
    const char *cwd = P->cwd;
    if (is_search(P)) { snprintf(search, sizeof search, _("Search '%s' in %s"), P->search_query, P->search_root); cwd = search; }
    else { const struct cloud_mount *cloud = cloud_at(cwd); if (cloud) snprintf(prefix, sizeof prefix, "[%s] ", cloud_state(cloud)); }
    /* TRANSLATORS: Ctrl+V is the key; keep it. */
    snprintf(raw, sizeof raw, "%s%s%s%s%s", prefix, cwd, P->filter[0] ? _("   filter: ") : "", P->filter,
             nclip ? (clip_cut ? _("   (cut: Ctrl+V moves here)") : _("   (copied: Ctrl+V pastes here)")) : "");
    ui_fit(line, sizeof line, raw, max_path, 0);
    screen_text(path_col, 1, line, ACCENT_TEXT, BAR_BG);
    if (cwd[0] == '/' && max_path > 0) {
        /* Only complete components of the path as drawn, not the ellipsis
         * or the status suffix. Hit IDs retain the actual path byte offset. */
        size_t visible = strlen(line), prefix_len = strlen(prefix);
        if (strcmp(raw, line) != 0) visible -= 3; /* cut: ui_fit ended it with the ellipsis */
        if (visible <= prefix_len) return;
        visible -= prefix_len;
        int col = path_col + ui_cells(prefix);
        ui_hit(col++, 1, 1, 1, HIT_PATH); /* / */
        for (size_t start = 1; start < visible && cwd[start];) {
            size_t bytes = strcspn(cwd + start, "/"), end = start + bytes;
            if (end > visible) break;
            char component[PATH_MAX];
            memcpy(component, cwd + start, bytes);
            component[bytes] = '\0';
            int w = ui_cells(component);
            ui_hit(col, 1, w, 1, HIT_PATH + (int)end);
            col += w + 1;
            if (!cwd[end]) break;
            start = end + 1;
        }
    }
}

/* The free space of P's filesystem, read again once VFS_CACHE_TTL has passed
 * (cloud folders and empty roots have none). 1 when the figure the status
 * line shows changed, so an idle timeout redraws only then. */
static int vfs_update(struct pane *p)
{
    const char *fs_dir = is_search(p) ? p->search_root : is_trash(p) ? home : p->cwd;
    char before[32] = "", after[32] = "";
    int same = p->vfs_valid && strcmp(p->vfs_dir, fs_dir) == 0;
    double now = base_monotonic();
    if (same && now >= p->vfs_time && now - p->vfs_time < VFS_CACHE_TTL) return 0;
    if (p->vfs_valid && p->vfs_ok) text_human_size(p->vfs_free, before, sizeof before);
    struct statvfs vfs = { 0 };
    base_copy_z(p->vfs_dir, sizeof p->vfs_dir, fs_dir);
    p->vfs_time = now;
    p->vfs_valid = 1;
    p->vfs_ok = fs_dir[0] && !cloud_at(fs_dir) && statvfs(fs_dir, &vfs) == 0 && vfs.f_blocks > 0;
    p->vfs_free = p->vfs_ok ? (long long)vfs.f_bavail * (long long)vfs.f_frsize : 0;
    if (p->vfs_ok) text_human_size(p->vfs_free, after, sizeof after);
    return strcmp(before, after) != 0;
}

static void format_status_line(struct pane *p, char *out, size_t size)
{
    char left[320] = "", right[160] = "", free_str[32] = "";
    int nmark = marked(p);
    if (nmark > 0) {
        char mb[32];
        text_human_size(p->mark_bytes, mb, sizeof mb);
        snprintf(left, sizeof left, P_("%d selected (%s)", "%d selected (%s)", nmark), nmark, mb);
    } else if (p->nlist > 0 && p->sel < p->nlist) {
        struct file *f = &p->list[p->sel];
        char sz[32], dt[24], perm[16];
        item_size(p, f, p->sel, sz, sizeof sz);
        time_t when = is_trash(p) && f->deleted ? f->deleted : f->mtime;
        strftime(dt, sizeof dt, "%Y-%m-%d %H:%M", localtime(&when));
        mode_string(f->mode, perm);
        snprintf(left, sizeof left, "%.100s — %s, %.48s, %s, %s",
                 shown_name(f), sz, item_type(p, p->sel), dt, perm);
    }

    vfs_update(p);
    if (p->vfs_ok) text_human_size(p->vfs_free, free_str, sizeof free_str);
    if (p->nhidden > 0 && free_str[0])
        snprintf(right, sizeof right, P_("%d item (%d hidden) | %s free", "%d items (%d hidden) | %s free", p->nlist), p->nlist, p->nhidden, free_str);
    else if (free_str[0])
        snprintf(right, sizeof right, P_("%d item | %s free", "%d items | %s free", p->nlist), p->nlist, free_str);
    else
        snprintf(right, sizeof right, P_("%d item", "%d items", p->nlist), p->nlist);

    int avail = screen_cols() - 2, rw = ui_cells(right);
    if (avail < 10) base_copy_z(out, size, left[0] ? left : right);
    else if (left[0] && rw + 4 < avail) {
        char lcut[320];
        ui_fit(lcut, sizeof lcut, left, avail - rw - 2, 1);
        snprintf(out, size, "%s  %s", lcut, right);
    } else ui_fit(out, size, left[0] ? left : right, avail, 0);
}

/* Snapshot of everything that makes a full frame differ from the previous one. */
static struct frame_key frame_snapshot(void)
{
    struct frame_key k = {
        .output = screen_is_extended() ? screen_output_current() : 0, .cols = screen_cols(), .rows = screen_rows(),
        .cell_w = cell_w, .cell_h = cell_h, .top_px = top_px,
        .cur_tab = cur_tab, .ntabs = ntabs, .split = tabs[cur_tab].split, .active = tabs[cur_tab].active,
        .side = side, .side_sel = side_sel, .side_hidden = side_hidden, .hidden = hidden, .cols_mask = cols_mask,
        .nclip = nclip, .clip_cut = clip_cut, .standalone = standalone,
        .pick_on = pick_type != NULL, .pick_dir = pick_type && strcmp(pick_type, "inode/directory") == 0,
        .drag_mode = drag.mode,
        .nlist = P->nlist, .nhidden = P->nhidden, .top = P->top, .view = P->view, .zoom = P->zoom[P->view],
        .sort = P->sort, .desc = P->desc, .nback = P->nback, .nfwd = P->nfwd, .epoch = list_epoch,
        .colors = { BG, FG, ACCENT, BAR_BG, DIM, MARK, PANE_BG, BORDER, ACCENT_TEXT, ON_ACCENT, ERROR },
    };
    base_copy_z(k.cwd, sizeof k.cwd, P->cwd);
    base_copy_z(k.filter, sizeof k.filter, P->filter);
    return k;
}

/* Keep the bracketed button style and leave space for Back even on a narrow
 * screen. A shorter button can still fit after a longer one was omitted. */
enum { FOOT_MAIN = 1, FOOT_TRASH = 2, FOOT_SUB = 4, FOOT_PICK = 8, FOOT_PICK_DIR = 16 };
struct output_viewport { int top[2], follow[2]; };

static void draw_output(int output, int is_input, void *arg)
{
    (void)output; (void)is_input;
    const struct output_viewport *viewport = arg;
    if (!viewport) { screen_bar("files", NULL); return; }
    for (int i = 0; i < 2; i++) {
        tabs[cur_tab].pane[i].top = viewport->top[i];
        tabs[cur_tab].pane[i].follow_sel = viewport->follow[i];
    }
    char line[256];
    int cols = screen_cols(), r = rows(), top_row = ntabs > 1 ? 3 : 2, cursor_only = 0;
    int srow = screen_rows() - 3, b2 = srow + 1, b1 = srow + 2;
    screen_cells(&cell_w, &cell_h, &top_px);
    if (cell_w <= 0) cell_w = 8;
    if (cell_h <= 0) cell_h = 16;
    if (last_frame.valid && !screen_is_extended() && !side && drag.mode == DRAG_NONE && P->nlist > 0) {
        int which = tabs[cur_tab].active;
        struct view_layout l = scroll_pane_units(P, which, 0);
        struct frame_key now = frame_snapshot();
        if (memcmp(&now, &last_frame.key, sizeof now) == 0) {
            int old_sel = last_frame.sel, new_sel = P->sel;
            int limit = P->top + l.span * l.unit;
            if (limit > P->nlist) limit = P->nlist;
            if (old_sel >= P->top && old_sel < limit && new_sel >= P->top && new_sel < limit) {
                if (old_sel != new_sel) {
                    draw_item(P, which, old_sel, 1, BG, &l, 0);
                    draw_item(P, which, new_sel, 1, BG, &l, 0);
                }
                cursor_only = 1;
                goto status;
            }
        }
    }
    int width, height;
    screen_pixels(&width, &height);
    screen_fill_px(0, 0, width, height, BG);
    ui_hits_clear();
    screen_bar("files", NULL);
    draw_toolbar();
    if (ntabs > 1) {
        int c = side_hidden ? 0 : SIDE;
        screen_fill(0, 2, cols, 1, BAR_BG);
        for (int t = 0; t < ntabs && c + 6 < cols; t++) {
            const struct pane *p = &tabs[t].pane[tabs[t].active];
            const char *title = place_label(p->cwd);
            char tab[64], cut[28];
            ui_fit(cut, sizeof cut, title, 18, 0);
            snprintf(tab, sizeof tab, " %d:%s%s ", t + 1, cut, tabs[t].split ? "|" : "");
            int w = ui_cells(tab), on = t == cur_tab;
            if (c + w > cols) w = cols - c;
            screen_fill(c, 2, w, 1, on ? ACCENT : BAR_BG);
            screen_text(c, 2, tab, on ? ON_ACCENT : FG, on ? ACCENT : BAR_BG);
            ui_hit(c, 2, w, 1, HIT_TAB + t);
            c += w + 1;
        }
        if (c + 3 <= cols) {
            screen_text(c, 2, "[+]", ACCENT_TEXT, BAR_BG);
            ui_hit(c, 2, 3, 1, HIT_COMMAND + CMD_NEW_TAB);
        }
    }
    for (int i = 0; !side_hidden && i < nplaces && i < r; i++) {
        const char *name = place_label(places[i]);
        int on = side && i == side_sel, here = strcmp(places[i], P->cwd) == 0;
        char cut[64], cloud_label[320];
        const struct cloud_mount *cloud = cloud_at(places[i]);
        if (cloud) {
            snprintf(cloud_label, sizeof cloud_label, "%s [%s]", cloud->name, cloud_state(cloud));
            name = cloud_label;
        }
        screen_fill(0, top_row + i, SIDE, 1, on ? ACCENT : BG);
        ui_fit(cut, sizeof cut, name, SIDE - 5, 0);
        snprintf(line, sizeof line, " %c %s", here ? '>' : ' ', cut);
        screen_text(0, top_row + i, line, on ? ON_ACCENT : here ? ACCENT_TEXT : FG, on ? ACCENT : BG);
        ui_hit(0, top_row + i, SIDE, 1, HIT_PLACE + i);
    }

    for (int wp = 0; wp <= tabs[cur_tab].split; wp++) {
        struct pane *p = &tabs[cur_tab].pane[wp];
        int active = !side && tabs[cur_tab].active == wp;
        uint32_t pane_bg = tabs[cur_tab].split && tabs[cur_tab].active != wp ? PANE_BG : BG;
        struct view_layout l = scroll_pane_units(p, wp, 0);
        if (wp == 1)
            screen_fill_px((l.col - 1) * cell_w + cell_w / 2, top_px + top_row * cell_h, 1, r * cell_h,
                           theme_rgb(THEME_BORDER, 0x808890));
        screen_fill(l.col, top_row, l.cols, r, pane_bg);
        ui_hit(l.col, l.row, l.cols, l.nrows, HIT_AREA + wp);
        if (l.row > top_row) {
            int sk = sort_key(p, p->sort), trash = is_trash(p), base = HIT_SORT + wp * 16, c = l.col;
            const char *arrow = p->desc ? " v" : " ^";
            screen_fill(l.col, top_row, l.cols, 1, BAR_BG);
            for (int i = -1; i < DETAIL_COLS; i++) {
                const struct detail_column *col = i < 0 ? NULL : &detail_columns[i];
                int width = col ? l.detail_w[i] : l.name_w + 3, gap = col ? col->gap : 0;
                if (!width || c + gap + width > l.col + l.cols) continue;
                c += gap;
                int sort = col ? col->sort : SORT_NAME, key = sort_key(p, sort);
                const char *title = key == SORT_DELETED ? _("Deleted") : key == SORT_ORIGIN ?
                                    (trash ? _("Original Location") : _("Location")) : col ? _(col->heading) : _("Name");
                char label[128];
                snprintf(label, sizeof label, "%s%s%s", col ? col->prefix : "  ", title, sk == key ? arrow : "");
                uint32_t fg = sk == key ? ACCENT_TEXT : FG;
                if (sort == SORT_SIZE) {
                    char cut[64], fit[64];
                    ui_fit(cut, sizeof cut, label, width - 2, 0);
                    snprintf(fit, sizeof fit, "%*s%.40s  ", base_clamp(width - 2 - ui_cells(cut), 0, width - 2), "", cut);
                    screen_text(c, top_row, fit, fg, BAR_BG);
                } else ui_put_fit(c, top_row, label, width, 1, fg, BAR_BG);
                ui_hit(c, top_row, width, 1, base + sort);
                c += width;
            }
        }
        if (p->nlist == 0) {
            screen_text(l.col + 1, l.row, p->filter[0] ? _("(nothing matches the filter)") :
                        is_trash(p) ? _("(Trash is empty)") :
                        is_search(p) ? _("(no matching files found)") : _("(empty)"), DIM, pane_bg);
        } else {
            int limit = p->top + l.span * l.unit;
            if (limit > p->nlist) limit = p->nlist;
            for (int i = p->top; i < limit; i++) draw_item(p, wp, i, active, pane_bg, &l, 1);
        }
    }
    if ((screen_is_extended() ? screen_output_current() : 0) == files_output) {
        if (drag.mode == DRAG_BAND) {
            struct pane *p = &tabs[cur_tab].pane[drag.pane];
            struct view_layout l;
            pane_layout(p, drag.pane, &l);
            struct ui_rect doc = pane_document(&l, p->top);
            int ax = doc.col * cell_w + drag.ax, ay = top_px + doc.row * cell_h + drag.ay;
            int left = l.col * cell_w, top = top_px + l.row * cell_h;
            int bx = ax < drag.x ? ax : drag.x, by = ay < drag.y ? ay : drag.y;
            int right = base_clamp(bx + abs(drag.x - ax) + 1, left, left + l.cols * cell_w);
            int bottom = base_clamp(by + abs(drag.y - ay) + 1, top, top + l.nrows * cell_h);
            frame_px(bx < left ? left : bx, by < top ? top : by, right - (bx < left ? left : bx), bottom - (by < top ? top : by), BORDER);
        } else if (drag.mode == DRAG_ITEMS) {
            char tag[64];
            snprintf(tag, sizeof tag, " %s ", drag.mods & KEYS_CTRL ? _("+ copy") : _("-> move"));
            screen_text(drag.col + 1, drag.row, tag, ON_ACCENT, ACCENT);
        }
    }

status:
    if (cursor_only) screen_fill(0, srow, cols, 1, BG);
    if (msg_sticky && msg[0]) screen_text(1, srow, msg, error ? ERROR : ACCENT_TEXT, BG);
    else { char sline[512]; format_status_line(P, sline, sizeof sline); screen_text(1, srow, sline, DIM, BG); }
    if (cursor_only) { screen_bar("files", NULL); last_frame.sel = P->sel; return; }
    int folder_pick = pick_type && strcmp(pick_type, "inode/directory") == 0;
    const char *back = standalone ? _("Ctrl+Q: quit") : _("Esc: back");
    static const struct { int id, modes; const char *name; } buttons[] = {
        { CMD_OPEN, FOOT_MAIN, N_("Enter: open") }, { CMD_OPEN_WITH, FOOT_MAIN, N_("o: open with") },
        { CMD_COPY, FOOT_MAIN, N_("Ctrl+C: copy") }, { CMD_CUT, FOOT_MAIN, N_("Ctrl+X: cut") },
        { CMD_PASTE, FOOT_MAIN, N_("Ctrl+V: paste") }, { CMD_RENAME, FOOT_MAIN, N_("F2: rename") },
        { CMD_DELETE, FOOT_MAIN, N_("Del: trash") }, { CMD_NEW_FOLDER, FOOT_MAIN, N_("Ctrl+Shift+N: new folder") },
        { CMD_RESTORE, FOOT_TRASH, N_("r: restore") }, { CMD_DELETE_PERM, FOOT_TRASH, N_("Del: delete permanently") },
        { CMD_EJECT, FOOT_TRASH, N_("e: empty Trash") }, { CMD_UNDO, FOOT_MAIN | FOOT_TRASH, N_("Ctrl+Z: undo") },
        { CMD_PROPS, FOOT_TRASH, N_("i: properties") },
        { CMD_OPEN, FOOT_PICK, N_("Enter: choose") }, { CMD_OPEN_WITH, FOOT_PICK_DIR, N_("o: choose this folder") },
        { CMD_FILTER, FOOT_SUB | FOOT_PICK | FOOT_PICK_DIR, N_("/: filter") },
        { CMD_HIDDEN, FOOT_SUB | FOOT_PICK | FOOT_PICK_DIR, N_(".: hidden") },
        { CMD_SORT_MENU, FOOT_SUB | FOOT_PICK | FOOT_PICK_DIR, N_("s: sort") },
        { CMD_PROPS, FOOT_SUB, N_("i: props") }, { CMD_SPLIT, FOOT_SUB, N_("F3: split") },
        { CMD_WALLPAPER, FOOT_SUB, N_("w: wallpaper") }, { CMD_EJECT, FOOT_SUB, N_("e: eject") },
        { CMD_CANCEL, FOOT_PICK | FOOT_PICK_DIR, N_("Esc: back, nothing chosen") },
    };
    const int row_modes[2] = { pick_type ? (folder_pick ? FOOT_PICK_DIR : FOOT_PICK) : is_trash(P) ? FOOT_TRASH : FOOT_MAIN, FOOT_SUB };
    const int row_reserve[2] = { 0, ui_cells(back) + 3 };
    int c = 1;
    for (int row_i = 0; row_i < (pick_type ? 1 : 2); row_i++) {
        c = 1;
        for (size_t i = 0; i < sizeof buttons / sizeof *buttons; i++) {
            if (!(buttons[i].modes & row_modes[row_i])) continue;
            const char *label = _(buttons[i].name);
            if (c + ui_cells(label) + 2 + row_reserve[row_i] <= cols)
                c = ui_button(c, row_i ? b1 : b2, label, HIT_COMMAND + buttons[i].id);
        }
    }
    if (pick_type) {
        screen_text(1, b1, folder_pick ? _("Enter or a double click: go in   Tab: places") :
                    _("a double click: choose (a folder: go in)   Tab: places"), FG, BG);
    } else {
        c = ui_button(c, b1, back, HIT_COMMAND + (standalone ? CMD_QUIT : CMD_CANCEL));
        if (c + 10 < cols) screen_text(c, b1, _("Space: mark  Tab: panes  Ctrl+1/2/3: view"), FG, BG);
    }
    last_frame.key = frame_snapshot();
    last_frame.sel = P->sel;
    last_frame.valid = 1;
}

static void draw(void)
{
    select_output(-1);
    /* Auxiliary reflow must not consume follow_sel or round the input
     * output's scroll position to another grid's columns. */
    const struct pane *a = &tabs[cur_tab].pane[0], *b = &tabs[cur_tab].pane[1];
    struct output_viewport viewport = { { a->top, b->top }, { a->follow_sel, b->follow_sel } };
    screen_draw_outputs(files_output, draw_output, &viewport);
}

static const char *prompt(const char *question, const char *initial, int select_all)
{
    static char text[PATH_MAX];
    base_copy_z(text, sizeof text, initial);
    int r = ui_prompt_ask(&(struct ui_prompt){
        .select_all = select_all, .quit_flag = &close_asked,
        .modal = { .wait = modal_wait_key, .underlay = modal_underlay },
    }, question, text, sizeof text, UI_LINE_SLASH_WORD);
    last_frame.valid = 0;
    return r == 1 ? text : NULL;
}

/* The chooser: the containers that can open type (or all of them), via ui_pick_run. */
struct choose_ctx {
    const struct base_open_choice *choice;
    int rules, row;
    enum { CHOOSE_DEFAULT, CHOOSE_JUMP, CHOOSE_ALWAYS } action;
};

static const char *choose_label(int i, char *buf, size_t size, void *arg)
{
    const struct choose_ctx *c = arg;
    if ((size_t)i >= c->choice->count) { snprintf(buf, size, "%2d  %s", i + 1, _("Other container...")); return buf; }
    char padded[256];
    ui_fit(padded, sizeof padded, c->choice->items[i].label, 50, 1);
    snprintf(buf, size, "%2d  %s", i + 1, padded);
    return buf;
}

static int choose_on_key(int key, int mods, int sel_item, void *arg)
{
    (void)mods;
    struct choose_ctx *c = arg;
    int total = (int)c->choice->count + !c->choice->all;
    if (key >= '1' && key <= '9' && key - '1' < total) { c->row = key - '1'; c->action = CHOOSE_JUMP; }
    else if (c->rules && (key == 'a' || key == 'A') && sel_item >= 0) { c->row = sel_item; c->action = CHOOSE_ALWAYS; }
    return c->action == CHOOSE_DEFAULT ? 0 : -1;
}

/* Open path (or a URL) by the rule for its type or the user's choice (pick:
 * always asked), or with the framebuffer program with. */
static void open_file(const char *path, int pick, const char *with)
{
    char type[128], name[OPEN_NAME] = "", why[512], spec[256], *argv[16];
    int user = file_user();
    if (user < 0) return;
    int type_ok = base_user_leave(user, open_type(path, type, sizeof type)) == 0;
    if (!type_ok) { report(1, _("Cannot tell what %s is."), path); return; }
    /* A folder is gone into here; what else opens folders only by Open with... */
    if (!pick && !with && strcmp(type, "inode/directory") == 0) { go_pane(P, path, NULL, 1); return; }
    if (with) {
        base_copy_z(name, sizeof name, with);
    } else {
        struct base_open_choice choice;
        if (base_open_choose(type, 24, 0, &choice) < 0) { report(1, _("There is no container to open it with.")); return; }
        int chosen = 0;
        if (!pick && !choice.ask && choice.preferred) {
            base_copy_z(name, sizeof name, choice.preferred);
            chosen = 1;
        } else {
            struct choose_ctx ctx = { .choice = &choice, .rules = strcmp(type, "inode/directory") != 0 };
            int initial = -1;
            char title[512];
            const char *slash = path[0] == '/' ? strrchr(path, '/') : NULL;
            snprintf(title, sizeof title, _("Open %s (%s) with:"), slash ? slash + 1 : path, type);
            for (;;) {
                if (!choice.count) { report(1, _("There is no container to open it with.")); break; }
                int count = (int)choice.count, picked = -1;
                int current = base_text_index(choice.items, sizeof *choice.items, count,
                                              choice.rule == OPEN_RULE_CONTAINER ? choice.preferred : NULL);
                ctx.action = CHOOSE_DEFAULT;
                int r = ui_pick_run(&(struct ui_pick){
                    .bar_title = "files", .title = title,
                    .footer = ctx.rules ? _("Enter: open   A: always use it   Esc: cancel") : _("Enter: open   Esc: cancel"),
                    .count = count + !choice.all, .initial = initial >= 0 ? initial : current >= 0 ? current : 0,
                    .show_back = 1, .current = current >= 0 ? &current : NULL,
                    .label = choose_label, .on_key = choose_on_key, .arg = &ctx,
                    .modal = { .wait = modal_wait_key },
                }, &picked);
                last_frame.valid = 0;
                if (ctx.action == CHOOSE_JUMP) { initial = ctx.row; continue; }
                if (r == UI_FORM_QUIT) close_asked = 1;
                int idx = ctx.action == CHOOSE_ALWAYS ? ctx.row : r == 1 ? picked : -1;
                if (idx == count) {
                    base_open_choice_clear(&choice);
                    if (base_open_choose(type, 24, 1, &choice) < 0) { report(0, _("Not opened.")); break; }
                    initial = -1;
                    continue;
                }
                if (idx < 0 || idx >= count) { report(0, _("Not opened.")); break; }
                if (ctx.action == CHOOSE_ALWAYS) open_set_rule(type, choice.items[idx].name);
                base_copy_z(name, sizeof name, choice.items[idx].name);
                chosen = 1;
                break;
            }
        }
        base_open_choice_clear(&choice);
        if (!chosen) return;
    }
    int words = open_program(name, path, spec, sizeof spec, argv, 16);
    if (words) {
        const char *program = name + strlen(OPEN_PROGRAM);
        if (wl_backend_requested() > 0) {
            const struct base_native_program *win = words == 2 ? base_native_find(base_path_name(argv[0])) : NULL;
            if (strcmp(type, "inode/directory") == 0 && path[0] == '/') {
                if (go_pane(P, path, NULL, 1) == 0) report(0, _("Folders are browsed here in a window."));
            } else if (win && win->target == BASE_NATIVE_FILE && !(win->flags & BASE_NATIVE_DIRECT_ONLY) &&
                       !strcmp(win->binary, argv[0]) && path[0] == '/') {
                say("files: open %s with %s in a window", path, program);
                if (run_program(NULL, win->program, path, why, sizeof why)) report(0, _("Opened with %s in a window."), program);
                else { say("files: no %s window: %s", win->program, why); report(1, _("Cannot open a %s window: %.400s"), program, why); }
            } else report(1, _("%s opens from home only, not from a window."), program);
            return;
        }
        say("home: open %s (%s) with %s", path, type, name);
        int ran = run_program(argv, NULL, NULL, why, sizeof why);
        say("home: %s", why);
        if (ran) report(0, _("Opened with %s."), program);
        else report(1, _("%s could not be started (%s)."), program, why);
        return;
    }
    if (with) { report(1, _("There is no program %s."), with); return; }
    if (path[0] == '/' && !open_host(name) && !open_shared(path, why, sizeof why)) {
        report(1, _("%.400s: containers cannot see it."), why);
        return;
    }
    int rc, window = wl_backend_requested() > 0;
    if (window) {
        say("files: open %s (%s) in %s through the top bar", path, type, name);
        rc = base_open_request(BAR_OPEN_SOCKET, name, path, 10000, why, sizeof why);
    } else {
        char events[384];
        snprintf(events, sizeof events, "/sys/fs/cgroup/app_%.63s/cgroup.events", name);
        int own_tor = own_tor_needed(CONTAINERS_CONF, events, name);
        if (own_tor) {
            char question[256];
            snprintf(question, sizeof question,
                     _("Full-system Tor is off: start %s with its own Tor without the host firewall?"), name);
            if (confirm(CONFIRM, question) != 0) { report(0, "%s", _("Start cancelled.")); return; }
        }
        say("home: open %s (%s) in %s", path, type, name);
        last_frame.valid = 0;
        rc = base_app_request(own_tor ? "open-own-tor" : "open", name, path, why, sizeof why);
    }
    if (rc == 0) report(0, _("Opened in %s."), name);
    else report(1, "%s: %.400s", name, window && rc == -1 ? _("the top bar is not running") : why);
}

/* The open-request spool (open_request_publish in base/open.c): an
 * owner-only directory of req-* files, each published whole and never
 * replaced. One is claimed by an atomic rename to .claim-PID-NAME, read from
 * that inode and then unlinked, so a newer request is never removed. A claim
 * whose process is gone is published again. A program request
 * ("program:NAME" with no target) is home's to claim, never the browser's. */
#define REQUEST_CLAIM ".claim-"

static int request_name(const struct dirent *e)
{
    return strncmp(e->d_name, "req-", 4) == 0 || strncmp(e->d_name, REQUEST_CLAIM, strlen(REQUEST_CLAIM)) == 0;
}

static int request_order(const struct dirent **a, const struct dirent **b) { return strcmp((*a)->d_name, (*b)->d_name); }

/* The first queued request of the kind (program or not), in publication
 * order. claim: renamed to a claim of this process, read from that inode,
 * then unlinked. A claim whose process is gone is published again. */
static int next_request(int program, int claim, char *with, size_t wsize, char *target, size_t tsize)
{
    struct dirent **list = NULL;
    struct stat st;
    int found = 0, n = -1;
    int dir = open(OPEN_REQUEST, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir >= 0 && fstat(dir, &st) == 0 && st.st_uid == geteuid() && !(st.st_mode & 077))
        n = scandir(OPEN_REQUEST, &list, request_name, request_order);
    for (int i = 0; i < n && !found; i++) {
        const char *name = list[i]->d_name;
        char claimed[NAME_MAX + 1], *end;
        if (name[0] == '.') {
            long pid = strtol(name + strlen(REQUEST_CLAIM), &end, 10);
            if (claim && pid > 0 && *end == '-' && kill((pid_t)pid, 0) != 0 && errno == ESRCH &&
                snprintf(claimed, sizeof claimed, "req%s", end) < (int)sizeof claimed)
                renameat2(dir, name, dir, claimed, RENAME_NOREPLACE); /* its claimer is gone */
            continue;
        }
        for (int pass = 0; pass < (claim ? 2 : 1); pass++) {
            const char *fname = pass ? claimed : name;
            char data[OPEN_REQUEST_BYTES + 1];
            int fd = openat(dir, fname, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            ssize_t r = fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
                        st.st_size < (off_t)sizeof data ? read(fd, data, sizeof data - 1) : -1;
            if (fd >= 0) close(fd);
            char *nl = r > 0 ? (data[r] = '\0', strchr(data, '\n')) : NULL;
            char *eol = nl ? strchr(nl + 1, '\n') : NULL;
            int ok = nl && eol && !eol[1] && (size_t)(nl - data) < wsize && (size_t)(eol - nl - 1) < tsize;
            if (ok) {
                *nl = *eol = '\0';
                base_copy_z(with, wsize, data);
                base_copy_z(target, tsize, nl + 1);
                ok = (!target[0] && strncmp(with, OPEN_PROGRAM, strlen(OPEN_PROGRAM)) == 0 &&
                      with[strlen(OPEN_PROGRAM)]) == program;
            }
            if (pass) { found = ok; unlinkat(dir, claimed, 0); }
            else if (!ok) break;
            else if (!claim) { found = 1; break; }
            else if (snprintf(claimed, sizeof claimed, REQUEST_CLAIM "%ld-%s", (long)getpid(), name + 4) >= (int)sizeof claimed ||
                     renameat2(dir, name, dir, claimed, RENAME_NOREPLACE) != 0) break;
        }
    }
    for (int i = 0; i < n; i++) free(list[i]);
    free(list);
    if (dir >= 0) close(dir);
    return found;
}

int files_program_request(char *name, size_t size, int take)
{
    char with[OPEN_NAME + 16] = "", target[PATH_MAX + 1] = "";
    if (wl_backend_requested() > 0 || !next_request(1, take, with, sizeof with, target, sizeof target)) return 0;
    base_copy_z(name, size, with + strlen(OPEN_PROGRAM));
    return 1;
}

static int take_request(void)
{
    char with[OPEN_NAME + 1] = "", target[PATH_MAX + 1] = "", path[PATH_MAX];
    if (wl_backend_requested() > 0 || !next_request(0, 1, with, sizeof with, target, sizeof target)) return 0;
    if (strlen(with) >= OPEN_NAME || open_normalize(target, path, sizeof path) < 0) return 0;
    char *slash = path[0] == '/' ? strrchr(path, '/') : NULL;
    if (slash && slash != path) {
        char dir[PATH_MAX];
        if (base_path_parent(path, dir, sizeof dir) == 0) go_pane(P, dir, slash + 1, 1);
    }
    if (strcmp(with, "ask") == 0) open_file(path, 1, NULL);
    else open_file(path, 0, with[0] ? with : NULL);
    return 1;
}

int files_request(void)
{
    char with[OPEN_NAME + 16], target[PATH_MAX + 1];
    return next_request(0, 0, with, sizeof with, target, sizeof target);
}

enum { SORT_DESC_TOGGLE = SORT_OWNER + 1, SORT_MINGLE_TOGGLE, SORT_CASE_TOGGLE };
static const struct sort_option { int id; const char *name; } sort_options[] = {
    { SORT_NAME, N_("By Name (Ctrl+Alt+1)") },
    { SORT_MTIME, N_("By Modification Time (Ctrl+Alt+2)") },
    { SORT_SIZE, N_("By Size (Ctrl+Alt+3)") },
    { SORT_TYPE, N_("By File Type (Ctrl+Alt+4)") },
    { SORT_EXT, N_("By Extension (Ctrl+Alt+5)") },
    { SORT_PERM, N_("By Permissions") }, { SORT_OWNER, N_("By Owner") },
    { SORT_DESC_TOGGLE, N_("Descending order") },
    { SORT_MINGLE_TOGGLE, N_("Mingle files and folders") },
    { SORT_CASE_TOGGLE, N_("Case-sensitive name sort") },
};

static void apply_sort_choice(int id)
{
    char keep[256];
    base_copy_z(keep, sizeof keep, selected_name(P));
    if (id == SORT_MINGLE_TOGGLE) mingle_dirs = !mingle_dirs;
    else if (id == SORT_CASE_TOGGLE) sort_case = !sort_case;
    else if (id == SORT_DESC_TOGGLE || P->sort == id) P->desc = !P->desc;
    else { P->sort = id; P->desc = 0; }
    sort_pane(P, keep);
    P->follow_sel = 1;
    file_prefs(P, 1);
}

/* All menu projections yield the command ID, not the visible row. */
static int menu_choose(int id, void *arg) { (void)arg; return id + 1; }

static const char *layout_label(int i, void *arg)
{
    int columns = arg != NULL;
    static char label[96]; /* ui_command_menu copies each caption before the next call. */
    int id = columns ? detail_columns[i].bit : sort_options[i].id;
    int sk = sort_key(P, P->sort);
    char mark = columns ? ((cols_mask & id) ? 'x' : ' ') :
                id == SORT_DESC_TOGGLE ? (P->desc ? 'x' : ' ') :
                id == SORT_MINGLE_TOGGLE ? (mingle_dirs ? 'x' : ' ') :
                id == SORT_CASE_TOGGLE ? (sort_case ? 'x' : ' ') :
                sk == sort_key(P, id) ? (P->desc ? 'v' : '^') : ' ';
    snprintf(label, sizeof label, "[%c] %s", mark, _(columns ? detail_columns[i].menu : sort_options[i].name));
    return label;
}

static void layout_menu(int col, int row, int columns)
{
    enum { SORT_OPTIONS = sizeof sort_options / sizeof *sort_options };
    struct ui_command items[SORT_OPTIONS > (int)DETAIL_COLS ? SORT_OPTIONS : (int)DETAIL_COLS];
    int count = columns ? (int)DETAIL_COLS : SORT_OPTIONS;
    for (int i = 0; i < count; i++)
        items[i] = (struct ui_command){ .id = i, .projections = UI_CMD_MENU, .label = layout_label };
    last_frame.valid = 0;
    int r = ui_command_menu(&(struct ui_command_set){
        .commands = items, .count = (size_t)count, .invoke = menu_choose, .arg = columns ? &columns : NULL,
    }, col, row);
    if (r == UI_FORM_QUIT) close_asked = 1;
    if (r <= 0) return;
    if (columns) { cols_mask ^= detail_columns[r - 1].bit; file_prefs(P, 1); }
    else apply_sort_choice(sort_options[r - 1].id);
}

/* Ark's Extract and Compress menus (Dolphin's, from Ark's plugins): done by
 * archive, through its command line as Ark's are through Ark's. What the
 * menus give for them, not keys. */
#ifndef ARCHIVE_PROGRAM
#define ARCHIVE_PROGRAM "/usr/local/bin/archive"
#endif

/* What the targets are compressed into here with suffix, as Ark names it
 * (their common name, "Archive" for several; "NAME (1)" if there is one). */
static void compress_name(const int *idx, int n, const char *suffix, char *out, size_t size)
{
    const char *names[MAX_CLIP];
    char base[NAME_MAX + 1], want[NAME_MAX + 16];
    for (int i = 0; i < n; i++) names[i] = P->list[idx[i]].name;
    archive_name_for(names, n, _("Archive"), base, sizeof base);
    snprintf(want, sizeof want, "%s%s", base, suffix);
    int user = file_user();
    if (user < 0 || base_user_leave(user, archive_suggest_name(P->cwd, want, out, size)) < 0) base_copy_z(out, size, want);
}

static const struct archive_option {
    const char *label, *suffix;
    int here;
    const char *args[3]; /* suffix: insert the destination after --add-to */
} archive_options[] = {
    { N_("Extract here"), NULL, 1, { "--batch", "--autodestination", "--autosubfolder" } },
    [CMD_EXTRACT_TRASH - CMD_EXTRACT_HERE] = { N_("Extract and trash archive"), NULL, 1, { "--batch", "--autodestination", "--autosubfolder" } },
    [CMD_EXTRACT_TO - CMD_EXTRACT_HERE] = { N_("Extract to..."), NULL, 0, { "--batch", "--dialog" } },
    [CMD_COMPRESS_TGZ - CMD_EXTRACT_HERE] = { NULL, ".tar.gz", 1, { "--add-to", "--changetofirstpath" } },
    [CMD_COMPRESS_ZIP - CMD_EXTRACT_HERE] = { NULL, ".zip", 1, { "--add-to", "--changetofirstpath" } },
    [CMD_COMPRESS_TO - CMD_EXTRACT_HERE] = { N_("Compress to..."), NULL, 0, { "--add", "--changetofirstpath" } },
};

static int archive_window_entry(void *arg)
{
    char *const *argv = arg;
    unsetenv("LOCACHY_CONTROL");
    unsetenv("LOCACHY_SESSION_FD");
    unsetenv("LOCACHY_REQUEST_FD");
    unsetenv("LOCACHY_WINDOW_READY_FD");
    setenv("LOCACHY_WINDOW_TITLE", "Archive", 1);
    execv(argv[0], argv);
    return 127;
}

/* archive, as the menus' code says, on the targets; then this folder again,
 * a new archive selected in it. Extract and trash: the archives go to the
 * Trash when all came out (Dolphin's plugin does it in Ark). */
static void archive_action(int code)
{
    int idx[MAX_CLIP], n = targets(P, idx, -1), k = 0, status;
    char *argv[MAX_CLIP + 8], name[NAME_MAX + 16] = "", made[PATH_MAX];
    if (n == 0 || pick_type || is_trash(P) || is_search(P)) return;
    const struct archive_option *opt = &archive_options[code - CMD_EXTRACT_HERE];
    if (opt->suffix) {
        compress_name(idx, n, opt->suffix, name, sizeof name);
        if (base_path_join(made, sizeof made, P->cwd, name) != 0) return;
    }
    argv[k++] = ARCHIVE_PROGRAM;
    for (size_t i = 0; i < sizeof opt->args / sizeof *opt->args && opt->args[i]; i++) {
        argv[k++] = (char *)opt->args[i];
        if (i == 0 && opt->suffix) argv[k++] = made;
    }
    int first = k;
    for (int i = 0; i < n; i++) {
        char path[PATH_MAX];
        if (item_path(P, idx[i], path, sizeof path) == 0 && (argv[k] = strdup(path)) != NULL) k++;
    }
    int windowed = wl_backend_requested() > 0;
    /* Process 1's call frame carries at most 14 argv entries. Only extraction
     * can be split without changing the operation (compression is one job). */
    status = -1;
    if (k - first == n && (windowed || k <= 14 || code <= CMD_EXTRACT_TO)) {
        int limit = windowed ? n : 14 - first;
        status = 0;
        for (int at = first; at < k; at += limit) {
            int end = at + limit < k ? at + limit : k;
            char *batch[MAX_CLIP + 8];
            memcpy(batch, argv, (size_t)first * sizeof *batch);
            memcpy(batch + first, argv + at, (size_t)(end - at) * sizeof *batch);
            batch[first + end - at] = NULL;
            int result = windowed ? base_child_run(&(struct base_child_spec){
                .entry = archive_window_entry, .entry_arg = batch, .flags = BASE_CHILD_CLOSE_FDS,
            }) : base_call(batch);
            if (result && result != ARCHIVE_BATCH_PARTIAL) { status = result < 128 ? result : -1; break; }
            if (result) status = result;
        }
    }
    last_frame.valid = 0;
    for (int i = first; i < k; i++) free(argv[i]);
    if (code == CMD_EXTRACT_TRASH && status == 0) { trash_items(P, idx, n); return; }
    reload_all(0);
    for (int i = 0; name[0] && i < P->nlist; i++)
        if (strcmp(P->list[i].name, name) == 0) { P->sel = i; P->follow_sel = 1; }
    if (status == 0) report(0, "%s", code <= CMD_EXTRACT_TO ? _("Extracted.") : name[0] ? name : _("Compressed."));
    else if (status == ARCHIVE_BATCH_PARTIAL) report(1, "%s", _("Extraction incomplete; the original archives were kept."));
    else if (status == 2) report(1, "%s", _("Cancelled."));
    /* TRANSLATORS: %d is the program's exit status. */
    else report(1, _("archive did not finish (status %d)."), status);
}

/* The path of the selected folder in ~/Drives, or 0. */
static int selected_drive(char *path, size_t size)
{
    char drives[PATH_MAX];
    return P->nlist > 0 && P->list[P->sel].dir && base_path_join(drives, sizeof drives, home, "Drives") == 0 &&
           strcmp(P->cwd, drives) == 0 && item_path(P, P->sel, path, size) == 0;
}

enum { ITEM = 1, FOLDER = 2, TRASH_ITEM = 4, TRASH_BG = 8, PICK_ITEM = 16, ANY = 31 };
enum { CLIP = 1, LOCAL = 2, IMAGE = 4, EJECT = 8, EXTRACT = 16, COMPRESS = 32,
       HAS_ITEMS = 128, UNDO = 256, REFRESH = 512, DETAILS = 1024 };
static const struct { unsigned modes, needs; } menu_visibility[] = {
    [CMD_OPEN] = { ITEM | PICK_ITEM }, [CMD_OPEN_WITH] = { ITEM | PICK_ITEM },
    [CMD_COPY] = { ITEM }, [CMD_CUT] = { ITEM }, [CMD_NEW_FOLDER] = { FOLDER },
    [CMD_PASTE] = { ITEM | FOLDER, CLIP | LOCAL }, [CMD_RENAME] = { ITEM },
    [CMD_DELETE] = { ITEM }, [CMD_RESTORE] = { TRASH_ITEM },
    [CMD_DELETE_PERM] = { ITEM | TRASH_ITEM }, [CMD_WALLPAPER] = { ITEM, IMAGE },
    [CMD_EJECT] = { ITEM | TRASH_ITEM | TRASH_BG }, [CMD_DUPLICATE] = { ITEM, LOCAL },
    [CMD_SYMLINK] = { ITEM, LOCAL }, [CMD_COPY_PATHS] = { ITEM },
    [CMD_NEW_FILE] = { FOLDER }, [CMD_BOOKMARK] = { FOLDER },
    [CMD_TERMINAL] = { FOLDER }, [CMD_FIND_FILES] = { FOLDER },
    [CMD_INVERT] = { ITEM | FOLDER, LOCAL | HAS_ITEMS },
    [CMD_EXTRACT_MENU] = { ITEM, EXTRACT }, [CMD_COMPRESS_MENU] = { ITEM, COMPRESS },
    [CMD_PROPS] = { ITEM | TRASH_ITEM }, [CMD_FOLDER_PROPS] = { FOLDER },
    [CMD_UNDO] = { ANY, UNDO }, [CMD_RELOAD] = { ANY, REFRESH },
    [CMD_SORT_MENU] = { ANY }, [CMD_COLS_MENU] = { ANY, DETAILS },
    [CMD_HIDDEN] = { ANY },
};
static const struct ui_command_set files_commands;

/* Project the same command IDs and captions used by keyboard bindings. */
static int file_menu(int col, int row, int on_file)
{
    int trash = is_trash(P), search = is_search(P), unmount = 0;
    int mode = pick_type ? (on_file ? PICK_ITEM : 0) : trash ? (on_file ? TRASH_ITEM : TRASH_BG) :
               on_file ? ITEM : search ? 0 : FOLDER;
    int dir = on_file && P->list[P->sel].dir;
    int facts = (nclip || clipboard_has_files() ? CLIP : 0) | (!search ? LOCAL : 0) | (P->nlist ? HAS_ITEMS : 0) |
                (!pick_type && nundo ? UNDO : 0) | (!on_file && !trash && !search ? REFRESH : 0) |
                (P->view == VIEW_DETAILS ? DETAILS : 0);
    if (mode == ITEM) {
        char path[PATH_MAX];
        if (!dir && strncmp(item_type(P, P->sel), "image/", 6) == 0) facts |= IMAGE;
        if (selected_drive(path, sizeof path)) { facts |= EJECT; unmount = cloud_at(path) != NULL; }
        if (!search && access(ARCHIVE_PROGRAM, X_OK) == 0) {
            int idx[MAX_CLIP], nt = targets(P, idx, -1), archives = 0;
            for (int k = 0; k < nt; k++) {
                if (P->list[idx[k]].dir) continue;
                char names[16][OPEN_NAME];
                int nc = open_candidates(item_type(P, idx[k]), names, 16);
                archives += base_text_index(names, sizeof *names, nc, OPEN_PROGRAM "archive") >= 0;
            }
            if (nt && archives == nt) facts |= EXTRACT;
            if (!(nt == 1 && archives == 1)) facts |= COMPRESS; /* Ark #268163 */
        }
    }
    enum { AN = sizeof archive_options / sizeof *archive_options, SPLIT = CMD_COMPRESS_TGZ - CMD_EXTRACT_HERE };
    struct ui_command menu[files_commands.count], archives[AN] = { 0 };
    char labels[AN - SPLIT][NAME_MAX + 48];
    struct ui_command_set extract = { .commands = archives, .count = SPLIT, .invoke = menu_choose },
                          compress = { .commands = archives + SPLIT, .count = AN - SPLIT, .invoke = menu_choose };
    if (facts & (EXTRACT | COMPRESS)) {
        int idx[MAX_CLIP], nt = targets(P, idx, -1);
        struct stat st;
        int ok = base_user_stat(P->cwd, &st, 0) == 0;
        int here = ok && (st.st_uid == USER ? (st.st_mode & S_IWUSR) != 0 :
                          st.st_gid == USER ? (st.st_mode & S_IWGRP) != 0 : (st.st_mode & S_IWOTH) != 0);
        for (int i = 0; i < AN; i++) {
            const struct archive_option *opt = &archive_options[i];
            if ((opt->here && !here) || !(facts & (i < SPLIT ? EXTRACT : COMPRESS))) continue;
            const char *label = opt->label;
            if (!label) {
                char name[NAME_MAX + 16];
                compress_name(idx, nt, opt->suffix, name, sizeof name);
                /* TRANSLATORS: %s is the archive's file name. */
                snprintf(labels[i - SPLIT], sizeof labels[i - SPLIT], _("Compress to \"%s\""), name);
                label = labels[i - SPLIT];
            }
            archives[i] = (struct ui_command){ .id = CMD_EXTRACT_HERE + i, .name = label, .projections = UI_CMD_MENU };
        }
    }
    for (size_t i = 0; i < files_commands.count; i++) {
        struct ui_command *c = &menu[i];
        *c = files_commands.commands[i];
        unsigned id = (unsigned)c->id;
        if (id >= sizeof menu_visibility / sizeof *menu_visibility) continue;
        unsigned modes = menu_visibility[id].modes, needs = menu_visibility[id].needs;
        if ((modes != ANY && !(modes & mode)) || (facts & needs) != needs) continue;
        if (id == CMD_EJECT && !trash && !(facts & EJECT)) continue;
        if (id == CMD_OPEN_WITH && pick_type && (!dir || strcmp(pick_type, "inode/directory"))) continue;
        c->projections = UI_CMD_MENU;
        switch (id) {
        case CMD_OPEN: if (pick_type) c->name = dir ? N_("Go in") : N_("Choose"); break;
        case CMD_OPEN_WITH: if (pick_type) c->name = N_("Choose this folder"); break;
        case CMD_EJECT: c->name = trash ? N_("Empty Trash...") : unmount ? N_("Unmount") : c->name; break;
        case CMD_HIDDEN: if (hidden) c->name = N_("Hide hidden files"); break;
        case CMD_EXTRACT_MENU: c->submenu = &extract; break;
        case CMD_COMPRESS_MENU: c->submenu = &compress; break;
        }
    }
    last_frame.valid = 0;
    int r = ui_command_menu(&(struct ui_command_set){ .commands = menu, .count = files_commands.count, .invoke = menu_choose },
                            col + 1, row);
    if (r == UI_FORM_QUIT) close_asked = 1;
    return r > 0 ? r - 1 : -1;
}

static void drag_stop(void)
{
    free(drag.base);
    memset(&drag, 0, sizeof drag);
}

/* The marks of drag.pane's items updated from the rubberband rectangle in
 * document pixels: Shift adds to the marks at the press, Ctrl toggles them,
 * a plain drag marks what the rectangle touches. scroll < 0 cancels the drag. */
static int band_mark(int scroll)
{
    if (scroll < 0) {
        if (drag.mode == DRAG_BAND) {
            struct pane *p = &tabs[cur_tab].pane[drag.pane];
            for (int i = 0; i < drag.nbase; i++) p->list[i].marked = drag.base[i];
            mark_touch(p, 0);
            p->sel = drag.base_sel;
        }
        drag_stop();
        return 0;
    }
    struct pane *p = &tabs[cur_tab].pane[drag.pane];
    struct view_layout l;
    pane_layout(p, drag.pane, &l);
    if (scroll) {
        int cursor = l.horiz ? drag.col - l.col : drag.row - l.row;
        int edge = l.horiz ? l.cols : l.nrows, prev = p->top;
        scroll_pane_units(p, drag.pane, cursor <= 1 ? -1 : cursor >= edge - 2 ? 1 : 0);
        if (p->top == prev) return 0;
    }
    /* Anchor projected into the output that owns the drag (with doc origin in cells). */
    struct ui_rect doc = pane_document(&l, p->top);
    int ax = doc.col * cell_w + drag.ax, ay = top_px + doc.row * cell_h + drag.ay;
    struct ui_rect band = { ax < drag.x ? ax : drag.x, ay < drag.y ? ay : drag.y,
                            abs(drag.x - ax) + 1, abs(drag.y - ay) + 1 };
    int ox = doc.col * cell_w, oy = top_px + doc.row * cell_h;
    int first = -1, last = -1;
    for (int i = 0; i < p->nlist; i++) {
        struct ui_rect item = item_box(p, &l, i, NULL);
        int x = ox + item.col * cell_w, y = oy + item.row * cell_h;
        int hit = x < band.col + band.cols && x + item.cols * cell_w > band.col &&
                  y < band.row + band.rows && y + item.rows * cell_h > band.row;
        int was = i < drag.nbase ? drag.base[i] : 0;
        p->list[i].marked = (drag.mods & KEYS_CTRL) ? (hit ? !was : was) :
                            (drag.mods & KEYS_SHIFT) ? (was || hit) : hit;
        if (hit && first < 0) first = i;
        if (hit) last = i;
    }
    mark_touch(p, 0);
    if (last >= 0) {
        int dx = drag.x - ox - drag.ax, dy = drag.y - oy - drag.ay;
        p->sel = (l.horiz && dx ? dx > 0 : dy >= 0) ? last : first;
    }
    return 1;
}

/* The drag with private files ended: the document service keeps their
 * documents only for a finished drop (end ... done), and nothing once the
 * connection closes without one. */
static void docs_drag_ended(int finished, void *data)
{
    (void)data;
    if (docs_drag.fd < 0) return;
    char msg[64];
    int n = snprintf(msg, sizeof msg, "end %s %s", docs_drag.session, finished ? "done" : "cancelled");
    if (base_packet_send(docs_drag.fd, msg, (size_t)n, NULL, 0, 0) < 0)
        fprintf(stderr, "files: document service: end not sent: %s\n", strerror(errno));
    close(docs_drag.fd);
    docs_drag.fd = -1;
    docs_drag.session[0] = '\0';
}

/* Extended pointer pixels are desktop logical coordinates; drawing and
 * rubberband anchors use the selected output's native pixels. */
static void mark_range(struct pane *p, int a, int b, int mark)
{
    int lo = a < b ? a : b, hi = a < b ? b : a;
    for (int k = lo < 0 ? 0 : lo; k <= hi && k < p->nlist; k++) p->list[k].marked = mark;
    mark_touch(p, 0);
}

/* A pointer command, -1 to redraw only, or 0 for nothing. */
static void pointer_xy(const struct pointer_event *e, int *x, int *y)
{
    screen_cells(&cell_w, &cell_h, &top_px);
    if (cell_w <= 0) cell_w = 8;
    if (cell_h <= 0) cell_h = 16;
    int cell_only = !e->x && !e->y && (e->col != 0 || e->row > 0);
    if (!cell_only && screen_is_extended() && screen_output_at(e->x, e->y, x, y) == e->output) return;
    *x = cell_only ? e->col * cell_w + cell_w / 2 : e->x;
    *y = cell_only ? top_px + e->row * cell_h + cell_h / 2 : e->y;
}

static int pointer_command(void)
{
    const struct pointer_event *e = pointer_last();
    if (!e) return 0;
    if (e->cancelled) {
        if (e->button != BTN_LEFT || drag.mode == DRAG_NONE) return 0;
        band_mark(-1);
        return -1;
    }
    int mods = keys_modifiers(), px, py;
    if (screen_is_extended()) {
        if (e->output < 0 || e->output >= screen_output_count()) return 0;
        if (e->output != files_output) {
            if (drag.mode == DRAG_BAND || drag.mode == DRAG_PENDING) drag_stop();
            pull.on = 0;
            select_output(e->output);
            scroll_pane_units(&tabs[cur_tab].pane[0], 0, 0);
            if (tabs[cur_tab].split) scroll_pane_units(&tabs[cur_tab].pane[1], 1, 0);
        }
    }
    struct ui_pointer ptr;
    enum ui_pointer_kind pk = ui_pointer_event(K_POINTER, mods, &ptr);
    pointer_xy(e, &px, &py);
    int hit = ptr.hit, file_hit = hit >= HIT_FILE && hit < HIT_AREA;
    int hit_pane = file_hit ? (hit - HIT_FILE) / HIT_PANE :
                   hit >= HIT_AREA && hit < HIT_AREA + 2 ? hit - HIT_AREA : -1;
    int hit_item = file_hit ? (hit - HIT_FILE) % HIT_PANE : -1;
    if (pk == UI_POINTER_SCROLL) {
        if (e->gesture == GESTURE_SCROLL) {
            int finger = (e->scroll_source == SCROLL_TOUCH && e->scroll_fingers == 1) || e->scroll_source == SCROLL_FINGER;
            if (e->scroll_phase == SCROLL_BEGIN) {
                struct pane *p = hit_pane >= 0 ? &tabs[cur_tab].pane[hit_pane] : NULL;
                pull.on = finger && drag.mode == DRAG_NONE && !pick_type && p && p->top == 0 && !is_trash(p) && !is_search(p);
                pull.pane = hit_pane; pull.steps = 0;
                return 0;
            }
            int was = pull.on && pull.steps >= PULL_STEPS;
            pull.on = 0;
            if (e->scroll_phase == SCROLL_END && was) { tabs[cur_tab].active = pull.pane; reload_all(1); }
            else if (was) report(0, "%s", _("Refresh cancelled."));
            return -1;
        }
        if (pull.on && e->wheel) {
            pull.steps += e->wheel;
            if (pull.steps >= 0 && tabs[cur_tab].pane[pull.pane].top == 0) {
                report(0, "%s", pull.steps >= PULL_STEPS ? _("Release to refresh") : _("Pull to refresh"));
                return -1;
            }
            pull.on = 0;
        }
        if (e->gesture == GESTURE_PINCH) {
            pull.on = 0;
            if (e->scale >= 1.15 || e->scale <= 0.87) { ui_command_invoke(&files_commands, e->scale > 1.0 ? CMD_ZOOM_IN : CMD_ZOOM_OUT); return -1; }
            return 0;
        }
        if (!e->wheel && !e->hwheel) return 0;
        if (!side_hidden && e->col < SIDE) {
            if (!e->wheel) return 0;
            side_sel = base_clamp(side_sel - e->wheel, 0, nplaces - 1);
            return -1;
        }
        int which = 0;
        if (tabs[cur_tab].split) {
            struct view_layout l0;
            pane_layout(&tabs[cur_tab].pane[0], 0, &l0);
            which = e->col > l0.col + l0.cols;
        }
        const struct view_geometry *g = &view_geometry[tabs[cur_tab].pane[which].view];
        if (!e->wheel && !g->horizontal) return 0;
        tabs[cur_tab].active = which;
        if ((mods & KEYS_CTRL) && e->wheel) { ui_command_invoke(&files_commands, e->wheel > 0 ? CMD_ZOOM_IN : CMD_ZOOM_OUT); return -1; }
        scroll_pane_units(P, which, g->horizontal && e->hwheel ? e->hwheel : -g->wheel_step * e->wheel);
        return -1;
    }
    if (pk == UI_POINTER_MOTION) {
        if (drag.mode == DRAG_NONE) return 0;
        if (drag.mode == DRAG_PENDING) {
            int moved = (!e->x && !e->y && (e->col != 0 || e->row > 0)) ? (e->col != drag.ax || e->row != drag.ay)
                      : abs(px - drag.apx) + abs(py - drag.apy) >= (int)(6 * screen_scale() + 0.5);
            if (!moved) return 0;
            drag.mode = DRAG_ITEMS;
        }
        drag.x = px; drag.y = py; drag.col = e->col; drag.row = e->row; drag.mods = mods;
        if (drag.mode == DRAG_ITEMS && !pick_type && wl_data_active && wl_data_drag_start && wl_data_press_serial && wl_data_active()) {
            int w, h;
            screen_pixels(&w, &h);
            if (px < 0 || py < 0 || px >= w || py >= h) {
                if (!(wl_data_drag_active && wl_data_drag_active())) {
                    if (docs_drag.fd >= 0) docs_drag_ended(0, NULL);
                    struct pane *fp = &tabs[cur_tab].pane[drag.pane];
                    int idx[MAX_CLIP], n = targets(fp, idx, drag.item);
                    char home_dir[PATH_MAX], shared[256], why[512] = "";
                    open_user_dirs(home_dir, sizeof home_dir, shared, sizeof shared);
                    char (*real)[PATH_MAX] = n > 0 ? calloc((size_t)n, PATH_MAX) : NULL;
                    int *private = n > 0 ? calloc((size_t)n, sizeof *private) : NULL;
                    char **doc = n > 0 ? calloc((size_t)n, sizeof *doc) : NULL;
                    int nprivate = 0, refused = !real || !private || !doc || is_trash(fp) || !home_dir[0];
                    for (int i = 0; i < n && !refused; i++) {
                        char path[PATH_MAX];
                        int user = file_user();
                        int ok = user >= 0 && base_user_leave(user, item_path(fp, idx[i], path, sizeof path) == 0 &&
                                                                  open_shared_resolve(path, real[i], NULL, 0));
                        if (!ok && real[i][0]) {
                            ok = private[i] = base_path_has_prefix(real[i], home_dir) && strcmp(real[i], home_dir) != 0;
                            nprivate += private[i];
                        }
                        refused = !ok;
                    }
                    if (refused) base_copy_z(why, sizeof why, _("Only files in the home folder can be dragged to other programs."));
                    else if (nprivate > 0) {
                        /* Private home files go through the host document service (tools/DOCUMENTS.md). */
                        struct base_deadline connect_by = { CLOCK_MONOTONIC, base_monotonic_ms() + 5000 };
                        docs_drag.fd = base_unix_connect(DOCS_CONTROL, SOCK_SEQPACKET, &connect_by);
                        if (docs_drag.fd < 0) {
                            fprintf(stderr, "files: document service %s: %s\n", DOCS_CONTROL, strerror(errno));
                            /* TRANSLATORS: %s lists the shared folder names, e.g. "Documents Downloads Drives". */
                            snprintf(why, sizeof why, _("Files outside the shared folders (%s) need the document service, which is not running: the drag did not start."), shared);
                            refused = 1;
                        } else {
                            char *dmsg = malloc(DOCS_MSG_MAX), *reply = malloc(DOCS_MSG_MAX);
                            int ok = dmsg && reply, first = 1;
                            for (int i = 0; ok && i < n;) {
                                int fds[DOCS_FDS_MAX], item[DOCS_FDS_MAX], nfds = 0;
                                size_t dlen = (size_t)snprintf(dmsg, DOCS_MSG_MAX, first ? "begin" : "begin-more %s", docs_drag.session);
                                for (; i < n && nfds < DOCS_FDS_MAX && ok; i++) {
                                    if (!private[i]) continue;
                                    const char *name = base_path_name(real[i]);
                                    int fd = base_user_open(real[i], O_PATH | O_CLOEXEC, 0);
                                    char at[64], now[PATH_MAX];
                                    snprintf(at, sizeof at, "/proc/self/fd/%d", fd);
                                    ssize_t r = fd >= 0 ? readlink(at, now, sizeof now - 1) : -1;
                                    if (r > 0) now[r] = '\0';
                                    ok = r > 0 && base_path_has_prefix(now, home_dir) && strcmp(now, home_dir) != 0 &&
                                         dlen + 1 + strlen(name) < DOCS_MSG_MAX;
                                    if (!ok) {
                                        fprintf(stderr, "files: %s: %s\n", real[i], fd < 0 ? strerror(errno) : "no longer in the home");
                                        if (fd >= 0) close(fd);
                                        break;
                                    }
                                    dlen += (size_t)snprintf(dmsg + dlen, DOCS_MSG_MAX - dlen, "\n%s", name);
                                    item[nfds] = i; fds[nfds++] = fd;
                                }
                                if (ok && nfds > 0) {
                                    struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 5000 };
                                    struct iovec request = { dmsg, dlen }, response = { reply, DOCS_MSG_MAX - 1 };
                                    struct base_packet_spec send_spec = { .max_bytes = dlen, .max_fds = (size_t)nfds, .deadline = &deadline };
                                    struct base_packet_spec recv_spec = { .max_bytes = DOCS_MSG_MAX - 1, .deadline = &deadline };
                                    ssize_t got = base_packet_sendv(docs_drag.fd, &request, 1, fds, (size_t)nfds, &send_spec) == 0
                                                  ? base_packet_recvv(docs_drag.fd, &response, 1, NULL, &recv_spec, NULL) : -1;
                                    ok = got > 0;
                                    if (ok) reply[got] = '\0';
                                    if (ok && strncmp(reply, "ok ", 3) != 0) { fprintf(stderr, "files: document service: %s\n", reply); ok = 0; }
                                    char *line = ok ? reply + 3 : NULL, *next = line ? strchr(line, '\n') : NULL;
                                    if (ok && next) *next++ = '\0';
                                    if (ok && first) base_copy_z(docs_drag.session, sizeof docs_drag.session, line);
                                    ok = ok && line[0] && strcmp(line, docs_drag.session) == 0;
                                    for (int k = 0; ok && k < nfds; k++) {
                                        line = next; next = line ? strchr(line, '\n') : NULL;
                                        if (next) *next++ = '\0';
                                        ok = line && line[0] == '/' && (doc[item[k]] = strdup(line)) != NULL;
                                    }
                                    first = 0;
                                }
                                for (int k = 0; k < nfds; k++) close(fds[k]);
                            }
                            free(dmsg); free(reply);
                            if (!ok) {
                                close(docs_drag.fd); docs_drag.fd = -1; docs_drag.session[0] = '\0';
                                /* TRANSLATORS: %s lists the shared folder names, e.g. "Documents Downloads Drives". */
                                snprintf(why, sizeof why, _("The document service could not offer the files outside the shared folders (%s): the drag did not start."), shared);
                                refused = 1;
                            }
                        }
                    }
                    const char *share[MAX_CLIP];
                    size_t len = 0, joined = 0;
                    for (int i = 0; !refused && i < n; i++) share[i] = private[i] ? doc[i] : real[i];
                    char *uris = refused ? NULL : clipboard_uri_list(share, (size_t)n, &len);
                    char *paths = !uris || !nprivate ? NULL : malloc((size_t)n * PATH_MAX + 1);
                    for (int i = 0; paths && i < n; i++) {
                        size_t plen = strlen(share[i]) + 1;
                        memcpy(paths + joined, share[i], plen);
                        joined += plen;
                    }
                    if (!refused && (!uris || (nprivate && !paths))) { base_copy_z(why, sizeof why, _("The drag to other programs could not start.")); refused = 1; }
                    if (!refused && nprivate > 0) {
                        size_t ksize = joined / 3 * 4 + sizeof DOCS_KEY_PREFIX + 8;
                        char *key = malloc(ksize);
                        refused = !key || docs_key_encode(paths, joined - 1, key, ksize) < 0 ||
                                  wl_data_drag_start(uris, len, key, wl_data_press_serial(), docs_drag_ended, NULL) < 0;
                        free(key);
                    } else if (!refused) refused = wl_data_drag_start(uris, len, NULL, wl_data_press_serial(), NULL, NULL) < 0;
                    if (refused) {
                        if (!why[0]) base_copy_z(why, sizeof why, _("The drag to other programs could not start."));
                        if (docs_drag.fd >= 0) docs_drag_ended(0, NULL);
                        report(1, "%s", why);
                    }
                    for (int i = 0; doc && i < n; i++) free(doc[i]);
                    free(doc); free(private); free(real); free(uris); free(paths);
                }
                drag_stop();
                return -1;
            }
        }
        if (drag.mode == DRAG_BAND) { band_mark(0); band_mark(1); }
        return -1;
    }
    if (pk == UI_POINTER_RELEASE) {
        if (e->button != BTN_LEFT || drag.mode == DRAG_NONE) return 0;
        int mode = drag.mode, from_pane = drag.pane, item = drag.item, clear = drag.clear;
        struct pane *fp = &tabs[cur_tab].pane[from_pane];
        drag_stop();
        if (mode == DRAG_PENDING && clear) { mark_range(fp, 0, fp->nlist - 1, 0); return -1; }
        if (mode != DRAG_ITEMS || pick_type) return -1;
        char dir[PATH_MAX];
        const char *destination = NULL;
        if (hit >= HIT_PLACE && hit - HIT_PLACE < nplaces) destination = places[hit - HIT_PLACE];
        else if (hit_pane >= 0) {
            struct pane *to = &tabs[cur_tab].pane[hit_pane];
            if (file_hit && hit_item < to->nlist && to->list[hit_item].dir && !is_trash(to) &&
                (hit_pane != from_pane || hit_item != item)) {
                if (item_path(to, hit_item, dir, sizeof dir) == 0) destination = dir;
            } else if (hit_pane != from_pane) destination = to->cwd;
        }
        if (destination) drop(fp, item, destination, (mods & KEYS_CTRL) != 0);
        return -1;
    }
    if (!e->pressed) return 0;
    drag_stop();
    int id = hit;
    if (id >= HIT_TAB && id - HIT_TAB < ntabs) {
        if (e->button == BTN_LEFT) tab_select(id - HIT_TAB, 0);
        else if (e->button == BTN_MIDDLE) { if (!pick_type) tab_select(id - HIT_TAB, 1); }
        else if (e->button != BTN_RIGHT) return 0;
        return -1;
    }
    if (e->button != BTN_LEFT && e->button != BTN_RIGHT) return 0;
    if (id >= HIT_COMMAND) return e->button == BTN_LEFT ? id - HIT_COMMAND : 0;
    if (id >= HIT_VIEW && id - HIT_VIEW < VIEWS)
        return e->button == BTN_LEFT ? CMD_VIEW_ICONS + id - HIT_VIEW : -1;
    if (id >= HIT_SORT && id < HIT_TAB) {
        side = 0; tabs[cur_tab].active = (id - HIT_SORT) / 16;
        if (e->button == BTN_RIGHT) { draw(); layout_menu(e->col + 1, e->row + 1, 1); }
        else apply_sort_choice((id - HIT_SORT) % 16);
        return -1;
    }
    if (id >= HIT_PATH && id < HIT_SORT) {
        if (e->button != BTN_LEFT) return 0;
        char up[PATH_MAX], keep[256] = "";
        int k = id - HIT_PATH;
        if (k == 0 || k < (int)strlen(P->cwd)) {
            const char *below = P->cwd + k + 1, *end = strchr(below, '/');
            snprintf(keep, sizeof keep, "%.*s", end ? (int)(end - below) : (int)strlen(below), below);
            snprintf(up, sizeof up, "%.*s", k ? k : 1, P->cwd);
            go_pane(P, up, keep, 1);
        }
        return -1;
    }
    if (id >= HIT_PLACE && id - HIT_PLACE < nplaces) {
        side_sel = id - HIT_PLACE; side = 1;
        if (e->button == BTN_LEFT) open_place();
        return -1;
    }
    if (hit_pane < 0) return 0;
    int which = hit_pane, i = hit_item;
    side = 0; tabs[cur_tab].active = which;
    if (file_hit && i >= P->nlist) return 0;
    if (e->button == BTN_RIGHT) {
        if (file_hit) {
            if (!P->list[i].marked && marked(P)) mark_range(P, 0, P->nlist - 1, 0);
            P->sel = i;
        }
        draw();
        return file_menu(e->col, e->row, file_hit);
    }
    if (file_hit) {
        int clear = 0;
        if (mods & KEYS_SHIFT) mark_range(P, P->sel, i, 1);
        else if (mods & KEYS_CTRL) { P->list[i].marked = !P->list[i].marked; mark_touch(P, 0); }
        else if (!P->list[i].marked && marked(P)) mark_range(P, 0, P->nlist - 1, 0);
        else if (P->list[i].marked && e->clicks != 2) clear = 1;
        P->sel = i; P->follow_sel = 1; msg_sticky = 0;
        if (pk == UI_POINTER_DOUBLE && !(mods & (KEYS_SHIFT | KEYS_CTRL))) return CMD_OPEN;
        if (pick_type) { if (clear) mark_range(P, 0, P->nlist - 1, 0); return -1; }
        drag = (typeof(drag)){ .mode = DRAG_PENDING, .pane = which, .item = i, .mods = mods, .clear = clear,
                               .ax = e->col, .ay = e->row, .apx = px, .apy = py, .col = e->col, .row = e->row };
        return -1;
    }
    struct view_layout l;
    pane_layout(P, which, &l);
    struct ui_rect doc = pane_document(&l, P->top);
    char *base = P->nlist > 0 ? malloc((size_t)P->nlist) : NULL;
    if (P->nlist > 0 && !base) return -1;
    for (int k = 0; k < P->nlist; k++) base[k] = (char)P->list[k].marked;
    drag = (typeof(drag)){ .mode = DRAG_BAND, .pane = which, .mods = mods,
                           .ax = px - doc.col * cell_w, .ay = py - (top_px + doc.row * cell_h),
                           .x = px, .y = py, .col = e->col, .row = e->row,
                           .base = base, .nbase = P->nlist, .base_sel = P->sel };
    band_mark(0);
    return -1;
}

/* F1: the file manager's own keys (ui_help adds every program's). */
static const struct ui_help_line files_help[] = {
    { "Enter, o", N_("Open; open with...") },
    { "Space, Ctrl+A", N_("Mark the item; mark all") },
    { "Ctrl+C, Ctrl+X, Ctrl+V", N_("Copy, cut, paste") },
    { "Ctrl+Alt+C", N_("Copy the path of the selected item or items") },
    { "Ctrl+Z", N_("Undo") },
    { "Delete, Shift+Delete", N_("Move to the Trash; delete permanently") },
    { "F2", N_("Rename; in the Trash, r restores") },
    { "Ctrl+Shift+N, Ctrl+Alt+N", N_("New folder; new empty file") },
    { "Backspace, Alt+Up", N_("The parent folder") },
    { "Alt+Left, Alt+Right", N_("Back, forward") },
    { "Ctrl+F, /", N_("Filter by part of the name") },
    { "Ctrl+Shift+F", N_("Find files") },
    { "Ctrl+L", N_("Go to a location") },
    { "Alt+.", N_("Hidden files shown or not") },
    { "Alt+Enter, i, I", N_("Properties; I: the folder's") },
    { "Shift+F10", N_("The menu of the selected item") },
    { "F3, F9", N_("Split view; the places pane") },
    { "F5", N_("Reload the folder") },
    { "Shift+F4", N_("A terminal in this folder") },
    { "Ctrl+T, Ctrl+W", N_("New tab, close the tab") },
    { "Ctrl+PgDn, Ctrl+PgUp", N_("Next, previous tab") },
    { "Ctrl+1, Ctrl+2, Ctrl+3", N_("Icons, compact, details") },
    { "Ctrl++, Ctrl+-, Ctrl+0", N_("Zoom in, out, back") },
    { "s, C, Ctrl+Alt+1..5", N_("Sort; columns; by name, time, size, type, extension") },
    { "Ctrl+D, Ctrl+U, L", N_("Bookmark the folder; duplicate; create a link") },
    { "w, e", N_("Set as wallpaper; eject the drive or empty the Trash") },
    { "Tab, Shift+Tab", N_("Places and panes") },
    { "Esc, q", N_("Cancel the drag, filter or marks; then back (inside home: its list)") },
    { NULL, NULL },
};

static const struct ui_command commands[] = {
    { .id = CMD_OPEN, .name = N_("Open") }, { .id = CMD_OPEN_WITH, .name = N_("Open with...") },
    { .id = CMD_COPY, .name = N_("Copy"), .action = ACT_COPY }, { .id = CMD_CUT, .name = N_("Cut"), .action = ACT_CUT },
    { .id = CMD_NEW_FOLDER, .name = N_("New folder... (Ctrl+Shift+N)"), .action = ACT_NEW_FOLDER },
    { .id = CMD_PASTE, .name = N_("Paste"), .action = ACT_PASTE }, { .id = CMD_RENAME, .name = N_("Rename..."), .action = ACT_RENAME },
    { .id = CMD_DELETE, .name = N_("Move to Trash"), .action = ACT_DELETE },
    { .id = CMD_RESTORE, .name = N_("Restore"), .chords = (const struct ui_chord[]){ { 'r', 0 } }, .nchords = 1 },
    { .id = CMD_DELETE_PERM, .name = N_("Delete permanently..."), .action = ACT_DELETE_PERMANENT },
    { .id = CMD_WALLPAPER, .name = N_("Set as wallpaper"), .chords = (const struct ui_chord[]){ { 'w', 0 } }, .nchords = 1 },
    { .id = CMD_EJECT, .name = N_("Eject"), .chords = (const struct ui_chord[]){ { 'e', 0 } }, .nchords = 1 },
    { .id = CMD_DUPLICATE, .name = N_("Duplicate (Ctrl+U)"), .chords = (const struct ui_chord[]){ { 'u' & 0x1F, KEYS_CTRL } }, .nchords = 1 },
    { .id = CMD_SYMLINK, .name = N_("Create link... (L)"), .chords = (const struct ui_chord[]){ { 'L', 0 }, { 'L', KEYS_SHIFT } }, .nchords = 2 },
    { .id = CMD_COPY_PATHS, .name = N_("Copy path(s) (Ctrl+Alt+C)"), .chords = (const struct ui_chord[]){ { 'c' & 0x1F, KEYS_CTRL | KEYS_ALT }, { 'c' & 0x1F, KEYS_CTRL | KEYS_ALT | KEYS_SHIFT } }, .nchords = 2 },
    { .id = CMD_NEW_FILE, .name = N_("New empty file... (Ctrl+Alt+N)"), .chords = (const struct ui_chord[]){ { 'n' & 0x1F, KEYS_CTRL | KEYS_ALT }, { 'n' & 0x1F, KEYS_CTRL | KEYS_ALT | KEYS_SHIFT } }, .nchords = 2 },
    { .id = CMD_BOOKMARK, .name = N_("Bookmark folder (Ctrl+D)"), .chords = (const struct ui_chord[]){ { 'd' & 0x1F, KEYS_CTRL } }, .nchords = 1 },
    { .id = CMD_TERMINAL, .name = N_("Open in terminal (Shift+F4)"), .chords = (const struct ui_chord[]){ { K_F1 + 3, KEYS_SHIFT } }, .nchords = 1 },
    { .id = CMD_FIND_FILES, .name = N_("Find files... (Ctrl+Shift+F)"), .action = ACT_FIND_IN_FILES },
    { .id = CMD_INVERT, .name = N_("Invert selection") },
    { .id = CMD_EXTRACT_MENU, .name = N_("Extract") }, { .id = CMD_COMPRESS_MENU, .name = N_("Compress") },
    { .id = CMD_PROPS, .name = N_("Properties"), .action = ACT_PROPERTIES, .chords = (const struct ui_chord[]){ { 'i', 0 }, { 'i', KEYS_SHIFT } }, .nchords = 2 },
    { .id = CMD_FOLDER_PROPS, .name = N_("Folder properties (I)"), .chords = (const struct ui_chord[]){ { 'I', 0 }, { 'I', KEYS_SHIFT } }, .nchords = 2 },
    { .id = CMD_UNDO, .name = N_("Undo"), .action = ACT_UNDO }, { .id = CMD_RELOAD, .name = N_("Refresh (F5)"), .action = ACT_RELOAD },
    { .id = CMD_SORT_MENU, .name = N_("Sort files... (s)"), .chords = (const struct ui_chord[]){ { 's', 0 }, { 's', KEYS_SHIFT } }, .nchords = 2 },
    { .id = CMD_COLS_MENU, .name = N_("Columns... (C)"), .chords = (const struct ui_chord[]){ { 'C', 0 }, { 'C', KEYS_SHIFT } }, .nchords = 2 },
    { .id = CMD_HIDDEN, .name = N_("Show hidden files"), .action = ACT_HIDDEN, .chords = (const struct ui_chord[]){ { '.', 0 }, { '.', KEYS_SHIFT } }, .nchords = 2 },
    { .id = CMD_TOGGLE_SIDE, .chords = (const struct ui_chord[]){ { K_F1 + 8, 0 }, { K_F1 + 8, KEYS_SHIFT } }, .nchords = 2 },
    { .id = CMD_ZOOM_IN, .action = ACT_ZOOM_IN }, { .id = CMD_ZOOM_OUT, .action = ACT_ZOOM_OUT }, { .id = CMD_ZOOM_RESET, .action = ACT_ZOOM_RESET },
    { .id = CMD_SPLIT, .action = ACT_FIND_NEXT }, { .id = CMD_NEW_TAB, .action = ACT_NEW_TAB }, { .id = CMD_CLOSE_TAB, .action = ACT_CLOSE_TAB },
    { .id = CMD_NEXT_TAB, .action = ACT_NEXT_TAB }, { .id = CMD_PREV_TAB, .action = ACT_PREV_TAB },
    { .id = CMD_BACK, .action = ACT_BACK }, { .id = CMD_FORWARD, .action = ACT_FORWARD },
    { .id = CMD_UP, .action = ACT_UP, .chords = (const struct ui_chord[]){ { '\b', 0 }, { 127, 0 }, { '\b', KEYS_SHIFT }, { 127, KEYS_SHIFT } }, .nchords = 4 },
    { .id = CMD_LOCATION, .chords = (const struct ui_chord[]){ { 'l' & 0x1F, KEYS_CTRL } }, .nchords = 1 },
    { .id = CMD_FILTER, .action = ACT_FIND, .chords = (const struct ui_chord[]){ { '/', 0 }, { '/', KEYS_SHIFT } }, .nchords = 2 },
    { .id = CMD_SELECT_ALL, .action = ACT_SELECT_ALL }, { .id = CMD_DESELECT, .action = ACT_DESELECT },
    { .id = CMD_EXTRACT_HERE }, { .id = CMD_EXTRACT_TRASH }, { .id = CMD_EXTRACT_TO },
    { .id = CMD_COMPRESS_TGZ }, { .id = CMD_COMPRESS_ZIP }, { .id = CMD_COMPRESS_TO },
    { .id = CMD_VIEW_ICONS }, { .id = CMD_VIEW_COMPACT }, { .id = CMD_VIEW_DETAILS },
};

static int run_cmd(int cmd, void *arg);
static const struct ui_command_set files_commands = {
    .commands = commands, .count = sizeof commands / sizeof *commands, .invoke = run_cmd,
};

/* Returns 1 for back (last tab closed), 0 to continue. */
static int run_cmd(int cmd, void *arg)
{
    (void)arg;
    enum { EDITABLE = 1, HAS_SELECTION = 2 };
    static const unsigned char needs[] = {
        [CMD_COPY] = HAS_SELECTION, [CMD_CUT] = HAS_SELECTION, [CMD_SYMLINK] = HAS_SELECTION,
        [CMD_DUPLICATE] = HAS_SELECTION, [CMD_RESTORE] = HAS_SELECTION, [CMD_RENAME] = HAS_SELECTION,
        [CMD_DELETE_PERM] = HAS_SELECTION, [CMD_DELETE] = HAS_SELECTION, [CMD_WALLPAPER] = HAS_SELECTION,
        [CMD_TERMINAL] = EDITABLE, [CMD_BOOKMARK] = EDITABLE, [CMD_COPY_PATHS] = EDITABLE, [CMD_INVERT] = EDITABLE,
        [CMD_PASTE] = EDITABLE, [CMD_UNDO] = EDITABLE, [CMD_NEW_FOLDER] = EDITABLE,
        [CMD_NEW_FILE] = EDITABLE, [CMD_EJECT] = EDITABLE,
    };
    unsigned need = (unsigned)cmd < sizeof needs ? needs[cmd] : 0;
    if ((need && pick_type) || (need == HAS_SELECTION && !P->nlist)) return 0;
    const char *folder = is_search(P) && P->search_root[0] ? P->search_root : is_trash(P) ? home : P->cwd;
    switch (cmd) {
    case CMD_SORT_MENU: case CMD_COLS_MENU: {
        struct view_layout l;
        pane_layout(P, tabs[cur_tab].active, &l);
        layout_menu(l.col + 2, l.row + 1, cmd == CMD_COLS_MENU);
        break;
    }
    case CMD_TOGGLE_SIDE: side_hidden = !side_hidden; if (side_hidden) side = 0; file_prefs(P, 1); break;
    case CMD_ZOOM_IN: case CMD_ZOOM_OUT: case CMD_ZOOM_RESET: {
        static const int px[] = { 16, 22, 32, 48, 64, 96, 128 };
        int v = P->view;
        int zoom = cmd == CMD_ZOOM_RESET ? zoom_default[v] : base_clamp(P->zoom[v] + (cmd == CMD_ZOOM_OUT ? -1 : 1), 0, view_geometry[v].zoom_max);
        P->zoom[v] = zoom;
        P->follow_sel = 1;
        report(0, v == VIEW_ICONS ? _("Icons: %d px.") : v == VIEW_COMPACT ? _("Compact zoom: %d.") : _("Details zoom: %d."),
               v == VIEW_ICONS ? px[zoom] : zoom + 1);
        break;
    }
    case CMD_VIEW_ICONS: case CMD_VIEW_COMPACT: case CMD_VIEW_DETAILS:
        P->view = cmd - CMD_VIEW_ICONS; P->follow_sel = 1; file_prefs(P, 1); break;
    case CMD_RELOAD: reload_all(1); break;
    case CMD_SPLIT: {
        struct tab *t = &tabs[cur_tab];
        if (!t->split) {
            pane_like(&t->pane[1], &t->pane[0]);
            t->split = t->active = 1;
            /* TRANSLATORS: Tab and F3 are keys; keep them. */
            report(0, _("Split: Tab goes from pane to pane, F3 closes the active one."));
        } else {
            struct pane *keep = &t->pane[!t->active];
            pane_clear(&t->pane[t->active], 1);
            if (t->active == 0) { t->pane[0] = *keep; memset(keep, 0, sizeof *keep); }
            t->split = t->active = 0;
            report(0, _("One pane."));
        }
        break;
    }
    case CMD_TERMINAL: {
        const char *dir = folder;
        char why[256] = "", spec[512], *argv[16];
        /* The configured terminal (rc.conf program_term: the user's shell, as the
         * user), given this folder; never a shell of files' own. */
        if (open_program(OPEN_PROGRAM "term", dir, spec, sizeof spec, argv, 16) == 0) {
            report(1, _("No terminal is configured (program_term in rc.conf)."));
            break;
        }
        if (wl_backend_requested() > 0) {
            /* A window takes no folder (seat takes no target for term): it starts in home. */
            if (run_program(NULL, "term", "", why, sizeof why))
                report(0, _("Opened with %s in a window (a window cannot take a folder: it starts in home)."), "term");
            else
                report(1, _("Cannot open a %s window: %.400s"), "term", why);
            break;
        }
        /* "shown": on one of several screens, home keeping the others; "back":
         * the terminal is still open behind home; "ended": it exited. */
        int state = run_program(argv, NULL, NULL, why, sizeof why);
        if (state == PROGRAM_FAILED) report(1, _("%s could not be started (%s)."), "term", why);
        else if (state == PROGRAM_OPEN) report(0, _("Opened with %s."), "term");
        else report(0, _("Terminal closed (%s)."), display_path_name(dir));
        break;
    }
    case CMD_FIND_FILES: {
        char root_copy[PATH_MAX];
        base_copy_z(root_copy, sizeof root_copy, folder);
        const char *q = prompt(_("Find files (part of name or *glob*):"), P->search_query, 1);
        if (q && q[0]) {
            base_copy_z(P->search_root, sizeof P->search_root, root_copy);
            base_copy_z(P->search_query, sizeof P->search_query, q);
            P->view = VIEW_DETAILS;
            go_pane(P, SEARCH_URL, NULL, 1);
            report(0, P_("Found %d match in %s.", "Found %d matches in %s.", P->nlist), P->nlist, display_path_name(root_copy));
        }
        break;
    }
    case CMD_BOOKMARK: toggle_bookmark(); break;
    case CMD_COPY_PATHS: {
        int idx[MAX_CLIP], n = targets(P, idx, -1);
        static char buf[MAX_CLIP * 512];
        size_t len = 0;
        if (n == 0 && !is_trash(P) && !is_search(P)) len = base_copy_z(buf, sizeof buf, P->cwd);
        for (int i = 0; i < n && len + PATH_MAX + 2 < sizeof buf; i++) {
            char path[PATH_MAX];
            if (item_path(P, idx[i], path, sizeof path) == 0)
                len += (size_t)snprintf(buf + len, sizeof buf - len, "%s%s", i ? "\n" : "", path);
        }
        if (len > 0 && clipboard_set(CLIPBOARD_REGULAR, buf, len) == CLIPBOARD_OK)
            report(0, P_("Copied %d path to the clipboard.", "Copied %d paths to the clipboard.", n ? n : 1), n ? n : 1);
        else
            report(1, _("Cannot copy path to the clipboard."));
        break;
    }
    case CMD_INVERT: {
        int count = 0;
        for (int i = 0; i < P->nlist; i++) count += (P->list[i].marked = !P->list[i].marked);
        mark_touch(P, 0);
        report(0, P_("Inverted selection: %d item marked.", "Inverted selection: %d items marked.", count), count);
        break;
    }
    case CMD_NEW_TAB:
        if (ntabs == MAX_TABS) {
            report(1, P_("There is %d tab already.", "There are %d tabs already.", MAX_TABS), MAX_TABS);
        } else {
            memset(&tabs[ntabs], 0, sizeof tabs[ntabs]);
            pane_like(&tabs[ntabs].pane[0], P);
            cur_tab = ntabs++;
            /* TRANSLATORS: first %d is the current tab number, second %d is the total number of tabs. */
            report(0, _("Tab %d of %d."), cur_tab + 1, ntabs);
        }
        break;
    case CMD_CLOSE_TAB: if (ntabs > 1) tab_select(cur_tab, 1); else return 1; break;
    case CMD_NEXT_TAB: case CMD_PREV_TAB: tab_select(cur_tab + (cmd == CMD_PREV_TAB ? -1 : 1), 0); break;
    case CMD_BACK: case CMD_FORWARD: {
        int forward = cmd == CMD_FORWARD;
        struct place_visit *from = forward ? P->fwd : P->back, *to = forward ? P->back : P->fwd;
        int *nfrom = forward ? &P->nfwd : &P->nback, *nto = forward ? &P->nback : &P->nfwd;
        if (*nfrom == 0) {
            report(0, forward ? _("Nothing to go forward to.") : _("Nothing to go back to."));
        } else {
            struct place_visit v = from[--*nfrom];
            char here[PATH_MAX], keep[256];
            base_copy_z(here, sizeof here, P->cwd);
            base_copy_z(keep, sizeof keep, selected_name(P));
            if (go_pane(P, v.path, v.keep, 0) == 0) visit_push(to, nto, here, keep);
            free(v.path); free(v.keep);
        }
        break;
    }
    case CMD_UP: {
        char up[PATH_MAX], keep[256];
        if (is_search(P) && P->search_root[0]) { go_pane(P, P->search_root, NULL, 1); break; }
        /* TRANSLATORS: Alt+Left is the key; keep it. */
        if (is_trash(P)) { report(0, _("The Trash is a place of its own: Alt+Left goes back.")); break; }
        if (strcmp(P->cwd, "/") == 0) break;
        base_copy_z(keep, sizeof keep, display_path_name(P->cwd));
        base_path_parent(P->cwd, up, sizeof up);
        go_pane(P, up, keep, 1);
        break;
    }
    case CMD_LOCATION: {
        const char *loc = prompt(_("Location:"), P->cwd, 1);
        if (loc && loc[0]) {
            char exp[PATH_MAX];
            if (loc[0] == '~' && (loc[1] == '/' || loc[1] == '\0')) { snprintf(exp, sizeof exp, "%s%s", home, loc + 1); loc = exp; }
            go_pane(P, loc, NULL, 1);
        }
        break;
    }
    case CMD_FILTER: {
        const char *f = prompt(_("Filter (part of the name):"), P->filter, 0);
        base_copy_z(P->filter, sizeof P->filter, f ? f : "");
        load_pane(P, NULL, 1);
        break;
    }
    case CMD_HIDDEN: {
        char keep[256];
        base_copy_z(keep, sizeof keep, selected_name(P));
        hidden = !hidden; reload_all(0); load_pane(P, keep, 1);
        break;
    }
    case CMD_PROPS: case CMD_FOLDER_PROPS: {
        int folder_self = cmd == CMD_FOLDER_PROPS, trash = is_trash(P), is_dir = 0;
        char path[PATH_MAX], target[PATH_MAX] = "", loc_dir[PATH_MAX] = "";
        struct file *f = NULL;
        const char *type = "inode/directory", *disp_name = "";
        if (folder_self || P->nlist == 0) {
            const char *d = trash ? "" : is_search(P) ? P->search_root : P->cwd;
            if (!d[0]) break;
            base_copy_z(path, sizeof path, d);
            disp_name = display_path_name(path);
            is_dir = 1;
        } else {
            if (item_path(P, P->sel, path, sizeof path) < 0) break;
            f = &P->list[P->sel]; type = item_type(P, P->sel); disp_name = shown_name(f); is_dir = f->dir;
        }
        if (trash) base_copy_z(loc_dir, sizeof loc_dir, TRASH_URL);
        else base_path_parent(path, loc_dir, sizeof loc_dir);
        const char *origin = trash && f ? f->origin : NULL;
        usage = (struct tree_usage){ .max_children = 200000 };
        int user = file_user();
        if (user < 0) break;
        if (is_dir) nftw(path, count_one, 16, FTW_PHYS);
        base_user_leave(user, 0);
        const struct tree_usage contents = usage;
        for (;;) {
            struct stat st = { 0 }, lst = { 0 };
            struct statx stx = { 0 };
            struct statvfs vfs = { 0 };
            user = file_user();
            if (user < 0) break;
            lstat(path, &lst);
            if (stat(path, &st) < 0) st = lst;
            if (S_ISLNK(lst.st_mode)) {
                ssize_t n = readlink(path, target, sizeof target - 1);
                if (n >= 0) target[n] = '\0';
            }
            int has_btime = statx(AT_FDCWD, path, AT_SYMLINK_NOFOLLOW, STATX_BTIME, &stx) == 0 &&
                            (stx.stx_mask & STATX_BTIME) && stx.stx_btime.tv_sec > 0;
            int has_vfs = statvfs(path, &vfs) == 0 && vfs.f_blocks > 0;
            base_user_leave(user, 0);
            char size[192], ondisk[64], dates[4][32], perm[16], owner_val[160], perm_val[64], fs_val[128] = "";
            text_human_size((long long)st.st_blocks * 512LL, ondisk, sizeof ondisk);
            if (is_dir) {
                char b[32], files_str[48], dirs_str[48];
                text_human_size(contents.bytes, b, sizeof b);
                snprintf(files_str, sizeof files_str, P_("%d file", "%d files", contents.files), contents.files);
                snprintf(dirs_str, sizeof dirs_str, P_("%d folder", "%d folders", contents.dirs), contents.dirs);
                /* TRANSLATORS: first %s is human size (e.g. "12 KiB"), second %s is "%d file(s)", third %s is "%d folder(s)". */
                snprintf(size, sizeof size, _("%s (%s, %s)"), b, files_str, dirs_str);
            } else {
                text_human_size(st.st_size, size, sizeof size);
                snprintf(size + strlen(size), sizeof size - strlen(size), _(" (%lld B, %s on disk)"), (long long)st.st_size, ondisk);
            }
            time_t when[] = { st.st_mtime, st.st_atime, has_btime ? (time_t)stx.stx_btime.tv_sec : st.st_ctime, origin ? f->deleted : 0 };
            for (int i = 0; i < 3 + (origin != NULL); i++)
                strftime(dates[i], sizeof dates[i], "%Y-%m-%d %H:%M:%S", localtime(&when[i]));
            mode_string(st.st_mode, perm);
            int sw = side_hidden ? 0 : SIDE, r0 = ntabs > 1 ? 3 : 2, r = r0 + 2;
            last_frame.valid = 0;
            screen_fill(sw, r0, screen_cols() - sw, rows(), BG);
            ui_hits_clear();
            screen_text(sw + 1, r0, is_dir && (folder_self || !f) ? _("Folder Properties") : _("Properties"), ACCENT_TEXT, BG);
            snprintf(owner_val, sizeof owner_val, "%s (%u) : %s (%u)",
                     id_name(st.st_uid, 0), (unsigned)st.st_uid, id_name(st.st_gid, 1), (unsigned)st.st_gid);
            snprintf(perm_val, sizeof perm_val, "%s (0%03o)", perm, (unsigned)(st.st_mode & 07777));
            if (has_vfs) {
                char ffree[32], ftotal[32];
                text_human_size((long long)vfs.f_bavail * (long long)vfs.f_frsize, ffree, sizeof ffree);
                text_human_size((long long)vfs.f_blocks * (long long)vfs.f_frsize, ftotal, sizeof ftotal);
                snprintf(fs_val, sizeof fs_val, _("%s free of %s"), ffree, ftotal);
            }
            struct ui_kv_row props[] = {
                { .key = _("Name:"), .value = disp_name }, { .key = _("Location:"), .value = loc_dir },
                { .key = _("Original:"), .value = origin }, { .key = _("Deleted:"), .value = origin ? dates[3] : NULL },
                { .key = _("Points to:"), .value = target[0] ? target : NULL }, { .key = _("Type:"), .value = type },
                { .key = _("Size:"), .value = size }, { .key = _("Modified:"), .value = dates[0] }, { .key = _("Accessed:"), .value = dates[1] },
                { .key = has_btime ? _("Created:") : _("Changed:"), .value = dates[2] },
                { .key = _("Owner:"), .value = owner_val }, { .key = _("Permissions:"), .value = perm_val },
                { .key = _("Filesystem:"), .value = has_vfs ? fs_val : NULL },
            };
            for (size_t i = 0; i < sizeof props / sizeof *props; i++) {
                if (!props[i].value) continue;
                props[i].key_width = 12;
                ui_kv_draw(&props[i], (struct ui_rect){ sw + 1, r++, screen_cols() - sw - 1, 1 }, FG, BG, NULL);
            }
            int writable = !pick_type && !trash, regular = S_ISREG(st.st_mode);
            int exec = writable && regular, mode = writable && !S_ISLNK(lst.st_mode), c = sw + 1;
            /* TRANSLATORS: x, m, Enter and Esc are keys; keep them. */
            if (exec) c = ui_button(c, r + 1, (st.st_mode & 0111) ? _("x: -exec") : _("x: +exec"), HIT_PROPERTY + 'x');
            if (mode) c = ui_button(c, r + 1, _("m: chmod..."), HIT_PROPERTY + 'm');
            ui_button(c, r + 1, _("Enter / Esc: close"), HIT_PROPERTY + 27);
            screen_flush();
            int key = modal_wait_key(NULL), mods = keys_modifiers();
            if (key == K_SHOWN || key == K_REPAINT) { draw(); continue; }
            struct ui_input in = ui_input_decode(key, mods, 1);
            if ((in.pointer_kind == UI_POINTER_CLICK || in.pointer_kind == UI_POINTER_DOUBLE) && in.pointer.hit >= HIT_PROPERTY)
                key = in.pointer.hit - HIT_PROPERTY;
            if ((key == 'x' && exec) || (key == 'm' && mode)) {
                mode_t next = st.st_mode & 07777;
                if (key == 'x') next = (next & 0111) ? next & ~0111 : next | 0111;
                else {
                    char cur_oct[16], *end;
                    snprintf(cur_oct, sizeof cur_oct, "%03o", (unsigned)next);
                    const char *pin = prompt(_("Octal permissions (e.g. 644 or 755):"), cur_oct, 1);
                    if (!pin || !pin[0]) continue;
                    unsigned long val = strtoul(pin, &end, 8);
                    if (*end || val > 07777UL) continue;
                    next = (mode_t)val;
                }
                user = file_user();
                if (user < 0) break;
                int cfd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
                struct stat cst;
                int ok = cfd >= 0 && fstat(cfd, &cst) == 0 && !S_ISLNK(cst.st_mode) &&
                         (!regular || S_ISREG(cst.st_mode)) && fchmod(cfd, next) == 0;
                if (cfd >= 0) close(cfd);
                base_user_leave(user, 0);
                if (ok && f) { f->exec = regular && (next & 0111) != 0; f->mode = (f->mode & ~07777) | next; }
            } else {
                int act = in.key == key ? in.action : key_list_action(key, mods);
                if (act == ACT_QUIT) close_asked = 1;
                if (act == ACT_QUIT || act == ACT_CANCEL || key == '\n' || key == 'i' || key == 'I') break;
            }
        }
        break;
    }
    case CMD_SELECT_ALL:
        mark_range(P, 0, P->nlist - 1, 1);
        report(0, P_("Marked %d item.", "Marked all %d items.", P->nlist), P->nlist);
        break;
    case CMD_DESELECT: mark_range(P, 0, P->nlist - 1, 0); break;
    case CMD_COPY: case CMD_CUT: {
        int cut = cmd == CMD_CUT, idx[MAX_CLIP];
        while (nclip > 0) free(clip[--nclip]);
        clip_cut = 0;
        clip_published = clip_stale_revision = clip_stale_uri = 0;
        /* TRANSLATORS: r is the key; keep it. */
        if (is_trash(P)) { report(1, _("Items in the Trash are restored (r), not copied.")); break; }
        int n = targets(P, idx, -1);
        for (int i = 0; i < n; i++) {
            char path[PATH_MAX];
            if (item_path(P, idx[i], path, sizeof path) == 0 && (clip[nclip] = strdup(path)) != NULL) nclip++;
        }
        if (!nclip) break;
        clip_cut = cut;
        char (*real)[PATH_MAX] = calloc((size_t)nclip, sizeof *real);
        const char *shared[MAX_CLIP];
        int all = real && nclip == n;
        int user = file_user();
        all &= user >= 0;
        for (int i = 0; all && i < nclip; i++) {
            all = open_shared_resolve(clip[i], real[i], NULL, 0);
            shared[i] = real[i];
        }
        if (user >= 0) base_user_leave(user, 0);
        int status = all ? clipboard_set_files_tracked(shared, (size_t)nclip, cut, &clip_published) : CLIPBOARD_FAILED;
        free(real);
        if (status != CLIPBOARD_OK) {
            clip_stale_revision = clipboard_files_revision();
            if ((clip_stale_revision & 1) && clipboard_has_files()) {
                char **older;
                size_t count;
                int old_cut;
                if (clipboard_get_files_tracked(&older, &count, &old_cut, &clip_stale_revision) == CLIPBOARD_OK) {
                    clip_stale_uri = file_clip_hash(older, count, old_cut);
                    for (size_t i = 0; i < count; i++) free(older[i]);
                    free(older);
                }
            }
        }
        /* TRANSLATORS: Ctrl+V is the key; keep it. */
        if (!all) report(0, "%s", _("Available only in this window: not all selected items are in shared folders. Press Ctrl+V to paste."));
        else if (status != CLIPBOARD_OK) report(1, _("Available only in this window: %s"), _(clipboard_error(status)));
        else report(0, cut ? P_("Cut %d item; Ctrl+V puts it in the folder shown.",
                                "Cut %d items; Ctrl+V puts them in the folder shown.", nclip)
                           : P_("Copied %d item; Ctrl+V puts it in the folder shown.",
                                "Copied %d items; Ctrl+V puts them in the folder shown.", nclip), nclip);
        break;
    }
    case CMD_PASTE: {
        /* TRANSLATORS: Delete is the key; keep it. */
        if (is_trash(P)) { report(1, _("Nothing is pasted into the Trash: Delete moves items there.")); break; }
        char **external;
        size_t count;
        int ext_cut;
        uint64_t revision;
        int status = clipboard_get_files_tracked(&external, &count, &ext_cut, &revision);
        int stale = nclip && revision && (revision == clip_stale_revision ||
                    (status == CLIPBOARD_OK && (revision & 1) && clip_stale_uri &&
                     file_clip_hash(external, count, ext_cut) == clip_stale_uri));
        char **sources = NULL;
        int pinned[MAX_CLIP], npinned = 0;
        int nsrc = 0, move = 0;
        if (status == CLIPBOARD_OK && !stale) {
            int valid = count <= MAX_CLIP;
            int own_cut = nclip && clip_cut && ext_cut && count == (size_t)nclip && clip_published &&
                          (revision == clip_published || (revision & clip_published & 1));
            int user = file_user();
            int hfd = user < 0 ? -1 : open(home, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            valid &= hfd >= 0;
            for (size_t i = 0; valid && i < count; i++) {
                char path[PATH_MAX], local[PATH_MAX];
                /* Resolve once with the common policy, then pin under the actual
                 * shared root. Copy never resolves this pathname again. */
                valid = open_shared_resolve(external[i], path, NULL, 0) && base_path_has_prefix(path, home);
                if (!valid) break;
                const char *rel = path + strlen(home);
                while (*rel == '/') rel++;
                size_t len = strcspn(rel, "/");
                if (len == 0 || len > NAME_MAX) { valid = 0; break; }
                char root[NAME_MAX + 1];
                snprintf(root, sizeof root, "%.*s", (int)len, rel);
                int fd = openat(hfd, root, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (fd >= 0) {
                    pinned[npinned] = rel[len] ? base_openat2(fd, rel + len + 1, O_PATH, BENEATH) : fcntl(fd, F_DUPFD_CLOEXEC, 3);
                    base_close(fd);
                }
                if (fd < 0 || pinned[npinned] < 0) { valid = 0; break; }
                npinned++;
                if (own_cut && (!realpath(clip[i], local) || strcmp(local, path))) own_cut = 0;
                if (strcmp(path, external[i])) {
                    char *resolved = strdup(path);
                    if (!resolved) { valid = 0; break; }
                    free(external[i]);
                    external[i] = resolved;
                }
            }
            base_close(hfd);
            if (user >= 0) base_user_leave(user, 0);
            clip_cut = 0; /* A new offer or a spent cut cannot authorize a later move. */
            if (!valid) report(1, "%s", _("The clipboard file list is too large or contains an inaccessible or non-shared path."));
            else {
                sources = own_cut ? clip : external;
                nsrc = own_cut ? nclip : (int)count;
                move = own_cut;
            }
        } else if (nclip && (stale || status == CLIPBOARD_EMPTY || status == CLIPBOARD_NO_TEXT || !revision)) {
            sources = clip;
            nsrc = nclip;
            if (clip_published && revision != clip_published) clip_cut = 0;
            move = clip_cut;
        } else if (status != CLIPBOARD_EMPTY && status != CLIPBOARD_NO_TEXT &&
                   (revision || status != CLIPBOARD_FAILED)) {
            clip_cut = 0;
            report(1, "%s", _(clipboard_error(status)));
        }
        if (sources) {
            transfer(sources, nsrc, P->cwd, move, sources == external ? pinned : NULL);
            if (move) while (nclip > 0) free(clip[--nclip]);
            clip_cut = 0;
            reload_all(0);
        }
        while (npinned > 0) base_close(pinned[--npinned]);
        for (size_t i = 0; i < count; i++) free(external[i]);
        free(external);
        break;
    }
    case CMD_UNDO: {
        static const char *const what[] = {
            N_("moved back from the Trash"), N_("renamed back"), N_("removed the new folder"),
            N_("deleted the copies"), N_("moved back"), N_("removed the created file"),
        };
        if (nundo == 0) { report(0, _("Nothing to undo.")); break; }
        struct undo *u = &undos[nundo - 1];
        char question[128];
        snprintf(question, sizeof question,
                 P_("Undo the copy: delete the %d copied item permanently?",
                    "Undo the copy: delete the %d copied items permanently?", u->n), u->n);
        if (u->kind == UNDO_COPY && confirm(CONFIRM, question) != 0) { report(0, _("Nothing undone.")); break; }
        int done = 0, failed = 0, retained = 0;
        int user = file_user();
        if (user < 0) break;
        copy_state(1); /* moved back across filesystems: copied whole or not at all */
        for (int i = u->n - 1; i >= 0 && copying.stop == COPY_GOING; i--) {
            const struct undo_path *item = u->items[i];
            int ok;
            if (u->kind == UNDO_MKDIR) ok = rmdir(item->to) == 0;
            else if (u->kind == UNDO_CREATE) {
                struct stat st;
                ok = lstat(item->to, &st) == 0 && (S_ISLNK(st.st_mode) || st.st_size == 0) && unlink(item->to) == 0;
            } else if (u->kind == UNDO_COPY) ok = base_remove_tree(item->to) == 0;
            else {
                int result = copy_item(item->to, item->from, 1, u->kind == UNDO_TRASH ? item->info : NULL, -1);
                if (result < -1) { retained = 1; break; }
                ok = result == 0;
            }
            done += ok; failed += !ok;
        }
        base_user_leave(user, 0);
        copy_state(-1);
        /* TRANSLATORS: %s is the undone action, %d is the count of items undone. */
        if (!retained) report(failed != 0, failed ? P_("Undone: %s (%d item); some could not be (is something there now?).",
                                        "Undone: %s (%d items); some could not be (is something there now?).", done)
                                   : P_("Undone: %s (%d item).", "Undone: %s (%d items).", done),
               _(what[u->kind]), done);
        undo_discard(u);
        reload_all(0);
        break;
    }
    case CMD_NEW_FOLDER: case CMD_NEW_FILE: case CMD_SYMLINK: case CMD_RENAME: {
        static const struct {
            const char *question, *success, *failure, *refusal;
            int undo;
        } edit[] = {
            [CMD_NEW_FOLDER - CMD_NEW_FOLDER] = { N_("New folder:"), N_("Made %s."), N_("Cannot make %s."), N_("No folder is made in the Trash."), UNDO_MKDIR },
            [CMD_NEW_FILE - CMD_NEW_FOLDER] = { N_("New empty file:"), N_("Created %s (Ctrl+Z to undo)."), N_("Cannot create %s."), N_("No file is created here."), UNDO_CREATE },
            [CMD_SYMLINK - CMD_NEW_FOLDER] = { N_("Symbolic link name:"), N_("Created link %s (Ctrl+Z to undo)."), N_("Cannot create link %s."), NULL, UNDO_CREATE },
            /* TRANSLATORS: %s is the new name; Ctrl+Z and r are keys. */
            [CMD_RENAME - CMD_NEW_FOLDER] = { N_("Rename to:"), N_("Renamed to %s (Ctrl+Z to undo)."), N_("Cannot rename to %s (taken?)."), N_("Items in the Trash are restored (r), not renamed."), UNDO_RENAME },
        };
        int kind = cmd - CMD_NEW_FOLDER, link = cmd == CMD_SYMLINK, rename = cmd == CMD_RENAME;
        if (is_trash(P) || (is_search(P) && (link || cmd == CMD_NEW_FILE))) {
            if (edit[kind].refusal) report(1, "%s", _(edit[kind].refusal));
            break;
        }
        char target[PATH_MAX], initial[280] = "", path[PATH_MAX], keep[256];
        if (rename) base_copy_z(initial, sizeof initial, P->list[P->sel].name);
        if (link) {
            if (item_path(P, P->sel, target, sizeof target) < 0) break;
            snprintf(initial, sizeof initial, "%.240s.link", P->list[P->sel].name);
        }
        const char *name = prompt(_(edit[kind].question), initial, link);
        if (!name || !name[0] || strchr(name, '/') ||
            (rename ? !strcmp(name, initial) : !strcmp(name, ".") || !strcmp(name, ".."))) break;
        base_copy_z(keep, sizeof keep, name);
        if (rename) rename_unprotected = 0;
        int user = file_user();
        if (user < 0) break;
        int ok = 0;
        if (base_path_join(path, sizeof path, P->cwd, keep) == 0) {
            if (rename) ok = base_path_join(target, sizeof target, P->cwd, initial) == 0 && rename_new(target, path) == 0;
            else if (cmd == CMD_NEW_FOLDER) ok = mkdir(path, 0755) == 0;
            else if (link) ok = symlink(target, path) == 0;
            else { int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644); if (fd >= 0) { close(fd); ok = 1; } }
        }
        base_user_leave(user, 0);
        if (ok) {
            struct undo *u = undo_push(NULL, edit[kind].undo, NULL, NULL, NULL);
            undo_push(u, 0, rename ? target : NULL, path, NULL);
            if (u->n == 0) undo_discard(u);
        }
        if (rename && !ok && rename_unprotected) report(1, "%s", _(UNPROTECTED_NOTICE));
        else report(!ok, _(ok ? edit[kind].success : edit[kind].failure), keep);
        load_pane(P, rename && !ok ? initial : keep, 1);
        break;
    }
    case CMD_DUPLICATE:
        if (!is_trash(P) && !is_search(P)) drop(P, -1, NULL, 1);
        break;
    case CMD_RESTORE:
        if (is_trash(P)) {
            int idx[MAX_CLIP], n = targets(P, idx, -1), done = 0;
            char why[PATH_MAX + 64] = "";
            int user = file_user();
            if (user < 0) break;
            copy_state(1); /* back to another filesystem: whole or not at all */
            for (int i = 0; i < n && copying.stop == COPY_GOING; i++) {
                const struct file *f = &P->list[idx[i]];
                char file[PATH_MAX], info[PATH_MAX];
                struct stat st;
                if (!f->troot || trash_paths(f->troot, f->name, file, info, sizeof file) < 0) continue;
                if (lstat(f->origin, &st) == 0) snprintf(why, sizeof why, _("%s is there already: not restored"), f->origin);
                else {
                    int result = copy_item(file, f->origin, 1, info, -1);
                    if (result < -1) { base_copy_z(why, sizeof why, msg); break; }
                    if (result < 0) snprintf(why, sizeof why, _("cannot restore %s: %s"), f->origin, strerror(errno));
                    else done++;
                }
            }
            base_user_leave(user, 0);
            copy_state(-1);
            if (why[0])
                /* TRANSLATORS: %d is the count restored, %s is why another item could not be restored. */
                report(1, P_("Restored %d item; %s.", "Restored %d items; %s.", done), done, why);
            else
                report(0, P_("Restored %d item to where it was.", "Restored %d items to where they were.", done), done);
            reload_all(0);
        }
        break;
    case CMD_DELETE: case CMD_DELETE_PERM: {
        int idx[MAX_CLIP], n = targets(P, idx, -1), failed = 0;
        if (cmd == CMD_DELETE && !is_trash(P)) { trash_items(P, idx, n); break; }
        char question[512];
        if (n == 0) break;
        if (n == 1) snprintf(question, sizeof question, _("Delete %s permanently?"), shown_name(&P->list[idx[0]]));
        else snprintf(question, sizeof question, P_("Delete the %d marked item permanently?", "Delete the %d marked items permanently?", n), n);
        if (confirm(CONFIRM, question) != 0) { report(0, _("Nothing deleted.")); break; }
        int user = file_user();
        if (user < 0) break;
        for (int i = 0; i < n; i++) {
            char path[PATH_MAX], info[PATH_MAX];
            const struct file *f = &P->list[idx[i]];
            if (item_path(P, idx[i], path, sizeof path) < 0 || base_remove_tree(path) != 0) failed++;
            else if (f->troot && trash_paths(f->troot, f->name, NULL, info, sizeof info) == 0) unlink(info);
        }
        base_user_leave(user, 0);
        report(failed != 0, failed ? P_("Deleted %d item; some could not be deleted.", "Deleted %d items; some could not be deleted.", n - failed)
                                   : P_("Deleted %d item.", "Deleted %d items.", n - failed), n - failed);
        reload_all(0);
        break;
    }
    case CMD_WALLPAPER: {
        char path[PATH_MAX], type[128];
        if (P->list[P->sel].dir || is_trash(P)) break;
        int user = file_user();
        if (user < 0) break;
        int ok = base_user_leave(user, item_path(P, P->sel, path, sizeof path) == 0 && open_type(path, type, sizeof type) == 0);
        if (!ok || strncmp(type, "image/", 6) != 0) report(1, _("w makes an image the wallpaper; %s is not one."), P->list[P->sel].name);
        else if (rc_set("wallpaper", path) < 0) report(1, _("Cannot write %s."), RC_CONF);
        else report(0, _("Wallpaper: %s; the shared display shows it when it is next shown."), P->list[P->sel].name);
        break;
    }
    case CMD_EJECT: {
        char path[PATH_MAX];
        if (is_trash(P)) {
            struct trash_root roots[16];
            int user = file_user();
            if (user < 0) break;
            int n = trash_roots(roots, sizeof roots / sizeof *roots), count = 0, failed = 0;
            for (int remove = 0; remove <= 1; remove++) {
                for (int r = 0; r < n; r++) {
                    int fd = openat(roots[r].files, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
                    DIR *d = fd < 0 ? NULL : fdopendir(fd);
                    if (!d) { base_close(fd); failed++; continue; }
                    for (struct dirent *e; (e = next_dir_entry(d));) {
                        if (!remove) { if (count < INT_MAX) count++; continue; }
                        char payload[NAME_MAX + 64], metadata[NAME_MAX + 1];
                        snprintf(payload, sizeof payload, "/proc/self/fd/%d/%s", fd, e->d_name);
                        if (base_remove_tree(payload) < 0 || fsync(fd) < 0) failed++;
                        else if (snprintf(metadata, sizeof metadata, "%s.trashinfo", e->d_name) < (int)sizeof metadata &&
                                 unlinkat(roots[r].info, metadata, 0) < 0 && errno != ENOENT) failed++;
                    }
                    failed += errno != 0;
                    closedir(d);
                }
                base_user_leave(user, 0);
                if (failed || remove || !count) {
                    if (remove) {
                        report(failed != 0, failed ? _("The Trash is emptied, but for what could not be deleted.") : _("The Trash is empty."));
                        reload_all(0);
                    } else report(failed != 0, "%s", failed ? _("Could not read the Trash.") : _("The Trash is empty."));
                    break;
                }
                char question[128];
                snprintf(question, sizeof question,
                         P_("Empty the Trash: delete its %d item permanently?", "Empty the Trash: delete its %d items permanently?", count), count);
                if (confirm(CONFIRM, question) != 0) { report(0, _("Nothing deleted.")); break; }
                user = file_user();
                if (user < 0) break;
            }
            for (int r = 0; r < n; r++) { close(roots[r].files); close(roots[r].info); }
        } else if (selected_drive(path, sizeof path)) {
            const char *name = P->list[P->sel].name;
            const struct cloud_mount *cloud = cloud_at(path);
            if (cloud && !strcmp(path, cloud->path)) {
                cloud_begin(NULL, path, CLOUD_UNMOUNT);
            } else if (drive_job.fd >= 0) {
                report(1, _("%s is still being ejected."), drive_job.name);
            } else {
                char request[PATH_MAX + 8];
                int rn = snprintf(request, sizeof request, "eject\t%s", path);
                struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 5000 };
                int fd = base_unix_connect(DRIVES_CONTROL, SOCK_SEQPACKET, &deadline);
                if (fd < 0 || rn < 0 || rn >= (int)sizeof request || base_packet_send(fd, request, (size_t)rn, NULL, 0, MSG_DONTWAIT) < 0) {
                    if (fd >= 0) close(fd);
                    report(1, _("%s cannot be ejected: the drives service is not running."), name);
                } else {
                    drive_job.fd = fd;
                    base_copy_z(drive_job.name, sizeof drive_job.name, name);
                    report(0, _("Ejecting %s..."), name);
                }
            }
        } else report(1, _("e ejects a drive in Drives (or empties the Trash)."));
        break;
    }
    case CMD_EXTRACT_HERE: case CMD_EXTRACT_TRASH: case CMD_EXTRACT_TO:
    case CMD_COMPRESS_TGZ: case CMD_COMPRESS_ZIP: case CMD_COMPRESS_TO:
        archive_action(cmd);
        break;
    default: break;
    }
    return 0;
}

/* The caller may be a single-output task, or home with every output.
 * Native reflow is local to files; restore the caller's mode and drawing
 * target, including callers that deliberately retain a mirrored canvas. */
static int files_screens_begin(int *previous)
{
    int was = screen_is_extended();
    *previous = was ? screen_output_current() : 0;
    screen_extended(1);
    files_output_name[0] = '\0';
    select_output(*previous >= 0 ? *previous : 0);
    select_output(-1);
    last_frame.valid = 0;
    return was;
}

static void files_screens_end(int was, int previous)
{
    last_frame.valid = 0;
    if (!was) screen_extended(0);
    else if (screen_is_extended() && screen_output_count() > 0)
        screen_output_select(previous >= 0 && previous < screen_output_count() ? previous : 0);
}

static int files_session(const char *dir, const char *keep, const char *type,
                         const char *what, const char *folder, char *out, size_t size)
{
    open_user_dirs(home, sizeof home, dirs, sizeof dirs);
    if (!home[0]) return 0;
    if (ntabs == 0) {
        ntabs = 1; cur_tab = 0;
        tabs[0].pane[0].view = VIEW_DETAILS;
        memcpy(tabs[0].pane[0].zoom, zoom_default, sizeof zoom_default);
        file_prefs(&tabs[0].pane[0], 0);
    }
    rebuild_places();
    side = side_sel = msg_sticky = 0;
    msg[0] = '\0';

    int previous, was = files_screens_begin(&previous);
    close_asked = 0;
    if (type) {
        if (go_pane(P, dir, keep, 1) < 0) go_pane(P, home, NULL, 1);
        pick_type = type;
        report(0, "%s", what);
    } else {
        if (!P->cwd[0] || (!is_trash(P) && !is_search(P) && !base_path_has_prefix(P->cwd, home)) ||
            go_pane(P, P->cwd, NULL, 0) < 0)
            go_pane(P, home, NULL, 0);
        if (folder) {
            char path[PATH_MAX], real[PATH_MAX], fdir[PATH_MAX];
            struct stat st;
            if (open_normalize(folder, path, sizeof path) == 0) {
                int user = file_user();
                int ok = user >= 0 && base_user_leave(user, realpath(path, real) != NULL && stat(real, &st) == 0);
                if (!ok || !base_path_has_prefix(real, home)) {
                    report(1, _("Only the home (%s) is shown for a container."), home);
                } else {
                    int folder_only = S_ISDIR(st.st_mode);
                    if (!folder_only) base_path_parent(real, fdir, sizeof fdir);
                    if (go_pane(P, folder_only ? real : fdir, folder_only ? NULL : base_path_name(real), 1) == 0) {
                        if (folder_only) {
                            for (int i = 0; i < P->nlist; i++)
                                if (!P->list[i].dir && (P->list[P->sel].dir || P->list[i].mtime > P->list[P->sel].mtime)) P->sel = i;
                            P->follow_sel = 1;
                        }
                        /* TRANSLATORS: Enter and o are keys; keep them. */
                        report(0, _("Shown for a container: Enter or o opens the selected file."));
                    }
                }
            }
        } else take_request();
    }
    int scroll_events = pointer_scroll_events(1), chosen = 0, show = 1;
    last_frame.valid = 0;
    while (!close_asked) {
        unsigned seen_msg = msg_gen, seen_epoch = list_epoch;
        if (cloud_job.child.pid) {
            int done = base_child_step(&cloud_job.child, NULL, 0);
            if (done < 0 && errno == ETIMEDOUT) {
                cloud_cancel();
                report(1, _("Cloud drive timed out; the previous list is kept."));
            } else if (done) {
                int stage = cloud_job.stage, status = cloud_job.child.status;
                struct pane *p = NULL;
                for (int t = 0; t < ntabs && !p; t++)
                    for (int k = 0; k <= tabs[t].split && !p; k++)
                        if (!strcmp(tabs[t].pane[k].cwd, cloud_job.path)) p = &tabs[t].pane[k];
                if (!p && stage != CLOUD_UNMOUNT) {
                    cloud_cancel();
                } else {
                    int ok = done > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
                    if (ok && stage == CLOUD_REFRESH) {
                        cloud_cancel();
                        cloud_begin(p, p->cwd, CLOUD_READ);
                    } else {
                        if (ok && stage == CLOUD_READ && hidden == cloud_job.hidden) {
                            int fd = cloud_job.fd;
                            struct stat st;
                            if (fstat(fd, &st) != 0 || st.st_size < 0 || st.st_size % sizeof(struct cloud_entry) != 0 ||
                                (uint64_t)st.st_size / sizeof(struct cloud_entry) > CLOUD_LIST_MAX || lseek(fd, 0, SEEK_SET) < 0)
                                ok = 0;
                            struct pane next = { 0 };
                            struct cloud_entry row;
                            for (size_t n = ok ? (size_t)st.st_size / sizeof row : 0; ok && n; n--) {
                                if (base_read_bytes_fd(fd, &row, sizeof row) != sizeof row) { ok = 0; break; }
                                if (row.magic != CLOUD_LIST_MAGIC || !memchr(row.name, 0, sizeof row.name) ||
                                    !memchr(row.type, 0, sizeof row.type) || !row.name[0] ||
                                    strchr(row.name, '/') || !strcmp(row.name, ".") || !strcmp(row.name, "..")) { ok = 0; break; }
                                if (!hidden && row.name[0] == '.') { next.nhidden++; continue; }
                                if (!shown(row.name, p->filter)) continue;
                                struct file *f = new_entry(&next, row.name, row.dir, row.link, row.mode, row.uid, row.gid, row.size,
                                                           (time_t)row.mtime, S_ISREG(row.mode) && (row.mode & 0111));
                                if (!f) { ok = 0; break; }
                                base_copy_z(f->type, sizeof f->type, row.type);
                            }
                            if (ok) {
                                if (drag.mode != DRAG_NONE && p == &tabs[cur_tab].pane[drag.pane]) drag_stop();
                                pane_clear(p, 0);
                                free(p->list);
                                p->list = next.list; p->cap = next.cap; p->nlist = next.nlist; p->nhidden = next.nhidden;
                                mark_touch(p, 1);
                                sort_pane(p, cloud_job.keep);
                                p->top = cloud_job.top;
                                if (!cloud_job.pass) report(0, _("Cloud drive list updated."));
                            } else pane_clear(&next, 1);
                        }
                        if (ok && stage == CLOUD_UNMOUNT) { cloud_discover(); report(0, _("Cloud drive unmounted.")); }
                        cloud_cancel();
                        if (!ok) report(1, _("Cloud drive operation failed; the previous list is kept. See Settings > Cloud drives."));
                    }
                }
            }
        }
        while (drive_job.fd >= 0) {
            char dmsg[PATH_MAX + 128], *fields[3];
            ssize_t n = base_packet_recv(drive_job.fd, dmsg, sizeof dmsg - 1, NULL, 0, NULL, MSG_DONTWAIT);
            if (n < 0 && (errno == EAGAIN || errno == EINTR)) break;
            if (n <= 0 || (dmsg[n] = '\0', base_split_tsv(dmsg, fields, 3) != 3)) {
                report(1, _("Ejecting %s failed: the drives service stopped. Do not unplug it yet."), drive_job.name);
            } else {
                const char *kind = fields[0], *name = fields[1], *detail = fields[2];
                if (!strcmp(kind, "writing")) {
                    /* GVfs: "Writing data to %s\nDevice should not be unplugged." */
                    report(0, _("Writing data to %s. Don't unplug it yet."), name);
                    continue;
                }
                static const struct base_label errors[] = {
                    /* TRANSLATORS: Drives is the folder name ~/Drives; keep it. */
                    { "not-drive", N_("%s is not a drive (only those in Drives are ejected).") },
                    { "another", N_("Another drive is being ejected; try %s again when it is done.") },
                    { "held", N_("%s is still in use (a program has the device open); it was not ejected.") },
                };
                if (!strcmp(kind, "safe")) report(0, _("%s can be safely unplugged now."), name);
                else if (!strcmp(kind, "busy")) {
                    if (detail[0]) report(1, _("%s is in use: files on it are open in %s."), name, detail);
                    else report(1, _("%s is in use: close the files open on it first."), name);
                } else {
                    const char *message = base_label_lookup(errors, sizeof errors / sizeof *errors, detail, NULL);
                    if (message) report(1, _(message), name);
                    else report(1, _("%s was not ejected: %s"), name, detail);
                }
            }
            close(drive_job.fd);
            drive_job.fd = -1;
            reload_all(0);
        }
        show |= msg_gen != seen_msg || list_epoch != seen_epoch;
        if (show) draw();
        show = 1;
        int key = key_poll_timeout(drive_job.fd, drag.mode == DRAG_BAND ? 40 : cloud_job.child.pid ? 100 : 2000);
        if (repaint_key(key) && key == K_REPAINT) continue;
        int mods = keys_modifiers(), cmd = CMD_NONE;
        if (key == K_POINTER) {
            int output = files_output;
            cmd = pointer_command();
            if (cmd <= 0) { show = cmd < 0 || output != files_output; continue; }
        }
        if (cmd == CMD_QUIT || key_action(key, mods) == ACT_QUIT) { close_asked = 1; continue; }
        if (key == 0 && drag.mode == DRAG_BAND) { show = band_mark(1); continue; }
        if (key == K_SHOWN || key == 0) {
            char program[OPEN_NAME];
            if (!pick_type && files_program_request(program, sizeof program, 0)) break;
            unsigned said = msg_gen;
            int took = pick_type ? 0 : take_request();
            if (!took && key == K_SHOWN) reload_all(0);
            int cloud_changed = 0;
            if (key == 0) {
                struct stat st;
                int exists = lstat(CLOUD_STATUS, &st) == 0 && S_ISREG(st.st_mode) &&
                             st.st_uid == geteuid() && !(st.st_mode & 022);
                const struct stat *old = &cloud_status_stat;
                if (exists != !!old->st_mode ||
                    (exists && !base_stat_matches(&st, old, BASE_STAT_SIZE | BASE_STAT_MTIME))) {
                    rebuild_places();
                    cloud_changed = 1;
                }
            }
            show = key == K_SHOWN || took || cloud_changed || msg_gen != said || (!(msg_sticky && msg[0]) && vfs_update(P));
            if (!show) screen_draw_outputs(files_output, draw_output, NULL);
            continue;
        }
        int act = key_list_action(key, mods); /* a list: q is Esc */
        if (cmd == CMD_CANCEL || act == ACT_CANCEL) {
            if (drag.mode != DRAG_NONE) band_mark(-1);
            else if (pull.on) { pull.on = 0; report(0, "%s", _("Refresh cancelled.")); }
            else if (cloud_job.child.pid) { cloud_cancel(); report(0, "%s", _("Cancelled.")); }
            else if (P->filter[0]) { P->filter[0] = '\0'; load_pane(P, NULL, 1); }
            else if (marked(P) > 0) { mark_range(P, 0, P->nlist - 1, 0); msg_sticky = 0; }
            else if (side && !side_hidden) side = 0;
            else if (pick_type || !standalone) break;
            else msg_sticky = 0;
            continue;
        }
        if (key == K_ACT_HOME) { if (!pick_type && !standalone) break; continue; }
        drag_stop();
        if (act == ACT_HELP) {
            last_frame.valid = 0;
            if (ui_help(_("Files keys"), files_help) == ACT_QUIT) close_asked = 1;
            continue;
        }
        if (act == ACT_CONTEXT_MENU) {
            struct view_layout l;
            pane_layout(P, tabs[cur_tab].active, &l);
            cmd = file_menu(l.col + 2, l.row + 1, P->nlist > 0);
            if (cmd < 0) continue;
        }
        if (key >= K_CTRL_0 + 1 && key <= K_CTRL_0 + 3) cmd = CMD_VIEW_ICONS + key - (K_CTRL_0 + 1);
        if ((mods & (KEYS_CTRL | KEYS_ALT)) == (KEYS_CTRL | KEYS_ALT) && key >= '1' && key <= '5') {
            apply_sort_choice(sort_options[key - '1'].id);
            continue;
        }
        if (cmd == CMD_NONE) {
            if ((mods & (KEYS_ALT | KEYS_META)) && act == ACT_NONE && key > ' ' && key < 0x7F) continue;
            const struct ui_command *binding = ui_command_match(&files_commands, key, mods, 1);
            if (binding) cmd = binding->id;
        }
        if (cmd == CMD_OPEN || cmd == CMD_OPEN_WITH) key = cmd == CMD_OPEN ? '\n' : 'o';
        else if (cmd != CMD_NONE) { if (ui_command_invoke(&files_commands, cmd)) break; continue; }
        if (act == ACT_NEXT_FIELD || act == ACT_PREV_FIELD) {
            int places_visible = !side_hidden, n = 1 + tabs[cur_tab].split + places_visible;
            int pos = side && places_visible ? 0 : tabs[cur_tab].active + places_visible;
            pos = (pos + (act == ACT_PREV_FIELD ? n - 1 : 1)) % n;
            side = places_visible && pos == 0;
            if (!side) tabs[cur_tab].active = pos - places_visible;
        } else if (side && !side_hidden) {
            if (key == K_UP && side_sel > 0) side_sel--;
            else if (key == K_DOWN && side_sel < nplaces - 1) side_sel++;
            else if (key == '\n' || key == K_RIGHT) open_place();
        } else if (key == K_UP || key == K_DOWN || key == K_PGUP || key == K_PGDN ||
                   key == K_BOL || key == K_EOL || (P->view != VIEW_DETAILS && (key == K_LEFT || key == K_RIGHT))) {
            struct view_layout l;
            pane_layout(P, tabs[cur_tab].active, &l);
            int last_idx = P->nlist > 0 ? P->nlist - 1 : 0, next = P->sel, step = 0, clamp_lane = 0;
            if (key == K_BOL) next = 0;
            else if (key == K_EOL) next = last_idx;
            else if (key == K_PGUP || key == K_PGDN) next = P->sel + (key == K_PGDN ? 1 : -1) * l.unit * l.span;
            else {
                int horizontal = key == K_LEFT || key == K_RIGHT;
                clamp_lane = horizontal == l.horiz;
                step = (key == K_DOWN || key == K_RIGHT ? 1 : -1) * (clamp_lane ? l.unit : 1);
            }
            if (step < 0) next = (!clamp_lane || P->sel >= -step) ? P->sel + step : P->sel;
            else if (step > 0) next = (!clamp_lane || P->sel / step < last_idx / step) ? P->sel + step : P->sel;
            next = base_clamp(next, 0, last_idx);
            if (mods & KEYS_SHIFT) mark_range(P, P->sel, next, 1);
            P->sel = next;
            P->follow_sel = 1;
            msg_sticky = 0;
        } else if (key == K_LEFT && P->view == VIEW_DETAILS) {
            ui_command_invoke(&files_commands, CMD_UP);
        } else if ((key == '\n' || (key == K_RIGHT && P->view == VIEW_DETAILS) || key == 'o') && P->nlist > 0) {
            if (pick_type && key == 'o' && strcmp(pick_type, "inode/directory") != 0) continue;
            char path[PATH_MAX];
            if (is_trash(P)) {
                /* TRANSLATORS: r and i are keys; keep them. %s is a file name. */
                report(0, _("In the Trash: r restores %s, i shows its properties."), shown_name(&P->list[P->sel]));
            } else if (item_path(P, P->sel, path, sizeof path) < 0) {
                report(1, _("The path is too long."));
            } else if (P->list[P->sel].dir && key != 'o') {
                go_pane(P, path, NULL, 1);
            } else if (pick_type) {
                char ptype[OPEN_TYPE];
                int user = file_user();
                int ok = user >= 0 && base_user_leave(user, open_type(path, ptype, sizeof ptype)) == 0;
                if (!ok || strncmp(ptype, pick_type, strlen(pick_type)) != 0) {
                    /* TRANSLATORS: first %s is a file name, second %s is a MIME type prefix (e.g. "image/"). */
                    report(1, _("%s cannot be chosen here: not %s*."), P->list[P->sel].name, pick_type);
                } else {
                    base_copy_z(out, size, path);
                    chosen = 1;
                    break;
                }
            } else {
                open_file(path, key == 'o', NULL); /* a folder: only by o, Open with... */
            }
        } else if (key == ' ' && !pick_type && P->nlist > 0) {
            P->list[P->sel].marked = !P->list[P->sel].marked;
            mark_touch(P, 0);
            P->sel = P->sel < P->nlist - 1 ? P->sel + 1 : P->sel;
            P->follow_sel = 1;
        }
    }
    pointer_scroll_events(scroll_events);
    pull.on = 0;
    cloud_cancel();
    pick_type = NULL;
    drag_stop();
    files_screens_end(was, previous);
    return chosen;
}

void files_view(void) { files_session(NULL, NULL, NULL, NULL, NULL, NULL, 0); }
void files_standalone(void) { standalone = 1; }
void files_view_at(const char *folder) { files_session(NULL, NULL, NULL, NULL, folder, NULL, 0); }

int files_pick(const char *dir, const char *keep, const char *type, const char *what, char *out, size_t size)
{
    return files_session(dir, keep, type, what, NULL, out, size);
}

int files_close_asked(void) { return close_asked; }
