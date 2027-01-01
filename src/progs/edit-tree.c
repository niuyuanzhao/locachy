/*
 * edit's projects (edit-tree.h), as Kate's Projects plugin has them
 * (addons/project/kateprojectplugin.cpp, kateprojectworker.cpp): a file's
 * project is an open one above it, else the nearest folder above it under
 * version control (.git, .svn, .hg: Kate's automatic repositories, on by
 * default), else (LOCachy's plan) the file's own folder. A git project's
 * files are git's: git ls-files of what it tracks (with submodules) and of
 * what is new and not ignored, run as the user; other projects show their
 * folders, without hidden files, each folder read when it is opened.
 * Folders come first, then files, each by name without regard to case.
 * Everything is read with the user's permissions.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base.h"
#include "edit-file.h"
#include "edit-tree.h"
#include "exec.h"
#include "file-io.h"

#ifndef EDIT_GIT
#define EDIT_GIT "/usr/bin/git"
#endif
#define MAX_PROJECTS 32

static struct project *projects[MAX_PROJECTS];
static int nprojects;
static int project_fd = -1;

int projects_poll_fd(void)
{
    if (project_fd < 0) project_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    return project_fd;
}

static void watch_folder(const char *path)
{
    int fd = projects_poll_fd();
    if (fd >= 0) inotify_add_watch(fd, path, IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
                                             IN_DELETE_SELF | IN_MOVE_SELF | IN_ATTRIB);
}

static struct node *new_node(struct node *parent, const char *name, size_t len, int dir)
{
    struct node *n = calloc(1, sizeof *n);
    if (!n) return NULL;
    if (!(n->name = strndup(name, len))) { int error = errno; free(n); errno = error; return NULL; }
    n->dir = dir; n->parent = parent;
    if (parent) {
        if (!base_grow(&parent->kids, &parent->capacity, (size_t)parent->nkids + 1, sizeof *parent->kids)) {
            int error = errno;
            free(n->name); free(n); errno = error; return NULL;
        }
        parent->kids[parent->nkids++] = n;
    }
    return n;
}

/* A detached node may be a stack snapshot, or a live folder being refreshed. */
static void node_clear(struct node *n, int keep_node)
{
    if (!n) return;
    for (int i = 0; i < n->nkids; i++) node_clear(n->kids[i], 0);
    free(n->kids);
    if (keep_node) { n->kids = NULL; n->nkids = n->capacity = 0; }
    else { free(n->name); free(n); }
}

void projects_free(void)
{
    for (int i = 0; i < nprojects; i++) {
        node_clear(projects[i]->top, 0);
        free(projects[i]);
    }
    nprojects = 0;
    base_close(project_fd);
    project_fd = -1;
}

static int by_kind_and_name(const void *a, const void *b)
{
    const struct node *x = *(struct node *const *)a, *y = *(struct node *const *)b;
    return x->dir != y->dir ? y->dir - x->dir : strcasecmp(x->name, y->name);
}

static void sort_tree(struct node *n)
{
    if (n->nkids > 1) qsort(n->kids, (size_t)n->nkids, sizeof *n->kids, by_kind_and_name);
    for (int i = 0; i < n->nkids; i++) if (n->kids[i]->dir) sort_tree(n->kids[i]);
}

void node_path(const struct project *p, const struct node *n, char *out, size_t size)
{
    if (!n || !n->parent) { base_copy_z(out, size, p->root); return; }
    char up[PATH_MAX];
    node_path(p, n->parent, up, sizeof up);
    if (base_path_join(out, size, up, n->name) < 0) out[0] = '\0';
}

/* Read a folder's folders and regular files into n's children. With p set,
 * derive the path from n, enter user credentials, watch it, and mark loaded;
 * otherwise read path under the caller's existing user credentials. */
static int read_folder(struct project *p, struct node *n, const char *path)
{
    char buf[PATH_MAX];
    int entered = 0;
    if (p) {
        node_path(p, n, buf, sizeof buf);
        path = buf;
        if ((entered = base_user_enter()) < 0) return -1;
    }
    DIR *d = opendir(path);
    int error = d ? 0 : errno, skipped = 0;
    if (d && p) watch_folder(path);
    while (d) {
        errno = 0;
        const struct dirent *e = readdir(d);
        if (!e) { error = errno; break; }
        if (e->d_name[0] == '.') continue; /* hidden files: Kate's default leaves them out */
        struct stat st;
        if (fstatat(dirfd(d), e->d_name, &st, 0) < 0) {
            if (errno == ENOMEM) { error = errno; break; }
            skipped++; continue;
        }
        if ((S_ISDIR(st.st_mode) || S_ISREG(st.st_mode)) &&
            !new_node(n, e->d_name, strlen(e->d_name), S_ISDIR(st.st_mode))) { error = errno; break; }
    }
    if (d && closedir(d) < 0 && !error) error = errno;
    if (p) { errno = error; base_user_leave(entered, error ? -1 : 0); }
    if (error) { if (p) node_clear(n, 1); errno = error; return -1; }
    sort_tree(n);
    n->skipped = skipped;
    if (p) n->loaded = 1;
    return 0;
}

