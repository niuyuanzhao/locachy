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
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <ftw.h>
#include <grp.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/fsuid.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sched.h>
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
#ifndef VIEW_PROGRAM
#define VIEW_PROGRAM "/usr/local/bin/view"
#endif
#ifndef EDIT_PROGRAM
#define EDIT_PROGRAM "/usr/local/bin/edit"
#endif
#ifndef ARCHIVE_PROGRAM_BIN
#define ARCHIVE_PROGRAM_BIN "/usr/local/bin/archive"
#endif

static int seat_window(const char *program, const char *target, char *why, size_t size);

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
#define MAX_FILES 100000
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
#define HIT_AREA  200000  /* + the pane: its empty space */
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
enum { KIND_FOLDER, KIND_FILE, KIND_TEXT, KIND_IMAGE, KIND_AUDIO, KIND_VIDEO, KIND_PDF, KIND_ARCHIVE, KIND_EXEC };
static const int zoom_max[VIEWS] = { 6, 2, 2 }, zoom_default[VIEWS] = { 2, 0, 0 };

struct file {
    char name[256];   /* in trash://: its name in the Trash's files */
    int dir, marked, exec, link, items; /* items: child count for folders (-1 until counted) */
    mode_t mode;
    uid_t uid;
    gid_t gid;
    long long size, blocks;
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
    unsigned mark_gen, mark_cached_gen;
    int mark_count;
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
static struct pane *P; /* the active pane of the shown tab */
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
static const char *pick_type; /* files_pick: the type a file must have to be chosen */
/* Quitting was asked for (the window's close, Ctrl+Q, Alt+F4: ACT_QUIT):
 * files leaves, once nothing unfinished (a copy) holds it; files_close_asked
 * tells the caller. */
static int close_asked;
/* files-main's program of its own, not home's file manager (files.h). */
static int standalone;

/* A managed window on the shared display, not a screen of home's. */
static int in_window(void)
{
    return wl_backend_requested() > 0;
}

/* Did process 1 run the program it was asked to open (base_open's why:
 * "back TASK", "shown TASK", "ended TASK STATUS")? Not with no process 1 to
 * ask, nor when it could not be started (-1) or run (127). */
static int program_ran(const char *why)
{
    if (strncmp(why, "no process 1", 12) == 0) {
        return 0;
    }
    const char *status = strrchr(why, ' ');
    return strncmp(why, "ended ", 6) != 0 || !status || (strcmp(status, " -1") != 0 && strcmp(status, " 127") != 0);
}

struct cloud_mount {
    char name[256], path[PATH_MAX], state[32], reason[32];
};
static struct cloud_mount clouds[32];
static int nclouds;
static struct {
    int seen, exists;
    dev_t dev;
    ino_t ino;
    off_t size;
    struct timespec mtim;
} cloud_status_stat;
static void rebuild_places(void);
static struct {
    struct base_child child;
    int fd, stage, top, hidden;
    unsigned pass; /* the reload_all that began this read; 0: none */
    char path[PATH_MAX], keep[256];
} cloud_job;
/* reload_all's passes (after an operation, whose result stays on the line:
 * its reads report a failure only), and whether one is reading. */
static unsigned cloud_passes;
static int cloud_reloading;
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
static int cloud_begin(struct pane *p, int stage);
static void cloud_tick(void);
/* What cloud_tick and drive_tick changed on the screen, and whether
 * the pointer moved the input to another output: browse draws then. */
static int cloud_dirty, drive_dirty, output_switched;
static void draw_invalidate(void);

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

static int picking_folder(void)
{
    return pick_type && strcmp(pick_type, "inode/directory") == 0;
}

static void as_user(int on)
{
    setfsgid(on ? USER : 0);
    setfsuid(on ? USER : 0);
}

static void vfs_invalidate_all(void)
{
    for (int t = 0; t < ntabs; t++) {
        tabs[t].pane[0].vfs_valid = 0;
        tabs[t].pane[1].vfs_valid = 0;
    }
}

static void mark_touch(struct pane *p)
{
    if (++p->mark_gen == 0) p->mark_gen = 1;
    p->mark_cached_gen = 0;
    list_epoch++;
}

static void mark_reset(struct pane *p)
{
    if (++p->mark_gen == 0) p->mark_gen = 1;
    p->mark_cached_gen = p->mark_gen;
    p->mark_count = 0;
    p->mark_bytes = 0;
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

static int is_trash(const struct pane *p)
{
    return strcmp(p->cwd, TRASH_URL) == 0;
}

static int is_search(const struct pane *p)
{
    return strcmp(p->cwd, SEARCH_URL) == 0;
}

static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash && slash[1] ? slash + 1 : path;
}

/* Root-owned metadata only: neither discovery nor drawing opens the remote. */
static void cloud_discover(void)
{
    draw_invalidate();
    nclouds = 0;
    cloud_status_stat.seen = 1;
    cloud_status_stat.exists = 0;
    int fd = open(CLOUD_STATUS, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    struct stat st;
    if (fd < 0) return;
    /* Written by the root service; home runs as root (tests: as their user). */
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 022)) {
        close(fd);
        return;
    }
    cloud_status_stat.exists = 1;
    cloud_status_stat.dev = st.st_dev;
    cloud_status_stat.ino = st.st_ino;
    cloud_status_stat.size = st.st_size;
    cloud_status_stat.mtim = st.st_mtim;
    FILE *in = fdopen(fd, "r");
    if (!in) { close(fd); return; }
    char line[PATH_MAX + 512], drives[PATH_MAX];
    if (base_path_join(drives, sizeof drives, home, "Drives") < 0) { fclose(in); return; }
    while (fgets(line, sizeof line, in) && nclouds < 32) {
        /* name, path, state, last success, and a reason category */
        char *fields[5];
        int n = base_split_tsv(line, fields, 5);
        if (n < 4 || !fields[0][0] || strpbrk(fields[0], "/\\") || !strcmp(fields[0], ".") || !strcmp(fields[0], "..")) continue;
        char expected[PATH_MAX];
        if (base_path_join(expected, sizeof expected, drives, fields[0]) < 0 || strcmp(expected, fields[1])) continue;
        struct cloud_mount *c = &clouds[nclouds++];
        snprintf(c->name, sizeof c->name, "%.255s", fields[0]);
        snprintf(c->path, sizeof c->path, "%s", expected);
        snprintf(c->state, sizeof c->state, "%.31s", fields[2]);
        snprintf(c->reason, sizeof c->reason, "%.31s", n > 4 ? fields[4] : "");
    }
    fclose(in);
}

/* Re-read CLOUD_STATUS when its metadata changes (e.g. connecting -> online or
 * failed while idle); returns 1 when the sidebar or cloud list changed. */
static int cloud_status_refresh(void)
{
    struct stat st;
    int exists = lstat(CLOUD_STATUS, &st) == 0 && S_ISREG(st.st_mode) &&
                 st.st_uid == geteuid() && !(st.st_mode & 022);
    if (cloud_status_stat.seen && exists == cloud_status_stat.exists &&
        (!exists || (st.st_dev == cloud_status_stat.dev && st.st_ino == cloud_status_stat.ino &&
                     st.st_size == cloud_status_stat.size &&
                     st.st_mtim.tv_sec == cloud_status_stat.mtim.tv_sec &&
                     st.st_mtim.tv_nsec == cloud_status_stat.mtim.tv_nsec))) {
        return 0;
    }
    rebuild_places(); /* the places and the cloud list, read again by cloud_discover */
    return 1;
}

static const struct cloud_mount *cloud_at(const char *path)
{
    for (int i = 0; i < nclouds; i++) if (base_path_has_prefix(path, clouds[i].path)) return &clouds[i];
    return NULL;
}

static const char *cloud_state(const struct cloud_mount *c)
{
    if (!strcmp(c->state, "failed")) {
        return !strcmp(c->reason, "authentication") ? _("sign in again") :
               !strcmp(c->reason, "network") ? _("offline") : _("needs attention");
    }
    return !strcmp(c->state, "ready") ? _("online") : !strcmp(c->state, "mounting") ? _("connecting") :
           !strcmp(c->state, "refreshing") ? _("refreshing") : !strcmp(c->state, "unmounted") ? _("unmounted") : _("needs attention");
}


static void mode_string(mode_t m, char *out)
{
    static const char rwx[] = "rwx";
    out[0] = S_ISDIR(m) ? 'd' : S_ISLNK(m) ? 'l' : '-';
    for (int i = 0; i < 9; i++) {
        out[1 + i] = (m & (1 << (8 - i))) ? rwx[i % 3] : '-';
    }
    out[10] = '\0';
}

/* A user's (group: a group's) name, or its number; the last 16 of each kept. */
static const char *id_name(unsigned int id, int group)
{
    static struct { unsigned int id; int set; char name[32]; } cache[2][16];
    static int next[2];
    for (int i = 0; i < 16; i++) {
        if (cache[group][i].set && cache[group][i].id == id) return cache[group][i].name;
    }
    struct passwd *pw = group ? NULL : getpwuid((uid_t)id);
    struct group *gr = group ? getgrgid((gid_t)id) : NULL;
    const char *name = pw ? pw->pw_name : gr ? gr->gr_name : NULL;
    int slot = next[group]++ % 16;
    cache[group][slot].id = id;
    cache[group][slot].set = 1;
    if (name && name[0]) {
        snprintf(cache[group][slot].name, sizeof cache[group][slot].name, "%.31s", name);
    } else {
        snprintf(cache[group][slot].name, sizeof cache[group][slot].name, "%u", id);
    }
    return cache[group][slot].name;
}
#define uid_name(uid) id_name((unsigned int)(uid), 0)
#define gid_name(gid) id_name((unsigned int)(gid), 1)

static void owner_string(const struct file *f, char *out, size_t size)
{
    snprintf(out, size, "%.20s:%.20s", uid_name(f->uid), gid_name(f->gid));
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
static void output_ready(void);
static void drag_stop(void);

static void modal_underlay(void *arg)
{
    (void)arg;
    draw_invalidate();
    draw();
}

/* For a re-shown canvas, forget its old pointer gesture before redrawing. */
static void refresh_canvas(int key, int update_output)
{
    if (key == K_SHOWN) {
        drag_stop();
        pull.on = 0;
        if (update_output) output_ready();
    }
    draw_invalidate();
}

static int modal_wait_key(void *arg)
{
    int fd = arg ? *(const int *)arg : -1;
    int key = key_poll_timeout(fd, -1);
    if (key == K_ACT_HOME) return 0; /* process 1's: the modal waits */
    if (key == K_SHOWN || key == K_REPAINT) refresh_canvas(key, 1);
    return key;
}

static void copy_on_term(int sig)
{
    (void)sig;
    int saved = errno;
    copy_terminated = 1;
    if (copy_wake[1] >= 0) {
        ssize_t r = write(copy_wake[1], "", 1);
        (void)r;
    }
    errno = saved;
}

/* Copies (moving: moves) begin: SIGTERM stops them instead of ending the
 * program at once (no SA_RESTART: a long read or write ends early). */
static void copy_begin(int moving)
{
    memset(&copying, 0, sizeof copying);
    copying.active = 1;
    copying.moving = moving;
    copying.shown = copying.drawn = base_monotonic();
    copy_terminated = 0;
    if (copy_wake[0] < 0 && pipe2(copy_wake, O_CLOEXEC | O_NONBLOCK) < 0) {
        copy_wake[0] = copy_wake[1] = -1;
    }
    struct sigaction sa = { .sa_handler = copy_on_term };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, &copy_saved_term);
}

/* They are over: SIGTERM as it was. One that came meanwhile, its copy now
 * cleaned up, ends the program as it would have. 1 if they were stopped. */
static int copy_end(void)
{
    int stopped = copying.stop != COPY_GOING;
    char byte;
    copying.active = 0;
    copying.stop = COPY_GOING;
    sigaction(SIGTERM, &copy_saved_term, NULL);
    while (copy_wake[0] >= 0 && read(copy_wake[0], &byte, 1) == 1) {
    }
    if (copy_terminated) {
        copy_terminated = 0;
        say("files: asked to end during a copy: the unfinished copy was removed");
        raise(SIGTERM);
    }
    return stopped;
}

static void copy_show(void)
{
    char done[32], total[32];
    text_human_size(copying.done, done, sizeof done);
    text_human_size(copying.total, total, sizeof total);
    /* TRANSLATORS: %s are a file name, the bytes copied and the bytes in all; Esc is the key. */
    report(0, copying.moving ? _("Moving %s: %s of %s. Esc: stop.") : _("Copying %s: %s of %s. Esc: stop."),
           copying.name, done, total);
    draw();
}

/* Esc while copying (closing 0), or quitting (1: the window's close, Ctrl+Q): stop the copy?
 * For a close: y stops it and closes, n closes when it is done, Esc keeps the
 * window. Another close meanwhile stops it and closes. */
static int copy_wait_key(void *arg)
{
    int key = modal_wait_key(arg);
    if (copy_terminated) return 27; /* abort modal immediately on SIGTERM */
    if (key == K_CLOSE) key_close_kept(); /* keep window open until copy cleanup */
    return key;
}

static void copy_ask(int closing)
{
    const char *btns[3] = { _("Y: yes"), _("N: no"), _("Esc: stay") };
    static const int keys[3] = { 'y', 'n', 27 };
    int r = ui_ask_buttons_run(&(struct ui_buttons){
        .title = closing ? _("Copy in progress") : _("Stop copying?"),
        /* TRANSLATORS: y, n and Esc are keys; keep them. */
        .text = closing ? _("The copy is not finished. y: stop it now and close, n: close when it is done, Esc: stay.")
                        : _("Stop copying? What is not copied yet is not kept. y/N"),
        .buttons = btns,
        .n = closing ? 3 : 2,
        .def = 1,
        .cancel = closing ? 2 : 1,
        .keys = keys,
        .arg = &copy_wake[0],
        .modal = { .wait = copy_wait_key, .underlay = modal_underlay },
    });
    if (copy_terminated) {
        copying.stop = COPY_TERMINATED;
    } else if (r == UI_FORM_QUIT) {
        close_asked = 1;
        copying.stop = COPY_STOPPED;
    } else if (r == 0) {
        copying.stop = COPY_STOPPED;
    } else if (closing && r == 2) {
        close_asked = 0;
    }
}

/* Between chunks: SIGTERM or a stop seen; at most every
 * copy_tick_interval, the progress drawn and the keys looked at. -1: stop. */
static int copy_tick(void)
{
    if (copy_terminated) {
        copying.stop = COPY_TERMINATED;
    }
    if (copying.stop != COPY_GOING || !copying.active) {
        return copying.stop != COPY_GOING ? -1 : 0;
    }
    double now = base_monotonic();
    if (now - copying.shown < copy_tick_interval) {
        return 0;
    }
    /* The progress is drawn at a fifth of that rate: keys stay quick, and
     * the canvas is not drawn again for each look. */
    if (now - copying.drawn >= 5 * copy_tick_interval) {
        copying.drawn = now;
        copy_show();
    }
    copying.shown = now;
    for (int i = 0; i < 16 && copying.stop == COPY_GOING; i++) {
        int key = key_poll_timeout(copy_wake[0], 0);
        if (copy_terminated) {
            copying.stop = COPY_TERMINATED;
        } else if (key == 0) {
            break;
        } else if (key == K_SHOWN || key == K_REPAINT) {
            refresh_canvas(key, 1);
            copy_show();
        } else {
            int act = key_action(key, keys_modifiers());
            if (act == ACT_QUIT) {
                if (key == K_CLOSE) key_close_kept(); /* it stays open on purpose: the copy is asked about */
                close_asked = 1;
                copy_ask(1);
                copy_show();
            } else if (act == ACT_CANCEL) {
                copy_ask(0);
                copy_show();
            }
        }
    }
    as_user(1); /* every copy runs as the user */
    return copying.stop != COPY_GOING ? -1 : 0;
}

/* The copy must not retry a write interrupted by its termination signal. */
static int write_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n < 0 && errno == EINTR && !copy_terminated) continue;
        if (n <= 0) return -1;
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Read directory entries without the two navigation names. */
static struct dirent *next_dir_entry(DIR *d)
{
    struct dirent *e;
    while (d && (e = readdir(d)))
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) return e;
    return NULL;
}

/* nftw has no callback context. Copy counts all regular bytes; Properties
 * skips the root, counts the children too, and stops after its work budget. */
static struct tree_usage { long long bytes; int files, dirs, max_children; } usage;

static int count_one(const char *path, const struct stat *st, int flag, struct FTW *ftw)
{
    (void)path;
    if (usage.max_children && !ftw->level) return 0;
    if (flag == FTW_F && S_ISREG(st->st_mode)) usage.bytes += st->st_size;
    if (!usage.max_children) return 0;
    if (flag == FTW_D || flag == FTW_DP) usage.dirs++; else usage.files++;
    return usage.files + usage.dirs > usage.max_children;
}

/* from copied to to, which it creates exclusively (mkdir, O_EXCL, symlink):
 * never over a name that is there. 0, or -1 (errno; ECANCELED: stopped)
 * with nothing it made left: a folder goes with what was copied into it, a
 * file is removed before it is closed (a FUSE drive with a write cache, as
 * rclone's, uploads a file when it is closed, and never one removed while
 * open). */
static int copy_tree(const char *from, const char *to)
{
    struct stat st;
    if (copy_tick() < 0) {
        errno = ECANCELED;
        return -1;
    }
    if (lstat(from, &st) < 0) return -1;
    if (S_ISLNK(st.st_mode)) {
        char link[PATH_MAX];
        ssize_t n = readlink(from, link, sizeof link - 1);
        if (n < 0) return -1;
        link[n] = '\0';
        return symlink(link, to);
    }
    /* Read, write and execute only, as cp does without -p: no setuid,
     * setgid or sticky bit comes with a copy; the copy is the user's. */
    if (S_ISDIR(st.st_mode)) {
        if (mkdir(to, (st.st_mode & 0777) | 0700) < 0) return -1;
        DIR *d = opendir(from);
        struct dirent *e;
        int failed = d == NULL;
        while (!failed && copying.stop == COPY_GOING && (e = next_dir_entry(d))) {
            char a[PATH_MAX], b[PATH_MAX];
            failed = base_path_join(a, sizeof a, from, e->d_name) < 0 || base_path_join(b, sizeof b, to, e->d_name) < 0 ||
                     copy_tree(a, b) < 0;
        }
        int saved = copying.stop != COPY_GOING ? ECANCELED : errno;
        if (d) closedir(d);
        if (failed || copying.stop != COPY_GOING) {
            base_remove_tree(to);
            errno = saved;
            return -1;
        }
        return 0;
    }
    if (!S_ISREG(st.st_mode)) return 0; /* devices, sockets: not copied */
    int in = open(from, O_RDONLY | O_CLOEXEC);
    int out = in < 0 ? -1 : open(to, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, st.st_mode & 0777);
    char buf[65536];
    ssize_t n = 0;
    while (in >= 0 && out >= 0 && (n = read(in, buf, sizeof buf)) != 0) {
        if (n < 0 && errno == EINTR && !copy_terminated) continue;
        if (n < 0 || write_all(out, buf, (size_t)n) < 0) {
            n = -1;
            break;
        }
        copying.done += n;
        if (copy_tick() < 0) {
            n = -1;
            break;
        }
    }
    int saved = errno, failed = in < 0 || out < 0 || n < 0;
    if (in >= 0) close(in);
    if (out >= 0) {
        if (failed) unlink(to); /* before close, so FUSE does not upload it */
        if (close(out) < 0 && !failed) {
            failed = 1;
            saved = errno;
            unlink(to);
        }
    }
    errno = copying.stop != COPY_GOING ? ECANCELED : saved;
    return failed ? -1 : 0;
}

/* Has dir's drive no atomic no-replace rename (RENAME_NOREPLACE: EINVAL or
 * ENOSYS, as FUSE without rename2, rclone's mounts)? Asked of the drive
 * itself, never by a racy look: an empty file of ours under a hidden name is
 * so renamed to another, then removed before it is closed (nothing of it
 * reaches a cloud). 0 too when that file cannot be made: the copy says why. */
static int no_rename2(const char *dir)
{
    char a[PATH_MAX], b[PATH_MAX];
    const char *d = strcmp(dir, "/") == 0 ? "" : dir;
    unsigned k = copy_serial++;
    if (snprintf(a, sizeof a, "%s/" COPY_TEMP "%d-%u", d, (int)getpid(), k) >= (int)sizeof a ||
        snprintf(b, sizeof b, "%s/" COPY_TEMP "%d-%u-probe", d, (int)getpid(), k) >= (int)sizeof b) {
        return 0;
    }
    int fd = open(a, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        return 0;
    }
    int r = renameat2(AT_FDCWD, a, AT_FDCWD, b, RENAME_NOREPLACE);
    int missing = r != 0 && (errno == EINVAL || errno == ENOSYS);
    unlink(r == 0 ? b : a);
    close(fd);
    return missing;
}

/* Never replace a name created meanwhile. A rename on a drive without the
 * atomic primitive (no_rename2) is refused, not emulated with a racy look
 * first; rename_unprotected then says so, for the notice. EINVAL for a
 * folder into itself is not that. */
static int rename_unprotected;

static int rename_new(const char *from, const char *to)
{
    size_t n = strlen(from);
    int r = renameat2(AT_FDCWD, from, AT_FDCWD, to, RENAME_NOREPLACE);
    rename_unprotected = r != 0 && (errno == EINVAL || errno == ENOSYS) &&
                         !(strncmp(to, from, n) == 0 && to[n] == '/');
    return r;
}

#define UNPROTECTED_NOTICE N_("This drive cannot rename without overwrite protection: nothing was changed.")
#define MOVE_UNPROTECTED_NOTICE N_("This drive cannot move within itself without overwrite protection: nothing was moved.")

/* from copied whole to to (not there): written under a hidden name in to's
 * folder, then renamed. On a drive without the no-replace rename it is
 * written under its own name instead, created exclusively as the hidden one
 * is (rclone's VFS keeps O_EXCL and mkdir, and uploads a file once it is
 * closed, whole), so a name created meanwhile is still never replaced.
 * 0, or -1 (errno; ECANCELED: stopped) with nothing of it left. A device or
 * a socket is not copied (-1, ENOTSUP). */
static int copy_item(const char *from, const char *to)
{
    char dir[PATH_MAX];
    struct stat st;
    if (lstat(from, &st) < 0) {
        return -1;
    }
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode)) {
        errno = ENOTSUP;
        return -1;
    }
    base_path_parent(to, dir, sizeof dir);
    int in_place = no_rename2(dir);
    if (in_place) {
        snprintf(copying.temp, sizeof copying.temp, "%s", to);
    } else do {
        if (snprintf(copying.temp, sizeof copying.temp, "%s/" COPY_TEMP "%d-%u", strcmp(dir, "/") == 0 ? "" : dir,
                     (int)getpid(), copy_serial++) >= (int)sizeof copying.temp) {
            copying.temp[0] = '\0';
            errno = ENAMETOOLONG;
            return -1;
        }
    } while (lstat(copying.temp, &st) == 0);
    snprintf(copying.name, sizeof copying.name, "%s", base_name(to));
    copying.done = 0;
    usage = (struct tree_usage){ 0 };
    nftw(from, count_one, 16, FTW_PHYS);
    copying.total = usage.bytes;
    int r = copy_tree(from, copying.temp); /* failed: nothing of it is there */
    if (r == 0 && copying.stop != COPY_GOING) {
        base_remove_tree(copying.temp); /* stopped after its last chunk: whole, and ours */
        errno = ECANCELED;
        r = -1;
    } else if (r == 0 && !in_place && rename_new(copying.temp, to) < 0) {
        int saved = errno;
        base_remove_tree(copying.temp);
        errno = saved;
        r = -1;
    }
    copying.temp[0] = '\0';
    vfs_invalidate_all();
    return r;
}

/* from moved to to, copied and removed across filesystems; never over
 * something that is there. 0, or -1. Within a drive without the no-replace
 * rename it is refused (rename_unprotected), not made a copy and a removal:
 * on a cloud drive that would download and upload all of it again. */
static int move_path(const char *from, const char *to)
{
    struct stat st;
    if (lstat(to, &st) == 0) {
        errno = EEXIST;
        return -1;
    }
    if (rename_new(from, to) == 0) {
        vfs_invalidate_all();
        return 0;
    }
    if (errno != EXDEV) {
        return -1;
    }
    if (copy_item(from, to) < 0) {
        return -1;
    }
    int r = base_remove_tree(from);
    vfs_invalidate_all();
    return r;
}

/* dir/NAME, or dir/NAME (2).EXT... if it is taken; -1 if none fits. */
static int free_name(const char *dir, const char *name, char *out, size_t size)
{
    struct stat st;
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name) {
        dot = name + strlen(name);
    }
    if (base_path_join(out, size, dir, name) < 0) {
        return -1;
    }
    for (int i = 2; lstat(out, &st) == 0; i++) {
        if (i == 1000 || snprintf(out, size, "%s/%.*s (%d)%s", strcmp(dir, "/") == 0 ? "" : dir,
                                  (int)(dot - name), name, i, dot) >= (int)size) {
            return -1;
        }
    }
    return 0;
}

/*
 * The Trash, as the FreeDesktop.org Trash specification 1.0 has it: the home
 * trash ~/.local/share/Trash (XDG_DATA_HOME's), and on a drive in ~/Drives,
 * $topdir/.Trash/1000 (where $topdir/.Trash is a sticky folder, not a link)
 * or else $topdir/.Trash-1000. Each holds files/NAME and info/NAME.trashinfo
 * (Path, URL-escaped, absolute in the home trash and relative to $topdir in
 * a drive's; DeletionDate, local time). All of it the user's (fsuid 1000).
 */
/* A trash directory and its files and info, made (0700) if they are not
 * there; on the same filesystem as dev (if dev). 0, or -1. */
