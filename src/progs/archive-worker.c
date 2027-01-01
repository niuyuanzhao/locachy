/*
 * archive-worker: one operation on an archive for archive (archive-proto.h),
 * as the user in its sandbox. libarchive reads and writes what it can, as
 * Ark's libarchive plugin does: its extraction flags and path rules, the
 * overwrite question, adding and removing by writing the archive again.
 * 7-Zip (ARCHIVE_7Z, the 7zip optional component) does what libarchive
 * cannot: encrypted 7z and RAR, and 7z with a password or an encrypted file
 * list. A password reaches 7-Zip on its standard input, never in argv.
 *   archive-worker list ARCHIVE
 *   archive-worker extract [-p] [-s] [-n NAME] [-b BASE] ARCHIVE DEST [ENTRY...]
 *       -p keep the paths, -s a subfolder as Ark's "Extract here" decides,
 *       -n into subfolder NAME, -b BASE/ taken off the paths
 *   archive-worker test ARCHIVE
 *   archive-worker create [-l LEVEL] [-v BYTES] [-P] [-H] ARCHIVE DIR FILE...
 *       FILE relative to DIR; -P a password (the first line of stdin),
 *       -H the file list encrypted too (7z), -v volumes of BYTES
 *   archive-worker add [-i INSIDE] ARCHIVE DIR FILE...
 *   archive-worker delete ARCHIVE ENTRY...
 *   archive-worker hash ARCHIVE
 *   archive-worker remove DIR      (a preview's folder, in ARCHIVE_PREVIEW_DIR)
 * ENTRY is a path as list gave it (escaped). Options come before ARCHIVE:
 * what follows it (entries, files) is never read as one.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <archive.h>
#include <archive_entry.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <locale.h>
#include <openssl/evp.h>
#include <search.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "archive-proto.h"
#include "base.h"
#include "exec.h"

#ifdef ARCHIVE_7Z_TEST_PATH
#undef ARCHIVE_7Z
#define ARCHIVE_7Z ARCHIVE_7Z_TEST_PATH
#endif

#define MAX_VOLUMES 999
#define BLOCK 65536

static char archive_path[PATH_MAX];
static char *vols[MAX_VOLUMES + 1];
static int nvols;
static int raw;                      /* a file only compressed (gzip, xz...) */
static char raw_entry[NAME_MAX + 1]; /* its one entry: the file's name before */
static char password[1024];
static int have_password, password_refused, password_asks;
static volatile sig_atomic_t stop;
static char temp_path[PATH_MAX];  /* removed if the operation does not finish */
static char scratch[2][PATH_MAX]; /* folders of this run (0: 7-Zip's new archive), removed at the end */
static int warning_count;

/* Where an archive is written: a hidden file beside it, renamed over it at
 * the end; or volumes NAME.001, NAME.002 ... of vol_size bytes each. */
static struct output {
    int fd, vol, committed;
    long long vol_size, in_vol;
    dev_t dev;
    ino_t ino;
    struct { dev_t dev; ino_t ino; } created[MAX_VOLUMES];
} out = { .fd = -1 };

static void on_term(int sig) { (void)sig; stop = 1; }

/* ---- Messages ---- */

/* A line of fields (NULL ends them), each escaped. */
static void emit(const char *type, ...)
{
    static char field[ARCHIVE_LINE];
    va_list ap;
    if (strcmp(type, "W") == 0) warning_count++;
    va_start(ap, type);
    fputs(type, stdout);
    for (const char *f = va_arg(ap, const char *); f; f = va_arg(ap, const char *)) {
        archive_escape(f, field, sizeof field);
        putchar('\t');
        fputs(field, stdout);
    }
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

__attribute__((noreturn))
static void finish(int status)
{
    /* Remove unfinished temporary file, scratch folders, and partial volumes. */
    if (temp_path[0]) unlink(temp_path);
    for (int i = 0; i < 2; i++) if (scratch[i][0]) base_remove_tree(scratch[i]);
    for (int i = 1; !out.committed && out.vol_size && i <= out.vol; i++) {
        char path[PATH_MAX];
        struct stat st;
        if (snprintf(path, sizeof path, "%s.%03d", archive_path, i) < (int)sizeof path && lstat(path, &st) == 0 &&
            st.st_dev == out.created[i - 1].dev && st.st_ino == out.created[i - 1].ino) unlink(path);
    }
    exit(status);
}

__attribute__((format(printf, 1, 2), noreturn))
static void fail(const char *fmt, ...)
{
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    emit("X", msg, NULL);
    finish(WORKER_FAILED);
}

/* snprintf, where a cut path would be a wrong one: the operation fails. */
__attribute__((format(printf, 3, 4)))
static void path_fmt(char *out, size_t size, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out, size, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= size) fail("a name or path is too long");
}

/* archive's answer to a question: a line, without its newline. */
static void answer(char *out, size_t size)
{
    if (!fgets(out, (int)size, stdin)) snprintf(out, size, "c");
    out[strcspn(out, "\n")] = '\0';
}

static int ask_password(void)
{
    char line[sizeof password + 2];
    emit("Q", "password", password_asks++ ? "again" : NULL, NULL);
    answer(line, sizeof line);
    if (line[0] != 'p') { password_refused = 1; return 0; }
    path_fmt(password, sizeof password, "%s", line + 1);
    have_password = 1;
    return 1;
}

/* ---- Names ---- */

static void absolute(const char *path)
{
    char cwd[PATH_MAX];
    if (path[0] == '/') path_fmt(archive_path, sizeof archive_path, "%s", path);
    else if (!getcwd(cwd, sizeof cwd)) fail("cannot read the current folder: %s", strerror(errno));
    else if (base_path_join(archive_path, sizeof archive_path, cwd, path) < 0) fail("a name or path is too long");
}

/* The volume suffix of name (".001", ".part1.rar"): its length, or 0. */
static size_t volume_suffix(const char *name)
{
    size_t n = strlen(name);
    if (n > 4 && name[n - 4] == '.' && isdigit((unsigned char)name[n - 3]) &&
        isdigit((unsigned char)name[n - 2]) && isdigit((unsigned char)name[n - 1])) return 4;
    if (archive_ends_with(name, ".rar")) {
        size_t i = n - 4;
        while (i > 0 && isdigit((unsigned char)name[i - 1])) i--;
        if (i < n - 4 && i >= 5 && strncasecmp(name + i - 5, ".part", 5) == 0) return n - (i - 5) - 4;
    }
    return 0;
}

/* The archive's name without its archive suffixes (Ark's completeBaseName):
 * "photos" for photos.tar.gz, photos.7z.001 or photos.part1.rar. */
static void stem(const char *path, char *out, size_t size)
{
    snprintf(out, size, "%s", base_path_name(path));
    size_t v = volume_suffix(out), n = strlen(out);
    if (v == 4) out[n - 4] = '\0';
    else if (v) memmove(out + n - 4 - v, out + n - 4, 5);
    for (int i = 0; archive_suffixes[i]; i++) {
        if (archive_ends_with(out, archive_suffixes[i])) {
            out[strlen(out) - strlen(archive_suffixes[i])] = '\0';
            return;
        }
    }
    char *dot = strrchr(out, '.');
    if (dot && dot != out) *dot = '\0';
}

/* The volumes of archive_path, in order: name.001 name.002 ..., or
 * name.part1.rar name.part2.rar ..., or name.rar name.r00 name.r01 ...; just
 * the archive otherwise. And whether it is a file that is only compressed
 * (by its name, as Ark's libarchive plugin reads such types with libarchive's
 * raw format alone): its one entry named as the file was before (Ark's
 * uncompressedFileName). */
static void find_volumes(void)
{
    static const char *const compressed[] = { ".gz", ".bz2", ".xz", ".zst", ".lz4", ".lzma", ".lz", ".Z", ".lzo", NULL };
    char base[PATH_MAX], path[PATH_MAX];
    struct stat st;
    size_t n = strlen(archive_path), v = volume_suffix(archive_path);
    int first = 1, last = MAX_VOLUMES;
    const char *fmt = NULL;
    nvols = 0;
    if (v == 4) {
        snprintf(base, sizeof base, "%.*s", (int)(n - 4), archive_path);
        fmt = "%s.%03d";
    } else if (v) {
        snprintf(base, sizeof base, "%.*s", (int)(n - 4 - (v - 5)), archive_path);
        fmt = "%s%0*d.rar";
    } else if (archive_ends_with(archive_path, ".rar")) {
        vols[nvols++] = strdup(archive_path);
        snprintf(base, sizeof base, "%.*s", (int)(n - 4), archive_path);
        fmt = "%s.r%02d";
        first = 0;
        last = 99;
    }
    for (int i = first; fmt && i <= last; i++) {
        if (v && v != 4) path_fmt(path, sizeof path, fmt, base, (int)(v - 5), i);
        else path_fmt(path, sizeof path, fmt, base, i);
        if (stat(path, &st) != 0) break;
        vols[nvols++] = strdup(path);
    }
    if (nvols == 0) vols[nvols++] = strdup(archive_path);
    vols[nvols] = NULL;
    snprintf(raw_entry, sizeof raw_entry, "%s", base_path_name(archive_path));
    for (int i = 0; compressed[i]; i++) {
        if (archive_ends_with(raw_entry, compressed[i])) {
            raw_entry[strlen(raw_entry) - strlen(compressed[i])] = '\0';
            raw = !archive_ends_with(raw_entry, ".tar");
            break;
        }
    }
}

