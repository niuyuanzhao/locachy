/*
 * Drive packages (the TUI of installs and updates) by its keys, on the base
 * library's own screen, keys and pointer: its terminal backend in cell mode
 * (base/tty-backend.c), given a pipe for the keyboard and a file for the
 * screen (tty_backend_use_fds). The test is the terminal: when the program
 * asks for a key it types the script's next one as a terminal sends it (the
 * pointer as SGR mouse reports), and it reads back what the library drew.
 * locachy-pkg and locachy-app are scripts that answer from fixed text and
 * write down how they were called; files (choosing a folder, another
 * program's module) and the user's home (base reads uid 1000's) are doubles.
 * The presets: the system's (DIR/presets) and the app presets' catalog
 * (DIR/catalog); rc.conf and the source's commit as DIR's files;
 * locachy-build's untrusted-keys and LOCachy's recipes (DIR/pkgbuilds) too.
 * Sockets the library talks to: the host clipboard service is a thread on
 * DIR/clipboard.sock (LOCACHY_CLIPBOARD_SOCKET) that keeps what was copied;
 * the system jobs' queue (locachy-jobs, a fixed socket) is a double that
 * runs its jobs at once, or queued behind another program's (test-jobs.sh
 * tests the queue).
 *   test-packages DIR   (DIR: a new directory for the doubles' files)
 * Linked with the base library, as tools/test-interaction-regressions.sh
 * builds it (its log goes to stderr, never /dev/kmsg, as a user).
 */
#define CONFIG_TTY 1 /* the terminal backend: tools/base-library.sh builds the library with it always */
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* The library's key_get and key_poll_timeout; packages' own calls of them
 * are renamed below to the terminal's typing, which then calls these. */
#include "base.h"

static char dir[256];
#define D(rel) (dir_path(rel))
static char *dir_path(const char *rel);
static void put(const char *rel, const char *text);

#define SYSTEM_PRESETS D("presets")
#define APPS_CATALOG D("catalog")
#define SOURCE_COMMIT D("source-commit")
#define SOURCE_PENDING D("source-pending")
#define RC_FILE D("rc.conf")
#define AUR_PROVIDERS_FILE D("aur-providers.conf")
#define STATE D("state")
#define CONF_DIR D("conf")
#define PKG D("pkg")
#define APP D("app")
#define UNTRUSTED_KEYS D("untrusted-keys")
#define RECIPES D("pkgbuilds")
#define APP_RUNTIME D("run")
#define UPDATE_STATE D("update-state")
static int typed_key_poll_timeout(int fd, int timeout_ms);
static int typed_key_get(void);
#define key_poll_timeout typed_key_poll_timeout
#define key_get typed_key_get
#define main packages_main
#include "../progs/packages.c"
#undef main
#undef key_get
#undef key_poll_timeout
/* Drive the production shell and modal loops through the same PTY script. */
#define key_poll_timeout typed_key_poll_timeout
#define key_get typed_key_get
#include "../base/ui-app.c"
#include "../base/ui-form.c"
#undef key_get
#undef key_poll_timeout
#include "clipboard.h"
#include "tty-backend.h"

static char *dir_path(const char *rel)
{
    static char paths[8][512];
    static int i;
    i = (i + 1) % 8;
    snprintf(paths[i], sizeof paths[i], "%s/%s", dir, rel);
    return paths[i];
}

/* The system jobs' queue (jobs.h) as a double: a job runs at once, its
 * program the double of locachy-pkg or locachy-app with the arguments the
 * service gives its kind, its output in DIR/jobs/ID.log; what was asked for,
 * "KIND ARG..." a line each, in DIR/submitted. It ends as the service says:
 * keys when it failed and DIR/untrusted-keys lists keys (locachy-build's). */
#define MAX_JOBS 64
static struct jobs_row queue[MAX_JOBS + 1];
static int queue_busy(void)
{
    struct stat st;
    return stat(D("queue-busy"), &st) == 0;
}
static pid_t queue_pid[MAX_JOBS + 1];
static int queued;

static int has(const char *rel, const char *text);

int jobs_submit(const char *kind, const char *const args[], int *id, int *position, char *why, size_t size)
{
    static const char *const commands[][3] = {
        { "pkg-install", "pkg", "install" }, { "pkg-remove", "pkg", "remove" }, { "pkg-sync", "pkg", "sync" },
        { "pkg-plan", "pkg", "plan" }, { "pkg-apply", "pkg", "apply" }, { "app-build", "app", "build" },
        { "locachy-source", "pkg", "source-update" },
        { "app-host-build", "app", "build" }, { "app-rollback", "app", "rollback" }, { "app-remove", "app", "remove" },
    };
    char program[512], log[512];
    const char *argv[JOB_ARGV + 4];
    int n = 0;
    /* The service's check at acceptance: a build's kind follows the app's
     * host setting (app-host-build for host="1", app-build otherwise). */
    if ((strcmp(kind, "app-build") == 0 || strcmp(kind, "app-host-build") == 0) && args[0]) {
        char conf[256];
        snprintf(conf, sizeof conf, "conf/%s.conf", args[0]);
        if (has(conf, "host=\"1\"") != (strcmp(kind, "app-host-build") == 0)) {
            snprintf(why, size, "%s", "the app's host setting changed; open it again");
            return -1;
        }
    }
    for (size_t i = 0; i < sizeof commands / sizeof commands[0]; i++) {
        if (strcmp(kind, commands[i][0]) == 0) {
            snprintf(program, sizeof program, "%s", D(commands[i][1]));
            argv[n++] = program;
            argv[n++] = commands[i][2];
        }
    }
    assert(n == 2 && queued < MAX_JOBS);
    struct jobs_row *r = &queue[++queued];
    memset(r, 0, sizeof *r);
    r->id = queued;
    r->status = -1;
    snprintf(r->kind, sizeof r->kind, "%s", kind);
    snprintf(r->state, sizeof r->state, "%s", queue_busy() ? "queued" : "running");
    snprintf(r->from, sizeof r->from, "packages");
    size_t len = 0;
    for (int i = 0; args[i]; i++) {
        argv[n++] = args[i];
        len += (size_t)snprintf(r->args + len, sizeof r->args - len, "%s%s", i ? " " : "", args[i]);
    }
    argv[n] = NULL;
    FILE *f = fopen(D("submitted"), "a");
    assert(f);
    fprintf(f, "%s %s\n", kind, r->args);
    fclose(f);
    jobs_log_path(r->id, log, sizeof log);
    pid_t pid = fork();
    if (pid == 0) {
        /* No stdio after fork (the clipboard service is a thread; stdout's
         * buffer is the test's): the log on fds 1 and 2, then the program. */
        int out = open(log, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (out < 0 || dup2(out, STDOUT_FILENO) < 0 || dup2(out, STDERR_FILENO) < 0) _exit(126);
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }
    assert(pid > 0);
    queue_pid[r->id] = pid;
    *id = r->id;
    *position = strcmp(r->state, "queued") == 0;
    snprintf(why, size, "ok");
    return 0;
}

/* Job id, as it is now: queued while DIR/queue-busy is there (another
 * program's job runs; its program has started, its output waits). */
static struct jobs_row *queue_look(int id)
{
    struct jobs_row *r = &queue[id];
    int st;
    struct stat keys;
    if (strcmp(r->state, "queued") == 0) {
        if (queue_busy()) return r;
        snprintf(r->state, sizeof r->state, "running");
    }
    if (r->status < 0 && waitpid(queue_pid[id], &st, WNOHANG) == queue_pid[id]) {
        r->status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
        snprintf(r->state, sizeof r->state, "%s", r->status == 0 ? "done" :
                 r->status == 4 ? "choices" :
                 stat(D("untrusted-keys"), &keys) == 0 && keys.st_size > 0 ? "keys" : "failed");
        /* Process 1 looks for what a job left stale once it has ended: DIR/update-after, if there,
         * is the update state it then writes (update-state.h), written now. */
        if (rename(D("update-after"), D("update-state")) == 0)
            assert(utimensat(AT_FDCWD, D("update-state"), NULL, 0) == 0);
    }
    return r;
}

int jobs_status(int id, struct jobs_row *row, char *why, size_t size)
{
    (void)why;
    (void)size;
    assert(id > 0 && id <= queued);
    *row = *queue_look(id);
    return 0;
}

int jobs_mine(struct jobs_row *rows, int max)
{
    int n = 0;
    for (int id = 1; id <= queued && n < max; id++) {
        rows[n++] = *queue_look(id);
    }
    return n;
}

unsigned jobs_state_flags(const char *state)
{
    if (!state) return 0;
    if (!strcmp(state, "queued")) return JOBS_STATE_QUEUED;
    if (!strcmp(state, "running")) return JOBS_STATE_RUNNING;
    if (!strcmp(state, "stopping")) return JOBS_STATE_STOPPING;
    if (!strcmp(state, "done")) return JOBS_STATE_TERMINAL | JOBS_STATE_DONE;
    if (!strcmp(state, "failed")) return JOBS_STATE_TERMINAL | JOBS_STATE_FAILED;
    if (!strcmp(state, "cancelled")) return JOBS_STATE_TERMINAL | JOBS_STATE_CANCELLED;
    if (!strcmp(state, "keys")) return JOBS_STATE_TERMINAL | JOBS_STATE_KEYS;
    if (!strcmp(state, "choices")) return JOBS_STATE_TERMINAL | JOBS_STATE_CHOICES;
    return 0;
}

int jobs_ended(const struct jobs_row *row)
{
    return (jobs_state_flags(row->state) & JOBS_STATE_TERMINAL) != 0;
}

int jobs_watch_step(struct jobs_watch *watch, double now, unsigned attach_policy, struct jobs_watch_event *event)
{
    event->kind = JOBS_WATCH_IDLE;
    if (now < watch->next) return 0;
    watch->next = now + watch->interval;
    if (watch->id > 0) {
        char why[256];
        if (jobs_status(watch->id, &event->row, why, sizeof why) < 0) return -1;
        event->kind = jobs_ended(&event->row) ? JOBS_WATCH_END : JOBS_WATCH_ACTIVE;
        if (event->kind == JOBS_WATCH_END) watch->id = 0;
        return 1;
    }
    static struct jobs_row rows[JOBS_ROWS_MAX];
    int n = jobs_mine(rows, JOBS_ROWS_MAX);
    if (n < 0) return -1;
    const struct jobs_row *best = NULL;
    for (int i = 0; i < n; i++) {
        if (jobs_ended(&rows[i])) continue;
        if (attach_policy & JOBS_WATCH_NEWEST) best = &rows[i];
        else if (rows[i].position == 0) { best = &rows[i]; break; }
        else if (!best) best = &rows[i];
    }
    if (!best && (attach_policy & JOBS_WATCH_LAST_ENDED) && n > 0) best = &rows[n - 1];
    if (!best) return 0;
    event->row = *best;
    event->kind = JOBS_WATCH_ATTACH;
    if (!jobs_ended(best)) watch->id = best->id;
    return 1;
}

void jobs_log_path(int id, char *out, size_t size) { snprintf(out, size, "%s/jobs/%d.log", dir, id); }
const char *jobs_state_label(const char *state) { return state; }

/* The terminal: its keyboard a pipe (keys are typed into typed[1]), its
 * screen a file the library writes (read from screen_done on), COLS x ROWS
 * cells unless a step resizes it. shown is the screen as a terminal shows
 * it now, a text line per row; drawn, every frame of this run, row by row. */
#define COLS 140
#define ROWS 40
static int typed[2] = { -1, -1 }, screen_fd = -1;
static off_t screen_done;
static char shown[ROWS][COLS + 1];
static int cursor_row, cursor_col;
static char *drawn;
static size_t drawn_len, drawn_size;

static void screen_clear(void)
{
    for (int r = 0; r < ROWS; r++) {
        memset(shown[r], ' ', COLS);
        shown[r][COLS] = '\0';
    }
}

/* A frame ended (CSI ? 2026 l): the screen as it is, added to drawn. */
static void frame_drawn(void)
{
    size_t need = drawn_len + sizeof shown + ROWS + 1;
    if (need > drawn_size) {
        drawn_size = need * 2;
        drawn = realloc(drawn, drawn_size);
        assert(drawn);
    }
    for (int r = 0; r < ROWS; r++) {
        drawn_len += (size_t)sprintf(drawn + drawn_len, "%s\n", shown[r]);
    }
}

static int was_drawn(const char *text)
{
    return drawn_len > 0 && strstr(drawn, text) != NULL;
}

/* What the library has written since, applied as a terminal does: the
 * cursor's moves (CSI row;col H), the clear (CSI 2 J), each character in a
 * cell (a wide one in two; one that is not ASCII shows as '?'); colours,
 * modes and strings (the clipboard's OSC 52) change no cell. */
static void screen_update(void)
{
    struct stat st;
    assert(fstat(screen_fd, &st) == 0);
    size_t n = (size_t)(st.st_size - screen_done);
    if (n == 0) return;
    unsigned char *s = malloc(n);
    assert(s && pread(screen_fd, s, n, screen_done) == (ssize_t)n);
    screen_done = st.st_size;
    for (size_t i = 0; i < n;) {
        if (s[i] == 0x1b && i + 1 < n && s[i + 1] == '[') {
            size_t j = i + 2;
            while (j < n && !(s[j] >= 0x40 && s[j] <= 0x7e)) j++;
            assert(j < n); /* the library writes whole sequences */
            char params[32];
            snprintf(params, sizeof params, "%.*s", (int)(j - i - 2), (const char *)s + i + 2);
            if (s[j] == 'H') {
                char *end;
                long r = strtol(params, &end, 10), c = *end == ';' ? strtol(end + 1, NULL, 10) : 1;
                cursor_row = (int)(r > 0 ? r : 1) - 1;
                cursor_col = (int)(c > 0 ? c : 1) - 1;
            } else if (s[j] == 'J' && strcmp(params, "2") == 0) {
                screen_clear();
            } else if (s[j] == 'l' && strcmp(params, "?2026") == 0) {
                frame_drawn();
            }
            i = j + 1;
        } else if (s[i] == 0x1b && i + 1 < n && (s[i + 1] == ']' || s[i + 1] == 'P' || s[i + 1] == '_')) {
            size_t j = i + 2; /* a string: to BEL or ST */
            while (j < n && s[j] != 0x07 && !(s[j] == 0x1b && j + 1 < n && s[j + 1] == '\\')) j++;
            i = j < n && s[j] == 0x07 ? j + 1 : j + 2;
        } else if (s[i] == 0x1b) {
            i += 2;
        } else if (s[i] < 0x20 || s[i] == 0x7f) {
            i++;
        } else {
            const unsigned char *p = s + i;
            uint32_t cp = base_utf8_decode(&p, s + n);
            for (int k = 0; k <= base_unicode_is_wide(cp); k++, cursor_col++) {
                if (cursor_row < ROWS && cursor_col < COLS) shown[cursor_row][cursor_col] = cp < 0x80 ? (char)cp : '?';
            }
            i = (size_t)(p - s);
        }
    }
    free(s);
}

/* A new terminal of cols x rows, its screen empty; the program's
 * screen_open opens the library's backend on it. The one open before is
 * closed (its last frames are read first). The library's backend has no
 * resize signal on fds it was given (tty-backend.c: no SIGWINCH pipe with
 * tty_backend_use_fds), so a resize is a new terminal of the new size. */
static void terminal_new(int cols, int rows)
{
    screen_update();
    tty_backend_close();
    assert(ftruncate(screen_fd, 0) == 0 && lseek(screen_fd, 0, SEEK_SET) == 0);
    screen_done = 0;
    cursor_row = cursor_col = 0;
    screen_clear();
    tty_backend_use_fds(typed[0], screen_fd, cols, rows, 0, 0, TTY_MODE_CELL);
}

static int on_screen(const char *text)
{
    for (int r = 0; r < ROWS; r++) {
        if (strstr(shown[r], text)) {
            return 1;
        }
    }
    return 0;
}

/* The host clipboard service (base/clipboard.c's socket, a thread here):
 * what was copied last to the clipboard [0] and to the primary selection
 * [1], each set answered as the service does; a get finds it empty. The
 * library writes the regular one to the terminal too (OSC 52). */
static char copied[2][4096];
static void *clipboard_service(void *arg)
{
    int listener = (int)(intptr_t)arg;
    for (;;) {
        int c = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
        if (c < 0) continue;
        struct clipboard_message m;
        char space[CMSG_SPACE(sizeof(int))];
        struct iovec iov = { .iov_base = &m, .iov_len = sizeof m };
        struct msghdr h = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = space, .msg_controllen = sizeof space };
        int data = -1;
        ssize_t n = recvmsg(c, &h, MSG_CMSG_CLOEXEC);
        struct cmsghdr *cm = n > 0 ? CMSG_FIRSTHDR(&h) : NULL;
        if (cm && cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) memcpy(&data, CMSG_DATA(cm), sizeof data);
        if (n == sizeof m && m.operation == CLIPBOARD_SET && data >= 0 && m.selection < 2) {
            char *to = copied[m.selection == CLIPBOARD_PRIMARY];
            size_t want = m.length < sizeof copied[0] - 1 ? (size_t)m.length : sizeof copied[0] - 1;
            ssize_t got = pread(data, to, want, 0);
            to[got > 0 ? got : 0] = '\0';
            m.status = CLIPBOARD_OK;
        } else {
            m.status = CLIPBOARD_EMPTY;
        }
        m.version = CLIPBOARD_VERSION;
        m.length = 0;
        if (send(c, &m, sizeof m, MSG_NOSIGNAL) != sizeof m) perror("clipboard service: send");
        if (data >= 0) close(data);
        close(c);
    }
    return NULL;
}