static int trash_ready(const char *root, dev_t dev)
{
    char sub[PATH_MAX];
    struct stat st;
    if (base_mkdir_p(root, 0700) < 0 || lstat(root, &st) < 0 || !S_ISDIR(st.st_mode) || (dev && st.st_dev != dev)) {
        return -1;
    }
    for (int i = 0; i < 2; i++) {
        if (base_path_join(sub, sizeof sub, root, i ? "info" : "files") < 0 || (mkdir(sub, 0700) < 0 && errno != EEXIST) ||
            lstat(sub, &st) < 0 || !S_ISDIR(st.st_mode)) {
            return -1;
        }
    }
    return 0;
}

/* path into the Trash: its .trashinfo first (O_EXCL: the name is taken
 * there), then the file. The trashed file's and the info's paths are put in
 * to and info. 0, or -1 (nothing changed). As the user. */
static int trash_one(const char *path, char *to, char *info, size_t size)
{
    char root[PATH_MAX], top[PATH_MAX] = "", drives[PATH_MAX], escaped[PATH_MAX * 3], name[256], date[32];
    struct stat st, hs;
    if (lstat(path, &st) < 0 || snprintf(root, sizeof root, "%s/.local/share/Trash", home) >= (int)sizeof root ||
        trash_ready(root, 0) < 0 || stat(root, &hs) < 0) {
        return -1;
    }
    if (base_path_has_prefix(root, path)) {
        errno = EINVAL; /* the Trash itself, or what holds it */
        return -1;
    }
    if (st.st_dev != hs.st_dev && base_path_join(drives, sizeof drives, home, "Drives") == 0) {
        /* A drive's own trash where it can be; else the home trash, copied. */
        char up[PATH_MAX], shared[PATH_MAX];
        struct stat ust;
        snprintf(top, sizeof top, "%s", path);
        while (strcmp(top, "/") != 0) {
            base_path_parent(top, up, sizeof up);
            if (stat(up, &ust) < 0 || ust.st_dev != st.st_dev) break;
            snprintf(top, sizeof top, "%s", up);
        }
        int ok = base_path_has_prefix(top, drives) && strcmp(top, path) != 0 &&
                 ((base_path_join(shared, sizeof shared, top, ".Trash") == 0 && lstat(shared, &ust) == 0 &&
                   S_ISDIR(ust.st_mode) && (ust.st_mode & S_ISVTX) &&
                   snprintf(root, sizeof root, "%s/%d", shared, USER) < (int)sizeof root &&
                   trash_ready(root, st.st_dev) == 0) ||
                  (snprintf(root, sizeof root, "%s/.Trash-%d", top, USER) < (int)sizeof root &&
                   trash_ready(root, st.st_dev) == 0));
        if (!ok) {
            top[0] = '\0';
            snprintf(root, sizeof root, "%s/.local/share/Trash", home);
        }
    }
    if (base_percent_path_encode(top[0] ? path + strlen(top) + 1 : path, escaped, sizeof escaped) < 0) {
        errno = ENAMETOOLONG;
        return -1;
    }
    time_t now = time(NULL);
    strftime(date, sizeof date, "%Y-%m-%dT%H:%M:%S", localtime(&now));
    const char *base = base_name(path), *dot = strrchr(base, '.');
    if (!dot || dot == base) dot = base + strlen(base);
    for (int i = 1; i < 1000; i++) {
        struct stat taken;
        int nn = i == 1 ? snprintf(name, sizeof name, "%s", base)
                        : snprintf(name, sizeof name, "%.*s.%d%s", (int)(dot - base), base, i, dot);
        if (nn >= (int)sizeof name ||
            snprintf(info, size, "%s/info/%s.trashinfo", root, name) >= (int)size ||
            snprintf(to, size, "%s/files/%s", root, name) >= (int)size) {
            return -1;
        }
        int fd = open(info, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0 && errno == EEXIST) continue;
        if (fd < 0) return -1;
        if (lstat(to, &taken) == 0) { close(fd); unlink(info); continue; }
        FILE *f = fdopen(fd, "w");
        int ok = f && fprintf(f, "[Trash Info]\nPath=%s\nDeletionDate=%s\n", escaped, date) > 0;
        if (f ? fclose(f) != 0 : close(fd) != 0) ok = 0;
        if (!ok || move_path(path, to) < 0) {
            int saved = errno;
            unlink(info);
            errno = saved;
            return -1;
        }
        return 0;
    }
    return -1;
}

/* The trash directories there are: the home trash, and the drives'. */
static int trash_roots(char roots[][PATH_MAX], int max)
{
    int n = 0;
    char drives[PATH_MAX];
    struct stat st;
    if (snprintf(roots[n], PATH_MAX, "%s/.local/share/Trash", home) < PATH_MAX && stat(roots[n], &st) == 0) {
        n++;
    }
    DIR *d = base_path_join(drives, sizeof drives, home, "Drives") == 0 ? opendir(drives) : NULL;
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL && n + 2 <= max) {
        if (e->d_name[0] == '.') continue;
        if (snprintf(roots[n], PATH_MAX, "%s/%s/.Trash/%d", drives, e->d_name, USER) < PATH_MAX &&
            stat(roots[n], &st) == 0 && S_ISDIR(st.st_mode)) {
            n++;
        }
        if (snprintf(roots[n], PATH_MAX, "%s/%s/.Trash-%d", drives, e->d_name, USER) < PATH_MAX &&
            stat(roots[n], &st) == 0 && S_ISDIR(st.st_mode)) {
            n++;
        }
    }
    if (d) {
        closedir(d);
    }
    return n;
}

/* A .trashinfo: where the file was (absolute) and when it was trashed. */
static int trash_info(const char *root, const char *info, char *origin, size_t size, time_t *deleted)
{
    char line[PATH_MAX * 3 + 16], path[PATH_MAX] = "";
    int head = 0;
    *deleted = 0;
    FILE *in = fopen(info, "re");
    if (!in) {
        return -1;
    }
    while (fgets(line, sizeof line, in)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strcmp(line, "[Trash Info]") == 0) {
            head = 1;
        } else if (head && strncmp(line, "Path=", 5) == 0) {
            if (base_percent_path_decode(line + 5, path, sizeof path) < 0) path[0] = '\0';
        } else if (head && strncmp(line, "DeletionDate=", 13) == 0) {
            struct tm tm = { 0 };
            if (sscanf(line + 13, "%d-%d-%dT%d:%d:%d", &tm.tm_year, &tm.tm_mon, &tm.tm_mday, &tm.tm_hour,
                       &tm.tm_min, &tm.tm_sec) == 6) {
                tm.tm_year -= 1900;
                tm.tm_mon -= 1;
                tm.tm_isdst = -1;
                *deleted = mktime(&tm);
            }
        } else if (line[0] == '[') {
            head = 0;
        }
    }
    fclose(in);
    if (!path[0]) {
        return -1;
    }
    if (path[0] == '/') {
        snprintf(origin, size, "%s", path);
    } else {
        /* Relative: from the folder the trash directory is in ($topdir; the
         * home trash: XDG_DATA_HOME). */
        char top[PATH_MAX], up[PATH_MAX];
        base_path_parent(root, top, sizeof top);
        if (strcmp(base_name(top), ".Trash") == 0) { /* $topdir/.Trash/1000 */
            base_path_parent(top, up, sizeof up);
            snprintf(top, sizeof top, "%s", up);
        }
        if (base_path_join(origin, size, top, path) < 0) {
            return -1;
        }
    }
    return 0;
}

/* Where the trashed file of a .trashinfo is: root/files/NAME, root/info/NAME.trashinfo. */
static int trash_paths(const char *root, const char *name, char *file, char *info, size_t size)
{
    return snprintf(file, size, "%s/files/%s", root, name) < (int)size &&
           snprintf(info, size, "%s/info/%s.trashinfo", root, name) < (int)size ? 0 : -1;
}

static const char *shown_name(const struct file *f)
{
    return f->origin ? base_name(f->origin) : f->name;
}

static const char *file_ext(const struct file *f)
{
    if (f->dir) return "";
    const char *base = shown_name(f);
    const char *dot = strrchr(base, '.');
    return (dot && dot != base && dot[1]) ? dot + 1 : "";
}

/* Where item i is: in its folder, in the Trash's files, or at its found path. */
static int item_path(const struct pane *p, int i, char *out, size_t size)
{
    const struct file *f = &p->list[i];
    if (f->troot) {
        return snprintf(out, size, "%s/files/%s", f->troot, f->name) < (int)size ? 0 : -1;
    }
    if (is_search(p) && f->origin) {
        return snprintf(out, size, "%s", f->origin) < (int)size ? 0 : -1;
    }
    return base_path_join(out, size, p->cwd, f->name);
}

static int dir_items(const struct pane *p, struct file *f, int idx)
{
    if (!f->dir) return 0;
    if (cloud_at(p->cwd)) return -1; /* A painted row must not list its remote children. */
    if (f->items >= 0) return f->items;
    char path[PATH_MAX];
    int count = 0;
    if (item_path(p, idx, path, sizeof path) == 0) {
        as_user(1);
        DIR *d = opendir(path);
        struct dirent *e;
        while (count < 99999 && (e = next_dir_entry(d))) {
            if (!hidden && e->d_name[0] == '.') continue;
            count++;
        }
        if (d) closedir(d);
        as_user(0);
    }
    f->items = count;
    return count;
}

static void format_dir_items(int cnt, char *out, size_t size)
{
    if (cnt >= 0) {
        snprintf(out, size, P_("%d item", "%d items", cnt), cnt);
    } else {
        snprintf(out, size, "%s", _("Folder"));
    }
}

static void item_size(const struct pane *p, struct file *f, int i, char *out, size_t size)
{
    if (f->dir) format_dir_items(dir_items(p, f, i), out, size);
    else text_human_size(f->size, out, size);
}

/* The type of item i (open_type, as the user sees it), looked up once. */
static const char *item_type(struct pane *p, int i)
{
    struct file *f = &p->list[i];
    if (!f->type[0]) {
        char path[PATH_MAX];
        int ok = 1;
        if (f->dir) {
            snprintf(f->type, sizeof f->type, "inode/directory");
        } else {
            as_user(1);
            ok = item_path(p, i, path, sizeof path) == 0 && open_type(path, f->type, sizeof f->type) == 0;
            as_user(0);
        }
        if (!ok || !f->type[0]) {
            snprintf(f->type, sizeof f->type, "application/octet-stream");
        }
    }
    return f->type;
}

static void free_entry(struct file *f)
{
    free(f->troot);
    free(f->origin);
    f->troot = f->origin = NULL;
}

static void clear_entries(struct pane *p)
{
    while (p->nlist > 0) free_entry(&p->list[--p->nlist]);
}

static struct file *new_entry(struct pane *p)
{
    if (p->nlist == p->cap) {
        int cap = p->cap ? p->cap * 2 : 256;
        struct file *l = p->cap >= MAX_FILES ? NULL : realloc(p->list, (size_t)cap * sizeof *l);
        if (!l) {
            return NULL;
        }
        p->list = l;
        p->cap = cap;
    }
    struct file *f = &p->list[p->nlist++];
    memset(f, 0, sizeof *f);
    return f;
}

static int shown(const char *name, const char *filter)
{
    return (hidden || name[0] != '.') && (!filter[0] || strcasestr(name, filter));
}

static void stat_entry(struct file *f, const char *path)
{
    struct stat st = { 0 }, lst = { 0 };
    if (lstat(path, &lst) == 0) {
        f->link = S_ISLNK(lst.st_mode);
        if (!f->link || stat(path, &st) < 0) {
            st = lst;
        }
    } else {
        f->link = 0;
    }
    f->dir = S_ISDIR(st.st_mode);
    f->exec = S_ISREG(st.st_mode) && (st.st_mode & 0111);
    f->items = -1;
    f->mode = f->link ? lst.st_mode : st.st_mode;
    f->uid = st.st_uid;
    f->gid = st.st_gid;
    f->size = st.st_size;
    f->blocks = st.st_blocks;
    f->mtime = st.st_mtime;
}

static void load_folder(struct pane *p)
{
    p->vfs_valid = 0;
    p->nhidden = 0;
    as_user(1);
    DIR *d = opendir(p->cwd);
    if (!d) {
        as_user(0);
        report(1, _("Cannot read %s."), p->cwd);
        return;
    }
    struct dirent *e;
    struct file *f;
    while ((e = next_dir_entry(d))) {
        char path[PATH_MAX];
        if (!hidden && e->d_name[0] == '.') {
            p->nhidden++;
            continue;
        }
        if (!shown(e->d_name, p->filter) ||
            base_path_join(path, sizeof path, p->cwd, e->d_name) < 0 || strlen(e->d_name) >= sizeof f->name ||
            (f = new_entry(p)) == NULL) {
            continue;
        }
        snprintf(f->name, sizeof f->name, "%s", e->d_name);
        stat_entry(f, path);
    }
    closedir(d);
    as_user(0);
}

static struct pane *search_pane;
static int search_glob;

static int search_visit(const char *path, const struct stat *st, int flag, struct FTW *ftw)
{
    (void)st;
    (void)flag;
    if (ftw->level == 0) return 0;
    const char *base = path + ftw->base;
    if (!hidden && base[0] == '.') {
        return flag == FTW_D ? FTW_SKIP_SUBTREE : 0;
    }
    if (search_pane->nlist >= 5000) return 1;
    int match = search_glob ? fnmatch(search_pane->search_query, base, FNM_CASEFOLD) == 0 :
                              strcasestr(base, search_pane->search_query) != NULL;
    if (!match || !shown(base, search_pane->filter) || strlen(base) >= 256) {
        return 0;
    }
    struct file *f = new_entry(search_pane);
    if (!f) return 1;
    snprintf(f->name, sizeof f->name, "%s", base);
    stat_entry(f, path);
    f->origin = strdup(path);
    if (!f->origin) {
        free_entry(f);
        search_pane->nlist--;
    }
    return 0;
}

/* trash://: what every trash directory's info lists. */
static void load_trash(struct pane *p)
{
    char roots[16][PATH_MAX];
    as_user(1);
    int n = trash_roots(roots, 16);
    for (int r = 0; r < n; r++) {
        char infos[PATH_MAX];
        DIR *d = base_path_join(infos, sizeof infos, roots[r], "info") == 0 ? opendir(infos) : NULL;
        struct dirent *e;
        while (d && (e = readdir(d)) != NULL) {
            char name[256], file[PATH_MAX], info[PATH_MAX], origin[PATH_MAX];
            size_t len = strlen(e->d_name);
            time_t deleted;
            struct stat st;
            struct file *f;
            if (len <= 10 || len - 10 >= sizeof name || strcmp(e->d_name + len - 10, ".trashinfo") != 0) {
                continue;
            }
            snprintf(name, sizeof name, "%.*s", (int)(len - 10), e->d_name);
            if (trash_paths(roots[r], name, file, info, sizeof file) < 0 || lstat(file, &st) < 0 ||
                trash_info(roots[r], info, origin, sizeof origin, &deleted) < 0 ||
                !shown(base_name(origin), p->filter) || (f = new_entry(p)) == NULL) {
                continue;
            }
            snprintf(f->name, sizeof f->name, "%s", name);
            stat_entry(f, file);
            f->troot = strdup(roots[r]);
            f->origin = strdup(origin);
            f->deleted = deleted;
            if (!f->troot || !f->origin) {
                free_entry(f);
                p->nlist--;
            }
        }
        if (d) {
            closedir(d);
        }
    }
    as_user(0);
}

/* The sort of a pane where it is: the Trash's columns are the deletion
 * date and the original location in place of the date and the type. */
static int sort_key(const struct pane *p)
{
    if (is_trash(p)) {
        return p->sort == SORT_MTIME ? SORT_DELETED : p->sort == SORT_TYPE ? SORT_ORIGIN : p->sort;
    }
    if (is_search(p) && p->sort == SORT_TYPE) {
        return SORT_ORIGIN;
    }
    return p->sort == SORT_DELETED ? SORT_MTIME : p->sort == SORT_ORIGIN ? SORT_TYPE : p->sort;
}

static int sort_by, sort_desc;

/* Folders first unless mingle_dirs is on, then the sort's key, then the name. */
static int compare(const void *a, const void *b)
{
    const struct file *x = a, *y = b;
    if (!mingle_dirs && x->dir != y->dir) {
        return y->dir - x->dir;
    }
    int c = 0;
    if (sort_by == SORT_SIZE) {
        c = (x->size > y->size) - (x->size < y->size);
    } else if (sort_by == SORT_MTIME) {
        c = (x->mtime > y->mtime) - (x->mtime < y->mtime);
    } else if (sort_by == SORT_DELETED) {
        c = (x->deleted > y->deleted) - (x->deleted < y->deleted);
    } else if (sort_by == SORT_TYPE) {
        c = strcmp(x->type, y->type);
    } else if (sort_by == SORT_ORIGIN) {
        c = natural_cmp(x->origin ? x->origin : "", y->origin ? y->origin : "", sort_case);
    } else if (sort_by == SORT_EXT) {
        c = natural_cmp(file_ext(x), file_ext(y), sort_case);
    } else if (sort_by == SORT_PERM) {
        char pa[16], pb[16];
        mode_string(x->mode, pa);
        mode_string(y->mode, pb);
        c = strcmp(pa, pb);
    } else if (sort_by == SORT_OWNER) {
        char oa[64], ob[64];
        owner_string(x, oa, sizeof oa);
        owner_string(y, ob, sizeof ob);
        c = strcmp(oa, ob);
    }
    if (!c) c = natural_cmp(shown_name(x), shown_name(y), sort_case);
    if (!c) c = strcmp(x->name, y->name);
    return sort_desc ? -c : c;
}

/* p sorted, keep (a name) selected if it is there. */
static void sort_pane(struct pane *p, const char *keep)
{
    char name[256];
    snprintf(name, sizeof name, "%s", keep ? keep : "");
    sort_by = sort_key(p);
    sort_desc = p->desc;
    for (int i = 0; sort_by == SORT_TYPE && i < p->nlist; i++) {
        item_type(p, i);
    }
    qsort(p->list, (size_t)p->nlist, sizeof *p->list, compare);
    list_epoch++;
    p->sel = 0;
    for (int i = 0; name[0] && i < p->nlist; i++) {
        if (strcmp(p->list[i].name, name) == 0) {
            p->sel = i;
        }
    }
}

/* p's folder (or Trash, or Search) as the user sees it, the filter applied;
 * keep (a name) selected if it is there. */
static void load_pane(struct pane *p, const char *keep)
{
    char name[256];
    snprintf(name, sizeof name, "%s", keep ? keep : "");
    p->vfs_valid = 0;
    if (!is_trash(p) && !is_search(p) && cloud_at(p->cwd)) {
        cloud_begin(p, CLOUD_READ);
        return;
    }
    if (drag.mode != DRAG_NONE && p == &tabs[cur_tab].pane[drag.pane]) drag_stop();
    clear_entries(p);
    p->nhidden = p->sel = 0;
    mark_reset(p);
    if (is_trash(p)) {
        load_trash(p);
    } else if (is_search(p)) {
        if (p->search_root[0] && p->search_query[0]) {
            search_pane = p;
            search_glob = strpbrk(p->search_query, "*?[") != NULL;
            as_user(1);
            nftw(p->search_root, search_visit, 16, FTW_PHYS | FTW_ACTIONRETVAL);
            as_user(0);
        }
    } else {
        load_folder(p);
    }
    sort_pane(p, name);
}

static void load_dir(const char *keep)
{
    load_pane(P, keep);
    if (!keep || !keep[0]) P->top = 0;
    P->follow_sel = keep && keep[0];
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

struct cloud_launch { char *const *argv, *const *env; uid_t uid; gid_t gid; };

static int cloud_entry(void *arg)
{
    const struct cloud_launch *c = arg;
    if (geteuid() == 0 && (unshare(CLONE_NEWNET) < 0 || base_sandbox_drop(c->uid, c->gid, 0) < 0)) return 127;
    execve(c->argv[0], c->argv, c->env);
    return 127;
}

static int cloud_begin(struct pane *p, int stage)
{
    unsigned pass = cloud_reloading && stage == CLOUD_READ ? cloud_passes : 0;
    if (cloud_job.child.pid) {
        /* The folder's read goes on, unless it began before this pass's operation. */
        if (!strcmp(cloud_job.path, p->cwd) && stage == CLOUD_READ && (!pass || cloud_job.pass == pass)) return 0;
        cloud_cancel();
    }
    struct passwd *pw = getpwuid(USER);
    if (!pw) return -1;
    int fd = memfd_create("files-cloud", MFD_CLOEXEC);
    if (fd < 0) { report(1, _("Cannot start the cloud drive operation.")); return -1; }
    char env_home[PATH_MAX + 8], env_user[128];
    snprintf(env_home, sizeof env_home, "HOME=%s", pw->pw_dir);
    snprintf(env_user, sizeof env_user, "USER=%.120s", pw->pw_name);
    char *const env[] = { env_home, env_user, "PATH=/usr/bin", "LANG=C.UTF-8", NULL };
    char *const read_args[] = { CLOUD_LIST, p->cwd, NULL };
    char *const control_args[] = { CLOUD_CLIENT, stage == CLOUD_REFRESH ? "--refresh" : "--unmount", p->cwd, NULL };
    struct cloud_launch launch = { stage == CLOUD_READ ? read_args : control_args, env, pw->pw_uid, pw->pw_gid };
    struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 40000 };
    sigset_t none;
    sigemptyset(&none);
    if (base_child_start(&cloud_job.child, &(struct base_child_spec){
        .entry = cloud_entry, .entry_arg = &launch, .mask = &none,
        .map = &(struct base_fd_map){ fd, STDOUT_FILENO }, .nmaps = 1,
        .sandbox = &(struct base_child_sandbox){ .flags = BASE_SANDBOX_NNP },
        .flags = BASE_CHILD_SESSION | BASE_CHILD_CLOSE_FDS | BASE_CHILD_DEFAULT_NULL,
        .deadline = &deadline, .grace_ms = 20,
    }) < 0) {
        cloud_job.child.pid = 0;
        close(fd);
        report(1, _("Cannot start the cloud drive operation."));
        return -1;
    }
    cloud_job.fd = fd;
    cloud_job.stage = stage;
    cloud_job.top = p->top;
    cloud_job.hidden = hidden;
    cloud_job.pass = pass;
    snprintf(cloud_job.path, sizeof cloud_job.path, "%s", p->cwd);
    snprintf(cloud_job.keep, sizeof cloud_job.keep, "%s", selected_name(p));
    if (!pass) {
        report(0, "%s", stage == CLOUD_REFRESH ? _("Refreshing cloud drive...") :
               stage == CLOUD_READ ? _("Reading cloud drive...") : _("Unmounting cloud drive..."));
    }
    return 0;
}

static void cloud_tick(void)
{
    if (!cloud_job.child.pid) return;
    int done = base_child_step(&cloud_job.child, NULL, 0);
    if (!done) return;
    int status = cloud_job.child.status, error = done < 0 ? errno : 0;
    if (error == ETIMEDOUT) {
        cloud_cancel();
        report(1, _("Cloud drive timed out; the previous list is kept."));
        cloud_dirty = 1;
        return;
    }
    struct pane *p = NULL;
    for (int t = 0; t < ntabs && !p; t++)
        for (int k = 0; k <= tabs[t].split && !p; k++)
            if (!strcmp(tabs[t].pane[k].cwd, cloud_job.path)) p = &tabs[t].pane[k];
    if (!p && cloud_job.stage != CLOUD_UNMOUNT) { cloud_cancel(); return; }
    int stage = cloud_job.stage, fd = cloud_job.fd;
    char keep[256];
    snprintf(keep, sizeof keep, "%s", cloud_job.keep);
    int top = cloud_job.top, was_hidden = cloud_job.hidden, quiet = cloud_job.pass != 0;
    base_child_close(&cloud_job.child);
    cloud_job.child.pid = 0;
    int ok = !error && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (stage == CLOUD_READ && ok && hidden == was_hidden) {
        struct stat st;
        ok = fstat(fd, &st) == 0 && st.st_size >= 0 && st.st_size % sizeof(struct cloud_entry) == 0 &&
             (uint64_t)st.st_size / sizeof(struct cloud_entry) <= CLOUD_LIST_MAX;
        struct pane next = { 0 };
        if (ok && lseek(fd, 0, SEEK_SET) < 0) ok = 0;
        struct cloud_entry row;
        while (ok && read(fd, &row, sizeof row) == sizeof row) {
            if (row.magic != CLOUD_LIST_MAGIC || !memchr(row.name, 0, sizeof row.name) ||
                !memchr(row.type, 0, sizeof row.type) || !row.name[0] ||
                strchr(row.name, '/') || !strcmp(row.name, ".") || !strcmp(row.name, "..")) { ok = 0; break; }
            if (!hidden && row.name[0] == '.') { next.nhidden++; continue; }
            if (!shown(row.name, p->filter)) continue;
            struct file *f = new_entry(&next);
            if (!f) { ok = 0; break; }
            snprintf(f->name, sizeof f->name, "%s", row.name);
            snprintf(f->type, sizeof f->type, "%s", row.type);
            f->mode = row.mode; f->dir = row.dir; f->link = row.link;
            f->uid = row.uid; f->gid = row.gid; f->size = row.size; f->blocks = row.blocks;
            f->mtime = (time_t)row.mtime; f->items = -1;
            f->exec = S_ISREG(f->mode) && (f->mode & 0111);
        }
        if (ok) {
            if (drag.mode != DRAG_NONE && p == &tabs[cur_tab].pane[drag.pane]) drag_stop();
            clear_entries(p);
            free(p->list);
            p->list = next.list; p->cap = next.cap; p->nlist = next.nlist; p->nhidden = next.nhidden;
            mark_reset(p);
            sort_pane(p, keep);
            p->top = top;
            if (!quiet) report(0, _("Cloud drive list updated."));
            cloud_dirty = 1;
        } else {
            clear_entries(&next);
            free(next.list);
        }
    } else if (stage == CLOUD_REFRESH && ok) {
        close(fd);
        cloud_begin(p, CLOUD_READ);
        cloud_dirty = 1;
        return;
    } else if (stage == CLOUD_UNMOUNT && ok) {
        cloud_discover();
        report(0, _("Cloud drive unmounted."));
        cloud_dirty = 1;
    }
    close(fd);
    memset(&cloud_job, 0, sizeof cloud_job);
    if (!ok) {
        report(1, _("Cloud drive operation failed; the previous list is kept. See Settings > Cloud drives."));
        cloud_dirty = 1;
    }
}

