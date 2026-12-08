/*
 * locachy-searchd (/usr/local/lib/locachy/locachy-searchd): global search
 * indexing and query daemon (tools/SEARCH.md).
 *
 * Service in /etc/locachy/rc.conf (service_search). Runs as root at nice 19
 * and IOPRIO_CLASS_IDLE, indexing files under rc.conf search_roots (default:
 * the uid-1000 user's home directory from /etc/passwd) into a single SQLite/FTS5
 * database (/var/lib/locachy/search/index.db).
 *
 * Design highlights:
 * - Never crosses filesystem mount boundaries (st_dev change) or walks FUSE
 *   or network mounts (/proc/self/mountinfo; ~/Drives is never crawled).
 * - Skips hidden directories, .git, node_modules, .cache, .local/share/Trash.
 * - Live inotify updates up to half of /proc/sys/fs/inotify/max_user_watches;
 *   events are batched into one SQLite transaction per ~250 ms.
 * - Directories beyond the watch budget are re-checked every 10 minutes via
 *   directory mtime comparison.
 * - Full crawls advance the generation counter and sweep offline deletions.
 * - Document text extraction is delegated to /usr/local/bin/locachy-docscan
 *   (5 s timeout, 1 MiB stdout cap, 8 MiB file size cap, batches of 64), paused
 *   when search_docs="0" or on battery below 20%.
 * - Serves Unix socket /run/locachy/search.sock (SO_PEERCRED uid 0 or 1000),
 *   streaming layer 1 (names) rows before layer 2 (content) rows.
 * - Zero idle wakeups: poll() blocks with infinite timeout when idle.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "search-index.h"
#include "base.h"
#include "exec.h"
#include "file-io.h"
#include "power-supply.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/timerfd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SEARCH_SOCK_PATH
#define SEARCH_SOCK_PATH "/run/locachy/search.sock"
#endif
#ifndef SEARCH_DB_PATH
#define SEARCH_DB_PATH "/var/lib/locachy/search/index.db"
#endif
#ifndef SEARCH_DOCSCAN_BIN
#define SEARCH_DOCSCAN_BIN "/usr/local/bin/locachy-docscan"
#endif
#ifndef SEARCH_MOUNTINFO_PATH
#define SEARCH_MOUNTINFO_PATH "/proc/self/mountinfo"
#endif
#ifndef SEARCH_MAX_WATCHES_PATH
#define SEARCH_MAX_WATCHES_PATH "/proc/sys/fs/inotify/max_user_watches"
#endif
#ifndef SEARCH_USER_UID
#define SEARCH_USER_UID 1000
#endif

#define SEARCH_BATCH_MS          250
#define SEARCH_SWEEP_SEC         600     /* 10 min sweep for unwatched dirs */
#define SEARCH_BATTERY_POLL_SEC  60      /* re-check battery while extracting */
#define SEARCH_DOCSCAN_TIMEOUT_MS 5000   /* 5 s per file */
#define SEARCH_DOCSCAN_MAX_OUT   (1024 * 1024)
#define SEARCH_DOCSCAN_MAX_FILE  (8LL * 1024 * 1024)
#define SEARCH_DOC_BATCH         64      /* pending documents taken from the index at a time */
#define SEARCH_ROOTS_MAX         32
#define SEARCH_CLIENTS_MAX       16
#define SEARCH_REQ_LINE_MAX      256
#define SEARCH_GHOST_TOP_N       20
#define SEARCH_CRAWL_SLICE_DIRS  16
#define SEARCH_WATCH_MIN_BUDGET  64
#define SEARCH_WATCH_DEFAULT_MAX 4096
#define SEARCH_VACUUM_PAGES      64
#define PENDING_MOVES_MAX        32

/* Linux ioprio constants (avoid depending on <linux/ioprio.h> availability). */
#define IOPRIO_WHO_PROCESS 1
#define IOPRIO_CLASS_IDLE_VALUE (3 << 13)

/* Every directory above the last '/' of path (mkdir -p of its parent). */
static int mkdir_parents(const char *path, mode_t mode)
{
    char dir[PATH_MAX];
    if (base_path_parent(path, dir, sizeof dir) != 0) return -1;
    return strcmp(dir, ".") == 0 ? 0 : base_mkdir_p(dir, mode);
}

/* --- Configuration (rc.conf) --- */

struct search_config {
    char roots[SEARCH_ROOTS_MAX][PATH_MAX];
    size_t root_count;
    int search_docs; /* 1 = enabled (default), 0 = paused */
};

/* An absolute root (len bytes of raw) without trailing '/', once. */
static void add_root(struct search_config *cfg, const char *raw, size_t len)
{
    while (len > 1 && raw[len - 1] == '/') len--;
    if (len == 0 || raw[0] != '/' || len >= PATH_MAX || cfg->root_count >= SEARCH_ROOTS_MAX) return;
    for (size_t i = 0; i < cfg->root_count; i++) {
        if (strncmp(cfg->roots[i], raw, len) == 0 && cfg->roots[i][len] == '\0') return;
    }
    memcpy(cfg->roots[cfg->root_count], raw, len);
    cfg->roots[cfg->root_count++][len] = '\0';
}

/* search_docs, and search_roots: colon-separated absolute paths, the last
 * line of it winning. */
static void rc_search_setting(const char *name, const char *value, void *arg)
{
    struct search_config *cfg = arg;
    if (strcmp(name, "search_docs") == 0) cfg->search_docs = strcmp(value, "0") != 0;
    if (strcmp(name, "search_roots") != 0) return;
    cfg->root_count = 0;
    for (const char *p = value; *(p += strspn(p, ": \t"));) {
        size_t len = strcspn(p, ":"), n = len;
        while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t')) n--;
        add_root(cfg, p, n);
        p += len;
    }
}

/* --- Directory lists: inotify watches, unwatched directories, the crawl
 * queue --- */

struct dir_entry {
    int     wd;       /* inotify watch, -1 for none */
    int64_t dir_id;   /* the directory's id; in the crawl queue its parent's (0: a root) */
    int64_t mtime;
    dev_t   root_dev; /* the root's device */
    char   *path;
};

struct dir_list {
    struct dir_entry *v;
    size_t n, cap;
};

static struct dir_entry *dir_push(struct dir_list *l, const struct dir_entry *e)
{
    if (l->n == l->cap) {
        size_t ncap = l->cap ? l->cap * 2 : 64;
        struct dir_entry *v = realloc(l->v, ncap * sizeof *v);
        if (!v) return NULL;
        l->v = v; l->cap = ncap;
    }
    char *path = strdup(e->path);
    if (!path) return NULL;
    l->v[l->n] = *e;
    l->v[l->n].path = path;
    return &l->v[l->n++];
}