static void clipboard_service_start(void)
{
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    snprintf(a.sun_path, sizeof a.sun_path, "%s", D("clipboard.sock"));
    int listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    assert(listener >= 0 && bind(listener, (struct sockaddr *)&a, sizeof a) == 0 && listen(listener, 8) == 0);
    assert(setenv("LOCACHY_CLIPBOARD_SOCKET", a.sun_path, 1) == 0);
    pthread_t t;
    assert(pthread_create(&t, NULL, clipboard_service, (void *)(intptr_t)listener) == 0);
    pthread_detach(t);
}

/* The keys: a script, a step typed each time the program asks for a key
 * and has read all the terminal sent before (keys, the pointer's reports);
 * WAIT lets time pass (a job ends); SNAP keeps what is on the screen then
 * (snapped looks there); CLICK(i) is clicks[i], on the first place its text
 * is shown (none: a motion); DRAG(i) is drags[i], so and offset cells into
 * it, the left button pressed, held (a motion) or released; KEY(k, m) is key
 * k with modifiers m, as the key layer gives it (Ctrl+Q: 17 with KEYS_CTRL);
 * DOWN(n) sends n Down keys; AHEAD types the keys after it up to the next
 * other step at once (for screens such as F1's ui_help, which read the
 * terminal themselves); at its end, Ctrl+Q. */
#define END 0
#define WAIT (-1)
#define SNAP (-2)
#define RESIZE (-3)
#define NARROW (-4)
#define FREE_QUEUE (-5) /* the job before it has ended: DIR/queue-busy goes */
#define TOUCH (-6) /* another writer changes conf/racer.conf here, as the form is open */
#define AHEAD (-7)
#define DOWN(n) (-300 - (n)) /* positive count, fewer than 100 */
#define CLICK(i) (-100 - (i))
#define DRAG(i) (-200 - (i))
#define KEY(k, m) (-1000000 - ((m) << 16) - (k))
/* Ctrl+S saves from any field; End selects Cancel, just below Save and build. */
#define FORM_SAVE KEY('s' & 0x1F, KEYS_CTRL)
#define FORM_BUILD K_EOL, K_UP, '\n'
/* Offsets from Name in the single-extra fixtures. Optional occupies the
 * row before Command; Tor only appears with networking on. */
enum { EDIT_OPTIONAL = 3, EDIT_COMMAND = 3, EDIT_NETWORK = 5, EDIT_TOR = 6,
       EDIT_TOR_PORT = 7, EDIT_CAMERA_OFFLINE = 6, EDIT_DIRECTORIES_OFFLINE = 9 };
static const int *script;
static int step;
static char snaps[8][ROWS][COLS + 1];
static int nsnaps;

struct click {
    const char *text;
    int button, clicks, wheel;
};
enum { PRESS, HOLD, RELEASE };
struct drag {
    const char *text;
    int offset, how;
};
static const struct drag *drags;
static const struct click *clicks;

static void type(const char *bytes, size_t n)
{
    assert(write(typed[1], bytes, n) == (ssize_t)n);
}

/* Key k with modifiers m as a terminal sends it, in xterm's encoding
 * (tty-backend.c decodes it): Enter a carriage return, Esc a lone ESC. */
static size_t key_bytes(int k, int m, char *out)
{
    static const struct {
        int key;
        const char *bytes;
    } named[] = {
        { K_UP, "\x1b[A" }, { K_DOWN, "\x1b[B" }, { K_RIGHT, "\x1b[C" }, { K_LEFT, "\x1b[D" },
        { K_BOL, "\x1b[H" }, { K_EOL, "\x1b[F" }, { K_PGUP, "\x1b[5~" }, { K_PGDN, "\x1b[6~" },
        { K_DEL, "\x1b[3~" }, { K_F1, "\x1bOP" },
    };
    if (m == KEYS_SHIFT && k == '\t') return (size_t)sprintf(out, "\x1b[Z");
    if (m == KEYS_SHIFT && k == K_DEL) return (size_t)sprintf(out, "\x1b[3;2~");
    if (m == KEYS_ALT && k >= 0x20 && k < 0x7f) return (size_t)sprintf(out, "\x1b%c", k);
    if (m == KEYS_CTRL && k >= 1 && k <= 26) return (size_t)sprintf(out, "%c", k);
    for (size_t i = 0; m == 0 && i < sizeof named / sizeof named[0]; i++) {
        if (named[i].key == k) return (size_t)sprintf(out, "%s", named[i].bytes);
    }
    if (m == 0 && (k == '\n' || k == '\t' || k == 27 || (k >= 0x20 && k < 0x7f))) {
        return (size_t)sprintf(out, "%c", k == '\n' ? '\r' : k);
    }
    fprintf(stderr, "no terminal sends key %d with modifiers %d\n", k, m);
    abort();
}

static int is_key(int s) { return s > 0 || s <= KEY(0, 0); }

static size_t step_bytes(int s, char *out)
{
    if (s <= KEY(0, 0)) {
        s = KEY(0, 0) - s;
        return key_bytes(s & 0xFFFF, s >> 16, out);
    }
    return key_bytes(s, 0, out);
}

/* The cell where text is first shown. */
static void find(const char *text, int *col, int *row)
{
    screen_update();
    for (*row = 0; *row < ROWS; (*row)++) {
        const char *at = strstr(shown[*row], text);
        if (at) {
            *col = (int)(at - shown[*row]);
            return;
        }
    }
    fprintf(stderr, "click target not shown: %s\n", text);
    for (int r = 0; r < ROWS; r++) fprintf(stderr, "%s\n", shown[r]);
    abort();
}

/* The pointer: SGR mouse reports (CSI < b;x;y M, m for a release). A
 * person's next click comes after the time a double click takes
 * (base/pointer.c's 0.4 s): sooner, it would be one with the last. */
