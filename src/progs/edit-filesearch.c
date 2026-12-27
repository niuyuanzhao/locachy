/* Asynchronous file search: a permanently unprivileged worker and a bounded,
 * fragmented result stream. Text and replacements use edit-search unchanged. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "base.h"
#include "exec.h"
#include "file-io.h"
#include "edit-filesearch.h"
#include "edit-search.h"
#include <glib.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <grp.h>
#include <limits.h>
#include <linux/openat2.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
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
enum { WORKER_FD = 3 };
/* Private to a parent and its forked child. Fixed-width native records are
 * copied out of the stream instead of dereferencing potentially unaligned bytes. */
struct frame_header { uint32_t size, type; };
struct match_record {
    uint64_t start, end, line, column;
    uint32_t path_len, preview_len, from_buffer, reserved;
    uint8_t digest[DIGEST_SIZE], text_digest[DIGEST_SIZE];
};
struct snapshot_record {
    uint64_t length;
    uint32_t error, encoding, bom, eol;
    uint8_t digest[DIGEST_SIZE];
    uint32_t reserved;
};
_Static_assert(sizeof(struct frame_header) == 8 && sizeof(struct match_record) == 88 &&
               sizeof(struct edit_filesearch_stats) == 32 && sizeof(struct snapshot_record) == 48,
               "File-search records must not contain implicit padding");

struct edit_filesearch_state {
    struct edit_filesearch search; /* public first member */
    struct base_child child;
    unsigned char input[FRAME_MAX + sizeof(struct frame_header)];
    size_t used, bytes;
    struct search pattern;
    char *source_pattern;
    int mode, match_case, follow_links, capacity;
};
struct worker {
    int fd, stopped, warned;
    const struct edit_filesearch_options *o;
    struct search *search;
    struct edit_filesearch_stats stats;
    size_t matches, bytes;
    GHashTable *directories, *overlays;
};
struct search_folder {
    char *path;
    dev_t dev;
    ino_t ino;
};

/* Root initializes the user's supplementary groups via the sandbox. A caller
 * without that privilege must already have the user's IDs and no extra groups. */
static int worker_sandbox(struct base_child_sandbox *sandbox, struct base_user *user)
{
    if (base_user(EDIT_USER, user) < 0 || user->uid != EDIT_USER) return EACCES;
    if (!user->gid) return EINVAL;
    *sandbox = (struct base_child_sandbox){ .uid = EDIT_USER, .gid = user->gid, .user = user->name,
        .flags = BASE_SANDBOX_IDS | BASE_SANDBOX_NNP | BASE_SANDBOX_PDEATHSIG | BASE_SANDBOX_NO_ROOT };
    if (geteuid() == 0) {
        sandbox->flags |= *user->name ? BASE_SANDBOX_INITGROUPS : BASE_SANDBOX_CLEAR_GROUPS;
        return 0;
    }
    if (getuid() != EDIT_USER || geteuid() != EDIT_USER || getgid() != user->gid || getegid() != user->gid)
        return EACCES;
    int have = getgroups(0, NULL), n = 0;
    if (have <= 0) return have < 0 ? EACCES : 0;
    (void)getgrouplist(user->name, user->gid, NULL, &n);
    if (n <= 0 || n > 65536) return EACCES;
    gid_t *groups = malloc(((size_t)n + (size_t)have) * sizeof *groups);
    if (!groups) return ENOMEM;
    gid_t *actual = groups + n;
    int ok = getgrouplist(user->name, user->gid, groups, &n) >= 0 && getgroups(have, actual) == have;
    for (int i = 0; i < have && ok; i++) {
        int j = 0;
        while (j < n && actual[i] != groups[j]) j++;
        ok = j < n;
    }
    free(groups);
    return ok ? 0 : EACCES;
}

static int start_worker(struct base_child *child, int (*entry)(void *), const void *arg, char *error, size_t size)
{
    struct base_user user;
    struct base_child_sandbox sandbox;
    int err = worker_sandbox(&sandbox, &user);
    if (err) {
        base_copy_z(error, size, _("Cannot permanently switch file search to uid 1000"));
        errno = err; return -1;
    }
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0) {
        const struct base_fd_map map = { pair[1], WORKER_FD };
        const struct base_child_spec spec = { .entry = entry, .entry_arg = (void *)arg,
            .map = &map, .nmaps = 1, .sandbox = &sandbox,
            .flags = BASE_CHILD_CLOSE_FDS | BASE_CHILD_DEFAULT_NULL };
        int rc = base_child_start(child, &spec);
        err = errno;
        close(pair[1]);
        if (rc == 0) return pair[0];
        close(pair[0]);
    } else err = errno;
    base_copy_z(error, size, strerror(err));
    errno = err; return -1;
}