static struct dir_entry *dir_find(struct dir_list *l, int by_wd, int64_t key)
{
    for (size_t i = 0; i < l->n; i++)
        if ((by_wd ? l->v[i].wd : l->v[i].dir_id) == key) return &l->v[i];
    return NULL;
}

/* Entry i out of l (its inotify watch too, when fd >= 0 and it has one). */
static void dir_drop(struct dir_list *l, size_t i, int fd)
{
    if (fd >= 0 && l->v[i].wd >= 0) inotify_rm_watch(fd, l->v[i].wd);
    free(l->v[i].path);
    l->v[i] = l->v[--l->n];
}

static void dir_clear(struct dir_list *l, int fd)
{
    while (l->n > 0) dir_drop(l, l->n - 1, fd);
    free(l->v);
    *l = (struct dir_list){ 0 };
}

/* Search excludes even device-backed FUSE and explicitly excludes legacy
 * remote and pseudo filesystems. An overlay can be a local root. */
struct blocked_mount_ctx { const char *path; dev_t dev; };

static int on_search_mount(const struct base_mount_entry *e, void *arg)
{
    const struct blocked_mount_ctx *c = arg;
    /* A nested local mount can still require traversing a blocked ancestor. */
    if (c->path ? !strcmp(e->mountpoint, "/") || !base_path_has_prefix(c->path, e->mountpoint)
                : makedev(e->major, e->minor) != c->dev) return 0;
    const char *fs = e->fstype;
    return (base_mount_kind(e) != BASE_MOUNT_LOCAL && strcmp(fs, "overlay") != 0) ||
           !strncmp(fs, "fuse", 4) || !strncmp(fs, "nfs", 3) || !strncmp(fs, "cifs", 4) ||
           !strncmp(fs, "smb", 3) || !strcmp(fs, "sshfs") || !strcmp(fs, "davfs") ||
           !strcmp(fs, "debugfs") || !strcmp(fs, "tracefs");
}

static void mounts_reload(struct base_mounts **mounts)
{
    base_mount_free(*mounts);
    *mounts = base_mount_load(SEARCH_MOUNTINFO_PATH);
    if (!*mounts) say("locachy-searchd: cannot read %s: %m; only the crawl's st_dev boundaries apply",
                      SEARCH_MOUNTINFO_PATH);
}

/* Check the path before touching it; the device check also rejects aliases. */
static int blocked_mount(const struct base_mounts *mounts, const char *path, dev_t dev)
{
    struct blocked_mount_ctx ctx = { path, dev };
    return mounts && base_mount_each(mounts, on_search_mount, &ctx) > 0;
}

/* --- Exclusion rules and file classification --- */

/* Names never indexed: hidden ones (., .., .git, .cache, .local), names with
 * control characters; for directories also node_modules, __pycache__,
 * .local/share/Trash and <root>/Drives (rclone, USB) even before a mount. */
static int skip_name(const struct search_config *cfg, const char *parent, const char *name, int is_dir)
{
    if (!name[0] || name[0] == '.') return 1;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (*p < 0x20u || *p == 0x7Fu) return 1;
    if (!is_dir) return 0;
    size_t plen = strlen(parent);
    if (!strcmp(name, "node_modules") || !strcmp(name, "__pycache__") ||
        (!strcmp(name, "Trash") && plen >= 13 && !strcmp(parent + plen - 13, "/.local/share"))) return 1;
    for (size_t i = 0; !strcmp(name, "Drives") && i < cfg->root_count; i++)
        if (!strcmp(parent, cfg->roots[i])) return 1;
    return 0;
}

/* --- Inotify watches and unwatched directories --- */

struct watch_state {
    int inotify_fd;
    size_t budget;
    struct dir_list watched, unwatched;
};

static void watch_move_prefix(struct watch_state *ws, const char *old_prefix, const char *new_prefix)
{
    struct dir_list *lists[2] = { &ws->watched, &ws->unwatched };
    size_t olen = strlen(old_prefix);
    for (int k = 0; k < 2; k++) {
        for (size_t i = 0; i < lists[k]->n;) {
            char **slot = &lists[k]->v[i].path, buf[PATH_MAX];
            if (!base_path_has_prefix(*slot, old_prefix)) i++;
            else if (!new_prefix) dir_drop(lists[k], i, ws->inotify_fd);
            else {
                if (snprintf(buf, sizeof buf, "%s%s", new_prefix, *slot + olen) < (int)sizeof buf &&
                    strcmp(*slot, buf) != 0) {
                    char *dup = strdup(buf);
                    if (dup) { free(*slot); *slot = dup; }
                }
                i++;
            }
        }
    }
}

/* --- Incremental crawl queue (keeps poll loop responsive to queries) --- */

enum crawl_phase { CRAWL_IDLE, CRAWL_INCREMENTAL, CRAWL_FULL };

struct crawl_queue {
    struct dir_list items; /* taken from head on: dir_id the parent's (0: a root, its path its name) */
    size_t head;
    enum crawl_phase phase; /* Full runs the generation sweep even with an empty queue. */
};

static void crawl_push(struct crawl_queue *cq, int64_t parent_id, dev_t root_dev, const char *path)
{
    struct dir_entry e = { .wd = -1, .dir_id = parent_id, .root_dev = root_dev, .path = (char *)path };
    if (!dir_push(&cq->items, &e))
        say("locachy-searchd: cannot queue directory %s: %s", path, strerror(errno));
    else if (cq->phase == CRAWL_IDLE) cq->phase = CRAWL_INCREMENTAL;
}

/* --- Main daemon state --- */

/* inotify IN_MOVED_FROM waiting for its IN_MOVED_TO (same cookie). */
struct pending_move {
    uint32_t cookie;
    int      is_dir;
    int64_t  item_id;  /* file_id or moved dir_id */
    int64_t  ts_ms;
    char     old_path[PATH_MAX];
};

/* The active locachy-docscan run. */
struct doc_worker {
    struct base_child child;
    int64_t file_id;
    char *buf; /* SEARCH_DOCSCAN_MAX_OUT bytes plus the terminator */
};

struct client_conn {
    int    fd;
    char   inbuf[SEARCH_REQ_LINE_MAX + 1];
    size_t inlen;
};

struct daemon_state {
    struct search_index *idx;
    struct search_config cfg;
    struct base_mounts *mounts;
    struct watch_state ws;
    struct crawl_queue crawl;

    int listen_fd;
    int sweep_tfd; /* 10-minute timerfd only armed when unwatched dirs exist */

    struct client_conn clients[SEARCH_CLIENTS_MAX];
    size_t client_count;

    struct pending_move moves[PENDING_MOVES_MAX];
    size_t move_count;

    /* Deferred transaction batching (~250 ms). */
    int64_t tx_deadline_ms; /* Zero when no deferred transaction is open. */

