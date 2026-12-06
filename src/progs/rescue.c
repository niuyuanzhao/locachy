/*
 * Rescue full-screen interface for locachy-rescue (tools/RESCUE.md).
 * Runs on base/ui-app.h (main layout, focus cycling, extra_fds async helper
 * polling, bottom ui_pane with textsel_put) and base/ui-form.h (ui_pick_run,
 * ui_ask_buttons_run, ui_prompt_line).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <json-c/json.h>
#include <linux/input-event-codes.h>
#include <linux/kd.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "base.h"
#include "clipboard.h"
#include "file-io.h"
#include "internal.h"
#include "json-helpers.h"
#include "textsel.h"
#include "ui-app.h"

#ifndef RESCUE_HELPER
#define RESCUE_HELPER "/usr/local/bin/locachy-rescue"
#endif
#ifndef RESCUE_TERM
#define RESCUE_TERM "/usr/local/bin/term"
#endif
#ifndef RESCUE_RUN_DIR
#define RESCUE_RUN_DIR "/run/locachy-rescue"
#endif
#ifndef RESCUE_SYSTEMCTL
#define RESCUE_SYSTEMCTL "/usr/bin/systemctl"
#endif
#ifndef RESCUE_KEYTABLE
#define RESCUE_KEYTABLE "/usr/local/lib/locachy/keytable"
#endif
#ifndef RESCUE_KEYMAP
#define RESCUE_KEYMAP RESCUE_RUN_DIR "/keymap.table"
#endif
#ifndef RESCUE_KEYMAP_TMP
#define RESCUE_KEYMAP_TMP RESCUE_RUN_DIR "/keymap.table.tmp"
#endif
#ifndef RESCUE_KBD_KEYMAPS
#define RESCUE_KBD_KEYMAPS "/usr/share/kbd/keymaps"
#endif
#ifndef RESCUE_TIMEOUT_MS
#define RESCUE_TIMEOUT_MS 300000
#endif
#ifndef RESCUE_KILL_MS
#define RESCUE_KILL_MS 2000
#endif

#define REPLY_MAX       (1024 * 1024)
#define ITEMS_MAX       128
#define KEYMAPS_MAX     512
#define KEYMAP_NAME_MAX 48
#define SECRET_MAX      4096
#define LOG_MAX         512
#define LINE_MAXIMUM    1024
#define FG              theme_rgb(THEME_FG, 0xD0D0D0)
#define BG              theme_rgb(THEME_BG, 0x101820)
#define ACCENT          theme_rgb(THEME_ACCENT, 0x80C0FF)
#define ACCENT_TEXT     theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF)
#define ON_ACCENT       theme_rgb(THEME_ON_ACCENT, 0x101820)
#define DIM             theme_rgb(THEME_DIM, 0x808890)
#define ERROR           theme_rgb(THEME_ERROR, 0xFF9090)
#define PANE            theme_rgb(THEME_OUTPUT, 0x05080C)
#define BAR             theme_rgb(THEME_PANEL, 0x304860)
#define HIT_STATUS      (UI_APP_HIT_USER + 1)
#define HIT_CLOSED      (UI_APP_HIT_USER + 10)

enum { A_SCAN, A_STATUS, A_UNLOCK, A_REPAIR, A_CLOSE, A_START_LINK, A_STOP_LINK, A_TERMINAL, A_KEYMAP, A_EXIT, NACTIONS };
static const char *const actions[NACTIONS] = {
    N_("Rescan disks and interfaces"), N_("Inspect status (read-only)"), N_("Unlock target read-only"),
    N_("Enable repair (read/write)"), N_("Close target"), N_("Start debug link"), N_("Stop debug link"),
    N_("Target terminal"), N_("Keyboard layout"), N_("Exit Rescue"),
};
struct device { char path[256], label[256], uuid[128], model[256]; long long size; };
struct interface { char name[128], address[128]; int carrier; };
struct snapshot {
    char state[24], device[256], uuid[128], mount[512], swap[256], esp[256], esp_reason[512];
    int repair_blocked;
    struct device devices[ITEMS_MAX];
    struct interface interfaces[ITEMS_MAX];
    int ndevices, ninterfaces, active, port;
    char interface[128], address[256], fingerprint[256], link_state[128];
};
static struct snapshot state;
static int known, exiting, done, notice_error, own_keyboard, boot_session, session_closed, closed_selected, signal_exit;
static char pending[256], secret[SECRET_MAX + 1], first_secret[SECRET_MAX + 1];
static char notice[1024], ssh[768], keyboard[128], next_keyboard[128], output_hdr[128];
static char keymap_names[KEYMAPS_MAX][KEYMAP_NAME_MAX], status_lines[128][LINE_MAXIMUM];
static struct ui_log output_log;
static int nkeymap_names, keymaps_loaded, nstatus, status_scroll;
static int console_fd = -1, console_kb = K_UNICODE, lock_fd = -1, handed_screen;
static volatile sig_atomic_t interrupted;
enum helper_kind { HELPER_JSON, HELPER_POWER, HELPER_KEYMAP, HELPER_TERMINAL };
struct child {
    pid_t pid;
    enum helper_kind kind;
    int in, out, err, reaped, status, stopping, failed;
    int64_t deadline, stop_at, drain_at;
    char command[32], input[SECRET_MAX + 1];
    size_t input_len, sent, len;
    char *reply;
};
static struct child child = { .in = -1, .out = -1, .err = -1 };
static struct pollfd child_fds[2];
static struct ui_pane output_pane = { .hit = -1, .put = textsel_put };
static struct ui_app rescue_app;

static const struct ui_help_line rescue_keys[] = {
    { "Tab, Shift+Tab", N_("Next or previous pane: actions, output") },
    { "Up, Down, Home, End", N_("Choose an action; scroll the output") },
    { "PgUp, PgDn", N_("Scroll the output") },
    { "Enter, Space", N_("Run the chosen action; choose in a list") },
    { "Ctrl+C", N_("Copy the text selected with the pointer") },
    { "a, f", N_("Copy the SSH command or the fingerprint") },
    { "Esc", N_("Cancel a question or a list; nothing at the top") },
    { "F2", N_("Show or hide what is typed (a passphrase)") },
    { "Ctrl+Q", N_("Exit Rescue, with its cleanup") },
    { "Ctrl+A, Home, End", N_("In a line you type: select all, the start, the end") },
    { "y, n", N_("A question: y yes; n, Esc or Enter no") },
    { NULL, NULL },
};

__attribute__((format(printf, 2, 3)))
static void tell(int error, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); vsnprintf(notice, sizeof notice, fmt, ap); va_end(ap);
    notice_error = error;
}
static void wipe_secrets(void) { explicit_bzero(secret, sizeof secret); explicit_bzero(first_secret, sizeof first_secret); }
static void close_fd(int *fd) { if (*fd >= 0) close(*fd); *fd = -1; }
static int windowed(void) { const char *b = getenv("LOCACHY_BACKEND"); return b && !strcmp(b, "wayland"); }
static void on_signal(int sig) { interrupted = sig; }
static void console_take(void)
{
    int mode;
    if (ioctl(STDIN_FILENO, KDGETMODE, &mode) < 0) return;
    console_fd = STDIN_FILENO;
    if (ioctl(console_fd, KDGKBMODE, &console_kb) < 0 || console_kb == K_OFF) console_kb = K_UNICODE;
    ioctl(console_fd, KDSETMODE, KD_GRAPHICS);
    ioctl(console_fd, KDSKBMODE, K_OFF);
}
static void restore(void)
{
    wipe_secrets();
    explicit_bzero(child.input, sizeof child.input);
    if (console_fd >= 0) { ioctl(console_fd, KDSKBMODE, console_kb); ioctl(console_fd, KDSETMODE, KD_TEXT); tcflush(console_fd, TCIFLUSH); }
    close_fd(&lock_fd);
}
/* Never unlink a held lock: another process could otherwise lock a new inode. */
static int session_lock(void)
{
    struct stat st;
    if (mkdir(RESCUE_RUN_DIR, 0700) < 0 && errno != EEXIST) return -1;
    int dir = open(RESCUE_RUN_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0) return -1;
    if (fstat(dir, &st) < 0 || st.st_uid != geteuid() || (st.st_mode & 0777) != 0700) { close(dir); return -1; }
    int fd = openat(dir, "ui.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    close(dir);
    if (fd < 0) return -1;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_uid != geteuid() ||
        (st.st_mode & 0777) != 0600 || flock(fd, LOCK_EX | LOCK_NB) < 0) { close(fd); return -1; }
    lock_fd = fd;
    return 0;
}
static void take_pointer(void)
{
    if (windowed()) return;
    char paths[32][POINTER_PATH];
    size_t n = 0;
    pointer_open();
    int *fds = pointer_lend(&n, paths, 32);
    for (size_t i = 0; i < n; i++) pointer_take(fds[i], paths[i]);
    free(fds);
}
/* A whole message: its last line is logged even without a newline. */
static void log_text(const char *text)
{
    ui_log_feed(&output_log, text, strlen(text));
    if (output_log.used) ui_log_feed(&output_log, "\n", 1);
    output_pane.top = (int)output_log.count;
}
static int string_field(struct json_object *obj, const char *name, char *out, size_t size)
{
    struct json_object *v = jobj_get(obj, name);
    if (!v || !json_object_is_type(v, json_type_string)) return 0;
    const char *s = json_object_get_string(v);
    size_t len = (size_t)json_object_get_string_len(v);
    if (len >= size || strlen(s) != len) return 0;
    for (size_t i = 0; i < len; i++) if ((unsigned char)s[i] < 32 || s[i] == 127) return 0;
    memcpy(out, s, len + 1);
    return 1;
}
/* Commit snapshot atomically; malformed replies never authorize repair. */
static int read_snapshot(struct json_object *reply)
{
    static struct snapshot next;
    memset(&next, 0, sizeof next);
    struct json_object *t = jobj_obj(reply, "target"), *l = jobj_obj(reply, "link");
    struct json_object *d = jobj_arr(reply, "devices"), *a = jobj_arr(reply, "interfaces");
    if (!t || !l || !d || !a || !string_field(t, "state", next.state, sizeof next.state)) return 0;
    if (strcmp(next.state, "closed") && strcmp(next.state, "readonly") && strcmp(next.state, "readwrite")) return 0;
#define STR(obj, key, dest) string_field(obj, key, dest, sizeof dest)
    struct json_object *act = jobj_get(l, "active"), *prt = jobj_get(l, "port"), *opt;
    if (!STR(t, "device", next.device) || !STR(t, "uuid", next.uuid) || !STR(t, "mount", next.mount) ||
        !STR(t, "swap", next.swap) || !STR(t, "esp", next.esp) || !STR(l, "interface", next.interface) ||
        !STR(l, "address", next.address) || !STR(l, "fingerprint", next.fingerprint) ||
        !STR(l, "state", next.link_state) || !act || !json_object_is_type(act, json_type_boolean) ||
        !prt || !json_object_is_type(prt, json_type_int)) return 0;
    if (jobj_get(t, "esp_reason") && !STR(t, "esp_reason", next.esp_reason)) return 0;
    if ((opt = jobj_get(t, "repair_blocked")) != NULL) {
        if (!json_object_is_type(opt, json_type_boolean)) return 0;
        next.repair_blocked = json_object_get_boolean(opt);
    }
    next.active = json_object_get_boolean(act);
    long long port = json_object_get_int64(prt);
    if (port < 0 || port > 65535 || (next.active && (!port || !next.address[0] || !next.fingerprint[0]))) return 0;
    next.port = (int)port;
    size_t nd = json_object_array_length(d), ni = json_object_array_length(a);
    if (nd > ITEMS_MAX || ni > ITEMS_MAX) return 0;
    next.ndevices = (int)nd; next.ninterfaces = (int)ni;
    for (int i = 0; i < next.ndevices; i++) {
        struct device *v = &next.devices[i];
        struct json_object *o = json_object_array_get_idx(d, (size_t)i), *sz = jobj_get(o, "size");
        if (!STR(o, "path", v->path) || !STR(o, "label", v->label) || !STR(o, "uuid", v->uuid) ||
            !STR(o, "model", v->model) || !sz || !json_object_is_type(sz, json_type_int) || strncmp(v->path, "/dev/", 5)) return 0;
        if ((v->size = json_object_get_int64(sz)) < 0) return 0;
    }
    for (int i = 0; i < next.ninterfaces; i++) {
        struct interface *v = &next.interfaces[i];
        struct json_object *o = json_object_array_get_idx(a, (size_t)i), *car = jobj_get(o, "carrier");
        if (!STR(o, "name", v->name) || !STR(o, "address", v->address) ||
            !car || !json_object_is_type(car, json_type_boolean) || !v->name[0]) return 0;
        v->carrier = json_object_get_boolean(car);
    }
#undef STR
    state = next;
    return 1;
}
static int parse_reply(const char *data, size_t len, int code)
{
    while (len > 0 && isspace((unsigned char)data[len - 1])) len--;
    struct json_object *reply = jobj_parse_strict(data, len, 32, 1);
    if (!reply) return 0;
    struct json_object *ok = jobj_get(reply, "ok"), *out = jobj_get(reply, "output"), *err = jobj_get(reply, "error");
    if (out && json_object_is_type(out, json_type_string)) log_text(json_object_get_string(out));
    if (err && json_object_is_type(err, json_type_string) && json_object_get_string_len(err)) log_text(json_object_get_string(err));
    known = read_snapshot(reply);
    int success = ok && json_object_is_type(ok, json_type_boolean) && out && json_object_is_type(out, json_type_string) &&
                  err && json_object_is_type(err, json_type_string) && known && json_object_get_boolean(ok) && code == 0;
    if (success) tell(0, _("%s completed."), child.command);
    else if (err && json_object_is_type(err, json_type_string) && json_object_get_string_len(err)) tell(1, "%s", json_object_get_string(err));
    else tell(1, _("%s failed; state may be unknown. Inspect the output before continuing."), child.command);
    json_object_put(reply);
    return success;
}
static void stop_child(const char *reason)
{
    if (!child.pid || child.stopping) return;
    log_text(reason); tell(1, "%s", reason);
    child.failed = child.stopping = 1;
    child.stop_at = base_monotonic_ms() + RESCUE_KILL_MS;
    kill(-child.pid, SIGTERM);
    close_fd(&child.in);
    explicit_bzero(child.input, sizeof child.input);
}
static int start_helper(const char *command, const char *argument, const char *password)
{
    if (child.pid) return 0;
    enum helper_kind kind = !strcmp(command, "reboot") || !strcmp(command, "poweroff") ? HELPER_POWER :
                            !strcmp(command, "keytable") ? HELPER_KEYMAP : HELPER_JSON;
    int in[2] = { -1, -1 }, out[2] = { -1, -1 }, err[2] = { -1, -1 };
    char *reply = malloc(REPLY_MAX + 1);
    if (!reply || pipe2(in, O_CLOEXEC) < 0 || pipe2(out, O_CLOEXEC) < 0 || pipe2(err, O_CLOEXEC) < 0 ||
        fcntl(in[1], F_SETFL, O_NONBLOCK) < 0 || fcntl(out[0], F_SETFL, O_NONBLOCK) < 0 || fcntl(err[0], F_SETFL, O_NONBLOCK) < 0) goto fail;
    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0); signal(SIGPIPE, SIG_DFL);
        if (dup2(in[0], STDIN_FILENO) < 0 || dup2(out[1], STDOUT_FILENO) < 0 || dup2(err[1], STDERR_FILENO) < 0) _exit(126);
        close(in[0]); close(in[1]); close(out[0]); close(out[1]); close(err[0]); close(err[1]);
        if (kind == HELPER_POWER) {
            char *const argv[] = { RESCUE_SYSTEMCTL, (char *)command, NULL };
            execv(RESCUE_SYSTEMCTL, argv);
        } else if (kind == HELPER_KEYMAP) {
            umask(0077);
            char *const argv[] = { RESCUE_KEYTABLE, (char *)argument, RESCUE_KEYMAP, NULL };
            execv(RESCUE_KEYTABLE, argv);
        } else {
            char *const argv[] = { RESCUE_HELPER, (char *)command, (char *)argument, NULL };
            execv(RESCUE_HELPER, argv);
        }
        _exit(127);
    }
    if (pid < 0) goto fail;
    setpgid(pid, pid);
    close(in[0]); close(out[1]); close(err[1]);
    child = (struct child){ .pid = pid, .kind = kind, .in = in[1], .out = out[0], .err = err[0], .reply = reply,
                            .deadline = base_monotonic_ms() + RESCUE_TIMEOUT_MS };
    snprintf(child.command, sizeof child.command, "%s", command);
    child.input_len = password ? strlen(password) : 0;
    if (child.input_len) memcpy(child.input, password, child.input_len); else close_fd(&child.in);
    reply[0] = '\0';
    char line[384];
    snprintf(line, sizeof line, "> %s%s%s", command, argument ? " " : "", argument ? argument : "");
    log_text(line);
    tell(0, _("Running: %s (close requests stop it, then clean up)."), command);
    return 1;