/* Every pane of every tab read again, each keeping its selected item. A
 * cloud folder's read keeps quiet unless it fails: what was done is told on
 * the line (Copied..., Moved...), not "Cloud drive list updated.". */
static void reload_all(void)
{
    vfs_invalidate_all();
    cloud_discover();
    if (++cloud_passes == 0) cloud_passes = 1;
    cloud_reloading = 1;
    for (int t = 0; t < ntabs; t++) {
        for (int k = 0; k <= tabs[t].split; k++) {
            struct pane *p = &tabs[t].pane[k];
            load_pane(p, selected_name(p));
        }
    }
    cloud_reloading = 0;
}

static void refresh_pane(void)
{
    cloud_discover();
    /* A cloud folder asks its service to refresh the remote; any other folder
     * reads again as F5 always has, every pane of every tab. */
    if (cloud_at(P->cwd)) cloud_begin(P, CLOUD_REFRESH);
    else reload_all();
}

static void visit_free(struct place_visit *v)
{
    free(v->path);
    free(v->keep);
    v->path = v->keep = NULL;
}

static void visit_push(struct place_visit *stack, int *n, const char *path, const char *keep)
{
    if (*n == MAX_HISTORY) {
        visit_free(&stack[0]);
        memmove(stack, stack + 1, (MAX_HISTORY - 1) * sizeof *stack);
        (*n)--;
    }
    stack[*n].path = strdup(path);
    stack[*n].keep = strdup(keep);
    if (stack[*n].path && stack[*n].keep) {
        (*n)++;
    } else {
        visit_free(&stack[*n]);
    }
}

/* p shows dir (a folder, or TRASH_URL), keep selected; the place it leaves
 * goes into its history (record). 0, or -1 if the user cannot open it. */
static int go_pane(struct pane *p, const char *dir, const char *keep, int record)
{
    char real[PATH_MAX];
    if (strcmp(dir, TRASH_URL) == 0 || strcmp(dir, SEARCH_URL) == 0) {
        snprintf(real, sizeof real, "%s", dir);
    } else if (cloud_at(dir)) {
        /* The user worker validates/reads the FUSE directory, never the UI. */
        if (strlen(dir) >= sizeof real || strstr(dir, "/../") || strstr(dir, "/./") ||
            !strcmp(base_name(dir), "..") || !strcmp(base_name(dir), ".")) return -1;
        snprintf(real, sizeof real, "%s", dir);
    } else {
        as_user(1);
        DIR *d = realpath(dir, real) ? opendir(real) : NULL;
        int saved = errno;
        if (d) {
            closedir(d);
        }
        as_user(0);
        if (!d) {
            /* TRANSLATORS: first %s is a folder path, second %s is the system error. */
            report(1, _("Cannot open %s: %s."), dir, strerror(saved));
            return -1;
        }
    }
    if (record && p->cwd[0] && (strcmp(real, p->cwd) != 0 || strcmp(real, SEARCH_URL) == 0)) {
        visit_push(p->back, &p->nback, p->cwd, selected_name(p));
        while (p->nfwd > 0) {
            visit_free(&p->fwd[--p->nfwd]);
        }
    }
    if (cloud_job.child.pid && strcmp(cloud_job.path, real)) cloud_cancel();
    if (strcmp(p->cwd, real) && cloud_at(real)) {
        clear_entries(p);
        p->sel = p->nhidden = 0;
        list_epoch++;
        mark_reset(p);
    }
    snprintf(p->cwd, sizeof p->cwd, "%s", real);
    p->filter[0] = '\0';
    msg_sticky = 0;
    load_pane(p, keep);
    p->top = 0;
    p->follow_sel = keep && keep[0];
    return 0;
}

static int go(const char *dir, const char *keep)
{
    return go_pane(P, dir, keep, 1);
}

/* Back (Alt+Left) or forward (Alt+Right) in the pane's history. */
static void history(int forward)
{
    struct place_visit *from = forward ? P->fwd : P->back, *to = forward ? P->back : P->fwd;
    int *nfrom = forward ? &P->nfwd : &P->nback, *nto = forward ? &P->nback : &P->nfwd;
    if (*nfrom == 0) {
        report(0, forward ? _("Nothing to go forward to.") : _("Nothing to go back to."));
        return;
    }
    struct place_visit v = from[--*nfrom];
    char here[PATH_MAX], keep[256];
    snprintf(here, sizeof here, "%s", P->cwd);
    snprintf(keep, sizeof keep, "%s", selected_name(P));
    if (go_pane(P, v.path, v.keep, 0) == 0) {
        visit_push(to, nto, here, keep);
    }
    visit_free(&v);
}

/* Up (Alt+Up, Backspace): the folder above, as far as /. */
static void go_up(void)
{
    char up[PATH_MAX], keep[256];
    if (is_search(P) && P->search_root[0]) {
        go(P->search_root, NULL);
        return;
    }
    if (is_trash(P)) {
        /* TRANSLATORS: Alt+Left is the key; keep it. */
        report(0, _("The Trash is a place of its own: Alt+Left goes back."));
        return;
    }
    if (strcmp(P->cwd, "/") == 0) {
        return;
    }
    snprintf(keep, sizeof keep, "%.255s", base_name(P->cwd));
    base_path_parent(P->cwd, up, sizeof up);
    go(up, keep);
}

static void pane_free(struct pane *p)
{
    clear_entries(p);
    free(p->list);
    for (int i = 0; i < p->nback; i++) visit_free(&p->back[i]);
    for (int i = 0; i < p->nfwd; i++) visit_free(&p->fwd[i]);
    memset(p, 0, sizeof *p);
}

/* A new pane like p: its place, view, sort and zoom; its own history. */
static void pane_like(struct pane *to, const struct pane *p)
{
    memset(to, 0, sizeof *to);
    to->view = p->view;
    to->sort = p->sort;
    to->desc = p->desc;
    snprintf(to->search_root, sizeof to->search_root, "%s", p->search_root);
    snprintf(to->search_query, sizeof to->search_query, "%s", p->search_query);
    memcpy(to->zoom, p->zoom, sizeof to->zoom);
    if (go_pane(to, p->cwd, selected_name(p), 0) < 0) {
        snprintf(to->cwd, sizeof to->cwd, "%s", p->cwd);
    }
    to->sel = p->sel < to->nlist ? p->sel : 0;
    to->top = p->top;
    to->follow_sel = 1;
}

static void set_active(void)
{
    P = &tabs[cur_tab].pane[tabs[cur_tab].active];
}

/* Ctrl+T: a tab showing the active pane's place (as Dolphin's). */
static void new_tab(void)
{
    if (ntabs == MAX_TABS) {
        report(1, P_("There is %d tab already.", "There are %d tabs already.", MAX_TABS), MAX_TABS);
        return;
    }
    struct tab *t = &tabs[ntabs];
    memset(t, 0, sizeof *t);
    pane_like(&t->pane[0], P);
    cur_tab = ntabs++;
    set_active();
    /* TRANSLATORS: first %d is the current tab number, second %d is the total number of tabs. */
    report(0, _("Tab %d of %d."), cur_tab + 1, ntabs);
}

static void close_tab(int which)
{
    if (ntabs == 1) {
        report(0, _("This is the only tab."));
        return;
    }
    pane_free(&tabs[which].pane[0]);
    pane_free(&tabs[which].pane[1]);
    memmove(&tabs[which], &tabs[which + 1], (size_t)(ntabs - which - 1) * sizeof *tabs);
    memset(&tabs[--ntabs], 0, sizeof *tabs);
    if (cur_tab > which || cur_tab >= ntabs) {
        cur_tab = cur_tab > 0 ? cur_tab - 1 : 0;
    }
    set_active();
    /* TRANSLATORS: first %d is the current tab number, second %d is the total number of tabs. */
    report(0, _("Tab closed; tab %d of %d."), cur_tab + 1, ntabs);
}

static void switch_tab(int to)
{
    cur_tab = (to + ntabs) % ntabs;
    set_active();
    load_pane(P, selected_name(P));
}

/* F3: a second pane beside the first (at the same place, active), or the
 * active one closed (Dolphin's default). */
static void toggle_split(void)
{
    struct tab *t = &tabs[cur_tab];
    if (!t->split) {
        pane_like(&t->pane[1], &t->pane[0]);
        t->split = 1;
        t->active = 1;
        /* TRANSLATORS: Tab and F3 are keys; keep them. */
        report(0, _("Split: Tab goes from pane to pane, F3 closes the active one."));
    } else {
        struct pane *keep = &t->pane[!t->active];
        pane_free(&t->pane[t->active]);
        if (t->active == 0) {
            t->pane[0] = *keep;
            memset(keep, 0, sizeof *keep);
        }
        t->split = 0;
        t->active = 0;
        report(0, _("One pane."));
    }
    set_active();
}

static int yes(const char *question);
static const char *prompt(const char *question, const char *initial, int select_all);

static int marked(const struct pane *p)
{
    int n = 0;
    for (int i = 0; i < p->nlist; i++) n += p->list[i].marked;
    return n;
}

/* The targets of an operation: the marked items, else the selected one. */
static int targets(const struct pane *p, int *idx, int max)
{
    int n = 0, any = marked(p);
    for (int i = 0; i < p->nlist && n < max; i++) {
        if (p->list[i].marked || (!any && i == p->sel)) {
            idx[n++] = i;
        }
    }
    return n;
}

static void undo_free(struct undo *u)
{
    while (u->n > 0) free(u->items[--u->n]);
    free(u->items);
    *u = (struct undo){ 0 };
}

/* A new record on the undo stack (the oldest goes when it is full). */
static struct undo *undo_begin(int kind)
{
    if (nundo == MAX_UNDO) {
        undo_free(&undos[0]);
        memmove(undos, undos + 1, (MAX_UNDO - 1) * sizeof *undos);
        nundo--;
    }
    struct undo *u = &undos[nundo++];
    *u = (struct undo){ .kind = kind };
    return u;
}

static void undo_add(struct undo *u, const char *from, const char *to, const char *info)
{
    const char *paths[] = { from ? from : "", to ? to : "", info ? info : "" };
    size_t a = strlen(paths[0]) + 1, b = strlen(paths[1]) + 1, c = strlen(paths[2]) + 1;
    struct undo_path **items = realloc(u->items, (size_t)(u->n + 1) * sizeof *items);
    if (!items) return;
    u->items = items;
    struct undo_path *item = malloc(sizeof *item + a + b + c);
    if (!item) return;
    item->from = memcpy(item->paths, paths[0], a);
    item->to = memcpy(item->paths + a, paths[1], b);
    item->info = memcpy(item->paths + a + b, paths[2], c);
    u->items[u->n++] = item;
}

/* The record kept if it has something to undo. */
static void undo_end(struct undo *u)
{
    if (u->n == 0) {
        undo_free(u);
        nundo--;
    }
}

/* Ctrl+Z: the last operation undone (the Trash's items put back, a rename
 * or a move reversed, a new folder removed if it is empty, copies deleted
 * when the user says so), never over something that is there now. */
static void undo_last(void)
{
    static const char *const what[] = {
        N_("moved back from the Trash"), N_("renamed back"),
        N_("removed the new folder"), N_("deleted the copies"),
        N_("moved back"), N_("removed the created file")
    };
    if (nundo == 0) {
        report(0, _("Nothing to undo."));
        return;
    }
    struct undo *u = &undos[nundo - 1];
    char question[128];
    snprintf(question, sizeof question,
             P_("Undo the copy: delete the %d copied item permanently?",
                "Undo the copy: delete the %d copied items permanently?", u->n),
             u->n);
    if (u->kind == UNDO_COPY && !yes(question)) {
        report(0, _("Nothing undone."));
        return;
    }
    int done = 0, failed = 0;
    copy_begin(1); /* moved back across filesystems: copied whole or not at all */
    as_user(1);
    for (int i = u->n - 1; i >= 0 && copying.stop == COPY_GOING; i--) {
        char up[PATH_MAX];
        const struct undo_path *item = u->items[i];
        int ok;
        if (u->kind == UNDO_MKDIR) {
            ok = rmdir(item->to) == 0;
        } else if (u->kind == UNDO_CREATE) {
            struct stat st;
            ok = lstat(item->to, &st) == 0 && (S_ISLNK(st.st_mode) || st.st_size == 0) && unlink(item->to) == 0;
        } else if (u->kind == UNDO_COPY) {
            ok = base_remove_tree(item->to) == 0;
        } else {
            base_path_parent(item->from, up, sizeof up);
            ok = (u->kind != UNDO_TRASH || base_mkdir_p(up, 0755) == 0) && move_path(item->to, item->from) == 0;
            if (ok && u->kind == UNDO_TRASH) {
                unlink(item->info);
            }
        }
        done += ok;
        failed += !ok;
    }
    as_user(0);
    copy_end();
    if (failed) {
        /* TRANSLATORS: %s is the undone action, %d is the count of items undone. */
        report(1, P_("Undone: %s (%d item); some could not be (is something there now?).",
                     "Undone: %s (%d items); some could not be (is something there now?).", done),
               _(what[u->kind]), done);
    } else {
        /* TRANSLATORS: %s is the undone action, %d is the count of items undone. */
        report(0, P_("Undone: %s (%d item).", "Undone: %s (%d items).", done), _(what[u->kind]), done);
    }
    undo_free(u);
    nundo--;
    reload_all();
}

/* paths copied (or moved: cut) into dir, each under a free name; recorded
 * for undo. */
static void transfer(char *const *paths, int n, const char *dir, int cut)
{
    int done = 0, failed = 0, unprotected = 0;
    struct undo *u = undo_begin(cut ? UNDO_MOVE : UNDO_COPY);
    copy_begin(cut);
    as_user(1);
    for (int i = 0; i < n && copying.stop == COPY_GOING; i++) {
        const char *base = base_name(paths[i]);
        char to[PATH_MAX], from_dir[PATH_MAX];
        int ok;
        rename_unprotected = 0;
        base_path_parent(paths[i], from_dir, sizeof from_dir);
        if (base_path_has_prefix(dir, paths[i])) {
            ok = 0; /* into itself */
        } else if (cut && strcmp(from_dir, dir) == 0) {
            ok = 1; /* moved to where it is */
        } else if (free_name(dir, base, to, sizeof to) < 0) {
            ok = 0;
        } else {
            ok = (cut ? move_path(paths[i], to) : copy_item(paths[i], to)) == 0;
            if (ok) undo_add(u, paths[i], to, NULL);
        }
        done += ok;
        failed += !ok && copying.stop == COPY_GOING; /* the one stopped is not a failure */
        unprotected += !ok && rename_unprotected;
    }
    as_user(0);
    undo_end(u);
    if (unprotected && !done && unprotected == failed) {
        report(1, "%s", cut ? _(MOVE_UNPROTECTED_NOTICE) : _(UNPROTECTED_NOTICE));
        copy_end();
        return;
    }
    int stopped = copy_end();
    if (unprotected) {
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
    } else if (cut && failed) {
        report(1, P_("Moved %d item; some could not be.", "Moved %d items; some could not be.", done), done);
    } else if (cut) {
        /* TRANSLATORS: Ctrl+Z is the key; keep it. */
        report(0, P_("Moved %d item (Ctrl+Z to undo).", "Moved %d items (Ctrl+Z to undo).", done), done);
    } else if (failed) {
        report(1, P_("Copied %d item; some could not be.", "Copied %d items; some could not be.", done), done);
    } else {
        /* TRANSLATORS: Ctrl+Z is the key; keep it. */
        report(0, P_("Copied %d item (Ctrl+Z to undo).", "Copied %d items (Ctrl+Z to undo).", done), done);
    }
}

static void clear_clip(void)
{
    while (nclip > 0) free(clip[--nclip]);
}

static void paste(void)
{
    if (is_trash(P)) {
        /* TRANSLATORS: Delete is the key; keep it. */
        report(1, _("Nothing is pasted into the Trash: Delete moves items there."));
        return;
    }
    transfer(clip, nclip, P->cwd, clip_cut);
    vfs_invalidate_all();
    if (clip_cut) clear_clip();
    reload_all();
}

static void to_clip(int cut)
{
    int idx[MAX_CLIP];
    clear_clip();
    if (is_trash(P)) {
        /* TRANSLATORS: r is the key; keep it. */
        report(1, _("Items in the Trash are restored (r), not copied."));
        return;
    }
    int n = targets(P, idx, MAX_CLIP);
    for (int i = 0; i < n; i++) {
        char path[PATH_MAX];
        if (item_path(P, idx[i], path, sizeof path) == 0 && (clip[nclip] = strdup(path)) != NULL) {
            nclip++;
        }
    }
    clip_cut = cut;
    if (cut) {
        /* TRANSLATORS: Ctrl+V is the key; keep it. */
        report(0, P_("Cut %d item; Ctrl+V puts it in the folder shown.",
                     "Cut %d items; Ctrl+V puts them in the folder shown.", nclip), nclip);
    } else {
        /* TRANSLATORS: Ctrl+V is the key; keep it. */
        report(0, P_("Copied %d item; Ctrl+V puts it in the folder shown.",
                     "Copied %d items; Ctrl+V puts them in the folder shown.", nclip), nclip);
    }
}

/* "NAME" for one item, "the N items" for more. */
static void describe(const struct pane *p, const int *idx, int n, char *out, size_t size)
{
    if (n == 1) {
        snprintf(out, size, "%s", shown_name(&p->list[idx[0]]));
    } else {
        snprintf(out, size, P_("the %d item", "the %d items", n), n);
    }
}

/* Delete (outside trash://): the targets into the Trash, no question asked
 * (Dolphin's), recorded for undo. */
static void trash_items(struct pane *p, const int *idx, int n)
{
    char what[300], why[128] = "";
    int done = 0;
    if (n == 0) {
        return;
    }
    describe(p, idx, n, what, sizeof what);
    struct undo *u = undo_begin(UNDO_TRASH);
    copy_begin(1); /* into the home's Trash from another filesystem: whole or not at all */
    as_user(1);
    for (int i = 0; i < n && copying.stop == COPY_GOING; i++) {
        char path[PATH_MAX], to[PATH_MAX], info[PATH_MAX];
        if (item_path(p, idx[i], path, sizeof path) == 0 && trash_one(path, to, info, sizeof to) == 0) {
            undo_add(u, path, to, info);
            done++;
        } else {
            snprintf(why, sizeof why, "%s", strerror(errno));
        }
    }
    as_user(0);
    undo_end(u);
    copy_end();
    if (done == n) {
        /* TRANSLATORS: %s is a file name or "the N items"; Ctrl+Z is the key; keep it. */
        report(0, _("Moved %s to Trash (Ctrl+Z to undo)."), what);
    } else if (done) {
        /* TRANSLATORS: %d is the count moved, first %s is "the N items", second %s is the system error; Ctrl+Z is the key. */
        report(1, _("Moved %d of %s to Trash (Ctrl+Z to undo); the others could not be: %s."), done, what, why);
    } else {
        /* TRANSLATORS: first %s is a file name or "the N items", second %s is the system error. */
        report(1, _("Cannot move %s to Trash: %s."), what, why);
    }
    reload_all();
}

/* Shift+Delete (and Delete in trash://): the targets deleted, if the user
 * says so; in the Trash, with their .trashinfo. */
static void delete_targets(void)
{
    int idx[MAX_CLIP], n = targets(P, idx, MAX_CLIP), failed = 0;
    char question[512], what[300];
    if (n == 0) {
        return;
    }
    describe(P, idx, n, what, sizeof what);
    if (n == 1) {
        snprintf(question, sizeof question, _("Delete %s permanently?"), what);
    } else {
        snprintf(question, sizeof question,
                 P_("Delete the %d marked item permanently?", "Delete the %d marked items permanently?", n), n);
    }
    if (!yes(question)) {
        report(0, _("Nothing deleted."));
        return;
    }
    as_user(1);
    for (int i = 0; i < n; i++) {
        char path[PATH_MAX], file[PATH_MAX], info[PATH_MAX];
        const struct file *f = &P->list[idx[i]];
        if (item_path(P, idx[i], path, sizeof path) < 0 || base_remove_tree(path) != 0) {
            failed++;
        } else if (f->troot && trash_paths(f->troot, f->name, file, info, sizeof file) == 0) {
            unlink(info);
        }
    }
    as_user(0);
    vfs_invalidate_all();
    if (failed) {
        report(1, P_("Deleted %d item; some could not be deleted.",
                     "Deleted %d items; some could not be deleted.", n - failed), n - failed);
    } else {
        report(0, P_("Deleted %d item.", "Deleted %d items.", n - failed), n - failed);
    }
    reload_all();
}

/* r in trash://: each target back where it was (the folders above it made
 * again), never over what is there now. */
static void restore_targets(void)
{
    int idx[MAX_CLIP], n = targets(P, idx, MAX_CLIP), done = 0;
    char why[PATH_MAX + 64] = "";
    copy_begin(1); /* back to another filesystem: whole or not at all */
    as_user(1);
    for (int i = 0; i < n && copying.stop == COPY_GOING; i++) {
        const struct file *f = &P->list[idx[i]];
        char file[PATH_MAX], info[PATH_MAX], up[PATH_MAX];
        struct stat st;
        if (!f->troot || trash_paths(f->troot, f->name, file, info, sizeof file) < 0) {
            continue;
        }
        base_path_parent(f->origin, up, sizeof up);
        if (lstat(f->origin, &st) == 0) {
            snprintf(why, sizeof why, _("%s is there already: not restored"), f->origin);
        } else if (base_mkdir_p(up, 0755) < 0 || move_path(file, f->origin) < 0) {
            /* TRANSLATORS: first %s is a path, second %s is the system error. */
            snprintf(why, sizeof why, _("cannot restore %s: %s"), f->origin, strerror(errno));
        } else {
            unlink(info);
            done++;
        }
    }
    as_user(0);
    copy_end();
    if (why[0]) {
        /* TRANSLATORS: %d is the count restored, %s is why another item could not be restored. */
        report(1, P_("Restored %d item; %s.", "Restored %d items; %s.", done), done, why);
    } else {
        report(0, P_("Restored %d item to where it was.", "Restored %d items to where they were.", done), done);
    }
    reload_all();
}

/* e in trash://: everything in every trash directory deleted, if the user
 * says so. */
static void empty_trash(void)
{
    char roots[16][PATH_MAX], question[128];
    int count = 0, failed = 0;
    as_user(1);
    int n = trash_roots(roots, 16);
    for (int r = 0; r < n; r++) {
        char infos[PATH_MAX];
        DIR *d = base_path_join(infos, sizeof infos, roots[r], "info") == 0 ? opendir(infos) : NULL;
        while (next_dir_entry(d)) count++;
        if (d) closedir(d);
    }
    as_user(0);
    if (count == 0) {
        report(0, _("The Trash is empty."));
        return;
    }
    snprintf(question, sizeof question,
             P_("Empty the Trash: delete its %d item permanently?",
                "Empty the Trash: delete its %d items permanently?", count),
             count);
    if (!yes(question)) {
        report(0, _("Nothing deleted."));
        return;
    }
    as_user(1);
    for (int r = 0; r < n; r++) {
        for (int k = 0; k < 2; k++) {
            char sub[PATH_MAX];
            DIR *d = base_path_join(sub, sizeof sub, roots[r], k ? "info" : "files") == 0 ? opendir(sub) : NULL;
            struct dirent *e;
            while ((e = next_dir_entry(d))) {
                char path[PATH_MAX];
                failed += base_path_join(path, sizeof path, sub, e->d_name) < 0 || base_remove_tree(path) != 0;
            }
            if (d) closedir(d);
        }
    }
    as_user(0);
    report(failed != 0,
           failed ? _("The Trash is emptied, but for what could not be deleted.") : _("The Trash is empty."));
    reload_all();
}

/* Resolve paths for both a drop and Duplicate before copying can redraw. */
static void transfer_targets(const struct pane *p, const int *idx, int n, const char *dir, int cut)
{
    static char paths[MAX_CLIP][PATH_MAX];
    char *list[MAX_CLIP] = { 0 };
    int k = 0;
    for (int i = 0; i < n && k < MAX_CLIP; i++) {
        if (item_path(p, idx[i], paths[k], PATH_MAX) == 0) { list[k] = paths[k]; k++; }
    }
    if (!k && !dir) return; /* Duplicate has nothing to copy. */
    transfer(list, k, dir ? dir : p->cwd, cut);
    reload_all();
}

/* Dropped (a drag of items): moved (copy: copied) into dir, or into the
 * Trash for TRASH_URL. */
static void drop(struct pane *from, const int *idx, int n, const char *dir, int copy)
{
    if (pick_type || n == 0) return;
    if (strcmp(dir, TRASH_URL) == 0) {
        if (!is_trash(from)) trash_items(from, idx, n);
        return;
    }
    if (is_trash(from)) {
        /* TRANSLATORS: r is the key; keep it. */
        report(1, _("Items in the Trash are restored (r), not moved."));
        return;
    }
    transfer_targets(from, idx, n, dir, !copy);
}

enum { CREATE_DIR, CREATE_FILE, CREATE_LINK };

static void create_in_cwd(int kind, const char *question, const char *initial, int select_all,
                          const char *target, const char *ok_fmt, const char *err_fmt)
{
    const char *name = prompt(question, initial, select_all);
    if (!name || !name[0] || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, "..")) return;
    char path[PATH_MAX], keep[256];
    snprintf(keep, sizeof keep, "%s", name);
    as_user(1);
    int ok = 0;
    if (base_path_join(path, sizeof path, P->cwd, keep) == 0) {
        if (kind == CREATE_DIR) ok = mkdir(path, 0755) == 0;
        else if (kind == CREATE_LINK) ok = symlink(target, path) == 0;
        else {
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
            if (fd >= 0) { close(fd); ok = 1; }
        }
    }
    as_user(0);
    if (ok) {
        struct undo *u = undo_begin(kind == CREATE_DIR ? UNDO_MKDIR : UNDO_CREATE);
        undo_add(u, NULL, path, NULL);
        undo_end(u);
    }
    report(!ok, ok ? ok_fmt : err_fmt, keep);
    load_dir(keep);
}