/* An entry's path as Ark takes it: no "./" or "/" at the start, none at the
 * end; "/" and "//" (static libraries) are not entries: 0 then. Reject any
 * path containing a ".." component or leading '/' after normalization. */
static int clean_path(const char *in, char *out, size_t size)
{
    if (!in || !in[0] || strcmp(in, "/") == 0 || strcmp(in, "//") == 0) return 0;
    while (in[0] == '.' && in[1] == '/') in += 2;
    in += strspn(in, "/");
    if (!in[0]) in = ".";
    size_t n = strlen(in);
    while (n > 1 && in[n - 1] == '/') n--;
    if (n >= size) return 0;
    for (const char *p = in; *p;) {
        size_t len = strcspn(p, "/");
        if (len == 2 && p[0] == '.' && p[1] == '.') return 0;
        p += len;
        p += strspn(p, "/");
    }
    memcpy(out, in, n);
    out[n] = '\0';
    return 1;
}

static int chosen(const char *path, char **entries, int n)
{
    for (int i = 0; i < n; i++) {
        if (base_path_has_prefix(path, entries[i])) return 1;
    }
    return n == 0;
}

/* ---- 7-Zip ---- */

static int sz_feed(const void *data, size_t size, void *arg)
{
    return base_lines_feed(arg, data, size);
}

#define SZ_WARNINGS 32

struct sz_out {
    int wrong_password;
    int emit_errors;    /* emit each "ERROR: " line as W (test mode) */
    char error[512];
    int block;          /* the warning a line goes to (1-based); 0 none, -1 one not kept */
    int nwarnings, more_warnings;
    char warning[SZ_WARNINGS][512];
};

/* 7-Zip's lines that matter in any operation (arg: its sz_out): its errors,
 * and what it warns of, for a run that ends with its status 1 ("Warning (Non
 * fatal error(s))"): each block that starts with an upper-case WARNING or
 * ERROR line ("WARNINGS:", "WARNING: Cannot find 1 file", "ERROR: ...") and
 * ends at a blank line is one message, its lines joined. */
static int sz_errors(const char *line, size_t len, void *arg)
{
    (void)len;
    struct sz_out *o = arg;
    if (strstr(line, "Wrong password") || strstr(line, "Can not open encrypted archive")) o->wrong_password = 1;
    int error_line = strncmp(line, "ERROR: ", 7) == 0;
    if (error_line && o->emit_errors) emit("W", "", line + 7, NULL);
    if (!o->error[0] && (error_line || strncmp(line, "ERRORS:", 7) == 0))
        base_copy_z(o->error, sizeof o->error, line + (error_line ? 7 : 0));
    const char *text = line;
    if (!line[0]) {
        o->block = 0;
        return 0;
    }
    if (strncmp(line, "WARNING", 7) == 0 || strncmp(line, "ERROR", 5) == 0) {
        const char *colon = strchr(line, ':');
        text = colon ? colon + 1 : "";
        text += strspn(text, " ");
        if (o->nwarnings < SZ_WARNINGS) {
            o->warning[o->nwarnings][0] = '\0';
            o->block = ++o->nwarnings;
        } else {
            o->more_warnings++;
            o->block = -1;
        }
    }
    if (o->block <= 0 || !text[0]) return 0;
    base_append(o->warning[o->block - 1], sizeof o->warning[0], "; ", "%s", text);
    return 0;
}

/* 7-Zip stays in the worker's group so cancellation also reaches it.
 * With retry_pw != 0, repeats until the password works or the user gives up.
 * o (the start of what on_line takes) is what it said. */
static int run_7z(const char *const *fixed, char **extra, int nextra, const char *dir,
                  int (*on_line)(const char *, size_t, void *), struct sz_out *o, int retry_pw, int disk_paths)
{
    int k = 0;
    while (fixed[k]) k++;
    char **argv = calloc((size_t)(k + nextra + 2), sizeof *argv);
    if (!argv) fail("out of memory");
    argv[0] = ARCHIVE_7Z;
    for (int i = 0; i < k; i++) argv[1 + i] = (char *)fixed[i];
    char **args = argv + 1 + k;
    for (int i = 0; i < nextra; i++) {
        args[i] = extra[i];
        if (args[i][0] != '@') continue;
        /* Disk path prefixes preserve the file name; archive filters must
         * match verbatim or fail closed, never become 7-Zip listfiles. */
        if (!disk_paths) fail("%s: entry names starting with '@' are not supported with 7-Zip", args[i]);
        if (asprintf(&args[i], "./%s", extra[i]) < 0) fail("out of memory");
    }
    int emit_err = o->emit_errors;
    for (;;) {
        memset(o, 0, sizeof *o);
        o->emit_errors = emit_err;
        char line[ARCHIVE_LINE], input[sizeof password + 1];
        /* One line: 7-Zip asks once (it does not ask again to verify). */
        size_t len = have_password ? (size_t)snprintf(input, sizeof input, "%s\n", password) : 0;
        struct base_lines lines = { .buf = line, .cap = sizeof line,
            .flags = BASE_LINES_CR | BASE_LINES_LF | BASE_LINES_EOF | BASE_LINES_KEEP_PREFIX,
            .line = on_line, .arg = o };
        struct base_child child;
        int rc = base_child_start(&child, &(struct base_child_spec){
            .path = ARCHIVE_7Z, .argv = argv, .flags = BASE_CHILD_CLOSE_FDS | BASE_CHILD_MERGE_ERR | BASE_CHILD_DEFAULT_NULL,
            .sandbox = &(struct base_child_sandbox){ .cwd = dir },
            .input = len ? input : NULL, .input_len = len,
            .out = { .feed = sz_feed, .arg = &lines }, .grace_ms = 200,
        });
        if (rc == 0) {
            while (!stop) {
                struct pollfd fds[BASE_CHILD_POLL_MAX];
                int timeout;
                size_t count = base_child_pollfds(&child, fds, &timeout);
                int ready = poll(fds, count, timeout);
                if (ready < 0 && errno != EINTR) { rc = -1; break; }
                rc = base_child_step(&child, fds, ready < 0 ? 0 : count);
                if (rc) break;
            }
            base_child_close(&child);
        }
        explicit_bzero(input, sizeof input);
        if (stop) finish(WORKER_CANCELLED);
        if (rc < 0) fail("7-Zip: %s", strerror(errno));
        base_lines_finish(&lines);
        on_line("", 0, o); /* end the last block */
        if (!retry_pw || !o->wrong_password) {
            for (int i = 0; i < nextra; i++) if (args[i] != extra[i]) free(args[i]);
            free(argv);
            return WIFEXITED(child.status) ? WEXITSTATUS(child.status) : 255;
        }
        if (!ask_password()) finish(WORKER_NO_PASSWORD);
    }
}

/* ---- Reading with libarchive ---- */

static const char *on_passphrase(struct archive *a, void *arg)
{
    (void)a;
    (void)arg;
    return !password_refused && ask_password() ? password : NULL;
}

static struct archive *open_reader(void)
{
    struct archive *a = archive_read_new();
    if (!a) fail("out of memory");
    archive_read_support_filter_all(a);
    if (raw) archive_read_support_format_raw(a);
    else archive_read_support_format_all(a);
    archive_read_set_passphrase_callback(a, NULL, on_passphrase);
    if (have_password) archive_read_add_passphrase(a, password);
    if (archive_read_open_filenames(a, (const char **)vols, BLOCK) != ARCHIVE_OK) {
        fail("%s", archive_error_string(a));
    }
    return a;
}

static int next_entry(struct archive *a, struct archive_entry **e)
{
    int r;
    do r = archive_read_next_header(a, e); while (r == ARCHIVE_RETRY && !stop);
    if (stop) finish(WORKER_CANCELLED);
    return r;
}

/* What an archive is, from its entries' headers. */
struct scan {
    int encrypted, headers, entries, sevenzip, readonly, refused;
    char format_name[64], filters[128];
    int warned;
    char list_warning[512];
    char top[PATH_MAX];  /* the first part of the entries' paths... */
    int single_top, top_dir; /* ...the same for all, and a folder */
};