fail:
    free(reply);
    for (int i = 0; i < 2; i++) { close_fd(&in[i]); close_fd(&out[i]); close_fd(&err[i]); }
    tell(1, _("Cannot start rescue helper: %s"), strerror(errno));
    return 0;
}
static void read_pipe(int *fd, int json)
{
    if (*fd < 0) return;
    struct pollfd p = { .fd = *fd, .events = POLLIN };
    if (poll(&p, 1, 0) <= 0) return;
    char buf[8192];
    for (int reads = 0; reads < 8; reads++) {
        ssize_t n = read(*fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n <= 0) { if (n < 0) child.failed = 1; close_fd(fd); return; }
        if (json && child.kind != HELPER_POWER) {
            if (child.len + (size_t)n > REPLY_MAX) {
                stop_child(_("Rescue helper reply exceeded the size limit; stopping it."));
                close_fd(fd); return;
            }
            memcpy(child.reply + child.len, buf, (size_t)n);
            child.reply[child.len += (size_t)n] = '\0';
        } else {
            ui_log_feed(&output_log, buf, (size_t)n);
            output_pane.top = (int)output_log.count;
        }
    }
}
static void pump_child(void)
{
    if (!child.pid) return;
    int64_t now = base_monotonic_ms();
    if (child.in >= 0) {
        struct pollfd p = { .fd = child.in, .events = POLLOUT };
        if (poll(&p, 1, 0) > 0) {
            ssize_t n = write(child.in, child.input + child.sent, child.input_len - child.sent);
            if (n > 0) child.sent += (size_t)n;
            else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                stop_child(_("Rescue helper did not accept the secret; stopping it."));
            if (child.sent == child.input_len) { close_fd(&child.in); explicit_bzero(child.input, sizeof child.input); }
        }
    }
    read_pipe(&child.out, 1); read_pipe(&child.err, 0);
    if (!child.reaped) {
        pid_t rc = waitpid(child.pid, &child.status, WNOHANG);
        if (rc == child.pid || (rc < 0 && errno == ECHILD)) {
            child.reaped = 1; if (rc < 0) child.failed = 1;
            child.drain_at = now + RESCUE_KILL_MS;
        }
    }
    if (child.kind != HELPER_TERMINAL && now >= child.deadline && !child.stopping)
        stop_child(_("Rescue helper timed out; stopping it. State must be checked again."));
    if (child.stopping && now >= child.stop_at) kill(-child.pid, SIGKILL);
    if (child.reaped && (child.out >= 0 || child.err >= 0) && now >= child.drain_at) {
        kill(-child.pid, SIGKILL); close_fd(&child.out); close_fd(&child.err); child.failed = 1;
        log_text(_("A helper descendant kept its output open; the operation was not verified."));
    }
    if (!child.reaped || child.out >= 0 || child.err >= 0) return;
    if (output_log.used) ui_log_feed(&output_log, "\n", 1);
    enum helper_kind kind = child.kind;
    int cleanup = !strcmp(child.command, "cleanup");
    int code = WIFEXITED(child.status) ? WEXITSTATUS(child.status) : -1, success = 0;
    if (kind == HELPER_POWER) {
        if (code != 0 || child.failed) tell(1, _("%s failed (status %d); the closed rescue session remains on screen."), child.command, code);
        else tell(0, "%s", _("Shutdown requested. Waiting for the live system."));
        log_text(notice);
    } else if (kind == HELPER_KEYMAP) {
        if (!child.failed && code == 0 && keys_layout_load(RESCUE_KEYMAP) == 0) {
            snprintf(keyboard, sizeof keyboard, "%s", next_keyboard); own_keyboard = 1;
            tell(0, _("Rescue keyboard layout: %s. F2 can show a passphrase to check it."), keyboard);
        } else tell(1, "%s", _("Keyboard layout was not changed; check keytable output."));
    } else if (kind == HELPER_TERMINAL) {
        if (handed_screen) { console_take(); screen_open(BASE_FONT); keys_open(); take_pointer(); handed_screen = 0; }
        if (code != 0 || child.failed) { tell(1, _("Target terminal failed (status %d); Rescue remains open."), code); log_text(notice); }
    } else {
        known = 0; notice_error = 0;
        if (!child.failed && child.reply && child.len) success = parse_reply(child.reply, child.len, code);
        if (!success && !notice_error) tell(1, _("%s failed (status %d); state is not verified. Inspect the output."), child.command, code);
    }
    if (child.stopping) kill(-child.pid, SIGKILL);
    close_fd(&child.in); explicit_bzero(child.input, sizeof child.input); free(child.reply);
    child = (struct child){ .in = -1, .out = -1, .err = -1 };
    if (cleanup && exiting) {
        if (success && !strcmp(state.state, "closed") && !state.active) {
            say("rescue: session cleanup verified");
            if (boot_session && !signal_exit) {
                session_closed = 1; exiting = closed_selected = 0; wipe_secrets(); textsel_clear();
                tell(0, "%s", _("All rescue resources are closed. Choose what to do next."));
            } else done = 1;
        } else {
            exiting = 0;
            tell(1, "%s", _("Cleanup did not finish; Rescue remains open. Release busy resources and retry Exit."));
            log_text(notice); key_close_kept();
        }
    } else if (exiting) {
        if (!start_helper("cleanup", NULL, NULL)) { exiting = 0; key_close_kept(); }
    } else if (kind == HELPER_TERMINAL && code == 0) start_helper("status", NULL, NULL);
}
static void begin_exit(void)
{
    wipe_secrets(); textsel_clear(); key_close_kept();
    if (exiting) return;
    if (session_closed && !child.pid) { if (signal_exit) done = 1; return; }
    exiting = 1;
    if (child.pid) stop_child(_("Stopping the current operation before session cleanup."));
    else if (!start_helper("cleanup", NULL, NULL)) exiting = 0;
}
static void help_cb(void *arg) { (void)arg; if (ui_help(_("Rescue keys"), rescue_keys) == ACT_QUIT) begin_exit(); }
static void copy_notice(int status, const char *msg, void *arg)
{
    (void)arg;
    if (msg[0]) tell(status != CLIPBOARD_TRUNCATED && status != CLIPBOARD_TERMINAL_ONLY, "%s", msg);
}
static void copy_value(int primary, const char *text)
{
    char msg[512];
    int error = textsel_copy(primary, text, msg, sizeof msg) == 1;
    if (msg[0]) tell(error, "%s", msg);
}
static size_t helper_pollfds(void)
{
    size_t n = 0;
    const int fds[] = { child.out, child.err };
    for (size_t i = 0; i < sizeof fds / sizeof *fds; i++)
        if (fds[i] >= 0) child_fds[n++] = (struct pollfd){ .fd = fds[i], .events = POLLIN };
    return n;
}