int node_expand(struct project *p, struct node *n)
{
    if (!n->dir) return 0;
    if (!n->loaded && read_folder(p, n, NULL) < 0) return -1;
    n->expanded = 1;
    return 0;
}

struct project_git_output { struct conf_buf text; int error; };

static int project_git_feed(const void *data, size_t n, void *arg)
{
    struct project_git_output *out = arg;
    /* Bound the raw index listing before allocating a node for each entry. */
    if (n > 32u * 1024 * 1024 - out->text.len) out->error = EFBIG;
    else if (conf_buf_add(&out->text, data, n) < 0) out->error = ENOMEM;
    return out->error;
}

/* The output of git ARGS in root, run as the user: malloc'd, or NULL. */
char *project_git(const char *root, char *const args[], size_t *len)
{
    struct base_user user;
    int have_user = base_user(EDIT_USER, &user) == 0;
    char home[PATH_MAX + 8];
    snprintf(home, sizeof home, "HOME=%s", have_user && *user.home ? user.home : "/");
    char *env[] = { home, "PATH=/usr/local/bin:/usr/bin", "LC_ALL=C", NULL };
    const struct base_child_sandbox sandbox = { .uid = EDIT_USER, .gid = have_user ? user.gid : EDIT_USER, .cwd = root,
        .flags = geteuid() == 0 ? BASE_SANDBOX_IDS | BASE_SANDBOX_CLEAR_GROUPS | BASE_SANDBOX_NNP : 0 };
    struct project_git_output out = { 0 };
    const struct base_child_spec child = { .path = EDIT_GIT, .argv = args, .envp = env,
        .flags = BASE_CHILD_CLOSE_FDS | BASE_CHILD_DEFAULT_NULL, .sandbox = &sandbox,
        .out = { .feed = project_git_feed, .arg = &out } };
    int status = base_child_run(&child);
    if (status != 0) {
        int error = out.error ? out.error : status < 0 ? errno : EIO;
        free(out.text.data); errno = error; return NULL;
    }
    *len = out.text.len;
    return out.text.data ? out.text.data : strdup("");
}

/* The node of path (relative to at, its parts split at '/'). With p, each
 * folder on the way is read (node_expand), and a part that is not there
 * gives NULL; without p, path is a git listing's file, put in the tree:
 * a part that is not there is made, each folder taken as read. */
static struct node *node_walk(struct project *p, struct node *at, const char *path)
{
    for (const char *s = path; *s;) {
        const char *slash = strchr(s, '/');
        size_t len = slash ? (size_t)(slash - s) : strlen(s);
        struct node *next = NULL;
        for (int i = 0; i < at->nkids && !next; i++)
            if (strlen(at->kids[i]->name) == len && strncmp(at->kids[i]->name, s, len) == 0) next = at->kids[i];
        if (!next && (p || !(next = new_node(at, s, len, slash != NULL)))) return NULL;
        if (slash && p) { if (node_expand(p, next) < 0) return NULL; }
        else if (slash) next->loaded = 1;
        at = next;
        s = slash ? slash + 1 : s + len;
    }
    return at;
}

/* Kate's git listing: what git tracks and what is new, not ignored. */
static int git_files(struct project *p)
{
    char *args[] = {
        "git", "-c", "core.fsmonitor=false", "-c", "core.pager=cat", "-c", "protocol.ext.allow=never",
        "ls-files", "-t", "-z", "--deduplicate", "--recurse-submodules", ".", NULL, NULL
    };
    for (int pass = 0; pass < 2; pass++) {
        if (pass) { args[11] = "--others"; args[12] = "--exclude-standard"; args[13] = "."; }
        size_t n;
        char *s = project_git(p->root, args, &n);
        if (!s) return -1;
        int error = 0;
        for (size_t i = 0; i < n;) {
            size_t len = strnlen(s + i, n - i);
            const char *entry = s + i;
            if (len < 3 || len == n - i || entry[1] != ' ') { error = EIO; break; }
            i += len + 1;
            if (entry[0] == 'S') continue; /* not checked out */
            char full[PATH_MAX];
            struct stat st;
            if (base_path_join(full, sizeof full, p->root, entry + 2) < 0 || base_user_stat(full, &st, 0) < 0) {
                if (errno == ENOMEM) { error = errno; break; }
                p->top->skipped++; continue;
            }
            if (S_ISREG(st.st_mode) && !node_walk(NULL, p->top, entry + 2)) { error = errno; break; }
        }
        free(s);
        if (error) { errno = error; return -1; }
    }
    sort_tree(p->top);
    return 0;
}