/* An entry counted into s, and with show said (E). */
static void count_entry(struct scan *s, int show, const char *path, char type, long long size, time_t mtime,
                        unsigned mode, const char *user, const char *group, const char *link, int enc)
{
    size_t n = strcspn(path, "/");
    if (s->entries == 0) {
        snprintf(s->top, sizeof s->top, "%.*s", (int)n, path);
        s->single_top = 1;
    } else if (strlen(s->top) != n || strncmp(s->top, path, n) != 0) {
        s->single_top = 0;
    }
    s->top_dir |= path[n] == '/' || type == 'd';
    s->entries++;
    s->encrypted |= enc;
    if (!show) return;
    char t[2] = { type, 0 }, sz[32], mt[32], md[16];
    snprintf(sz, sizeof sz, "%lld", size);
    snprintf(mt, sizeof mt, "%lld", (long long)mtime);
    snprintf(md, sizeof md, "%o", mode & 07777);
    emit("E", path, t, sz, mt, md, user ? user : "", group ? group : "", link ? link : "", enc ? "1" : "0", NULL);
}

/* An entry's path for an archive's entry e (a compressed file's: the file's
 * own name). */
static const char *entry_name(struct archive_entry *e)
{
    const char *p = archive_entry_pathname_utf8(e);
    if (!p) p = archive_entry_pathname(e);
    return p ? p : "";
}

/* 1: a usable entry, 0: ar format metadata, -1: a refused entry. */
static int entry_path(struct archive *a, struct archive_entry *e, char *out, size_t size)
{
    const char *name = raw ? raw_entry : entry_name(e);
    if (clean_path(name, out, size)) return 1;
    if ((archive_format(a) & ARCHIVE_FORMAT_BASE_MASK) == ARCHIVE_FORMAT_AR &&
        (!strcmp(name, "/") || !strcmp(name, "//"))) return 0;
    return -1;
}

/* 7-Zip's -slt listing: blocks of "Key = value" lines. */
struct sz_list {
    struct sz_out out; /* first: the member that run_7z resets */
    struct scan *s;
    int show;
    struct sz_fields {
        char path[PATH_MAX], attr[64], user[64], group[64], link[PATH_MAX], size[32], mtime[32], folder[4], enc[4];
    } f;
};

static int sz_list_line(const char *line, size_t len, void *arg)
{
    struct sz_list *l = arg;
    struct sz_fields *f = &l->f;
    const struct { const char *key; char *dst; size_t size; } keys[] = {
        { "Path", f->path, sizeof f->path }, { "Size", f->size, sizeof f->size },
        { "Modified", f->mtime, sizeof f->mtime }, { "Attributes", f->attr, sizeof f->attr },
        { "Folder", f->folder, sizeof f->folder }, { "Encrypted", f->enc, sizeof f->enc },
        { "User", f->user, sizeof f->user }, { "Group", f->group, sizeof f->group },
        { "Symbolic Link", f->link, sizeof f->link }, { "Link", f->link, sizeof f->link },
    };
    const char *eq = strstr(line, " = ");
    sz_errors(line, len, &l->out);
    if (!line[0] || strncmp(line, "Path = ", 7) == 0) {
        char path[PATH_MAX];
        if (f->path[0] && clean_path(f->path, path, sizeof path)) {
            int dir = f->folder[0] == '+' || f->attr[0] == 'D';
            unsigned mode = dir ? 0755 : 0644;
            const char *unix_mode = strchr(f->attr, ' ');
            struct tm tm = { 0 };
            time_t mtime = 0;
            if (unix_mode && strlen(unix_mode + 1) >= 10) {
                static const char bits[] = "rwxrwxrwx";
                mode = 0;
                for (int i = 0; i < 9; i++) mode = (mode << 1) | (unix_mode[2 + i] == bits[i]);
                dir |= unix_mode[1] == 'd';
            }
            if (strptime(f->mtime, "%Y-%m-%d %H:%M:%S", &tm)) {
                tm.tm_isdst = -1;
                mtime = mktime(&tm);
            }
            count_entry(l->s, l->show, path, dir ? 'd' : unix_mode && unix_mode[1] == 'l' ? 'l' : 'f', atoll(f->size),
                        mtime, mode, f->user, f->group, f->link, f->enc[0] == '+');
        } else if (f->path[0]) {
            l->s->refused++;
        }
        memset(&l->f, 0, sizeof l->f);
    }
    if (!eq) return 0;
    size_t key_len = (size_t)(eq - line);
    for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) {
        if (strlen(keys[i].key) == key_len && memcmp(line, keys[i].key, key_len) == 0) {
            size_t n = base_copy_z(keys[i].dst, keys[i].size, eq + 3);
            if (keys[i].dst == f->path && eq[3 + n]) { f->path[0] = '\0'; l->s->refused++; }
            break;
        }
    }
    return 0;
}

/* What the archive is; with show, its entries said (E); with verb, fails when
 * 7-Zip is needed and absent. An encrypted file list is 7-Zip's to read (the
 * password asked first), or it fails. */
static void scan(struct scan *s, int show, const char *verb)
{
    struct archive_entry *e;
    int r;
    find_volumes();
    memset(s, 0, sizeof *s);
    struct archive *a = open_reader();
    while ((r = next_entry(a, &e)) == ARCHIVE_OK || r == ARCHIVE_WARN) {
        char path[PATH_MAX];
        int use = entry_path(a, e, path, sizeof path);
        if (r == ARCHIVE_WARN) {
            s->warned = 1;
            if (show) emit("W", entry_name(e), archive_error_string(a), NULL);
        }
        if (use <= 0) { s->refused += use < 0; continue; }
        mode_t ft = archive_entry_filetype(e);
        const char *link = archive_entry_hardlink(e);
        char type = link ? 'h' : ft == AE_IFDIR ? 'd' : ft == AE_IFREG ? 'f' : ft == AE_IFLNK ? 'l' : 'o';
        count_entry(s, show, path, type, archive_entry_size_is_set(e) ? (long long)archive_entry_size(e) : 0,
                    archive_entry_mtime(e), archive_entry_mode(e), archive_entry_uname(e), archive_entry_gname(e),
                    link ? link : archive_entry_symlink(e), archive_entry_is_encrypted(e) != 0);
    }
    int format = archive_format(a) & ARCHIVE_FORMAT_BASE_MASK;
    snprintf(s->format_name, sizeof s->format_name, "%s", archive_format_name(a) ? archive_format_name(a) : "");
    for (int i = 0; i < archive_filter_count(a); i++) {
        if (archive_filter_code(a, i) == ARCHIVE_FILTER_NONE) continue;
        base_append(s->filters, sizeof s->filters, ",", "%s", archive_filter_name(a, i));
    }
    const char *why = r != ARCHIVE_EOF ? archive_error_string(a) : NULL;
    char msg[512];
    snprintf(msg, sizeof msg, "%s", why ? why : "cannot read the archive");
    /* Libarchive cannot take these formats' passwords. */
    int external_password = format == ARCHIVE_FORMAT_7ZIP || format == ARCHIVE_FORMAT_RAR ||
                            format == ARCHIVE_FORMAT_RAR_V5;
    int headers = why && strstr(why, "ncrypt") && external_password;
    archive_read_free(a);
    if (r != ARCHIVE_EOF && !headers) fail("%s", msg);
    if (headers) {
        if (access(ARCHIVE_7Z, X_OK) != 0) fail("The file list of this archive is encrypted: 7-Zip opens it (settings, Optional Components)");
        static struct sz_list l;
        const char *args[] = { "l", "-slt", "-ba", "-sccUTF-8", "--", archive_path, NULL };
        memset(&l, 0, sizeof l);
        l.s = s;
        l.show = show;
        s->headers = s->sevenzip = 1;
        s->entries = s->refused = s->warned = 0;
        if (!have_password && !ask_password()) finish(WORKER_NO_PASSWORD);
        int rc = run_7z(args, NULL, 0, NULL, sz_list_line, &l.out, 1, 0);
        if (rc != 0 && (rc != 1 || !s->entries))
            fail("7-Zip: %s", l.out.error[0] ? l.out.error : "cannot read the complete archive listing");
        if (rc == 1) {
            s->warned = 1;
            base_copy_z(s->list_warning, sizeof s->list_warning, l.out.error[0] ? l.out.error : l.out.warning[0][0] ?
                        l.out.warning[0] : "7-Zip ended with a warning (status 1) without saying which");
            if (show) emit("W", "", s->list_warning, NULL);
        }
    } else if (s->encrypted && external_password) {
        s->sevenzip = access(ARCHIVE_7Z, X_OK) == 0;
        if (verb && !s->sevenzip)
            fail("This archive is encrypted: 7-Zip %s it (settings, Optional Components)", verb);
    }
    if (!verb) { /* Only list and rewrite need to know whether writing is possible. */
        char dir[PATH_MAX];
        archive_dir_of(archive_path, dir, sizeof dir);
        int writable = s->sevenzip ? format == ARCHIVE_FORMAT_7ZIP
                                   : (format == ARCHIVE_FORMAT_TAR || format == ARCHIVE_FORMAT_ZIP || format == ARCHIVE_FORMAT_7ZIP) &&
                                     !(s->encrypted && external_password);
        s->readonly = s->warned || !writable || raw || nvols > 1 || access(archive_path, W_OK) != 0 || access(dir, W_OK) != 0;
    }
}

