/* Asynchronous file search: a permanently unprivileged worker and a bounded,
 * fragmented result stream. Text and replacements use edit-search unchanged. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "base.h"
#include "exec.h"
#include "edit-filesearch.h"
#include "edit-search.h"
#include <glib.h>
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <grp.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define FRAME_MAX 65536U
#define FILE_MAX (64U * 1024U * 1024U)
#define RESULTS_MAX 100000U
#define RESULTS_BYTES (64U * 1024U * 1024U)
#define READ_BUDGET (256U * 1024U)
#define PREVIEW_MAX 512U
#define SOURCE_MAX 100000U
/* A separate socket belongs to each search, so an old worker cannot publish
 * results into a newer generation, including after cancellation. */
enum { MSG_MATCH = 1, MSG_WARNING, MSG_DONE, MSG_ERROR };
struct edit_filesearch {
    pid_t pid;
    int fd, done, saw_done;
    char error[256], warning[512];
    unsigned char input[FRAME_MAX + 4];
    size_t used, count, capacity, bytes;
    struct edit_filematch *matches;
    struct edit_filesearch_stats stats;
    struct search pattern;
    char *source_pattern;
    int mode, match_case;
};
struct worker {
    int fd, stopped, warned;
    const struct edit_filesearch_options *o;
    struct search *search;
    struct edit_filesearch_stats stats;
    size_t matches, bytes;
    GHashTable *directories, *overlays;
};

static void put32(unsigned char *p, uint32_t n) { n = htobe32(n); memcpy(p, &n, sizeof n); }
static void put64(unsigned char *p, uint64_t n) { n = htobe64(n); memcpy(p, &n, sizeof n); }
static uint32_t get32(const unsigned char *p) { uint32_t n; memcpy(&n, p, sizeof n); return be32toh(n); }
static uint64_t get64(const unsigned char *p) { uint64_t n; memcpy(&n, p, sizeof n); return be64toh(n); }

/* No fsuid-only impersonation: supplementary groups and saved IDs are dropped
 * too. Filesystem enumeration starts only after this succeeds. Root takes
 * the user's identity with the base library's drop (initgroups, all IDs, no
 * new privileges, checked); any other caller must already be the user, with
 * no group the user lacks. */
static int drop_user(void)
{
    struct passwd *pw = getpwuid(EDIT_USER);
    if (!pw) return EACCES;
    gid_t gid = pw->pw_gid;
    struct base_child_sandbox sandbox = { .uid = EDIT_USER, .gid = gid,
        .flags = BASE_SANDBOX_IDS | BASE_SANDBOX_NNP };
    int n = 16;
    gid_t *groups = malloc((size_t)n * sizeof *groups);
    if (!groups) return ENOMEM;
    if (getgrouplist(pw->pw_name, gid, groups, &n) < 0) {
        if (n <= 0 || n > 65536) { free(groups); return EACCES; }
        gid_t *more = realloc(groups, (size_t)n * sizeof *groups);
        if (!more) { free(groups); return ENOMEM; }
        groups = more;
        if (getgrouplist(pw->pw_name, gid, groups, &n) < 0) { free(groups); return EACCES; }
    }
    if (geteuid() == 0) {
        free(groups);
        if (!gid) return EINVAL;
        sandbox.user = pw->pw_name;
        sandbox.flags |= sandbox.user && *sandbox.user ? BASE_SANDBOX_INITGROUPS : BASE_SANDBOX_CLEAR_GROUPS;
        return base_child_apply_sandbox(&sandbox, 0) < 0 ? errno : 0;
    }
    int have = getgroups(0, NULL);
    gid_t *actual = have > 0 ? malloc((size_t)have * sizeof *actual) : NULL;
    int ok = getuid() == EDIT_USER && geteuid() == EDIT_USER && getgid() == gid && getegid() == gid;
    if (have < 0 || (have && (!actual || getgroups(have, actual) < 0))) ok = 0;
    for (int i = 0; i < have && ok; i++) {
        int found = 0;
        for (int j = 0; j < n; j++) if (actual[i] == groups[j]) found = 1;
        if (!found) ok = 0;
    }
    free(actual);
    free(groups);
    return !ok ? EACCES : base_child_apply_sandbox(&sandbox, 0) < 0 ? errno : 0;
}
static int frame(int fd, const void *payload, size_t n)
{
    unsigned char header[4];
    if (!n || n > FRAME_MAX) return -1;
    put32(header, (uint32_t)n);
    return base_write_all(fd, header, 4, 1) || base_write_all(fd, payload, n, 1) ? -1 : 0;
}
static void text_frame(int fd, int type, const char *text)
{
    unsigned char payload[1024];
    size_t n = strlen(text);
    if (n > sizeof payload - 1) n = sizeof payload - 1;
    payload[0] = (unsigned char)type;
    memcpy(payload + 1, text, n);
    (void)frame(fd, payload, n + 1);
}
static void warning(struct worker *w, const char *path, int err)
{
    w->stats.errors++;
    if (!w->warned) {
        char text[1000];
        snprintf(text, sizeof text, "%s: %.850s%s", strerror(err), path, strlen(path) > 850 ? "..." : "");
        text_frame(w->fd, MSG_WARNING, text);
        w->warned = 1;
    }
}

