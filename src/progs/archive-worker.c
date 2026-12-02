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
#include <ftw.h>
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
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "archive-proto.h"

#ifdef ARCHIVE_7Z_TEST_PATH
#undef ARCHIVE_7Z
#define ARCHIVE_7Z ARCHIVE_7Z_TEST_PATH
#endif

#define MAX_VOLUMES 999
#define BLOCK 65536
#define BASE(format) ((format) & ARCHIVE_FORMAT_BASE_MASK)

static const char *archive_path;
static char *vols[MAX_VOLUMES + 1];
static int nvols;
static int raw;                      /* a file only compressed (gzip, xz...) */
static char raw_entry[NAME_MAX + 1]; /* its one entry: the file's name before */
static char password[1024];
static int have_password, password_refused, password_asks;
static volatile sig_atomic_t stop;
static char temp_path[PATH_MAX];  /* removed if the operation does not finish */
static char scratch[2][PATH_MAX]; /* folders of this run (0: 7-Zip's new archive), removed at the end */
static long long done_bytes;
static int warning_count;

/* Where an archive is written: a hidden file beside it, renamed over it at
 * the end; or volumes NAME.001, NAME.002 ... of vol_size bytes each. */
static struct output {
    int fd, vol, committed;
    long long vol_size, in_vol;
    char final[PATH_MAX];
    dev_t dev;
    ino_t ino;
    struct { dev_t dev; ino_t ino; } created[MAX_VOLUMES];
} out = { .fd = -1 };

static void on_term(int sig)
{
    (void)sig;
    stop = 1;
}

static int rm_entry(const char *path, const struct stat *st, int flag, struct FTW *f)
{
    (void)st;
    (void)flag;
    (void)f;
    remove(path);
    return 0;
}

static void remove_tree(const char *path)
{
    nftw(path, rm_entry, 16, FTW_DEPTH | FTW_PHYS);
}

/* What this run made that is not finished: the temporary file, its
 * folders, the volumes it created (only those: the same files still). */
static void cleanup(void)
{
    if (temp_path[0]) unlink(temp_path);
    for (int i = 0; i < 2; i++) {
        if (scratch[i][0]) remove_tree(scratch[i]);
    }
    for (int i = 1; !out.committed && out.vol_size && i <= out.vol; i++) {
        char path[PATH_MAX];
        struct stat st;
        if (snprintf(path, sizeof path, "%s.%03d", out.final, i) < (int)sizeof path && lstat(path, &st) == 0 &&
            st.st_dev == out.created[i - 1].dev && st.st_ino == out.created[i - 1].ino) {
            unlink(path);
        }
    }
}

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

__attribute__((format(printf, 1, 2), noreturn))
static void fail(const char *fmt, ...)
{
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    cleanup();
    emit("X", msg, NULL);
    exit(WORKER_FAILED);
}

__attribute__((noreturn))
static void finish(int status)
{
    cleanup();
    exit(status);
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

static void check_stop(void)
{
    if (stop) finish(WORKER_CANCELLED);
}

/* A folder of this run in scratch[slot], from template (XXXXXX at its end). */
static void make_scratch(int slot, const char *template)
{
    path_fmt(scratch[slot], sizeof scratch[slot], "%s", template);
    if (!mkdtemp(scratch[slot])) {
        scratch[slot][0] = '\0';
        fail("%s: %s", template, strerror(errno));
    }
}

static void drop_scratch(int slot)
{
    remove_tree(scratch[slot]);
    scratch[slot][0] = '\0';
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
    if (line[0] != 'p') {
        password_refused = 1;
        return 0;
    }
    path_fmt(password, sizeof password, "%s", line + 1);
    have_password = 1;
    return 1;
}

/* A password asked for first when needed (none given: no password). */
static void need_password(int needed)
{
    if (needed && !have_password && !ask_password()) finish(WORKER_NO_PASSWORD);
}

static void progress(const char *path, long long add)
{
    static long long last;
    done_bytes += add;
    if (done_bytes - last >= 256 * 1024 || add == 0) {
        char n[32];
        snprintf(n, sizeof n, "%lld", done_bytes);
        emit("P", n, path, NULL);
        last = done_bytes;
    }
}

/* ---- Names ---- */

static char *absolute(const char *path)
{
    char cwd[PATH_MAX], *p = NULL;
    if (path[0] == '/') {
        p = strdup(path);
    } else if (getcwd(cwd, sizeof cwd) && asprintf(&p, "%s/%s", cwd, path) < 0) {
        p = NULL;
    }
    if (!p) fail("out of memory");
    return p;
}

/* The volume suffix of name (".001", ".part1.rar"): its length, or 0. */
static size_t volume_suffix(const char *name)
{
    size_t n = strlen(name);
    if (n > 4 && name[n - 4] == '.' && isdigit((unsigned char)name[n - 3]) &&
        isdigit((unsigned char)name[n - 2]) && isdigit((unsigned char)name[n - 1])) {
        return 4;
    }
    if (archive_ends_with(name, ".rar")) {
        size_t i = n - 4;
        while (i > 0 && isdigit((unsigned char)name[i - 1])) i--;
        if (i < n - 4 && i >= 5 && strncasecmp(name + i - 5, ".part", 5) == 0) {
            return n - (i - 5) - 4; /* ".partN", the ".rar" stays */
        }
    }
    return 0;
}

/* The archive's name without its archive suffixes (Ark's completeBaseName):
 * "photos" for photos.tar.gz, photos.7z.001 or photos.part1.rar. */
static void stem(const char *path, char *out, size_t size)
{
    snprintf(out, size, "%s", archive_base_name(path));
    size_t v = volume_suffix(out), n = strlen(out);
    if (v == 4) {
        out[n - 4] = '\0';
    } else if (v) {
        memmove(out + n - 4 - v, out + n - 4, 5);
    }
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
    snprintf(raw_entry, sizeof raw_entry, "%s", archive_base_name(archive_path));
    for (int i = 0; compressed[i]; i++) {
        if (archive_ends_with(raw_entry, compressed[i])) {
            raw_entry[strlen(raw_entry) - strlen(compressed[i])] = '\0';
            raw = !archive_ends_with(raw_entry, ".tar");
            break;
        }
    }
}

/* An entry's path as Ark takes it: no "./" or "/" at the start, none at the
 * end; "/" and "//" (static libraries) are not entries: 0 then. */
static int clean_path(const char *in, char *out, size_t size)
{
    if (strcmp(in, "/") == 0 || strcmp(in, "//") == 0) return 0;
    while (in[0] == '.' && in[1] == '/') in += 2;
    while (in[0] == '/') in++;
    snprintf(out, size, "%s", in[0] ? in : ".");
    size_t n = strlen(out);
    while (n > 1 && out[n - 1] == '/') out[--n] = '\0';
    return 1;
}

/* path is entry, or inside it. */
static int under(const char *path, const char *entry)
{
    size_t n = strlen(entry);
    return strncmp(path, entry, n) == 0 && (path[n] == '\0' || path[n] == '/');
}

static int chosen(const char *path, char **entries, int n)
{
    for (int i = 0; i < n; i++) {
        if (under(path, entries[i])) return 1;
    }
    return n == 0;
}

static int mkdirs(const char *path)
{
    char p[PATH_MAX];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++) {
        if (*s == '/') {
            *s = '\0';
            if (mkdir(p, 0755) != 0 && errno != EEXIST) return -1;
            *s = '/';
        }
    }
    return mkdir(p, 0755) == 0 || errno == EEXIST ? 0 : -1;
}