static void rename_selected(void)
{
    char old[256];
    if (is_trash(P)) {
        /* TRANSLATORS: r is the key; keep it. */
        report(1, _("Items in the Trash are restored (r), not renamed."));
        return;
    }
    snprintf(old, sizeof old, "%s", P->list[P->sel].name);
    const char *name = prompt(_("Rename to:"), old, 0);
    if (name && name[0] && !strchr(name, '/') && strcmp(name, old) != 0) {
        char a[PATH_MAX], b[PATH_MAX], keep[256];
        snprintf(keep, sizeof keep, "%s", name);
        rename_unprotected = 0;
        as_user(1);
        int ok = base_path_join(a, sizeof a, P->cwd, old) == 0 && base_path_join(b, sizeof b, P->cwd, keep) == 0 &&
                 rename_new(a, b) == 0;
        as_user(0);
        if (ok) {
            struct undo *u = undo_begin(UNDO_RENAME);
            undo_add(u, a, b, NULL);
            undo_end(u);
        }
        if (!ok && rename_unprotected) {
            report(1, "%s", _(UNPROTECTED_NOTICE));
        } else {
            /* TRANSLATORS: %s is the new name; Ctrl+Z is the key; keep it. */
            report(!ok, ok ? _("Renamed to %s (Ctrl+Z to undo).") : _("Cannot rename to %s (taken?)."), keep);
        }
        load_dir(ok ? keep : old);
    }
}

static void copy_paths(void)
{
    int idx[MAX_CLIP], n = targets(P, idx, MAX_CLIP);
    static char buf[MAX_CLIP * 512];
    size_t len = 0;
    if (n == 0) {
        if (!is_trash(P) && !is_search(P)) len = (size_t)snprintf(buf, sizeof buf, "%s", P->cwd);
    } else {
        for (int i = 0; i < n && len + PATH_MAX + 2 < sizeof buf; i++) {
            char path[PATH_MAX];
            if (item_path(P, idx[i], path, sizeof path) == 0)
                len += (size_t)snprintf(buf + len, sizeof buf - len, "%s%s", i ? "\n" : "", path);
        }
    }
    if (len > 0 && clipboard_set(CLIPBOARD_REGULAR, buf, len) == CLIPBOARD_OK) {
        report(0, P_("Copied %d path to the clipboard.", "Copied %d paths to the clipboard.", n ? n : 1), n ? n : 1);
    } else {
        report(1, _("Cannot copy path to the clipboard."));
    }
}

static void open_terminal_here(void)
{
    const char *dir = is_search(P) && P->search_root[0] ? P->search_root : is_trash(P) ? home : P->cwd;
    char why[256] = "", spec[512];
    char *argv[16];
    /* The configured terminal (rc.conf program_term: the user's shell, as the
     * user), given this folder; never a shell of files' own. */
    if (open_program(OPEN_PROGRAM "term", dir, spec, sizeof spec, argv, 16) == 0) {
        report(1, _("No terminal is configured (program_term in rc.conf)."));
        return;
    }
    if (in_window()) {
        /* A window takes no folder (seat takes no target for term): it starts in home. */
        if (seat_window("term", "", why, sizeof why) == 0) {
            report(0, _("Opened with %s in a window (a window cannot take a folder: it starts in home)."), "term");
        } else {
            report(1, _("Cannot open a %s window: %.400s"), "term", why);
        }
        return;
    }
    draw_invalidate();
    base_open(argv, why, sizeof why);
    /* "shown": on one of several screens, home keeping the others; "back":
     * the terminal is still open behind home; "ended": it exited. */
    if (!program_ran(why)) report(1, _("%s could not be started (%s)."), "term", why);
    else if (strncmp(why, "shown ", 6) == 0 || strncmp(why, "back ", 5) == 0) report(0, _("Opened with %s."), "term");
    else report(0, _("Terminal closed (%s)."), base_name(dir));
}

static void load_prefs(void)
{
    char path[PATH_MAX];
    char v_view[16] = "", v_sort[16] = "", v_desc[16] = "", v_cols[16] = "";
    char v_mingle[16] = "", v_case[16] = "", v_side[16] = "";
    if (!home[0] || base_path_join(path, sizeof path, home, ".config/locachy/files.conf") < 0) return;
    struct conf_field fields[] = {
        { "view", v_view, sizeof v_view, 0 },
        { "sort", v_sort, sizeof v_sort, 0 },
        { "desc", v_desc, sizeof v_desc, 0 },
        { "cols_mask", v_cols, sizeof v_cols, 0 },
        { "mingle_dirs", v_mingle, sizeof v_mingle, 0 },
        { "sort_case", v_case, sizeof v_case, 0 },
        { "side_hidden", v_side, sizeof v_side, 0 },
    };
    as_user(1);
    int rc = conf_read_fields(path, fields, sizeof fields / sizeof *fields);
    as_user(0);
    if (rc < 0) return;
    if (fields[3].found) cols_mask = atoi(v_cols) & 0x3F;
    if (fields[4].found) mingle_dirs = atoi(v_mingle) != 0;
    if (fields[5].found) sort_case = atoi(v_case) != 0;
    if (fields[6].found) side_hidden = atoi(v_side) != 0;
    if (ntabs > 0) {
        if (fields[0].found) tabs[0].pane[0].view = base_clamp(atoi(v_view), 0, VIEWS - 1);
        if (fields[1].found) tabs[0].pane[0].sort = base_clamp(atoi(v_sort), 0, SORT_OWNER);
        if (fields[2].found) tabs[0].pane[0].desc = atoi(v_desc) != 0;
    }
}

static void save_prefs(void)
{
    char dir[PATH_MAX], path[PATH_MAX], data[256];
    if (!home[0] || base_path_join(dir, sizeof dir, home, ".config/locachy") < 0 ||
        base_path_join(path, sizeof path, dir, "files.conf") < 0) return;
    int len = snprintf(data, sizeof data,
                       "view=%d\nsort=%d\ndesc=%d\ncols_mask=%d\nmingle_dirs=%d\nsort_case=%d\nside_hidden=%d\n",
                       P ? P->view : VIEW_DETAILS, P ? P->sort : SORT_NAME, P ? P->desc : 0,
                       cols_mask, mingle_dirs, sort_case, side_hidden);
    if (len < 0 || (size_t)len >= sizeof data) return;
    as_user(1);
    if (base_mkdir_p(dir, 0700) == 0) conf_write_atomic(path, data, (size_t)len, 0600);
    as_user(0);
}

static void rebuild_places(void)
{
    draw_invalidate();
    nplaces = 0;
    if (!home[0]) return;
    cloud_discover();
    snprintf(places[nplaces++], PATH_MAX, "%s", home);
    char copy[256];
    snprintf(copy, sizeof copy, "%s", dirs);
    for (char *d = strtok(copy, " "); d && nplaces < MAX_PLACES - 1; d = strtok(NULL, " ")) {
        snprintf(places[nplaces++], PATH_MAX, "%s/%s", home, d);
    }
    for (int i = 0; i < nclouds && nplaces < MAX_PLACES - 1; i++) {
        snprintf(places[nplaces++], PATH_MAX, "%s", clouds[i].path);
    }
    char bpath[PATH_MAX], line[PATH_MAX + 128];
    if (base_path_join(bpath, sizeof bpath, home, ".config/gtk-3.0/bookmarks") == 0) {
        as_user(1);
        FILE *bf = fopen(bpath, "re");
        as_user(0);
        while (bf && fgets(line, sizeof line, bf) && nplaces < MAX_PLACES - 1) {
            line[strcspn(line, "\r\n")] = '\0';
            char *sp = strchr(line, ' ');
            if (sp) *sp = '\0';
            if (strncmp(line, "file://", 7) != 0) continue;
            char dec[PATH_MAX];
            if (base_percent_path_decode(line + 7, dec, sizeof dec) < 0 || dec[0] != '/') continue;
            int dup = 0;
            for (int i = 0; i < nplaces; i++) {
                if (strcmp(places[i], dec) == 0) { dup = 1; break; }
            }
            if (!dup) snprintf(places[nplaces++], PATH_MAX, "%s", dec);
        }
        if (bf) fclose(bf);
    }
    snprintf(places[nplaces++], PATH_MAX, "%s", TRASH_URL);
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
        if (conf_buf_add(&out, original + at, line_end - at) < 0) {
            free(out.data);
            return -1;
        }
        newline = line_end > at && original[line_end - 1] == '\n';
        at = line_end;
    }
    if (!ed->removed) {
        char esc[PATH_MAX * 3], add[PATH_MAX * 3 + 16];
        if (base_percent_path_encode(ed->cwd, esc, sizeof esc) < 0) {
            free(out.data);
            errno = ENAMETOOLONG;
            return -1;
        }
        int n = snprintf(add, sizeof add, "%sfile://%s\n", newline ? "" : "\n", esc);
        if (n < 0 || (size_t)n >= sizeof add || conf_buf_add(&out, add, (size_t)n) < 0) {
            free(out.data);
            return -1;
        }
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
    as_user(1);
    if (ok) ok = base_mkdir_p(dir, 0700) == 0 && conf_transaction_mode(bpath, 0600, bookmark_transform, &ed) == 0;
    as_user(0);
    rebuild_places();
    if (!ok) {
        report(1, _("Cannot update bookmarks."));
    } else if (ed.removed) {
        report(0, _("Removed bookmark: %s."), base_name(P->cwd));
    } else {
        /* TRANSLATORS: Ctrl+D is the key; keep it. */
        report(0, _("Bookmarked %s (Ctrl+D removes it)."), base_name(P->cwd));
    }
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
static void drag_stop(void);

static int native_outputs(void)
{
    return screen_is_extended();
}

static int output_current(void)
{
    return native_outputs() ? screen_output_current() : 0;
}

static void select_output(int output)
{
    struct screen_output info;
    if (!native_outputs()) {
        files_output = 0;
        files_output_name[0] = '\0';
    } else if (screen_output_select(output) >= 0 && screen_output_get(output, &info) == 0) {
        files_output = output;
        snprintf(files_output_name, sizeof files_output_name, "%s", info.name);
    }
}

/* An output index may name another connector after hotplug. Keep the input
 * target by connector name, falling back to the first surviving output. */
static void output_ready(void)
{
    if (!native_outputs()) {
        select_output(0);
        return;
    }
    int count = screen_output_count(), found = 0;
    struct screen_output info;
    for (int i = 0; i < count; i++) {
        if (screen_output_get(i, &info) == 0 && !strcmp(info.name, files_output_name)) {
            found = i;
            break;
        }
    }
    if (count > 0) select_output(found);
}

static void cell_metrics(void)
{
    cell_w = cell_h = top_px = 0;
    screen_cells(&cell_w, &cell_h, &top_px);
    if (cell_w <= 0) cell_w = 8;
    if (cell_h <= 0) cell_h = 16;
}

static int body_top(void)
{
    return ntabs > 1 ? 3 : 2;
}

static int rows(void)
{
    int r = screen_rows() - 3 - body_top();
    return r > 1 ? r : 1;
}

static void pane_cols(int which, int *col, int *cols)
{
    int sw = side_hidden ? 0 : SIDE;
    int w = screen_cols() - sw;
    if (w < 4) w = 4;
    if (!tabs[cur_tab].split) {
        *col = sw;
        *cols = w;
    } else if (which == 0) {
        *col = sw;
        *cols = (w - 1) / 2;
    } else {
        int left = (w - 1) / 2;
        *col = sw + left + 1;
        *cols = w - 1 - left;
    }
    if (*cols < 2) *cols = 2;
}

/* Unified view-mode layout descriptor for Icons, Compact, and Details:
 * horizontal (Compact: column-major) vs vertical (Icons/Details: row-major). */
struct view_layout {
    int col, row, cols, nrows;
    int gc, tc, tr, vr;
    int horiz;          /* 1: Compact (scrolls by columns), 0: Icons/Details (scrolls by rows) */
    int unit, span;     /* items per scroll unit, visible scroll units */
    int step_x, step_y; /* navigation index step for Left/Right and Up/Down */
    int sx_cells, sy_cells; /* scroll offset in cells */
};

static void pane_layout(const struct pane *p, int which, struct view_layout *l)
{
    pane_cols(which, &l->col, &l->cols);
    int head = p->view == VIEW_DETAILS && rows() > 2 ? 1 : 0;
    l->row = body_top() + head;
    l->nrows = rows() - head;
    if (l->nrows < 1) l->nrows = 1;

    int z = base_clamp(p->zoom[p->view], 0, zoom_max[p->view]);
    if (p->view == VIEW_ICONS) {
        static const int tw[] = { 10, 12, 14, 16, 20, 24, 28 }, th[] = { 4, 4, 5, 5, 6, 7, 8 };
        l->tc = tw[z] < l->cols ? tw[z] : l->cols;
        l->tr = th[z];
    } else if (p->view == VIEW_COMPACT) {
        static const int tw[] = { 22, 30, 38 };
        l->tc = tw[z] < l->cols ? tw[z] : l->cols;
        l->tr = z == 2 ? 2 : 1;
    } else {
        l->tc = l->cols;
        l->tr = 1 + z;
    }
    l->gc = p->view == VIEW_DETAILS ? 1 : base_clamp(l->cols / l->tc, 1, l->cols);
    l->vr = base_clamp(l->nrows / l->tr, 1, l->nrows);
    l->horiz = p->view == VIEW_COMPACT;
    l->unit = l->horiz ? l->vr : l->gc;
    l->span = l->horiz ? l->gc : l->vr;
    l->step_x = l->horiz ? l->vr : (p->view == VIEW_ICONS ? 1 : 0);
    l->step_y = l->horiz ? 1 : l->gc;
    l->sx_cells = l->horiz ? (p->top / l->unit) * l->tc : 0;
    l->sy_cells = l->horiz ? 0 : (p->top / l->unit) * l->tr;
}

/* Scroll by whole tiles; a partial tile is never drawn or hit. */
static void scroll_pane_units(struct pane *p, int which, int delta)
{
    struct view_layout l;
    pane_layout(p, which, &l);
    p->sel = base_clamp(p->sel, 0, p->nlist > 0 ? p->nlist - 1 : 0);
    int first = p->top / l.unit + delta;
    int total = p->nlist > 0 ? (p->nlist - 1) / l.unit + 1 : 0;
    int follow = !delta && p->follow_sel && (drag.mode != DRAG_BAND || drag.pane != which);
    if (delta || follow) p->follow_sel = 0;
    ui_scroll_to_entry(follow ? p->sel / l.unit : -1, total, l.span, &first, NULL);
    p->top = first * l.unit;
}

/* What kind of icon an item gets, from its name (and dir/exec). */
static int item_kind(const struct file *f)
{
    if (f->dir) return KIND_FOLDER;
    if (f->exec) return KIND_EXEC;
    const char *dot = strrchr(shown_name(f), '.'), *ext = dot ? dot + 1 : "";
    if (!ext[0]) return KIND_FILE;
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
        for (size_t i = 0; i < sizeof map / sizeof *map; i++) {
            if (str_find_ci(map[i].exts, key)) return map[i].kind;
        }
    }
    return KIND_FILE;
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
    int kind = item_kind(f);
    uint32_t c = ink[kind];
    int bx = col * cell_w, by = top_px + row * cell_h, bw = cols * cell_w, bh = rows_box * cell_h;
    int h = bh - 4, w = h * 5 / 4;
    if (w > bw - 4) {
        w = bw - 4;
        h = w * 4 / 5;
    }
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
        for (int l = 0; kind == KIND_TEXT && l < 3 && y + 4 + l * 3 < y + h - band - 2; l++) {
            screen_fill_px(x + 3, y + 4 + l * 3, pw - fold - 4, 1, 0x607080);
        }
        if (kind == KIND_IMAGE && h > 12) {
            screen_fill_px(x + 3, y + 3, pw - fold - 3, h - band - 5, 0xB8E0C8);
        }
    }
    if (cols >= 6) {
        if (f->marked) {
            screen_text(col, row, "*", on ? ON_ACCENT : ACCENT_TEXT, bg);
        } else if (f->link) {
            screen_text(col + cols - 1, row + rows_box - 1, "@", on ? ON_ACCENT : ACCENT_TEXT, bg);
        }
    }
}

struct details_cols {
    int name_w, size_w, mtime_w, ext_w, perm_w, owner_w, type_w;
};

static void compute_details_cols(int cols, struct details_cols *dc)
{
    memset(dc, 0, sizeof *dc);
    int rem = cols - 3;
    if ((cols_mask & COL_SIZE) && rem >= 24)  { dc->size_w = 12; rem -= 12; }
    if ((cols_mask & COL_MTIME) && rem >= 28) { dc->mtime_w = 16; rem -= 16; }
    if ((cols_mask & COL_EXT) && rem >= 22)   { dc->ext_w = 9; rem -= 9; }
    if ((cols_mask & COL_PERM) && rem >= 24)  { dc->perm_w = 12; rem -= 12; }
    if ((cols_mask & COL_OWNER) && rem >= 26) { dc->owner_w = 14; rem -= 14; }
    if ((cols_mask & COL_TYPE) && rem >= 24) {
        int tw = rem - 20 > 24 ? 24 : rem - 20;
        if (tw >= 8) { dc->type_w = tw; rem -= tw + 2; }
    }
    dc->name_w = rem >= 6 ? rem : (cols > 3 ? cols - 3 : 1);
}

/* The Details view's header: left-click sorts (again reverses), right-click
 * opens the Column Settings chooser. */
static void draw_details_header(const struct pane *p, int which, int col, int row, int cols,
                                const struct details_cols *dc)
{
    int sk = sort_key(p), trash = is_trash(p), search = is_search(p), base = HIT_SORT + which * 16;
    const char *arrow = p->desc ? " v" : " ^";
    const struct { int w, gap, skey, hit, ralign; const char *prefix, *title; } hdrs[] = {
        { dc->name_w + 3, 0, SORT_NAME, SORT_NAME, 0, "  ", _("Name") },
        { dc->size_w,     0, SORT_SIZE, SORT_SIZE, 1, "",   _("Size") },
        { dc->mtime_w,    0, trash ? SORT_DELETED : SORT_MTIME, SORT_MTIME, 0, "", trash ? _("Deleted") : _("Modified") },
        { dc->ext_w,      0, SORT_EXT,   SORT_EXT,   0, " ", _("Ext") },
        { dc->perm_w,     0, SORT_PERM,  SORT_PERM,  0, " ", _("Perms") },
        { dc->owner_w,    0, SORT_OWNER, SORT_OWNER, 0, " ", _("Owner") },
        { dc->type_w,     2, (trash || search) ? SORT_ORIGIN : SORT_TYPE, SORT_TYPE, 0, "",
          trash ? _("Original Location") : search ? _("Location") : _("Type") },
    };
    screen_fill(col, row, cols, 1, BAR_BG);
    int c = col;
    for (size_t i = 0; i < sizeof hdrs / sizeof *hdrs; i++) {
        if (!hdrs[i].w || c + hdrs[i].gap + hdrs[i].w > col + cols) continue;
        c += hdrs[i].gap;
        char buf[256], label[128], cut[64];
        snprintf(label, sizeof label, "%s%s%s", hdrs[i].prefix, hdrs[i].title, sk == hdrs[i].skey ? arrow : "");
        if (hdrs[i].ralign) {
            ui_fit(cut, sizeof cut, label, 10, 0);
            snprintf(buf, sizeof buf, "%*s%.40s  ", base_clamp(10 - ui_cells(cut), 0, 10), "", cut);
        } else {
            ui_fit(buf, sizeof buf, label, hdrs[i].w, 1);
        }
        screen_text(c, row, buf, sk == hdrs[i].skey ? ACCENT_TEXT : FG, BAR_BG);
        ui_hit(c, row, hdrs[i].w, 1, base + hdrs[i].hit);
        c += hdrs[i].w;
    }
}

static void relative_search_dir(const struct pane *p, const struct file *f, char *out, size_t size)
{
    if (!f->origin) {
        out[0] = '\0';
        return;
    }
    char dir[PATH_MAX];
    base_path_parent(f->origin, dir, sizeof dir);
    size_t rlen = strlen(p->search_root);
    if (rlen > 1 && strncmp(dir, p->search_root, rlen) == 0) {
        const char *sub = dir + rlen;
        snprintf(out, size, "%s", *sub == '/' ? sub + 1 : (*sub ? sub : "."));
    } else {
        snprintf(out, size, "%s", dir);
    }
}

/* Item i's tile origin (tx, ty) and active content box (cx, cy, cw, ch) in
 * pane p's document cell coordinates, leaving surrounding cells as HIT_AREA. */
static void item_box(struct pane *p, const struct view_layout *l, const struct details_cols *dc,
                     int i, int *tx, int *ty, int *cx, int *cy, int *cw, int *ch, char *sub_out, size_t sub_size)
{
    struct file *f = &p->list[i];
    char label[300], cut[300];
    if (sub_out && sub_size > 0) sub_out[0] = '\0';
    snprintf(label, sizeof label, "%s%s", shown_name(f), f->dir ? "/" : "");
    *tx = (l->horiz ? i / l->vr : i % l->gc) * l->tc;
    *ty = (l->horiz ? i % l->vr : i / l->gc) * l->tr;
    if (p->view == VIEW_ICONS) {
        int pad_x = l->tc >= 6 ? 1 : 0;
        *cx = *tx + pad_x;
        *cy = *ty;
        *cw = l->tc - 2 * pad_x;
        int icon_rows = l->tr > 3 ? l->tr - 3 : 1;
        size_t split = ui_cut(label, *cw, (size_t)-1);
        *ch = icon_rows + (label[split] && icon_rows + 2 <= l->tr - 1 ? 2 : 1);
    } else if (p->view == VIEW_COMPACT) {
        *cx = *tx;
        *cy = *ty;
        *ch = l->tr;
        int max_lbl = l->tc > 6 ? l->tc - 5 : (l->tc > 3 ? l->tc - 3 : 1);
        ui_fit(cut, sizeof cut, label, max_lbl, 0);
        int w = ui_cells(cut);
        if (l->tr > 1) {
            char sub[32], scut[32];
            item_size(p, f, i, sub, sizeof sub);
            ui_fit(scut, sizeof scut, sub, max_lbl, 0);
            int sw = ui_cells(scut);
            if (sw > w) w = sw;
            if (sub_out && sub_size > 0) snprintf(sub_out, sub_size, "%s", scut);
        }
        int max_w = l->tc > 2 ? l->tc - 2 : l->tc;
        *cw = base_clamp(3 + w + 1, 4 < max_w ? 4 : max_w, max_w);
    } else {
        *cx = 0;
        *cy = *ty;
        *ch = l->tr;
        ui_fit(cut, sizeof cut, label, dc->name_w, 0);
        *cw = base_clamp(3 + ui_cells(cut) + 1, 4 < l->cols ? 4 : l->cols, l->cols);
    }
}

static void draw_item(struct pane *p, int which, int i, int active, uint32_t pane_bg,
                      const struct view_layout *l, const struct details_cols *dc, int reg_hit)
{
    struct file *f = &p->list[i];
    int tx, ty, cx, cy, cw, ch;
    char sub_fit[32] = "";
    item_box(p, l, dc, i, &tx, &ty, &cx, &cy, &cw, &ch, sub_fit, sizeof sub_fit);
    int ix = l->col + tx - l->sx_cells, iy = l->row + ty - l->sy_cells;
    int scx = l->col + cx - l->sx_cells, scy = l->row + cy - l->sy_cells;
    int on = active && i == p->sel;
    uint32_t bg = on ? ACCENT : f->marked ? MARK : pane_bg;
    uint32_t fg = on ? ON_ACCENT : f->dir ? ACCENT_TEXT : f->exec ? theme_rgb(THEME_SUCCESS, 0x90E890) : FG;
    char label[300], cut[300], line[1024];
    snprintf(label, sizeof label, "%s%s", shown_name(f), f->dir ? "/" : "");

    if (p->view == VIEW_ICONS) {
        int icon_rows = l->tr > 3 ? l->tr - 3 : 1;
        screen_fill(scx, scy, cw, ch, bg);
        draw_icon(scx, scy, cw, icon_rows, f, bg, on);
        size_t split = ui_cut(label, cw, (size_t)-1);
        if (ch - icon_rows <= 1) {
            ui_fit(cut, sizeof cut, label, cw, 0);
            screen_text(scx + (cw - ui_cells(cut)) / 2, scy + icon_rows, cut, fg, bg);
        } else {
            char first[300];
            snprintf(first, sizeof first, "%.*s", (int)split, label);
            screen_text(scx + (cw - ui_cells(first)) / 2, scy + icon_rows, first, fg, bg);
            ui_fit(cut, sizeof cut, label + split, cw, 0);
            screen_text(scx + (cw - ui_cells(cut)) / 2, scy + icon_rows + 1, cut, fg, bg);
        }
    } else if (p->view == VIEW_COMPACT) {
        int max_lbl = l->tc > 6 ? l->tc - 5 : (l->tc > 3 ? l->tc - 3 : 1);
        screen_fill(scx, scy, cw, ch, bg);
        draw_icon(scx, scy, 2 < cw ? 2 : cw, l->tr, f, bg, on);
        char mark = f->marked ? '*' : f->link ? '@' : ' ';
        ui_fit(cut, sizeof cut, label, max_lbl, 0);
        snprintf(line, sizeof line, "%c %s", mark, cut);
        screen_text(scx + 2, scy, line, fg, bg);
        if (l->tr > 1) screen_text(scx + 3, scy + 1, sub_fit, on ? ON_ACCENT : DIM, bg);
    } else {
        screen_fill(ix, iy, l->cols, l->tr, bg);
        ui_fit(cut, sizeof cut, label, dc->name_w, 1);
        size_t len = (size_t)snprintf(line, sizeof line, "%c %s", f->marked ? '*' : ' ', cut);
        if (dc->size_w) {
            char size[32] = "", sfit[32];
            item_size(p, f, i, size, sizeof size);
            ui_fit(sfit, sizeof sfit, size, 10, 0);
            int pl = base_clamp(10 - ui_cells(sfit), 0, 10);
            len += (size_t)snprintf(line + len, sizeof line - len, " %*s%s ", pl, "", sfit);
        }
        if (dc->mtime_w) {
            char date[24] = "", dpad[32];
            time_t when = is_trash(p) && f->deleted ? f->deleted : f->mtime;
            strftime(date, sizeof date, "%Y-%m-%d %H:%M", localtime(&when));
            ui_fit(dpad, sizeof dpad, date, dc->mtime_w, 1);
            len += (size_t)snprintf(line + len, sizeof line - len, "%s", dpad);
        }
        if (dc->ext_w) {
            char epad[24];
            ui_fit(epad, sizeof epad, file_ext(f), dc->ext_w - 1, 1);
            len += (size_t)snprintf(line + len, sizeof line - len, " %s", epad);
        }
        if (dc->perm_w) {
            char perm[16], ppad[24];
            mode_string(f->mode, perm);
            ui_fit(ppad, sizeof ppad, perm, dc->perm_w - 1, 1);
            len += (size_t)snprintf(line + len, sizeof line - len, " %s", ppad);
        }
        if (dc->owner_w) {
            char own[64], opad[32];
            owner_string(f, own, sizeof own);
            ui_fit(opad, sizeof opad, own, dc->owner_w - 1, 1);
            len += (size_t)snprintf(line + len, sizeof line - len, " %s", opad);
        }
        if (dc->type_w > 0) {
            char rel[PATH_MAX], tpad[256];
            const char *t = is_trash(p) ? (f->origin ? f->origin : "") :
                            is_search(p) ? (relative_search_dir(p, f, rel, sizeof rel), rel) : item_type(p, i);
            ui_fit(tpad, sizeof tpad, t, dc->type_w, 1);
            snprintf(line + len, sizeof line - len, "  %s", tpad);
        }
        screen_text(ix + 1, iy, line, fg, bg);
        if (l->tr > 1) {
            char rel[PATH_MAX];
            const char *sub = is_trash(p) && f->origin ? f->origin :
                              is_search(p) ? (relative_search_dir(p, f, rel, sizeof rel), rel) : item_type(p, i);
            ui_fit(cut, sizeof cut, sub, l->cols - 4, 0);
            screen_text(ix + 3, iy + 1, cut, on ? ON_ACCENT : DIM, bg);
        }
    }
    if (!active && i == p->sel) {
        int details = p->view == VIEW_DETAILS;
        frame_px((details ? ix : scx) * cell_w, top_px + (details ? iy : scy) * cell_h,
                 (details ? l->cols : cw) * cell_w, (details ? l->tr : ch) * cell_h, BORDER);
    }
    if (reg_hit) ui_hit(scx, scy, cw, ch, HIT_FILE + which * HIT_PANE + i);
}