/* The worker already dropped its IDs. Keep its exact fd: O_NONBLOCK lets
 * the loader reject a raced special file without blocking in open. */
static int load_snapshot(const char *path, int follow, struct edit_file_image *image)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | (follow ? 0 : O_NOFOLLOW));
    if (fd < 0) return errno;
    int err = file_load_fd(fd, FILE_MAX, -1, 0, image);
    close(fd);
    if (err) return err == EISDIR ? EINVAL : err;
    if (image->flags & FILE_BROKEN) return EILSEQ;
    for (size_t i = 0; i < image->length; i++) {
        unsigned char c = (unsigned char)image->text[i];
        if (c < 32 && c != '\t' && c != '\n' && c != '\r' && c != '\f' && c != '\v') return EILSEQ;
    }
    return 0;
}
static int glob_list(const char *list, const char *rel, const char *name, int directory)
{
    if (!list || !*list) return 0;
    const char *p = list;
    while (*p) {
        const char *end = p + strcspn(p, ";,");
        size_t n = (size_t)(end - p);
        char *glob = strndup(p, n);
        if (!glob) return 0;
        if (directory && n && glob[n - 1] == '/') glob[--n] = '\0';
        const char *subject = strchr(glob, '/') ? rel : name;
        int hit = n && fnmatch(glob, subject, FNM_PATHNAME) == 0;
        free(glob);
        if (hit) return 1;
        p = *end ? end + 1 : end;
    }
    return 0;
}
static int selected(struct worker *w, const char *rel, const char *name, int dir)
{
    if (glob_list(w->o->exclude, rel, name, dir)) return 0;
    return dir || !w->o->include || !*w->o->include || glob_list(w->o->include, rel, name, 0);
}
struct file_matches {
    struct worker *worker;
    struct buffer *buf;
    const char *path, *text;
    const uint8_t *digest;
    uint8_t text_digest[DIGEST_SIZE];
    size_t len, cursor, line, col;
    int overlay;
};

static int emit_file_match(struct search *search, size_t start, size_t end, void *arg)
{
    (void)search;
    struct file_matches *m = arg;
    struct worker *w = m->worker;
    const char *path = m->path, *text = m->text;
    size_t len = m->len;
    while (m->cursor < start) {
        size_t step;
        uint32_t cp = text_decode(text + m->cursor, len - m->cursor, &step);
        m->cursor += step;
        if (cp == '\n') { m->line++; m->col = 1; } else m->col++;
    }
    size_t lno = buffer_line_of(m->buf, start);
    size_t ls = buffer_line_start(m->buf, lno), le = ls + buffer_line_length(m->buf, lno);
    size_t first = start - ls > 160 ? start - 160 : ls;
    while (first < start && ((unsigned char)text[first] & 0xC0) == 0x80) first++;
    size_t stop = le - first > PREVIEW_MAX ? first + PREVIEW_MAX : le;
    while (stop > first && stop < len && ((unsigned char)text[stop] & 0xC0) == 0x80) stop--;
    char preview[PREVIEW_MAX + 1];
    size_t vn = stop - first, pn = strlen(path), n = 82 + pn + vn;
    memcpy(preview, text + first, vn); preview[vn] = '\0';
    for (size_t i = 0; i < vn; i++) if ((unsigned char)preview[i] < 32) preview[i] = ' ';
    if (n > FRAME_MAX) { warning(w, path, ENAMETOOLONG); return 1; }
    if (w->matches == RESULTS_MAX || n + sizeof(struct edit_filematch) > RESULTS_BYTES - w->bytes) {
        text_frame(w->fd, MSG_ERROR, _("Search result limit reached (100000 matches / 64 MiB)"));
        w->stopped = 1; return 1;
    }
    unsigned char *p = malloc(n);
    if (!p) { w->stopped = 1; text_frame(w->fd, MSG_ERROR, _("No memory")); return 1; }
    p[0] = MSG_MATCH; p[1] = m->overlay;
    put32(p + 2, (uint32_t)pn); put32(p + 6, (uint32_t)vn);
    put64(p + 10, start); put64(p + 18, end); put64(p + 26, m->line); put64(p + 34, m->col);
    memcpy(p + 42, m->digest, 20); memcpy(p + 62, m->text_digest, 20);
    memcpy(p + 82, path, pn); memcpy(p + 82 + pn, preview, vn);
    int rc = frame(w->fd, p, n);
    free(p);
    w->matches++; w->bytes += n + sizeof(struct edit_filematch);
    if (rc) { w->stopped = 1; return 1; }
    return 0;
}