    /* Pending documents taken from the index, and the extraction worker. */
    struct search_pending_doc doc_queue[SEARCH_DOC_BATCH];
    size_t doc_head;
    int    doc_count; /* Remaining batch; zero refills, -1 waits for an index change. */
    int    doc_paused_bat;
    int64_t next_bat_check_ms;
    struct doc_worker worker;
    pid_t doc_reap; /* An uninterruptible child can outlive the bounded kill wait. */
};

static int ensure_tx(struct daemon_state *ds)
{
    if (!search_index_in_tx(ds->idx)) {
        if (search_index_begin(ds->idx) != SEARCH_OK) {
            say("locachy-searchd: begin tx failed: %s", search_index_errmsg(ds->idx));
            return -1;
        }
        ds->tx_deadline_ms = base_monotonic_ms() + SEARCH_BATCH_MS;
    }
    return 0;
}

static void flush_tx(struct daemon_state *ds)
{
    if (search_index_in_tx(ds->idx) && search_index_commit(ds->idx) != SEARCH_OK) {
        say("locachy-searchd: commit tx failed: %s", search_index_errmsg(ds->idx));
        (void)search_index_rollback(ds->idx);
    }
    ds->tx_deadline_ms = 0;
}

/* Armed only while unwatched directories exist: otherwise zero wakeups. */
static void arm_sweep_timer(struct daemon_state *ds)
{
    struct itimerspec its = { 0 };
    its.it_value.tv_sec = its.it_interval.tv_sec = ds->ws.unwatched.n ? SEARCH_SWEEP_SEC : 0;
    if (ds->sweep_tfd >= 0) (void)timerfd_settime(ds->sweep_tfd, 0, &its, NULL);
}

/* --- Crawl --- */

/* The regular file name (stat st) in directory dir_id, at generation gen. */
static void index_file(struct daemon_state *ds, int64_t dir_id, const char *name, const struct stat *st, int64_t gen)
{
    static const struct { int kind; const char *words; } kinds[] = {
        { SEARCH_KIND_DOC, " pdf docx odt epub " },
        { SEARCH_KIND_TEXT, " txt md markdown rst org srt vtt c h cc cpp cxx hpp hh py sh bash zsh fish conf cfg"
          " ini toml yaml yml json csv tsv xml html htm css tex log rs go js mjs cjs ts tsx jsx java kt kts php rb"
          " pl pm lua sql vim el lisp scm hs ml zig nim awk sed mk cmake diff patch desktop service nix svelte vue"
          " swift m mm s asm /Makefile /Dockerfile /README /LICENSE " },
        { SEARCH_KIND_IMAGE, " png jpg jpeg gif webp bmp svg ico tif tiff heif heic avif jxl raw dng cr2 nef " },
        { SEARCH_KIND_MEDIA, " mp3 flac ogg opus wav m4a aac mp4 mkv webm avi mov m4v mpg mpeg " },
        { SEARCH_KIND_ARCHIVE, " zip tar gz tgz bz2 xz zst 7z rar iso deb rpm pkg " },
    };
    const char *dot = strrchr(name, '.');
    int ext = dot && dot != name && dot[1];
    char word[NAME_MAX + 8];
    int wn = snprintf(word, sizeof word, ext ? " %s " : " /%s ", ext ? dot + 1 : name);
    for (char *p = word; ext && *p; p++) *p = (char)tolower((unsigned char)*p);
    int whole = wn > 2 && (size_t)wn < sizeof word && strcspn(word + 1, " ") == (size_t)wn - 2;
    int kind = SEARCH_KIND_FILE;
    for (size_t i = 0; whole && i < sizeof kinds / sizeof kinds[0]; i++)
        if (strstr(kinds[i].words, word)) { kind = kinds[i].kind; break; }
    int text = kind == SEARCH_KIND_DOC || kind == SEARCH_KIND_TEXT;
    int64_t size = (int64_t)st->st_size;
    int text_state = text && size > 0 && size <= SEARCH_DOCSCAN_MAX_FILE ? SEARCH_TEXT_PENDING : SEARCH_TEXT_SKIPPED;
    if (ensure_tx(ds) != 0) return;
    int64_t id = search_index_upsert_file(ds->idx, dir_id, name, size, (int64_t)st->st_mtime,
                                          kind, gen, text_state);
    if (id <= 0) {
        say("locachy-searchd: cannot index %s: %s", name, search_index_errmsg(ds->idx));
    } else if (text_state == SEARCH_TEXT_PENDING && ds->doc_count < 0) {
        ds->doc_count = 0;
    }
}

/* Each entry of directory path (dir_id in the index, on root_dev): files
 * indexed, subdirectories queued for the crawl. With reconcile (the sweep of
 * an unwatched directory), its rows not seen again are pruned, and a
 * subdirectory already indexed keeps its rows and is not crawled again. The
 * directory's mtime, or -1 when it cannot be opened or read, or is no longer
 * on root_dev. */
static int64_t scan_dir(struct daemon_state *ds, const char *path, dev_t root_dev, int64_t dir_id, int64_t gen,
                        int reconcile)
{
    int dfd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat dst = { 0 };
    DIR *d = NULL;
    /* st_dev again on the open descriptor: no mount swapped in since lstat. */
    if (dfd >= 0 && (fstat(dfd, &dst) != 0 || dst.st_dev != root_dev || !(d = fdopendir(dfd)))) close(dfd);
    if (!d) return -1;
    if (reconcile && search_index_mark_dir_children_stale(ds->idx, dir_id) != SEARCH_OK) {
        say("locachy-searchd: cannot re-check %s: %s", path, search_index_errmsg(ds->idx));
        closedir(d);
        return -1;
    }
    struct dirent *e;
    for (;;) {
        errno = 0;
        if (!(e = readdir(d))) break;
        struct stat st;
        char child[PATH_MAX];
        if (skip_name(&ds->cfg, path, e->d_name, 0) || fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
            st.st_dev != root_dev) {
            continue; /* hidden, gone, or across a mount boundary */
        }
        if (S_ISREG(st.st_mode)) {
            index_file(ds, dir_id, e->d_name, &st, gen);
        } else if (S_ISDIR(st.st_mode) && !skip_name(&ds->cfg, path, e->d_name, 1) &&
                   base_path_join(child, sizeof child, path, e->d_name) == 0 &&
                   !blocked_mount(ds->mounts, child, 0)) {
            int64_t mtime = 0;
            if (reconcile && search_index_find_dir(ds->idx, dir_id, e->d_name, &mtime) > 0) {
                (void)search_index_upsert_dir(ds->idx, dir_id, e->d_name, mtime, gen);
            } else {
                crawl_push(&ds->crawl, dir_id, root_dev, child);
            }
        }
    }
    int read_err = errno;
    if (read_err) say("locachy-searchd: cannot read %s: %s", path, strerror(read_err));
    if (reconcile && !read_err && search_index_prune_dir_stale(ds->idx, dir_id) != SEARCH_OK) {
        say("locachy-searchd: cannot prune %s: %s", path, search_index_errmsg(ds->idx));
    }
    closedir(d);
    return read_err ? -1 : (int64_t)dst.st_mtime;
}