static int modal_wait_cb(void *arg)
{
    (void)arg;
    if (interrupted) { interrupted = 0; signal_exit = 1; begin_exit(); return K_CLOSE; }
    pump_child();
    if (done || exiting) return K_CLOSE;
    size_t nf = helper_pollfds();
    int key = nf ? key_poll_many(child_fds, nf, 50) : key_poll_timeout(-1, child.pid ? 50 : 500);
    if (interrupted) { interrupted = 0; signal_exit = 1; begin_exit(); return K_CLOSE; }
    pump_child();
    return key;
}
static void secret_notice(int status, const char *msg, void *arg)
{
    (void)status;
    (void)arg;
    if (msg && *msg) tell(1, "%s", msg);
}

struct secret_check { int min_chars; };
static int secret_validate(const char *buf, void *arg)
{
    const struct secret_check *sc = arg;
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)buf, *e = p + strlen(buf); p < e; n++) base_utf8_decode(&p, e);
    if (!buf[0]) { tell(1, "%s", _("A nonempty secret is required.")); return 0; }
    if (sc->min_chars > 0 && (int)n < sc->min_chars) {
        tell(1, _("The debug-link password needs at least %d characters."), sc->min_chars);
        return 0;
    }
    return 1;
}

/* Secret prompt with F2 reveal toggle; never passes secret bytes to textsel,
 * supports full SECRET_MAX length, and wipes buffers before returning. */