static void scan_file(struct worker *w, const char *path, const char *source, size_t source_len)
{
    struct edit_file_image image = {0};
    if (source) {
        if (source_len > FILE_MAX) { w->stats.skipped++; warning(w, path, EFBIG); return; }
        image.length = source_len;
        file_blob_digest(source, source_len, image.digest);
    } else {
        int err = load_snapshot(path, w->o->follow_links, &image);
        if (err == EILSEQ) { w->stats.binary++; free(image.text); return; }
        if (err) { w->stats.skipped++; warning(w, path, err); free(image.text); return; }
    }
    w->stats.files++;
    const char *text = source ? source : image.text;
    size_t len = image.length;
    struct buffer b = {0};
    if (buffer_init(&b) < 0 || buffer_set(&b, text, len) < 0) {
        buffer_free(&b); warning(w, path, ENOMEM); free(image.text); return;
    }
    struct file_matches m = { .worker = w, .buf = &b, .path = path, .text = text,
        .digest = image.digest, .len = len, .line = 1, .col = 1, .overlay = source != NULL };
    file_blob_digest(text, len, m.text_digest);
    if (!w->stopped) search_each(w->search, &b, 0, len, emit_file_match, &m);
    buffer_free(&b);
    free(image.text);
}
struct directory { char *path, *rel; };
static void directory_free(gpointer p)
{
    struct directory *d = p;
    free(d->path); free(d->rel); free(d);
}
static void run_worker(int fd, const struct edit_filesearch_options *o)
{
    const struct base_fd_map keep = { fd, 3 };
    if (base_child_prepare_fds(&keep, 1, 0) < 0) return;
    fd = keep.dst;
    if (drop_user()) { text_frame(fd, MSG_ERROR, _("Cannot permanently switch file search to uid 1000")); return; }
    struct search pattern = {0};
    if (search_compile(&pattern, o->pattern, o->mode, o->match_case) < 0) {
        text_frame(fd, MSG_ERROR, pattern.error); search_free(&pattern); return;
    }
    struct worker w = {.fd = fd, .o = o, .search = &pattern};
    w.directories = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    w.overlays = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (size_t i = 0; i < o->noverlays; i++) {
        const struct edit_search_source *overlay = &o->overlays[i];
        if (!overlay->path || !*overlay->path || !overlay->text) {
            warning(&w, _("Invalid open-document overlay"), EINVAL); continue;
        }
        g_hash_table_replace(w.overlays, g_canonicalize_filename(overlay->path, NULL), (gpointer)overlay);
    }
    if (o->sources) {
        GHashTable *paths = g_hash_table_new(g_str_hash, g_str_equal);
        for (size_t i = 0; i < o->nsources; i++) {
            const struct edit_search_source *s = &o->sources[i];
            if (!s->path || !*s->path) { warning(&w, _("Open document without a path"), EINVAL); continue; }
            const struct edit_search_source *old = g_hash_table_lookup(paths, s->path);
            if (!old || (!old->text && s->text)) g_hash_table_insert(paths, (gpointer)s->path, (gpointer)s);
        }
        size_t rn = o->root ? strlen(o->root) : 0;
        while (rn > 1 && o->root[rn - 1] == '/') rn--;
        for (size_t i = 0; i < o->nsources && !w.stopped; i++) {
            const struct edit_search_source *s = &o->sources[i];
            if (!s->path || g_hash_table_lookup(paths, s->path) != s) continue;
            const char *rel = s->path, *slash = strrchr(s->path, '/');
            if (rn == 1 && o->root[0] == '/' && s->path[0] == '/') rel = s->path + 1;
            else if (rn && !strncmp(s->path, o->root, rn) && s->path[rn] == '/') rel = s->path + rn + 1;
            if (selected(&w, rel, slash ? slash + 1 : s->path, 0)) scan_file(&w, s->path, s->text, s->length);
        }
        g_hash_table_unref(paths);
    } else {
        GPtrArray *stack = g_ptr_array_new_with_free_func(directory_free);
        struct directory *root = calloc(1, sizeof *root);
        if (!root) warning(&w, o->root, ENOMEM);
        else {
            root->path = strdup(o->root); root->rel = strdup("");
            if (!root->path || !root->rel) directory_free(root);
            else g_ptr_array_add(stack, root);
        }
        while (stack->len && !w.stopped) {
            struct directory *d = g_ptr_array_steal_index(stack, stack->len - 1);
            int dfd = open(d->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NONBLOCK |
                           (o->follow_links ? 0 : O_NOFOLLOW));
            if (dfd < 0) { warning(&w, d->path, errno); directory_free(d); continue; }
            struct stat self;
            if (fstat(dfd, &self) < 0) { warning(&w, d->path, errno); close(dfd); directory_free(d); continue; }
            char key[100];
            snprintf(key, sizeof key, "%ju:%ju", (uintmax_t)self.st_dev, (uintmax_t)self.st_ino);
            if (g_hash_table_contains(w.directories, key)) { close(dfd); directory_free(d); continue; }
            if (g_hash_table_size(w.directories) >= SOURCE_MAX) {
                text_frame(w.fd, MSG_ERROR, _("Directory limit reached (100000)")); w.stopped = 1;
                close(dfd); directory_free(d); break;
            }
            g_hash_table_add(w.directories, g_strdup(key));
            DIR *dir = fdopendir(dfd);
            if (!dir) { warning(&w, d->path, errno); close(dfd); directory_free(d); continue; }
            struct dirent *ent;
            while (!w.stopped) {
                errno = 0; ent = readdir(dir);
                if (!ent) { if (errno) warning(&w, d->path, errno); break; }
                if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..") ||
                    (!o->hidden && ent->d_name[0] == '.')) continue;
                size_t dp = strlen(d->path), dr = strlen(d->rel), dn = strlen(ent->d_name);
                char *path = dp <= SIZE_MAX - dn - 2 ? malloc(dp + dn + 2) : NULL;
                char *rel = dr <= SIZE_MAX - dn - 2 ? malloc(dr + dn + 2) : NULL;
                if (!path || !rel) { free(path); free(rel); warning(&w, d->path, ENOMEM); break; }
                snprintf(path, dp + dn + 2, "%s%s%s", d->path, dp && d->path[dp - 1] != '/' ? "/" : "", ent->d_name);
                snprintf(rel, dr + dn + 2, "%s%s%s", d->rel, dr && d->rel[dr - 1] != '/' ? "/" : "", ent->d_name);
                struct stat st;
                if (fstatat(dfd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0) warning(&w, path, errno);
                else {
                    int link = S_ISLNK(st.st_mode);
                    if (link && !o->follow_links) { free(path); free(rel); continue; }
                    if (link && fstatat(dfd, ent->d_name, &st, 0) < 0) warning(&w, path, errno);
                    else if (S_ISDIR(st.st_mode)) {
                        if (o->recursive && selected(&w, rel, ent->d_name, 1)) {
                            if (stack->len >= SOURCE_MAX) { text_frame(w.fd, MSG_ERROR, _("Directory queue limit reached")); w.stopped = 1; }
                            else {
                                struct directory *next = malloc(sizeof *next);
                                if (!next) warning(&w, path, ENOMEM);
                                else { *next = (struct directory){path, rel}; g_ptr_array_add(stack, next); path = rel = NULL; }
                            }
                        }
                    } else if (S_ISREG(st.st_mode) && selected(&w, rel, ent->d_name, 0)) {
                        char *ckey = g_canonicalize_filename(path, NULL);
                        const struct edit_search_source *overlay = g_hash_table_lookup(w.overlays, ckey);
                        g_free(ckey);
                        /* Keep the buffer's canonical UI path so replacement finds
                         * the open document rather than a different path spelling. */
                        scan_file(&w, overlay ? overlay->path : path, overlay ? overlay->text : NULL,
                                  overlay ? overlay->length : 0);
                    }
                }
                free(path); free(rel);
            }
            closedir(dir); directory_free(d);
        }
        g_ptr_array_unref(stack);
    }
    unsigned char done[33] = {MSG_DONE};
    put64(done + 1, w.stats.files); put64(done + 9, w.stats.binary);
    put64(done + 17, w.stats.skipped); put64(done + 25, w.stats.errors);
    if (!w.stopped) (void)frame(fd, done, sizeof done);
    g_hash_table_unref(w.overlays); g_hash_table_unref(w.directories); search_free(&pattern);
}