/* A new generation: every root crawled again from scratch, watches and the
 * mount table rebuilt; when the crawl drains, rows of older generations
 * (roots no longer configured included) are swept. */
static void start_full_crawl(struct daemon_state *ds)
{
    dir_clear(&ds->crawl.items, -1);
    ds->crawl.head = 0;
    ds->crawl.phase = CRAWL_IDLE;
    mounts_reload(&ds->mounts);
    dir_clear(&ds->ws.watched, ds->ws.inotify_fd);
    dir_clear(&ds->ws.unwatched, -1);
    long long v = 0;
    size_t max_w = (base_read_ll(SEARCH_MAX_WATCHES_PATH, &v) == 0 && v > 0) ? (size_t)(v / 2) : SEARCH_WATCH_DEFAULT_MAX;
    ds->ws.budget = max_w < SEARCH_WATCH_MIN_BUDGET ? SEARCH_WATCH_MIN_BUDGET : max_w;
    arm_sweep_timer(ds);

    if (ensure_tx(ds) != 0) return;
    if (search_index_next_gen(ds->idx) <= 0) {
        say("locachy-searchd: cannot start a crawl: %s", search_index_errmsg(ds->idx));
        return;
    }
    ds->crawl.phase = CRAWL_FULL;

    for (size_t i = 0; i < ds->cfg.root_count; i++) {
        const char *root = ds->cfg.roots[i];
        struct stat st;
        if (blocked_mount(ds->mounts, root, 0)) {
            say("locachy-searchd: skipping blocked mount root: %s", root);
        } else if (lstat(root, &st) != 0) {
            say("locachy-searchd: skipping root %s: %s", root, strerror(errno));
        } else if (!S_ISDIR(st.st_mode)) {
            say("locachy-searchd: skipping root %s: not a directory", root);
        } else if (blocked_mount(ds->mounts, NULL, st.st_dev)) {
            say("locachy-searchd: skipping blocked mount device for root: %s", root);
        } else {
            crawl_push(&ds->crawl, 0, st.st_dev, root);
        }
    }
}

/* --- inotify and pending moves --- */

static void drop_indexed(struct daemon_state *ds, int is_dir, int64_t id, const char *path)
{
    if (ensure_tx(ds) == 0 && (is_dir ? search_index_delete_subtree(ds->idx, id)
                                      : search_index_delete_file(ds->idx, id)) != SEARCH_OK)
        say("locachy-searchd: cannot drop %s: %s", path, search_index_errmsg(ds->idx));
}

static void forget_move(struct daemon_state *ds, size_t i)
{
    struct pending_move pm = ds->moves[i];
    ds->moves[i] = ds->moves[--ds->move_count];
    drop_indexed(ds, pm.is_dir, pm.item_id, pm.old_path);
    if (pm.is_dir) watch_move_prefix(&ds->ws, pm.old_path, NULL);
}

static void handle_inotify_event(const struct inotify_event *ev, void *arg)
{
    struct daemon_state *ds = arg;
    if (ev->mask & IN_Q_OVERFLOW) {
        say("locachy-searchd: inotify queue overflow; starting a full crawl");
        start_full_crawl(ds);
        return;
    }
    struct dir_entry *w = dir_find(&ds->ws.watched, 1, ev->wd);
    if (!w) return;
    int64_t dir_id = w->dir_id;
    dev_t root_dev = w->root_dev;
    char dir_path[PATH_MAX], full[PATH_MAX];
    snprintf(dir_path, sizeof dir_path, "%s", w->path);

    if (ev->mask & (IN_IGNORED | IN_DELETE_SELF)) {
        dir_drop(&ds->ws.watched, (size_t)(w - ds->ws.watched.v), ev->mask & IN_IGNORED ? -1 : ds->ws.inotify_fd);
        if (!(ev->mask & IN_DELETE_SELF)) return;
        watch_move_prefix(&ds->ws, dir_path, NULL);
        drop_indexed(ds, 1, dir_id, dir_path);
        return;
    }

    if (ev->len == 0 || !ev->name[0] || base_path_join(full, sizeof full, dir_path, ev->name) != 0) return;
    const char *name = ev->name;
    int is_dir = (ev->mask & IN_ISDIR) != 0;
    uint32_t mask = ev->mask;
    int64_t gen = search_index_current_gen(ds->idx);
    if (gen <= 0) gen = 1;

    if (mask & (IN_MOVED_FROM | IN_DELETE)) {
        int64_t id = is_dir ? search_index_find_dir(ds->idx, dir_id, name, NULL)
                            : search_index_find_file(ds->idx, dir_id, name);
        if (id < 0 && id != SEARCH_ERR_NOTFOUND)
            say("locachy-searchd: cannot look up %s: %s", name, search_index_errmsg(ds->idx));
        if (id > 0 && (mask & IN_MOVED_FROM)) {
            if (ds->move_count >= PENDING_MOVES_MAX) {
                size_t oldest = 0;
                for (size_t i = 1; i < ds->move_count; i++)
                    if (ds->moves[i].ts_ms < ds->moves[oldest].ts_ms) oldest = i;
                forget_move(ds, oldest);
            }
            struct pending_move *pm = &ds->moves[ds->move_count++];
            *pm = (struct pending_move){ .cookie = ev->cookie, .is_dir = is_dir,
                                         .item_id = id, .ts_ms = base_monotonic_ms() };
            snprintf(pm->old_path, sizeof pm->old_path, "%s", full);
        } else if (id > 0) {
            drop_indexed(ds, is_dir, id, full);
        }
        if (is_dir && (mask & IN_DELETE)) watch_move_prefix(&ds->ws, full, NULL);
        return;
    }

    if ((mask & IN_MOVED_TO) && ev->cookie != 0) {
        size_t mi = 0;
        while (mi < ds->move_count && ds->moves[mi].cookie != ev->cookie) mi++;
        if (mi < ds->move_count) {
            struct pending_move pm = ds->moves[mi];
            ds->moves[mi] = ds->moves[--ds->move_count];
            int keep = !skip_name(&ds->cfg, dir_path, name, pm.is_dir);
            if (!keep) drop_indexed(ds, pm.is_dir, pm.item_id, pm.old_path);
            else if (ensure_tx(ds) == 0 && (pm.is_dir ? search_index_move_dir(ds->idx, pm.item_id, dir_id, name)
                                                      : search_index_move_file(ds->idx, pm.item_id, dir_id, name)) != SEARCH_OK)
                say("locachy-searchd: cannot move %s to %s: %s", pm.old_path, full, search_index_errmsg(ds->idx));
            if (pm.is_dir) watch_move_prefix(&ds->ws, pm.old_path, keep ? full : NULL);
            return;
        }
    }

    struct stat st;
    if (is_dir) {
        if ((mask & (IN_CREATE | IN_MOVED_TO)) && !skip_name(&ds->cfg, dir_path, name, 1) &&
            !blocked_mount(ds->mounts, full, 0))
            crawl_push(&ds->crawl, dir_id, root_dev, full);
    } else if ((mask & (IN_CREATE | IN_MOVED_TO | IN_CLOSE_WRITE | IN_ATTRIB)) && !skip_name(&ds->cfg, dir_path, name, 0) &&
               lstat(full, &st) == 0 && S_ISREG(st.st_mode) && st.st_dev == root_dev) {
        index_file(ds, dir_id, name, &st, gen);
    }
}