static void close_worker(struct base_child *child, int *fd)
{
    if (*fd >= 0) { close(*fd); *fd = -1; }
    if (child->pid > 0) base_child_dispose(child);
}

static int frame(int fd, uint32_t type, const void *payload, size_t n)
{
    struct frame_header header = { (uint32_t)n, type };
    if (!n || n > FRAME_MAX) return -1;
    return base_write_all(fd, &header, sizeof header, 1) || base_write_all(fd, payload, n, 1) ? -1 : 0;
}
static void text_frame(int fd, uint32_t type, const char *text)
{
    size_t n = strlen(text);
    (void)frame(fd, type, text, n > 1023 ? 1023 : n);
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

/* The worker already dropped its IDs. Resolve every component without links
 * when requested, then read the exact descriptor (O_NONBLOCK for special files).
 * For a child of an enumerated directory, dir is its pinned descriptor. */
static int search_open(int dir, const char *path, int follow, int extra)
{
    int flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY | extra;
    if (follow || dir != AT_FDCWD) return openat(dir, path, flags | (follow ? 0 : O_NOFOLLOW));
    return base_openat2(dir, path, flags, RESOLVE_NO_SYMLINKS);
}
static int load_snapshot(int fd, struct edit_file_image *image)
{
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
    const unsigned char *bytes = (const unsigned char *)text, *cursor = bytes + m->cursor;
    while (cursor < bytes + start) {
        if (base_utf8_decode(&cursor, bytes + len) == '\n') { m->line++; m->col = 1; } else m->col++;
    }
    m->cursor = (size_t)(cursor - bytes);
    size_t lno = buffer_line_of(m->buf, start);
    size_t ls = buffer_line_start(m->buf, lno), le = buffer_line_end(m->buf, lno);
    size_t first = start - ls > 160 ? start - 160 : ls;
    while (first < start && ((unsigned char)text[first] & 0xC0) == 0x80) first++;
    size_t stop = le - first > PREVIEW_MAX ? first + PREVIEW_MAX : le;
    while (stop > first && stop < len && ((unsigned char)text[stop] & 0xC0) == 0x80) stop--;
    struct match_record record = { .start = start, .end = end, .line = m->line, .column = m->col,
        .from_buffer = m->overlay };
    size_t vn = stop - first, pn = strlen(path);
    if (pn > FRAME_MAX - sizeof record - vn) { warning(w, path, ENAMETOOLONG); return 1; }
    size_t n = sizeof record + pn + vn;
    if (w->matches == RESULTS_MAX || n + sizeof(struct edit_filematch) > RESULTS_BYTES - w->bytes) {
        text_frame(w->fd, MSG_ERROR, _("Search result limit reached (100000 matches / 64 MiB)"));
        w->stopped = 1; return 1;
    }
    unsigned char *p = malloc(n);
    if (!p) { w->stopped = 1; text_frame(w->fd, MSG_ERROR, _("No memory")); return 1; }
    record.path_len = (uint32_t)pn; record.preview_len = (uint32_t)vn;
    memcpy(record.digest, m->digest, DIGEST_SIZE); memcpy(record.text_digest, m->text_digest, DIGEST_SIZE);
    memcpy(p, &record, sizeof record); memcpy(p + sizeof record, path, pn);
    unsigned char *preview = p + sizeof record + pn;
    for (size_t i = 0; i < vn; i++) {
        unsigned char c = (unsigned char)text[first + i];
        preview[i] = c < 32 ? ' ' : c;
    }
    int rc = frame(w->fd, MSG_MATCH, p, n);
    free(p);
    w->matches++; w->bytes += n + sizeof(struct edit_filematch);
    if (rc) { w->stopped = 1; return 1; }
    return 0;
}

static void scan_file(struct worker *w, const char *path, const char *source, size_t source_len, int dir, const char *entry)
{
    struct edit_file_image image = {0};
    if (source) {
        if (source_len > FILE_MAX) { w->stats.skipped++; warning(w, path, EFBIG); return; }
        image.length = source_len;
        file_blob_digest(source, source_len, image.digest);
    } else {
        int err = load_snapshot(search_open(dir, entry, w->o->follow_links, 0), &image);
        if (err == EILSEQ) { w->stats.binary++; free(image.text); return; }
        if (err) { w->stats.skipped++; warning(w, path, err); free(image.text); return; }
    }
    w->stats.files++;
    const char *text = source ? source : image.text;
    size_t len = image.length;
    struct buffer b = {0};
    if (buffer_init(&b) < 0 || buffer_set(&b, text, len, 0) < 0) {
        buffer_free(&b); warning(w, path, ENOMEM); free(image.text); return;
    }
    struct file_matches m = { .worker = w, .buf = &b, .path = path, .text = text,
        .digest = image.digest, .len = len, .line = 1, .col = 1, .overlay = source != NULL };
    file_blob_digest(text, len, m.text_digest);
    if (!w->stopped) search_each(w->search, &b, 0, len, emit_file_match, &m);
    buffer_free(&b);
    free(image.text);
}
static int run_worker(void *arg)
{
    const struct edit_filesearch_options *o = arg;
    struct search pattern = {0};
    if (search_compile(&pattern, o->pattern, o->mode, o->match_case) < 0) {
        text_frame(WORKER_FD, MSG_ERROR, pattern.error); search_free(&pattern); return 0;
    }
    struct worker w = {.fd = WORKER_FD, .o = o, .search = &pattern};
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
            if (selected(&w, rel, slash ? slash + 1 : s->path, 0))
                scan_file(&w, s->path, s->text, s->length, AT_FDCWD, s->path);
        }
        g_hash_table_unref(paths);
    } else {
        /* Every queued path starts with this root and a separator, so its
         * relative spelling can be read from the same allocation. */
        size_t root_len = strlen(o->root);
        size_t prefix = root_len + (o->root[root_len - 1] != '/');
        GArray *stack = g_array_new(FALSE, FALSE, sizeof(struct search_folder));
        struct search_folder first = { .path = strdup(o->root) };
        if (!first.path) { text_frame(w.fd, MSG_ERROR, _("No memory")); w.stopped = 1; }
        else g_array_append_val(stack, first);
        while (stack->len && !w.stopped) {
            struct search_folder queued = g_array_index(stack, struct search_folder, stack->len - 1);
            g_array_set_size(stack, stack->len - 1);
            g_autofree char *folder = queued.path;
            int dfd = search_open(AT_FDCWD, folder, o->follow_links, O_DIRECTORY);
            if (dfd < 0) { warning(&w, folder, errno); continue; }
            struct stat self;
            /* Reopen the recorded directory, not a newly substituted entry. */
            int err = fstat(dfd, &self) < 0 ? errno :
                queued.ino && (self.st_dev != queued.dev || self.st_ino != queued.ino) ? ESTALE : 0;
            if (err) { warning(&w, folder, err); close(dfd); continue; }
            char key[100];
            snprintf(key, sizeof key, "%ju:%ju", (uintmax_t)self.st_dev, (uintmax_t)self.st_ino);
            if (g_hash_table_contains(w.directories, key)) { close(dfd); continue; }
            if (g_hash_table_size(w.directories) >= SOURCE_MAX) {
                text_frame(w.fd, MSG_ERROR, _("Directory limit reached (100000)")); w.stopped = 1;
                close(dfd); break;
            }
            g_hash_table_add(w.directories, g_strdup(key));
            DIR *dir = fdopendir(dfd);
            if (!dir) { warning(&w, folder, errno); close(dfd); continue; }
            size_t dp = strlen(folder);
            struct dirent *ent;
            while (!w.stopped) {
                errno = 0; ent = readdir(dir);
                if (!ent) { if (errno) warning(&w, folder, errno); break; }
                if (!strcmp(ent->d_name, ".") || !strcmp(ent->d_name, "..") ||
                    (!o->hidden && ent->d_name[0] == '.')) continue;
                size_t dn = strlen(ent->d_name);
                char *path = dp <= SIZE_MAX - dn - 2 ? malloc(dp + dn + 2) : NULL;
                if (!path) { warning(&w, folder, ENOMEM); break; }
                snprintf(path, dp + dn + 2, "%s%s%s", folder, folder[dp - 1] != '/' ? "/" : "", ent->d_name);
                const char *rel = path + prefix;
                struct stat st;
                if (fstatat(dfd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0) warning(&w, path, errno);
                else {
                    int link = S_ISLNK(st.st_mode);
                    if (link && !o->follow_links) { free(path); continue; }
                    if (link && fstatat(dfd, ent->d_name, &st, 0) < 0) warning(&w, path, errno);
                    else if (S_ISDIR(st.st_mode)) {
                        if (o->recursive && selected(&w, rel, ent->d_name, 1)) {
                            if (stack->len >= SOURCE_MAX) { text_frame(w.fd, MSG_ERROR, _("Directory queue limit reached")); w.stopped = 1; }
                            else {
                                struct search_folder next = {path, st.st_dev, st.st_ino};
                                g_array_append_val(stack, next); path = NULL;
                            }
                        }
                    } else if (S_ISREG(st.st_mode) && selected(&w, rel, ent->d_name, 0)) {
                        char *ckey = g_canonicalize_filename(path, NULL);
                        const struct edit_search_source *overlay = g_hash_table_lookup(w.overlays, ckey);
                        g_free(ckey);
                        /* Keep the buffer's canonical UI path so replacement finds
                         * the open document rather than a different path spelling. */
                        scan_file(&w, overlay ? overlay->path : path, overlay ? overlay->text : NULL,
                                  overlay ? overlay->length : 0, dfd, ent->d_name);
                    }
                }
                free(path);
            }
            closedir(dir);
        }
        for (guint i = 0; i < stack->len; i++) g_free(g_array_index(stack, struct search_folder, i).path);
        g_array_unref(stack);
    }
    if (!w.stopped) (void)frame(w.fd, MSG_DONE, &w.stats, sizeof w.stats);
    g_hash_table_unref(w.overlays); g_hash_table_unref(w.directories); search_free(&pattern);
    return 0;
}