struct edit_filesearch *edit_filesearch_start(const struct edit_filesearch_options *o, char *error, size_t size)
{
    if (!error) size = 0;
    base_copy_z(error, size, "");
    if (!o || !o->pattern || !*o->pattern || o->mode < SEARCH_PLAIN || o->mode > SEARCH_REGEX ||
        (o->mode == SEARCH_WORDS && !search_valid(o->pattern, o->mode))) {
        base_copy_z(error, size, _("Invalid or empty search pattern")); return NULL;
    }
    int globs_ok = strlen(o->pattern) <= FRAME_MAX;
    const char *lists[2] = { o->include, o->exclude };
    for (int li = 0; globs_ok && li < 2; li++) {
        const char *list = lists[li];
        if (!list) continue;
        int bracket = 0;
        for (size_t i = 0; list[i] && globs_ok; i++) {
            if (list[i] == '\\') { if (!list[i + 1]) globs_ok = 0; else i++; }
            else if (list[i] == '[' && !bracket) {
                bracket = 1;
                /* A literal ']' may be the first member. */
                if (list[i + 1] == '!' || list[i + 1] == '^') i++;
                if (list[i + 1] == ']') i++;
            } else if (list[i] == ']' && bracket) bracket = 0;
            else if ((list[i] == ';' || list[i] == ',') && bracket) globs_ok = 0;
        }
        if (bracket) globs_ok = 0;
    }
    if (!globs_ok) {
        base_copy_z(error, size, _("Malformed glob filter or pattern too long")); return NULL;
    }
    if ((!o->sources && (!o->root || !*o->root)) || o->nsources > SOURCE_MAX || o->noverlays > SOURCE_MAX ||
        (o->nsources && !o->sources) || (o->noverlays && !o->overlays)) {
        base_copy_z(error, size, _("Choose a search folder or open-document scope")); return NULL;
    }
    struct edit_filesearch *s = calloc(1, sizeof *s);
    if (!s) { base_copy_z(error, size, _("No memory")); return NULL; }
    s->fd = -1;
    s->source_pattern = strdup(o->pattern); s->mode = o->mode; s->match_case = o->match_case;
    if (!s->source_pattern) { free(s); base_copy_z(error, size, _("No memory")); return NULL; }
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) < 0) {
        base_copy_z(error, size, strerror(errno)); edit_filesearch_free(s); return NULL;
    }
    s->pid = fork();
    if (s->pid < 0) {
        base_copy_z(error, size, strerror(errno)); close(pair[0]); close(pair[1]); edit_filesearch_free(s); return NULL;
    }
    if (!s->pid) { run_worker(pair[1], o); _exit(0); }
    close(pair[1]); s->fd = pair[0];
    int flags = fcntl(s->fd, F_GETFL);
    if (flags < 0 || fcntl(s->fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        base_copy_z(error, size, strerror(errno)); edit_filesearch_free(s); return NULL;
    }
    return s;
}
static void stop_or_reap(struct edit_filesearch *s, int kill_worker)
{
    if (s->pid > 0) {
        if (kill_worker) {
            (void)kill(s->pid, SIGKILL);
            while (waitpid(s->pid, NULL, 0) < 0 && errno == EINTR) {}
            s->pid = 0;
        } else {
            int status;
            pid_t p = waitpid(s->pid, &status, WNOHANG);
            if (p == s->pid || (p < 0 && errno == ECHILD)) s->pid = 0;
        }
    }
    if (kill_worker && s->fd >= 0) { close(s->fd); s->fd = -1; }
}
int edit_filesearch_read(struct edit_filesearch *s)
{
    if (!s) return -1;
    stop_or_reap(s, 0);
    if (s->done) return *s->error ? -1 : 0;
    size_t budget = READ_BUDGET;
    int changed = 0;
    while (!s->done) {
        while (s->used >= 4) {
            size_t n = get32(s->input);
            if (!n || n > FRAME_MAX) goto malformed;
            if (s->used < n + 4) break;
            const unsigned char *p = s->input + 4;
            if (p[0] == MSG_MATCH) {
                if (n < 82 || p[1] > 1 || get32(p + 2) == 0 || (uint64_t)get32(p + 2) + get32(p + 6) != n - 82 ||
                    get64(p + 10) > get64(p + 18) || get64(p + 18) > FILE_MAX || !get64(p + 26) || !get64(p + 34)) goto malformed;
                size_t pn = get32(p + 2), vn = get32(p + 6);
                if (memchr(p + 82, 0, pn + vn) || s->count == RESULTS_MAX ||
                    n + sizeof(struct edit_filematch) > RESULTS_BYTES - s->bytes) goto malformed;
                if (s->count == s->capacity) {
                    size_t cap = s->capacity ? s->capacity * 2 : 128;
                    struct edit_filematch *more = realloc(s->matches, cap * sizeof *more);
                    if (!more) goto malformed;
                    s->matches = more; s->capacity = cap;
                }
                struct edit_filematch m = {0};
                m.path = strndup((const char *)p + 82, pn); m.preview = strndup((const char *)p + 82 + pn, vn);
                if (!m.path || !m.preview) { free(m.path); free(m.preview); goto malformed; }
                m.start = (size_t)get64(p + 10); m.end = (size_t)get64(p + 18);
                m.line = (size_t)get64(p + 26); m.column = (size_t)get64(p + 34);
                memcpy(m.digest, p + 42, 20); memcpy(m.text_digest, p + 62, 20);
                m.from_buffer = p[1]; m.checked = 1;
                s->matches[s->count++] = m; s->bytes += n + sizeof m;
            } else if (p[0] == MSG_WARNING || p[0] == MSG_ERROR) {
                if (n == 1 || memchr(p + 1, 0, n - 1)) goto malformed;
                char *out = p[0] == MSG_ERROR ? s->error : s->warning;
                size_t sz = p[0] == MSG_ERROR ? sizeof s->error : sizeof s->warning;
                snprintf(out, sz, "%.*s", (int)(n - 1), p + 1);
                if (p[0] == MSG_ERROR) s->done = 1;
            } else if (p[0] == MSG_DONE) {
                if (n != 33) goto malformed;
                s->stats.files = (size_t)get64(p + 1); s->stats.binary = (size_t)get64(p + 9);
                s->stats.skipped = (size_t)get64(p + 17); s->stats.errors = (size_t)get64(p + 25);
                s->saw_done = s->done = 1;
            } else goto malformed;
            s->used -= n + 4;
            memmove(s->input, s->input + n + 4, s->used);
            changed = 1;
            if (s->done) break;
        }
        if (s->done || !budget) break;
        size_t room = sizeof s->input - s->used;
        if (room > budget) room = budget;
        ssize_t n = recv(s->fd, s->input + s->used, room, MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n <= 0) {
            if (!s->saw_done) base_copy_z(s->error, sizeof s->error, _("File search worker stopped before completing"));
            s->done = 1; changed = 1; break;
        }
        s->used += (size_t)n; budget -= (size_t)n;
    }
    stop_or_reap(s, s->done);
    return *s->error ? -1 : changed;
malformed:
    base_copy_z(s->error, sizeof s->error, _("Malformed or oversized file search result")); s->done = 1;
    stop_or_reap(s, 1);
    return -1;
}
int edit_filesearch_fd(const struct edit_filesearch *s) { return s ? s->fd : -1; }
int edit_filesearch_done(const struct edit_filesearch *s) { return !s || s->done; }
const char *edit_filesearch_error(const struct edit_filesearch *s) { return s ? s->error : _("No search"); }
const char *edit_filesearch_warning(const struct edit_filesearch *s) { return s ? s->warning : ""; }
size_t edit_filesearch_count(const struct edit_filesearch *s) { return s ? s->count : 0; }
struct edit_filematch *edit_filesearch_match(struct edit_filesearch *s, size_t i) { return s && i < s->count ? &s->matches[i] : NULL; }
void edit_filesearch_free(struct edit_filesearch *s)
{
    if (!s) return;
    stop_or_reap(s, 1);
    for (size_t i = 0; i < s->count; i++) { free(s->matches[i].path); free(s->matches[i].preview); }
    free(s->matches); search_free(&s->pattern); free(s->source_pattern); free(s);
}