/* ---- 7-Zip ---- */

static int have_7z(void)
{
    return access(ARCHIVE_7Z, X_OK) == 0;
}

/* 7-Zip with argv (after the program), in dir (NULL: here), the password on
 * its standard input; each line of its output to on_line, then "" (the end of
 * a last block). Its exit status. */
static int run_7z(const char *const *args, const char *dir, void (*on_line)(char *, void *), void *arg)
{
    int in[2], out[2];
    if (pipe2(in, O_CLOEXEC) < 0 || pipe2(out, O_CLOEXEC) < 0) fail("pipe: %s", strerror(errno));
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        dup2(out[1], 2);
        if (dir && chdir(dir) != 0) _exit(127);
        const char *argv[64];
        int n = 0;
        argv[n++] = ARCHIVE_7Z;
        for (int i = 0; args[i] && n < 63; i++) argv[n++] = args[i];
        argv[n] = NULL;
        execv(ARCHIVE_7Z, (char *const *)argv);
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    if (pid < 0) fail("fork: %s", strerror(errno));
    /* One line: 7-Zip asks once (it does not ask again to verify). */
    if (have_password) {
        size_t n = strlen(password);
        if (write(in[1], password, n) != (ssize_t)n || write(in[1], "\n", 1) != 1) {}
    }
    close(in[1]);
    FILE *f = fdopen(out[0], "r");
    char line[ARCHIVE_LINE];
    while (f && fgets(line, sizeof line, f)) {
        if (stop) kill(pid, SIGTERM);
        line[strcspn(line, "\r\n")] = '\0';
        on_line(line, arg);
    }
    if (f) fclose(f);
    char end[] = "";
    on_line(end, arg);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    check_stop();
    return WIFEXITED(st) ? WEXITSTATUS(st) : 255;
}

#define SZ_WARNINGS 32