/* ---- Extracting ---- */

struct extract {
    int preserve;          /* the entries' folders made too */
    const char *base;      /* taken off the paths (Ark: the root node) */
    char **entries;        /* the chosen ones (and what is in them); none: all */
    int nentries;
    int conflict, written; /* reply for future conflicts: O (overwrite), S (skip), or 0 */
};

/* Where the entry at path goes, relative to the destination; 0: nowhere. */
static int target_path(const struct extract *x, const char *path, int dir, char *out, size_t size)
{
    if (x->base && x->base[0] && base_path_has_prefix(path, x->base)) {
        if (path[strlen(x->base)] == '\0') return 0;
        path += strlen(x->base) + 1;
    }
    if (!x->preserve) {
        if (dir) return 0;
        path = base_path_name(path);
    }
    snprintf(out, size, "%s", path);
    return out[0] && strcmp(out, ".") != 0;
}

/* Whether target, which may be there already, is written: the user is asked
 * (Ark's overwrite query: overwrite, skip, all of either, another name;
 * a folder over a file is not renamed). Cancelling ends the operation. */
static int resolve(struct extract *x, char *target, size_t size, int dir)
{
    struct stat st;
    for (;;) {
        if (lstat(target, &st) != 0 || (dir && S_ISDIR(st.st_mode))) return 1;
        if (x->conflict) return x->conflict == 'O';
        char a[PATH_MAX + 2];
        emit("Q", "exists", target, dir ? "1" : "0", NULL);
        answer(a, sizeof a);
        if (a[0] == 'O' || a[0] == 'S') x->conflict = a[0];
        if (a[0] == 'o' || a[0] == 'O') return 1;
        if (a[0] == 's' || a[0] == 'S') return 0;
        if (a[0] == 'r' && !dir && archive_plain_name(a + 1)) {
            char *slash = strrchr(target, '/');
            size_t keep = slash ? (size_t)(slash - target) + 1 : 0;
            snprintf(target + keep, size - keep, "%s", a + 1);
        } else if (a[0] != 'r') {
            finish(WORKER_CANCELLED);
        }
    }
}

/* Pass no writer for integrity checks. An archive reader supplies its logical
 * stream when rewriting; disk extraction and disk input use blocks. */
static int copy_data(struct archive *a, struct archive *w, const char *path, int disk, int rewrite)
{
    static long long done_bytes, last;
    static char stream[BLOCK];
    const void *buf;
    size_t len;
    la_int64_t off = 0;
    for (;;) {
        if (stop) finish(WORKER_CANCELLED);
        if (rewrite) {
            la_ssize_t n = archive_read_data(a, stream, sizeof stream);
            if (n <= 0) return n ? -1 : 0;
            buf = stream;
            len = (size_t)n;
        } else {
            int r = archive_read_data_block(a, &buf, &len, &off);
            if (r == ARCHIVE_EOF) return 0;
            if (r != ARCHIVE_OK) return -1;
        }
        if (w && (disk ? archive_write_data_block(w, buf, len, off) < 0 :
                        archive_write_data(w, buf, len) != (la_ssize_t)len)) return -2;
        done_bytes += len > (size_t)(LLONG_MAX - done_bytes) ? LLONG_MAX - done_bytes : (long long)len;
        if (done_bytes - last >= 256 * 1024 || !len) {
            char n[32];
            snprintf(n, sizeof n, "%lld", done_bytes);
            emit("P", n, path, NULL);
            last = done_bytes;
        }
    }
}

/* Open every parent component of target relative to out_fd without following
 * symlinks, returning the parent directory fd (caller closes it, unless it is
 * out_fd) and the final component name in *base. Returns -1 if any component
 * is a symlink, ".", ".." or otherwise escapes out_fd. */
static int pin_target_parent(int out_fd, const char *target, const char **base, int create)
{
    if (!target || !target[0] || target[0] == '/') { errno = EINVAL; return -1; }
    int cur = out_fd;
    const char *p = target;
    for (;;) {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        if (len == 0 || len > NAME_MAX || (len == 1 && p[0] == '.') || (len == 2 && p[0] == '.' && p[1] == '.')) {
            if (cur != out_fd) close(cur);
            errno = EINVAL;
            return -1;
        }
        if (!slash) {
            *base = p;
            return cur;
        }
        char comp[NAME_MAX + 1];
        memcpy(comp, p, len);
        comp[len] = '\0';
        int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        int next = openat(cur, comp, flags);
        if (next < 0 && errno == ENOENT && create && (mkdirat(cur, comp, 0755) == 0 || errno == EEXIST))
            next = openat(cur, comp, flags);
        if (cur != out_fd) base_close(cur);
        if (next < 0) return -1;
        cur = next;
        p = slash + 1;
    }
}

/* What 7-Zip put in staging (relative to out_fd, the destination), moved to
 * where it goes, asking as extract_libarchive asks. Never traverse symlinks in
 * staging or in the destination directory. */