/* --- Document text extraction (locachy-docscan, one file at a time) --- */

static void skip_doc(struct daemon_state *ds, int64_t file_id)
{
    if (ensure_tx(ds) == 0 && search_index_clear_text(ds->idx, file_id, SEARCH_TEXT_SKIPPED) != SEARCH_OK) {
        say("locachy-searchd: cannot update the text state of file %lld: %s", (long long)file_id,
            search_index_errmsg(ds->idx));
    }
}

static void worker_end(struct daemon_state *ds, int keep_text)
{
    struct doc_worker *w = &ds->worker;
    if (!keep_text && w->file_id > 0) skip_doc(ds, w->file_id);
    base_child_close(&w->child);
    if (!w->child.reaped) ds->doc_reap = w->child.pid;
    free(w->buf);
    *w = (struct doc_worker){ 0 };
}

enum doc_readiness { DOC_IDLE, DOC_PAUSED, DOC_READY, DOC_RUNNING };

static enum doc_readiness doc_state(const struct daemon_state *ds)
{
    if (ds->worker.child.pid > 0) return DOC_RUNNING;
    if (!ds->cfg.search_docs || ds->doc_count < 0 || ds->doc_reap > 0) return DOC_IDLE;
    return ds->doc_paused_bat ? DOC_PAUSED : DOC_READY;
}

/* --- Query socket (tools/SEARCH.md, "Query socket protocol") --- */

/* len bytes to a client; a client that takes nothing for 2 s fails. 0, or -1. */
static int client_write(int fd, const char *buf, size_t len)
{
    for (size_t sent = 0; sent < len;) {
        ssize_t n = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
        struct pollfd p = { .fd = fd, .events = POLLOUT };
        if (n >= 0) {
            sent += (size_t)n;
        } else if (errno != EINTR && ((errno != EAGAIN && errno != EWOULDBLOCK) || poll(&p, 1, 2000) <= 0)) {
            return -1;
        }
    }
    return 0;
}

struct query_ctx { struct daemon_state *ds; struct client_conn *conn; };

/* One request line: "S" (the status line), or "Q <names|content|all> <query>"
 * (the status line, layer 1 rows, then layer 2 rows, at most
 * SEARCH_MAX_RESULTS in all); every reply ends with "E", alone for a bad
 * request. Hits gone from disk leave the index after the reply. */
static int handle_query_line(const char *line, size_t len, void *arg)
{
    const struct query_ctx *ctx = arg;
    struct daemon_state *ds = ctx->ds;
    int fd = ctx->conn->fd;
    if (len && line[len - 1] == '\r') ctx->conn->inbuf[--len] = '\0';
    static const struct { const char *name; int layers; } scopes[] = { { "names", 1 }, { "content", 2 }, { "all", 3 } };
    const char *sp = len >= 4 && len <= SEARCH_REQ_LINE_MAX && line[0] == 'Q' && line[1] == ' ' ? strchr(line + 2, ' ') : NULL;
    size_t slen = sp ? (size_t)(sp - line - 2) : 0;
    int layers = 0;
    for (size_t i = 0; slen && i < sizeof scopes / sizeof scopes[0]; i++) {
        if (strlen(scopes[i].name) == slen && memcmp(line + 2, scopes[i].name, slen) == 0) layers = scopes[i].layers;
    }
    const char *query = sp ? sp + 1 : "";
    int is_status = (len == 1 && line[0] == 'S');
    int is_query = !is_status && layers && query[0] && strlen(query) <= SEARCH_QUERY_MAX;
    struct search_hit *hits = is_query ? malloc(SEARCH_MAX_RESULTS * sizeof *hits) : NULL;
    if (is_query && !hits) {
        say("locachy-searchd: no memory for the results of a query");
    } else if (is_status || is_query) {
        if (is_query && ds->tx_deadline_ms) flush_tx(ds); /* the reply reflects every change seen so far */
        int64_t files = 0, docs = 0;
        if (search_index_counts(ds->idx, &files, &docs) != SEARCH_OK) {
            say("locachy-searchd: cannot count the index: %s", search_index_errmsg(ds->idx));
        } else {
            char sline[160];
            int sn = snprintf(sline, sizeof sline, "STATUS files=%lld docs=%lld indexing=%d docs_mode=%s\n",
                              (long long)files, (long long)docs,
                              ds->crawl.phase != CRAWL_IDLE || doc_state(ds) >= DOC_READY,
                              !ds->cfg.search_docs ? "off" : ds->doc_paused_bat ? "paused" : "on");
            (void)client_write(fd, sline, (size_t)sn);
        }
        if (is_query) {
            int64_t gone[2 * SEARCH_GHOST_TOP_N];
            size_t ngone = 0, sent = 0;
            for (int layer = 1; layer <= 2 && sent < SEARCH_MAX_RESULTS; layer++) {
                if (!(layers & layer)) continue;
                size_t count = 0, dropped = 0;
                int rc = layer == 1
                    ? search_index_query_names(ds->idx, query, SEARCH_MAX_RESULTS - sent, hits, &count)
                    : search_index_query_content(ds->idx, query, SEARCH_MAX_RESULTS - sent, hits, &count);
                if (rc != SEARCH_OK) {
                    if (rc != SEARCH_ERR_INVAL)
                        say("locachy-searchd: layer %d query failed: %s", layer, search_index_errmsg(ds->idx));
                    continue;
                }
                (void)search_index_filter_ghosts(hits, &count, SEARCH_GHOST_TOP_N,
                                                 gone + ngone, SEARCH_GHOST_TOP_N, &dropped);
                ngone += dropped;
                char rline[SEARCH_PATH_MAX + SEARCH_NAME_MAX + SEARCH_SNIPPET_MAX + 64];
                for (size_t i = 0; i < count; i++) {
                    int n = snprintf(rline, sizeof rline, "R %d %s\t%s\t%s\t%s\n",
                                     hits[i].layer, search_kind_name(hits[i].kind),
                                     hits[i].path, hits[i].name, hits[i].snippet);
                    if (n > 0 && (size_t)n < sizeof rline && client_write(fd, rline, (size_t)n) != 0) break;
                }
                sent += count;
            }
            free(hits);
            (void)client_write(fd, "E\n", 2);
            for (size_t i = 0; i < ngone; i++) {
                if (ensure_tx(ds) == 0 && search_index_delete_file(ds->idx, gone[i]) != SEARCH_OK) {
                    say("locachy-searchd: cannot drop file %lld: %s", (long long)gone[i], search_index_errmsg(ds->idx));
                }
            }
            return 0;
        }
    }
    (void)client_write(fd, "E\n", 2);
    return 0;
}