/* One-file preparation is explicit, separate from the asynchronous scan. The
 * privileged UI never opens a path here, even for snapshot revalidation. */
static int recv_exact(int fd, void *data, size_t n)
{
    unsigned char *p = data;
    while (n) {
        struct pollfd pollfd = {fd, POLLIN, 0};
        int rc;
        do rc = poll(&pollfd, 1, 10000); while (rc < 0 && errno == EINTR);
        if (rc <= 0) return rc == 0 ? ETIMEDOUT : errno;
        ssize_t k = recv(fd, p, n, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return EIO;
        p += k; n -= (size_t)k;
    }
    return 0;
}
static int user_snapshot(const char *path, char **text, size_t *len, struct file_format *format, uint8_t digest[20])
{
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) < 0) return errno;
    pid_t pid = fork();
    if (pid < 0) { int e = errno; close(pair[0]); close(pair[1]); return e; }
    if (!pid) {
        const struct base_fd_map keep = { pair[1], 3 };
        if (base_child_prepare_fds(&keep, 1, 0) < 0) _exit(127);
        pair[1] = keep.dst;
        unsigned char header[44] = {0};
        struct edit_file_image image = {0};
        int err = drop_user();
        if (!err) err = load_snapshot(path, 1, &image);
        put32(header, (uint32_t)err); put64(header + 4, image.length);
        put32(header + 12, (uint32_t)image.format.encoding);
        put32(header + 16, (uint32_t)image.format.bom);
        put32(header + 20, (uint32_t)image.format.eol);
        memcpy(header + 24, image.digest, DIGEST_SIZE);
        if (!base_write_all(pair[1], header, sizeof header, 1) && !err)
            (void)base_write_all(pair[1], image.text, image.length, 1);
        free(image.text); close(pair[1]); _exit(0);
    }
    close(pair[1]);
    unsigned char header[44];
    int err = recv_exact(pair[0], header, sizeof header);
    char *content = NULL;
    if (!err) err = (int)get32(header);
    size_t n = 0;
    if (!err) {
        if (get64(header + 4) > FILE_MAX || get32(header + 12) >= ENC_COUNT || get32(header + 16) > 1 || get32(header + 20) > EOL_CR) err = EPROTO;
        else {
            n = (size_t)get64(header + 4); content = malloc(n + 1);
            if (!content) err = ENOMEM;
            else err = recv_exact(pair[0], content, n);
        }
    }
    close(pair[0]);
    if (err) (void)kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    if (err) { free(content); return err; }
    content[n] = '\0'; *text = content; *len = n;
    *format = (struct file_format){(int)get32(header + 12), (int)get32(header + 16), (int)get32(header + 20)};
    memcpy(digest, header + 24, 20);
    return 0;
}
/* The text a replacement is checked against: *CURRENT (an open buffer) or
 * PATH's disk snapshot (user_snapshot, then owned by *OWNED). Its disk and
 * normalized digests must still be WANT and WANT_TEXT: 0, ESTALE or an errno. */