static void draw_pane(struct pane *p, int which)
{
    int active = !side && tabs[cur_tab].active == which;
    uint32_t pane_bg = tabs[cur_tab].split && tabs[cur_tab].active != which ? PANE_BG : BG;
    struct view_layout l;
    scroll_pane_units(p, which, 0);
    pane_layout(p, which, &l);
    screen_fill(l.col, body_top(), l.cols, rows(), pane_bg);
    ui_hit(l.col, l.row, l.cols, l.nrows, HIT_AREA + which);

    struct details_cols dc;
    compute_details_cols(l.cols, &dc);
    if (p->view == VIEW_DETAILS && rows() > 2) {
        draw_details_header(p, which, l.col, body_top(), l.cols, &dc);
    }
    if (p->nlist == 0) {
        screen_text(l.col + 1, l.row, p->filter[0] ? _("(nothing matches the filter)") :
                    is_trash(p) ? _("(Trash is empty)") :
                    is_search(p) ? _("(no matching files found)") : _("(empty)"), DIM, pane_bg);
        return;
    }

    int limit = p->top + l.span * l.unit;
    if (limit > p->nlist) limit = p->nlist;
    for (int i = p->top; i < limit; i++) {
        draw_item(p, which, i, active, pane_bg, &l, &dc, 1);
    }
}

/* Row 1: Back, Forward, Up, the clickable path (from / down) or trash://,
 * and the three view buttons at the right. */
static void draw_toolbar(void)
{
    static const char *const vname[VIEWS] = { N_("Icons"), N_("Compact"), N_("Details") };
    int cols = screen_cols();
    screen_fill(0, 1, cols, 1, BAR_BG);
    int c = 1;
    screen_text(c, 1, "<", P->nback ? ACCENT_TEXT : DIM, BAR_BG);
    ui_hit(c, 1, 1, 1, HIT_COMMAND + CMD_BACK);
    screen_text(c + 2, 1, ">", P->nfwd ? ACCENT_TEXT : DIM, BAR_BG);
    ui_hit(c + 2, 1, 1, 1, HIT_COMMAND + CMD_FORWARD);
    screen_text(c + 4, 1, "^", !is_trash(P) && strcmp(P->cwd, "/") != 0 ? ACCENT_TEXT : DIM, BAR_BG);
    ui_hit(c + 4, 1, 1, 1, HIT_COMMAND + CMD_UP);
    c += 6;

    int right = cols;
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
    if (right - refresh_len > c + 24) {
        right -= refresh_len;
        ui_button(right, 1, refresh, HIT_COMMAND + CMD_RELOAD);
    }

    int path_col = c, max_path = right - path_col - 1;
    char raw[PATH_MAX + 512], prefix[128] = "", search[PATH_MAX + 256], line[sizeof raw];
    const char *cwd = P->cwd;
    if (is_search(P)) {
        snprintf(search, sizeof search, _("Search '%s' in %s"), P->search_query, P->search_root);
        cwd = search;
    } else {
        const struct cloud_mount *cloud = cloud_at(cwd);
        if (cloud) snprintf(prefix, sizeof prefix, "[%s] ", cloud_state(cloud));
    }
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

static void draw_tabs(void)
{
    int cols = screen_cols(), c = side_hidden ? 0 : SIDE;
    screen_fill(0, 2, cols, 1, BAR_BG);
    for (int t = 0; t < ntabs && c + 6 < cols; t++) {
        const struct pane *p = &tabs[t].pane[tabs[t].active];
        const char *title = is_trash(p) ? _("Trash") : is_search(p) ? _("Search") :
                            strcmp(p->cwd, home) == 0 ? _("Home") : base_name(p->cwd);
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

/* The rubberband rectangle in pixel coordinates of the screen. */
static void draw_rubberband(void)
{
    struct pane *p = &tabs[cur_tab].pane[drag.pane];
    struct view_layout l;
    pane_layout(p, drag.pane, &l);
    int ox = l.col * cell_w, oy = top_px + l.row * cell_h;
    int x0 = ox + drag.ax - l.sx_cells * cell_w, y0 = oy + drag.ay - l.sy_cells * cell_h;
    int x1 = drag.x, y1 = drag.y;
    int rx = x0 < x1 ? x0 : x1, ry = y0 < y1 ? y0 : y1;
    int rw = abs(x1 - x0) + 1, rh = abs(y1 - y0) + 1;
    int min_x = ox, max_x = ox + l.cols * cell_w, min_y = oy, max_y = oy + l.nrows * cell_h;
    if (rx < min_x) { rw -= min_x - rx; rx = min_x; }
    if (ry < min_y) { rh -= min_y - ry; ry = min_y; }
    if (rx + rw > max_x) rw = max_x - rx;
    if (ry + rh > max_y) rh = max_y - ry;
    frame_px(rx, ry, rw, rh, BORDER);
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
    snprintf(p->vfs_dir, sizeof p->vfs_dir, "%s", fs_dir);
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
    if (!p->mark_gen || p->mark_cached_gen != p->mark_gen) {
        p->mark_count = 0;
        p->mark_bytes = 0;
        for (int i = 0; i < p->nlist; i++) {
            const struct file *f = &p->list[i];
            if (!f->marked) continue;
            p->mark_count++;
            if (!f->dir) p->mark_bytes += f->size;
        }
        if (!p->mark_gen) p->mark_gen = 1;
        p->mark_cached_gen = p->mark_gen;
    }
    int nmark = p->mark_count;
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
    if (p->nhidden > 0 && free_str[0]) {
        snprintf(right, sizeof right, P_("%d item (%d hidden) | %s free", "%d items (%d hidden) | %s free", p->nlist),
                 p->nlist, p->nhidden, free_str);
    } else if (free_str[0]) {
        snprintf(right, sizeof right, P_("%d item | %s free", "%d items | %s free", p->nlist), p->nlist, free_str);
    } else {
        snprintf(right, sizeof right, P_("%d item", "%d items", p->nlist), p->nlist);
    }

    int avail = screen_cols() - 2;
    if (avail < 10) {
        snprintf(out, size, "%s", left[0] ? left : right);
        return;
    }
    int rw = ui_cells(right);
    if (left[0] && rw + 4 < avail) {
        char lcut[320];
        ui_fit(lcut, sizeof lcut, left, avail - rw - 2, 1);
        snprintf(out, size, "%s  %s", lcut, right);
    } else {
        ui_fit(out, size, left[0] ? left : right, avail, 0);
    }
}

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

static void draw_invalidate(void) { last_frame.valid = 0; }

static void frame_snapshot(struct frame_key *k)
{
    *k = (struct frame_key){
        .output = output_current(), .cols = screen_cols(), .rows = screen_rows(),
        .cell_w = cell_w, .cell_h = cell_h, .top_px = top_px,
        .cur_tab = cur_tab, .ntabs = ntabs, .split = tabs[cur_tab].split, .active = tabs[cur_tab].active,
        .side = side, .side_sel = side_sel, .side_hidden = side_hidden, .hidden = hidden, .cols_mask = cols_mask,
        .nclip = nclip, .clip_cut = clip_cut, .standalone = standalone,
        .pick_on = pick_type != NULL, .pick_dir = picking_folder(), .drag_mode = drag.mode,
        .nlist = P->nlist, .nhidden = P->nhidden, .top = P->top, .view = P->view, .zoom = P->zoom[P->view],
        .sort = P->sort, .desc = P->desc, .nback = P->nback, .nfwd = P->nfwd, .epoch = list_epoch,
        .colors = { BG, FG, ACCENT, BAR_BG, DIM, MARK, PANE_BG, BORDER, ACCENT_TEXT, ON_ACCENT, ERROR },
    };
    base_copy_z(k->cwd, sizeof k->cwd, P->cwd);
    base_copy_z(k->filter, sizeof k->filter, P->filter);
}

/* The line above the buttons; fill: blanked first (a partial redraw). */
static void draw_status_row(int fill)
{
    int row = screen_rows() - 3, cols = screen_cols();
    if (fill) screen_fill(0, row, cols, 1, BG);
    if (msg_sticky && msg[0]) {
        screen_text(1, row, msg, error ? ERROR : ACCENT_TEXT, BG);
    } else {
        char sline[512];
        format_status_line(P, sline, sizeof sline);
        screen_text(1, row, sline, DIM, BG);
    }
}

static int try_partial_sel_draw(void)
{
    if (!last_frame.valid || native_outputs() || side || drag.mode != DRAG_NONE || P->nlist == 0) return 0;
    int which = tabs[cur_tab].active;
    scroll_pane_units(P, which, 0);
    struct frame_key now;
    frame_snapshot(&now);
    if (memcmp(&now, &last_frame.key, sizeof now) != 0) return 0;

    int old_sel = last_frame.sel, new_sel = P->sel;
    struct view_layout l;
    pane_layout(P, which, &l);
    int limit = P->top + l.span * l.unit;
    if (limit > P->nlist) limit = P->nlist;
    if (old_sel < P->top || old_sel >= limit || new_sel < P->top || new_sel >= limit) return 0;

    if (old_sel != new_sel) {
        struct details_cols dc;
        compute_details_cols(l.cols, &dc);
        draw_item(P, which, old_sel, 1, BG, &l, &dc, 0);
        draw_item(P, which, new_sel, 1, BG, &l, &dc, 0);
    }
    draw_status_row(1);
    screen_bar("files", NULL);
    last_frame.sel = new_sel;
    return 1;
}

/* Keep the bracketed button style and leave space for Back even on a narrow
 * screen. A shorter button can still fit after a longer one was omitted. */
enum { FOOT_MAIN = 1, FOOT_TRASH = 2, FOOT_SUB = 4, FOOT_PICK = 8, FOOT_PICK_DIR = 16 };
static int draw_buttons(int mode, int col, int row, int cols, int reserve)
{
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
    for (size_t i = 0; i < sizeof buttons / sizeof *buttons; i++) {
        if (!(buttons[i].modes & mode)) continue;
        const char *label = _(buttons[i].name);
        if (col + ui_cells(label) + 2 + reserve <= cols)
            col = ui_button(col, row, label, HIT_COMMAND + buttons[i].id);
    }
    return col;
}

struct output_viewport { int top[2], follow[2]; };

static void draw_output(int output, int is_input, void *arg)
{
    (void)output;
    (void)is_input;
    const struct output_viewport *viewport = arg;
    for (int i = 0; i < 2; i++) {
        tabs[cur_tab].pane[i].top = viewport->top[i];
        tabs[cur_tab].pane[i].follow_sel = viewport->follow[i];
    }
    char line[256];
    int cols = screen_cols(), r = rows(), top_row = body_top();
    set_active();
    cell_metrics();
    if (try_partial_sel_draw()) return;
    int width, height;
    screen_pixels(&width, &height);
    screen_fill_px(0, 0, width, height, BG);
    ui_hits_clear();
    screen_bar("files", NULL);
    draw_toolbar();
    if (ntabs > 1) draw_tabs();
    for (int i = 0; !side_hidden && i < nplaces && i < r; i++) {
        const char *name = strcmp(places[i], home) == 0 ? _("Home") :
                           strcmp(places[i], TRASH_URL) == 0 ? _("Trash") : base_name(places[i]);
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

    draw_pane(&tabs[cur_tab].pane[0], 0);
    if (tabs[cur_tab].split) {
        int col, w;
        pane_cols(0, &col, &w);
        screen_fill_px((col + w) * cell_w + cell_w / 2, top_px + top_row * cell_h, 1, r * cell_h,
                       theme_rgb(THEME_BORDER, 0x808890));
        draw_pane(&tabs[cur_tab].pane[1], 1);
    }
    if (output_current() == files_output) {
        if (drag.mode == DRAG_BAND) draw_rubberband();
        else if (drag.mode == DRAG_ITEMS) {
            char tag[64];
            snprintf(tag, sizeof tag, " %s ", drag.mods & KEYS_CTRL ? _("+ copy") : _("-> move"));
            screen_text(drag.col + 1, drag.row, tag, ON_ACCENT, ACCENT);
        }
    }

    draw_status_row(0);
    int b2 = screen_rows() - 2, b1 = screen_rows() - 1;
    int folder_pick = picking_folder();
    draw_buttons(pick_type ? (folder_pick ? FOOT_PICK_DIR : FOOT_PICK) : is_trash(P) ? FOOT_TRASH : FOOT_MAIN,
                 1, b2, cols, 0);
    if (pick_type) {
        screen_text(1, b1, folder_pick ? _("Enter or a double click: go in   Tab: places") :
                    _("a double click: choose (a folder: go in)   Tab: places"), FG, BG);
    } else {
        const char *back = standalone ? _("Ctrl+Q: quit") : _("Esc: back");
        int c = draw_buttons(FOOT_SUB, 1, b1, cols, ui_cells(back) + 3);
        c = ui_button(c, b1, back, HIT_COMMAND + (standalone ? CMD_QUIT : CMD_CANCEL));
        if (c + 10 < cols) screen_text(c, b1, _("Space: mark  Tab: panes  Ctrl+1/2/3: view"), FG, BG);
    }
    frame_snapshot(&last_frame.key);
    last_frame.sel = P->sel;
    last_frame.valid = 1;
}

static void draw(void)
{
    output_ready();
    /* Auxiliary reflow must not consume follow_sel or round the input
     * output's scroll position to another grid's columns. */
    const struct pane *a = &tabs[cur_tab].pane[0], *b = &tabs[cur_tab].pane[1];
    struct output_viewport viewport = { { a->top, b->top }, { a->follow_sel, b->follow_sel } };
    screen_draw_outputs(files_output, draw_output, &viewport);
}

/* A quiet wake updates only the clock and status in the top bar. */
static void draw_bar(int output, int is_input, void *arg)
{
    (void)output;
    (void)is_input;
    (void)arg;
    screen_bar("files", NULL);
}

static const char *prompt(const char *question, const char *initial, int select_all)
{
    static char text[PATH_MAX];
    base_copy_z(text, sizeof text, initial);
    int r = ui_prompt_line(&(struct ui_prompt){
        .title = question,
        .line_flags = UI_LINE_SLASH_WORD,
        .select_all = select_all,
        .modal = { .wait = modal_wait_key, .underlay = modal_underlay },
    }, text, sizeof text);
    draw_invalidate();
    if (r == UI_FORM_QUIT) close_asked = 1;
    return r == 1 ? text : NULL;
}

static int yes(const char *question)
{
    const char *btns[2] = { _("Y: yes"), _("N: no") };
    static const int keys[2] = { 'y', 'n' };
    int r = ui_ask_buttons_run(&(struct ui_buttons){
        .title = _("Confirm"),
        .text = question,
        .buttons = btns,
        .n = 2,
        .def = 1,
        .cancel = 1,
        .keys = keys,
        .modal = { .wait = modal_wait_key, .underlay = modal_underlay },
    });
    draw_invalidate();
    if (r == UI_FORM_QUIT) {
        close_asked = 1;
        return 0;
    }
    return r == 0;
}

/* Alt+Return / i (or I for the current folder itself): PCManFM/Dolphin
 * Properties dialog with timestamps (mtime, atime, btime/ctime), disk usage,
 * filesystem free space, owner/group names, and interactive rwx chmod. */
static void properties(int folder_self)
{
    char path[PATH_MAX], target[PATH_MAX] = "", loc_dir[PATH_MAX] = "";
    struct file *f = NULL;
    const char *type = "inode/directory";
    const char *disp_name = "";
    int is_dir = 0;

    int trash = is_trash(P);
    if (folder_self || P->nlist == 0) {
        if (trash) return;
        const char *d = is_search(P) ? P->search_root : P->cwd;
        if (!d[0]) return;
        snprintf(path, sizeof path, "%s", d);
        disp_name = base_name(path);
        is_dir = 1;
    } else {
        if (item_path(P, P->sel, path, sizeof path) < 0) return;
        f = &P->list[P->sel];
        type = item_type(P, P->sel);
        disp_name = shown_name(f);
        is_dir = f->dir;
    }
    if (trash) snprintf(loc_dir, sizeof loc_dir, "%s", TRASH_URL);
    else base_path_parent(path, loc_dir, sizeof loc_dir);
    const char *origin = trash && f ? f->origin : NULL;

    usage = (struct tree_usage){ .max_children = 200000 };
    if (is_dir) {
        as_user(1);
        nftw(path, count_one, 16, FTW_PHYS);
        as_user(0);
    }
    const struct tree_usage contents = usage;
    for (;;) {
        struct stat st = { 0 }, lst = { 0 };
        struct statx stx = { 0 };
        struct statvfs vfs = { 0 };
        as_user(1);
        lstat(path, &lst);
        if (stat(path, &st) < 0) st = lst;
        if (S_ISLNK(lst.st_mode)) {
            ssize_t n = readlink(path, target, sizeof target - 1);
            if (n >= 0) target[n] = '\0';
        }
        int has_btime = statx(AT_FDCWD, path, AT_SYMLINK_NOFOLLOW, STATX_BTIME, &stx) == 0 &&
                        (stx.stx_mask & STATX_BTIME) && stx.stx_btime.tv_sec > 0;
        int has_vfs = statvfs(path, &vfs) == 0 && vfs.f_blocks > 0;
        as_user(0);

        char size[192], ondisk[64], dates[4][32], perm[16], line[600], lbl[64];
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
            snprintf(size + strlen(size), sizeof size - strlen(size),
                     _(" (%lld B, %s on disk)"), (long long)st.st_size, ondisk);
        }
        time_t when[] = { st.st_mtime, st.st_atime, has_btime ? (time_t)stx.stx_btime.tv_sec : st.st_ctime,
                          origin ? f->deleted : 0 };
        for (int i = 0; i < 3 + (origin != NULL); i++)
            strftime(dates[i], sizeof dates[i], "%Y-%m-%d %H:%M:%S", localtime(&when[i]));
        mode_string(st.st_mode, perm);

        int sw = side_hidden ? 0 : SIDE, r0 = body_top();
        draw_invalidate();
        screen_fill(sw, r0, screen_cols() - sw, rows(), BG);
        ui_hits_clear();
        screen_text(sw + 1, r0, is_dir && (folder_self || !f) ? _("Folder Properties") : _("Properties"), ACCENT_TEXT, BG);
        int r = r0 + 2;
        char owner_val[160], perm_val[64], fs_val[128] = "";
        snprintf(owner_val, sizeof owner_val, "%s (%u) : %s (%u)",
                 uid_name(st.st_uid), (unsigned)st.st_uid, gid_name(st.st_gid), (unsigned)st.st_gid);
        snprintf(perm_val, sizeof perm_val, "%s (0%03o)", perm, (unsigned)(st.st_mode & 07777));
        if (has_vfs) {
            char ffree[32], ftotal[32];
            text_human_size((long long)vfs.f_bavail * (long long)vfs.f_frsize, ffree, sizeof ffree);
            text_human_size((long long)vfs.f_blocks * (long long)vfs.f_frsize, ftotal, sizeof ftotal);
            snprintf(fs_val, sizeof fs_val, _("%s free of %s"), ffree, ftotal);
        }
        const struct { const char *k, *v; } props[] = {
            { _("Name:"), disp_name },
            { _("Location:"), loc_dir },
            { _("Original:"), origin },
            { _("Deleted:"), origin ? dates[3] : NULL },
            { _("Points to:"), target[0] ? target : NULL },
            { _("Type:"), type },
            { _("Size:"), size },
            { _("Modified:"), dates[0] },
            { _("Accessed:"), dates[1] },
            { has_btime ? _("Created:") : _("Changed:"), dates[2] },
            { _("Owner:"), owner_val },
            { _("Permissions:"), perm_val },
            { _("Filesystem:"), has_vfs ? fs_val : NULL },
        };
        for (size_t i = 0; i < sizeof props / sizeof *props; i++) {
            if (!props[i].v) continue;
            snprintf(line, sizeof line, "%s%.500s", ui_pad(lbl, sizeof lbl, props[i].k, 14), props[i].v);
            screen_text(sw + 1, r++, line, FG, BG);
        }

        int writable = !pick_type && !trash, regular = S_ISREG(st.st_mode);
        enum { PROP_EXEC, PROP_MODE, PROP_CLOSE };
        const struct { int key, visible; const char *label; } actions[] = {
            /* TRANSLATORS: x is the key; keep it. */
            [PROP_EXEC] = { 'x', writable && regular, (st.st_mode & 0111) ? _("x: -exec") : _("x: +exec") },
            /* TRANSLATORS: m is the key; keep it. */
            [PROP_MODE] = { 'm', writable && !S_ISLNK(lst.st_mode), _("m: chmod...") },
            /* TRANSLATORS: Enter and Esc are keys; keep them. */
            [PROP_CLOSE] = { 27, 1, _("Enter / Esc: close") },
        };
        int c = sw + 1;
        for (size_t i = 0; i < sizeof actions / sizeof *actions; i++)
            if (actions[i].visible) c = ui_button(c, r + 1, actions[i].label, HIT_PROPERTY + actions[i].key);
        screen_flush();

        int key = key_poll_timeout(-1, -1), mods = keys_modifiers();
        if (key == K_SHOWN || key == K_REPAINT) {
            refresh_canvas(key, 0);
            draw();
            continue;
        }
        if (key == K_POINTER) {
            struct ui_pointer ptr;
            enum ui_pointer_kind pk = ui_pointer_event(key, mods, &ptr);
            key = (pk == UI_POINTER_CLICK || pk == UI_POINTER_DOUBLE) && ptr.hit >= HIT_PROPERTY
                ? ptr.hit - HIT_PROPERTY : 0;
        }
        if ((key == actions[PROP_EXEC].key && actions[PROP_EXEC].visible) ||
            (key == actions[PROP_MODE].key && actions[PROP_MODE].visible)) {
            mode_t next = st.st_mode & 07777;
            if (key == 'x') next = (next & 0111) ? next & ~0111 : next | 0111;
            else {
                char cur_oct[16], *end;
                snprintf(cur_oct, sizeof cur_oct, "%03o", (unsigned)next);
                const char *in = prompt(_("Octal permissions (e.g. 644 or 755):"), cur_oct, 1);
                if (!in || !in[0]) continue;
                unsigned long val = strtoul(in, &end, 8);
                if (*end || val > 07777UL) continue;
                next = (mode_t)val;
            }
            as_user(1);
            int ok = chmod(path, next) == 0;
            as_user(0);
            if (ok && f) {
                f->exec = regular && (next & 0111) != 0;
                f->mode = (f->mode & ~07777) | next;
            }
        } else {
            int act = key_list_action(key, mods);
            if (act == ACT_QUIT) close_asked = 1;
            if (act == ACT_QUIT || act == ACT_CANCEL || key == '\n' || key == 'i' || key == 'I') return;
        }
    }
}

/* A drive in ~/Drives: the drives service (drives.c, as root) ejects it
 * when asked at DRIVES_CONTROL, as udisks2 powers a drive off, and says how
 * that goes: "writing" (do not unplug it yet), "busy" (the programs that
 * have files open on it), "safe" (it can be unplugged), or "error". Its job
 * runs on while this program is frozen, and the shared display shows the
 * same as a notification. */
static void eject(const char *path, const char *name)
{
    const struct cloud_mount *cloud = cloud_at(path);
    if (cloud && !strcmp(path, cloud->path)) {
        struct pane mount = { 0 };
        snprintf(mount.cwd, sizeof mount.cwd, "%s", path);
        cloud_begin(&mount, CLOUD_UNMOUNT);
        return;
    }
    if (drive_job.fd >= 0) {
        report(1, _("%s is still being ejected."), drive_job.name);
        return;
    }
    char request[PATH_MAX + 8];
    int n = snprintf(request, sizeof request, "eject\t%s", path);
    struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 5000 };
    int fd = base_unix_connect(DRIVES_CONTROL, SOCK_SEQPACKET, &deadline);
    if (fd < 0 || n < 0 || n >= (int)sizeof request || base_packet_send(fd, request, (size_t)n, NULL, 0, MSG_DONTWAIT) < 0) {
        if (fd >= 0) close(fd);
        report(1, _("%s cannot be ejected: the drives service is not running."), name);
        return;
    }
    drive_job.fd = fd;
    snprintf(drive_job.name, sizeof drive_job.name, "%s", name);
    report(0, _("Ejecting %s..."), name);
}

/* What the drives service said about the drive being ejected. */
static void drive_tick(void)
{
    char m[PATH_MAX + 128];
    ssize_t n;
    while (drive_job.fd >= 0 && (n = base_packet_recv(drive_job.fd, m, sizeof m - 1, NULL, 0, NULL, MSG_DONTWAIT)) != 0) {
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR) return;
            break;
        }
        m[n] = '\0';
        /* kind, the folder's name, then the detail */
        char *f[3];
        if (base_split_tsv(m, f, 3) != 3) break;
        const char *kind = f[0], *name = f[1], *detail = f[2];
        if (!strcmp(kind, "writing")) {
            /* GVfs: "Writing data to %s\nDevice should not be unplugged." */
            report(0, _("Writing data to %s. Don't unplug it yet."), name);
            drive_dirty = 1;
            continue;
        }
        if (!strcmp(kind, "safe")) {
            /* GVfs: "%s can be safely unplugged"; KDE: "This device can now be safely removed." */
            report(0, _("%s can be safely unplugged now."), name);
        } else if (!strcmp(kind, "busy") && detail[0]) {
            /* KDE: "One or more files on this device are opened in application X." */
            report(1, _("%s is in use: files on it are open in %s."), name, detail);
        } else if (!strcmp(kind, "busy")) {
            report(1, _("%s is in use: close the files open on it first."), name);
        } else if (!strcmp(detail, "not-drive")) {
            /* TRANSLATORS: Drives is the folder name ~/Drives; keep it. */
            report(1, _("%s is not a drive (only those in Drives are ejected)."), name);
        } else if (!strcmp(detail, "another")) {
            report(1, _("Another drive is being ejected; try %s again when it is done."), name);
        } else if (!strcmp(detail, "held")) {
            report(1, _("%s is still in use (a program has the device open); it was not ejected."), name);
        } else {
            report(1, _("%s was not ejected: %s"), name, detail);
        }
        close(drive_job.fd);
        drive_job.fd = -1;
        reload_all();
        drive_dirty = 1;
        return;
    }
    if (drive_job.fd >= 0) {
        /* Ended without saying how: the service stopped. */
        report(1, _("Ejecting %s failed: the drives service stopped. Do not unplug it yet."), drive_job.name);
        close(drive_job.fd);
        drive_job.fd = -1;
        reload_all();
        drive_dirty = 1;
    }
}