/* Reconcile a snapshot with existing nodes: pointers and expansion state of
 * surviving entries remain valid. Deleted entries are freed only here. */
static struct node **matching_child(struct node *from, const struct node *child)
{
    for (int i = 0; i < from->nkids; i++) {
        struct node *n = from->kids[i];
        if (n && n->dir == child->dir && !strcmp(n->name, child->name)) return &from->kids[i];
    }
    return NULL;
}

static void merge_children(struct node *old, struct node *fresh)
{
    for (int i = 0; i < fresh->nkids; i++) {
        struct node *next = fresh->kids[i], **match = matching_child(old, next);
        if (match) {
            if (next->loaded) merge_children(*match, next);
            node_clear(next, 0);
            fresh->kids[i] = *match; *match = NULL;
        }
        fresh->kids[i]->parent = old;
    }
    node_clear(old, 1);
    old->kids = fresh->kids; old->nkids = fresh->nkids; old->capacity = fresh->capacity; old->skipped = fresh->skipped;
    fresh->kids = NULL; fresh->nkids = fresh->capacity = 0;
}

static int snapshot_folders(struct project *p, struct node *old, struct node *fresh)
{
    if (read_folder(p, fresh, NULL) < 0) return -1;
    for (int i = 0; i < fresh->nkids; i++) {
        struct node *next = fresh->kids[i], **match = next->dir ? matching_child(old, next) : NULL;
        if (match && (*match)->loaded && snapshot_folders(p, *match, next) < 0) return -1;
    }
    return 0;
}

/* Git lists files, not empty directories. Watch the actual directory tree
 * too, or a new file inside an empty/new directory can never invalidate it.
 * Do not follow directory symlinks (cycles) or watch repository metadata. */
static void watch_git_path(const char *path, int root)
{
    int entered = 0;
    if (root && (entered = base_user_enter()) < 0) { say("edit: cannot watch %s: %s", path, strerror(errno)); return; }
    watch_folder(path);
    DIR *d = opendir(path);
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0 ||
            strcmp(e->d_name, ".git") == 0 || strcmp(e->d_name, ".svn") == 0 ||
            strcmp(e->d_name, ".hg") == 0) continue;
        char child[PATH_MAX];
        struct stat st;
        if (base_path_join(child, sizeof child, path, e->d_name) < 0) continue;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) watch_git_path(child, 0);
    }
    if (d) closedir(d);
    if (root) base_user_leave(entered, 0);
}

int project_refresh(struct project *p)
{
    if (!p || !p->top || !p->top->loaded) return 0;
    struct node fresh = { .name = p->top->name, .dir = 1 };
    struct project snapshot = *p;
    snapshot.top = &fresh;
    int result = p->git ? git_files(&snapshot) : snapshot_folders(p, p->top, &fresh);
    if (result < 0) {
        int error = errno;
        node_clear(&fresh, 1);
        errno = error;
        return -1;
    }
    merge_children(p->top, &fresh);
    if (p->git) watch_git_path(p->root, 1);
    return 0;
}

