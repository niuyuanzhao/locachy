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
#include <fcntl.h>
#include <pwd.h>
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
    if (project_fd < 0) {
        project_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    }
    return project_fd;
}

int projects_changed(void)
{
    return project_fd >= 0 && base_inotify_drain(project_fd, 0, NULL, NULL) > 0;
}

static void watch_folder(const char *path)
{
    int fd = projects_poll_fd();
    if (fd >= 0) {
        inotify_add_watch(fd, path, IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
                                   IN_DELETE_SELF | IN_MOVE_SELF | IN_ATTRIB);
    }
}

static struct node *new_node(struct node *parent, const char *name, size_t len, int dir)
{
    struct node *n = calloc(1, sizeof *n);
    if (!n || !(n->name = strndup(name, len))) {
        free(n);
        return NULL;
    }
    n->dir = dir;
    n->parent = parent;
    if (parent) {
        struct node **kids = realloc(parent->kids, (size_t)(parent->nkids + 1) * sizeof *kids);
        if (!kids) {
            free(n->name);
            free(n);
            return NULL;
        }
        parent->kids = kids;
        kids[parent->nkids++] = n;
    }
    return n;
}

static void free_node(struct node *n)
{
    for (int i = 0; i < n->nkids; i++) {
        free_node(n->kids[i]);
    }
    free(n->kids);
    free(n->name);
    free(n);
}

void projects_free(void)
{
    for (int i = 0; i < nprojects; i++) {
        if (projects[i]->top) {
            free_node(projects[i]->top);
        }
        free(projects[i]);
    }
    nprojects = 0;
    if (project_fd >= 0) {
        close(project_fd);
        project_fd = -1;
    }
}

static int by_kind_and_name(const void *a, const void *b)
{
    const struct node *x = *(struct node *const *)a, *y = *(struct node *const *)b;
    if (x->dir != y->dir) {
        return y->dir - x->dir;
    }
    return strcasecmp(x->name, y->name);
}

static void sort_tree(struct node *n)
{
    if (n->nkids > 1) {
        qsort(n->kids, (size_t)n->nkids, sizeof *n->kids, by_kind_and_name);
    }
    for (int i = 0; i < n->nkids; i++) {
        if (n->kids[i]->dir) {
            sort_tree(n->kids[i]);
        }
    }
}

void node_path(const struct project *p, const struct node *n, char *out, size_t size)
{
    if (!n || !n->parent) {
        base_copy_z(out, size, p->root);
        return;
    }
    char up[PATH_MAX];
    node_path(p, n->parent, up, sizeof up);
    if (base_path_join(out, size, up, n->name) < 0) out[0] = '\0';
}

/* The folder at path read into n's children, with the caller's permissions:
 * its folders and regular files, folders first; watched for changes before
 * it is read when watch is set. */
static void read_folder(struct node *n, const char *path, int watch)
{
    DIR *d = opendir(path);
    if (d && watch) {
        watch_folder(path);
    }
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') {
            continue; /* hidden files: Kate's default leaves them out */
        }
        char full[PATH_MAX];
        struct stat st;
        if (base_path_join(full, sizeof full, path, e->d_name) < 0 || stat(full, &st) < 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode) || S_ISREG(st.st_mode)) {
            new_node(n, e->d_name, strlen(e->d_name), S_ISDIR(st.st_mode));
        }
    }
    if (d) {
        closedir(d);
    }
    sort_tree(n);
}

void node_expand(struct project *p, struct node *n)
{
    if (!n->dir) {
        return;
    }
    n->expanded = 1;
    if (n->loaded) {
        return;
    }
    n->loaded = 1;
    char path[PATH_MAX];
    node_path(p, n, path, sizeof path);
    file_as_user(1);
    read_folder(n, path, 1);
    file_as_user(0);
}

static int project_git_feed(const void *data, size_t n, void *arg)
{
    return conf_buf_add(arg, data, n);
}

/* The output of git ARGS in root, run as the user: malloc'd, or NULL. */
char *project_git(const char *root, char *const args[], size_t *len)
{
    const struct passwd *pw = getpwuid(EDIT_USER);
    char home[PATH_MAX + 8];
    snprintf(home, sizeof home, "HOME=%s", pw ? pw->pw_dir : "/");
    char *env[] = { home, "PATH=/usr/local/bin:/usr/bin", "LC_ALL=C", NULL };
    const struct base_child_sandbox sandbox = { .uid = EDIT_USER, .gid = EDIT_USER, .cwd = root,
        .flags = geteuid() == 0 ? BASE_SANDBOX_IDS | BASE_SANDBOX_CLEAR_GROUPS | BASE_SANDBOX_NNP : 0 };
    struct conf_buf out = { 0 };
    const struct base_child_spec child = { .path = EDIT_GIT, .argv = args, .envp = env,
        .flags = BASE_CHILD_CLOSE_FDS | BASE_CHILD_DEFAULT_NULL, .sandbox = &sandbox,
        .out = { .feed = project_git_feed, .arg = &out } };
    if (base_child_run(&child) != 0) { free(out.data); return NULL; }
    *len = out.len;
    return out.data ? out.data : strdup("");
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
        for (int i = 0; i < at->nkids && !next; i++) {
            if (strlen(at->kids[i]->name) == len && strncmp(at->kids[i]->name, s, len) == 0) {
                next = at->kids[i];
            }
        }
        if (!next && (p || !(next = new_node(at, s, len, slash != NULL)))) {
            return NULL;
        }
        if (slash && p) {
            node_expand(p, next);
        } else if (slash) {
            next->loaded = 1;
        }
        at = next;
        s = slash ? slash + 1 : s + len;
    }
    return at;
}