struct sz_out {
    int wrong_password;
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
static void sz_errors(char *line, void *arg)
{
    struct sz_out *o = arg;
    if (strstr(line, "Wrong password") || strstr(line, "Can not open encrypted archive")) o->wrong_password = 1;
    if ((strncmp(line, "ERROR: ", 7) == 0 || strncmp(line, "ERRORS:", 7) == 0) && !o->error[0]) {
        snprintf(o->error, sizeof o->error, "%s", line + (line[6] == ' ' ? 7 : 0));
    }
    const char *text = line;
    if (!line[0]) {
        o->block = 0;
        return;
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
    if (o->block <= 0 || !text[0]) return;
    char *w = o->warning[o->block - 1];
    size_t n = strlen(w);
    snprintf(w + n, sizeof o->warning[0] - n, "%s%s", n ? "; " : "", text);
}

static void sz_test_line(char *line, void *arg)
{
    sz_errors(line, arg);
    if (strncmp(line, "ERROR: ", 7) == 0) emit("W", "", line + 7, NULL);
}

/* 7-Zip again until the password works or the user gives up: the status of
 * the last run. o (the start of what on_line takes) is what it said. */
static int run_7z_password(const char *const *args, const char *dir, void (*on_line)(char *, void *),
                           struct sz_out *o)
{
    for (;;) {
        memset(o, 0, sizeof *o);
        int rc = run_7z(args, dir, on_line, o);
        if (!o->wrong_password) return rc;
        if (!ask_password()) finish(WORKER_NO_PASSWORD);
    }
}

/* 7-Zip's argv: fixed, then the entries (escaped ones made plain). */
static const char **sz_args(const char *const *fixed, char **entries, int n)
{
    int k = 0;
    while (fixed[k]) k++;
    const char **args = calloc((size_t)(k + n + 1), sizeof *args);
    if (!args) fail("out of memory");
    memcpy(args, fixed, (size_t)k * sizeof *args);
    for (int i = 0; i < n; i++) args[k + i] = entries[i];
    return args;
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

/* The next entry of a: ARCHIVE_OK, ARCHIVE_EOF or ARCHIVE_FATAL. */
static int next_entry(struct archive *a, struct archive_entry **e)
{
    for (;;) {
        int r = archive_read_next_header(a, e);
        if (r == ARCHIVE_RETRY) continue;
        return r == ARCHIVE_WARN ? ARCHIVE_OK : r;
    }
}

/* libarchive cannot take the password of these (7-Zip can). */
static int sevenzip_only(int format)
{
    return BASE(format) == ARCHIVE_FORMAT_7ZIP || BASE(format) == ARCHIVE_FORMAT_RAR ||
           BASE(format) == ARCHIVE_FORMAT_RAR_V5;
}

/* What an archive is, from its entries' headers. */
struct scan {
    int format, encrypted, headers, entries, sevenzip;
    char format_name[64], filters[128];
    char top[PATH_MAX];  /* the first part of the entries' paths... */
    int single_top, top_dir; /* ...the same for all, and a folder */
    long long bytes;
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
    s->bytes += size > 0 ? size : 0;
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
static int entry_path(struct archive_entry *e, char *out, size_t size)
{
    if (raw) {
        snprintf(out, size, "%s", raw_entry);
        return 1;
    }
    const char *p = archive_entry_pathname_utf8(e);
    if (!p) p = archive_entry_pathname(e);
    return p && clean_path(p, out, size);
}

/* 7-Zip's -slt listing: blocks of "Key = value" lines. */
struct sz_list {
    struct sz_out out; /* first: what run_7z_password resets */
    struct scan *s;
    int show;
    struct sz_fields {
        char path[PATH_MAX], attr[64], user[64], group[64], link[PATH_MAX], size[32], mtime[32], folder[4], enc[4];
    } f;
};

static void sz_flush(struct sz_list *l)
{
    const struct sz_fields *f = &l->f;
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
    }
    memset(&l->f, 0, sizeof l->f);
}

static void sz_list_line(char *line, void *arg)
{
    static const struct { const char *key; size_t at, size; } keys[] = {
#define SZ_KEY(name, field) { name, offsetof(struct sz_fields, field), sizeof ((struct sz_fields *)0)->field }
        SZ_KEY("Path", path), SZ_KEY("Size", size), SZ_KEY("Modified", mtime), SZ_KEY("Attributes", attr),
        SZ_KEY("Folder", folder), SZ_KEY("Encrypted", enc), SZ_KEY("User", user), SZ_KEY("Group", group),
        SZ_KEY("Symbolic Link", link), SZ_KEY("Link", link),
#undef SZ_KEY
    };
    struct sz_list *l = arg;
    char *eq = strstr(line, " = ");
    sz_errors(line, &l->out);
    if (!line[0] || strncmp(line, "Path = ", 7) == 0) sz_flush(l);
    if (!eq) return;
    *eq = '\0';
    for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) {
        if (strcmp(line, keys[i].key) == 0) snprintf((char *)&l->f + keys[i].at, keys[i].size, "%s", eq + 3);
    }
}

/* What the archive is; with show, its entries said (E). An encrypted file
 * list is 7-Zip's to read (the password asked first), or it fails. */
static void scan(struct scan *s, int show)
{
    struct archive_entry *e;
    int r;
    memset(s, 0, sizeof *s);
    struct archive *a = open_reader();
    while ((r = next_entry(a, &e)) == ARCHIVE_OK) {
        char path[PATH_MAX];
        check_stop();
        if (!entry_path(e, path, sizeof path)) continue;
        mode_t ft = archive_entry_filetype(e);
        const char *link = archive_entry_hardlink(e);
        char type = link ? 'h' : ft == AE_IFDIR ? 'd' : ft == AE_IFREG ? 'f' : ft == AE_IFLNK ? 'l' : 'o';
        count_entry(s, show, path, type, archive_entry_size_is_set(e) ? (long long)archive_entry_size(e) : 0,
                    archive_entry_mtime(e), archive_entry_mode(e), archive_entry_uname(e), archive_entry_gname(e),
                    link ? link : archive_entry_symlink(e), archive_entry_is_encrypted(e) != 0);
    }
    s->format = archive_format(a);
    snprintf(s->format_name, sizeof s->format_name, "%s", archive_format_name(a) ? archive_format_name(a) : "");
    for (int i = 0; i < archive_filter_count(a); i++) {
        if (archive_filter_code(a, i) == ARCHIVE_FILTER_NONE) continue;
        size_t n = strlen(s->filters);
        snprintf(s->filters + n, sizeof s->filters - n, "%s%s", n ? "," : "", archive_filter_name(a, i));
    }
    const char *why = r == ARCHIVE_FATAL ? archive_error_string(a) : NULL;
    char msg[512];
    snprintf(msg, sizeof msg, "%s", why ? why : "cannot read the archive");
    int headers = why && strstr(why, "ncrypt") && sevenzip_only(s->format);
    archive_read_free(a);
    if (r == ARCHIVE_FATAL && !headers) fail("%s", msg);
    if (!headers) {
        s->sevenzip = s->encrypted && sevenzip_only(s->format) && have_7z();
        return;
    }
    if (!have_7z()) fail("The file list of this archive is encrypted: 7-Zip opens it (settings, Optional Components)");
    static struct sz_list l;
    const char *args[] = { "l", "-slt", "-ba", "-sccUTF-8", "--", archive_path, NULL };
    memset(&l, 0, sizeof l);
    l.s = s;
    l.show = show;
    s->headers = s->sevenzip = 1;
    s->entries = 0;
    need_password(1);
    int rc = run_7z_password(args, NULL, sz_list_line, &l.out);
    if (rc != 0 && rc != 1) fail("7-Zip: %s", l.out.error[0] ? l.out.error : "cannot read the archive");
}

static int scan_readonly(const struct scan *s)
{
    char dir[PATH_MAX];
    archive_dir_of(archive_path, dir, sizeof dir);
    int base = BASE(s->format);
    int writable = s->sevenzip ? base == ARCHIVE_FORMAT_7ZIP
                               : (base == ARCHIVE_FORMAT_TAR || base == ARCHIVE_FORMAT_ZIP || base == ARCHIVE_FORMAT_7ZIP) &&
                                 !(s->encrypted && sevenzip_only(s->format));
    return !writable || raw || nvols > 1 || access(archive_path, W_OK) != 0 || access(dir, W_OK) != 0;
}

/* The archive read again for what is done to it: it fails when what the
 * archive needs to be read (verb) is not there. */
static void scan_for(struct scan *s, const char *verb)
{
    scan(s, 0);
    if (s->encrypted && sevenzip_only(s->format) && !s->sevenzip) {
        fail("This archive is encrypted: 7-Zip %s it (settings, Optional Components)", verb);
    }
}

static void op_list(int argc, char **argv)
{
    struct scan s;
    struct stat st;
    char vols_n[16], packed[32], name[NAME_MAX + 1];
    long long bytes = 0;
    (void)argc;
    (void)argv;
    scan(&s, 1);
    for (int i = 0; i < nvols; i++) {
        if (stat(vols[i], &st) == 0) bytes += st.st_size;
    }
    snprintf(vols_n, sizeof vols_n, "%d", nvols);
    snprintf(packed, sizeof packed, "%lld", bytes);
    stem(archive_path, name, sizeof name);
    emit("F", s.format_name, s.filters, s.sevenzip ? "7-Zip" : "libarchive", s.headers ? "1" : "0",
         scan_readonly(&s) ? "1" : "0", vols_n, packed, name, NULL);
}

/* ---- Extracting ---- */

struct extract {
    int preserve;          /* the entries' folders made too */
    const char *base;      /* taken off the paths (Ark: the root node) */
    char **entries;        /* the chosen ones (and what is in them); none: all */
    int nentries;
    int overwrite_all, skip_all, count, failed;
};

/* Where the entry at path goes, relative to the destination; 0: nowhere. */
static int target_path(const struct extract *x, const char *path, int dir, char *out, size_t size)
{
    if (x->base && x->base[0] && under(path, x->base)) {
        if (path[strlen(x->base)] == '\0') return 0;
        path += strlen(x->base) + 1;
    }
    if (!x->preserve) {
        if (dir) return 0;
        path = archive_base_name(path);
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
        if (x->skip_all) return 0;
        if (x->overwrite_all) return 1;
        char a[PATH_MAX + 2];
        emit("Q", "exists", target, dir ? "1" : "0", NULL);
        answer(a, sizeof a);
        if (a[0] == 'o' || a[0] == 'O') {
            x->overwrite_all = a[0] == 'O';
            return 1;
        } else if (a[0] == 's' || a[0] == 'S') {
            x->skip_all = a[0] == 'S';
            return 0;
        } else if (a[0] == 'r' && !dir && archive_plain_name(a + 1)) {
            char *slash = strrchr(target, '/');
            size_t keep = slash ? (size_t)(slash - target) + 1 : 0;
            snprintf(target + keep, size - keep, "%s", a + 1);
        } else if (a[0] != 'r') {
            finish(WORKER_CANCELLED);
        }
    }
}

/* Where the files go: dest; with name, its subfolder name; with auto_sub,
 * as Ark's "Extract here" does: one folder in the archive comes out as it
 * is (into "name (1)" when there is one of its name already), more than
 * one thing into a folder named as the archive, one file as it is. */
static void destination(const char *dest, int auto_sub, const char *name, const struct scan *s,
                        char *out, size_t size)
{
    char sub[NAME_MAX + 1] = "", want[NAME_MAX + 1] = "";
    struct stat st;
    snprintf(out, size, "%s", dest);
    if (mkdirs(dest) != 0) fail("%s: %s", dest, strerror(errno));
    if (name && name[0]) {
        if (!archive_plain_name(name)) fail("%s: not a folder name", name);
        path_fmt(out, size, "%s/%s", dest, name);
        if (mkdirs(out) != 0) fail("%s: %s", out, strerror(errno));
        return;
    }
    if (!auto_sub || s->entries == 0) return;
    int rpm = strstr(s->filters, "rpm") != NULL;
    if (s->single_top && s->top_dir && !(rpm && strcmp(s->top, "usr") == 0)) {
        path_fmt(out, size, "%s/%s", dest, s->top);
        if (lstat(out, &st) != 0) {
            snprintf(out, size, "%s", dest);
            return;
        }
        path_fmt(want, sizeof want, "%s", s->top);
    } else if (s->entries > 1 || rpm) {
        stem(archive_path, want, sizeof want);
    } else {
        return;
    }
    if (!want[0]) snprintf(want, sizeof want, "%s", archive_base_name(archive_path));
    if (archive_suggest_name(dest, want, sub, sizeof sub) < 0) fail("a name or path is too long");
    path_fmt(out, size, "%s/%s", dest, sub);
    if (mkdir(out, 0755) != 0 && errno != EEXIST) fail("%s: %s", out, strerror(errno));
}

static int copy_data(struct archive *a, struct archive *w, const char *path, int disk)
{
    const void *buf;
    size_t len;
    la_int64_t off;
    for (;;) {
        check_stop();
        int r = archive_read_data_block(a, &buf, &len, &off);
        if (r == ARCHIVE_EOF) return 0;
        if (r < ARCHIVE_WARN) return -1;
        if ((disk ? archive_write_data_block(w, buf, len, off) : archive_write_data(w, buf, len)) < 0) return -2;
        progress(path, (long long)len);
    }
}

/* An entry left out (W), counted; a password refused ends the operation. */
static void entry_failed(struct extract *x, const char *path, const char *why)
{
    if (password_refused) finish(WORKER_NO_PASSWORD);
    emit("W", path, why, NULL);
    x->failed++;
}

static void extract_libarchive(struct extract *x)
{
    struct archive *a = open_reader(), *w = archive_write_disk_new();
    struct archive_entry *e;
    int r;
    if (!w) fail("out of memory");
    archive_write_disk_set_standard_lookup(w);
    while ((r = next_entry(a, &e)) == ARCHIVE_OK) {
        char path[PATH_MAX], target[PATH_MAX], link[PATH_MAX], to[PATH_MAX];
        check_stop();
        if (!entry_path(e, path, sizeof path) || !chosen(path, x->entries, x->nentries)) continue;
        int dir = archive_entry_filetype(e) == AE_IFDIR;
        if (!target_path(x, path, dir, target, sizeof target) || !resolve(x, target, sizeof target, dir)) continue;
        archive_entry_copy_pathname(e, target);
        if (archive_entry_hardlink(e) && clean_path(archive_entry_hardlink(e), link, sizeof link) &&
            target_path(x, link, 0, to, sizeof to)) {
            archive_entry_copy_hardlink(e, to);
        }
        /* Ark's flags: no absolute paths, no "..", nothing through a link. */
        archive_write_disk_set_options(w, ARCHIVE_EXTRACT_TIME | ARCHIVE_EXTRACT_SECURE_NOABSOLUTEPATHS |
                                              ARCHIVE_EXTRACT_SECURE_NODOTDOT | ARCHIVE_EXTRACT_SECURE_SYMLINKS |
                                              (archive_entry_sparse_count(e) > 0 ? ARCHIVE_EXTRACT_SPARSE : 0));
        r = archive_write_header(w, e);
        if (r == ARCHIVE_FATAL) fail("%s: %s", target, archive_error_string(w));
        if (r < ARCHIVE_WARN) {
            emit("W", path, archive_error_string(w), NULL);
            x->failed++;
            continue;
        }
        int c = archive_entry_size(e) > 0 || !archive_entry_size_is_set(e) ? copy_data(a, w, path, 1) : 0;
        if (c < 0) {
            char why[512];
            snprintf(why, sizeof why, "%s", archive_error_string(c == -1 ? a : w));
            archive_write_finish_entry(w);
            if (!dir) unlink(target);
            entry_failed(x, path, why);
            continue;
        }
        archive_write_finish_entry(w);
        x->count++;
    }
    if (r == ARCHIVE_FATAL) fail("%s", archive_error_string(a));
    archive_write_free(w);
    archive_read_free(a);
}

/* What 7-Zip put in staging (relative to here, the destination), moved to
 * where it goes, asking as extract_libarchive asks. */
static void move_staged(struct extract *x, const char *staging, const char *rel)
{
    char dir_path[PATH_MAX];
    path_fmt(dir_path, sizeof dir_path, "%s%s%s", staging, rel[0] ? "/" : "", rel);
    DIR *d = opendir(dir_path);
    struct dirent *de;
    while (d && (de = readdir(d)) != NULL) {
        char path[PATH_MAX], from[PATH_MAX], target[PATH_MAX];
        struct stat st, old;
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        path_fmt(path, sizeof path, "%s%s%s", rel, rel[0] ? "/" : "", de->d_name);
        path_fmt(from, sizeof from, "%s/%s", staging, path);
        if (lstat(from, &st) != 0) continue;
        int dir = S_ISDIR(st.st_mode);
        if (target_path(x, path, dir, target, sizeof target) && resolve(x, target, sizeof target, dir)) {
            if (dir && lstat(target, &old) == 0 && !S_ISDIR(old.st_mode)) unlink(target);
            if (dir ? mkdir(target, (st.st_mode & 07777) | 0700) != 0 && errno != EEXIST : rename(from, target) != 0) {
                entry_failed(x, path, strerror(errno));
            } else if (!dir) {
                x->count++;
            }
        }
        if (dir) move_staged(x, staging, path);
    }
    if (d) closedir(d);
}

static void extract_7z(struct extract *x, const struct scan *s)
{
    char out_opt[PATH_MAX + 2];
    struct sz_out o;
    need_password(s->encrypted);
    make_scratch(1, ".archive-XXXXXX");
    snprintf(out_opt, sizeof out_opt, "-o%s", scratch[1]);
    const char *fixed[] = { "x", "-y", "-bd", "-spd", "-sccUTF-8", out_opt, "--", archive_path, NULL };
    const char **args = sz_args(fixed, x->entries, x->nentries);
    int rc = run_7z_password(args, NULL, sz_errors, &o);
    free(args);
    if (rc >= 2) fail("7-Zip: %s", o.error[0] ? o.error : "the archive could not be extracted");
    move_staged(x, scratch[1], "");
    drop_scratch(1);
    if (rc != 1) return;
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

static void op_extract(int argc, char **argv)
{
    struct extract x = { 0 };
    struct scan s;
    const char *name = NULL;
    char out[PATH_MAX];
    int auto_sub = 0, c;
    while ((c = getopt(argc, argv, "+psn:b:")) != -1) {
        if (c == 'p') x.preserve = 1;
        else if (c == 's') auto_sub = 1;
        else if (c == 'n') name = optarg;
        else if (c == 'b') x.base = optarg;
        else fail("extract: unknown option");
    }
    if (argc - optind < 2) fail("extract: ARCHIVE DEST [ENTRY...]");
    archive_path = absolute(argv[optind]);
    x.entries = argv + optind + 2;
    x.nentries = argc - optind - 2;
    for (int i = 0; i < x.nentries; i++) archive_unescape(x.entries[i]);
    if (x.base) archive_unescape((char *)x.base);
    find_volumes();
    scan_for(&s, "extracts");
    destination(argv[optind + 1], auto_sub, name, &s, out, sizeof out);
    if (chdir(out) != 0) fail("%s: %s", out, strerror(errno));
    if (s.sevenzip) extract_7z(&x, &s);
    else extract_libarchive(&x);
    emit("D", out, NULL);
    if (x.failed) fail("%d of the files could not be extracted", x.failed);
}

/* ---- Testing ---- */

static void op_test(int argc, char **argv)
{
    struct scan s;
    struct archive_entry *e;
    int r, bad = 0, n = 0;
    (void)argc;
    (void)argv;
    scan_for(&s, "tests");
    if (s.sevenzip) {
        const char *args[] = { "t", "-bd", "-sccUTF-8", "--", archive_path, NULL };
        struct sz_out o;
        need_password(s.encrypted);
        if (run_7z_password(args, NULL, sz_test_line, &o) != 0) {
            fail("7-Zip: %s", o.error[0] ? o.error : "the archive is damaged");
        }
        emit("D", archive_path, NULL);
        return;
    }
    struct archive *a = open_reader();
    while ((r = next_entry(a, &e)) == ARCHIVE_OK) {
        char path[PATH_MAX];
        const void *buf;
        size_t len;
        la_int64_t off;
        if (!entry_path(e, path, sizeof path) || archive_entry_filetype(e) != AE_IFREG) continue;
        n++;
        while ((r = archive_read_data_block(a, &buf, &len, &off)) == ARCHIVE_OK || r == ARCHIVE_WARN) {
            check_stop();
            progress(path, (long long)len);
        }
        if (r != ARCHIVE_EOF) {
            if (password_refused) finish(WORKER_NO_PASSWORD);
            emit("W", path, archive_error_string(a), NULL);
            bad++;
        }
    }
    if (r == ARCHIVE_FATAL) fail("%s", archive_error_string(a));
    archive_read_free(a);
    if (bad) fail("%d of %d files are damaged", bad, n);
    emit("D", archive_path, NULL);
}

/* ---- Writing ---- */

/* Its compression level (-1: the format's own; filter: the compressor's
 * libarchive name, NULL none) and a password, for an archive w writes. */
static void configure(struct archive *w, const char *filter, int level, int encrypt)
{
    int base = BASE(archive_format(w));
    char opt[96] = "";
    if (level >= 0 && base == ARCHIVE_FORMAT_ZIP && level == 0) snprintf(opt, sizeof opt, "%s", "zip:compression=store");
    else if (level >= 0 && base == ARCHIVE_FORMAT_ZIP) snprintf(opt, sizeof opt, "zip:compression-level=%d", level);
    else if (level >= 0 && base == ARCHIVE_FORMAT_7ZIP) snprintf(opt, sizeof opt, "7zip:compression-level=%d", level);
    else if (level >= 0 && filter && strcmp(filter, "compress") != 0) snprintf(opt, sizeof opt, "compression-level=%d", level);
    if (opt[0] && archive_write_set_options(w, opt) < ARCHIVE_WARN) fail("%s: %s", opt, archive_error_string(w));
    if (!encrypt) return;
    if (base != ARCHIVE_FORMAT_ZIP) fail("Only zip and 7z archives take a password");
    if (archive_write_set_options(w, "zip:encryption=aes256") < ARCHIVE_WARN ||
        archive_write_set_passphrase(w, password) != ARCHIVE_OK) {
        fail("%s", archive_error_string(w));
    }
}

static struct stat target_version;
static int target_existed;
static int folder_lock = -1;

/* Writers in one folder serialize on a flock of the folder itself: no lock
 * file is left beside the archives. Held until the worker ends. The source
 * version is checked again at publication, for writers outside this protocol. */
static void lock_target(int must_exist)
{
    char dir[PATH_MAX], canonical[PATH_MAX], path[PATH_MAX];
    archive_dir_of(archive_path, dir, sizeof dir);
    if (!realpath(dir, canonical)) fail("%s: %s", dir, strerror(errno));
    path_fmt(path, sizeof path, "%s/%s", strcmp(canonical, "/") == 0 ? "" : canonical, archive_base_name(archive_path));
    archive_path = strdup(path);
    if (!archive_path) fail("out of memory");
    folder_lock = open(canonical, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (folder_lock < 0 || flock(folder_lock, LOCK_EX) != 0) fail("%s: cannot lock its folder", canonical);
    target_existed = lstat(archive_path, &target_version) == 0;
    if (target_existed ? !must_exist || !S_ISREG(target_version.st_mode) : must_exist || errno != ENOENT)
        fail("%s: archive is missing, not regular, or already exists", archive_path);
}

static void check_target(void)
{
    struct stat st;
    int exists = lstat(archive_path, &st) == 0;
    if (target_existed ? !exists || st.st_dev != target_version.st_dev || st.st_ino != target_version.st_ino ||
        st.st_size != target_version.st_size || st.st_mtim.tv_sec != target_version.st_mtim.tv_sec ||
        st.st_mtim.tv_nsec != target_version.st_mtim.tv_nsec || st.st_ctim.tv_sec != target_version.st_ctim.tv_sec ||
        st.st_ctim.tv_nsec != target_version.st_ctim.tv_nsec : exists || errno != ENOENT)
        fail("%s: archive changed while the operation was in progress", archive_path);
}

/* path (or, with dir, its folder) on the disk; a file only a regular one, not
 * a link (*st: what it is). 0, or -1 when it is not there. */
static int sync_path(const char *path, int dir, struct stat *st)
{
    char folder[PATH_MAX];
    if (dir) archive_dir_of(path, folder, sizeof folder);
    int fd = open(dir ? folder : path, O_RDONLY | O_CLOEXEC | (dir ? O_DIRECTORY : O_NOFOLLOW));
    if (fd < 0 && errno == ENOENT && !dir) return -1;
    if (fd < 0 || fstat(fd, st) != 0 || (!dir && !S_ISREG(st->st_mode)) || fsync(fd) != 0) {
        fail("%s: cannot sync it: %s", dir ? folder : path, strerror(errno));
    }
    close(fd);
    return 0;
}

/* The archive written: out.committed, its folder synced, the staging gone. */
static void committed(void)
{
    struct stat st;
    out.committed = 1;
    sync_path(out.final, 1, &st);
    if (scratch[0][0]) drop_scratch(0);
}

static int next_volume(void)
{
    char path[PATH_MAX];
    struct stat st;
    if (out.fd >= 0) {
        int fd = out.fd;
        out.fd = -1;
        int ok = fsync(fd) == 0;
        if (close(fd) != 0) ok = 0;
        if (!ok) return -1;
    }
    if (out.vol == MAX_VOLUMES) { errno = EFBIG; return -1; }
    path_fmt(path, sizeof path, "%s.%03d", out.final, out.vol + 1);
    out.fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (out.fd < 0 || fstat(out.fd, &st) != 0) return -1;
    out.created[out.vol].dev = out.dev = st.st_dev;
    out.created[out.vol].ino = out.ino = st.st_ino;
    out.vol++;
    out.in_vol = 0;
    return 0;
}

static la_ssize_t out_write(struct archive *a, void *arg, const void *buf, size_t n)
{
    (void)arg;
    size_t done = 0;
    while (done < n) {
        if (out.vol_size && (out.fd < 0 || out.in_vol >= out.vol_size) && next_volume() != 0) {
            archive_set_error(a, errno, "%s", strerror(errno));
            return -1;
        }
        size_t chunk = n - done;
        if (out.vol_size && (long long)chunk > out.vol_size - out.in_vol) chunk = (size_t)(out.vol_size - out.in_vol);
        ssize_t w = write(out.fd, (const char *)buf + done, chunk);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) {
            archive_set_error(a, errno, "%s", strerror(errno));
            return -1;
        }
        done += (size_t)w;
        out.in_vol += w;
    }
    return (la_ssize_t)n;
}

static int out_close(struct archive *a, void *arg)
{
    (void)arg;
    int fd = out.fd;
    out.fd = -1;
    if (fd >= 0 && (fsync(fd) != 0 || close(fd) != 0)) {
        archive_set_error(a, errno, "%s", strerror(errno));
        return ARCHIVE_FATAL;
    }
    return ARCHIVE_OK;
}

static void open_output(struct archive *w, const char *final, long long vol_size)
{
    snprintf(out.final, sizeof out.final, "%s", final);
    out.vol_size = vol_size;
    if (!vol_size) {
        struct stat st;
        char dir[PATH_MAX];
        archive_dir_of(final, dir, sizeof dir);
        path_fmt(temp_path, sizeof temp_path, "%s/.%s.XXXXXX", dir, archive_base_name(final));
        out.fd = mkostemp(temp_path, O_CLOEXEC);
        if (out.fd < 0) {
            temp_path[0] = '\0';
            fail("%s: %s", dir, strerror(errno));
        }
        if (fstat(out.fd, &st) == 0) {
            out.dev = st.st_dev;
            out.ino = st.st_ino;
        }
    }
    /* Not padded to a whole block: a compressed stream ends where it ends. */
    archive_write_set_bytes_in_last_block(w, 1);
    if (archive_write_open2(w, NULL, NULL, out_write, out_close, NULL) != ARCHIVE_OK) {
        fail("%s", archive_error_string(w));
    }
}

/* The archive written (w closed first, when given): in place of the old one
 * (old: with its permissions), or as a new one never over another; volumes
 * (7-Zip's, in its staging) linked to their names, as new ones. */
static void commit_output(struct archive *w, int old)
{
    struct stat st;
    if (w) {
        if (archive_write_close(w) != ARCHIVE_OK) fail("%s", archive_error_string(w));
        archive_write_free(w);
    }
    check_target();
    if (out.vol_size && !w) {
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
        if (chmod(temp_path, old ? target_version.st_mode & 07777 : 0666 & ~mask) != 0)
            fail("%s: %s", temp_path, strerror(errno));
        if (sync_path(temp_path, 0, &st) < 0) fail("%s: %s", temp_path, strerror(ENOENT));
        int r = old ? rename(temp_path, out.final) :
                      renameat2(AT_FDCWD, temp_path, AT_FDCWD, out.final, RENAME_NOREPLACE);
        if (r != 0) fail("%s: %s", out.final, strerror(errno));
        temp_path[0] = '\0';
    }
    committed();
}

/* 7-Zip must never edit the live target. Its private directory is on the
 * destination filesystem so final no-replace publication stays atomic; with
 * copy_old the archive is copied there first. */
static void stage_7z(int copy_old, long long vol_size)
{
    char dir[PATH_MAX], template[PATH_MAX];
    snprintf(out.final, sizeof out.final, "%s", archive_path);
    out.vol_size = vol_size;
    archive_dir_of(archive_path, dir, sizeof dir);
    path_fmt(template, sizeof template, "%s/.archive-XXXXXX", strcmp(dir, "/") == 0 ? "" : dir);
    make_scratch(0, template);
    path_fmt(temp_path, sizeof temp_path, "%s/%s", scratch[0], archive_base_name(archive_path));
    if (!copy_old) return;
    int in = open(archive_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    int fd = open(temp_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (in < 0 || fd < 0) fail("cannot stage archive: %s", strerror(errno));
    for (ssize_t n; (n = copy_file_range(in, NULL, fd, NULL, 1 << 24, 0)) != 0; check_stop()) {
        if (n < 0 && errno != EINTR) fail("cannot stage archive: %s", strerror(errno));
    }
    if (close(in) != 0 || close(fd) != 0) fail("cannot close archive: %s", strerror(errno));
    check_target();
}

/* The paths written (a tree of them), so that the old entries of the same
 * paths are left out. */
static void *written;

static int by_name(const void *a, const void *b)
{
    return strcmp(a, b);
}

/* files (relative to here), their folders' contents too, into w, at
 * inside/ (NULL: the top). Links are stored as links. */
static void write_files(struct archive *w, char **files, int n, const char *inside)
{
    struct archive *d = archive_read_disk_new();
    if (!d) fail("out of memory");
    archive_read_disk_set_standard_lookup(d);
    archive_read_disk_set_symlink_physical(d);
    for (int i = 0; i < n; i++) {
        if (archive_read_disk_open(d, files[i]) != ARCHIVE_OK) fail("%s: %s", files[i], archive_error_string(d));
        for (;;) {
            struct archive_entry *e = archive_entry_new();
            char path[PATH_MAX], full[PATH_MAX], *copy;
            check_stop();
            int r = archive_read_next_header2(d, e);
            if (r == ARCHIVE_EOF) {
                archive_entry_free(e);
                break;
            }
            if (r < ARCHIVE_WARN) {
                const char *bad = archive_entry_pathname(e);
                emit("W", bad && bad[0] ? bad : files[i], archive_error_string(d), NULL);
                archive_entry_free(e);
                if (r == ARCHIVE_FATAL) fail("%s: %s", files[i], archive_error_string(d));
                continue;
            }
            archive_read_disk_descend(d);
            const struct stat *st = archive_entry_stat(e);
            if ((st->st_dev == out.dev && st->st_ino == out.ino) ||
                !clean_path(archive_entry_pathname(e), path, sizeof path) || strcmp(path, ".") == 0) {
                archive_entry_free(e);
                continue;
            }
            path_fmt(full, sizeof full, "%s%s%s", inside && inside[0] ? inside : "", inside && inside[0] ? "/" : "", path);
            archive_entry_copy_pathname(e, full);
            r = archive_write_header(w, e);
            if (r == ARCHIVE_FATAL) fail("%s: %s", full, archive_error_string(w));
            int c = r < ARCHIVE_WARN ? -1 : S_ISREG(st->st_mode) && st->st_size > 0 ? copy_data(d, w, full, 0) : 0;
            if (c == -2) fail("%s: %s", full, archive_error_string(w));
            if (c == -1) emit("W", full, archive_error_string(r < ARCHIVE_WARN ? w : d), NULL);
            if (c == 0 && (!(copy = strdup(full)) || !tsearch(copy, &written, by_name))) fail("out of memory");
            archive_entry_free(e);
        }
        archive_read_close(d);
    }
    archive_read_free(d);
}

/* ---- Creating, adding, removing ---- */

static void op_create(int argc, char **argv)
{
    int level = -1, encrypt = 0, headers = 0, c;
    long long vol_size = 0;
    while ((c = getopt(argc, argv, "+l:v:PH")) != -1) {
        if (c == 'l') level = atoi(optarg);
        else if (c == 'v') vol_size = atoll(optarg);
        else if (c == 'P') encrypt = 1;
        else if (c == 'H') headers = 1;
        else fail("create: unknown option");
    }
    if (argc - optind < 3) fail("create: ARCHIVE DIR FILE...");
    archive_path = absolute(argv[optind]);
    lock_target(0);
    const char *dir = argv[optind + 1];
    char **files = argv + optind + 2, first[PATH_MAX];
    int n = argc - optind - 2;
    const struct archive_type *t = archive_type_of(archive_path);
    if (!t) fail("%s: not a kind of archive that can be written", archive_base_name(archive_path));
    if (level >= 0 && (level < t->lmin || level > t->lmax)) fail("compression level %d: not %d to %d", level, t->lmin, t->lmax);
    if (vol_size < 0 || (vol_size > 0 && vol_size < 65536)) fail("volumes of at least 64 KiB");
    if (encrypt) {
        answer(password, sizeof password);
        have_password = password[0] != '\0';
        if (!have_password) fail("no password");
        if (!t->password) fail("%s archives take no password", t->suffix);
    }
    if (headers && !have_password) fail("the file list is encrypted with a password");
    if (t->password == 2 && (have_password || headers)) {
        /* 7-Zip writes a 7z with a password (and its file list encrypted,
         * with -H), or volumes of it: in dir, the files relative to it. */
        char mx[16], vol[32];
        struct sz_out o;
        if (!have_7z()) fail("A 7z archive with a password is 7-Zip's to write (settings, Optional Components)");
        stage_7z(0, vol_size);
        snprintf(mx, sizeof mx, "-mx=%d", level);
        snprintf(vol, sizeof vol, "-v%lldb", vol_size);
        const char *fixed[] = { "a", "-t7z", "-bd", "-spd", "-sccUTF-8", level >= 0 ? mx : "-bb0", vol_size ? vol : "-bb0",
                                have_password ? "-p" : "-bb0", headers ? "-mhe=on" : "-bb0", "--", temp_path, NULL };
        const char **args = sz_args(fixed, files, n);
        int rc = run_7z(args, dir, sz_errors, &o);
        free(args);
        if (rc != 0) {
            fail("7-Zip: %s", o.error[0] ? o.error : rc == 1 ? "some files could not be added" : "the archive could not be written");
        }
        commit_output(NULL, 0);
    } else {
        if (chdir(dir) != 0) fail("%s: %s", dir, strerror(errno));
        struct archive *w = archive_write_new();
        if (!w || archive_write_set_format_by_name(w, t->format) != ARCHIVE_OK ||
            (t->filter && archive_write_add_filter_by_name(w, t->filter) < ARCHIVE_WARN)) {
            fail("%s", w ? archive_error_string(w) : "out of memory");
        }
        configure(w, t->filter, level, encrypt);
        open_output(w, archive_path, vol_size);
        write_files(w, files, n, NULL);
        if (warning_count > 0) fail("%d of the files could not be added: no archive was made", warning_count);
        commit_output(w, 0);
    }
    snprintf(first, sizeof first, vol_size ? "%s.001" : "%s", archive_path);
    emit("D", first, NULL);
}

/* The archive written again (Ark's read-write libarchive plugin): with add,
 * the files list (relative to dir) at inside/, then the old entries; else the
 * old entries without those of list and what is in them. In its own format
 * and compression; an encrypted zip's entries all with its password. fail()
 * removes the staged copy: the archive stays as it was. */
static void rewrite(const struct scan *s, const char *dir, char **list, int n, const char *inside, int add)
{
    struct archive_entry *e;
    need_password(s->encrypted);
    struct archive *r = open_reader(), *w = archive_write_new();
    int st = next_entry(r, &e), left = 0, dropped_old = 0, before = warning_count;
    if (st == ARCHIVE_FATAL) fail("%s", archive_error_string(r));
    if (!w || archive_write_set_format(w, archive_format(r)) != ARCHIVE_OK) {
        fail("%s", w ? archive_error_string(w) : "out of memory");
    }
    for (int i = archive_filter_count(r) - 1; i >= 0; i--) {
        int code = archive_filter_code(r, i);
        if (code != ARCHIVE_FILTER_NONE && archive_write_add_filter(w, code) < ARCHIVE_WARN) {
            fail("%s", archive_error_string(w));
        }
    }
    configure(w, NULL, -1, s->encrypted);
    open_output(w, archive_path, 0);
    if (add && chdir(dir) != 0) fail("%s: %s", dir, strerror(errno));
    if (add) write_files(w, list, n, inside);
    int add_failed = warning_count - before;
    for (; st == ARCHIVE_OK; st = next_entry(r, &e)) {
        char path[PATH_MAX];
        check_stop();
        if (!entry_path(e, path, sizeof path)) continue;
        if (add ? tfind(path, &written, by_name) != NULL : chosen(path, list, n)) {
            left++;
            continue;
        }
        int h = archive_write_header(w, e);
        if (h == ARCHIVE_FATAL) fail("%s: %s", path, archive_error_string(w));
        if (h < ARCHIVE_WARN) {
            emit("W", path, archive_error_string(w), NULL);
            dropped_old++;
            continue;
        }
        int c = archive_entry_size(e) > 0 ? copy_data(r, w, path, 0) : 0;
        if (c < 0 && password_refused) finish(WORKER_NO_PASSWORD);
        if (c < 0) fail("%s: %s", path, archive_error_string(c == -1 ? r : w));
    }
    if (st == ARCHIVE_FATAL) fail("%s", archive_error_string(r));
    archive_read_free(r);
    if (dropped_old > 0) fail("%d entries already in the archive could not be written again: it is unchanged", dropped_old);
    if (add_failed > 0) fail("%d of the files could not be added: the archive is unchanged", add_failed);
    if (!add && left == 0) fail("nothing of that is in the archive");
    commit_output(w, 1);
}

/* 7-Zip adds to (or removes from) a 7z it keeps encrypted, as rewrite: at
 * inside/ through links in a folder of its own. */
static void update_7z(const struct scan *s, const char *dir, char **list, int n, const char *inside, int add)
{
    struct sz_out o;
    char **named = list;
    need_password(s->encrypted);
    stage_7z(1, 0);
    const char *fixed[] = { add ? "a" : "d", "-bd", "-spd", "-sccUTF-8", s->headers ? "-mhe=on" : "-bb0", "--",
                            temp_path, NULL };
    if (add && inside && inside[0]) {
        char at[PATH_MAX];
        make_scratch(1, "/tmp/archive-XXXXXX");
        path_fmt(at, sizeof at, "%s/%s", scratch[1], inside);
        if (mkdirs(at) != 0) fail("%s: %s", at, strerror(errno));
        if (!(named = calloc((size_t)n, sizeof *named))) fail("out of memory");
        for (int i = 0; i < n; i++) {
            char link[PATH_MAX], target[PATH_MAX];
            path_fmt(link, sizeof link, "%s/%s", at, archive_base_name(list[i]));
            path_fmt(target, sizeof target, "%s/%s", dir, list[i]);
            if (symlink(target, link) != 0) fail("%s: %s", link, strerror(errno));
            if (asprintf(&named[i], "%s/%s", inside, archive_base_name(list[i])) < 0) fail("out of memory");
        }
        dir = scratch[1];
    }
    const char **args = sz_args(fixed, named, n);
    int rc = run_7z_password(args, dir, sz_errors, &o);
    free(args);
    if (rc != 0) {
        fail("7-Zip: %s", o.error[0] ? o.error : rc == 1 ? "some files could not be written; original archive kept"
                                                          : "the archive could not be written");
    }
    commit_output(NULL, 1);
}

/* add [-i INSIDE] ARCHIVE DIR FILE..., delete ARCHIVE ENTRY... */
static void op_change(int argc, char **argv)
{
    int add = strcmp(argv[0], "add") == 0, skip = add ? 2 : 1, c;
    char clean[PATH_MAX];
    const char *inside = NULL;
    struct scan s;
    while ((c = getopt(argc, argv, add ? "+i:" : "+")) != -1) {
        if (c != 'i') fail("%s: unknown option", argv[0]);
        archive_unescape(optarg);
        if (strstr(optarg, "..") || !clean_path(optarg, clean, sizeof clean)) fail("%s: not a folder of the archive", optarg);
        inside = strcmp(clean, ".") == 0 ? "" : clean;
    }
    if (argc - optind <= skip) fail(add ? "add: ARCHIVE DIR FILE..." : "delete: ARCHIVE ENTRY...");
    char **list = argv + optind + skip;
    int n = argc - optind - skip;
    archive_path = absolute(argv[optind]);
    lock_target(1);
    for (int i = 0; !add && i < n; i++) archive_unescape(list[i]);
    find_volumes();
    scan(&s, 0);
    if (scan_readonly(&s)) fail("The archive can only be read");
    (s.sevenzip ? update_7z : rewrite)(&s, add ? argv[optind + 1] : NULL, list, n, inside, add);
    emit("D", archive_path, NULL);
}

/* ---- The rest ---- */

static void op_hash(int argc, char **argv)
{
    static const char hex[] = "0123456789abcdef";
    const EVP_MD *md[3] = { EVP_md5(), EVP_sha1(), EVP_sha256() };
    EVP_MD_CTX *ctx[3];
    char text[3][EVP_MAX_MD_SIZE * 2 + 1];
    unsigned char buf[BLOCK], sum[EVP_MAX_MD_SIZE];
    int fd = open(archive_path, O_RDONLY | O_CLOEXEC);
    ssize_t n;
    (void)argc;
    (void)argv;
    if (fd < 0) fail("%s: %s", archive_path, strerror(errno));
    for (int i = 0; i < 3; i++) {
        ctx[i] = EVP_MD_CTX_new();
        if (!ctx[i] || !EVP_DigestInit_ex(ctx[i], md[i], NULL)) fail("cannot hash");
    }
    while ((n = read(fd, buf, sizeof buf)) > 0) {
        check_stop();
        for (int i = 0; i < 3; i++) EVP_DigestUpdate(ctx[i], buf, (size_t)n);
    }
    if (n < 0) fail("%s: %s", archive_path, strerror(errno));
    close(fd);
    for (int i = 0; i < 3; i++) {
        unsigned len = 0;
        EVP_DigestFinal_ex(ctx[i], sum, &len);
        EVP_MD_CTX_free(ctx[i]);
        for (unsigned k = 0; k < len; k++) {
            text[i][2 * k] = hex[sum[k] >> 4];
            text[i][2 * k + 1] = hex[sum[k] & 15];
        }
        text[i][2 * len] = '\0';
    }
    emit("H", text[0], text[1], text[2], NULL);
}

/* A preview's folder, and only that: in ARCHIVE_PREVIEW_DIR of the home. */
static void op_remove(int argc, char **argv)
{
    char base[PATH_MAX], real[PATH_MAX], real_base[PATH_MAX];
    const char *home = getenv("HOME");
    (void)argc;
    snprintf(base, sizeof base, "%s/%s", home ? home : "/nonexistent", ARCHIVE_PREVIEW_DIR);
    if (!realpath(argv[1], real) || !realpath(base, real_base) || !under(real, real_base) || strcmp(real, real_base) == 0) {
        fail("%s: not a preview's folder", argv[1]);
    }
    remove_tree(real);
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*run)(int argc, char **argv);
        int reads; /* ARCHIVE is the second word: read first */
    } ops[] = {
        { "list", op_list, 1 }, { "test", op_test, 1 }, { "hash", op_hash, 1 }, { "extract", op_extract, 0 },
        { "create", op_create, 0 }, { "add", op_change, 0 }, { "delete", op_change, 0 }, { "remove", op_remove, 0 },
    };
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
    for (size_t i = 0; i < sizeof ops / sizeof *ops; i++) {
        if (strcmp(argv[1], ops[i].name) != 0) continue;
        if (ops[i].reads) {
            archive_path = absolute(argv[2]);
            find_volumes();
        }
        ops[i].run(argc - 1, argv + 1);
        return WORKER_DONE;
    }
    fail("%s: no such operation", argv[1]);
}