static void move_staged(struct extract *x, int out_fd, int stage_fd, const char *rel)
{
    int dup_fd = fcntl(stage_fd, F_DUPFD_CLOEXEC, 3);
    DIR *d = dup_fd >= 0 ? fdopendir(dup_fd) : NULL;
    if (!d) {
        base_close(dup_fd);
        emit("W", rel, strerror(errno), NULL);
        return;
    }
    for (;;) {
        if (stop) finish(WORKER_CANCELLED);
        errno = 0;
        struct dirent *de = readdir(d);
        if (!de) {
            if (errno) emit("W", rel, strerror(errno), NULL);
            break;
        }
        char path[PATH_MAX], target[PATH_MAX];
        struct stat st, old;
        if (!archive_plain_name(de->d_name)) continue;
        path_fmt(path, sizeof path, "%s%s%s", rel, rel[0] ? "/" : "", de->d_name);
        if (fstatat(stage_fd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            emit("W", path, strerror(errno), NULL);
            continue;
        }
        int dir = S_ISDIR(st.st_mode);
        if (target_path(x, path, dir, target, sizeof target)) {
            if (!resolve(x, target, sizeof target, dir)) {
                emit("W", path, "skipped", NULL);
                continue;
            }
            const char *base = NULL;
            int pfd = pin_target_parent(out_fd, target, &base, 0);
            int rc = -1;
            if (pfd >= 0 && dir) {
                if (fstatat(pfd, base, &old, AT_SYMLINK_NOFOLLOW) == 0 && !S_ISDIR(old.st_mode)) unlinkat(pfd, base, 0);
                rc = mkdirat(pfd, base, (st.st_mode & 07777) | 0700);
                if (rc < 0 && errno == EEXIST) {
                    if (fstatat(pfd, base, &old, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(old.st_mode)) rc = 0;
                    else if (errno == EEXIST) errno = ELOOP;
                }
            } else if (pfd >= 0) rc = renameat(stage_fd, de->d_name, pfd, base);
            if (pfd != out_fd) base_close(pfd);
            if (rc < 0) {
                emit("W", path, strerror(errno), NULL);
                continue;
            }
            x->written = 1;
        }
        if (dir) {
            int sub_fd = openat(stage_fd, de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (sub_fd < 0) emit("W", path, strerror(errno), NULL);
            else {
                move_staged(x, out_fd, sub_fd, path);
                close(sub_fd);
            }
        }
    }
    if (closedir(d) != 0) emit("W", rel, strerror(errno), NULL);
}

static void op_extract(int argc, char **argv)
{
    struct extract x = { 0 };
    struct scan s;
    const char *name = NULL;
    char out_dir[PATH_MAX];
    int auto_sub = 0, c;
    while ((c = getopt(argc, argv, "+psn:b:")) != -1) {
        if (c == 'p') x.preserve = 1;
        else if (c == 's') auto_sub = 1;
        else if (c == 'n') name = optarg;
        else if (c == 'b') x.base = optarg;
        else fail("extract: unknown option");
    }
    if (argc - optind < 2) fail("extract: ARCHIVE DEST [ENTRY...]");
    absolute(argv[optind]);
    x.entries = argv + optind + 2;
    x.nentries = argc - optind - 2;
    for (int i = 0; i < x.nentries; i++) archive_decode(x.entries[i], x.entries[i], strlen(x.entries[i]) + 1, 0);
    if (x.base) archive_decode(x.base, (char *)x.base, strlen(x.base) + 1, 0);
    scan(&s, 0, "extracts");
    /* Where the files go: dest; with name, its subfolder name; with auto_sub,
     * as Ark's "Extract here" does: one folder in the archive comes out as it
     * is (into "name (1)" when there is one of its name already), more than
     * one thing into a folder named as the archive, one file as it is. */
    const char *dest = argv[optind + 1];
    snprintf(out_dir, sizeof out_dir, "%s", dest);
    if (base_mkdir_p(dest, 0755) != 0) fail("%s: %s", dest, strerror(errno));
    if (name && name[0]) {
        if (!archive_plain_name(name)) fail("%s: not a folder name", name);
        path_fmt(out_dir, sizeof out_dir, "%s/%s", dest, name);
        if (base_mkdir_p(out_dir, 0755) != 0) fail("%s: %s", out_dir, strerror(errno));
    } else if (auto_sub && s.entries > 0) {
        char sub[NAME_MAX + 1] = "", want[NAME_MAX + 1] = "";
        struct stat st;
        int rpm = strstr(s.filters, "rpm") != NULL, make_sub = 0;
        if (s.single_top && s.top_dir && archive_plain_name(s.top) && !(rpm && strcmp(s.top, "usr") == 0)) {
            path_fmt(out_dir, sizeof out_dir, "%s/%s", dest, s.top);
            if (lstat(out_dir, &st) != 0) snprintf(out_dir, sizeof out_dir, "%s", dest);
            else { path_fmt(want, sizeof want, "%s", s.top); make_sub = 1; }
        } else if (s.entries > 1 || rpm || (s.single_top && s.top_dir && !archive_plain_name(s.top))) {
            stem(archive_path, want, sizeof want);
            make_sub = 1;
        }
        if (make_sub) {
            if (!want[0]) snprintf(want, sizeof want, "%s", base_path_name(archive_path));
            if (archive_suggest_name(dest, want, sub, sizeof sub) < 0) fail("a name or path is too long");
            path_fmt(out_dir, sizeof out_dir, "%s/%s", dest, sub);
            if (mkdir(out_dir, 0755) != 0 && errno != EEXIST) fail("%s: %s", out_dir, strerror(errno));
        }
    }
    int out_fd = open(out_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (out_fd < 0 || fchdir(out_fd) != 0) {
        int saved = errno;
        if (out_fd >= 0) close(out_fd);
        fail("%s: %s", out_dir, strerror(saved));
    }
    if (s.sevenzip) {
        char out_opt[PATH_MAX + 2];
        struct sz_out o = { 0 };
        if (s.encrypted && !have_password && !ask_password()) finish(WORKER_NO_PASSWORD);
        path_fmt(scratch[1], sizeof scratch[1], ".archive-XXXXXX");
        if (!mkdtemp(scratch[1])) { scratch[1][0] = '\0'; fail(".archive-XXXXXX: %s", strerror(errno)); }
        snprintf(out_opt, sizeof out_opt, "-o%s", scratch[1]);
        const char *fixed[] = { "x", "-y", "-bd", "-spd", "-sccUTF-8", out_opt, "--", archive_path, NULL };
        int rc = run_7z(fixed, x.entries, x.nentries, NULL, sz_errors, &o, 1, 0);
        if (rc >= 2) fail("7-Zip: %s", o.error[0] ? o.error : "the archive could not be extracted");
        int stage_fd = openat(out_fd, scratch[1], O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (stage_fd < 0) fail("%s: %s", scratch[1], strerror(errno));
        move_staged(&x, out_fd, stage_fd, "");
        close(stage_fd);
        if (s.refused) emit("W", "", "some archive entry names could not be read", NULL);
        if (!rc && s.list_warning[0]) emit("W", "", s.list_warning, NULL);
        if (rc == 1) {
            /* 7-Zip went on past what it warned of: what it extracted is in place
             * (perhaps not all of it), and the warnings are said. */
            char more[64];
            for (int i = 0; i < o.nwarnings; i++) {
                if (o.warning[i][0]) emit("W", "", o.warning[i], NULL);
            }
            snprintf(more, sizeof more, "%d more warnings from 7-Zip", o.more_warnings);
            if (o.more_warnings) emit("W", "", more, NULL);
            if (warning_count == 0) emit("W", "", "7-Zip ended with a warning (status 1) without saying which", NULL);
        }
    } else {
        struct archive *a = open_reader(), *w = archive_write_disk_new();
        struct archive_entry *e;
        int r;
        if (!w) fail("out of memory");
        archive_write_disk_set_standard_lookup(w);
        while ((r = next_entry(a, &e)) == ARCHIVE_OK || r == ARCHIVE_WARN) {
            char path[PATH_MAX], target[PATH_MAX], link[PATH_MAX], to[PATH_MAX], staged[PATH_MAX], scratch_path[PATH_MAX];
            int use = entry_path(a, e, path, sizeof path);
            if (r == ARCHIVE_WARN || use < 0)
                emit("W", entry_name(e), r == ARCHIVE_WARN ? archive_error_string(a) : "entry path refused", NULL);
            if (use <= 0 || !chosen(path, x.entries, x.nentries)) continue;
            int dir = archive_entry_filetype(e) == AE_IFDIR;
            if (!target_path(&x, path, dir, target, sizeof target)) continue;
            if (!resolve(&x, target, sizeof target, dir)) { emit("W", path, "skipped", NULL); continue; }
            if (archive_entry_hardlink(e)) {
                if (!clean_path(archive_entry_hardlink(e), link, sizeof link) || !target_path(&x, link, 0, to, sizeof to)) {
                    emit("W", path, "hard link target path refused", NULL);
                    continue;
                }
                archive_entry_copy_hardlink(e, to);
            }
            int parent = out_fd, stage = -1;
            const char *base = NULL;
            if (!dir) {
                parent = pin_target_parent(out_fd, target, &base, 1);
                if (parent < 0) { emit("W", path, strerror(errno), NULL); continue; }
                path_fmt(scratch_path, sizeof scratch_path, "/proc/self/fd/%d/.archive-XXXXXX", parent);
                if (!mkdtemp(scratch_path)) {
                    emit("W", path, strerror(errno), NULL);
                    if (parent != out_fd) close(parent);
                    continue;
                }
                base_copy_z(scratch[0], sizeof scratch[0], scratch_path);
                const char *name = base_path_name(scratch_path);
                stage = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (snprintf(staged, sizeof staged, "%.*s%s/item", (int)(base - target), target, name) >= (int)sizeof staged) {
                    base_close(stage);
                    base_remove_tree(scratch[0]);
                    scratch[0][0] = '\0';
                    if (parent != out_fd) close(parent);
                    emit("W", path, "a name or path is too long", NULL);
                    continue;
                }
            }
            archive_entry_copy_pathname(e, dir ? target : staged);
            /* Ark's flags: no absolute paths, no "..", nothing through a link. */
            archive_write_disk_set_options(w, ARCHIVE_EXTRACT_TIME | ARCHIVE_EXTRACT_SECURE_NOABSOLUTEPATHS |
                                                  ARCHIVE_EXTRACT_SECURE_NODOTDOT | ARCHIVE_EXTRACT_SECURE_SYMLINKS |
                                                  (archive_entry_sparse_count(e) > 0 ? ARCHIVE_EXTRACT_SPARSE : 0));
            int cc = -1;
            if (dir || stage >= 0) {
                int h = archive_write_header(w, e);
                if (h != ARCHIVE_OK) emit("W", path, archive_error_string(w), NULL);
                if (h >= ARCHIVE_WARN) {
                    cc = copy_data(a, w, path, 1, 0);
                    if (cc < 0) emit("W", path, archive_error_string(cc == -1 ? a : w), NULL);
                    int done = archive_write_finish_entry(w);
                    if (done != ARCHIVE_OK) emit("W", path, archive_error_string(w), NULL);
                    if (done < ARCHIVE_WARN) cc = -1;
                }
            } else emit("W", path, strerror(errno), NULL);
            if (!dir) {
                struct stat st;
                if (!cc && (fstatat(stage, "item", &st, AT_SYMLINK_NOFOLLOW) != 0 ||
                    (S_ISREG(st.st_mode) && !archive_entry_hardlink(e) && archive_entry_size_is_set(e) &&
                     st.st_size != archive_entry_size(e)))) {
                    emit("W", path, "extracted file has an unexpected size", NULL);
                    cc = -1;
                }
                if (!cc && !stop && renameat(stage, "item", parent, base) < 0) {
                    emit("W", path, strerror(errno), NULL);
                    cc = -1;
                }
                base_close(stage);
                base_remove_tree(scratch[0]);
                scratch[0][0] = '\0';
                if (parent != out_fd) close(parent);
            }
            if (stop) finish(WORKER_CANCELLED);
            if (password_refused) finish(WORKER_NO_PASSWORD);
            if (!cc) x.written = 1;
        }
        if (r != ARCHIVE_EOF) emit("W", "", archive_error_string(a), NULL);
        if (archive_write_close(w) != ARCHIVE_OK) emit("W", "", archive_error_string(w), NULL);
        archive_write_free(w);
        archive_read_free(a);
    }
    close(out_fd);
    if (warning_count && !x.written) fail("no requested entries could be extracted");
    emit("D", out_dir, NULL);
    if (warning_count) finish(WORKER_PARTIAL);
}

/* ---- Writing ---- */

/* Check the saved target against writers outside the folder lock protocol. */
static void check_target(const struct stat *version)
{
    struct stat st;
    int exists = lstat(archive_path, &st) == 0;
    if (version ? !exists || !base_stat_matches(&st, version, BASE_STAT_CONTENT) : exists || errno != ENOENT)
        fail("%s: archive changed while the operation was in progress", archive_path);
}

/* path (with dir, a folder) on the disk; a file only a regular one, not a
 * link (*st: what it is). 0, or -1 when it is not there. */
static int sync_path(const char *path, int dir, struct stat *st)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | (dir ? O_DIRECTORY : O_NOFOLLOW));
    if (fd < 0 && errno == ENOENT && !dir) return -1;
    if (fd < 0 || fstat(fd, st) != 0 || (!dir && !S_ISREG(st->st_mode)) || fsync(fd) != 0)
        fail("%s: cannot sync it: %s", path, strerror(errno));
    close(fd);
    return 0;
}

static int out_close(struct archive *a, void *arg)
{
    (void)arg;
    int fd = out.fd;
    out.fd = -1;
    if (fd < 0) return ARCHIVE_OK;
    int rc = fsync(fd), error = errno;
    if (close(fd) != 0) error = errno;
    else if (rc == 0) return ARCHIVE_OK;
    archive_set_error(a, error, "%s", strerror(error));
    return ARCHIVE_FATAL;
}

static la_ssize_t out_write(struct archive *a, void *arg, const void *buf, size_t n)
{
    (void)arg;
    size_t done = 0;
    while (done < n) {
        if (out.vol_size && (out.fd < 0 || out.in_vol >= out.vol_size)) {
            char path[PATH_MAX];
            struct stat st;
            if (out_close(a, NULL) != ARCHIVE_OK) return -1;
            if (out.vol == MAX_VOLUMES) { errno = EFBIG; archive_set_error(a, errno, "%s", strerror(errno)); return -1; }
            path_fmt(path, sizeof path, "%s.%03d", archive_path, out.vol + 1);
            out.fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
            if (out.fd < 0 || fstat(out.fd, &st) != 0) { archive_set_error(a, errno, "%s", strerror(errno)); return -1; }
            out.created[out.vol].dev = out.dev = st.st_dev;
            out.created[out.vol].ino = out.ino = st.st_ino;
            out.vol++;
            out.in_vol = 0;
        }
        size_t chunk = n - done;
        if (out.vol_size && (long long)chunk > out.vol_size - out.in_vol) chunk = (size_t)(out.vol_size - out.in_vol);
        if (base_write_all(out.fd, (const char *)buf + done, chunk, 0) < 0) {
            archive_set_error(a, errno, "%s", strerror(errno));
            return -1;
        }
        done += chunk;
        out.in_vol += (long long)chunk;
    }
    return (la_ssize_t)n;
}

static int by_name(const void *a, const void *b) { return strcmp(a, b); }

/* ---- Creating, adding, removing ---- */

enum worker_op { OP_LIST, OP_TEST, OP_HASH, OP_REMOVE, OP_EXTRACT, OP_CREATE, OP_ADD, OP_DELETE };

static void op_write(enum worker_op op, int argc, char **argv)
{
    int create = op == OP_CREATE, add = op == OP_ADD;
    int skip = create || add ? 2 : 1, level = -1, encrypt = 0, headers = 0, c;
    char clean[PATH_MAX];
    const char *inside = NULL;
    while ((c = getopt(argc, argv, create ? "+l:v:PH" : add ? "+i:" : "+")) != -1) {
        switch (c) {
        case 'l': level = atoi(optarg); break;
        case 'v': {
            char *end;
            errno = 0;
            out.vol_size = strtoll(optarg, &end, 10);
            if (errno || end == optarg || *end || out.vol_size < 65536) fail("volumes of at least 64 KiB");
            break;
        }
        case 'P': encrypt = 1; break;
        case 'H': headers = 1; break;
        case 'i':
            archive_decode(optarg, optarg, strlen(optarg) + 1, 0);
            if (strstr(optarg, "..") || !clean_path(optarg, clean, sizeof clean)) fail("%s: not a folder of the archive", optarg);
            inside = strcmp(clean, ".") == 0 ? "" : clean;
            break;
        default: fail("%s: unknown option", argv[0]);
        }
    }
    if (argc - optind <= skip) fail("%s: ARCHIVE %s", argv[0], skip == 2 ? "DIR FILE..." : "ENTRY...");
    absolute(argv[optind]);
    char folder[PATH_MAX], path[PATH_MAX];
    archive_dir_of(archive_path, path, sizeof path);
    if (!realpath(path, folder)) fail("%s: %s", path, strerror(errno));
    const char *prefix = !strcmp(folder, "/") ? "" : folder;
    path_fmt(path, sizeof path, "%s/%s", prefix, base_path_name(archive_path));
    base_copy_z(archive_path, sizeof archive_path, path);
    /* Serialize writers until the worker exits, without a separate lock file. */
    int folder_lock = open(folder, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (folder_lock < 0 || flock(folder_lock, LOCK_EX) != 0) fail("%s: cannot lock its folder", folder);
    struct stat version;
    const struct stat *target = lstat(archive_path, &version) == 0 ? &version : NULL;
    if (target ? create || !S_ISREG(target->st_mode) : !create || errno != ENOENT)
        fail("%s: archive is missing, not regular, or already exists", archive_path);
    const char *dir = skip == 2 ? argv[optind + 1] : NULL;
    char **list = argv + optind + skip;
    int n = argc - optind - skip, sevenzip;
    const struct archive_type *t = NULL;
    if (create) {
        t = archive_type_of(archive_path);
        if (!t) fail("%s: not a kind of archive that can be written", base_path_name(archive_path));
        if (level >= 0 && (level < t->lmin || level > t->lmax))
            fail("compression level %d: not %d to %d", level, t->lmin, t->lmax);
        if (encrypt) {
            answer(password, sizeof password);
            have_password = password[0] != '\0';
            if (!have_password) fail("no password");
            if (!t->password) fail("%s archives take no password", t->suffix);
        }
        if (headers && !have_password) fail("the file list is encrypted with a password");
        sevenzip = t->password == 2 && have_password;
        if (sevenzip && access(ARCHIVE_7Z, X_OK) != 0)
            fail("A 7z archive with a password is 7-Zip's to write (settings, Optional Components)");
    } else {
        struct scan s;
        for (int i = 0; !add && i < n; i++) archive_decode(list[i], list[i], strlen(list[i]) + 1, 0);
        scan(&s, 0, NULL);
        if (s.refused) fail("%d archive entries could not be read; the original archive is unchanged", s.refused);
        if (s.readonly) fail("The archive can only be read");
        if (s.encrypted && !have_password && !ask_password()) finish(WORKER_NO_PASSWORD);
        sevenzip = s.sevenzip;
        encrypt = s.encrypted;
        headers = s.headers;
    }

    struct archive *w = NULL;
    if (sevenzip) {
        char mx[16], vol[32];
        struct sz_out o = { 0 };
        char **files = list, **inside_files = NULL;
        /* Work beside the target, never on the live archive. */
        path_fmt(scratch[0], sizeof scratch[0], "%s/.archive-XXXXXX", prefix);
        if (!mkdtemp(scratch[0])) { scratch[0][0] = '\0'; fail("%s/.archive-XXXXXX: %s", folder, strerror(errno)); }
        path_fmt(temp_path, sizeof temp_path, "%s/%s", scratch[0], base_path_name(archive_path));
        if (target) {
            int in = open(archive_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            int fd = open(temp_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
            if (in < 0 || fd < 0) fail("cannot stage archive: %s", strerror(errno));
            for (ssize_t m; (m = copy_file_range(in, NULL, fd, NULL, 1 << 24, 0)) != 0; ) {
                if (m < 0 && errno != EINTR) fail("cannot stage archive: %s", strerror(errno));
                if (stop) finish(WORKER_CANCELLED);
            }
            if (close(in) != 0 || close(fd) != 0) fail("cannot close archive: %s", strerror(errno));
            check_target(target);
        }
        const char *fixed[12] = { create || add ? "a" : "d" };
        int k = 1;
        if (create) fixed[k++] = "-t7z";
        fixed[k++] = "-bd"; fixed[k++] = "-spd"; fixed[k++] = "-sccUTF-8";
        if (create) {
            snprintf(mx, sizeof mx, "-mx=%d", level);
            snprintf(vol, sizeof vol, "-v%lldb", out.vol_size);
            fixed[k++] = level >= 0 ? mx : "-bb0";
            fixed[k++] = out.vol_size ? vol : "-bb0";
            fixed[k++] = "-p";
        }
        fixed[k++] = headers ? "-mhe=on" : "-bb0";
        fixed[k++] = "--";
        fixed[k] = temp_path;
        /* To add at inside/, supply links from a private directory. */
        if (add && inside && inside[0]) {
            char at[PATH_MAX];
            path_fmt(scratch[1], sizeof scratch[1], "/tmp/archive-XXXXXX");
            if (!mkdtemp(scratch[1])) { scratch[1][0] = '\0'; fail("/tmp/archive-XXXXXX: %s", strerror(errno)); }
            path_fmt(at, sizeof at, "%s/%s", scratch[1], inside);
            if (base_mkdir_p(at, 0755) != 0) fail("%s: %s", at, strerror(errno));
            if (!(inside_files = calloc((size_t)n, sizeof *inside_files))) fail("out of memory");
            for (int i = 0; i < n; i++) {
                char link[PATH_MAX], target[PATH_MAX];
                path_fmt(link, sizeof link, "%s/%s", at, base_path_name(list[i]));
                path_fmt(target, sizeof target, "%s/%s", dir, list[i]);
                if (symlink(target, link) != 0) fail("%s: %s", link, strerror(errno));
                if (asprintf(&inside_files[i], "%s/%s", inside, base_path_name(list[i])) < 0) fail("out of memory");
            }
            files = inside_files;
            dir = scratch[1];
        }
        int rc = run_7z(fixed, files, n, dir, sz_errors, &o, !create, create || add);
        if (inside_files) {
            for (int i = 0; i < n; i++) free(inside_files[i]);
            free(inside_files);
        }
        if (rc != 0) fail("7-Zip: %s", o.error[0] ? o.error : rc != 1 ? "the archive could not be written" :
                         create ? "some files could not be added" : "some files could not be written; original archive kept");
    } else {
        struct archive_entry *e;
        struct archive *r = NULL;
        int st = ARCHIVE_EOF, left = 0;
        if (create && chdir(dir) != 0) fail("%s: %s", dir, strerror(errno));
        if (!create) r = open_reader();
        w = archive_write_new();
        if (r && (st = next_entry(r, &e)) != ARCHIVE_OK && st != ARCHIVE_EOF) fail("%s", archive_error_string(r));
        if (!w || (create ? archive_write_set_format_by_name(w, t->format) :
                           archive_write_set_format(w, archive_format(r))) != ARCHIVE_OK)
            fail("%s", w ? archive_error_string(w) : "out of memory");
        if (create && t->filter && archive_write_add_filter_by_name(w, t->filter) < ARCHIVE_WARN)
            fail("%s", archive_error_string(w));
        /* A rewrite keeps the original format, filters and zip password. */
        for (int i = r ? archive_filter_count(r) - 1 : -1; i >= 0; i--) {
            int code = archive_filter_code(r, i);
            if (code != ARCHIVE_FILTER_NONE && archive_write_add_filter(w, code) < ARCHIVE_WARN)
                fail("%s", archive_error_string(w));
        }
        {
            int format = archive_format(w) & ARCHIVE_FORMAT_BASE_MASK;
            const char *flt = t ? t->filter : NULL;
            char opt[96] = "";
            if (level >= 0) {
                if (format == ARCHIVE_FORMAT_ZIP && level == 0) base_copy_z(opt, sizeof opt, "zip:compression=store");
                else if (format == ARCHIVE_FORMAT_ZIP) snprintf(opt, sizeof opt, "zip:compression-level=%d", level);
                else if (format == ARCHIVE_FORMAT_7ZIP) snprintf(opt, sizeof opt, "7zip:compression-level=%d", level);
                else if (flt && strcmp(flt, "compress") != 0) snprintf(opt, sizeof opt, "compression-level=%d", level);
            }
            if (opt[0] && archive_write_set_options(w, opt) < ARCHIVE_WARN) fail("%s: %s", opt, archive_error_string(w));
            if (encrypt) {
                if (format != ARCHIVE_FORMAT_ZIP) fail("Only zip and 7z archives take a password");
                if (archive_write_set_options(w, "zip:encryption=aes256") < ARCHIVE_WARN ||
                    archive_write_set_passphrase(w, password) != ARCHIVE_OK) fail("%s", archive_error_string(w));
            }
            if (!out.vol_size) {
                struct stat ost;
                path_fmt(temp_path, sizeof temp_path, "%s/.%s.XXXXXX", folder, base_path_name(archive_path));
                out.fd = mkostemp(temp_path, O_CLOEXEC);
                if (out.fd < 0) { temp_path[0] = '\0'; fail("%s: %s", folder, strerror(errno)); }
                if (fstat(out.fd, &ost) == 0) { out.dev = ost.st_dev; out.ino = ost.st_ino; }
            }
            archive_write_set_bytes_in_last_block(w, 1);
            if (archive_write_open2(w, NULL, NULL, out_write, out_close, NULL) != ARCHIVE_OK)
                fail("%s", archive_error_string(w));
        }
        if (add && chdir(dir) != 0) fail("%s: %s", dir, strerror(errno));
        void *written = NULL;
        if (create || add) {
            struct archive *d = archive_read_disk_new();
            if (!d) fail("out of memory");
            archive_read_disk_set_standard_lookup(d);
            archive_read_disk_set_symlink_physical(d);
            for (int i = 0; i < n; i++) {
                if (archive_read_disk_open(d, list[i]) != ARCHIVE_OK) fail("%s: %s", list[i], archive_error_string(d));
                for (;;) {
                    struct archive_entry *de = archive_entry_new();
                    char path[PATH_MAX], full[PATH_MAX], *copy;
                    if (stop) finish(WORKER_CANCELLED);
                    int dr = archive_read_next_header2(d, de);
                    if (dr == ARCHIVE_EOF) { archive_entry_free(de); break; }
                    if (dr < ARCHIVE_WARN) {
                        const char *bad = archive_entry_pathname(de);
                        emit("W", bad && bad[0] ? bad : list[i], archive_error_string(d), NULL);
                        archive_entry_free(de);
                        if (dr == ARCHIVE_FATAL) fail("%s: %s", list[i], archive_error_string(d));
                        continue;
                    }
                    archive_read_disk_descend(d);
                    const struct stat *dst = archive_entry_stat(de);
                    if ((dst->st_dev == out.dev && dst->st_ino == out.ino) ||
                        !clean_path(archive_entry_pathname(de), path, sizeof path) || !strcmp(path, ".")) {
                        archive_entry_free(de);
                        continue;
                    }
                    path_fmt(full, sizeof full, "%s%s%s", inside && inside[0] ? inside : "", inside && inside[0] ? "/" : "", path);
                    archive_entry_copy_pathname(de, full);
                    dr = archive_write_header(w, de);
                    if (dr == ARCHIVE_FATAL) fail("%s: %s", full, archive_error_string(w));
                    int cc = dr < ARCHIVE_WARN ? -1 : S_ISREG(dst->st_mode) && dst->st_size > 0 ? copy_data(d, w, full, 0, 0) : 0;
                    if (cc == -2) fail("%s: %s", full, archive_error_string(w));
                    if (cc == -1) emit("W", full, archive_error_string(dr < ARCHIVE_WARN ? w : d), NULL);
                    if (cc == 0 && add) {
                        if (!(copy = strdup(full))) fail("out of memory");
                        const void *const *key = tsearch(copy, &written, by_name);
                        if (!key) fail("out of memory");
                        if (*key != copy) free(copy);
                    }
                    archive_entry_free(de);
                }
                archive_read_close(d);
            }
            archive_read_free(d);
        }
        if (warning_count > 0) fail(create ? "%d of the files could not be added: no archive was made" :
                                             "%d of the files could not be added: the archive is unchanged", warning_count);
        if (r) {
            for (; st == ARCHIVE_OK; st = next_entry(r, &e)) {
                char path[PATH_MAX];
                if (entry_path(r, e, path, sizeof path) <= 0)
                    fail("%s: entry path refused; the original archive is unchanged", entry_name(e));
                if (add ? tfind(path, &written, by_name) != NULL : chosen(path, list, n)) { left++; continue; }
                const char *link = archive_entry_hardlink(e);
                char target[PATH_MAX];
                if (link && (!clean_path(link, target, sizeof target) ||
                             (add ? tfind(target, &written, by_name) != NULL : chosen(target, list, n))))
                    fail("%s still links to %s; the original archive is unchanged", path, link);
                if (archive_write_header(w, e) != ARCHIVE_OK) fail("%s: %s", path, archive_error_string(w));
                int cc = copy_data(r, w, path, 0, 1);
                if (cc < 0 && password_refused) finish(WORKER_NO_PASSWORD);
                if (cc < 0) fail("%s: %s", path, archive_error_string(cc == -1 ? r : w));
                if (archive_write_finish_entry(w) != ARCHIVE_OK) fail("%s: %s", path, archive_error_string(w));
            }
            if (st != ARCHIVE_EOF) fail("%s", archive_error_string(r));
            archive_read_free(r);
            if (written) tdestroy(written, free);
            if (!add && left == 0) fail("nothing of that is in the archive");
        }
    }
    /* After close, keep an existing archive's mode or publish without replacing. */
    struct stat st;
    int staged_volumes = out.vol_size && !w;
    if (w) {
        if (archive_write_close(w) != ARCHIVE_OK) fail("%s", archive_error_string(w));
        archive_write_free(w);
    }
    check_target(target);
    if (staged_volumes) {
        for (int i = 1; i <= MAX_VOLUMES; i++) {
            char from[PATH_MAX], to[PATH_MAX];
            path_fmt(from, sizeof from, "%s.%03d", temp_path, i);
            if (sync_path(from, 0, &st) < 0) break;
            path_fmt(to, sizeof to, "%s.%03d", archive_path, i);
            if (link(from, to) != 0) fail("%s: %s", to, strerror(errno));
            out.created[out.vol].dev = st.st_dev;
            out.created[out.vol].ino = st.st_ino;
            out.vol++;
        }
        if (!out.vol) fail("7-Zip did not create archive volumes");
        temp_path[0] = '\0';
    } else if (!out.vol_size) {
        mode_t mask = umask(0);
        umask(mask);
        if (chmod(temp_path, target ? target->st_mode & 07777 : 0666 & ~mask) != 0)
            fail("%s: %s", temp_path, strerror(errno));
        if (sync_path(temp_path, 0, &st) < 0) fail("%s: %s", temp_path, strerror(ENOENT));
        int r = target ? rename(temp_path, archive_path) :
                      renameat2(AT_FDCWD, temp_path, AT_FDCWD, archive_path, RENAME_NOREPLACE);
        if (r != 0) fail("%s: %s", archive_path, strerror(errno));
        temp_path[0] = '\0';
    }
    out.committed = 1;
    sync_path(folder, 1, &st);
    char first[PATH_MAX];
    if (out.vol_size) path_fmt(first, sizeof first, "%s.001", archive_path);
    emit("D", out.vol_size ? first : archive_path, NULL);
}

int main(int argc, char **argv)
{
    /* Fail closed regardless of how the executable was invoked. */
    if (getuid() == 0 || geteuid() == 0) {
        fprintf(stderr, "archive-worker: refusing to run as root\n");
        return WORKER_FAILED;
    }
    if (prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1) {
        fprintf(stderr, "archive-worker: refusing to run without no_new_privs\n");
        return WORKER_FAILED;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGPIPE, &sa, NULL);
    setlocale(LC_ALL, "");
    umask(022);
    if (argc < 3) {
        fprintf(stderr, "usage: archive-worker list|extract|test|create|add|delete|hash|remove ...\n");
        return WORKER_FAILED;
    }
    static const char ops[][8] = {
        [OP_LIST] = "list", [OP_TEST] = "test", [OP_HASH] = "hash", [OP_REMOVE] = "remove",
        [OP_EXTRACT] = "extract", [OP_CREATE] = "create", [OP_ADD] = "add", [OP_DELETE] = "delete",
    };
    int op = base_text_index(ops, sizeof *ops, sizeof ops / sizeof *ops, argv[1]);
    if (op == OP_EXTRACT) op_extract(argc - 1, argv + 1);
    else if (op == OP_CREATE || op == OP_ADD || op == OP_DELETE) op_write((enum worker_op)op, argc - 1, argv + 1);
    else if (op == OP_REMOVE) {
        /* A preview's folder, and only that: in ARCHIVE_PREVIEW_DIR of the home. */
        char base[PATH_MAX], real[PATH_MAX], real_base[PATH_MAX];
        struct base_user u;
        const char *home = NULL;
#ifdef ARCHIVE_WORKER_TEST_HOME
        home = getenv("HOME");
#endif
        if (!home || !home[0]) home = base_user(geteuid(), &u) == 0 && u.home[0] ? u.home : "/nonexistent";
        snprintf(base, sizeof base, "%s/%s", home, ARCHIVE_PREVIEW_DIR);
        if (!realpath(argv[2], real) || !realpath(base, real_base) || !base_path_has_prefix(real, real_base) || !strcmp(real, real_base))
            fail("%s: not a preview's folder", argv[2]);
        base_remove_tree(real);
    } else if (op >= 0) {
        absolute(argv[2]);
        if (op == OP_LIST) {
            struct scan s;
            struct stat st;
            char vols_n[16], packed[32], name[NAME_MAX + 1];
            long long bytes = 0;
            scan(&s, 1, NULL);
            for (int i = 0; i < nvols; i++) {
                if (stat(vols[i], &st) != 0) fail("%s: %s", vols[i], strerror(errno));
                if (st.st_size < 0 || st.st_size > LLONG_MAX - bytes) fail("packed size is too large");
                bytes += st.st_size;
            }
            if (s.refused) fail("%d archive entries could not be listed", s.refused);
            snprintf(vols_n, sizeof vols_n, "%d", nvols);
            snprintf(packed, sizeof packed, "%lld", bytes);
            stem(archive_path, name, sizeof name);
            emit("F", s.format_name, s.filters, s.sevenzip ? "7-Zip" : "libarchive", s.headers ? "1" : "0",
                 s.readonly ? "1" : "0", vols_n, packed, name, NULL);
        } else if (op == OP_TEST) {
            struct scan s;
            struct archive_entry *e;
            int r, bad = 0, n = 0;
            scan(&s, 0, "tests");
            if (s.refused) fail("%d archive entries could not be checked", s.refused);
            if (s.warned) fail("archive headers could not be checked without warnings");
            if (s.sevenzip) {
                const char *args[] = { "t", "-bd", "-sccUTF-8", "--", archive_path, NULL };
                struct sz_out o = { .emit_errors = 1 };
                if (s.encrypted && !have_password && !ask_password()) finish(WORKER_NO_PASSWORD);
                if (run_7z(args, NULL, 0, NULL, sz_errors, &o, 1, 0) != 0)
                    fail("7-Zip: %s", o.error[0] ? o.error : "the archive is damaged");
            } else {
                struct archive *a = open_reader();
                while ((r = next_entry(a, &e)) == ARCHIVE_OK) {
                    char path[PATH_MAX];
                    if (archive_entry_filetype(e) != AE_IFREG) continue;
                    int use = entry_path(a, e, path, sizeof path);
                    if (use < 0) fail("%s: entry path refused", entry_name(e));
                    if (!use) continue;
                    n++;
                    if (copy_data(a, NULL, path, 0, 0) < 0) {
                        if (password_refused) finish(WORKER_NO_PASSWORD);
                        emit("W", path, archive_error_string(a), NULL);
                        bad++;
                    }
                }
                if (r != ARCHIVE_EOF) fail("%s", archive_error_string(a));
                archive_read_free(a);
                if (bad) fail("%d of %d files are damaged", bad, n);
            }
            emit("D", archive_path, NULL);
        } else {
            const EVP_MD *md[3] = { EVP_md5(), EVP_sha1(), EVP_sha256() };
            EVP_MD_CTX *ctx[3];
            char text[3][EVP_MAX_MD_SIZE * 2 + 1];
            unsigned char buf[BLOCK], sum[EVP_MAX_MD_SIZE];
            int fd = open(archive_path, O_RDONLY | O_CLOEXEC);
            ssize_t n;
            if (fd < 0) fail("%s: %s", archive_path, strerror(errno));
            for (int i = 0; i < 3; i++)
                if (!(ctx[i] = EVP_MD_CTX_new()) || !EVP_DigestInit_ex(ctx[i], md[i], NULL)) fail("cannot hash");
            while ((n = read(fd, buf, sizeof buf)) > 0) {
                if (stop) finish(WORKER_CANCELLED);
                for (int i = 0; i < 3; i++) EVP_DigestUpdate(ctx[i], buf, (size_t)n);
            }
            if (n < 0) fail("%s: %s", archive_path, strerror(errno));
            close(fd);
            for (int i = 0; i < 3; i++) {
                unsigned len = 0;
                EVP_DigestFinal_ex(ctx[i], sum, &len);
                EVP_MD_CTX_free(ctx[i]);
                base_hex_encode(sum, len, text[i]);
            }
            emit("H", text[0], text[1], text[2], NULL);
        }
    } else fail("%s: no such operation", argv[1]);
    finish(WORKER_DONE);
}