/* Kate's git listing: what git tracks and what is new, not ignored. */
static int git_files(struct project *p)
{
    char *const tracked[] = { "git", "ls-files", "-t", "-z", "--recurse-submodules", "--deduplicate", ".", NULL };
    char *const others[] = { "git", "ls-files", "-t", "-z", "--others", "--exclude-standard", "--deduplicate", ".",
                             NULL };
    size_t n1, n2;
    char *a = project_git(p->root, tracked, &n1);
    if (!a) {
        return -1;
    }
    char *b = project_git(p->root, others, &n2);
    for (int pass = 0; pass < 2; pass++) {
        char *s = pass ? b : a;
        size_t n = pass ? n2 : n1;
        for (size_t i = 0; s && i < n;) {
            size_t len = strnlen(s + i, n - i);
            const char *entry = s + i;
            i += len + 1;
            /* "T path": the tag, of which S (not checked out) is left out */
            if (len < 3 || entry[1] != ' ' || entry[0] == 'S') {
                continue;
            }
            char full[PATH_MAX];
            struct stat st;
            size_t rootlen = strlen(p->root);
            if (len - 2 >= sizeof full || rootlen + 1 >= sizeof full - (len - 2)) continue;
            memcpy(full, p->root, rootlen);
            full[rootlen] = '/';
            memcpy(full + rootlen + 1, entry + 2, len - 2);
            full[rootlen + len - 1] = '\0';
            file_as_user(1);
            int there = stat(full, &st) == 0 && S_ISREG(st.st_mode);
            file_as_user(0);
            if (there) {
                char rel[PATH_MAX];
                snprintf(rel, sizeof rel, "%.*s", (int)(len - 2), entry + 2);
                node_walk(NULL, p->top, rel);
            }
        }
    }
    free(a);
    free(b);
    sort_tree(p->top);
    return 0;
}

/* Reconcile a snapshot with existing nodes: pointers and expansion state of
 * surviving entries remain valid. Deleted entries are freed only here. */
static void merge_children(struct node *old, struct node *fresh, int recursive)
{
    for (int i = 0; i < fresh->nkids; i++) {
        struct node *next = fresh->kids[i];
        for (int j = 0; j < old->nkids; j++) {
            struct node *keep = old->kids[j];
            if (!keep || keep->dir != next->dir || strcmp(keep->name, next->name) != 0) {
                continue;
            }
            if (recursive && keep->dir) {
                merge_children(keep, next, 1);
            }
            free_node(next);
            fresh->kids[i] = keep;
            keep->parent = old;
            old->kids[j] = NULL;
            break;
        }
        fresh->kids[i]->parent = old;
    }
    for (int i = 0; i < old->nkids; i++) {
        if (old->kids[i]) free_node(old->kids[i]);
    }
    free(old->kids);
    old->kids = fresh->kids;
    old->nkids = fresh->nkids;
    fresh->kids = NULL;
    fresh->nkids = 0;
}

static void refresh_folder(struct project *p, struct node *n)
{
    if (!n->dir || !n->loaded) return;
    struct node *fresh = new_node(NULL, n->name, strlen(n->name), 1);
    if (!fresh) return;
    fresh->parent = n->parent;
    node_expand(p, fresh);
    merge_children(n, fresh, 0);
    fresh->parent = NULL;
    free_node(fresh);
    for (int i = 0; i < n->nkids; i++) refresh_folder(p, n->kids[i]);
}

/* Git lists files, not empty directories. Watch the actual directory tree
 * too, or a new file inside an empty/new directory can never invalidate it.
 * Do not follow directory symlinks (cycles) or watch repository metadata. */
static void watch_git_path(const char *path, int root)
{
    if (root) file_as_user(1);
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
    if (root) file_as_user(0);
}