/* --- Poll loop --- */

int main(void)
{
    sigset_t sigmask;
    sigemptyset(&sigmask);
    sigaddset(&sigmask, SIGTERM); sigaddset(&sigmask, SIGINT);
    sigaddset(&sigmask, SIGHUP);  sigaddset(&sigmask, SIGCHLD);
    int sig_fd = sigprocmask(SIG_BLOCK, &sigmask, NULL) == 0 ? signalfd(-1, &sigmask, SFD_NONBLOCK | SFD_CLOEXEC) : -1;
    if (sig_fd < 0) { say("locachy-searchd: signalfd failed: %s", strerror(errno)); return 1; }
    signal(SIGPIPE, SIG_DFL); /* Client writes use MSG_NOSIGNAL; docscan inherits the default. */

    /* nice 19 and IOPRIO_CLASS_IDLE: indexing yields the CPU and the disk to everything else. */
    errno = 0;
    if (setpriority(PRIO_PROCESS, 0, 19) != 0 && errno != 0)
        say("locachy-searchd: setpriority(19) failed: %s", strerror(errno));
#ifdef SYS_ioprio_set
    if (syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS, 0, IOPRIO_CLASS_IDLE_VALUE) != 0)
        say("locachy-searchd: ioprio_set(IDLE) failed: %s", strerror(errno));