/* The chooser: the containers that can open type (or all of them), via ui_pick_run. */
struct choose_ctx {
    const struct base_open_choice *choice;
    int rules, always, picked, expand, jump;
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
    if (key >= '1' && key <= '9' && key - '1' < total) {
        c->jump = key - '1';
        return -1;
    }
    if (c->rules && (key == 'a' || key == 'A') && sel_item >= 0) {
        if ((size_t)sel_item == c->choice->count) c->expand = 1;
        else { c->picked = sel_item; c->always = 1; }
        return -1;
    }
    return 0;
}

static int choose(const char *path, const char *type, struct base_open_choice *choice, char *name, size_t size)
{
    struct choose_ctx ctx = { .choice = choice, .rules = strcmp(type, "inode/directory") != 0 };
    int initial = -1;
    char title[512];
    const char *slash = path[0] == '/' ? strrchr(path, '/') : NULL;
    snprintf(title, sizeof title, _("Open %s (%s) with:"), slash ? slash + 1 : path, type);
    for (;;) {
        if (!choice->count) { report(1, _("There is no container to open it with.")); return 0; }
        int current = -1, count = (int)choice->count;
        for (int i = 0; choice->rule == OPEN_RULE_CONTAINER && choice->preferred && i < count; i++)
            if (strcmp(choice->items[i].name, choice->preferred) == 0) current = i;
        ctx.picked = ctx.jump = -1;
        ctx.always = ctx.expand = 0;
        int chosen = -1;
        int r = ui_pick_run(&(struct ui_pick){
            .bar_title = "files", .title = title,
            .footer = ctx.rules ? _("Enter: open   A: always use it   Esc: cancel") : _("Enter: open   Esc: cancel"),
            .count = count + !choice->all, .initial = initial >= 0 ? initial : current >= 0 ? current : 0,
            .show_back = 1, .current = current >= 0 ? &current : NULL,
            .label = choose_label, .on_key = choose_on_key, .arg = &ctx,
            .modal = { .wait = modal_wait_key },
        }, &chosen);
        draw_invalidate();
        if (ctx.jump >= 0) { initial = ctx.jump; continue; }
        if (ctx.expand || (r == 1 && chosen == count)) {
            base_open_choice_clear(choice);
            if (base_open_choose(type, 24, 1, choice) < 0) break;
            initial = -1;
            continue;
        }
        if (r == UI_FORM_QUIT) close_asked = 1;
        int idx = ctx.picked >= 0 ? ctx.picked : r == 1 ? chosen : -1;
        if (idx < 0 || idx >= count) break;
        const char *target = choice->items[idx].name;
        if (ctx.always) open_set_rule(type, target);
        snprintf(name, size, "%s", target);
        return 1;
    }
    report(0, _("Not opened."));
    return 0;
}

/* locachy-seat --window PROGRAM TARGET, run by itself (no shell), as the
 * top bar runs it: 0 when process 1 was asked for the window, else -1 and
 * what the seat said into why. It answers within a second or so. */
static int seat_window(const char *program, const char *target, char *why, size_t size)
{
    char *argv[5] = { SEAT_CLIENT, "--window", (char *)program, NULL, NULL };
    if (target && target[0]) argv[3] = (char *)target;
    char text[512];
    int rc = base_run_capture(argv, NULL, 0, text, sizeof text, 5000);
    if (rc == 0) return 0;
    if (rc < 0) {
        snprintf(why, size, "%s", errno == ETIMEDOUT ? _("no answer from locachy-seat") : strerror(errno));
        return -1;
    }
    text[strcspn(text, "\n")] = '\0';
    const char *said = strncmp(text, "locachy-seat: ", 14) == 0 ? text + 14 : text;
    snprintf(why, size, "%s", said[0] ? said : _("locachy-seat failed"));
    return -1;
}

/* Open path (or a URL) by the rule for its type or the user's choice (pick:
 * always asked), or with the framebuffer program with. */
static void open_file(const char *path, int pick, const char *with)
{
    char type[128], name[OPEN_NAME] = "", why[512], spec[256], *argv[16];
    as_user(1);
    int type_ok = open_type(path, type, sizeof type) == 0;
    as_user(0);
    if (!type_ok) { report(1, _("Cannot tell what %s is."), path); return; }
    /* A folder is gone into here; what else opens folders only by Open with... */
    if (!pick && !with && strcmp(type, "inode/directory") == 0) { go(path, NULL); return; }
    if (with) {
        snprintf(name, sizeof name, "%s", with);
    } else {
        struct base_open_choice choice;
        if (base_open_choose(type, 24, 0, &choice) < 0) {
            report(1, _("There is no container to open it with."));
            return;
        }
        int chosen = 1;
        if (!pick && !choice.ask && choice.preferred) snprintf(name, sizeof name, "%s", choice.preferred);
        else chosen = choose(path, type, &choice, name, sizeof name);
        base_open_choice_clear(&choice);
        if (!chosen) return;
    }
    int words = open_program(name, path, spec, sizeof spec, argv, 16);
    if (words) {
        const char *program = name + strlen(OPEN_PROGRAM);
        if (in_window()) {
            const char *win = words == 2 ? (strcmp(argv[0], VIEW_PROGRAM) == 0 ? "view" :
                                            strcmp(argv[0], EDIT_PROGRAM) == 0 ? "edit" :
                                            strcmp(argv[0], ARCHIVE_PROGRAM_BIN) == 0 ? "archive" : NULL) : NULL;
            if (strcmp(type, "inode/directory") == 0 && path[0] == '/') {
                if (go(path, NULL) == 0) report(0, _("Folders are browsed here in a window."));
            } else if (win && path[0] == '/') {
                say("files: open %s with %s in a window", path, program);
                if (seat_window(win, path, why, sizeof why) == 0) report(0, _("Opened with %s in a window."), program);
                else { say("files: no %s window: %s", win, why); report(1, _("Cannot open a %s window: %.400s"), program, why); }
            } else {
                report(1, _("%s opens from home only, not from a window."), program);
            }
            return;
        }
        say("home: open %s (%s) with %s", path, type, name);
        draw_invalidate();
        base_open(argv, why, sizeof why);
        say("home: %s", why);
        if (program_ran(why)) report(0, _("Opened with %s."), program);
        else report(1, _("%s could not be started (%s)."), program, why);
        return;
    }
    if (with) { report(1, _("There is no program %s."), with); return; }
    if (path[0] == '/' && !open_host(name) && !open_shared(path, why, sizeof why)) {
        report(1, _("%.400s: containers cannot see it."), why);
        return;
    }
    int rc, window = in_window();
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
            if (!yes(question)) { report(0, "%s", _("Start cancelled.")); return; }
        }
        say("home: open %s (%s) in %s", path, type, name);
        draw_invalidate();
        rc = (own_tor ? base_app_open_own_tor : base_app_open)(name, path, why, sizeof why);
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

static int request_order(const struct dirent **a, const struct dirent **b)
{
    return strcmp((*a)->d_name, (*b)->d_name); /* req-MONOTONIC-...: publication order */
}

/* A request file's two lines; 0 when it is not a whole, valid one. */
static int read_request(int dir, const char *name, char *with, size_t wsize, char *target, size_t tsize)
{
    char data[OPEN_REQUEST_BYTES + 1];
    struct stat st;
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return 0;
    ssize_t n = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
                st.st_size < (off_t)sizeof data ? read(fd, data, sizeof data - 1) : -1;
    close(fd);
    if (n <= 0) return 0;
    data[n] = '\0';
    char *nl = strchr(data, '\n'), *end = nl ? strchr(nl + 1, '\n') : NULL;
    if (!nl || !end || end[1] || (size_t)(nl - data) >= wsize || (size_t)(end - nl - 1) >= tsize) return 0;
    snprintf(with, wsize, "%.*s", (int)(nl - data), data);
    snprintf(target, tsize, "%.*s", (int)(end - nl - 1), nl + 1);
    return 1;
}

static int is_program_request(const char *with, const char *target)
{
    return !target[0] && strncmp(with, OPEN_PROGRAM, strlen(OPEN_PROGRAM)) == 0 && with[strlen(OPEN_PROGRAM)];
}

/* The first queued request of the kind (program or not), in publication
 * order. claim: renamed to a claim of this process, read from that inode,
 * then unlinked. A claim whose process is gone is published again. */
static int next_request(int program, int claim, char *with, size_t wsize, char *target, size_t tsize)
{
    struct dirent **list = NULL;
    struct stat st;
    int found = 0, n = -1;
    int dir = open(OPEN_REQUEST, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dir >= 0 && fstat(dir, &st) == 0 && st.st_uid == geteuid() && !(st.st_mode & 077)) {
        n = scandir(OPEN_REQUEST, &list, request_name, request_order);
    }
    for (int i = 0; i < n && !found; i++) {
        const char *name = list[i]->d_name;
        char claimed[NAME_MAX + 1], *end;
        if (name[0] == '.') {
            long pid = strtol(name + strlen(REQUEST_CLAIM), &end, 10);
            if (claim && pid > 0 && *end == '-' && kill((pid_t)pid, 0) != 0 && errno == ESRCH &&
                snprintf(claimed, sizeof claimed, "req%s", end) < (int)sizeof claimed) {
                renameat2(dir, name, dir, claimed, RENAME_NOREPLACE); /* its claimer is gone */
            }
            continue;
        }
        if (!read_request(dir, name, with, wsize, target, tsize) || is_program_request(with, target) != program) {
            continue;
        }
        if (!claim) {
            found = 1;
            break;
        }
        if (snprintf(claimed, sizeof claimed, REQUEST_CLAIM "%ld-%s", (long)getpid(), name + 4) >= (int)sizeof claimed ||
            renameat2(dir, name, dir, claimed, RENAME_NOREPLACE) != 0) {
            continue; /* another consumer took it */
        }
        found = read_request(dir, claimed, with, wsize, target, tsize) && is_program_request(with, target) == program;
        unlinkat(dir, claimed, 0);
    }
    for (int i = 0; i < n; i++) free(list[i]);
    free(list);
    if (dir >= 0) close(dir);
    return found;
}

/* A folder (or a file in it) to show (files_view_at: the window's own
 * folder): inside the user's home, a folder's newest file selected, or the
 * file itself. */
static int show_requested(const char *raw)
{
    char path[PATH_MAX], real[PATH_MAX], dir[PATH_MAX];
    struct stat st;
    if (open_normalize(raw, path, sizeof path) < 0) return 0;
    as_user(1);
    int ok = realpath(path, real) != NULL && stat(real, &st) == 0;
    as_user(0);
    if (!ok || !base_path_has_prefix(real, home)) {
        report(1, _("Only the home (%s) is shown for a container."), home);
        return 0;
    }
    if (S_ISDIR(st.st_mode)) {
        if (go(real, NULL) < 0) return 0;
        for (int i = 0; i < P->nlist; i++) {
            if (!P->list[i].dir && (P->list[P->sel].dir || P->list[i].mtime > P->list[P->sel].mtime)) P->sel = i;
        }
        P->follow_sel = 1;
    } else {
        base_path_parent(real, dir, sizeof dir);
        if (go(dir, base_name(real)) < 0) return 0;
    }
    /* TRANSLATORS: Enter and o are keys; keep them. */
    report(0, _("Shown for a container: Enter or o opens the selected file."));
    return 1;
}

int files_program_request(char *name, size_t size, int take)
{
    char with[OPEN_NAME + 16] = "", target[PATH_MAX + 1] = "";
    if (in_window() || !next_request(1, take, with, sizeof with, target, sizeof target)) return 0;
    snprintf(name, size, "%s", with + strlen(OPEN_PROGRAM));
    return 1;
}