void project_refresh(struct project *p)
{
    if (!p || !p->top) return;
    if (p->git) {
        struct project fresh = *p;
        fresh.top = new_node(NULL, p->top->name, strlen(p->top->name), 1);
        if (!fresh.top) return;
        if (git_files(&fresh) == 0) merge_children(p->top, fresh.top, 1);
        free_node(fresh.top);
        watch_git_path(p->root, 1);
    } else {
        refresh_folder(p, p->top);
    }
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
        for (int i = 0; i < nprojects; i++) {
            if (strcmp(projects[i]->root, up) == 0 && (projects[i]->vcs || strcmp(up, dir) == 0)) {
                return projects[i];
            }
        }
        if (!strchr(up + 1, '/') || base_path_parent(up, up, sizeof up) < 0) break;
    }
    if (nprojects == MAX_PROJECTS) {
        return NULL;
    }
    struct project *p = calloc(1, sizeof *p);
    if (!p) {
        return NULL;
    }
    base_copy_z(up, sizeof up, dir);
    file_as_user(1);
    static const char *const markers[] = { ".git", ".svn", ".hg" };
    while (!p->vcs) {
        for (size_t i = 0; i < sizeof markers / sizeof *markers; i++) {
            char marker[PATH_MAX];
            struct stat st;
            if (base_path_join(marker, sizeof marker, up, markers[i]) < 0 || lstat(marker, &st) < 0 ||
                (i && !S_ISDIR(st.st_mode))) continue;
            base_copy_z(p->root, sizeof p->root, up);
            p->vcs = 1;
            p->git = i == 0;
            break;
        }
        if (!strchr(up + 1, '/') || base_path_parent(up, up, sizeof up) < 0) break;
    }
    file_as_user(0);
    if (!p->root[0]) {
        base_copy_z(p->root, sizeof p->root, dir);
    }
    const char *name = strrchr(p->root, '/');
    const char *top_name = name && name[1] ? name + 1 : p->root;
    p->top = new_node(NULL, top_name, strlen(top_name), 1);
    if (!p->top) {
        free(p);
        return NULL;
    }
    if (p->git && git_files(p) == 0) {
        p->top->loaded = 1;
    } else {
        p->git = 0;
    }
    p->top->expanded = 1;
    if (p->git) watch_git_path(p->root, 1);
    projects[nprojects++] = p;
    return p;
}

struct node *node_find(struct project *p, const char *path)
{
    size_t n = strlen(p->root);
    if (strncmp(path, p->root, n) != 0 || path[n] != '/') {
        return NULL;
    }
    node_expand(p, p->top);
    return node_walk(p, p->top, path + n + 1);
}

static int rows_of(struct node *n, int level, struct node **rows, int *depth, int count, int max)
{
    for (int i = 0; i < n->nkids && count < max; i++) {
        rows[count] = n->kids[i];
        depth[count++] = level;
        if (n->kids[i]->dir && n->kids[i]->expanded) {
            count = rows_of(n->kids[i], level + 1, rows, depth, count, max);
        }
    }
    return count;
}

int tree_rows(struct project *p, struct node **rows, int *depth, int max)
{
    return p && p->top ? rows_of(p->top, 0, rows, depth, 0, max) : 0;
}

/* The files of a project, for Quick Open (Kate's projectFiles property). */
struct file_list {
    char **paths;
    int n, size, max, truncated;
};

/* Walk either a pre-loaded git tree (node != NULL) or a directory on disk
 * (node == NULL, read without hidden entries or watches, not following folder
 * symlinks) and append each regular file's full path to l. */
static int list_tree(const struct node *node, const char *path, int depth, struct file_list *l)
{
    struct node temp = { 0 };
    if (!node) {
        read_folder(&temp, path, 0);
        node = &temp;
    }
    int r = 1;
    for (int i = 0; i < node->nkids && r > 0; i++) {
        const struct node *k = node->kids[i];
        char full[PATH_MAX];
        if (base_path_join(full, sizeof full, path, k->name) < 0) continue;
        if (!k->dir) {
            if (l->n == l->max) {
                l->truncated = 1;
                r = 0;
            } else {
                if (l->n == l->size) {
                    int size = l->size ? l->size * 2 : 256;
                    char **more = realloc(l->paths, (size_t)size * sizeof *more);
                    if (!more) { r = -1; break; }
                    l->paths = more;
                    l->size = size;
                }
                if (!(l->paths[l->n] = strdup(full))) r = -1;
                else l->n++;
            }
        } else if (node != &temp) {
            r = list_tree(k, full, depth + 1, l);
        } else {
            struct stat st;
            if (depth < 64 && lstat(full, &st) == 0 && S_ISDIR(st.st_mode))
                r = list_tree(NULL, full, depth + 1, l);
        }
    }
    if (node == &temp) {
        for (int i = 0; i < temp.nkids; i++) free_node(temp.kids[i]);
        free(temp.kids);
    }
    return r;
}

int project_files(struct project *p, char ***paths, int max, int *truncated)
{
    struct file_list l = { .max = max };
    *paths = NULL;
    *truncated = 0;
    if (!p || !p->top) return 0;
    int r;
    if (p->git) {
        r = list_tree(p->top, p->root, 0, &l);
    } else {
        file_as_user(1);
        r = list_tree(NULL, p->root, 0, &l);
        file_as_user(0);
    }
    if (r < 0) {
        project_files_free(l.paths, l.n);
        return -1;
    }
    *paths = l.paths;
    *truncated = l.truncated;
    return l.n;
}

void project_files_free(char **paths, int n)
{
    for (int i = 0; i < n; i++) {
        free(paths[i]);
    }
    free(paths);
}