static double last_press = -1;
static double seconds(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void report(int b, int col, int row, char how)
{
    char bytes[32];
    type(bytes, (size_t)snprintf(bytes, sizeof bytes, "\x1b[<%d;%d;%d%c", b, col + 1, row + 1, how));
}

static void new_click(void)
{
    double wait = last_press + 0.45 - seconds();
    if (last_press >= 0 && wait > 0) usleep((useconds_t)(wait * 1e6));
    last_press = seconds();
}

static void click(const struct click *c)
{
    int col = 0, row = 0;
    if (c->text) find(c->text, &col, &row);
    if (c->wheel) {
        for (int i = 0; i < abs(c->wheel); i++) report(c->wheel > 0 ? 64 : 65, col, row, 'M');
    } else if (!c->button) {
        report(35, col, row, 'M'); /* a motion, no button held */
    } else {
        new_click();
        for (int i = 0; i < c->clicks; i++) {
            report(0, col, row, 'M');
            report(0, col, row, 'm');
        }
    }
}

static void drag(const struct drag *d)
{
    int col, row;
    find(d->text, &col, &row);
    col += d->offset;
    if (d->how == PRESS) new_click();
    report(d->how == HOLD ? 32 : 0, col, row, d->how == RELEASE ? 'm' : 'M');
}

/* packages asks for a key (its key_poll_timeout and key_get, renamed). */
static int typed_key_poll_timeout(int fd, int timeout_ms)
{
    int got = key_poll_timeout(fd, 0); /* what the terminal sent before comes first */
    if (got) return got;
    int s = script[step];
    char bytes[512];
    size_t n = 0;
    if (s == END) {
        type("\x11", 1); /* Ctrl+Q */
        return key_poll_timeout(fd, timeout_ms);
    }
    step++;
    if (s == AHEAD) {
        for (; is_key(script[step]); step++) n += step_bytes(script[step], bytes + n);
        type(bytes, n);
    } else if (is_key(s)) {
        type(bytes, step_bytes(s, bytes));
    } else if (s < DOWN(0)) {
        assert(s > DOWN(100));
        for (int i = DOWN(0) - s; i > 0; i--) n += key_bytes(K_DOWN, 0, bytes + n);
        type(bytes, n);
    } else if (s <= DRAG(0)) {
        drag(&drags[DRAG(0) - s]);
    } else if (s <= CLICK(0)) {
        click(&clicks[CLICK(0) - s]);
    } else if (s == RESIZE || s == NARROW) {
        terminal_new(s == NARROW ? 71 : 110, s == NARROW ? 27 : 28);
        screen_open(BASE_FONT);
    } else {
        if (s == WAIT) {
            usleep(300000);
        } else if (s == FREE_QUEUE) {
            unlink(D("queue-busy"));
        } else if (s == TOUCH) {
            put("conf/racer.conf", "package=\"sl\"\ncommand=\"/usr/bin/other\"\nnetwork=\"0\"\n");
        } else {
            assert(s == SNAP && nsnaps < 8);
            screen_update();
            memcpy(snaps[nsnaps++], shown, sizeof shown);
        }
        return key_poll_timeout(fd, 0); /* time passed, nothing typed */
    }
    return key_poll_timeout(fd, timeout_ms);
}

static int typed_key_get(void)
{
    return typed_key_poll_timeout(-1, -1);
}

static int snap_has(int s, const char *text)
{
    assert(s < nsnaps);
    for (int r = 0; r < ROWS; r++) {
        if (strstr(snaps[s][r], text)) return 1;
    }
    return 0;
}

static int snapped(const char *text)
{
    for (int s = 0; s < nsnaps; s++) {
        if (snap_has(s, text)) return 1;
    }
    return 0;
}

/* The row of snap s that shows text, or -1. */
static int snap_row(int s, const char *text)
{
    assert(s < nsnaps);
    for (int r = 0; r < ROWS; r++) {
        if (strstr(snaps[s][r], text)) return r;
    }
    return -1;
}

/* files (progs/files.c, the file manager: another program's module, not
 * base's): the folders it answers, one each time it is asked ("": none
 * chosen). The user's home: base/open.c's open_user_dirs reads uid 1000's
 * from the password database, with no way to point it at DIR/home. */
static const char *picks[4];
static int npicks;

int files_pick(const char *from, const char *keep, const char *type, const char *what, char *out, size_t size)
{
    (void)from;
    (void)keep;
    (void)what;
    assert(strcmp(type, "inode/directory") == 0 && npicks < 4 && picks[npicks]);
    snprintf(out, size, "%s", picks[npicks++]);
    return out[0] != '\0';
}

int files_close_asked(void) { return 0; }

void open_user_dirs(char *home, size_t hsize, char *dirs, size_t dsize)
{
    snprintf(home, hsize, "%s", D("home"));
    snprintf(dirs, dsize, "Documents Downloads Music Pictures Videos Drives");
}

static void run(const char *what, const int *keys)
{
    printf("== %s\n", what);
    script = keys;
    step = nsnaps = npicks = quit_asked = 0;
    terminal_new(COLS, ROWS);
    drawn_len = 0;
    page = UPDATES;
    memset(sel, 0, sizeof sel);
    show_log = details_from = 0;
    details_name[0] = '\0';
    /* As a new run of the program: what it knows of the last job, from its files. */
    pause_state.nkeys = 0;
    pause_state.providers.count = 0;
    prov_auto_open = 0;
    job_tracker.watch.id = 0;
    job_tracker.watch.next = 0;
    job_kind[0] = job_log[0] = '\0';
    job_argv[0] = NULL;
    job_result = -1;
    update_line[0] = '\0';
    update_after_job = 0;
    update_job_seen = (struct timespec){ 0 };
    textsel_clear();
    char *argv[] = { "packages", NULL };
    assert(packages_main(1, argv) == 0);
    screen_update();
    assert(script[step] == END);
}

static void put(const char *rel, const char *text)
{
    FILE *f = fopen(D(rel), "w");
    assert(f);
    fputs(text, f);
    fclose(f);
}

/* A package its build installed: an entry of its upper's pacman database,
 * as pacman writes it. */
static void installed_in(const char *container, const char *name, const char *version, long long bytes)
{
    char rel[256], text[512];
    snprintf(rel, sizeof rel, "state/%s/upper/var/lib/pacman/local/%s-%s", container, name, version);
    assert(mkdir(D(rel), 0755) == 0);
    snprintf(text, sizeof text, "%%NAME%%\n%s\n\n%%VERSION%%\n%s\n\n%%BASE%%\n%s\n\n%%DESC%%\nA package\n\n"
             "%%SIZE%%\n%lld\n\n%%REASON%%\n1\n\n", name, version, name, bytes);
    strncat(rel, "/desc", sizeof rel - strlen(rel) - 1);
    put(rel, text);
}

/* A package's line as the lists show it: name, version, size, in columns. */
static const char *columns(const char *name, const char *version, const char *size)
{
    static char line[160];
    snprintf(line, sizeof line, "%-32s %-28s %10s", name, version, size);
    return line;
}

/* What the doubles were called with, in all. */
static const char *slurp_calls(void)
{
    static char buf[8192];
    FILE *f = fopen(D("calls"), "r");
    size_t n = f ? fread(buf, 1, sizeof buf - 1, f) : 0;
    buf[n] = '\0';
    if (f) fclose(f);
    return buf;
}

static int has(const char *rel, const char *text)
{
    char buf[4096] = "";
    FILE *f = fopen(D(rel), "r");
    if (!f) {
        return 0;
    }
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    buf[n] = '\0';
    fclose(f);
    return strstr(buf, text) != NULL;
}

int main(int argc, char **argv)
{
    assert(argc == 2 && mkdir(argv[1], 0755) == 0);
    char *real = realpath(argv[1], NULL);
    snprintf(dir, sizeof dir, "%s", real);
    free(real);
    mkdir(D("conf"), 0755);
    mkdir(D("presets"), 0755);
    mkdir(D("catalog"), 0755);
    mkdir(D("state"), 0755);
    mkdir(D("home"), 0755);
    mkdir(D("home/Projects"), 0755);
    mkdir(D("home/Downloads"), 0755);
    mkdir(D("jobs"), 0755);
    put("jobs/progress.log", "old progress\rnew progress\r\nfinal partial");
    assert(ui_log_init(&job_output, &(struct ui_log_spec){
        .flags = UI_LOG_CR_REPLACE | UI_LOG_SANITIZE | UI_LOG_KEEP_RAW_COPY,
    }, NULL) == 0);
    snprintf(job_log, sizeof job_log, "%s", D("jobs/progress.log"));
    assert(ui_log_tail_path(&job_output, job_log) == 1 && ui_log_tail_path(&job_output, job_log) == 0);
    assert(!strcmp(ui_log_text(&job_output, 1), "new progress\nfinal partial"));
    ui_log_dispose(&job_output);
    job_log[0] = '\0';
    unlink(D("jobs/progress.log"));
    /* The library's terminal backend on the test's terminal (never the one
     * the test runs in, never a window); its interface in English. */
    assert(setenv("LOCACHY_BACKEND", "tty", 1) == 0 && setenv("LOCACHY_LANG", "en", 1) == 0);
    unsetenv("LOCACHY_CONTROL");
    unsetenv("WAYLAND_DISPLAY");
    assert(pipe2(typed, O_CLOEXEC) == 0);
    screen_fd = open(D("terminal"), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    assert(screen_fd >= 0);
    clipboard_service_start();
    put("plan.txt", "checked\t2026-10-20 09:57\n"
                    "host\trepo\tmesa\t1:26.2.4-1.1\t1:26.2.5-1.1\n"
                    "host\taur\trime-wanxiang-gram-zh-hans\t2:1-1\t2:2-1\n"
                    "locachy\tnote\tsource not checked: could not fetch https://example.org/l.git (main): fatal: no\t\t\n"
                    "locachy\trebuild\tits programs, against the updated host (make.sh --boot)\t\t\n"
                    "edge\tstate\tclosed\t\t\n"
                    "edge\trepo\tlibxi\t1.8.3-1.1\t1.8.4-1.2\n"
                    "edge\trebuild\tthe host is updated\t\t\n"
                    "hello\tstate\trunning\t\t\n"
                    "hello\trebuild\tthe host is updated\t\t\n");
    put("status.txt", "leaf\tbase\t3-2\t1024\nleaf\tlabwc\t0.9.1-1\t2097152\nleaf\tsl\t\t\nmissing\tsl\n"
                      "drift\tcowsay\nclosure\t366\ninstalled\t1234\nforeign\t7\nbytes\t1288490188\n");
    put("info.txt", "microsoft-edge-stable-bin\taur\t\t155.0.4283.62-1\tThe web browser from Microsoft\t\n"
                    "sl\trepo\textra-x86-64-v2\t5.05-6.1\tSteam Locomotive runs across your terminal\t\n");
    put("commands.txt", "/usr/bin/microsoft-edge-stable\t--new-window\tMicrosoft Edge\n/usr/bin/sl\t\t\n");
    _Static_assert(sizeof ((struct search_hit *)0)->arguments == CONTAINER_ARGUMENTS, "a found recipe's arguments are not cut");
    put("search.txt", "firefox\trecipe\tfirefox\tlibnotify\t/usr/bin/firefox\t\t1\tMozilla Firefox\n");
    /* The doubles: they answer, and write down their arguments in calls.
     * With keys-wanted, apply and build stop as locachy-build does for
     * source signing keys not trusted yet (its lines, its untrusted-keys). */
    const char *lyre = "40BBCBED223F5EB2A03EF657D7D7A110ABC79A6C", *obfs = "07948FFA64160A425BCD27EAC732B1D1C28F4E2F";
    const char *board = "2FDB7D2828407F888583F6CE11A67EBD04589257D7F091303FB301B33CFB034F"; /* a SHA-256, not OpenPGP */
    char script_text[8192];
    snprintf(script_text, sizeof script_text,
             "#!/bin/sh\necho \"pkg $*\" >>%s/calls\n"
             "[ \"$1\" != install ] || echo \"pkg install: $# arguments\" >>%s/calls\n"
             "case \"$*\" in \"plan --cached --machine\") cat %s/plan.txt ;;\n"
             "\"status --machine\") cat %s/status.txt ;; info\\ *) cat %s/info.txt ;;\n"
             "search\\ *) echo \"catalog $LOCACHY_APPS_CATALOG\" >>%s/calls; cat %s/search.txt ;;\n"
             "plan) if [ -e %s/plan-fails ]; then echo 'update check failed: test' >&2; exit 1; fi\n"
             "  seq 1 60; sleep 0.2 ;;\n"
             "commands\\ *) cat %s/commands.txt ;;\n"
             "apply\\ *) if [ -e %s/keys-wanted ]; then\n"
             "  echo '===> host'; echo '===> host: done'; echo '===> edge'\n"
             "  echo '===> /usr/local/bin/locachy-build lyrebird-proxy obfs4proxy'\n"
             "  echo 'locachy-build: source signing keys not trusted yet; none is added by itself. Nothing was built:'\n"
             "  echo 'Source key to trust: lyrebird-proxy %s'\n"
             "  echo 'Source key to trust: obfs4proxy %s'\n"
             "  echo 'locachy-build: check each with its upstream project, then (as root):'\n"
             "  echo 'Trust them: locachy-build --trust-key %s %s'\n"
             "  printf 'lyrebird-proxy %s\\nobfs4proxy %s\\n' >%s/untrusted-keys\n"
             "  echo '===> edge: not done'; echo '===> not done: edge'; exit 1\n"
             "  fi; echo working; sleep 0.2 ;;\n"
             "*) echo working; sleep 0.2 ;; esac\n",
             dir, dir, dir, dir, dir, dir, dir, dir, dir, dir, lyre, obfs, obfs, lyre, lyre, obfs, dir);
    put("pkg", script_text);
    snprintf(script_text, sizeof script_text,
             "#!/bin/sh\necho \"app $*\" >>%s/calls\n"
             "if [ \"$1\" = build ] && [ -e %s/keys-wanted ]; then\n"
             "  echo 'Source key to trust: obfs4proxy %s'; echo 'Trust them: locachy-build --trust-key %s'\n"
             "  echo 'obfs4proxy %s' >%s/untrusted-keys; exit 3\nfi\n"
             "if [ \"$1\" = build ] && [ -e %s/keys-many ]; then\n"
             "  : >%s/untrusted-keys\n"
             "  i=1; while [ $i -le 35 ]; do\n"
             "    h=$(printf '%%02X' $i)\n"
             "    fpr=\"${h}${h}${h}${h}${h}${h}${h}${h}${h}${h}${h}${h}${h}${h}${h}${h}${h}${h}${h}${h}\"\n"
             "    echo \"Source key to trust: pkg${i} ${fpr}\"\n"
             "    echo \"pkg${i} ${fpr}\" >>%s/untrusted-keys\n"
             "    i=$((i + 1))\n"
             "  done; exit 3\nfi\n"
             "if [ \"$1\" = build ] && [ -e %s/keys-board ]; then\n" /* as refuse_board_key writes them */
             "  echo 'Source key to trust: linux-board %s'\n"
             "  echo '  owner:        Acme Linux, https://acme.example'\n"
             "  echo '  fingerprint:  %s'; echo 'Trust them: locachy-build --trust-key %s'\n"
             "  echo 'linux-board %s' >%s/untrusted-keys; exit 3\nfi\n"
             "if [ \"$1\" = build ] && [ -e %s/choices-wanted ]; then\n"
             "  echo 'AUR provider to choose: electron34 electron34>=34.0'\n"
             "  printf 'AUR provider option: electron34\\telectron34-bin\\t34.5.8-1\\t120\\t0\\tPrebuilt runtime\\n'\n"
             "  printf 'AUR provider option: electron34\\telectron34\\t34.5.8-1\\t15\\t0\\tSource runtime\\n'\n"
             "  exit 4\nfi\n"
             "if [ \"$1\" = build ] && [ -e %s/choices-multi ]; then\n"
             "  echo 'AUR provider to choose: electron34 electron34>=34.0'\n"
             "  printf 'AUR provider option: electron34\\telectron34-bin\\t34.5.8-1\\t120\\t0\\tPrebuilt runtime\\n'\n"
             "  printf 'AUR provider option: electron34\\telectron34\\t34.5.8-1\\t15\\t0\\tSource runtime\\n'\n"
             "  echo 'AUR provider to choose: vulkan-driver vulkan-driver'\n"
             "  printf 'AUR provider option: vulkan-driver\\tvulkan-radeon-git\\t25.0-1\\t40\\t0\\tAMD git\\n'\n"
             "  printf 'AUR provider option: vulkan-driver\\tvulkan-intel-git\\t25.0-1\\t35\\t0\\tIntel git\\n'\n"
             "  exit 4\nfi\n"
             "if [ \"$1\" = build ] && [ -e %s/choices-stale ]; then\n"
             "  echo 'AUR provider to choose: electron34 electron34>=34.0 electron34-old'\n"
             "  printf 'AUR provider option: electron34\\telectron34-bin\\t34.5.8-1\\t120\\t0\\tPrebuilt runtime\\n'\n"
             "  exit 4\nfi\n"
             "echo done\n",
             dir, dir, obfs, obfs, obfs, dir, dir, dir, dir, dir, board, board, board, board, dir, dir, dir, dir);
    put("app", script_text);
    chmod(D("pkg"), 0755);
    chmod(D("app"), 0755);
    const char *edge = "package=\"microsoft-edge-stable-bin\"\nextras=\"\"\ncommand=\"/usr/bin/microsoft-edge-stable\"\n"
                       "arguments=\"\"\nnetwork=\"1\"\ndirectories=\"\"\n";
    const char *firefox = "# Mozilla Firefox\npackage=\"firefox\"\nextras=\"libnotify\"\n"
                          "command=\"/usr/bin/firefox\"\narguments=\"\"\nnetwork=\"1\"\ndirectories=\"\"\n";
    /* Only the installed copy predates the microphone key; the preset opts out. */
    snprintf(script_text, sizeof script_text, "%smicrophone=\"0\"\n", edge);
    put("catalog/edge.conf", script_text); /* app presets; the system's (host programs) come later */
    put("catalog/firefox.conf", firefox);
    put("conf/edge.conf", edge);
    mkdir(D("state/edge"), 0755);
    mkdir(D("state/edge/upper.prev"), 0755);
    put("state/edge/built", "date=\"2026-10-20 10:02:06\"\n");

    run("the plan: a row each, marked but the running one", (const int[]){ END });
    assert(on_screen("[x] host") && on_screen("2 updates, some from the AUR"));
    assert(on_screen("[x] locachy") && on_screen("rebuild: its programs"));
    assert(on_screen("source not checked: could not fetch https://example.org/l.git (main): fatal: no; rebuild"));
    assert(on_screen("[x] edge") && on_screen("1 update; rebuild: the host is updated"));
    assert(on_screen("[ ] hello") && on_screen("running"));
    assert(on_screen("checked 2026-10-20 09:57"));
    assert(on_screen("mesa") && on_screen("1:26.2.4-1.1 -> 1:26.2.5-1.1")); /* host's details */
    /* Where updates come from, over the list: rc.conf says nothing (the
     * defaults), no commit recorded, no catalog; the app presets a row of
     * their own, nothing in the plan for them. */
    assert(on_screen("LOCachy source: its commit is not recorded; updates: https://github.com/niuyuanzhao/locachy.git (main)"));
    assert(on_screen("App presets: none installed; updates: https://github.com/niuyuanzhao/locachy-apps.git (main)"));
    assert(on_screen("[ ] apps") && on_screen("up to date"));

    /* A plan whose only host work is a declared leaf that is not installed. */
    char plan_text[1024];
    FILE *saved_plan = fopen(D("plan.txt"), "r");
    assert(saved_plan);
    size_t plan_size = fread(plan_text, 1, sizeof plan_text - 1, saved_plan);
    plan_text[plan_size] = '\0';
    fclose(saved_plan);
    put("plan.txt", "checked\t2026-10-20 09:57\nhost\tmissing\tsof-firmware\t\tdeclared, not installed\n");
    run("a declared package not installed: host marked, its details", (const int[]){ END });
    assert(on_screen("[x] host") && on_screen("1 declared to install"));
    assert(on_screen("install sof-firmware") && on_screen("declared, not installed"));
    unlink(D("calls"));
    run("a declared package not installed: applied with the host",
        (const int[]){ 'a', 'y', WAIT, WAIT, WAIT, END });
    assert(has("calls", "pkg apply host\n"));
    put("plan.txt", plan_text);

    unlink(D("calls"));
    run("unmark edge, apply, yes: host and locachy only",
        (const int[]){ K_DOWN, K_DOWN, K_DOWN, ' ', 'a', 'y', WAIT, WAIT, WAIT, END });
    assert(has("calls", "pkg apply host locachy\n"));
    assert(on_screen("done"));
    /* That job ended without an update state at all: said so, not guessed. */
    assert(on_screen("After the update: no update state recorded") && !on_screen("Update failed"));

    /* How the update takes effect (process 1's update-state.h): a line above
     * the plan while something is pending; none for no file or idle; after
     * an Apply, still being checked until process 1 writes after the job,
     * then its outcome. */
    put("update-state", "state=failed\nerror=re-exec check failed: exit 139\n");
    run("a failed update: its reason above the plan", (const int[]){ END });
    assert(on_screen("Update failed: re-exec check failed: exit 139") && on_screen("[x] host") &&
           on_screen("checked 2026-10-20 09:57"));
    put("update-state", "state=services\nrestarted=network\nstale_programs=foot,firefox\n");
    run("programs still on old files: named above the plan", (const int[]){ END });
    assert(on_screen("Update: services restarted (network). Still on the old version until reopened: foot, firefox."));
    put("update-state", "garbage without a state\n");
    run("a garbled update state: said to be unknown", (const int[]){ END });
    assert(on_screen("Update state unknown: its file has no state line or cannot be read."));
    put("update-state", "state=idle\n");
    run("idle: no update line", (const int[]){ END });
    assert(!on_screen("Update:") && !on_screen("Update state") && !on_screen("After the update") && on_screen("[x] host"));
    unlink(D("update-state"));
    run("no update state: no update line", (const int[]){ END });
    assert(!on_screen("Update:") && !on_screen("Update state") && !on_screen("After the update"));
    puts("PASS packages update line: failed, services and garbled shown above the plan; none for idle or no file");

    put("update-state", "state=idle\n");
    time_t hour_ago = time(NULL) - 3600;
    assert(utimensat(AT_FDCWD, D("update-state"), (const struct timespec[]){ { hour_ago, 0 }, { hour_ago, 0 } }, 0) == 0);
    run("after an Apply, before process 1 has looked: still being checked",
        (const int[]){ 'a', 'y', WAIT, WAIT, WAIT, END });
    assert(has("calls", "pkg apply host locachy edge\n"));
    assert(on_screen("After the update: still being checked (process 1 looks once the job has ended)."));
    put("update-after", "state=services\nrestarted=network,udev\nstale_programs=foot\n");
    run("after an Apply: the services restarted and the programs on old files",
        (const int[]){ 'a', 'y', WAIT, WAIT, WAIT, END });
    assert(on_screen("Update: services restarted (network, udev). Still on the old version until reopened: foot."));
    put("update-after", "state=idle\n");
    run("after an Apply: all of it in effect", (const int[]){ 'a', 'y', WAIT, WAIT, WAIT, END });
    assert(on_screen("After the update: all of it is in effect; nothing waits."));
    put("update-after", "state=failed\nerror=execve failed: No such file or directory\n");
    run("after an Apply: the failure's reason", (const int[]){ 'a', 'y', WAIT, WAIT, WAIT, END });
    assert(on_screen("Update failed: execve failed: No such file or directory"));
    unlink(D("update-state"));
    unlink(D("update-after"));
    puts("PASS packages after an Apply: still being checked until process 1 writes after the job, then its outcome");

    /* Esc, q and Alt+q at the top: nothing; F1: the keys (Esc closes them);
     * only Ctrl+Q (the script's end) quits. Shift+Tab: the page before.
     * F1's screen is the library's (ui_help), reading the terminal itself:
     * the Esc after F1 is typed ahead, and what it showed is in drawn. */
    run("Esc, q and Alt+q do not quit; F1 shows the keys; Shift+Tab goes back a page",
        (const int[]){ 27, 'q', KEY('q', KEYS_ALT), AHEAD, K_F1, 27, SNAP, KEY('\t', KEYS_SHIFT), END });
    assert(was_drawn("Packages keys") && was_drawn("Next or previous page: Updates, Containers, Host"));
    assert(!snap_has(0, "Packages keys") && snap_has(0, "[Ctrl+Q: quit]") && snap_has(0, "[F1: help]"));
    assert(!snap_has(0, "q: back") && page == HOST);
    /* A question waits through Alt+y and other keys; Enter is no; y after
     * them is yes. (Home's key is process 1's: none reaches a program on a
     * terminal.) */
    unlink(D("calls"));
    run("a question: Alt+y and x are no answer, Enter is no",
        (const int[]){ 'a', KEY('y', KEYS_ALT), 'x', SNAP, '\n', WAIT, END });
    assert(snap_has(0, "Apply: host locachy edge [y/N]") && !has("calls", "pkg apply"));
    run("a question: y after another key is yes",
        (const int[]){ 'a', 'x', 'y', WAIT, WAIT, WAIT, END });
    assert(has("calls", "pkg apply host locachy edge\n"));
    /* Ctrl+Q in a question quits, with nothing done. */
    unlink(D("calls"));
    run("Ctrl+Q in a question quits", (const int[]){ 'a', KEY('q' & 0x1F, KEYS_CTRL), END });
    assert(!has("calls", "pkg apply"));

    /* An apply stops for source signing keys: not a failure, a person's
     * decision. The keys are listed (package, fingerprint as gpg groups it,
     * the recipe whose validpgpkeys name it: LOCachy's own, else the AUR's);
     * Ctrl+C copies the command that trusts them; the pane's text is
     * selected with the pointer (the primary selection), Ctrl+C copies it;
     * Ctrl+A then Ctrl+C all of it. */
    char printed[256], command[256], expect[1024], cell[1024];
    snprintf(printed, sizeof printed, "locachy-build --trust-key %s %s", obfs, lyre);
    snprintf(command, sizeof command, "sudo %s", printed);
    mkdir(D("pkgbuilds"), 0755);
    mkdir(D("pkgbuilds/obfs4proxy"), 0755);
    put("keys-wanted", "");
    unlink(D("calls"));
    struct click line_click[] = { { "Source key to trust: lyrebird-proxy", BTN_LEFT, 3, 0 } }; /* triple */
    clicks = line_click;
    run("apply stopped for source signing keys: listed, the command copied, a line selected",
        (const int[]){ 'a', 'y', WAIT, WAIT, WAIT, SNAP, KEY('c' & 0x1F, KEYS_CTRL), SNAP, CLICK(0), END });
    snprintf(expect, sizeof expect, "Source key to trust: lyrebird-proxy %s", lyre);
    assert(strcmp(copied[1], expect) == 0); /* the triple click: its line, as the primary selection */
    assert(strcmp(copied[0], command) == 0); /* nothing selected: what locachy-build printed, run with sudo */
    assert(snap_has(0, "Waiting for you: source signing keys to trust. None is trusted by itself."));
    snprintf(expect, sizeof expect, "%-24s %s", "lyrebird-proxy", "40BB CBED 223F 5EB2 A03E  F657 D7D7 A110 ABC7 9A6C");
    assert(snap_has(0, expect));
    snprintf(expect, sizeof expect, "%-24s %s", "obfs4proxy", "0794 8FFA 6416 0A42 5BCD  27EA C732 B1D1 C28F 4E2F");
    assert(snap_has(0, expect));
    assert(snap_has(0, "validpgpkeys of the AUR's recipe: "
                       "https://aur.archlinux.org/cgit/aur.git/tree/PKGBUILD?h=lyrebird-proxy"));
    assert(snap_has(0, "validpgpkeys of LOCachy's recipe: /"));
    key_source("obfs4proxy", expect, sizeof expect);
    snprintf(cell, sizeof cell, "validpgpkeys of LOCachy's recipe: %s/pkgbuilds/obfs4proxy", dir);
    assert(strcmp(expect, cell) == 0);
    assert(snap_has(0, "Check each with its upstream project; then run this in a terminal (sudo asks for your password):"));
    assert(snap_has(0, command) && snap_has(0, "once they are trusted, g continues where it stopped."));
    assert(snap_has(0, "Output: Apply: host locachy edge (stopped)") && snap_has(0, "Ctrl+A, Ctrl+C: copy all"));
    assert(snap_has(0, "Apply: host locachy edge: stopped for source signing keys to trust (below)"));
    assert(snap_has(0, "[g: continue]") && snap_has(0, "[Ctrl+C: copy]"));
    snprintf(expect, sizeof expect, "Copied: %s", command);
    assert(snap_has(1, expect));
    assert(has("calls", "pkg apply host locachy edge\n") && pause_state.nkeys == 2);

    /* Another run of the program finds it stopped (its files). A drag over
     * two lines of the output: the primary selection; y copies it; a row
     * clicked, the selection goes; Y: all of the output. */
    struct drag selecting[] = {
        { "Source key to trust: lyrebird-proxy", 0, PRESS },
        { "Source key to trust: obfs4proxy", 10, HOLD }, /* over the next line */
        { "Source key to trust: obfs4proxy", 10, RELEASE },
    };
    struct click row_click[] = { { "[x] host", BTN_LEFT, 1, 0 } };
    drags = selecting;
    clicks = row_click;
    run("stopped, found again: a drag selects, Ctrl+C copies it; Ctrl+A then Ctrl+C copies all the output",
        (const int[]){ DRAG(0), DRAG(1), DRAG(2), KEY('c' & 0x1F, KEYS_CTRL), SNAP, CLICK(0),
                       KEY('a' & 0x1F, KEYS_CTRL), KEY('c' & 0x1F, KEYS_CTRL), SNAP, END });
    snprintf(expect, sizeof expect, "Source key to trust: lyrebird-proxy %s\n  Source key", lyre);
    assert(strcmp(copied[1], expect) == 0); /* the drag: the primary selection; y: the same (below) */
    assert(snap_has(0, "Copied 2 lines: Source key to trust: lyrebird-proxy"));
    /* Y: the keys as the pane shows them, their origins whole, then the output. */
    assert(strncmp(copied[0], "Waiting for you: source signing keys to trust. None is trusted by itself.\n", 74) == 0);
    assert(strstr(copied[0], "validpgpkeys of the AUR's recipe: "
                             "https://aur.archlinux.org/cgit/aur.git/tree/PKGBUILD?h=lyrebird-proxy\n"));
    snprintf(cell, sizeof cell, "validpgpkeys of LOCachy's recipe: %s/pkgbuilds/obfs4proxy\n", dir);
    assert(strstr(copied[0], cell));
    snprintf(cell, sizeof cell, "\n  %s\nCtrl+C copies the command; once they are trusted, g continues where it stopped.\n"
             "===> host\n===> host: done\n===> edge\n", command);
    assert(strstr(copied[0], cell));
    snprintf(expect, sizeof expect, "\nTrust them: %s\n===> edge: not done\n===> not done: edge", printed);
    assert(strstr(copied[0], expect) && strcmp(copied[0] + strlen(copied[0]) - strlen(expect), expect) == 0);
    assert(snap_has(1, "Copied 19 lines: Waiting for you: source signing keys to trust.") && pause_state.nkeys == 2);

    /* Another run of the program finds it stopped (its files); narrow, the
     * command wraps, each line but the last ending in " \": one command to a
     * shell, selected and pasted together. */
    run("stopped, found again by a new run; narrow: the command wraps", (const int[]){ NARROW, SNAP, END });
    int at = snap_row(0, "locachy-build --trust-key \\");
    snprintf(expect, sizeof expect, "%s \\", obfs);
    assert(at > 0 && strstr(snaps[0][at + 1], expect) && strstr(snaps[0][at + 2], lyre));
    assert(!strstr(snaps[0][at + 2], "\\") && snap_has(0, "Waiting for you: source signing keys to trust."));
    /* The origin wider than the pane: on the rows below, under itself, whole. */
    int from = snap_row(0, "validpgpkeys of the AUR's recipe: ");
    char joined[512] = "";
    for (int k = 0; from > 0 && k < 3; k++) {
        size_t len = strlen(joined);
        snprintf(joined + len, sizeof joined - len, "%s", snaps[0][from + k] + 29);
        for (len = strlen(joined); len > 0 && joined[len - 1] == ' '; len--) joined[len - 1] = '\0';
    }
    assert(strcmp(joined, "validpgpkeys of the AUR's recipe: "
                          "https://aur.archlinux.org/cgit/aur.git/tree/PKGBUILD?h=lyrebird-proxy") == 0);
    assert(at > from + 2);

    /* A person trusts one in a terminal (--trust-key takes its line out of
     * untrusted-keys): it shows as trusted, the command has the other only. */
    snprintf(expect, sizeof expect, "obfs4proxy %s\n", obfs);
    put("untrusted-keys", expect);
    run("one trusted in a terminal: marked so, the command for the rest; Ctrl+C copies it as y does",
        (const int[]){ SNAP, KEY('c' & 0x1F, KEYS_CTRL), END });
    snprintf(expect, sizeof expect, "%-24s %s   trusted now", "lyrebird-proxy",
             "40BB CBED 223F 5EB2 A03E  F657 D7D7 A110 ABC7 9A6C");
    assert(snap_has(0, expect));
    snprintf(expect, sizeof expect, "sudo locachy-build --trust-key %s", obfs);
    assert(strcmp(copied[0], expect) == 0);

    /* All trusted: g goes on from where it stopped, with the plan it
     * stopped with: the target done (host) is not applied again; the job's
     * output goes on after what it printed. */
    put("untrusted-keys", "");
    unlink(D("keys-wanted"));
    unlink(D("calls"));
    run("all trusted: g continues the apply, the targets not done",
        (const int[]){ SNAP, 'g', SNAP, WAIT, WAIT, WAIT, SNAP, END });
    assert(snap_has(0, "All of them are trusted now: g continues where it stopped."));
    assert(snap_has(1, "Apply: host locachy edge: continuing; it goes on if you leave."));
    assert(has("calls", "pkg apply locachy edge\n") && !has("calls", "pkg apply host"));
    /* The continuation is a new job, queued: its own output after the one
     * that stopped; what is asked for, the targets not done. */
    char stopped_log[64], continued_log[64];
    snprintf(stopped_log, sizeof stopped_log, "jobs/%d.log", queued - 1);
    snprintf(continued_log, sizeof continued_log, "jobs/%d.log", queued);
    assert(has(stopped_log, "Trust them: ") && has(continued_log, "working\n") && !has(continued_log, "Trust them"));
    assert(has("submitted", "pkg-apply host locachy edge\npkg-apply locachy edge\n"));
    assert(queue[queued - 1].state[0] == 'k'); /* the one that stopped: the queue says keys, not failed */
    assert(snap_has(2, "Output: Apply: host locachy edge (done)") && !snap_has(2, "[g: continue]") && pause_state.nkeys == 0);

    /* A container's build stops so too; g builds it again (nothing was
     * built before its keys were checked). */
    put("keys-wanted", "");
    unlink(D("calls"));
    run("a container's build stopped for a key: g builds it again once trusted",
        (const int[]){ '\t', 'b', WAIT, WAIT, SNAP, END });
    assert(snapped("build edge: stopped for source signing keys to trust") && snapped("[g: continue]"));
    put("untrusted-keys", "");
    unlink(D("keys-wanted"));
    run("a container's build, continued", (const int[]){ '\t', 'g', WAIT, WAIT, SNAP, END });
    const char *built = strstr(slurp_calls(), "app build edge\n");
    assert(built && strstr(built + 1, "app build edge\n") && snapped("build edge (done)"));
    unlink(D("untrusted-keys"));

    /* Many source keys (>32, exceeding lower pane height): dynamic wanted array
     * keeps all 35 keys, build_trust_command includes the 35th fingerprint without
     * truncation, and both normal and narrow/short panes still render the
     * wrapped trust command instead of letting the key list erase it
     * (keys_bottom regression test). */
    put("keys-many", "");
    unlink(D("calls"));
    run("many source signing keys (>32) in short pane: command stays visible and uncut",
        (const int[]){ '\t', 'b', WAIT, WAIT, SNAP, NARROW, SNAP, KEY('c' & 0x1F, KEYS_CTRL), END });
    assert(pause_state.nkeys == 35);
    assert(snap_has(0, "sudo locachy-build --trust-key"));
    assert(snap_has(0, "0101010101010101010101010101010101010101"));
    assert(snap_has(1, "sudo locachy-build --trust-key \\"));
    assert(snap_has(1, "0101010101010101010101010101010101010101"));
    assert(strstr(copied[0], "sudo locachy-build --trust-key 0101010101010101010101010101010101010101") != NULL);
    assert(strstr(copied[0], "2323232323232323232323232323232323232323") != NULL);
    unlink(D("keys-many"));
    unlink(D("untrusted-keys"));
    puts("PASS many source keys (>32) in short pane: all 35 kept, trust command preserved and uncut");

    /* The board's kernel comes with a key that is not OpenPGP: whose it is and
     * what it allows instead of a recipe, its 64 digits whole, one command. */
    put("keys-board", "");
    run("stopped for the board kernel's key: its owner, what it allows, the whole fingerprint",
        (const int[]){ '\t', 'b', WAIT, WAIT, SNAP, KEY('c' & 0x1F, KEYS_CTRL), NARROW, SNAP, END });
    assert(pause_state.nkeys == 1);
    snprintf(expect, sizeof expect, "%-24s %s", "linux-board",
             "2FDB 7D28 2840 7F88 8583 F6CE 11A6 7EBD  0458 9257 D7F0 9130 3FB3 01B3 3CFB 034F");
    assert(snap_has(0, expect));
    assert(snap_has(0, "Key of Acme Linux, https://acme.example; its owner can replace the kernel"));
    assert(!snap_has(0, "validpgpkeys"));
    snprintf(command, sizeof command, "sudo locachy-build --trust-key %s", board);
    assert(snap_has(0, command) && strcmp(copied[0], command) == 0);
    assert(snap_has(1, board)); /* narrow: the command has it whole */
    put("untrusted-keys", "");
    unlink(D("keys-board"));
    run("the board kernel's key trusted in a terminal", (const int[]){ SNAP, END });
    assert(snap_has(0, "034F   trusted now") && snap_has(0, "All of them are trusted now: g continues where it stopped."));
    unlink(D("untrusted-keys"));
    puts("PASS the board kernel's key: owner, what it allows and the whole fingerprint shown; trusted now once accepted");

    /* A container's build stops to choose an AUR dependency provider (exit 4 /
     * state "choices"): live transition auto-opens the shared picker so Enter
     * chooses immediately; Esc returns to the lower pane where g warns before
     * choosing, Ctrl+C copies the --set-provider command, and p or clicking
     * the row opens the picker again. */
    unlink(D("aur-providers.conf"));
    put("choices-wanted", "");
    unlink(D("calls"));
    run("AUR dependency provider choice: live auto-open picks immediately on Enter",
        (const int[]){ '\t', 'b', WAIT, WAIT, '\n', SNAP, END });
    assert(queue[queued].state[0] == 'c'); /* state "choices" */
    assert(has("aur-providers.conf", "electron34=electron34-bin\n"));
    assert(snap_has(0, "g continues.") && snap_has(0, "electron34>=34.0 -> electron34-bin (saved)"));
    puts("PASS AUR provider choice: live job transition auto-opens picker and Enter saves immediately");

    unlink(D("aur-providers.conf"));
    unlink(D("calls"));
    run("AUR dependency provider choice: Esc returns to pane, Ctrl+C copies CLI fallback, g warns before p, p picks and saves",
        (const int[]){ '\t', 'b', WAIT, WAIT, 27, SNAP, KEY('c' & 0x1F, KEYS_CTRL), 'g', SNAP, 'p', '\n', SNAP, END });
    assert(queue[queued].state[0] == 'c'); /* state "choices" */
    assert(snap_has(0, "[p: choose provider]") && snap_has(0, "[g: continue]"));
    assert(snap_has(0, "electron34>=34.0 (2 options): electron34-bin, electron34"));
    assert(strcmp(copied[0], "sudo locachy-build --set-provider electron34 PACKAGE") == 0);
    assert(snap_has(1, "Choose the remaining AUR provider(s) first (p)."));
    assert(has("aur-providers.conf", "electron34=electron34-bin\n"));
    assert(snap_has(2, "g continues.") && snap_has(2, "electron34>=34.0 -> electron34-bin (saved)"));
    unlink(D("choices-wanted"));
    run("AUR dependency provider choice: reopen recovers choices state (without auto-opening) and g continues",
        (const int[]){ '\t', SNAP, 'g', WAIT, WAIT, SNAP, END });
    assert(snap_has(0, "All providers chosen: g continues."));
    const char *prov_built = strstr(slurp_calls(), "app build edge\n");
    assert(prov_built && strstr(prov_built + 1, "app build edge\n") && snap_has(1, "build edge (done)"));
    puts("PASS AUR provider choice: p chooses and writes aur-providers.conf, Ctrl+C copies fallback, g blocks until chosen and continues");

    /* Multi-provider (2 capabilities): live auto-open shows the overview list;
     * Esc returns to the pane where clicking the second provider row jumps
     * straight into its options, then p finishes the first and selects [ Continue ]. */
    unlink(D("aur-providers.conf"));
    put("choices-multi", "");
    unlink(D("calls"));
    struct click prov_row_click[] = { { "vulkan-driver (2 options)", BTN_LEFT, 1, 0 } };
    clicks = prov_row_click;
    run("multi-provider choice: overview list, clickable provider row, then p finishes remaining",
        (const int[]){ '\t', 'b', WAIT, WAIT, SNAP, 27, SNAP, CLICK(0), '\n', SNAP, 'p', '\n', '\n', '\n', SNAP, END });
    assert(snap_has(0, "Choose AUR dependency providers"));
    assert(snap_has(1, "electron34>=34.0 (2 options)") && snap_has(1, "vulkan-driver (2 options)"));
    assert(has("aur-providers.conf", "vulkan-driver=vulkan-radeon-git\n"));
    assert(snap_has(2, "vulkan-driver -> vulkan-radeon-git (saved)"));
    assert(has("aur-providers.conf", "electron34=electron34-bin\n"));
    assert(snap_has(3, "All providers chosen: g continues."));
    unlink(D("choices-multi"));
    unlink(D("aur-providers.conf"));
    puts("PASS multi-provider choice: overview picker, clickable provider row, and completion");

    /* Stale recorded provider in aur-providers.conf: not treated as resolved
     * while the stale value remains; Esc shows pane, g warns, p shows (was ...) and updates the file. */
    put("aur-providers.conf", "electron34=electron34-old\n");
    put("choices-stale", "");
    unlink(D("calls"));
    run("stale AUR provider choice: flagged invalid, p prompts with (was ...) and replaces it",
        (const int[]){ '\t', 'b', WAIT, WAIT, 27, SNAP, 'g', SNAP, 'p', '\n', SNAP, END });
    assert(snap_has(0, "electron34>=34.0: recorded electron34-old is no longer valid (1 options): electron34-bin"));
    assert(snap_has(1, "Choose the remaining AUR provider(s) first (p)."));
    assert(was_drawn("Choose AUR package for electron34>=34.0 (was electron34-old; saved for future builds)"));
    assert(has("aur-providers.conf", "electron34=electron34-bin\n") && !has("aur-providers.conf", "electron34-old"));
    assert(snap_has(2, "g continues.") && snap_has(2, "electron34>=34.0 -> electron34-bin (saved)"));
    unlink(D("choices-stale"));
    unlink(D("aur-providers.conf"));
    puts("PASS stale AUR provider choice: rejected until replaced via p, prompt shows (was ...)");

    /* Log lines longer than 256 bytes are preserved in job_output and passed
     * directly to textsel_put without 255-byte stack truncation: triple-clicking
     * the drawn line in a 340-cell-wide frame (or copying via textsel) would
     * otherwise lose the tail past byte 255. Verify both ui_log_line and
     * pkg_draw_body's rendered textsel buffer directly. */
    char long_line[420];
    memset(long_line, 'x', 300);
    memcpy(long_line + 300, "TAIL_MARKER_320", 16);
    long_line[315] = '\n';
    long_line[316] = '\0';
    put("jobs/long.log", long_line);
    assert(ui_log_init(&job_output, &(struct ui_log_spec){
        .tail_bytes = 32767, .max_lines = 2048, .max_line = 4095,
        .flags = UI_LOG_CR_REPLACE | UI_LOG_SANITIZE | UI_LOG_KEEP_RAW_COPY,
    }, NULL) == 0);
    snprintf(job_log, sizeof job_log, "%s", D("jobs/long.log"));
    assert(ui_log_tail_path(&job_output, job_log) == 1);
    const char *got_long = ui_log_line(&job_output, 0, NULL);
    assert(got_long && strlen(got_long) == 315 && strstr(got_long, "TAIL_MARKER_320") != NULL);
    /* Also render through the package pane into textsel (SHOWN_COLS == 512) and
     * triple-click the log line to verify textsel_put received all 315 bytes. */
    terminal_new(340, ROWS);
    screen_open(BASE_FONT);
    show_log = 1;
    pause_state.nkeys = 0;
    pause_state.providers.count = 0;
    job_tracker.watch.id = 0;
    job_result = 0;
    ui_app_draw(&main_app);
    int long_row = -1;
    for (int r = 0; r < ROWS; r++) {
        struct pointer_event pe = { .col = 4, .row = r, .button = BTN_LEFT, .pressed = 1, .clicks = 3 };
        if (textsel_pointer(&pe, 1) == TEXTSEL_MADE) {
            char *got = textsel_get();
            if (got && strstr(got, "TAIL_MARKER_320")) {
                assert(strlen(got) == 315);
                long_row = r;
            }
            free(got);
            textsel_clear();
            if (long_row >= 0) break;
        }
    }
    assert(long_row >= 0);
    ui_log_dispose(&job_output);
    job_log[0] = '\0';
    unlink(D("jobs/long.log"));
    puts("PASS long job log lines (>256 bytes) are not truncated in job_output or pane rendering");

    run("check: its output in the pane, how it ended, which lines; PgUp scrolls it back",
        (const int[]){ 'c', WAIT, WAIT, WAIT, SNAP, K_PGUP, END });
    assert(has("calls", "pkg plan\n"));
    assert(snapped("Output: check for updates (done)") && snapped("lines 44-60 of 60"));
    assert(on_screen("lines 29-45 of 60") && !on_screen("lines 44-60"));
    assert(sel[UPDATES] == 0); /* the list did not move */

    /* Asked for while another program's job runs: queued, and the pane's
     * title says so (not "running") until the queue starts it. */
    put("queue-busy", "");
    run("check while the queue is busy: queued, then running, then done",
        (const int[]){ 'c', SNAP, FREE_QUEUE, WAIT, WAIT, WAIT, SNAP, END });
    assert(snap_has(0, "Output: check for updates (queued)") && !snap_has(0, "(running)"));
    assert(snap_has(0, "check for updates: queued (1 before it); it goes on if you leave."));
    assert(snap_has(1, "Output: check for updates (done)"));

    run("containers: Ctrl+Q in an unchanged form quits", (const int[]){ '\t', '\n', KEY('q' & 0x1F, KEYS_CTRL), END });
    run("containers: Ctrl+Q asks before discarding a changed form",
        (const int[]){ '\t', '\n', K_DOWN, '\n', 'x', '\n', KEY('q' & 0x1F, KEYS_CTRL), SNAP,
                       27, SNAP, KEY('q' & 0x1F, KEYS_CTRL), 'y', END });
    assert(snap_has(0, "Quit without saving changes?") && snap_has(1, "microsoft-edge-stable-binx"));
    assert(!has("conf/edge.conf", "microsoft-edge-stable-binx"));
    unlink(D("calls"));
    run("containers: edge, its form (looked up), microphone on when its configuration has no key",
        (const int[]){ '\t', '\n', SNAP, 27, END });
    assert(snapped("Container edge") && snapped("microsoft-edge-stable-bin") && snapped("AUR 155.0.4283.62-1"));
    assert(snapped("yes (locachy-net)") && snapped("fixed once made"));
    int mic_row = snap_row(0, "Microphone    yes ");
    int cast_row = snap_row(0, "Screen sharing no ");
    assert(mic_row >= 0 && strstr(snaps[0][mic_row], "Enter: switch; allow microphone and playback capture"));
    assert(cast_row == mic_row + 1 && strstr(snaps[0][cast_row], "Enter: switch; the person chooses a screen each time"));
    assert(!has("conf/edge.conf", "microphone="));
    assert(has("calls", "pkg info microsoft-edge-stable-bin\n"));
    assert(on_screen("edge") && on_screen("network") && on_screen("built 2026-10-20 10:02:06 (previous kept)"));
    assert(on_screen("allowed         Microphone "));
    puts("PASS an existing app without a microphone key shows microphone on; both capture settings have hints");

    /* What edge's build installed over the host's: its upper's pacman
     * database, with its version file and the whiteout of a host package
     * the build replaced (overlayfs makes a character device; a plain file
     * here: neither has a desc, so neither is a package). plain is not
     * built. */
    const char *db[] = { "state/edge/upper", "state/edge/upper/var", "state/edge/upper/var/lib",
                         "state/edge/upper/var/lib/pacman", "state/edge/upper/var/lib/pacman/local" };
    for (size_t i = 0; i < sizeof db / sizeof db[0]; i++) {
        mkdir(D(db[i]), 0755);
    }
    put("state/edge/upper/var/lib/pacman/local/ALPM_DB_VERSION", "9\n");
    put("state/edge/upper/var/lib/pacman/local/glibc-2.40+r16-1", "");
    installed_in("edge", "microsoft-edge-stable-bin", "155.0.4283.62-1", 629145600);
    installed_in("edge", "zlib-ng", "2.2.2-1", 204800);
    installed_in("edge", "gtk3", "1:3.24.43-4", 50331648);
    installed_in("edge", "libxss", "1.2.4-1", 37500);
    installed_in("edge", "nss", "3.105-1", 7340032);
    installed_in("edge", "libcups", "2:2.4.11-1", 1048576);
    installed_in("edge", "xdg-utils", "1.2.1-1", 300000);
    installed_in("edge", "at-spi2-core", "2.54.0-2", 4194304);
    put("conf/plain.conf", "package=\"sl\"\nextras=\"\"\ncommand=\"/usr/bin/sl\"\n");
    run("containers: what each build installed, in all; edge's packages by name, their versions and sizes",
        (const int[]){ '\t', END });
    assert(on_screen("8 packages, 660.5 MiB  built 2026-10-20 10:02:06 (previous kept)"));
    assert(on_screen("Its build installed 8 packages, 660.5 MiB; the rest is the host's"));
    assert(on_screen(columns("Package", "Version", "Size")));
    assert(on_screen(columns("at-spi2-core", "2.54.0-2", "4.0 MiB")) && on_screen(columns("libxss", "1.2.4-1", "36.6 KiB")));
    assert(on_screen(columns("microsoft-edge-stable-bin", "155.0.4283.62-1", "600.0 MiB")));
    assert(on_screen(columns("gtk3", "1:3.24.43-4", "48.0 MiB")) && on_screen(columns("libcups", "2:2.4.11-1", "1.0 MiB")));
    assert(on_screen("Details: edge   l: output") && !on_screen("Details: edge ("));
    assert(on_screen("lines 1-17 of 20   PgUp/PgDn: scroll") && !on_screen("zlib-ng") && !on_screen("glibc"));
    struct click wheel[] = { { "Its build installed", 0, 0, 1 } };
    clicks = wheel;
    run("containers: PgDn scrolls the details to the last package, the wheel back; plain: not built, all fits, "
        "PgUp moves the selection",
        (const int[]){ '\t', K_PGDN, SNAP, CLICK(0), SNAP, K_DOWN, SNAP, K_PGUP, END });
    assert(snapped("lines 4-20 of 20") && snapped(columns("zlib-ng", "2.2.2-1", "200.0 KiB")));
    assert(snapped(columns("nss", "3.105-1", "7.0 MiB")) && snapped(columns("xdg-utils", "1.2.1-1", "293.0 KiB")));
    assert(snapped("lines 1-17 of 20"));
    assert(snapped("Details: plain") && snapped("Not built yet: no build has installed anything"));
    snprintf(script_text, sizeof script_text, "%-12s %-8s %8s %7s %22s built never", "plain", "closed", "", "", "");
    assert(snapped(script_text) && sel[CONTAINERS] == 0 && on_screen("Details: edge"));
    unlink(D("conf/plain.conf"));

    run("new: from the edge preset, saved as it is: there is an edge already",
        (const int[]){ '\t', 'n', '\n', '\n', FORM_SAVE, SNAP, 27, END });
    assert(snapped("There is a container edge already") && has("conf/edge.conf", "network=\"1\""));

    unlink(D("calls"));
    run("new: from the edge preset, named edge2, sl as an extra, saved and built",
        (const int[]){ '\t', 'n', '\n', '\n', K_DOWN, '\n', '2', '\n', DOWN(2), '\n', 's', 'l', '\n',
                       SNAP, FORM_BUILD, WAIT, WAIT, END });
    assert(snapped("A new container: edge2") && snapped("extra-x86-64-v2 5.05-6.1"));
    assert(has("calls", "pkg info microsoft-edge-stable-bin sl\n") && has("calls", "app build edge2\n"));
    assert(has("conf/edge2.conf", "package=\"microsoft-edge-stable-bin\"") && has("conf/edge2.conf", "extras=\"sl\""));
    assert(has("conf/edge2.conf", "command=\"/usr/bin/microsoft-edge-stable\"") && has("conf/edge2.conf", "network=\"1\""));
    assert(has("conf/edge2.conf", "\nmicrophone=\"0\"\n") && has("conf/edge2.conf", "\nscreencast=\"0\"\n"));

    /* edge2 built: its command chosen from what its packages run. */
    mkdir(D("state/edge2"), 0755);
    put("state/edge2/built", "date=\"2026-10-20 15:00:00\"\n");
    mkdir(D("state/edge2/upper"), 0755);
    mkdir(D("state/edge2/upper/usr"), 0755);
    mkdir(D("state/edge2/upper/usr/bin"), 0755);
    put("state/edge2/upper/usr/bin/microsoft-edge-stable", "");
    unlink(D("calls"));
    char projects[512], downloads[512];
    snprintf(projects, sizeof projects, "%s", D("home/Projects"));
    snprintf(downloads, sizeof downloads, "%s", D("home/Downloads"));
    picks[0] = projects;
    picks[1] = downloads;
    run("edge2: its command and arguments, no network, all three capture grants, a directory; Downloads refused",
        (const int[]){ '\t', K_DOWN, '\n', DOWN(EDIT_COMMAND), '\n', '\n', K_DOWN, '\n', ' ', '-', 'x', '\n',
                       K_DOWN, '\n', K_DOWN, '\n', K_DOWN, '\n', K_DOWN, '\n', K_DOWN, '\n', K_DOWN, '\n',
                       SNAP, FORM_SAVE, END });
    assert(has("calls", "pkg commands edge2\n"));
    assert(snapped("which every container has already") && snapped("in its build"));
    assert(has("conf/edge2.conf", "command=\"/usr/bin/microsoft-edge-stable\""));
    assert(has("conf/edge2.conf", "arguments=\"--new-window -x\"") && has("conf/edge2.conf", "network=\"0\""));
    assert(has("conf/edge2.conf", "camera=\"1\""));
    assert(has("conf/edge2.conf", "\nmicrophone=\"1\"\n") && has("conf/edge2.conf", "\nscreencast=\"1\"\n"));
    assert(on_screen("allowed         Camera, Microphone, Screen sharing "));
    snprintf(script_text, sizeof script_text, "directories=\"%s\"", projects);
    assert(has("conf/edge2.conf", script_text));

    run("edge2: its directory removed and all three capture grants turned off",
        (const int[]){ '\t', K_DOWN, '\n', DOWN(EDIT_DIRECTORIES_OFFLINE), K_DEL,
                       K_BOL, DOWN(EDIT_CAMERA_OFFLINE), '\n', K_DOWN, '\n', K_DOWN, '\n', FORM_SAVE, END });
    assert(has("conf/edge2.conf", "directories=\"\""));
    assert(has("conf/edge2.conf", "\ncamera=\"0\"\n") && has("conf/edge2.conf", "\nmicrophone=\"0\"\n") &&
           has("conf/edge2.conf", "\nscreencast=\"0\"\n"));
    assert(on_screen("allowed         none "));
    puts("PASS toggling capture writes both values for Microphone and Screen sharing; details show all grants or none");
    /* Built, with nothing in its upper's pacman database. */
    assert(on_screen("Details: edge2") && on_screen("Its build installed nothing: all its packages are the host's"));
    assert(on_screen("0 packages, 0 B"));

    unlink(D("calls"));
    run("edge2 removed with Delete (its home kept); d is not a remove",
        (const int[]){ '\t', K_DOWN, 'd', SNAP, K_DEL, 'y', 'n', WAIT, WAIT, END });
    assert(!snap_has(0, "Remove edge2") && has("calls", "app remove edge2\n"));

    /* Removing a container with its data passes "--data" in a NULL-terminated argv. */
    put("conf/zzrm.conf", "package=\"sl\"\ncommand=\"/usr/bin/sl\"\nnetwork=\"0\"\n");
    unlink(D("calls"));
    run("zzrm removed with Delete and its data",
        (const int[]){ '\t', K_EOL, K_DEL, 'y', 'y', WAIT, WAIT, END });
    assert(has("calls", "app remove zzrm --data\n"));
    unlink(D("conf/zzrm.conf"));

    unlink(D("calls"));
    run("host: its manifest, add foo, remove labwc (Shift+Delete)",
        (const int[]){ '\t', '\t', 'i', 'f', 'o', 'o', '\n', WAIT, WAIT, K_DOWN, KEY(K_DEL, KEYS_SHIFT), 'y', WAIT,
                       WAIT, END });
    assert(has("calls", "pkg install foo\n") && has("calls", "pkg remove labwc\n"));
    assert(on_screen("labwc"));

    /* Several names at once: each its own argument, as locachy-pkg install takes them. */
    unlink(D("calls"));
    run("host: add two packages at once",
        (const int[]){ '\t', '\t', 'i', 'l', 'i', 'b', 'r', 'a', 'w', ' ', ' ', 'c', 'h', 'm', 'l', 'i', 'b', ' ', '\n',
                       WAIT, WAIT, END });
    assert(has("calls", "pkg install libraw chmlib\n") && has("calls", "pkg install: 3 arguments\n"));
    unlink(D("calls"));
    run("host: a name pacman does not take is refused",
        (const int[]){ '\t', '\t', 'i', 'a', ';', 'b', '\n', WAIT, END });
    assert(!has("calls", "pkg install") && on_screen("Package names: letters, digits and @ . _ + -, at most 32."));

    run("host: what differs from the manifest; versions, sizes, and what is installed in all",
        (const int[]){ '\t', '\t', END });
    assert(on_screen("drift    cowsay") && on_screen("3 declared, 366 installed"));
    assert(on_screen("Installed: 1234 packages, 1.2 GiB") && on_screen("7 foreign (AUR, LOCachy)"));
    snprintf(script_text, sizeof script_text, " Containers (%d) ", nconts);
    assert(on_screen("drift 1, missing 1") && on_screen(" Host (3) ") && nconts > 0 && on_screen(script_text));
    assert(on_screen("Declared package") && on_screen("0.9.1-1") && on_screen("2.0 MiB") && on_screen("not installed"));

    unlink(D("calls"));
    struct click applying[] = {
        { "[x] edge", BTN_LEFT, 1, 0 },
        { "[Space: mark]", BTN_LEFT, 1, 0 },
        { "[a: apply the marked]", BTN_LEFT, 1, 0 },
        { NULL, 0, 0, 0 },
        { "Y: yes", BTN_LEFT, 1, 0 },
    };
    clicks = applying;
    run("pointer: a row, the mark and apply buttons, yes by its button (a motion is no answer)",
        (const int[]){ CLICK(0), CLICK(1), CLICK(2), CLICK(3), CLICK(4), WAIT, WAIT, WAIT, END });
    assert(has("calls", "pkg apply host locachy\n"));

    struct click editing[] = {
        { " Containers ", BTN_LEFT, 1, 0 },
        { "edge   ", BTN_LEFT, 2, 0 },
        { "Arguments", BTN_LEFT, 2, 0 },
        { "[ Save ]", BTN_LEFT, 2, 0 },
    };
    clicks = editing;
    run("pointer: a tab, a double click opens the form, another edits a line, Save by its button",
        (const int[]){ CLICK(0), CLICK(1), CLICK(2), '-', 'z', '\n', CLICK(3), END });
    assert(has("conf/edge.conf", "arguments=\"-z\"") && has("conf/edge.conf", "network=\"1\""));

    struct click moving[] = {
        { "[x] host", 0, 0, -2 },
        { "[Tab: page]", BTN_LEFT, 1, 0 },
    };
    clicks = moving;
    run("pointer: the wheel moves the selection; the Tab button", (const int[]){ CLICK(0), CLICK(1), END });
    assert(sel[UPDATES] == 2 && page == CONTAINERS);

    /* Enter on Updates opens the row's details (from the output), Space
     * marks/unmarks, Home/End move the selection, and line editing supports
     * Left/Right/Home/Delete. */
    run("updates: Enter opens the selected one's details, Space unmarks it; End goes to the last, Home to the first",
        (const int[]){ K_BOL, 'l', SNAP, '\n', SNAP, ' ', SNAP, K_EOL, END });
    assert(snap_has(0, "Output: ") && snap_has(1, "Details: host") && snap_has(1, "[x] host"));
    assert(snap_has(2, "[ ] host") && !targets[0].marked && sel[UPDATES] == 4);
    unlink(D("calls"));
    run("host: the prompt edits where the cursor is (Left, Home, Delete)",
        (const int[]){ '\t', '\t', 'i', 'a', 'c', K_LEFT, 'b', K_BOL, K_DEL, '\n', WAIT, WAIT, END });
    assert(has("calls", "pkg install bc\n"));
    unlink(D("calls"));
    run("host: Ctrl+A selects the line, what is typed replaces it; Home goes to the start",
        (const int[]){ '\t', '\t', 'i', 'x', 'y', KEY('a' & 0x1F, KEYS_CTRL), 'z', K_BOL, 'a', '\n', WAIT, WAIT, END });
    assert(has("calls", "pkg install az\n"));
    /* The library's line editor (ui_edit_step, UI_LINE_NO_QUOTE): a quote
     * is not typed; Ctrl+W takes the word before the cursor; Ctrl+A then
     * Ctrl+C copies the line, through packages' copy (the clipboard). */
    unlink(D("calls"));
    run("host: a typed quote is dropped, Ctrl+W takes a word, Ctrl+A and Ctrl+C copy the line",
        (const int[]){ '\t', '\t', 'i', 'f', '"', 'o', 'o', ' ', 'b', 'a', 'r', KEY('w' & 0x1F, KEYS_CTRL),
                       KEY('a' & 0x1F, KEYS_CTRL), KEY('c' & 0x1F, KEYS_CTRL), K_EOL, '\n', WAIT, WAIT, END });
    assert(strcmp(copied[0], "foo ") == 0 && has("calls", "pkg install foo\n"));
    puts("PASS the prompt edits with base's line editor: no quote, Ctrl+W a word, Ctrl+A then Ctrl+C copies");

    unlink(D("calls"));
    run("containers: / searches recipes/repos/AUR, Enter picks firefox, Enter saves and builds it",
        (const int[]){ '\t', '/', 'f', 'i', 'r', 'e', '\n', '\n', '\n', WAIT, WAIT, END });
    assert(has("calls", "pkg search fire\n") && has("calls", "app build firefox\n"));
    snprintf(script_text, sizeof script_text, "catalog %s\n", D("catalog")); /* search reads the app presets' catalog */
    assert(has("calls", script_text));
    assert(has("conf/firefox.conf", "# Mozilla Firefox\n") && has("conf/firefox.conf", "package=\"firefox\""));
    assert(has("conf/firefox.conf", "extras=\"libnotify\""));
    /* Each key the form has written out, its default too (own_tor_port). */
    assert(has("conf/firefox.conf", "\ntor=\"0\"\n") && has("conf/firefox.conf", "\nown_tor=\"0\"\n"));
    assert(has("conf/firefox.conf", "\nown_tor_port=\"9150\"\n"));

    run("resize: the main page lays out the new rows and hit map",
        (const int[]){ RESIZE, SNAP, END });
    assert(strstr(shown[26], "[c: check]") && ui_hit_at(2, 26) == HIT_KEY + 'c');
    assert(on_screen("Installed: 1234 packages"));

    unlink(D("calls"));
    run("resize: a package prompt keeps its text and redraws the page",
        (const int[]){ '\t', '\t', 'i', 'f', RESIZE, 'o', 'o', SNAP, '\n', WAIT, WAIT, END });
    assert(has("calls", "pkg install foo\n") && snapped("Declared package"));

    unlink(D("calls"));
    clicks = applying;
    run("resize: confirmation waits for an answer and stays clickable",
        (const int[]){ 'a', RESIZE, SNAP, CLICK(4), WAIT, WAIT, END });
    assert(has("calls", "pkg apply host locachy edge\n") && snapped("Y: yes"));

    /* u: LOCachy's source and updater alone, shown as a clickable button on
     * the LOCachy source row, its own job, asked first; a Check that fails names it. */
    unlink(D("calls"));
    struct click source_btn[] = {
        { "[u: update source]", BTN_LEFT, 1, 0 },
        { "Y: yes", BTN_LEFT, 1, 0 },
    };
    clicks = source_btn;
    run("updates: u button is shown and asks first, and no answer starts nothing",
        (const int[]){ SNAP, CLICK(0), 'n', WAIT, END });
    assert(snapped("[u: update source]") && !has("calls", "pkg source-update\n") && !has("submitted", "locachy-source"));
    run("updates: clicking [u: update source] then Yes runs LOCachy's source update job",
        (const int[]){ CLICK(0), CLICK(1), WAIT, WAIT, SNAP, END });
    assert(has("submitted", "locachy-source \n") && has("calls", "pkg source-update\n"));
    assert(snapped("update LOCachy source: done; c checks updates."));
    put("plan-fails", "");
    run("a Check that fails names u, the updater's own way",
        (const int[]){ 'c', WAIT, WAIT, SNAP, END });
    assert(snapped("check for updates: failed; u updates LOCachy's source and updater alone."));
    unlink(D("plan-fails"));

    clicks = editing;
    run("resize: a container field redraws and keeps its draft",
        (const int[]){ CLICK(0), CLICK(1), CLICK(2), K_EOL, 'x', RESIZE, 'y', SNAP, '\n', CLICK(3), END });
    assert(has("conf/edge.conf", "arguments=\"-zxy\"") && snapped("Container edge"));

    /* Optional packages from a preset can be toggled on/off while editing a container,
     * including existing containers that inherit optional= from their catalog preset. */
    put("catalog/optdemo.conf", "package=\"sl\"\nextras=\"\"\noptional=\"sl\"\ncommand=\"/usr/bin/sl\"\nnetwork=\"0\"\n");
    put("conf/optdemo.conf", "package=\"sl\"\nextras=\"\"\ncommand=\"/usr/bin/sl\"\nnetwork=\"0\"\n");
    run("edit: optional package inherited from catalog toggles into extras on Enter",
        (const int[]){ '\t', DOWN(3), '\n', DOWN(EDIT_OPTIONAL), SNAP, '\n', SNAP, FORM_SAVE, END });
    assert(snapped("[ ] sl") && snapped("[x] sl"));
    assert(has("conf/optdemo.conf", "extras=\"sl\"") && has("conf/optdemo.conf", "optional=\"sl\""));
    run("edit: toggling an enabled optional package off removes it from extras",
        (const int[]){ '\t', DOWN(3), '\n', DOWN(EDIT_OPTIONAL), '\n', SNAP, FORM_SAVE, END });
    assert(snapped("[ ] sl") && has("conf/optdemo.conf", "extras=\"\""));
    unlink(D("conf/optdemo.conf"));
    unlink(D("catalog/optdemo.conf"));

    char refusal[400], shared[512];
    snprintf(shared, sizeof shared, "%s/Downloads", D("home"));
    assert(directory_refused(shared, refusal, sizeof refusal));
    assert(strstr(refusal, "Downloads is in Downloads, which every container has already."));
    assert(!strstr(refusal, dir)); /* long home paths must not push the reason off screen */

    /* The app presets' part of the plan, a row of its own: its notes first,
     * then what it would do; its details: the commit, each configuration
     * that follows its new preset; a container rebuilt for it. Over the
     * list, a line each: the source installed and where it comes from, the
     * catalog's origin and where it comes from; the lower pane where it is
     * on the other pages. */
    put("source-commit", "89abcdef0123456789abcdef0123456789abcdef\n");
    put("catalog/CATALOG", "format=\"1\"\norigin=\"bootstrap\"\nrepo=\"\"\nbranch=\"\"\ncommit=\"\"\n"
                           "installed=\"2026-10-30 10:00\"\nsystem_commit=\"89abcdef0123456789abcdef0123456789abcdef\"\n");
    put("rc.conf", "update_branch=\"next\"\napps_repo=\"https://example.org/me/apps.git\"\napps_branch=\"stable\"\n");
    put("plan.txt", "checked\t2026-10-30 11:00\n"
                    "apps\trepo\tlocachy-apps\tbootstrap\t0123456 (Add zathura)\n"
                    "apps\tcatalog\tapp presets from branch stable\tbootstrap\t0123456789abcdef0123456789abcdef01234567\n"
                    "apps\tmerge\tedge\tpackage extras\t\n"
                    "apps\tnote\tbootstrap catalog from the system source, not from the apps repository\t\t\n"
                    "edge\tstate\tclosed\t\t\n"
                    "edge\trebuild\tits preset names other packages\tmicrosoft-edge-stable-bin\t"
                    "microsoft-edge-stable-bin libva\n");
    unlink(D("calls"));
    run("app presets: their row and details, the two sources' lines, applied with the rest",
        (const int[]){ SNAP, K_DOWN, K_DOWN, SNAP, '\t', '\t', SNAP, '\t', 'a', 'y', WAIT, WAIT, WAIT, END });
    assert(snapped("LOCachy source: 89abcde installed; updates: https://github.com/niuyuanzhao/locachy.git (next)"));
    assert(snapped("App presets: from the system, not yet from the apps repository; "
                   "updates: https://example.org/me/apps.git (stable)"));
    assert(snapped("[x] apps") && snapped("bootstrap catalog from the system source, not from the apps repository; "
                                          "1 update"));
    int dim_row;
    char apps_row[512];
    row_text(2, apps_row, sizeof apps_row, &dim_row); /* the rest of it, past the screen's edge */
    assert(!strcmp(targets[2].name, "apps") && strstr(apps_row, "; 1 update; 1 configuration follows its new preset") &&
           !dim_row);
    assert(snapped("[x] edge") && snapped("rebuild: its preset names other packages"));
    assert(strstr(snaps[0][3], "LOCachy source: ") && strstr(snaps[0][4], "App presets: ") &&
           strstr(snaps[0][5], "[ ] host")); /* the list under them */
    assert(snapped("Details: apps   l: output") && snapped("locachy-apps") && snapped("bootstrap -> 0123456 (Add zathura)"));
    assert(snapped("app presets from branch stable: bootstrap -> 0123456") && !snapped("01234567"));
    assert(snapped("edge follows its new preset: package extras"));
    /* The pane: under half of what is left, on Updates as on Host. */
    assert(strstr(snaps[0][20], "Details: host") && strstr(snaps[1][20], "Details: apps") &&
           strstr(snaps[2][20], " declared, ") && strstr(snaps[2][3], "Declared package"));
    assert(has("calls", "pkg apply apps edge\n"));

    /* Updates off for both: no row for the app presets; the catalog from
     * their repository, its commit. */
    put("plan.txt", plan_text);
    put("rc.conf", "update_repo=\"off\"\napps_repo=\"off\"\n");
    put("catalog/CATALOG", "format=\"1\"\norigin=\"repository\"\nrepo=\"https://example.org/me/apps.git\"\n"
                           "branch=\"main\"\ncommit=\"fedcba9876543210fedcba9876543210fedcba98\"\n"
                           "installed=\"2026-10-30 10:00\"\n");
    run("updates off: both lines say so, no app presets' row", (const int[]){ END });
    assert(on_screen("LOCachy source: 89abcde installed; updates: off"));
    assert(on_screen("App presets: fedcba9 from the apps repository; updates: off") && !on_screen("fedcba98"));
    assert(!on_screen("] apps") && on_screen("[x] host") && on_screen("[x] edge"));

    /* A long repository: what is installed stays first, the buttons below. */
    snprintf(script_text, sizeof script_text, "apps_repo=\"https://example.org/%0200d.git\"\n", 0);
    put("rc.conf", script_text);
    put("catalog/CATALOG", "format=\"1\"\norigin=\"medium\"\nrepo=\"https://example.org/me/apps.git\"\nbranch=\"main\"\n"
                           "commit=\"fedcba9876543210fedcba9876543210fedcba98\"\ninstalled=\"2026-10-30 10:00\"\n");
    run("a long app presets repository: installed first, nothing pushed off", (const int[]){ END });
    assert(on_screen("App presets: fedcba9 from the installation medium; updates: https://example.org/0000"));
    assert(on_screen("[ ] apps") && on_screen("[c: check]") && on_screen("[Ctrl+Q: quit]") && !on_screen("(null)"));
    /* A source update that stopped (its builds waiting for keys): the one
     * applied stays the installed one, the other is said to be unfinished. */
    put("rc.conf", "update_repo=\"off\"\napps_repo=\"off\"\n");
    put("source-pending", "0123456789abcdef0123456789abcdef01234567\n");
    run("a source in place whose update has not finished", (const int[]){ END });
    assert(on_screen("LOCachy source: 89abcde installed, 0123456 not finished; updates: off"));
    unlink(D("source-commit"));
    run("a pending source with no commit recorded before it", (const int[]){ END });
    assert(on_screen("LOCachy source: its commit is not recorded, 0123456 not finished; updates: off"));
    unlink(D("source-pending"));
    unlink(D("rc.conf"));
    unlink(D("catalog/CATALOG"));
    unlink(D("source-commit"));

    /* System and downloadable host-access recipes share the store flow.
     * Selecting one is not yet permission to save it or install packages. */
    put("presets/foot.conf", "# foot: a host program\npackage=\"foot\"\ncommand=\"/usr/bin/foot\"\nhost=\"1\"\n");
    put("catalog/foot.conf", "package=\"foot-app\"\ncommand=\"/usr/bin/foot\"\n");
    snprintf(script_text, sizeof script_text,
             "# ChatGPT recipe\npackage=\"chatgpt-desktop\"\ncommand=\"/usr/bin/chatgpt\"\nhost=\"1\"\n"
             "network=\"1\"\ncamera=\"1\"\ndirectories=\"%s\"\n"
             "desktop=\"chatgpt.desktop\"\nx11=\"0\"\n", projects);
    put("catalog/chatgpt.conf", script_text);
    struct click access[] = {
        { "foot       ", BTN_LEFT, 2, 0 },
        { "chatgpt       ", BTN_LEFT, 2, 0 },
        { "[ Save ]", BTN_LEFT, 2, 0 },
        { "[ Save and install ]", BTN_LEFT, 2, 0 },
        { "Access", BTN_LEFT, 2, 0 },
        { "Preset", BTN_LEFT, 2, 0 },
        { "(blank)", BTN_LEFT, 2, 0 },
        { "Arguments", BTN_LEFT, 2, 0 },
        { "sandbox   ", BTN_LEFT, 2, 0 },
        { "chatgpt   ", BTN_LEFT, 2, 0 },
    };
    clicks = access;
    unlink(D("calls"));
    run("new: all recipes offered, system name wins; refusing real system access saves and installs nothing",
        (const int[]){ '\t', 'n', '\n', SNAP, CLICK(0), SNAP, CLICK(3), SNAP, 'n', SNAP, 27, END });
    snprintf(script_text, sizeof script_text, "%-16s %s", "foot", "foot");
    assert(strstr(snaps[0][3], script_text) && strstr(snaps[0][4], "chatgpt") && strstr(snaps[0][5], "edge"));
    assert(strstr(snaps[0][6], "firefox") && strstr(snaps[0][7], "(blank)") && !snapped("foot-app"));
    assert(snapped("Access") && snapped("real system and full home") && snapped("Save and install"));
    assert(!snap_has(1, "Camera") && !snap_has(1, "Microphone") && !snap_has(1, "Screen sharing") &&
           !snap_has(1, "Directories"));
    assert(snapped("Packages will be installed on the real system.") && snapped("system files as you."));
    assert(snapped("sudo still requires authentication.") && snapped("whole process tree."));
    assert(snapped("nothing saved or installed") && !has("conf/foot.conf", "host="));
    assert(!has("calls", "app build foot"));

    run("new: system host recipe explicitly granted and saved",
        (const int[]){ '\t', 'n', '\n', CLICK(0), CLICK(2), 'y', END });
    assert(has("conf/foot.conf", "# foot: a host program\n") && has("conf/foot.conf", "host=\"1\""));
    assert(has("conf/foot.conf", "package=\"foot\"") && !has("conf/foot.conf", "foot-app"));

    run("new: switching a host recipe to blank drops its access request",
        (const int[]){ '\t', 'n', '\n', CLICK(1), CLICK(5), CLICK(6), SNAP, 27, END });
    assert(snap_has(0, "isolated filesystem") && !snap_has(0, "real system and full home"));
    assert(snapped("Camera") && snapped("Directories"));
    assert(snap_has(0, "Microphone    no ") && snap_has(0, "Screen sharing no "));
    puts("PASS a new blank app starts with microphone off; host apps omit both capture settings");

    put("search.txt", "chatgpt\trecipe\tchatgpt-desktop\t\t/usr/bin/chatgpt\t\t1\tChatGPT recipe\n");
    unlink(D("calls"));
    run("store search (Ctrl+F): downloaded full recipe, permissions shown; cancel saves and installs nothing",
        (const int[]){ '\t', KEY('f' & 0x1F, KEYS_CTRL), 'c', '\n', '\n', SNAP, '\n', SNAP, 27, 27, END });
    assert(snapped("real system and full home") && snapped("Allow chatgpt to access your real system?"));
    assert(!has("conf/chatgpt.conf", "host=") && !has("calls", "app build chatgpt"));
    run("narrow store form: install remains visible; disclosure wraps; Enter refuses by default",
        (const int[]){ NARROW, '\t', '/', 'c', '\n', '\n', SNAP, '\n', SNAP, '\n', SNAP, 27, END });
    assert(snap_has(0, "Save and install") && snap_has(0, "real system and full home"));
    assert(snap_has(1, "system files as you.") && snap_has(1, "authentication."));
    assert(snap_has(1, "whole process") && snap_has(1, "tree.") && snap_has(1, "N: no"));
    assert(snap_has(2, "access not granted") && !has("conf/chatgpt.conf", "host="));
    run("store search: grant real system access, save the full recipe and install",
        (const int[]){ '\t', '/', 'c', '\n', '\n', '\n', 'y', WAIT, WAIT, END });
    assert(has("calls", "app build chatgpt\n") && has("conf/chatgpt.conf", "host=\"1\""));
    assert(has("conf/chatgpt.conf", "camera=\"1\"") && has("conf/chatgpt.conf", projects));
    assert(has("conf/chatgpt.conf", "desktop=\"chatgpt.desktop\"") && has("conf/chatgpt.conf", "x11=\"0\""));

    snprintf(script_text, sizeof script_text,
             "#!/bin/sh\necho \"app $*\" >>%s/calls\n"
             "[ \"$1\" != build ] || { echo 'install failed: offline' >&2; exit 23; }\necho done\n", dir);
    put("app", script_text);
    unlink(D("calls"));
    run("failed host install: show failure, keep its configuration for retry",
        (const int[]){ '\t', 'b', WAIT, WAIT, SNAP, END });
    assert(snapped("install chatgpt on the host (failed)") && snapped("install failed: offline"));
    assert(has("conf/chatgpt.conf", "host=\"1\"") && !has("state/chatgpt/built", "date="));
    snprintf(script_text, sizeof script_text, "#!/bin/sh\necho \"app $*\" >>%s/calls\necho done\n", dir);
    put("app", script_text);
    run("retry host install from the saved recipe",
        (const int[]){ '\t', 'b', WAIT, WAIT, SNAP, END });
    assert(has("calls", "app build chatgpt\n") && snapped("install chatgpt on the host (done)"));

    run("installed host-access app stays listed with truthful details",
        (const int[]){ '\t', SNAP, END });
    assert(snapped("chatgpt") && snapped("packages on the host") && snapped("real system and full home"));
    assert(snapped("devices") && snapped("by your permissions") && !snapped("Its build installed nothing"));
    run("existing real system access: an ordinary edit saves without another grant",
        (const int[]){ '\t', CLICK(9), CLICK(7), '-', 'x', '\n', CLICK(2), END });
    assert(has("conf/chatgpt.conf", "arguments=\"-x\"") && has("conf/chatgpt.conf", "host=\"1\""));
    unlink(D("calls"));
    run("host-access app has no overlay rollback; removing it keeps host packages and user files",
        (const int[]){ '\t', 'r', SNAP, K_DEL, SNAP, 'y', WAIT, WAIT, END });
    assert(snapped("there is no private build to roll back") && !has("calls", "app rollback"));
    assert(snapped("Host packages and your files will be kept") && has("calls", "app remove chatgpt\n"));
    assert(!has("calls", "--data"));

    put("conf/sandbox.conf", "package=\"sl\"\ncommand=\"/usr/bin/sl\"\nhost=\"0\"\n");
    unlink(D("calls"));
    run("existing isolated app: switching Access does not grant it until saving is confirmed",
        (const int[]){ '\t', CLICK(8), CLICK(4), SNAP, CLICK(3), 'n', SNAP, 27, END });
    assert(snapped("real system and full home") && snapped("nothing saved or installed"));
    assert(has("conf/sandbox.conf", "host=\"0\"") && !has("calls", "app build sandbox"));
    run("existing isolated app: explicitly grant the Access change and install",
        (const int[]){ '\t', CLICK(8), CLICK(4), CLICK(3), 'y', WAIT, WAIT, END });
    assert(has("conf/sandbox.conf", "host=\"1\"") && has("calls", "app build sandbox\n"));
    run("existing host access: return to isolated mode without a grant prompt",
        (const int[]){ '\t', CLICK(8), CLICK(4), SNAP, CLICK(2), END });
    assert(has("conf/sandbox.conf", "host=\"0\"") && snapped("isolated filesystem"));
    assert(snapped("Camera") && snapped("Directories"));
    unlink(D("conf/sandbox.conf"));
    unlink(D("conf/chatgpt.conf"));
    unlink(D("conf/foot.conf"));
    unlink(D("presets/foot.conf"));
    unlink(D("catalog/foot.conf"));
    unlink(D("catalog/chatgpt.conf"));

    /* Its own Tor (own_tor="1", only with tor="1") is a grant, as real system
     * access is: a recipe asking for it shows so on the Tor row, and Save asks
     * on a screen of its own; refused, nothing is saved or built. The grant
     * is the configuration's key (base/own-tor.c reads it), never a name. */
    put("catalog/onion.conf", "# Onion browser recipe\npackage=\"onion-browser\"\ncommand=\"/usr/bin/onion\"\n"
                              "network=\"1\"\ntor=\"1\"\nown_tor=\"1\"\nown_tor_port=\"9151\"\n");
    put("search.txt", "onion\trecipe\tonion-browser\t\t/usr/bin/onion\t\t1\tOnion browser recipe\n");
    assert(own_tor_port("") == OWN_TOR_DEFAULT_PORT && own_tor_port("9151") == 9151 && own_tor_port("65535") == 65535);
    assert(!own_tor_port("9050") && !own_tor_port("09150") && !own_tor_port("0") && !own_tor_port("65536"));
    assert(!own_tor_port("9x") && !own_tor_port("1234567"));
    puts("PASS own_tor_port: empty is 9150; 1-65535 without a leading zero; never 9050");
    unlink(D("calls"));
    run("store recipe asking for its own Tor: the Tor row shows it; refusing the grant saves and builds nothing",
        (const int[]){ '\t', '/', 'o', 'n', '\n', '\n', SNAP, '\n', SNAP, 'n', SNAP, 27, END });
    assert(snap_has(0, "full-system Tor, or its own Tor") &&
           snap_has(0, "Enter: switch; full-system Tor off: its own Tor, without the host Tor firewall"));
    assert(snap_has(0, "Tor port") && snap_has(0, "9151") && snap_has(0, "its own Tor's SOCKS port: 1-65535, not 9050"));
    assert(snap_has(1, "Allow onion to run its own Tor?") && snap_has(1, "runs without the host Tor firewall"));
    assert(snap_has(1, "never full-system Tor's 9050.") && snap_has(1, "Y: allow and save"));
    assert(snap_has(2, "onion: its own Tor not granted; nothing saved or installed."));
    struct stat onion_conf;
    assert(stat(D("conf/onion.conf"), &onion_conf) != 0 && !has("calls", "app build onion"));
    puts("PASS a recipe's own_tor=\"1\" is shown and needs a person's grant; refused, nothing saved or built");

    run("store recipe asking for its own Tor: granted, saved with the recipe's keys, built",
        (const int[]){ '\t', '/', 'o', 'n', '\n', '\n', '\n', 'y', WAIT, WAIT, END });
    assert(has("conf/onion.conf", "# Onion browser recipe\n") && has("conf/onion.conf", "\ntor=\"1\"\n"));
    assert(has("conf/onion.conf", "\nown_tor=\"1\"\n") && has("conf/onion.conf", "\nown_tor_port=\"9151\"\n"));
    assert(has("calls", "app build onion\n") && own_tor_supported(D("conf/onion.conf")));
    puts("PASS granted, the configuration has own_tor=\"1\" as base/own-tor.c accepts it, and it is built");

    struct click onion_edit[] = {
        { "onion   ", BTN_LEFT, 2, 0 },
        { "Arguments", BTN_LEFT, 2, 0 },
        { "[ Save ]", BTN_LEFT, 2, 0 },
    };
    clicks = onion_edit;
    run("its own Tor granted already: an ordinary edit saves without asking again",
        (const int[]){ '\t', CLICK(0), CLICK(1), '-', 'p', '\n', CLICK(2), SNAP, END });
    assert(has("conf/onion.conf", "arguments=\"-p\"") && has("conf/onion.conf", "\nown_tor=\"1\"\n"));
    assert(!snapped("Allow onion"));
    /* Its own Tor's port (own_tor_port, base's own_tor_port): a row of its
     * own while its own Tor is granted; 9050 refused, another saved. */
    run("the Tor port row: 9050 refused, 9152 saved",
        (const int[]){ '\t', CLICK(0), DOWN(EDIT_TOR_PORT), '\n',
                       KEY('a' & 0x1F, KEYS_CTRL), '9', '0', '5', '0', '\n', SNAP, '\n', KEY('a' & 0x1F, KEYS_CTRL),
                       '9', '1', '5', '2', '\n', SNAP, FORM_SAVE, END });
    assert(snap_has(0, "9050 is not a port for its own Tor: 1-65535, never full-system Tor's 9050."));
    assert(snap_has(1, "9152") && !snapped("Allow onion") && has("conf/onion.conf", "\nown_tor_port=\"9152\"\n"));
    assert(own_tor_supported(D("conf/onion.conf")));
    puts("PASS the Tor port row edits own_tor_port through base's own_tor_port check: 9050 refused, 9152 saved");
    /* The Tor row: no, full-system Tor only, its own Tor too (never own_tor
     * without tor). Taking a grant back or Tor alone asks nothing; its own
     * Tor again asks, and refused keeps what was saved. */
    run("the Tor row: its own Tor taken back saves without asking",
        (const int[]){ '\t', CLICK(0), DOWN(EDIT_TOR), '\n', SNAP, FORM_SAVE, END });
    assert(snap_has(0, "Enter: switch; with Tor, it reaches the network only through Tor") && !snapped("Allow onion"));
    assert(has("conf/onion.conf", "\ntor=\"0\"\n") && has("conf/onion.conf", "\nown_tor=\"0\"\n"));
    assert(!own_tor_supported(D("conf/onion.conf")));
    run("the Tor row: its own Tor asked for again, refused: what was saved stays",
        (const int[]){ '\t', CLICK(0), DOWN(EDIT_TOR), '\n', '\n', SNAP, FORM_SAVE, SNAP, 'n', 27, END });
    assert(snap_has(0, "full-system Tor, or its own Tor") && snap_has(1, "Allow onion to run its own Tor?"));
    assert(has("conf/onion.conf", "\ntor=\"0\"\n") && has("conf/onion.conf", "\nown_tor=\"0\"\n"));
    run("the Tor row: full-system Tor only saves without asking",
        (const int[]){ '\t', CLICK(0), DOWN(EDIT_TOR), '\n', SNAP, FORM_SAVE, END });
    assert(snap_has(0, "Enter: switch; it does not start while full-system Tor is off") && !snapped("Allow onion"));
    assert(has("conf/onion.conf", "\ntor=\"1\"\n") && has("conf/onion.conf", "\nown_tor=\"0\"\n"));
    run("the Tor row is offered only with the network",
        (const int[]){ '\t', CLICK(0), DOWN(EDIT_NETWORK), SNAP, '\n', SNAP, 27, END });
    assert(snap_has(0, "full-system Tor only") && !snap_has(1, "full-system Tor only") && snap_has(1, "Camera"));
    puts("PASS the Tor row offers no / full-system Tor / its own Tor, only with the network; only its own Tor asks");
    unlink(D("conf/onion.conf"));
    unlink(D("catalog/onion.conf"));

    /* A Save over a change another writer made since the form was opened is
     * refused and that change kept; a Save while locachy-app holds the
     * container's control.lock is told so; and an unchanged one is saved. */
    static const char racer[] = "package=\"sl\"\ncommand=\"/usr/bin/sl\"\nnetwork=\"0\"\n";
    put("conf/racer.conf", racer);
    mkdir(D("run"), 0700);
    mkdir(D("run/racer"), 0700);
    script = (const int[]){ TOUCH, FORM_SAVE, 27, END };
    step = quit_asked = 0;
    edit_container_with("racer", NULL);
    assert(pkg_notice.role == THEME_ERROR && strstr(pkg_notice.text, "changed since this form was opened") &&
           has("conf/racer.conf", "command=\"/usr/bin/other\"") && !has("conf/racer.conf", "/usr/bin/sl\"\n"));
    puts("PASS a Save over a change made since the form was opened: refused, the other writer's bytes kept");

    put("conf/racer.conf", racer);
    int busy = open(D("run/racer/control.lock"), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    assert(busy >= 0 && flock(busy, LOCK_EX) == 0);
    script = (const int[]){ FORM_SAVE, 27, END };
    step = quit_asked = 0;
    edit_container_with("racer", NULL);
    assert(pkg_notice.role == THEME_ERROR && strstr(pkg_notice.text, "is being started or built") && has("conf/racer.conf", racer));
    assert(flock(busy, LOCK_UN) == 0 && close(busy) == 0);
    puts("PASS a Save while the container's control.lock is held: told so, nothing written");

    script = (const int[]){ FORM_SAVE, END };
    step = quit_asked = 0;
    edit_container_with("racer", NULL);
    assert(pkg_notice.role != THEME_ERROR && strstr(pkg_notice.text, "racer saved") && has("conf/racer.conf", "package=\"sl\""));
    puts("PASS an unchanged configuration saved over its snapshot");
    unlink(D("conf/racer.conf"));

    puts("ALL PASSED");
    return 0;
}