static int take_request(void)
{
    char with[OPEN_NAME + 1] = "", target[PATH_MAX + 1] = "", path[PATH_MAX];
    if (in_window() || !next_request(0, 1, with, sizeof with, target, sizeof target)) return 0;
    if (strlen(with) >= OPEN_NAME || open_normalize(target, path, sizeof path) < 0) return 0;
    char *slash = path[0] == '/' ? strrchr(path, '/') : NULL;
    if (slash && slash != path) {
        char dir[PATH_MAX];
        snprintf(dir, sizeof dir, "%.*s", (int)(slash - path), path);
        go(dir, slash + 1);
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

/* The user's home, its shared folders and the Trash, as places; the first
 * tab when there is none yet. -1 if there is no user. */
static int setup(void)
{
    open_user_dirs(home, sizeof home, dirs, sizeof dirs);
    if (!home[0]) {
        return -1;
    }
    if (ntabs == 0) {
        ntabs = 1;
        cur_tab = 0;
        tabs[0].pane[0].view = VIEW_DETAILS;
        memcpy(tabs[0].pane[0].zoom, zoom_default, sizeof zoom_default);
        load_prefs();
    }
    rebuild_places();
    side = side_sel = 0;
    set_active();
    msg[0] = '\0';
    msg_sticky = 0;
    return 0;
}

enum { SORT_DESC_TOGGLE = SORT_OWNER + 1, SORT_MINGLE_TOGGLE, SORT_CASE_TOGGLE };
static const struct { int id, alias; const char *name; } sort_options[] = {
    { SORT_NAME, 0, N_("By Name (Ctrl+Alt+1)") },
    { SORT_MTIME, SORT_DELETED, N_("By Modification Time (Ctrl+Alt+2)") },
    { SORT_SIZE, 0, N_("By Size (Ctrl+Alt+3)") },
    { SORT_TYPE, SORT_ORIGIN, N_("By File Type (Ctrl+Alt+4)") },
    { SORT_EXT, 0, N_("By Extension (Ctrl+Alt+5)") },
    { SORT_PERM, 0, N_("By Permissions") }, { SORT_OWNER, 0, N_("By Owner") },
    { SORT_DESC_TOGGLE, 0, N_("Descending order") },
    { SORT_MINGLE_TOGGLE, 0, N_("Mingle files and folders") },
    { SORT_CASE_TOGGLE, 0, N_("Case-sensitive name sort") },
};

static void apply_sort_choice(int id)
{
    char keep[256];
    snprintf(keep, sizeof keep, "%s", selected_name(P));
    if (id == SORT_MINGLE_TOGGLE) mingle_dirs = !mingle_dirs;
    else if (id == SORT_CASE_TOGGLE) sort_case = !sort_case;
    else if (id == SORT_DESC_TOGGLE || P->sort == id) P->desc = !P->desc;
    else { P->sort = id; P->desc = 0; }
    sort_pane(P, keep);
    P->follow_sel = 1;
    save_prefs();
}

/* Keep the raw menu's keys (Left is ignored) and its visible index, used
 * to anchor the archive submenu. A NULL label hides the row. */
struct files_menu_row { int id; const char *label; };
static int files_menu(int col, int row, const struct files_menu_row *rows, size_t count, int *index)
{
    const char *items[count + 1];
    size_t map[count], n = 0;
    for (size_t i = 0; i < count; i++) if (rows[i].label) {
        items[n] = rows[i].label;
        map[n++] = i;
    }
    items[n] = NULL;
    draw_invalidate();
    int choice = ui_menu(col, row, items);
    if (choice == UI_MENU_QUIT) close_asked = 1;
    if (choice < 0) return -1;
    if (index) *index = choice;
    return rows[map[choice]].id;
}

static void sort_menu(int col, int row)
{
    enum { N = sizeof sort_options / sizeof *sort_options };
    struct files_menu_row menu[N];
    char labels[N][96];
    int sk = sort_key(P);
    for (int i = 0; i < N; i++) {
        int id = sort_options[i].id, alias = sort_options[i].alias;
        char mark = id == SORT_DESC_TOGGLE ? (P->desc ? 'x' : ' ') :
                    id == SORT_MINGLE_TOGGLE ? (mingle_dirs ? 'x' : ' ') :
                    id == SORT_CASE_TOGGLE ? (sort_case ? 'x' : ' ') :
                    (sk == id || (alias && sk == alias)) ? (P->desc ? 'v' : '^') : ' ';
        snprintf(labels[i], sizeof labels[i], "[%c] %s", mark, _(sort_options[i].name));
        menu[i] = (struct files_menu_row){ id, labels[i] };
    }
    int id = files_menu(col, row, menu, N, NULL);
    if (id >= 0) apply_sort_choice(id);
}

static unsigned column_state(int id, void *arg)
{
    (void)arg;
    return cols_mask & id ? UI_CMD_CHECKED : 0;
}

static int toggle_column(int id, void *arg)
{
    (void)arg;
    cols_mask ^= id;
    save_prefs();
    return 1;
}

static void columns_menu(int col, int row)
{
#define COL(col_id, label) { .id = COL_##col_id, .projections = UI_CMD_MENU, .name = (label), .state = column_state }
    static const struct ui_command columns[] = {
        COL(SIZE, N_("Size / folder item count")), COL(MTIME, N_("Modified time")), COL(EXT, N_("Extension")),
        COL(PERM, N_("Permissions (rwx)")), COL(OWNER, N_("Owner (user:group)")), COL(TYPE, N_("Type / Location")),
    };
#undef COL
    static const struct ui_command_set menu = {
        .commands = columns, .count = sizeof columns / sizeof *columns, .invoke = toggle_column,
    };
    draw_invalidate();
    if (ui_command_menu(&menu, col, row) == UI_FORM_QUIT) close_asked = 1;
}

/* Ark's Extract and Compress menus (Dolphin's, from Ark's plugins): done by
 * archive, through its command line as Ark's are through Ark's. What the
 * menus give for them, not keys. */
#ifndef ARCHIVE_PROGRAM
#define ARCHIVE_PROGRAM "/usr/local/bin/archive"
#endif

/* Item i is an archive archive opens (the types of its .desktop). */
static int is_archive(struct pane *p, int i)
{
    char names[16][OPEN_NAME];
    int n = open_candidates(item_type(p, i), names, 16);
    for (int k = 0; k < n; k++) {
        if (strcmp(names[k], OPEN_PROGRAM "archive") == 0) return 1;
    }
    return 0;
}

/* The user can write in dir (Ark offers "here" only then). */
static int folder_writable(const char *dir)
{
    struct stat st;
    as_user(1);
    int ok = stat(dir, &st) == 0;
    as_user(0);
    return ok && (st.st_uid == USER ? (st.st_mode & S_IWUSR) != 0 :
                  st.st_gid == USER ? (st.st_mode & S_IWGRP) != 0 : (st.st_mode & S_IWOTH) != 0);
}

/* What the targets are compressed into here with suffix, as Ark names it
 * (their common name, "Archive" for several; "NAME (1)" if there is one). */
static void compress_name(const int *idx, int n, const char *suffix, char *out, size_t size)
{
    const char *names[MAX_CLIP];
    char base[NAME_MAX + 1], want[NAME_MAX + 16];
    for (int i = 0; i < n; i++) names[i] = P->list[idx[i]].name;
    archive_name_for(names, n, _("Archive"), base, sizeof base);
    snprintf(want, sizeof want, "%s%s", base, suffix);
    as_user(1);
    if (archive_suggest_name(P->cwd, want, out, size) < 0) snprintf(out, size, "%s", want);
    as_user(0);
}

static const struct archive_option {
    const char *label, *suffix;
    int here;
    const char *args[3]; /* suffix: insert the destination after --add-to */
} archive_options[] = {
    [CMD_EXTRACT_HERE - CMD_EXTRACT_HERE] = { N_("Extract here"), NULL, 1, { "--batch", "--autodestination", "--autosubfolder" } },
    [CMD_EXTRACT_TRASH - CMD_EXTRACT_HERE] = { N_("Extract and trash archive"), NULL, 1, { "--batch", "--autodestination", "--autosubfolder" } },
    [CMD_EXTRACT_TO - CMD_EXTRACT_HERE] = { N_("Extract to..."), NULL, 0, { "--batch", "--dialog" } },
    [CMD_COMPRESS_TGZ - CMD_EXTRACT_HERE] = { NULL, ".tar.gz", 1, { "--add-to", "--changetofirstpath" } },
    [CMD_COMPRESS_ZIP - CMD_EXTRACT_HERE] = { NULL, ".zip", 1, { "--add-to", "--changetofirstpath" } },
    [CMD_COMPRESS_TO - CMD_EXTRACT_HERE] = { N_("Compress to..."), NULL, 0, { "--add", "--changetofirstpath" } },
};

static int archive_menu(int col, int row, int extract)
{
    enum { N = sizeof archive_options / sizeof *archive_options };
    struct files_menu_row menu[N];
    char labels[N][NAME_MAX + 48], name[NAME_MAX + 16];
    int idx[MAX_CLIP], nt = targets(P, idx, MAX_CLIP), here = folder_writable(P->cwd);
    for (int i = 0; i < N; i++) {
        int id = CMD_EXTRACT_HERE + i;
        const struct archive_option *opt = &archive_options[i];
        menu[i] = (struct files_menu_row){ .id = id };
        if (extract != (id <= CMD_EXTRACT_TO) || (opt->here && !here)) continue;
        if (opt->label) menu[i].label = _(opt->label);
        else {
            compress_name(idx, nt, opt->suffix, name, sizeof name);
            /* TRANSLATORS: %s is the archive's file name. */
            snprintf(labels[i], sizeof labels[i], _("Compress to \"%s\""), name);
            menu[i].label = labels[i];
        }
    }
    return files_menu(col, row, menu, N, NULL);
}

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

/* The batch window belongs to this files task, not to a new seat request
 * (which accepts only one pathname). Wait for the result, as base_call does. */
static int archive_batch_window(char *const argv[])
{
    int status = base_child_run(&(struct base_child_spec){
        .entry = archive_window_entry, .entry_arg = (void *)argv, .flags = BASE_CHILD_CLOSE_FDS,
    });
    return status < 128 ? status : -1;
}

/* archive, as the menus' code says, on the targets; then this folder again,
 * a new archive selected in it. Extract and trash: the archives go to the
 * Trash when all came out (Dolphin's plugin does it in Ark). */
static void archive_action(int code)
{
    int idx[MAX_CLIP], n = targets(P, idx, MAX_CLIP), k = 0, status;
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
    argv[k] = NULL;
    status = k - first != n ? -1 : in_window() ? archive_batch_window(argv) : base_call(argv);
    draw_invalidate();
    for (int i = first; i < k; i++) free(argv[i]);
    if (code == CMD_EXTRACT_TRASH && status == 0) {
        trash_items(P, idx, n);
        return;
    }
    reload_all();
    for (int i = 0; name[0] && i < P->nlist; i++) {
        if (strcmp(P->list[i].name, name) == 0) {
            P->sel = i;
            P->follow_sel = 1;
        }
    }
    if (status == 0) {
        report(0, "%s", code <= CMD_EXTRACT_TO ? _("Extracted.") : name[0] ? name : _("Compressed."));
    } else if (status == 2) {
        report(1, "%s", _("Cancelled."));
    } else {
        /* TRANSLATORS: %d is the program's exit status. */
        report(1, _("archive did not finish (status %d)."), status);
    }
}

/* The menu of the item or folder, returning a domain command ID. */
static int file_menu(int col, int row, int on_file)
{
    enum { ITEM = 1, FOLDER = 2, TRASH_ITEM = 4, TRASH_BG = 8, PICK_ITEM = 16, ANY = 31 };
    enum { CLIP = 1, LOCAL = 2, IMAGE = 4, EJECT = 8, EXTRACT = 16, COMPRESS = 32,
           CHOOSE_FOLDER = 64, HAS_ITEMS = 128, UNDO = 256, REFRESH = 512, DETAILS = 1024 };
    static const struct { int id, modes, needs; const char *label; } options[] = {
        { CMD_OPEN, ITEM | PICK_ITEM, 0, N_("Open") },
        { CMD_OPEN_WITH, ITEM, 0, N_("Open with...") },
        { CMD_OPEN_WITH, PICK_ITEM, CHOOSE_FOLDER, N_("Choose this folder") },
        { CMD_COPY, ITEM, 0, N_("Copy") }, { CMD_CUT, ITEM, 0, N_("Cut") },
        { CMD_NEW_FOLDER, FOLDER, 0, N_("New folder... (Ctrl+Shift+N)") },
        { CMD_PASTE, ITEM | FOLDER, CLIP | LOCAL, N_("Paste") },
        { CMD_RENAME, ITEM, 0, N_("Rename...") }, { CMD_DELETE, ITEM, 0, N_("Move to Trash") },
        { CMD_RESTORE, TRASH_ITEM, 0, N_("Restore") },
        { CMD_DELETE_PERM, ITEM | TRASH_ITEM, 0, N_("Delete permanently...") },
        { CMD_WALLPAPER, ITEM, IMAGE, N_("Set as wallpaper") },
        { CMD_EJECT, ITEM, EJECT, N_("Eject") }, { CMD_EJECT, TRASH_ITEM | TRASH_BG, 0, N_("Empty Trash...") },
        { CMD_DUPLICATE, ITEM, LOCAL, N_("Duplicate (Ctrl+U)") }, { CMD_SYMLINK, ITEM, LOCAL, N_("Create link... (L)") },
        { CMD_COPY_PATHS, ITEM, 0, N_("Copy path(s) (Ctrl+Alt+C)") },
        { CMD_NEW_FILE, FOLDER, 0, N_("New empty file... (Ctrl+Alt+N)") },
        { CMD_BOOKMARK, FOLDER, 0, N_("Bookmark folder (Ctrl+D)") },
        { CMD_TERMINAL, FOLDER, 0, N_("Open in terminal (Shift+F4)") },
        { CMD_FIND_FILES, FOLDER, 0, N_("Find files... (Ctrl+Shift+F)") },
        { CMD_INVERT, ITEM | FOLDER, LOCAL | HAS_ITEMS, N_("Invert selection") },
        { CMD_EXTRACT_MENU, ITEM, EXTRACT, N_("Extract") }, { CMD_COMPRESS_MENU, ITEM, COMPRESS, N_("Compress") },
        { CMD_PROPS, ITEM | TRASH_ITEM, 0, N_("Properties") },
        { CMD_FOLDER_PROPS, FOLDER, 0, N_("Folder properties (I)") },
        { CMD_UNDO, ANY, UNDO, N_("Undo") }, { CMD_RELOAD, ANY, REFRESH, N_("Refresh (F5)") },
        { CMD_SORT_MENU, ANY, 0, N_("Sort files... (s)") }, { CMD_COLS_MENU, ANY, DETAILS, N_("Columns... (C)") },
        { CMD_HIDDEN, ANY, 0, N_("Show hidden files") },
    };
    int trash = is_trash(P), search = is_search(P), unmount = 0;
    int mode = pick_type ? (on_file ? PICK_ITEM : 0) : trash ? (on_file ? TRASH_ITEM : TRASH_BG) :
               on_file ? ITEM : search ? 0 : FOLDER;
    int dir = on_file && P->list[P->sel].dir;
    int facts = (nclip ? CLIP : 0) | (!search ? LOCAL : 0) | (P->nlist ? HAS_ITEMS : 0) |
                (!pick_type && nundo ? UNDO : 0) | (!on_file && !trash && !search ? REFRESH : 0) |
                (P->view == VIEW_DETAILS ? DETAILS : 0) | (dir && picking_folder() ? CHOOSE_FOLDER : 0);
    if (mode == ITEM) {
        char path[PATH_MAX], drives[PATH_MAX];
        if (!dir && strncmp(item_type(P, P->sel), "image/", 6) == 0) facts |= IMAGE;
        if (dir && base_path_join(drives, sizeof drives, home, "Drives") == 0 && strcmp(P->cwd, drives) == 0 &&
            base_path_join(path, sizeof path, P->cwd, P->list[P->sel].name) == 0) {
            facts |= EJECT;
            unmount = cloud_at(path) != NULL;
        }
        if (!search && access(ARCHIVE_PROGRAM, X_OK) == 0) {
            int idx[MAX_CLIP], nt = targets(P, idx, MAX_CLIP), archives = 0;
            for (int k = 0; k < nt; k++) archives += !P->list[idx[k]].dir && is_archive(P, idx[k]);
            if (nt && archives == nt) facts |= EXTRACT;
            if (!(nt == 1 && archives == 1)) facts |= COMPRESS; /* Ark #268163 */
        }
    }
    enum { N = sizeof options / sizeof *options };
    struct files_menu_row menu[N];
    for (int i = 0; i < N; i++) {
        int id = options[i].id;
        const char *label = NULL;
        if ((options[i].modes == ANY || (options[i].modes & mode)) && (facts & options[i].needs) == options[i].needs) {
            label = id == CMD_OPEN && pick_type ? (dir ? _("Go in") : _("Choose")) :
                    id == CMD_EJECT && unmount ? _("Unmount") :
                    id == CMD_HIDDEN && hidden ? _("Hide hidden files") : _(options[i].label);
        }
        menu[i] = (struct files_menu_row){ id, label };
    }
    int choice = 0, id = files_menu(col + 1, row, menu, N, &choice);
    if (id == CMD_EXTRACT_MENU || id == CMD_COMPRESS_MENU)
        return archive_menu(col + 4, row + choice, id == CMD_EXTRACT_MENU);
    return id;
}

static void zoom_pane(struct pane *p, int step)
{
    int v = p->view;
    p->zoom[v] = step == 0 ? zoom_default[v] : base_clamp(p->zoom[v] + step, 0, zoom_max[v]);
    p->follow_sel = 1;
    static const int px[] = { 16, 22, 32, 48, 64, 96, 128 };
    if (v == VIEW_ICONS) report(0, _("Icons: %d px."), px[p->zoom[v]]);
    else if (v == VIEW_COMPACT) report(0, _("Compact zoom: %d."), p->zoom[v] + 1);
    else report(0, _("Details zoom: %d."), p->zoom[v] + 1);
}

static void drag_stop(void)
{
    free(drag.base);
    memset(&drag, 0, sizeof drag);
}

static void drag_cancel(void)
{
    if (drag.mode == DRAG_BAND) {
        struct pane *p = &tabs[cur_tab].pane[drag.pane];
        for (int i = 0; i < drag.nbase; i++) p->list[i].marked = drag.base[i];
        mark_touch(p);
        p->sel = drag.base_sel;
    }
    drag_stop();
}

/* The marks of drag.pane's items updated from the rubberband rectangle in
 * document pixels: Shift adds to the marks at the press, Ctrl toggles them,
 * a plain drag marks what the rectangle touches. */
static void band_mark(void)
{
    struct pane *p = &tabs[cur_tab].pane[drag.pane];
    struct view_layout l;
    pane_layout(p, drag.pane, &l);
    struct details_cols dc;
    compute_details_cols(l.cols, &dc);
    int ox = l.col * cell_w, oy = top_px + l.row * cell_h;
    int bx = drag.x - ox + l.sx_cells * cell_w, by = drag.y - oy + l.sy_cells * cell_h;
    int x0 = drag.ax < bx ? drag.ax : bx, x1 = drag.ax > bx ? drag.ax : bx;
    int y0 = drag.ay < by ? drag.ay : by, y1 = drag.ay > by ? drag.ay : by;
    int first = -1, last = -1;
    for (int i = 0; i < p->nlist; i++) {
        int tx, ty, cx, cy, cw, ch;
        item_box(p, &l, &dc, i, &tx, &ty, &cx, &cy, &cw, &ch, NULL, 0);
        int ix0 = cx * cell_w, iy0 = cy * cell_h, iw = cw * cell_w, ih = ch * cell_h;
        int hit = ix0 <= x1 && ix0 + iw > x0 && iy0 <= y1 && iy0 + ih > y0;
        int was = i < drag.nbase ? drag.base[i] : 0;
        p->list[i].marked = (drag.mods & KEYS_CTRL) ? (hit ? !was : was) :
                            (drag.mods & KEYS_SHIFT) ? (was || hit) : hit;
        if (hit && first < 0) first = i;
        if (hit) last = i;
    }
    mark_touch(p);
    if (last >= 0) {
        int fwd = l.horiz ? (bx > drag.ax || (bx == drag.ax && by >= drag.ay)) : (by >= drag.ay);
        p->sel = fwd ? last : first;
    }
}

/* One auto-scroll step while the rubberband is held at or past the viewport's
 * scroll edge (left/right in Compact, top/bottom in Icons and Details). */
static int band_autoscroll(void)
{
    struct pane *p = &tabs[cur_tab].pane[drag.pane];
    struct view_layout l;
    pane_layout(p, drag.pane, &l);
    int delta = l.horiz
        ? (drag.col <= l.col + 1 ? -1 : drag.col >= l.col + l.cols - 2 ? 1 : 0)
        : (drag.row <= l.row + 1 ? -1 : drag.row >= l.row + l.nrows - 2 ? 1 : 0);
    int prev = p->top;
    scroll_pane_units(p, drag.pane, delta);
    if (p->top == prev) return 0;
    band_mark();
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
    if (base_packet_send(docs_drag.fd, msg, (size_t)n, NULL, 0, 0) < 0) {
        fprintf(stderr, "files: document service: end not sent: %s\n", strerror(errno));
    }
    close(docs_drag.fd);
    docs_drag.fd = -1;
    docs_drag.session[0] = '\0';
}

/* The private items of a drag (path[i] of each i with private[i]) made
 * documents of the host's document service, which nobody may read yet: each
 * opened as the user (O_PATH, without O_NOFOLLOW: what the user's path
 * names), sent DOCS_FDS_MAX at a time; their paths as containers see them
 * come back into doc[i]. All or nothing: -1 with the service told nothing is
 * kept (the connection closes), and why set (a message of the interface). */
static int docs_begin(char (*path)[PATH_MAX], const int *private, int n, char **doc, char *why, size_t size)
{
    char home_dir[PATH_MAX], shared[256];
    open_user_dirs(home_dir, sizeof home_dir, shared, sizeof shared);
    struct base_deadline connect_by = { CLOCK_MONOTONIC, base_monotonic_ms() + 5000 };
    docs_drag.fd = base_unix_connect(DOCS_CONTROL, SOCK_SEQPACKET, &connect_by);
    if (docs_drag.fd < 0) {
        fprintf(stderr, "files: document service %s: %s\n", DOCS_CONTROL, strerror(errno));
        /* TRANSLATORS: %s lists the shared folder names, e.g. "Documents Downloads Drives". */
        snprintf(why, size, _("Files outside the shared folders (%s) need the document service, which is not running: the drag did not start."), shared);
        return -1;
    }
    char *msg = malloc(DOCS_MSG_MAX), *reply = malloc(DOCS_MSG_MAX);
    int ok = msg && reply, first = 1;
    for (int i = 0; ok && i < n;) {
        int fds[DOCS_FDS_MAX], item[DOCS_FDS_MAX], nfds = 0;
        size_t len = (size_t)snprintf(msg, DOCS_MSG_MAX, first ? "begin" : "begin-more %s", docs_drag.session);
        for (; i < n && nfds < DOCS_FDS_MAX && ok; i++) {
            if (!private[i]) continue;
            const char *name = base_name(path[i]);
            as_user(1);
            int fd = open(path[i], O_PATH | O_CLOEXEC);
            as_user(0);
            char at[64], now[PATH_MAX];
            snprintf(at, sizeof at, "/proc/self/fd/%d", fd);
            ssize_t r = fd >= 0 ? readlink(at, now, sizeof now - 1) : -1;
            if (r > 0) now[r] = '\0';
            ok = r > 0 && base_path_has_prefix(now, home_dir) && strcmp(now, home_dir) != 0 &&
                 len + 1 + strlen(name) < DOCS_MSG_MAX;
            if (!ok) {
                fprintf(stderr, "files: %s: %s\n", path[i], fd < 0 ? strerror(errno) : "no longer in the home");
                if (fd >= 0) close(fd);
                break;
            }
            len += (size_t)snprintf(msg + len, DOCS_MSG_MAX - len, "\n%s", name);
            item[nfds] = i;
            fds[nfds++] = fd;
        }
        if (ok && nfds > 0) {
            struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 5000 };
            struct iovec request = { msg, len }, response = { reply, DOCS_MSG_MAX - 1 };
            struct base_packet_spec send_spec = { .max_bytes = len, .max_fds = (size_t)nfds, .deadline = &deadline };
            struct base_packet_spec recv_spec = { .max_bytes = DOCS_MSG_MAX - 1, .deadline = &deadline };
            ssize_t got = base_packet_sendv(docs_drag.fd, &request, 1, fds, (size_t)nfds, &send_spec) == 0
                          ? base_packet_recvv(docs_drag.fd, &response, 1, NULL, &recv_spec, NULL) : -1;
            ok = got > 0;
            if (ok) reply[got] = '\0';
            if (ok && strncmp(reply, "ok ", 3) != 0) {
                fprintf(stderr, "files: document service: %s\n", reply);
                ok = 0;
            }
            char *line = ok ? reply + 3 : NULL, *next = line ? strchr(line, '\n') : NULL;
            if (ok && next) *next++ = '\0';
            if (ok && first) snprintf(docs_drag.session, sizeof docs_drag.session, "%s", line);
            ok = ok && line[0] && strcmp(line, docs_drag.session) == 0;
            for (int k = 0; ok && k < nfds; k++) {
                line = next;
                next = line ? strchr(line, '\n') : NULL;
                if (next) *next++ = '\0';
                ok = line && line[0] == '/';
                if (ok) ok = (doc[item[k]] = strdup(line)) != NULL;
            }
            first = 0;
        }
        for (int k = 0; k < nfds; k++) close(fds[k]);
    }
    free(msg);
    free(reply);
    if (!ok) {
        close(docs_drag.fd);
        docs_drag.fd = -1;
        docs_drag.session[0] = '\0';
        /* TRANSLATORS: %s lists the shared folder names, e.g. "Documents Downloads Drives". */
        snprintf(why, size, _("The document service could not offer the files outside the shared folders (%s): the drag did not start."), shared);
        return -1;
    }
    return 0;
}

static int drag_targets(const struct pane *p, int item, int *idx)
{
    if (item < 0 || item >= p->nlist || p->list[item].marked) return targets(p, idx, MAX_CLIP);
    idx[0] = item;
    return 1;
}

/* An item drag leaving a Wayland window goes on as a standard drag to other
 * programs, copy only. Files in the shared folders go as file:// URIs; other
 * home files go through the host document service. 1: internal drag ended. */
static int drag_out(int px, int py)
{
    int w, h;
    if (pick_type || !wl_data_active || !wl_data_drag_start || !wl_data_press_serial ||
        !wl_data_active()) return 0;
    screen_pixels(&w, &h);
    if (px >= 0 && py >= 0 && px < w && py < h) return 0;
    if (wl_data_drag_active && wl_data_drag_active()) return 1;
    if (docs_drag.fd >= 0) docs_drag_ended(0, NULL);
    struct pane *fp = &tabs[cur_tab].pane[drag.pane];
    int idx[MAX_CLIP], n = drag_targets(fp, drag.item, idx);
    char home_dir[PATH_MAX], shared[256];
    open_user_dirs(home_dir, sizeof home_dir, shared, sizeof shared);
    char (*real)[PATH_MAX] = n > 0 ? calloc((size_t)n, PATH_MAX) : NULL;
    int *private = n > 0 ? calloc((size_t)n, sizeof *private) : NULL;
    char **doc = n > 0 ? calloc((size_t)n, sizeof *doc) : NULL;
    int nprivate = 0, refused = !real || !private || !doc || is_trash(fp) || !home_dir[0];
    for (int i = 0; i < n && !refused; i++) {
        char path[PATH_MAX], why[512];
        as_user(1);
        int ok = item_path(fp, idx[i], path, sizeof path) == 0 && realpath(path, real[i]) != NULL;
        as_user(0);
        if (ok && !open_shared(real[i], why, sizeof why)) {
            private[i] = base_path_has_prefix(real[i], home_dir) && strcmp(real[i], home_dir) != 0;
            ok = private[i];
            nprivate += private[i];
        }
        refused = !ok;
    }
    char why[512] = "";
    if (refused) snprintf(why, sizeof why, "%s", _("Only files in the home folder can be dragged to other programs."));
    else if (nprivate > 0 && !wl_data_drag_start_key) { snprintf(why, sizeof why, "%s", _("The drag to other programs could not start.")); refused = 1; }
    else if (nprivate > 0) refused = docs_begin(real, private, n, doc, why, sizeof why) < 0;
    size_t size = (size_t)n * (3 * PATH_MAX + 16) + 1, len = 0, joined = 0;
    char *uris = refused ? NULL : malloc(size), *paths = refused ? NULL : malloc((size_t)n * PATH_MAX + 1);
    for (int i = 0; i < n && uris && paths; i++) {
        const char *p = private[i] ? doc[i] : real[i];
        char esc[PATH_MAX * 3 + 4];
        int nn = base_percent_path_encode(p, esc, sizeof esc) == 0 ? snprintf(uris + len, size - len, "file://%s\r\n", esc) : -1;
        if (nn < 0 || (size_t)nn >= size - len) { free(uris); uris = NULL; break; }
        len += (size_t)nn;
        size_t plen = strlen(p);
        memcpy(paths + joined, p, plen + 1);
        joined += plen + 1;
    }
    if (!refused && (!uris || !paths)) {
        snprintf(why, sizeof why, "%s", _("The drag to other programs could not start."));
        refused = 1;
    }
    if (!refused && nprivate > 0) {
        size_t ksize = joined / 3 * 4 + sizeof DOCS_KEY_PREFIX + 8;
        char *key = malloc(ksize);
        refused = !key || docs_key_encode(paths, joined - 1, key, ksize) < 0 ||
                  wl_data_drag_start_key(uris, len, key, wl_data_press_serial(), docs_drag_ended, NULL) < 0;
        free(key);
    } else if (!refused) {
        refused = wl_data_drag_start(uris, len, wl_data_press_serial()) < 0;
    }
    if (refused) {
        if (!why[0]) snprintf(why, sizeof why, "%s", _("The drag to other programs could not start."));
        if (docs_drag.fd >= 0) docs_drag_ended(0, NULL);
        report(1, "%s", why);
    }
    for (int i = 0; doc && i < n; i++) free(doc[i]);
    free(doc);
    free(private);
    free(real);
    free(uris);
    free(paths);
    return 1;
}

static int pointer_cell_only(const struct pointer_event *e)
{
    /* Synthetic events can provide only cells; the real origin is in
     * column 0, either in row 0 or above it in the top bar. */
    return !e->x && !e->y && (e->col != 0 || e->row > 0);
}

static void pointer_xy(const struct pointer_event *e, int *x, int *y)
{
    cell_metrics();
    /* Extended pointer pixels are desktop logical coordinates; drawing and
     * rubberband anchors use the selected output's native pixels. */
    int cell_only = pointer_cell_only(e);
    if (!cell_only && native_outputs() &&
        screen_output_at(e->x, e->y, x, y) == e->output) return;
    *x = cell_only ? e->col * cell_w + cell_w / 2 : e->x;
    *y = cell_only ? top_px + e->row * cell_h + cell_h / 2 : e->y;
}

static void place_go(int i)
{
    if (strcmp(places[i], TRASH_URL) != 0 && !cloud_at(places[i])) {
        as_user(1);
        mkdir(places[i], 0755);
        as_user(0);
    }
    go(places[i], NULL);
}

static void mark_range(struct pane *p, int a, int b, int mark)
{
    int lo = a < b ? a : b, hi = a < b ? b : a;
    for (int k = lo < 0 ? 0 : lo; k <= hi && k < p->nlist; k++) p->list[k].marked = mark;
    mark_touch(p);
}

/* Explicit drag/rubberband state machine:
 *   DRAG_NONE -> DRAG_PENDING -> DRAG_ITEMS (or Wayland DnD via drag_out)
 *   DRAG_NONE -> DRAG_BAND (with pre-gesture mark snapshot and autoscroll) */
static int drag_step(enum ui_pointer_kind pk, const struct pointer_event *e, int hit, int px, int py, int mods)
{
    if (pk == UI_POINTER_MOTION) {
        if (drag.mode == DRAG_NONE) return 0;
        if (drag.mode == DRAG_PENDING) {
            int moved = pointer_cell_only(e) ? (e->col != drag.ax || e->row != drag.ay)
                      : abs(px - drag.apx) + abs(py - drag.apy) >= (int)(6 * screen_scale() + 0.5);
            if (!moved) return 0;
            drag.mode = DRAG_ITEMS;
        }
        drag.x = px; drag.y = py; drag.col = e->col; drag.row = e->row; drag.mods = mods;
        if (drag.mode == DRAG_ITEMS && drag_out(px, py)) { drag_stop(); return -1; }
        if (drag.mode == DRAG_BAND) { band_mark(); band_autoscroll(); return -1; }
        return drag.mode == DRAG_ITEMS ? -1 : 0;
    }
    if (pk != UI_POINTER_RELEASE || e->button != BTN_LEFT || drag.mode == DRAG_NONE) return 0;
    int mode = drag.mode, from_pane = drag.pane, item = drag.item, clear = drag.clear;
    struct pane *fp = &tabs[cur_tab].pane[from_pane];
    drag_stop();
    if (mode == DRAG_PENDING && clear) { mark_range(fp, 0, fp->nlist - 1, 0); return -1; }
    if (mode != DRAG_ITEMS || pick_type) return -1;
    int idx[MAX_CLIP], n = drag_targets(fp, item, idx);
    int copy = (mods & KEYS_CTRL) != 0;
    if (hit >= HIT_PLACE && hit - HIT_PLACE < nplaces) {
        drop(fp, idx, n, places[hit - HIT_PLACE], copy);
    } else if (hit >= HIT_AREA && hit < HIT_AREA + 2 && hit - HIT_AREA != from_pane) {
        drop(fp, idx, n, tabs[cur_tab].pane[hit - HIT_AREA].cwd, copy);
    } else if (hit >= HIT_FILE && hit < HIT_AREA) {
        int tp = (hit - HIT_FILE) / HIT_PANE, ti = (hit - HIT_FILE) % HIT_PANE;
        struct pane *to = &tabs[cur_tab].pane[tp];
        char dir[PATH_MAX];
        if (ti < to->nlist && to->list[ti].dir && !is_trash(to) && (tp != from_pane || ti != item)) {
            if (item_path(to, ti, dir, sizeof dir) == 0) drop(fp, idx, n, dir, copy);
        } else if (tp != from_pane) {
            drop(fp, idx, n, to->cwd, copy);
        }
    }
    return -1;
}

static int pointer_scroll(const struct pointer_event *e, int hit, int mods)
{
    if (e->gesture == GESTURE_SCROLL) {
        int finger = (e->scroll_source == SCROLL_TOUCH && e->scroll_fingers == 1) || e->scroll_source == SCROLL_FINGER;
        if (e->scroll_phase == SCROLL_BEGIN) {
            int which = (hit >= HIT_FILE && hit < HIT_AREA) ? (hit - HIT_FILE) / HIT_PANE
                      : (hit >= HIT_AREA && hit < HIT_AREA + 2) ? hit - HIT_AREA : -1;
            struct pane *p = which >= 0 ? &tabs[cur_tab].pane[which] : NULL;
            pull.on = finger && drag.mode == DRAG_NONE && !pick_type && p && p->top == 0 && !is_trash(p) && !is_search(p);
            pull.pane = which;
            pull.steps = 0;
            return 0;
        }
        int was = pull.on && pull.steps >= PULL_STEPS;
        pull.on = 0;
        if (e->scroll_phase == SCROLL_END && was) { tabs[cur_tab].active = pull.pane; set_active(); refresh_pane(); }
        else if (was) report(0, "%s", _("Refresh cancelled."));
        return -1;
    }
    if (pull.on && e->wheel) {
        struct pane *p = &tabs[cur_tab].pane[pull.pane];
        pull.steps += e->wheel;
        if (pull.steps >= 0 && p->top == 0) {
            report(0, "%s", pull.steps >= PULL_STEPS ? _("Release to refresh") : _("Pull to refresh"));
            return -1;
        }
        pull.on = 0;
    }
    if (e->gesture == GESTURE_PINCH) {
        pull.on = 0;
        if (e->scale >= 1.15 || e->scale <= 0.87) { zoom_pane(P, e->scale > 1.0 ? 1 : -1); return -1; }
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
        int c0, w0;
        pane_cols(0, &c0, &w0);
        which = e->col > c0 + w0;
    }
    if (!e->wheel && tabs[cur_tab].pane[which].view != VIEW_COMPACT) return 0;
    tabs[cur_tab].active = which;
    set_active();
    if ((mods & KEYS_CTRL) && e->wheel) { zoom_pane(P, e->wheel > 0 ? 1 : -1); return -1; }
    int delta = P->view == VIEW_COMPACT && e->hwheel ? e->hwheel : -(P->view == VIEW_DETAILS ? 3 : 1) * e->wheel;
    scroll_pane_units(P, which, delta);
    return -1;
}

/* A pointer command, -1 to redraw only, or 0 for nothing. */
static int pointer_command(void)
{
    const struct pointer_event *e = pointer_last();
    if (!e) return 0;
    if (e->cancelled) {
        if (e->button != BTN_LEFT || drag.mode == DRAG_NONE) return 0;
        drag_cancel();
        return -1;
    }
    int mods = keys_modifiers(), px, py;
    if (native_outputs()) {
        if (e->output < 0 || e->output >= screen_output_count()) return 0;
        if (e->output != files_output) {
            if (drag.mode == DRAG_BAND || drag.mode == DRAG_PENDING) drag_stop();
            pull.on = 0;
            select_output(e->output);
            scroll_pane_units(&tabs[cur_tab].pane[0], 0, 0);
            if (tabs[cur_tab].split) scroll_pane_units(&tabs[cur_tab].pane[1], 1, 0);
            output_switched = 1;
        }
    }
    struct ui_pointer ptr;
    enum ui_pointer_kind pk = ui_pointer_event(K_POINTER, mods, &ptr);
    pointer_xy(e, &px, &py);
    if (pk == UI_POINTER_SCROLL) return pointer_scroll(e, ptr.hit, mods);
    if (pk == UI_POINTER_MOTION || pk == UI_POINTER_RELEASE) return drag_step(pk, e, ptr.hit, px, py, mods);
    if (!e->pressed) return 0;
    drag_stop();
    int id = ptr.hit;
    if (id >= HIT_TAB && id - HIT_TAB < ntabs) {
        if (e->button == BTN_LEFT) switch_tab(id - HIT_TAB);
        else if (e->button == BTN_MIDDLE) { if (!pick_type) close_tab(id - HIT_TAB); }
        else if (e->button != BTN_RIGHT) return 0;
        return -1;
    }
    if (e->button != BTN_LEFT && e->button != BTN_RIGHT) return 0;
    if (id >= HIT_COMMAND) return e->button == BTN_LEFT ? id - HIT_COMMAND : 0;
    if (id >= HIT_VIEW && id - HIT_VIEW < VIEWS) {
        if (e->button == BTN_LEFT) { P->view = id - HIT_VIEW; P->follow_sel = 1; save_prefs(); }
        return -1;
    }
    if (id >= HIT_SORT && id < HIT_TAB) {
        tabs[cur_tab].active = (id - HIT_SORT) / 16; side = 0; set_active();
        if (e->button == BTN_RIGHT) { draw(); columns_menu(e->col + 1, e->row + 1); }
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
            go(up, keep);
        }
        return -1;
    }
    if (id >= HIT_PLACE && id - HIT_PLACE < nplaces) {
        side_sel = id - HIT_PLACE; side = 1;
        if (e->button == BTN_LEFT) { place_go(side_sel); side = 0; }
        return -1;
    }
    if (id >= HIT_FILE && id < HIT_AREA) {
        int which = (id - HIT_FILE) / HIT_PANE, i = (id - HIT_FILE) % HIT_PANE;
        tabs[cur_tab].active = which; side = 0; set_active();
        if (i >= P->nlist) return 0;
        if (e->button == BTN_RIGHT) {
            if (!P->list[i].marked && marked(P)) mark_range(P, 0, P->nlist - 1, 0);
            P->sel = i; draw();
            return file_menu(e->col, e->row, 1);
        }
        int clear = 0;
        if (mods & KEYS_SHIFT) {
            mark_range(P, P->sel, i, 1);
        } else if (mods & KEYS_CTRL) {
            P->list[i].marked = !P->list[i].marked; mark_touch(P);
        } else if (!P->list[i].marked && marked(P)) {
            mark_range(P, 0, P->nlist - 1, 0);
        } else if (P->list[i].marked && e->clicks != 2) {
            clear = 1;
        }
        P->sel = i; P->follow_sel = 1; msg_sticky = 0;
        if (pk == UI_POINTER_DOUBLE && !(mods & (KEYS_SHIFT | KEYS_CTRL))) return CMD_OPEN;
        if (pick_type) { if (clear) mark_range(P, 0, P->nlist - 1, 0); return -1; }
        drag = (typeof(drag)){ .mode = DRAG_PENDING, .pane = which, .item = i, .mods = mods, .clear = clear,
                               .ax = e->col, .ay = e->row, .apx = px, .apy = py, .col = e->col, .row = e->row };
        return -1;
    }
    if (id >= HIT_AREA && id < HIT_AREA + 2) {
        int which = id - HIT_AREA;
        tabs[cur_tab].active = which; side = 0; set_active();
        if (e->button == BTN_RIGHT) { draw(); return file_menu(e->col, e->row, 0); }
        struct view_layout l;
        pane_layout(P, which, &l);
        char *base = P->nlist > 0 ? malloc((size_t)P->nlist) : NULL;
        if (P->nlist > 0 && !base) return -1;
        for (int k = 0; k < P->nlist; k++) base[k] = (char)P->list[k].marked;
        drag = (typeof(drag)){ .mode = DRAG_BAND, .pane = which, .mods = mods,
                               .ax = px - l.col * cell_w + l.sx_cells * cell_w,
                               .ay = py - (top_px + l.row * cell_h) + l.sy_cells * cell_h,
                               .x = px, .y = py, .col = e->col, .row = e->row,
                               .base = base, .nbase = P->nlist, .base_sel = P->sel };
        band_mark();
        return -1;
    }
    return 0;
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

static void move_selection(int key, int mods)
{
    struct view_layout l;
    pane_layout(P, tabs[cur_tab].active, &l);
    int last_idx = P->nlist > 0 ? P->nlist - 1 : 0, next = P->sel, step = 0, clamp_lane = 0;
    if (key == K_BOL) next = 0;
    else if (key == K_EOL) next = last_idx;
    else if (key == K_PGUP || key == K_PGDN) next = P->sel + (key == K_PGDN ? 1 : -1) * l.gc * l.vr;
    else if (key == K_UP || key == K_DOWN) { step = (key == K_DOWN ? 1 : -1) * l.step_y; clamp_lane = !l.horiz; }
    else if (key == K_LEFT || key == K_RIGHT) { step = (key == K_RIGHT ? 1 : -1) * l.step_x; clamp_lane = l.horiz; }
    if (step < 0) next = (!clamp_lane || P->sel >= -step) ? P->sel + step : P->sel;
    else if (step > 0) next = (!clamp_lane || P->sel / step < last_idx / step) ? P->sel + step : P->sel;
    next = base_clamp(next, 0, last_idx);
    if (mods & KEYS_SHIFT) mark_range(P, P->sel, next, 1);
    P->sel = next;
    P->follow_sel = 1;
    msg_sticky = 0;
}

static void cycle_focus(int prev)
{
    if (side_hidden) {
        if (tabs[cur_tab].split) tabs[cur_tab].active = !tabs[cur_tab].active;
    } else if (tabs[cur_tab].split) {
        int pos = (side ? 0 : tabs[cur_tab].active + 1) + (prev ? 2 : 1);
        pos %= 3;
        side = pos == 0;
        if (!side) tabs[cur_tab].active = pos - 1;
    } else {
        side = !side;
    }
}

static const struct ui_command commands[] = {
#define BIND(cmd, act) .id = CMD_##cmd, .action = ACT_##act
#define CHORD(...) .chords = (const struct ui_chord[]){ __VA_ARGS__ }, \
    .nchords = sizeof((const struct ui_chord[]){ __VA_ARGS__ }) / sizeof(struct ui_chord)
    { BIND(SORT_MENU, NONE), CHORD({ 's', 0 }, { 's', KEYS_SHIFT }) },
    { BIND(COLS_MENU, NONE), CHORD({ 'C', 0 }, { 'C', KEYS_SHIFT }) },
    { BIND(TOGGLE_SIDE, NONE), CHORD({ K_F1 + 8, 0 }, { K_F1 + 8, KEYS_SHIFT }) },
    { BIND(ZOOM_IN, ZOOM_IN) }, { BIND(ZOOM_OUT, ZOOM_OUT) }, { BIND(ZOOM_RESET, ZOOM_RESET) },
    { BIND(RELOAD, RELOAD) },
    { BIND(SPLIT, FIND_NEXT) },
    { BIND(TERMINAL, NONE), CHORD({ K_F1 + 3, KEYS_SHIFT }) },
    { BIND(FIND_FILES, FIND_IN_FILES) },
    { BIND(BOOKMARK, NONE), CHORD({ 'd' & 0x1F, KEYS_CTRL }) },
    { BIND(COPY_PATHS, NONE), CHORD({ 'c' & 0x1F, KEYS_CTRL | KEYS_ALT }, { 'c' & 0x1F, KEYS_CTRL | KEYS_ALT | KEYS_SHIFT }) },
    { BIND(NEW_TAB, NEW_TAB) }, { BIND(CLOSE_TAB, CLOSE_TAB) }, { BIND(NEXT_TAB, NEXT_TAB) }, { BIND(PREV_TAB, PREV_TAB) },
    { BIND(BACK, BACK) }, { BIND(FORWARD, FORWARD) },
    { BIND(UP, UP), CHORD({ '\b', 0 }, { 127, 0 }, { '\b', KEYS_SHIFT }, { 127, KEYS_SHIFT }) },
    { BIND(LOCATION, NONE), CHORD({ 'l' & 0x1F, KEYS_CTRL }) },
    { BIND(FILTER, FIND), CHORD({ '/', 0 }, { '/', KEYS_SHIFT }) },
    { BIND(HIDDEN, HIDDEN), CHORD({ '.', 0 }, { '.', KEYS_SHIFT }) },
    { BIND(PROPS, PROPERTIES), CHORD({ 'i', 0 }, { 'i', KEYS_SHIFT }) },
    { BIND(FOLDER_PROPS, NONE), CHORD({ 'I', 0 }, { 'I', KEYS_SHIFT }) },
    { BIND(SELECT_ALL, SELECT_ALL) }, { BIND(DESELECT, DESELECT) },
    { BIND(COPY, COPY) }, { BIND(CUT, CUT) }, { BIND(PASTE, PASTE) }, { BIND(UNDO, UNDO) },
    { BIND(NEW_FOLDER, NEW_FOLDER) },
    { BIND(NEW_FILE, NONE), CHORD({ 'n' & 0x1F, KEYS_CTRL | KEYS_ALT }, { 'n' & 0x1F, KEYS_CTRL | KEYS_ALT | KEYS_SHIFT }) },
    { BIND(SYMLINK, NONE), CHORD({ 'L', 0 }, { 'L', KEYS_SHIFT }) },
    { BIND(DUPLICATE, NONE), CHORD({ 'u' & 0x1F, KEYS_CTRL }) },
    { BIND(RESTORE, NONE), CHORD({ 'r', 0 }) },
    { BIND(RENAME, RENAME) }, { BIND(DELETE_PERM, DELETE_PERMANENT) }, { BIND(DELETE, DELETE) },
    { BIND(WALLPAPER, NONE), CHORD({ 'w', 0 }) }, { BIND(EJECT, NONE), CHORD({ 'e', 0 }) },
    { BIND(INVERT, NONE) }, { BIND(EXTRACT_HERE, NONE) }, { BIND(EXTRACT_TRASH, NONE) }, { BIND(EXTRACT_TO, NONE) },
    { BIND(COMPRESS_TGZ, NONE) }, { BIND(COMPRESS_ZIP, NONE) }, { BIND(COMPRESS_TO, NONE) },
#undef CHORD
#undef BIND
};

static int run_cmd(int cmd, void *arg);
static const struct ui_command_set files_commands = {
    .commands = commands, .count = sizeof commands / sizeof *commands, .invoke = run_cmd,
};

/* Returns 1 for back (last tab closed), 0 to continue. */
static int run_cmd(int cmd, void *arg)
{
    (void)arg;
    switch (cmd) {
    case CMD_COPY: case CMD_CUT: case CMD_SYMLINK: case CMD_DUPLICATE: case CMD_RESTORE:
    case CMD_RENAME: case CMD_DELETE_PERM: case CMD_DELETE: case CMD_WALLPAPER:
        if (!P->nlist || pick_type) return 0;
        break;
    case CMD_TERMINAL: case CMD_BOOKMARK: case CMD_COPY_PATHS: case CMD_INVERT:
    case CMD_PASTE: case CMD_UNDO: case CMD_NEW_FOLDER: case CMD_NEW_FILE: case CMD_EJECT:
        if (pick_type) return 0;
        break;
    default: break;
    }
    struct view_layout l;
    pane_layout(P, tabs[cur_tab].active, &l);
    switch (cmd) {
    case CMD_SORT_MENU: sort_menu(l.col + 2, l.row + 1); break;
    case CMD_COLS_MENU: columns_menu(l.col + 2, l.row + 1); break;
    case CMD_TOGGLE_SIDE: side_hidden = !side_hidden; if (side_hidden) side = 0; save_prefs(); break;
    case CMD_ZOOM_IN: case CMD_ZOOM_OUT: case CMD_ZOOM_RESET:
        zoom_pane(P, cmd == CMD_ZOOM_RESET ? 0 : cmd == CMD_ZOOM_OUT ? -1 : 1); break;
    case CMD_RELOAD: refresh_pane(); break;
    case CMD_SPLIT: toggle_split(); break;
    case CMD_TERMINAL: open_terminal_here(); break;
    case CMD_FIND_FILES: {
        const char *base_dir = is_search(P) && P->search_root[0] ? P->search_root : is_trash(P) ? home : P->cwd;
        char root_copy[PATH_MAX];
        snprintf(root_copy, sizeof root_copy, "%s", base_dir);
        const char *q = prompt(_("Find files (part of name or *glob*):"), P->search_query, 1);
        if (q && q[0]) {
            snprintf(P->search_root, sizeof P->search_root, "%s", root_copy);
            snprintf(P->search_query, sizeof P->search_query, "%s", q);
            P->view = VIEW_DETAILS;
            go(SEARCH_URL, NULL);
            report(0, P_("Found %d match in %s.", "Found %d matches in %s.", P->nlist), P->nlist, base_name(root_copy));
        }
        break;
    }
    case CMD_BOOKMARK: toggle_bookmark(); break;
    case CMD_COPY_PATHS: copy_paths(); break;
    case CMD_INVERT: {
        int count = 0;
        for (int i = 0; i < P->nlist; i++) { P->list[i].marked = !P->list[i].marked; count += P->list[i].marked; }
        mark_touch(P);
        report(0, P_("Inverted selection: %d item marked.", "Inverted selection: %d items marked.", count), count);
        break;
    }
    case CMD_NEW_TAB: new_tab(); break;
    case CMD_CLOSE_TAB: if (ntabs > 1) close_tab(cur_tab); else return 1; break;
    case CMD_NEXT_TAB: case CMD_PREV_TAB: switch_tab(cur_tab + (cmd == CMD_PREV_TAB ? -1 : 1)); break;
    case CMD_BACK: case CMD_FORWARD: history(cmd == CMD_FORWARD); break;
    case CMD_UP: go_up(); break;
    case CMD_LOCATION: {
        const char *loc = prompt(_("Location:"), P->cwd, 1);
        if (loc && loc[0]) {
            char exp[PATH_MAX];
            if (loc[0] == '~' && (loc[1] == '/' || loc[1] == '\0')) { snprintf(exp, sizeof exp, "%s%s", home, loc + 1); loc = exp; }
            go(loc, NULL);
        }
        break;
    }
    case CMD_FILTER: {
        const char *f = prompt(_("Filter (part of the name):"), P->filter, 0);
        snprintf(P->filter, sizeof P->filter, "%s", f ? f : "");
        load_dir(NULL);
        break;
    }
    case CMD_HIDDEN: {
        char keep[256];
        snprintf(keep, sizeof keep, "%s", selected_name(P));
        hidden = !hidden; reload_all(); load_dir(keep);
        break;
    }
    case CMD_PROPS: case CMD_FOLDER_PROPS: properties(cmd == CMD_FOLDER_PROPS); break;
    case CMD_SELECT_ALL:
        mark_range(P, 0, P->nlist - 1, 1);
        report(0, P_("Marked %d item.", "Marked all %d items.", P->nlist), P->nlist);
        break;
    case CMD_DESELECT: mark_range(P, 0, P->nlist - 1, 0); break;
    case CMD_COPY: case CMD_CUT: to_clip(cmd == CMD_CUT); break;
    case CMD_PASTE: if (nclip) paste(); break;
    case CMD_UNDO: undo_last(); break;
    case CMD_NEW_FOLDER:
        if (is_trash(P)) report(1, _("No folder is made in the Trash."));
        else create_in_cwd(CREATE_DIR, _("New folder:"), NULL, 0, NULL, _("Made %s."), _("Cannot make %s."));
        break;
    case CMD_NEW_FILE:
        if (is_trash(P) || is_search(P)) report(1, _("No file is created here."));
        else create_in_cwd(CREATE_FILE, _("New empty file:"), NULL, 0, NULL,
                           _("Created %s (Ctrl+Z to undo)."), _("Cannot create %s."));
        break;
    case CMD_SYMLINK: case CMD_DUPLICATE:
        if (is_trash(P) || is_search(P)) break;
        if (cmd == CMD_SYMLINK) {
            char target[PATH_MAX], def_name[280];
            if (item_path(P, P->sel, target, sizeof target) == 0) {
                snprintf(def_name, sizeof def_name, "%.240s.link", P->list[P->sel].name);
                create_in_cwd(CREATE_LINK, _("Symbolic link name:"), def_name, 1, target,
                              _("Created link %s (Ctrl+Z to undo)."), _("Cannot create link %s."));
            }
        } else {
            int idx[MAX_CLIP];
            transfer_targets(P, idx, targets(P, idx, MAX_CLIP), NULL, 0);
        }
        break;
    case CMD_RESTORE: if (is_trash(P)) restore_targets(); break;
    case CMD_RENAME: rename_selected(); break;
    case CMD_DELETE_PERM: delete_targets(); break;
    case CMD_DELETE:
        if (is_trash(P)) delete_targets();
        else { int idx[MAX_CLIP]; trash_items(P, idx, targets(P, idx, MAX_CLIP)); }
        break;
    case CMD_WALLPAPER: {
        char path[PATH_MAX], type[128];
        if (P->list[P->sel].dir || is_trash(P)) break;
        as_user(1);
        int ok = item_path(P, P->sel, path, sizeof path) == 0 && open_type(path, type, sizeof type) == 0;
        as_user(0);
        if (!ok || strncmp(type, "image/", 6) != 0)
            report(1, _("w makes an image the wallpaper; %s is not one."), P->list[P->sel].name);
        else if (rc_set("wallpaper", path) < 0)
            report(1, _("Cannot write %s."), RC_CONF);
        else
            report(0, _("Wallpaper: %s; the shared display shows it when it is next shown."), P->list[P->sel].name);
        break;
    }
    case CMD_EJECT: {
        char drives[PATH_MAX], path[PATH_MAX];
        if (is_trash(P)) empty_trash();
        else if (P->nlist > 0 && P->list[P->sel].dir && base_path_join(drives, sizeof drives, home, "Drives") == 0 &&
                 strcmp(P->cwd, drives) == 0 && item_path(P, P->sel, path, sizeof path) == 0)
            eject(path, P->list[P->sel].name);
        else
            report(1, _("e ejects a drive in Drives (or empties the Trash)."));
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

/* Until Esc at the top (home's file manager, files_pick: 0), Ctrl+Q or the
 * window's close (files_close_asked), or a file chosen into out (files_pick:
 * 1). Files on its own (files-main) stays at the top. */
static int browse(char *out, size_t size)
{
    int show = 1;
    draw_invalidate();
    for (;;) {
        if (close_asked) return 0;
        set_active();
        unsigned seen_msg = msg_gen, seen_epoch = list_epoch;
        cloud_tick();
        drive_tick();
        if (cloud_dirty || drive_dirty || msg_gen != seen_msg || list_epoch != seen_epoch) show = 1;
        cloud_dirty = drive_dirty = 0;
        if (show) draw();
        show = 1;
        int key = key_poll_timeout(drive_job.fd, drag.mode == DRAG_BAND ? 40 : cloud_job.child.pid ? 100 : 2000);
        if (key == K_REPAINT) { draw_invalidate(); continue; }
        int mods = keys_modifiers();
        int cmd = CMD_NONE;
        if (key == K_POINTER) {
            output_switched = 0;
            cmd = pointer_command();
            if (cmd <= 0) { show = cmd < 0 || output_switched; continue; }
        }
        if (cmd == CMD_QUIT || key_action(key, mods) == ACT_QUIT) { close_asked = 1; continue; }
        if (key == 0 && drag.mode == DRAG_BAND) { show = band_autoscroll(); continue; }
        if (key == K_SHOWN || key == 0) {
            if (key == K_SHOWN) refresh_canvas(key, 1);
            char program[OPEN_NAME];
            if (!pick_type && files_program_request(program, sizeof program, 0)) return 0;
            unsigned said = msg_gen;
            int took = pick_type ? 0 : take_request();
            if (!took && key == K_SHOWN) reload_all();
            int cloud_changed = key == 0 && cloud_status_refresh();
            show = key == K_SHOWN || took || cloud_changed || msg_gen != said || (!(msg_sticky && msg[0]) && vfs_update(P));
            if (!show) screen_draw_outputs(files_output, draw_bar, NULL);
            continue;
        }
        int act = key_list_action(key, mods); /* a list: q is Esc */
        if (cmd == CMD_CANCEL || act == ACT_CANCEL) {
            if (drag.mode != DRAG_NONE) drag_cancel();
            else if (pull.on) { pull.on = 0; report(0, "%s", _("Refresh cancelled.")); }
            else if (cloud_job.child.pid) { cloud_cancel(); report(0, "%s", _("Cancelled.")); }
            else if (P->filter[0]) { P->filter[0] = '\0'; load_dir(NULL); }
            else if (marked(P) > 0) { mark_range(P, 0, P->nlist - 1, 0); msg_sticky = 0; }
            else if (side && !side_hidden) side = 0;
            else if (pick_type || !standalone) return 0;
            else msg_sticky = 0;
            continue;
        }
        if (key == K_ACT_HOME) { if (!pick_type && !standalone) return 0; continue; }
        drag_stop();
        if (act == ACT_HELP) {
            draw_invalidate();
            if (ui_help(_("Files keys"), files_help) == ACT_QUIT) close_asked = 1;
            continue;
        }
        if (act == ACT_CONTEXT_MENU) {
            struct view_layout l;
            pane_layout(P, tabs[cur_tab].active, &l);
            cmd = file_menu(l.col + 2, l.row + 1, P->nlist > 0);
            if (cmd < 0) continue;
        }
        if (key >= K_CTRL_0 + 1 && key <= K_CTRL_0 + 3) {
            P->view = key - (K_CTRL_0 + 1); P->follow_sel = 1; save_prefs();
            continue;
        }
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
        else if (cmd != CMD_NONE) { if (ui_command_invoke(&files_commands, cmd)) return 0; continue; }
        if (act == ACT_NEXT_FIELD || act == ACT_PREV_FIELD) {
            cycle_focus(act == ACT_PREV_FIELD);
        } else if (side && !side_hidden) {
            if (key == K_UP && side_sel > 0) side_sel--;
            else if (key == K_DOWN && side_sel < nplaces - 1) side_sel++;
            else if (key == '\n' || key == K_RIGHT) { place_go(side_sel); side = 0; }
        } else if (key == K_UP || key == K_DOWN || key == K_PGUP || key == K_PGDN ||
                   key == K_BOL || key == K_EOL || (P->view != VIEW_DETAILS && (key == K_LEFT || key == K_RIGHT))) {
            move_selection(key, mods);
        } else if (key == K_LEFT && P->view == VIEW_DETAILS) {
            go_up();
        } else if ((key == '\n' || (key == K_RIGHT && P->view == VIEW_DETAILS) || key == 'o') && P->nlist > 0) {
            if (pick_type && key == 'o' && !picking_folder()) continue;
            char path[PATH_MAX];
            if (is_trash(P)) {
                /* TRANSLATORS: r and i are keys; keep them. %s is a file name. */
                report(0, _("In the Trash: r restores %s, i shows its properties."), shown_name(&P->list[P->sel]));
            } else if (item_path(P, P->sel, path, sizeof path) < 0) {
                report(1, _("The path is too long."));
            } else if (P->list[P->sel].dir && key != 'o') {
                go(path, NULL);
            } else if (pick_type) {
                char type[OPEN_TYPE];
                as_user(1);
                int ok = open_type(path, type, sizeof type) == 0;
                as_user(0);
                if (!ok || strncmp(type, pick_type, strlen(pick_type)) != 0) {
                    /* TRANSLATORS: first %s is a file name, second %s is a MIME type prefix (e.g. "image/"). */
                    report(1, _("%s cannot be chosen here: not %s*."), P->list[P->sel].name, pick_type);
                } else {
                    snprintf(out, size, "%s", path);
                    return 1;
                }
            } else {
                open_file(path, key == 'o', NULL); /* a folder: only by o, Open with... */
            }
        } else if (key == ' ' && !pick_type && P->nlist > 0) {
            P->list[P->sel].marked = !P->list[P->sel].marked;
            mark_touch(P);
            P->sel = P->sel < P->nlist - 1 ? P->sel + 1 : P->sel;
            P->follow_sel = 1;
        }
    }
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
    output_ready();
    draw_invalidate();
    return was;
}

static void files_screens_end(int was, int previous)
{
    draw_invalidate();
    if (!was) screen_extended(0);
    else if (native_outputs() && screen_output_count() > 0) {
        screen_output_select(previous >= 0 && previous < screen_output_count() ? previous : 0);
    }
}

static int files_session(const char *dir, const char *keep, const char *type,
                         const char *what, const char *folder, char *out, size_t size)
{
    if (setup() < 0) return 0;
    int previous, was = files_screens_begin(&previous);
    close_asked = 0;
    if (type) {
        if (go(dir, keep) < 0) go(home, NULL);
        pick_type = type;
        report(0, "%s", what);
    } else {
        if (!P->cwd[0] || (!is_trash(P) && !is_search(P) && !base_path_has_prefix(P->cwd, home)) ||
            go_pane(P, P->cwd, NULL, 0) < 0) {
            go_pane(P, home, NULL, 0);
        }
        if (folder) show_requested(folder);
        else take_request();
    }
    int scroll_events = pointer_scroll_events(1);
    int chosen = browse(out, size);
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