#endif

    const char *db_path = getenv("LOCACHY_SEARCH_DB");
    if (!db_path || !db_path[0]) db_path = SEARCH_DB_PATH;
    const char *sock_path = getenv("LOCACHY_SEARCH_SOCK");
    if (!sock_path || !sock_path[0]) sock_path = SEARCH_SOCK_PATH;
    if (mkdir_parents(db_path, 0750) != 0) {
        say("locachy-searchd: cannot create the directory of %s: %s", db_path, strerror(errno));
        return 1;
    }

    static struct daemon_state ds;
    ds.ws.inotify_fd = ds.listen_fd = ds.sweep_tfd = -1;
    int rc = search_index_open(db_path, &ds.idx);
    if (rc != SEARCH_OK) {
        say("locachy-searchd: cannot open the index %s: %s", db_path,
            rc == SEARCH_ERR_SCHEMA ? "another schema version or not a search index; move it away to rebuild"
            : rc == SEARCH_ERR_SQLITE ? "SQLite error, or SQLite older than 3.43" : "invalid path or no memory");
        return 1;
    }
    ds.ws.inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ds.ws.inotify_fd < 0)
        say("locachy-searchd: inotify_init1 failed: %s; every directory is re-checked every %d minutes instead",
            strerror(errno), SEARCH_SWEEP_SEC / 60);
    ds.sweep_tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (ds.sweep_tfd < 0)
        say("locachy-searchd: timerfd_create failed: %s; directories beyond the watch budget are not re-checked",
            strerror(errno));
    if (mkdir_parents(sock_path, 0755) != 0 ||
        (ds.listen_fd = base_unix_listen(sock_path, SOCK_STREAM | SOCK_NONBLOCK, 0666)) < 0) {
        say("locachy-searchd: cannot listen on %s: %s", sock_path, strerror(errno));
        search_index_close(ds.idx);
        return 1;
    }

    int stop = 0, reload = 1, status = 0;
    while (!stop) {
        if (reload) {
            reload = 0;
            memset(&ds.cfg, 0, sizeof ds.cfg);
            ds.cfg.search_docs = 1;
            errno = 0;
            if (rc_read(rc_search_setting, &ds.cfg) < 0 && errno != ENOENT) {
                say("locachy-searchd: cannot read %s: %s; using the defaults (search_docs on, the user's home)",
                    RC_CONF, strerror(errno));
            }
            struct passwd *pw = ds.cfg.root_count ? NULL : getpwuid((uid_t)SEARCH_USER_UID);
            if (pw && pw->pw_dir) add_root(&ds.cfg, pw->pw_dir, strlen(pw->pw_dir));
            ds.next_bat_check_ms = 0;
            start_full_crawl(&ds);
        }
        int64_t now = base_monotonic_ms();
        for (size_t i = 0; i < ds.move_count;) {
            if (now - ds.moves[i].ts_ms >= SEARCH_BATCH_MS) forget_move(&ds, i);
            else i++;
        }
        if (ds.tx_deadline_ms && now >= ds.tx_deadline_ms) flush_tx(&ds);
        if (ds.crawl.phase != CRAWL_IDLE) {
            struct crawl_queue *cq = &ds.crawl;
            struct dir_list *cl = &cq->items;
            int drained = 0;
            for (int i = 0; i < SEARCH_CRAWL_SLICE_DIRS; i++) {
                if (cq->head >= cl->n) { drained = 1; break; }
                struct dir_entry item = cl->v[cq->head];
                cl->v[cq->head++].path = NULL;
                if (cq->head == cl->n) {
                    cq->head = cl->n = 0;
                } else if (cq->head >= 1024 && cq->head * 2 >= cl->n) {
                    cl->n -= cq->head;
                    memmove(cl->v, cl->v + cq->head, cl->n * sizeof *cl->v);
                    cq->head = 0;
                }
                struct stat st;
                if (!blocked_mount(ds.mounts, item.path, 0) && lstat(item.path, &st) == 0 && S_ISDIR(st.st_mode) &&
                    st.st_dev == item.root_dev && !blocked_mount(ds.mounts, NULL, st.st_dev) && ensure_tx(&ds) == 0) {
                    const char *name = item.dir_id == 0 ? item.path : strrchr(item.path, '/') + 1;
                    int64_t gen = search_index_current_gen(ds.idx);
                    if (gen <= 0) gen = 1;
                    int64_t dir_id = search_index_upsert_dir(ds.idx, item.dir_id, name, (int64_t)st.st_mtime, gen);
                    if (dir_id <= 0) {
                        say("locachy-searchd: cannot index %s: %s", item.path, search_index_errmsg(ds.idx));
                    } else {
                        struct watch_state *ws = &ds.ws;
                        struct dir_entry we = { .wd = -1, .dir_id = dir_id, .mtime = (int64_t)st.st_mtime,
                                                .root_dev = item.root_dev, .path = item.path };
                        struct dir_entry *w = dir_find(&ws->watched, 0, dir_id);
                        if (!w && ws->inotify_fd >= 0 && ws->watched.n < ws->budget) {
                            we.wd = inotify_add_watch(ws->inotify_fd, item.path, IN_CREATE | IN_DELETE |
                                                      IN_CLOSE_WRITE | IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF |
                                                      IN_MOVE_SELF | IN_ATTRIB | IN_ONLYDIR | IN_DONT_FOLLOW);
                            w = we.wd >= 0 ? dir_find(&ws->watched, 1, we.wd) : NULL;
                            if (we.wd >= 0 && !w && !(w = dir_push(&ws->watched, &we)))
                                inotify_rm_watch(ws->inotify_fd, we.wd);
                        }
                        if (w) {
                            w->dir_id = dir_id;
                            w->root_dev = item.root_dev;
                        } else {
                            we.wd = -1;
                            w = dir_find(&ws->unwatched, 0, dir_id);
                            if (w) w->mtime = (int64_t)st.st_mtime;
                            else (void)dir_push(&ws->unwatched, &we);
                        }
                        if (w && strcmp(w->path, item.path) != 0) {
                            char *dup = strdup(item.path);
                            if (dup) { free(w->path); w->path = dup; }
                        }
                        (void)scan_dir(&ds, item.path, item.root_dev, dir_id, gen, 0);
                    }
                }
                free(item.path);
            }
            if (drained) {
                if (cq->phase == CRAWL_FULL && ensure_tx(&ds) == 0) {
                    int64_t df = 0, dd = 0;
                    if (search_index_sweep_gen(ds.idx, search_index_current_gen(ds.idx), &df, &dd) != SEARCH_OK)
                        say("locachy-searchd: generation sweep failed: %s", search_index_errmsg(ds.idx));
                    flush_tx(&ds);
                    if ((df > 0 || dd > 0) &&
                        search_index_incremental_vacuum(ds.idx, SEARCH_VACUUM_PAGES) != SEARCH_OK)
                        say("locachy-searchd: incremental vacuum failed: %s", search_index_errmsg(ds.idx));
                    if (ds.doc_count < 0) ds.doc_count = 0;
                }
                cq->phase = CRAWL_IDLE;
                arm_sweep_timer(&ds);
            }
        }
        if (ds.crawl.phase == CRAWL_IDLE && ds.cfg.search_docs && doc_state(&ds) != DOC_RUNNING) {
            static int missing_said;
            if (now >= ds.next_bat_check_ms) {
                struct power_supply_snapshot ps;
                ds.doc_paused_bat = power_supply_snapshot(NULL, POWER_SCAN_PACKS, &ps, NULL, NULL) >= 0 &&
                                    ps.ac.system != POWER_AC_ONLINE && ps.max_raw_capacity >= 0 &&
                                    ps.max_raw_capacity < 20;
                ds.next_bat_check_ms = now + SEARCH_BATTERY_POLL_SEC * 1000;
            }
            if (doc_state(&ds) == DOC_READY) {
                if (ds.doc_count == 0) {
                    size_t got = 0;
                    if (search_index_next_pending_docs(ds.idx, ds.doc_queue, SEARCH_DOC_BATCH, &got) != SEARCH_OK)
                        say("locachy-searchd: cannot read pending documents: %s; extraction waits for the next change",
                            search_index_errmsg(ds.idx));
                    if (!got) ds.doc_count = -1;
                    else { ds.doc_head = 0; ds.doc_count = (int)got; }
                }
                if (ds.doc_count > 0) {
                    const char *bin = getenv("LOCACHY_DOCSCAN_BIN");
                    if (!bin || !bin[0]) bin = SEARCH_DOCSCAN_BIN;
                    if (access(bin, X_OK) != 0) {
                        if (!missing_said)
                            say("locachy-searchd: %s: %s; document text extraction waits until it is installed",
                                bin, strerror(errno));
                        missing_said = 1;
                        ds.doc_count = -1;
                    } else {
                        missing_said = 0;
                        while (ds.doc_count > 0) {
                            const struct search_pending_doc *job = &ds.doc_queue[ds.doc_head++];
                            ds.doc_count--;
                            struct stat st;
                            if (lstat(job->path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
                                st.st_size > SEARCH_DOCSCAN_MAX_FILE) {
                                skip_doc(&ds, job->file_id);
                                continue;
                            }
                            char *buf = malloc(SEARCH_DOCSCAN_MAX_OUT + 1);
                            sigset_t empty;
                            sigemptyset(&empty);
                            char *const argv[] = { (char *)bin, (char *)job->path, NULL };
                            struct base_deadline deadline = { CLOCK_MONOTONIC, now + SEARCH_DOCSCAN_TIMEOUT_MS };
                            struct base_child_spec spec = { .path = bin, .argv = argv, .mask = &empty,
                                .flags = BASE_CHILD_DEFAULT_NULL | BASE_CHILD_CLOSE_FDS | BASE_CHILD_GROUP,
                                .out = { .buf = buf, .cap = SEARCH_DOCSCAN_MAX_OUT + 1 }, .deadline = &deadline };
                            if (!buf || base_child_start(&ds.worker.child, &spec) < 0) {
                                say("locachy-searchd: cannot start %s: %s; extraction waits for the next change",
                                    bin, strerror(errno));
                                free(buf);
                                ds.doc_count = -1;
                                break;
                            }
                            ds.worker.file_id = job->file_id;
                            ds.worker.buf = buf;
                            break;
                        }
                    }
                }
            }
        }

        /* Fixed event sources, then clients and the extraction worker. */
        enum { FIXED_FDS = 4 };
        struct pollfd pfds[FIXED_FDS + SEARCH_CLIENTS_MAX + BASE_CHILD_POLL_MAX] = {
            { sig_fd, POLLIN, 0 }, { ds.listen_fd, POLLIN, 0 },
            { ds.ws.inotify_fd, POLLIN, 0 }, { ds.sweep_tfd, POLLIN, 0 },
        };
        size_t polled_clients = ds.client_count;
        for (size_t i = 0; i < polled_clients; i++)
            pfds[FIXED_FDS + i] = (struct pollfd){ .fd = ds.clients[i].fd, .events = POLLIN };
        struct pollfd *child_fds = pfds + FIXED_FDS + polled_clients;
        size_t nchild = 0;

        /* 0 while a crawl slice or extraction waits; else nearest deadline; -1 when idle. */
        int timeout = -1;
        enum doc_readiness dstate = doc_state(&ds);
        if (ds.crawl.phase != CRAWL_IDLE || dstate == DOC_READY) {
            timeout = 0;
        } else {
            int64_t dl = INT64_MAX;
            if (ds.tx_deadline_ms && ds.tx_deadline_ms < dl) dl = ds.tx_deadline_ms;
            for (size_t i = 0; i < ds.move_count; i++) {
                int64_t m = ds.moves[i].ts_ms + SEARCH_BATCH_MS;
                if (m < dl) dl = m;
            }
            if (dstate == DOC_PAUSED && ds.next_bat_check_ms < dl) dl = ds.next_bat_check_ms;
            if (dl < INT64_MAX) {
                int64_t pnow = base_monotonic_ms();
                int64_t rem = dl > pnow ? dl - pnow : 0;
                timeout = rem > INT_MAX ? INT_MAX : (int)rem;
            }
        }
        if (ds.worker.child.pid > 0) {
            int child_timeout;
            nchild = base_child_pollfds(&ds.worker.child, child_fds, &child_timeout);
            if (timeout < 0 || child_timeout < timeout) timeout = child_timeout;
        }
        int pr = poll(pfds, FIXED_FDS + polled_clients + nchild, timeout);
        if (pr < 0 && errno == EINTR) continue;
        if (pr < 0) {
            say("locachy-searchd: poll failed: %s", strerror(errno));
            status = 1;
            break;
        }
        if (pfds[0].revents & POLLIN) {
            struct signalfd_siginfo ssi;
            while (read(sig_fd, &ssi, sizeof ssi) == (ssize_t)sizeof ssi) {
                if (ssi.ssi_signo == SIGTERM || ssi.ssi_signo == SIGINT) stop = 1;
                if (ssi.ssi_signo == SIGHUP) reload = 1;
            }
        }
        if (stop) break;
        if (ds.doc_reap > 0) {
            pid_t done;
            do { done = waitpid(ds.doc_reap, NULL, WNOHANG); } while (done < 0 && errno == EINTR);
            if (done > 0 || (done < 0 && errno == ECHILD)) ds.doc_reap = 0;
        }
        if ((pfds[2].revents & POLLIN) &&
            base_inotify_drain(ds.ws.inotify_fd, 8, handle_inotify_event, &ds) < 0)
            say("locachy-searchd: reading inotify events failed: %s", strerror(errno));
        if (pfds[3].revents & POLLIN) {
            uint64_t ticks;
            while (read(ds.sweep_tfd, &ticks, sizeof ticks) > 0) {
            }
            /* 10-minute check of directories beyond the watch budget. */
            mounts_reload(&ds.mounts);
            int64_t gen = search_index_current_gen(ds.idx);
            if (gen <= 0) gen = 1;
            for (size_t i = 0; i < ds.ws.unwatched.n;) {
                struct dir_entry *ue = &ds.ws.unwatched.v[i];
                struct stat st;
                if (blocked_mount(ds.mounts, ue->path, 0) || lstat(ue->path, &st) != 0 ||
                    !S_ISDIR(st.st_mode) || st.st_dev != ue->root_dev) {
                    drop_indexed(&ds, 1, ue->dir_id, ue->path);
                    dir_drop(&ds.ws.unwatched, i, -1);
                    continue;
                }
                if ((int64_t)st.st_mtime != ue->mtime && ensure_tx(&ds) == 0) {
                    int64_t mtime = scan_dir(&ds, ue->path, ue->root_dev, ue->dir_id, gen, 1);
                    if (mtime >= 0) ue->mtime = mtime;
                }
                i++;
            }
            arm_sweep_timer(&ds);
        }
        if (ds.worker.child.pid > 0) {
            struct doc_worker *w = &ds.worker;
            int wrc = base_child_step(&w->child, child_fds, nchild);
            if (wrc) {
                if (wrc < 0) say("locachy-searchd: locachy-docscan failed on file %lld: %m", (long long)w->file_id);
                int ok = wrc > 0 && WIFEXITED(w->child.status) && WEXITSTATUS(w->child.status) == 0 &&
                         w->child.out_len > 0 && ensure_tx(&ds) == 0;
                if (ok && search_index_set_text(ds.idx, w->file_id, w->buf, w->child.out_len) != SEARCH_OK) {
                    say("locachy-searchd: cannot store the text of file %lld: %s",
                        (long long)w->file_id, search_index_errmsg(ds.idx));
                    ok = 0;
                }
                worker_end(&ds, ok);
            }
        }
        /* Clients from the last one down, so swap-remove keeps the rest in place. */
        for (size_t k = polled_clients; k > 0; k--) {
            size_t ci = k - 1;
            if (!(pfds[FIXED_FDS + ci].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            struct client_conn *c = &ds.clients[ci];
            char tmp[512];
            ssize_t n = recv(c->fd, tmp, sizeof tmp, 0);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
            struct query_ctx ctx = { &ds, c };
            struct base_lines lines = { .buf = c->inbuf, .cap = sizeof c->inbuf, .len = c->inlen,
                                       .flags = BASE_LINES_LF, .line = handle_query_line, .arg = &ctx };
            if (n <= 0) {
                base_lines_finish(&lines); /* A partial request at EOF gets no reply. */
            } else {
                const char *nul = memchr(tmp, '\0', (size_t)n);
                if (base_lines_feed(&lines, tmp, nul ? (size_t)(nul - tmp) : (size_t)n) == 0 && !nul) {
                    c->inlen = lines.len;
                    continue;
                }
                (void)client_write(c->fd, "E\n", 2);
            }
            close(ds.clients[ci].fd);
            ds.clients[ci] = ds.clients[--ds.client_count];
        }
        if (pfds[1].revents & POLLIN) {
            for (;;) {
                int cfd = accept4(ds.listen_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
                if (cfd < 0) {
                    if (errno == EINTR) continue;
                    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != ECONNABORTED)
                        say("locachy-searchd: accept failed: %s", strerror(errno));
                    break;
                }
                /* UID only: base_unix_peer also requires a live process in cgroup v2. */
                struct ucred cred;
                socklen_t clen = sizeof cred;
                if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0 ||
                    (cred.uid != 0 && cred.uid != (uid_t)SEARCH_USER_UID) || ds.client_count >= SEARCH_CLIENTS_MAX) {
                    close(cfd);
                    continue;
                }
                ds.clients[ds.client_count++] = (struct client_conn){ .fd = cfd };
            }
        }
    }

    if (ds.worker.child.pid > 0) {
        base_child_terminate(&ds.worker.child);
        worker_end(&ds, 0);
    }
    flush_tx(&ds);
    for (size_t i = 0; i < ds.client_count; i++) close(ds.clients[i].fd);
    close(ds.listen_fd);
    (void)unlink(sock_path);
    close(sig_fd);
    if (ds.sweep_tfd >= 0) close(ds.sweep_tfd);
    dir_clear(&ds.ws.watched, ds.ws.inotify_fd);
    dir_clear(&ds.ws.unwatched, -1);
    if (ds.ws.inotify_fd >= 0) close(ds.ws.inotify_fd);
    dir_clear(&ds.crawl.items, -1);
    base_mount_free(ds.mounts);
    search_index_close(ds.idx);
    return status;
}