struct edit_filesearch *edit_filesearch_start(const struct edit_filesearch_options *o, char *error, size_t size)
{
    if (!error) size = 0;
    base_copy_z(error, size, "");
    if (!o || !o->pattern || o->mode < SEARCH_PLAIN || o->mode > SEARCH_REGEX || !search_valid(o->pattern, o->mode)) {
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
    struct edit_filesearch_state *state = calloc(1, sizeof *state);
    if (!state) { base_copy_z(error, size, _("No memory")); return NULL; }
    state->source_pattern = strdup(o->pattern); state->mode = o->mode; state->match_case = o->match_case;
    state->follow_links = o->follow_links;
    if (!state->source_pattern) { free(state); base_copy_z(error, size, _("No memory")); return NULL; }
    struct edit_filesearch *s = &state->search;
    s->fd = start_worker(&state->child, run_worker, o, error, size);
    if (s->fd < 0) { edit_filesearch_free(s); return NULL; }
    return s;
}
int edit_filesearch_read(struct edit_filesearch *s)
{
    if (!s) return -1;
    if (s->done) return *s->error ? -1 : 0;
    struct edit_filesearch_state *state = (struct edit_filesearch_state *)s;
    size_t budget = READ_BUDGET;
    int changed = 0;
    while (!s->done) {
        while (state->used >= sizeof(struct frame_header)) {
            struct frame_header header;
            memcpy(&header, state->input, sizeof header);
            size_t n = header.size;
            if (!n || n > FRAME_MAX) goto malformed;
            size_t total = sizeof header + n;
            if (state->used < total) break;
            const unsigned char *p = state->input + sizeof header;
            if (header.type == MSG_MATCH) {
                struct match_record record;
                if (n < sizeof record) goto malformed;
                memcpy(&record, p, sizeof record); p += sizeof record;
                size_t pn = record.path_len, vn = record.preview_len;
                if (!pn || vn > PREVIEW_MAX || (uint64_t)pn + vn != n - sizeof record ||
                    record.from_buffer > 1 || record.reserved || record.start > record.end || record.end > FILE_MAX ||
                    !record.line || record.line > FILE_MAX + 1 || !record.column || record.column > FILE_MAX + 1 ||
                    memchr(p, 0, pn + vn) || s->count == RESULTS_MAX ||
                    n + sizeof(struct edit_filematch) > RESULTS_BYTES - state->bytes) goto malformed;
                if (!base_grow(&s->matches, &state->capacity, s->count + 1, sizeof *s->matches)) goto no_memory;
                struct edit_filematch m = { .path = strndup((const char *)p, pn),
                    .preview = strndup((const char *)p + pn, vn), .start = record.start, .end = record.end,
                    .line = record.line, .column = record.column, .from_buffer = record.from_buffer, .checked = 1 };
                if (!m.path || !m.preview) { free(m.path); free(m.preview); goto no_memory; }
                memcpy(m.digest, record.digest, DIGEST_SIZE); memcpy(m.text_digest, record.text_digest, DIGEST_SIZE);
                s->matches[s->count++] = m; state->bytes += n + sizeof m;
            } else if (header.type == MSG_WARNING || header.type == MSG_ERROR) {
                if (memchr(p, 0, n)) goto malformed;
                char *out = header.type == MSG_ERROR ? s->error : s->warning;
                size_t sz = header.type == MSG_ERROR ? sizeof s->error : sizeof s->warning;
                snprintf(out, sz, "%.*s", (int)n, (const char *)p);
                if (header.type == MSG_ERROR) s->done = 1;
            } else if (header.type == MSG_DONE) {
                if (n != sizeof s->stats) goto malformed;
                memcpy(&s->stats, p, n);
                s->done = 1;
            } else goto malformed;
            state->used -= total;
            memmove(state->input, state->input + total, state->used);
            changed = 1;
            if (s->done) break;
        }
        if (s->done || !budget) break;
        size_t room = sizeof state->input - state->used;
        if (room > budget) room = budget;
        ssize_t n = recv(s->fd, state->input + state->used, room, MSG_DONTWAIT);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        if (n <= 0) {
            int rc = state->child.pid > 0 ? base_child_step(&state->child, NULL, 0) : 1;
            if (n == 0 && rc == 0) break; /* EOF can precede the child's final exit. */
            base_copy_z(s->error, sizeof s->error, rc < 0 ? _("Cannot permanently switch file search to uid 1000") :
                        _("File search worker stopped before completing"));
            s->done = 1; break;
        }
        state->used += (size_t)n; budget -= (size_t)n;
    }
    goto finish;
malformed:
    base_copy_z(s->error, sizeof s->error, _("Malformed or oversized file search result"));
    goto failed;
no_memory:
    base_copy_z(s->error, sizeof s->error, _("No memory"));
failed:
    s->done = 1;
finish:
    if (s->done) close_worker(&state->child, &s->fd);
    return *s->error ? -1 : changed;
}
void edit_filesearch_free(struct edit_filesearch *s)
{
    if (!s) return;
    struct edit_filesearch_state *state = (struct edit_filesearch_state *)s;
    close_worker(&state->child, &s->fd);
    for (size_t i = 0; i < s->count; i++) { free(s->matches[i].path); free(s->matches[i].preview); }
    free(s->matches); search_free(&state->pattern); free(state->source_pattern); free(state);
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
struct snapshot_request { const char *path; int follow_links; };
static int snapshot_worker(void *arg)
{
    struct edit_file_image image = {0};
    const struct snapshot_request *request = arg;
    int err = load_snapshot(search_open(AT_FDCWD, request->path, request->follow_links, 0), &image);
    struct snapshot_record header = { .length = image.length, .error = (uint32_t)err,
        .encoding = image.format.encoding, .bom = image.format.bom, .eol = image.format.eol };
    memcpy(header.digest, image.digest, DIGEST_SIZE);
    if (!base_write_all(WORKER_FD, &header, sizeof header, 1) && !err)
        (void)base_write_all(WORKER_FD, image.text, image.length, 1);
    free(image.text);
    return 0;
}
static int user_snapshot(const char *path, int follow_links, char **text, size_t *len, struct file_format *format, uint8_t digest[DIGEST_SIZE])
{
    struct base_child child;
    const struct snapshot_request request = {path, follow_links};
    int fd = start_worker(&child, snapshot_worker, &request, NULL, 0);
    if (fd < 0) return errno;
    struct snapshot_record header;
    int err = recv_exact(fd, &header, sizeof header);
    char *content = NULL;
    size_t n = 0;
    if (err) {
        if (base_child_step(&child, NULL, 0) < 0) err = errno;
    } else if (header.reserved || header.error > INT_MAX) err = EPROTO;
    else if (header.error) err = (int)header.error;
    else if (header.length > FILE_MAX || header.encoding >= ENC_COUNT || header.bom > 1 || header.eol > EOL_CR)
        err = EPROTO;
    else {
        n = (size_t)header.length;
        content = malloc(n + 1);
        err = content ? recv_exact(fd, content, n) : ENOMEM;
    }
    close_worker(&child, &fd);
    if (err) { free(content); return err; }
    content[n] = '\0'; *text = content; *len = n;
    *format = (struct file_format){(int)header.encoding, (int)header.bom, (int)header.eol};
    memcpy(digest, header.digest, DIGEST_SIZE);
    return 0;
}
/* The text a replacement is checked against: *CURRENT (an open buffer) or
 * PATH's disk snapshot (user_snapshot, then owned by *OWNED). Its disk and
 * normalized digests must still be WANT and WANT_TEXT: 0, ESTALE or an errno. */
static int recheck(const char *path, int follow_links, const char **current, size_t *len, char **owned, struct file_format *format,
                   const uint8_t want[DIGEST_SIZE], const uint8_t want_text[DIGEST_SIZE], uint8_t digest[DIGEST_SIZE], uint8_t td[DIGEST_SIZE])
{
    if (*current) {
        if (*len > FILE_MAX) return EFBIG;
        file_blob_digest(*current, *len, digest);
    } else {
        int err = user_snapshot(path, follow_links, owned, len, format, digest);
        *current = *owned;
        if (err) return err;
    }
    file_blob_digest(*current, *len, td);
    return memcmp(want, digest, DIGEST_SIZE) || memcmp(want_text, td, DIGEST_SIZE) ? ESTALE : 0;
}
int edit_filesearch_prepare(struct edit_filesearch *s, const char *path, const char *replace,
                            const char *current, size_t len, struct edit_filesearch_plan *plan, char *error, size_t size)
{
    if (!error) size = 0;
    base_copy_z(error, size, "");
    if (!plan) return EINVAL;
    memset(plan, 0, sizeof *plan);
    if (!s || !path || !replace || !s->done || *s->error) {
        base_copy_z(error, size, s ? _("Wait for a successful search before replacing") : _("No search")); return EINVAL;
    }
    struct edit_filesearch_state *state = (struct edit_filesearch_state *)s;
    const struct edit_filematch *first = NULL;
    size_t count = 0;
    for (size_t i = 0; i < s->count; i++) if (s->matches[i].checked && !strcmp(s->matches[i].path, path)) {
        if (!first) first = &s->matches[i];
        count++;
    }
    if (!first) { base_copy_z(error, size, _("No checked matches for this file")); return ENOENT; }
    if (!!current != first->from_buffer) { base_copy_z(error, size, _("Open-document snapshot must be replaced in its buffer")); return EINVAL; }
    char *owned = NULL;
    struct file_format format = {ENC_UTF8, 0, EOL_LF};
    uint8_t digest[DIGEST_SIZE], td[DIGEST_SIZE];
    int err = recheck(path, state->follow_links, &current, &len, &owned, &format, first->digest, first->text_digest, digest, td);
    struct buffer b = {0};
    struct replacement *r = NULL;
    if (!err && (buffer_init(&b) < 0 || buffer_set(&b, current, len, 0) < 0)) err = ENOMEM;
    /* The worker compiles under the user's IDs. The editor only needs its
     * own copy for checked replacements, and reuses it across files. */
    if (!err && !state->pattern.re && search_compile(&state->pattern, state->source_pattern, state->mode, state->match_case) < 0) err = EINVAL;
    if (!err && !(r = calloc(count, sizeof *r))) err = ENOMEM;
    size_t used = 0, previous = 0, output_len = len;
    for (size_t i = 0; i < s->count && !err; i++) {
        const struct edit_filematch *m = &s->matches[i];
        if (!m->checked || strcmp(m->path, path)) continue;
        size_t start, end;
        if (memcmp(m->digest, digest, DIGEST_SIZE) || memcmp(m->text_digest, td, DIGEST_SIZE) || m->from_buffer != first->from_buffer ||
            m->start < previous || m->end < m->start || m->end > len ||
            !search_find(&state->pattern, &b, m->start, 0, 0, len, &start, &end) || start != m->start || end != m->end) { err = ESTALE; break; }
        size_t rn;
        char *replacement = search_replacement(&state->pattern, &b, replace, (int)used + 1, &rn);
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
            plan->follow_links = state->follow_links;
            memcpy(plan->digest, digest, DIGEST_SIZE); memcpy(plan->text_digest, td, DIGEST_SIZE);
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
    uint8_t digest[DIGEST_SIZE], td[DIGEST_SIZE];
    char *owned = NULL; struct file_format f;
    int err = recheck(p->path, p->follow_links, &current, &len, &owned, &f, p->digest, p->text_digest, digest, td);
    free(owned); return err;
}
void edit_filesearch_plan_free(struct edit_filesearch_plan *p)
{
    if (p) { free(p->path); free(p->text); memset(p, 0, sizeof *p); }
}