struct project *project_for(const char *path)
{
    char dir[PATH_MAX];
    if (!strchr(path, '/') || base_path_parent(path, dir, sizeof dir) < 0) return NULL;
    /* An open project above it first, the nearest (one of a folder without
     * version control only for the files in that folder). */
    char up[PATH_MAX];
    base_copy_z(up, sizeof up, dir);
    for (;;) {
        for (int i = 0; i < nprojects; i++)
            if (strcmp(projects[i]->root, up) == 0 && (projects[i]->vcs || strcmp(up, dir) == 0)) return projects[i];
        if (!strchr(up + 1, '/') || base_path_parent(up, up, sizeof up) < 0) break;
    }
    if (nprojects == MAX_PROJECTS) return NULL;
    struct project *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    base_copy_z(up, sizeof up, dir);
    int entered = base_user_enter();
    if (entered < 0) { say("edit: cannot access %s: %s", dir, strerror(errno)); free(p); return NULL; }
    static const char *const markers[] = { ".git", ".svn", ".hg" };
    while (!p->vcs) {
        for (size_t i = 0; i < sizeof markers / sizeof *markers; i++) {
            char marker[PATH_MAX];
            struct stat st;
            if (base_path_join(marker, sizeof marker, up, markers[i]) < 0 || lstat(marker, &st) < 0 ||
                (i && !S_ISDIR(st.st_mode))) continue;
            base_copy_z(p->root, sizeof p->root, up);
            p->vcs = 1; p->git = i == 0;
            break;
        }
        if (!strchr(up + 1, '/') || base_path_parent(up, up, sizeof up) < 0) break;
    }
    base_user_leave(entered, 0);
    if (!p->root[0]) base_copy_z(p->root, sizeof p->root, dir);
    const char *name = base_path_name(p->root), *top_name = *name ? name : p->root;
    p->top = new_node(NULL, top_name, strlen(top_name), 1);
    if (!p->top) { free(p); return NULL; }
    if (p->git) {
        if (git_files(p) < 0) {
            say("edit: cannot list project %s: %s; showing the folder instead", p->root, strerror(errno));
            node_clear(p->top, 1);
            p->top->skipped = p->git = 0;
        } else {
            p->top->loaded = 1;
            watch_git_path(p->root, 1);
        }
    }
    p->top->expanded = 1;
    projects[nprojects++] = p;
    return p;
}

struct node *node_find(struct project *p, const char *path)
{
    size_t n = strlen(p->root);
    errno = 0;
    if (!base_path_has_prefix(path, p->root) || !path[n]) return NULL;
    const char *rel = path + (p->root[n - 1] == '/' ? n : n + 1);
    if (!*rel || node_expand(p, p->top) < 0) return NULL;
    return node_walk(p, p->top, rel);
}

static int rows_of(struct node *n, int level, struct node **rows, int *depth, int count, int max)
{
    for (int i = 0; i < n->nkids && count < max; i++) {
        rows[count] = n->kids[i];
        depth[count++] = level;
        if (n->kids[i]->dir && n->kids[i]->expanded) count = rows_of(n->kids[i], level + 1, rows, depth, count, max);
    }
    return count;
}

int tree_rows(struct project *p, struct node **rows, int *depth, int max)
{
    return p && p->top ? rows_of(p->top, 0, rows, depth, 0, max) : 0;
}

/* The files of a project, for Quick Open (Kate's projectFiles property). */
struct file_list { char **paths; int count, cap, max, truncated, skipped; };

/* Walk either a pre-loaded git tree (node != NULL) or a directory on disk
 * (node == NULL, read without hidden entries or watches, not following folder
 * symlinks) and append each regular file's full path to l. */
static int list_tree(const struct node *node, const char *path, int depth, struct file_list *l)
{
    struct node temp = { 0 };
    int r = 1;
    if (!node) {
        if (read_folder(NULL, &temp, path) < 0) r = -1;
        node = &temp;
    }
    l->skipped += node->skipped;
    for (int i = 0; i < node->nkids && r > 0; i++) {
        const struct node *k = node->kids[i];
        char full[PATH_MAX];
        if (base_path_join(full, sizeof full, path, k->name) < 0) { l->skipped++; continue; }
        if (!k->dir) {
            if (l->count == l->max) { l->truncated = 1; r = 0; }
            else if (!base_grow(&l->paths, &l->cap, (size_t)l->count + 2, sizeof *l->paths)) r = -1;
            else if (!(l->paths[l->count] = g_try_malloc(strlen(full) + 1))) { errno = ENOMEM; r = -1; }
            else { strcpy(l->paths[l->count], full); l->paths[++l->count] = NULL; }
        } else if (node != &temp) r = list_tree(k, full, depth + 1, l);
        else {
            struct stat st;
            if (depth < 64) {
                if (lstat(full, &st) < 0) {
                    if (errno == ENOMEM) r = -1; else l->skipped++;
                } else if (S_ISDIR(st.st_mode)) r = list_tree(NULL, full, depth + 1, l);
            }
        }
    }
    node_clear(&temp, 1);
    return r;
}

int project_files(struct project *p, char ***paths, int max, int *truncated, int *skipped)
{
    *paths = NULL; *truncated = *skipped = 0;
    if (!p || !p->top) return 0;
    int entered = p->git ? 0 : base_user_enter();
    if (entered < 0) return -1;
    struct file_list l = { .max = max };
    int r = base_user_leave(entered, list_tree(p->git ? p->top : NULL, p->root, 0, &l));
    if (r < 0) {
        int error = errno;
        g_strfreev(l.paths);
        errno = error;
        return -1;
    }
    *paths = l.paths;
    *truncated = l.truncated; *skipped = l.skipped;
    return l.count;
}