static int prompt_secret(const char *title, const char *subtitle, char *out, size_t size, int min_chars)
{
    char buf[SECRET_MAX + 1] = "", hint[LINE_MAXIMUM];
    static const struct ui_edit_spec spec = {
        .flags = UI_EDIT_PASSWORD | UI_EDIT_NO_COPY | UI_EDIT_RANGE | UI_EDIT_PASTE |
                 UI_EDIT_READLINE | UI_EDIT_SECRET_LINE,
        .notice = secret_notice,
    };
    struct secret_check sc = { .min_chars = min_chars };
    snprintf(hint, sizeof hint, _("Keyboard: %s   F2 shows/hides the input so you can check the layout."), keyboard);
    struct ui_prompt p = {
        .bar_title = _("Rescue"), .title = title, .subtitle = subtitle, .hint = hint,
        .footer = _("Enter: submit   Esc: cancel   F2: show/hide"), .notice = notice,
        .edit = &spec, .reveal_f2 = 1, .validate = secret_validate, .on_help = help_cb,
        .arg = &sc, .modal = { .wait = modal_wait_cb },
    };
    textsel_clear();
    int r = ui_prompt_line(&p, buf, sizeof buf);
    int ok = 0;
    if (r == UI_FORM_QUIT) begin_exit();
    else if (r == 1) { snprintf(out, size, "%s", buf); notice[0] = '\0'; ok = 1; }
    else tell(0, "%s", _("Cancelled; nothing was requested."));
    explicit_bzero(buf, sizeof buf);
    return ok;
}
static int cmp_keymap_name(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }
static int add_keymap_name(const char *path, const struct stat *st, int kind, struct FTW *ftw)
{
    (void)st;
    const char *base = path + ftw->base, *dot = strstr(base, ".map");
    if (kind != FTW_F || !dot || (dot[4] && strcmp(dot + 4, ".gz") != 0) || nkeymap_names >= KEYMAPS_MAX ||
        dot <= base || dot - base >= KEYMAP_NAME_MAX) return 0;
    char name[KEYMAP_NAME_MAX];
    snprintf(name, sizeof name, "%.*s", (int)(dot - base), base);
    if (strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-,.") != strlen(name)) return 0;
    for (int i = 0; i < nkeymap_names; i++) if (strcmp(keymap_names[i], name) == 0) return 0;
    snprintf(keymap_names[nkeymap_names++], sizeof keymap_names[0], "%s", name);
    return 0;
}
static void apply_layout_name(const char *name)
{
    if (!name || !name[0] || strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-,.+") != strlen(name)) {
        tell(1, "%s", _("Enter a standard console or XKB layout name.")); return;
    }
    snprintf(next_keyboard, sizeof next_keyboard, "%s", name);
    unlink(RESCUE_KEYMAP_TMP);
    start_helper("keytable", next_keyboard, NULL);
}
static const char *pick_label_cb(int i, char *buf, size_t size, void *arg)
{
    int kind = *(const int *)arg;
    if (kind == 0) {
        const struct device *d = &state.devices[i];
        char sz[64]; text_human_size(d->size, sz, sizeof sz);
        snprintf(buf, size, "%s | %s | %s | %s | UUID %s", d->path, sz, d->label, d->model, d->uuid);
        return buf;
    }
    if (kind == 1) {
        const struct interface *v = &state.interfaces[i];
        snprintf(buf, size, "%s | %s | %s", v->name, v->address, v->carrier ? _("carrier present") : _("no carrier"));
        return buf;
    }
    return keymap_names[i];
}
static int keymap_is_current_cb(int i, void *arg) { (void)arg; return strcmp(keymap_names[i], keyboard) == 0; }
struct keymap_pick_ctx { int kind; const char *quick; char typed[128]; };
static int keymap_count_cb(void *arg)
{
    struct keymap_pick_ctx *ctx = arg;
    ctx->typed[0] = '\0';
    return nkeymap_names;
}
static int keymap_match_cb(int i, const char *flt, void *arg)
{
    struct keymap_pick_ctx *ctx = arg;
    snprintf(ctx->typed, sizeof ctx->typed, "%s", flt);
    return str_find_ci(keymap_names[i], flt) != NULL;
}
static int keymap_key_cb(int key, int mods, int sel_item, void *arg)
{
    (void)mods;
    struct keymap_pick_ctx *ctx = arg;
    if (key == K_F1 + 1 || key == K_F1 + 2) { ctx->quick = key == K_F1 + 1 ? "us" : "jp"; return -1; }
    if (key == '\n' && sel_item < 0 && ctx->typed[0]) { ctx->quick = ctx->typed; return -1; }
    if (key == K_F1 + 3) {
        char custom[64] = "";
        struct ui_prompt pr = {
            .bar_title = _("Rescue"), .title = _("Enter console or XKB layout name"),
            .on_help = help_cb, .modal = { .wait = modal_wait_cb },
        };
        int r = ui_prompt_line(&pr, custom, sizeof custom);
        if (r == UI_FORM_QUIT) return UI_FORM_QUIT;
        if (r == 1 && custom[0]) { snprintf(ctx->typed, sizeof ctx->typed, "%s", custom); ctx->quick = ctx->typed; return -1; }
        return 1;
    }
    return 0;
}
static int run_confirm_yes(const char *title, const char *text, const char *yes_lbl, const char *no_lbl)
{
    int r = ui_ask_yes_run(&(struct ui_yes_spec){
        .bar_title = _("Rescue"), .title = title, .text = text, .yes_label = yes_lbl, .no_label = no_lbl,
        .footer = _("Press y to confirm, n or Esc to cancel."),
        .on_help = help_cb, .modal = { .wait = modal_wait_cb },
    });
    if (r == UI_FORM_QUIT) { begin_exit(); return -1; }
    return r;
}
static void do_action(int which)
{
    if (which == A_EXIT) { begin_exit(); return; }
    if (child.pid) { tell(1, "%s", _("Wait for the current operation, or Exit to stop it and clean up.")); return; }
    if (which == A_SCAN || which == A_STATUS) { start_helper(which == A_SCAN ? "scan" : "status", NULL, NULL); return; }
    if (which == A_KEYMAP) {
        if (windowed()) {
            tell(0, "%s", _("In a Wayland window, change the keyboard layout in desktop settings; Rescue uses that window's keys."));
            return;
        }
        if (!keymaps_loaded) {
            keymaps_loaded = 1; nkeymap_names = 0;
            const char *dir = getenv("LOCACHY_KEYMAPS_DIR");
            nftw(dir && dir[0] ? dir : RESCUE_KBD_KEYMAPS, add_keymap_name, 16, FTW_PHYS);
            int has_us = 0;
            for (int i = 0; i < nkeymap_names; i++) if (!strcmp(keymap_names[i], "us")) has_us = 1;
            if (!has_us && nkeymap_names < KEYMAPS_MAX) snprintf(keymap_names[nkeymap_names++], sizeof keymap_names[0], "us");
            if (nkeymap_names > 1) qsort(keymap_names, (size_t)nkeymap_names, sizeof keymap_names[0], cmp_keymap_name);
        }
        int init = 0, chosen = -1;
        for (int i = 0; i < nkeymap_names; i++) if (!strcmp(keymap_names[i], keyboard)) { init = i; break; }
        struct keymap_pick_ctx ctx = { .kind = 2 };
        struct ui_pick p = {
            .bar_title = _("Rescue"), .title = _("Keyboard layout"),
            .subtitle = _("Type to filter; F2: US   F3: Japanese JIS   F4: custom   Enter: apply   Esc: cancel"),
            .count_fn = keymap_count_cb, .initial = init, .filterable = 1, .show_back = 1,
            .label = pick_label_cb, .match = keymap_match_cb, .is_current = keymap_is_current_cb,
            .on_key = keymap_key_cb, .on_help = help_cb, .arg = &ctx, .modal = { .wait = modal_wait_cb },
        };
        int r = ui_pick_run(&p, &chosen);
        if (r == UI_FORM_QUIT) { begin_exit(); return; }
        if (ctx.quick) apply_layout_name(ctx.quick);
        else if (r == 1 && chosen >= 0 && chosen < nkeymap_names) {
            const char *pick = keymap_names[chosen];
            for (int i = 0; ctx.typed[0] && i < nkeymap_names; i++)
                if (strcmp(keymap_names[i], ctx.typed) == 0) { pick = keymap_names[i]; break; }
            apply_layout_name(pick);
        } else tell(0, "%s", _("Cancelled; nothing was requested."));
        return;
    }
    if (!known) { tell(1, "%s", _("State is not verified. Rescan or inspect status first.")); return; }
    if (which == A_CLOSE) { start_helper("close-target", NULL, NULL); return; }
    if (which == A_STOP_LINK) { start_helper("stop-link", NULL, NULL); return; }
    if (which == A_UNLOCK || which == A_START_LINK) {
        int link = which == A_START_LINK, chosen = -1;
        if (link ? state.active : strcmp(state.state, "closed") != 0) {
            tell(1, "%s", link ? _("The debug link is already active. Stop it before selecting another interface.") :
                                 _("Close the current target before selecting another."));
            return;
        }
        int count = link ? state.ninterfaces : state.ndevices;
        if (!count) {
            tell(1, "%s", link ? _("No eligible wired interface was found. Rescan after attaching one.") :
                                 _("No encrypted target was found. Rescan after attaching its disk."));
            return;
        }
        int r = ui_pick_run(&(struct ui_pick){
            .bar_title = _("Rescue"), .title = link ? _("Choose the dedicated wired debug interface") :
                                                       _("Choose the encrypted target (read-only unlock)"),
            .count = count, .filterable = 1, .show_back = 1, .label = pick_label_cb,
            .on_help = help_cb, .arg = &link, .modal = { .wait = modal_wait_cb },
        }, &chosen);
        if (r == UI_FORM_QUIT) { begin_exit(); return; }
        count = link ? state.ninterfaces : state.ndevices;
        if (r != 1 || chosen < 0 || chosen >= count) { tell(0, "%s", _("Cancelled; nothing was requested.")); return; }
        snprintf(pending, sizeof pending, "%s", link ? state.interfaces[chosen].name : state.devices[chosen].path);
        notice[0] = '\0';
        if (!link) {
            if (prompt_secret(_("Disk passphrase (read-only unlock)"), pending, secret, sizeof secret, 0)) {
                start_helper("unlock-readonly", pending, secret); wipe_secrets();
            }
            return;
        }
        for (;;) {
            if (!prompt_secret(_("New debug-link password (at least 12 characters)"), pending, first_secret, sizeof first_secret, 12) ||
                !prompt_secret(_("Repeat the debug-link password"), pending, secret, sizeof secret, 0)) { wipe_secrets(); return; }
            if (strcmp(secret, first_secret) == 0) { start_helper("start-link", pending, secret); wipe_secrets(); return; }
            wipe_secrets();
            tell(1, "%s", _("The passwords did not match. Set the debug-link password again."));
        }
    } else if (which == A_REPAIR) {
        if (state.repair_blocked) {
            tell(1, _("Repair is blocked: %s"), state.esp_reason[0] ? state.esp_reason : _("the target ESP is not uniquely identified"));
            return;
        }
        if (strcmp(state.state, "readonly")) { tell(1, "%s", _("First unlock and inspect the target read-only.")); return; }
        char body[768];
        snprintf(body, sizeof body, "%s | UUID %s\n\n%s\n%s", state.device, state.uuid,
                 _("The read-only target will close and reopen read/write."),
                 _("The next screen asks for the disk passphrase again. Y explicitly authorizes writes."));
        int ok = run_confirm_yes(_("Enable write repairs on this target?"), body, _("Y: enable repair"), _("N: cancel"));
        if (ok < 0) return;
        if (!ok) { tell(0, "%s", _("Cancelled; nothing was requested.")); return; }
        notice[0] = '\0';
        if (prompt_secret(_("Disk passphrase (confirmed write repair)"), state.device, secret, sizeof secret, 0)) {
            start_helper("enable-repair", "--confirm", secret); wipe_secrets();
        }
    } else if (which == A_TERMINAL) {
        if (strcmp(state.state, "readwrite")) { tell(1, "%s", _("Target terminal requires explicitly enabled read/write repair.")); return; }
        if (!windowed()) { textsel_clear(); pointer_release(); keys_release(); screen_release(); handed_screen = 1; }
        pid_t pid = fork();
        if (pid == 0) {
            setpgid(0, 0);
            char *const argv[] = { RESCUE_TERM, RESCUE_HELPER, "target-terminal", NULL };
            if (own_keyboard) setenv("LOCACHY_KEYMAP_TABLE", RESCUE_KEYMAP, 1); else unsetenv("LOCACHY_KEYMAP_TABLE");
            execv(RESCUE_TERM, argv); _exit(127);
        }
        if (pid < 0) {
            if (handed_screen) { console_take(); screen_open(BASE_FONT); keys_open(); take_pointer(); handed_screen = 0; }
            tell(1, _("Cannot start target terminal: %s"), strerror(errno)); return;
        }
        setpgid(pid, pid);
        child = (struct child){ .pid = pid, .in = -1, .out = -1, .err = -1, .kind = HELPER_TERMINAL };
        snprintf(child.command, sizeof child.command, "target-terminal");
        tell(0, "%s", _("Target terminal is open. Exit it to return to Rescue."));
        log_text(notice);
    }
}
__attribute__((format(printf, 2, 3)))
static void status_line(int width, const char *fmt, ...)
{
    char line[2048]; va_list ap;
    va_start(ap, fmt); vsnprintf(line, sizeof line, fmt, ap); va_end(ap);
    const char *s = line;
    do {
        size_t n = ui_cut(s, width > 1 ? width : 1, sizeof status_lines[0] - 1);
        if (!n && *s) n = 1;
        if (nstatus == 128) return;
        snprintf(status_lines[nstatus++], sizeof status_lines[0], "%.*s", (int)n, s);
        s += n;
    } while (*s);
}
static struct ui_kv_row output_line_cb(int index, char *buf, size_t size, void *arg)
{
    (void)buf; (void)size; (void)arg;
    return (struct ui_kv_row){ .value = ui_log_line(&output_log, (size_t)index, NULL), .indent = 1, .right_pad = 1 };
}
static void draw_body_cb(struct ui_rect area, int focused, void *arg)
{
    (void)arg;
    if (handed_screen) return;
    textsel_frame();
    if (area.rows < 4 || area.cols < 20) {
        screen_text(area.col + 1, area.row, _("Enlarge the Rescue window. Ctrl+Q exits with cleanup."), ERROR, BG);
        return;
    }
    if (session_closed) {
        screen_text(area.col + 2, area.row, _("Rescue session closed"), ACCENT_TEXT, BG);
        screen_text(area.col + 2, area.row + 2, _("The debug link is stopped and target filesystems are unmounted."), FG, BG);
        const char *items[3] = { _("Start a new rescue session"), _("Reboot"), _("Power off") };
        for (int i = 0; i < 3 && area.row + 4 + i * 2 < area.row + area.rows; i++) {
            int on = closed_selected == i;
            screen_fill(area.col + 1, area.row + 4 + i * 2, area.cols > 2 ? area.cols - 2 : 0, 1, on ? BAR : BG);
            screen_text(area.col + 2, area.row + 4 + i * 2, items[i], on ? ACCENT_TEXT : FG, on ? BAR : BG);
            ui_hit(area.col + 1, area.row + 4 + i * 2, area.cols > 2 ? area.cols - 2 : 0, 1, HIT_CLOSED + i);
        }
        return;
    }
    int status_h = area.rows / 2;
    if (status_h > 10) status_h = 10;
    if (status_h < 3) status_h = 3;
    int act_y = area.row + status_h + 1, act_h = area.rows - status_h - 1, width = area.cols > 4 ? area.cols - 4 : 1;
    nstatus = 0; ssh[0] = '\0';
    status_line(width, _("Keyboard: %s"), keyboard);
    status_line(width, _("Target: %s%s"), state.state[0] ? state.state : _("unknown"), known ? "" : _(" (not verified)"));
    status_line(width, _("Device: %s   UUID: %s"), state.device[0] ? state.device : "-", state.uuid[0] ? state.uuid : "-");
    for (int i = 0; i < state.ndevices; i++) {
        if (strcmp(state.devices[i].path, state.device)) continue;
        char sz[64]; text_human_size(state.devices[i].size, sz, sizeof sz);
        status_line(width, _("Identity: %s | %s | %s"), state.devices[i].label, state.devices[i].model, sz);
    }
    status_line(width, _("Mount: %s   Swap: %s   ESP: %s"), state.mount[0] ? state.mount : "-",
                state.swap[0] ? state.swap : "-", state.esp[0] ? state.esp : "-");
    if (state.esp_reason[0]) status_line(width, _("ESP note: %s"), state.esp_reason);
    if (state.repair_blocked)
        status_line(width, _("Repair blocked: %s"), state.esp_reason[0] ? state.esp_reason : _("the target ESP is not uniquely identified"));
    status_line(width, _("Debug link: %s | %s | %s | %s"), state.active ? _("active") : _("off"),
                state.link_state, state.interface, state.address);
    status_line(width, _("Host key: %s"), state.fingerprint[0] ? state.fingerprint : "-");
    if (state.active) {
        char host[512]; size_t len = strcspn(state.address, "%");
        snprintf(host, sizeof host, "%.*s%%<local-interface>", (int)len, state.address);
        snprintf(ssh, sizeof ssh, "ssh -S none -p %d root@%s", state.port, host);
        status_line(width, "%s", ssh);
        status_line(width, _("SFTP: sftp -P %d root@[%s]"), state.port, host);
        status_line(width, "%s", _("Replace <local-interface> with the connecting computer's interface and verify the host-key fingerprint."));
    }
    status_line(width, _("Found: %d encrypted targets, %d wired interfaces."), state.ndevices, state.ninterfaces);
    if (status_scroll > nstatus - (status_h - 1)) status_scroll = nstatus - (status_h - 1);
    if (status_scroll < 0) status_scroll = 0;
    screen_fill(area.col, area.row, area.cols, 1, BAR);
    screen_text(area.col + 1, area.row, _("Rescue status (a: copy SSH   f: copy fingerprint)"), FG, BAR);
    ui_hit(area.col, area.row, area.cols, status_h + 1, HIT_STATUS);
    for (int i = 0; i < status_h - 1 && status_scroll + i < nstatus; i++)
        textsel_put(area.col + 2, area.row + 1 + i, status_lines[status_scroll + i], known ? FG : ERROR, BG);
    if (act_h < 2) return;
    screen_fill(area.col, act_y, area.cols, 1, focused ? ACCENT : BAR);
    screen_text(area.col + 1, act_y, _("Actions (Enter: run)"), focused ? ON_ACCENT : FG, focused ? ACCENT : BAR);
    int rows = act_h - 1, top = rescue_app.list_top, sel = rescue_app.list_sel;
    if (sel < top) top = sel;
    if (sel >= top + rows) top = sel - rows + 1;
    if (top > NACTIONS - rows) top = NACTIONS - rows;
    if (top < 0) top = 0;
    rescue_app.list_top = top;
    for (int i = 0; i < rows && top + i < NACTIONS; i++) {
        int k = top + i, on = k == sel && focused;
        char line[LINE_MAXIMUM];
        snprintf(line, sizeof line, "%s%s", _(actions[k]), k == A_EXIT && (child.pid || exiting) ? _(" (cleanup required)") : "");
        screen_fill(area.col, act_y + 1 + i, area.cols, 1, on ? BAR : BG);
        screen_text(area.col + 1, act_y + 1 + i, line, on ? ACCENT_TEXT : FG, on ? BAR : BG);
        ui_hit(area.col, act_y + 1 + i, area.cols, 1, UI_APP_HIT_LIST + i);
    }
    textsel_draw(ON_ACCENT, ACCENT);
}
static void sync_app(struct ui_app *app)
{
    size_t nf = helper_pollfds();
    app->extra_fds = nf ? child_fds : NULL;
    app->nextra_fds = nf;
    app->timeout_ms = child.pid ? 50 : 500;
    app->notice = notice;
    app->notice_role = notice_error ? THEME_ERROR : THEME_ACCENT_TEXT;
    app->pane_visible = !session_closed && !handed_screen;
    output_pane.nlines = (int)(output_log.count + !!output_log.used);
    output_pane.bg = PANE; output_pane.fg = FG;
    snprintf(output_hdr, sizeof output_hdr, _("Output (%d lines)%s"), output_pane.nlines, child.pid ? _(" (running)") : "");
    app->pane_title = output_hdr;
    static struct ui_app_button btns[3];
    if (session_closed) {
        btns[0] = (struct ui_app_button){ 'r', _("r: new session"), 1 };
        btns[1] = (struct ui_app_button){ 'b', _("b: reboot"), 1 };
        btns[2] = (struct ui_app_button){ 'p', _("p: power off"), 1 };
        app->footer = _("Up/Down: choose   Enter: open");
    } else {
        btns[0] = (struct ui_app_button){ 'a', _("a: SSH"), 1 };
        btns[1] = (struct ui_app_button){ 'f', _("f: fingerprint"), 1 };
        btns[2] = (struct ui_app_button){ K_F1, _("F1: help"), 1 };
        app->footer = _("Tab: pane  PgUp/PgDn: output  Ctrl+C: copy  Ctrl+Q: exit");
    }
    app->buttons = btns; app->nbuttons = 3;
}
static int rescue_on_tick(struct ui_app *app, void *arg)
{
    (void)arg;
    if (interrupted) { interrupted = 0; signal_exit = 1; begin_exit(); }
    pump_child();
    if (done) return UI_APP_EXIT;
    sync_app(app);
    if (handed_screen) { app->dirty = 0; return UI_APP_CONT; }
    return UI_APP_REDRAW;
}
static int rescue_on_quit(void *arg) { (void)arg; begin_exit(); return done; }
static int rescue_on_event(struct ui_app *app, enum ui_app_event ev, int index, int key, int mods,
                           const struct ui_pointer *ptr, void *arg)
{
    (void)arg;
    if (ev == UI_APP_EV_SHOWN) return UI_APP_REDRAW;
    if (ev == UI_APP_EV_CANCEL) { textsel_clear(); return UI_APP_REDRAW; }
    if (exiting) return UI_APP_CONT;
    if (ev == UI_APP_EV_POINTER && ptr && ptr->event) {
        const struct pointer_event *e = ptr->event;
        if (e->cancelled) { textsel_pointer(e, 0); return UI_APP_REDRAW; }
        if (e->wheel) {
            if (session_closed) closed_selected = closed_selected - e->wheel < 0 ? 0 : closed_selected - e->wheel > 2 ? 2 : closed_selected - e->wheel;
            else if (index == HIT_STATUS) status_scroll -= e->wheel * 3;
            else { app->list_sel -= e->wheel; if (app->list_sel < 0) app->list_sel = 0; if (app->list_sel >= NACTIONS) app->list_sel = NACTIONS - 1; }
            return UI_APP_REDRAW;
        }
        if (!session_closed && textsel_pointer_copy(e, index == HIT_STATUS,
                                                     copy_notice, NULL) != TEXTSEL_NONE) return UI_APP_REDRAW;
        if (e->pressed && e->button == BTN_LEFT && session_closed && index >= HIT_CLOSED && index < HIT_CLOSED + 3) {
            closed_selected = index - HIT_CLOSED; key = '\n'; goto closed_key;
        }
        return UI_APP_CONT;
    }
    if (ev == UI_APP_EV_ACTIVATE && !session_closed) {
        do_action(index); sync_app(app);
        if (handed_screen) { app->dirty = 0; return UI_APP_CONT; }
        return done ? UI_APP_EXIT : UI_APP_REDRAW;
    }
    if (ev == UI_APP_EV_BUTTON) { key = index; mods = 0; }
    else if (ev != UI_APP_EV_KEY) return UI_APP_CONT;
    if (session_closed) {
closed_key:
        if (child.pid) return UI_APP_CONT;
        if (key == K_UP || key == K_DOWN || key == K_BOL || key == K_EOL) {
            closed_selected = key == K_BOL ? 0 : key == K_EOL ? 2 : closed_selected + (key == K_UP ? -1 : 1);
            if (closed_selected < 0) closed_selected = 0;
            if (closed_selected > 2) closed_selected = 2;
            return UI_APP_REDRAW;
        }
        if (key == 'r') closed_selected = 0;
        else if (key == 'b') closed_selected = 1;
        else if (key == 'p') closed_selected = 2;
        else if (key != '\n' && key != ' ') return UI_APP_CONT;
        if (closed_selected) {
            int ok = run_confirm_yes(closed_selected == 2 ? _("Power off this computer?") : _("Reboot this computer?"),
                                     _("All rescue resources are closed."), _("Y: confirm"), _("N / Esc: cancel"));
            if (ok > 0) start_helper(closed_selected == 2 ? "poweroff" : "reboot", NULL, NULL);
            else if (ok == 0) tell(0, "%s", _("Cancelled; the rescue session remains closed."));
        } else {
            session_closed = known = status_scroll = 0;
            app->list_sel = app->list_top = 0;
            ui_log_reset(&output_log);
            notice[0] = '\0';
            say("rescue: new session"); start_helper("status", NULL, NULL);
        }
        sync_app(app);
        return done ? UI_APP_EXIT : UI_APP_REDRAW;
    }
    int act = key_list_action(key, mods), plain = !(mods & (KEYS_ALT | KEYS_META | KEYS_CTRL));
    if (act == ACT_HELP) { help_cb(NULL); sync_app(app); return done ? UI_APP_EXIT : UI_APP_REDRAW; }
    if (act == ACT_COPY || (plain && (key == 'a' || key == 'f'))) {
        if (act != ACT_COPY && key == 'a' && known && state.active && ssh[0]) copy_value(0, ssh);
        else if (act != ACT_COPY && key == 'f' && known && state.fingerprint[0]) copy_value(0, state.fingerprint);
        else {
            char *t = textsel_get();
            if (t && t[0]) copy_value(0, t);
            else tell(0, "%s", _("Select status or output text with the pointer; a copies SSH, f copies the fingerprint."));
            free(t);
        }
        return UI_APP_REDRAW;
    }
    if (key == K_PGUP || key == K_PGDN) { ui_pane_key(&output_pane, key, mods); return UI_APP_REDRAW; }
    if (app->focus == UI_FOCUS_LIST) {
        if (key == K_UP || key == K_DOWN || key == K_BOL || key == K_EOL) {
            app->list_sel = key == K_BOL ? 0 : key == K_EOL ? NACTIONS - 1 : app->list_sel + (key == K_UP ? -1 : 1);
            if (app->list_sel < 0) app->list_sel = 0;
            if (app->list_sel >= NACTIONS) app->list_sel = NACTIONS - 1;
            return UI_APP_REDRAW;
        }
        if (key == '\n' || key == ' ') {
            do_action(app->list_sel); sync_app(app);
            if (handed_screen) { app->dirty = 0; return UI_APP_CONT; }
            return done ? UI_APP_EXIT : UI_APP_REDRAW;
        }
    }
    return UI_APP_CONT;
}
int main(void)
{
    struct rlimit core = { 0, 0 };
    if (setrlimit(RLIMIT_CORE, &core) < 0) return 1;
    const char *boot = getenv("LOCACHY_RESCUE_BOOT");
    boot_session = boot && !strcmp(boot, "1");
    if (session_lock() < 0) { fprintf(stderr, "rescue: cannot lock the private UI session (another Rescue may be running)\n"); return 1; }
    atexit(restore); signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_signal); signal(SIGINT, on_signal); signal(SIGHUP, on_signal); signal(SIGQUIT, on_signal);
    base_language_reload(); console_take();
    if (!screen_open(BASE_FONT)) { fprintf(stderr, "rescue: no screen to use\n"); restore(); return 1; }
    if (ui_log_init(&output_log, &(struct ui_log_spec){
            .max_lines = LOG_MAX, .max_line = LINE_MAXIMUM - 1,
            .flags = UI_LOG_CR_RECORD | UI_LOG_SANITIZE,
        }, NULL) < 0) {
        fprintf(stderr, "rescue: output log: %s\n", strerror(errno));
        restore();
        return 1;
    }
    keys_leds(1); keys_open(); take_pointer();
    const char *layout_name = keys_layout_name("console");
    snprintf(keyboard, sizeof keyboard, "%s", windowed() ? _("desktop window layout") : layout_name ? layout_name : "us");
    say("rescue: started"); start_helper("status", NULL, NULL);
    output_pane.line = output_line_cb; output_pane.put = textsel_put;
    rescue_app = (struct ui_app){
        .bar_title = _("Rescue"), .list_count = NACTIONS, .single_click_activate = 1,
        .draw_body = draw_body_cb, .pane = &output_pane, .pane_min_rows = 5, .pane_pct = 38,
        .focus = UI_FOCUS_LIST, .timeout_ms = 50,
        .on_tick = rescue_on_tick, .on_event = rescue_on_event, .on_help = help_cb, .on_quit = rescue_on_quit,
    };
    sync_app(&rescue_app);
    ui_app_run(&rescue_app);
    ui_log_dispose(&output_log);
    wipe_secrets(); textsel_clear();
    pointer_release(); keys_release(); screen_release();
    keys_leds(0); restore();
    return 0;
}