static int recheck(const char *path, const char **current, size_t *len, char **owned, struct file_format *format,
                   const uint8_t want[20], const uint8_t want_text[20], uint8_t digest[20], uint8_t td[20])
{
    if (*current) {
        if (*len > FILE_MAX) return EFBIG;
        file_blob_digest(*current, *len, digest);
    } else {
        int err = user_snapshot(path, owned, len, format, digest);
        *current = *owned;
        if (err) return err;
    }
    file_blob_digest(*current, *len, td);
    return memcmp(want, digest, 20) || memcmp(want_text, td, 20) ? ESTALE : 0;
}
int edit_filesearch_prepare(struct edit_filesearch *s, const char *path, const char *replace,
                            const char *current, size_t len, struct edit_filesearch_plan *plan, char *error, size_t size)
{
    if (!error) size = 0;
    base_copy_z(error, size, "");
    if (!plan) return EINVAL;
    memset(plan, 0, sizeof *plan);
    if (!s || !path || !replace || !s->done || *s->error) {
        base_copy_z(error, size, _("Wait for a successful search before replacing")); return EINVAL;
    }
    struct edit_filematch *first = NULL;
    size_t count = 0;
    for (size_t i = 0; i < s->count; i++) if (s->matches[i].checked && !strcmp(s->matches[i].path, path)) {
        if (!first) first = &s->matches[i];
        count++;
    }
    if (!first) { base_copy_z(error, size, _("No checked matches for this file")); return ENOENT; }
    if (!!current != first->from_buffer) { base_copy_z(error, size, _("Open-document snapshot must be replaced in its buffer")); return EINVAL; }
    char *owned = NULL;
    struct file_format format = {ENC_UTF8, 0, EOL_LF};
    uint8_t digest[20], td[20];
    int err = recheck(path, &current, &len, &owned, &format, first->digest, first->text_digest, digest, td);
    struct buffer b = {0};
    struct replacement *r = NULL;
    if (!err && (buffer_init(&b) < 0 || buffer_set(&b, current, len) < 0)) err = ENOMEM;
    /* The worker compiles under the user's IDs. The editor only needs its
     * own copy for checked replacements, and reuses it across files. */
    if (!err && !s->pattern.re && search_compile(&s->pattern, s->source_pattern, s->mode, s->match_case) < 0) err = EINVAL;
    if (!err && !(r = calloc(count, sizeof *r))) err = ENOMEM;
    size_t used = 0, previous = 0, output_len = len;
    for (size_t i = 0; i < s->count && !err; i++) {
        struct edit_filematch *m = &s->matches[i];
        if (!m->checked || strcmp(m->path, path)) continue;
        size_t start, end;
        if (memcmp(m->digest, digest, 20) || memcmp(m->text_digest, td, 20) || m->from_buffer != first->from_buffer ||
            m->start < previous || m->end < m->start || m->end > len ||
            !search_find(&s->pattern, &b, m->start, 0, 0, len, &start, &end) || start != m->start || end != m->end) { err = ESTALE; break; }
        size_t rn;
        char *replacement = search_replacement(&s->pattern, &b, replace, (int)used + 1, &rn);
        if (!replacement) { err = ENOMEM; break; }
        if (rn > FILE_MAX - (output_len - (end - start))) { free(replacement); err = EFBIG; break; }
        output_len = output_len - (end - start) + rn;
        r[used++] = (struct replacement){start, end - start, replacement, rn}; previous = end;
    }
    if (!err && buffer_replace_many(&b, r, used) < 0) err = ENOMEM;
    if (!err) {
        plan->length = buffer_length(&b); plan->text = buffer_dup(&b, 0, plan->length); plan->path = strdup(path);
        if (!plan->text || !plan->path) err = ENOMEM;
        else {
            plan->replacements = used; plan->format = format; plan->from_buffer = first->from_buffer;
            memcpy(plan->digest, digest, 20); memcpy(plan->text_digest, td, 20);
        }
    }
    for (size_t i = 0; i < used; i++) free((char *)r[i].text);
    free(r); buffer_free(&b); free(owned);
    if (err) {
        edit_filesearch_plan_free(plan);
        base_copy_z(error, size, err == ESTALE ? _("File or buffer changed since the search; search again") : strerror(err));
    }
    return err;
}
int edit_filesearch_plan_validate(const struct edit_filesearch_plan *p, const char *current, size_t len)
{
    if (!p || !p->path || !p->text || !!current != p->from_buffer) return EINVAL;
    uint8_t digest[20], td[20];
    char *owned = NULL; struct file_format f;
    int err = recheck(p->path, &current, &len, &owned, &f, p->digest, p->text_digest, digest, td);
    free(owned); return err;
}
void edit_filesearch_plan_free(struct edit_filesearch_plan *p)
{
    if (p) { free(p->path); free(p->text); memset(p, 0, sizeof *p); }
}
