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
#include <json-c/json.h>
#include <linux/input-event-codes.h>
#include <linux/kd.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "base.h"
#include "clipboard.h"
#include "exec.h"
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
#ifndef RESCUE_NMTUI
#define RESCUE_NMTUI "/usr/bin/nmtui"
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

enum { A_SCAN, A_STATUS, A_UNLOCK, A_REPAIR, A_CLOSE, A_START_LINK, A_STOP_LINK, A_TERMINAL, A_NETWORK, A_KEYMAP, A_EXIT, NACTIONS };
static const char *const actions[NACTIONS] = {
    N_("Rescan disks and interfaces"), N_("Inspect status (read-only)"), N_("Unlock target read-only"),
    N_("Enable repair (read/write)"), N_("Close target"), N_("Start debug link"), N_("Stop debug link"),
    N_("Target terminal"), N_("Network (nmtui)"), N_("Keyboard layout"), N_("Exit Rescue"),
};
struct device { char path[256], label[256], uuid[128], model[256]; int64_t size; };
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
static char secret[SECRET_MAX + 1], first_secret[SECRET_MAX + 1];
static struct ui_notice rescue_notice;
static char *const notice = rescue_notice.text;
static char ssh[768], keyboard[128], next_keyboard[128], output_hdr[128];
static char status_lines[128][LINE_MAXIMUM];
static struct ui_log output_log;
static int nstatus, status_scroll;
static int console_fd = -1, console_kb = K_UNICODE, lock_fd = -1, handed_screen;
static volatile sig_atomic_t interrupted;
enum helper_kind { HELPER_JSON, HELPER_POWER, HELPER_KEYMAP, HELPER_TERMINAL };
struct child {
    pid_t pid;
    enum helper_kind kind;
    int in, out, err; /* Observed descriptors; their lifetime belongs to base_child. */
    char command[32], input[SECRET_MAX + 1];
    int stopped, drain_limited;
    char *reply;
};
static struct child child = { .in = -1, .out = -1, .err = -1 };
static struct base_child helper;
static struct pollfd child_fds[BASE_CHILD_POLL_MAX];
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
    va_list ap; va_start(ap, fmt); vsnprintf(notice, sizeof rescue_notice.text, fmt, ap); va_end(ap);
    rescue_notice.role = error ? THEME_ERROR : THEME_ACCENT_TEXT;
    notice_error = error;
}
static void wipe_secrets(void) { explicit_bzero(secret, sizeof secret); explicit_bzero(first_secret, sizeof first_secret); }
static void close_fd(int *fd) { if (*fd >= 0) close(*fd); *fd = -1; }
static int windowed(void) { const char *b = getenv("LOCACHY_BACKEND"); return b && !strcmp(b, "wayland"); }
static void on_signal(int sig) { interrupted = sig; }
static void restore(void)
{
    wipe_secrets();
    explicit_bzero(child.input, sizeof child.input);
    base_console_restore(console_fd, console_kb);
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
static int take_screen(int open_screen)
{
    if (base_console_take(STDIN_FILENO, &console_kb) == 0) console_fd = STDIN_FILENO;
    if (!screen_open(BASE_FONT)) return 0;
    if (open_screen) keys_leds(1);
    keys_open();
    if (!windowed()) {
        char paths[32][POINTER_PATH];
        size_t n = 0;
        pointer_open();
        int *fds = pointer_lend(&n, paths, 32);
        for (size_t i = 0; i < n; i++) pointer_take(fds[i], paths[i]);
        free(fds);
    }
    handed_screen = 0;
    return 1;
}
/* A whole message: its last line is logged even without a newline. */
static void log_text(const char *text)
{
    ui_log_feed(&output_log, text, strlen(text));
    if (output_log.used) ui_log_feed(&output_log, "\n", 1);
    output_pane.top = (int)output_log.count;
}
/* Commit snapshot atomically; malformed replies never authorize repair. */
static int parse_reply(const char *data, size_t len, int code)
{
    while (len > 0 && isspace((unsigned char)data[len - 1])) len--;
    struct json_object *reply = jobj_parse_strict(data, len, 32, 1);
    if (!reply) return 0;
    struct json_object *ok = jobj_get(reply, "ok"), *out = jobj_get(reply, "output"), *err = jobj_get(reply, "error");
    if (out && json_object_is_type(out, json_type_string)) log_text(json_object_get_string(out));
    if (err && json_object_is_type(err, json_type_string) && json_object_get_string_len(err)) log_text(json_object_get_string(err));
    static struct snapshot next;
    memset(&next, 0, sizeof next);
    struct json_object *t = jobj_obj(reply, "target"), *l = jobj_obj(reply, "link");
    struct json_object *d = jobj_arr(reply, "devices"), *a = jobj_arr(reply, "interfaces");
    const unsigned req = JSON_F_REQUIRED, text = JSON_F_NO_CTRL | req;
    const struct json_field target[] = {
        { "state", JSON_F_STR, next.state, sizeof next.state, text },
        { "device", JSON_F_STR, next.device, sizeof next.device, text },
        { "uuid", JSON_F_STR, next.uuid, sizeof next.uuid, text },
        { "mount", JSON_F_STR, next.mount, sizeof next.mount, text },
        { "swap", JSON_F_STR, next.swap, sizeof next.swap, text },
        { "esp", JSON_F_STR, next.esp, sizeof next.esp, text },
        { "esp_reason", JSON_F_STR, next.esp_reason, sizeof next.esp_reason, JSON_F_NO_CTRL },
        { "repair_blocked", JSON_F_BOOL, &next.repair_blocked, 0, JSON_F_STRICT },
    }, link[] = {
        { "interface", JSON_F_STR, next.interface, sizeof next.interface, text },
        { "address", JSON_F_STR, next.address, sizeof next.address, text },
        { "fingerprint", JSON_F_STR, next.fingerprint, sizeof next.fingerprint, text },
        { "state", JSON_F_STR, next.link_state, sizeof next.link_state, text },
        { "active", JSON_F_BOOL, &next.active, 0, req },
        { "port", JSON_F_INT, &next.port, 0, req },
    };
    size_t nd = d ? json_object_array_length(d) : ITEMS_MAX + 1, ni = a ? json_object_array_length(a) : ITEMS_MAX + 1;
    int snap_ok = d && a && nd <= ITEMS_MAX && ni <= ITEMS_MAX &&
                  jobj_decode_fields(t, target, sizeof target / sizeof *target) == 0 &&
                  jobj_decode_fields(l, link, sizeof link / sizeof *link) == 0 &&
                  (!strcmp(next.state, "closed") || !strcmp(next.state, "readonly") || !strcmp(next.state, "readwrite")) &&
                  next.port >= 0 && next.port <= 65535 && (!next.active || (next.port && next.address[0] && next.fingerprint[0]));
    next.ndevices = (int)nd; next.ninterfaces = (int)ni;
    for (size_t i = 0; snap_ok && i < nd; i++) {
        struct device *v = &next.devices[i];
        const struct json_field fields[] = {
            { "path", JSON_F_STR, v->path, sizeof v->path, text }, { "label", JSON_F_STR, v->label, sizeof v->label, text },
            { "uuid", JSON_F_STR, v->uuid, sizeof v->uuid, text }, { "model", JSON_F_STR, v->model, sizeof v->model, text },
            { "size", JSON_F_I64, &v->size, 0, req },
        };
        snap_ok = jobj_decode_fields(json_object_array_get_idx(d, i), fields, sizeof fields / sizeof *fields) == 0 &&
                  !strncmp(v->path, "/dev/", 5) && v->size >= 0;
    }
    for (size_t i = 0; snap_ok && i < ni; i++) {
        struct interface *v = &next.interfaces[i];
        const struct json_field fields[] = {
            { "name", JSON_F_STR, v->name, sizeof v->name, text }, { "address", JSON_F_STR, v->address, sizeof v->address, text },
            { "carrier", JSON_F_BOOL, &v->carrier, 0, req },
        };
        snap_ok = jobj_decode_fields(json_object_array_get_idx(a, i), fields, sizeof fields / sizeof *fields) == 0 && v->name[0];
    }
    if (snap_ok) state = next;
    known = snap_ok;
    int success = ok && json_object_is_type(ok, json_type_boolean) && out && json_object_is_type(out, json_type_string) &&
                  err && json_object_is_type(err, json_type_string) && known && json_object_get_boolean(ok) && code == 0;
    if (success) tell(0, _("%s completed."), child.command);
    else if (err && json_object_is_type(err, json_type_string) && json_object_get_string_len(err)) tell(1, "%s", json_object_get_string(err));
    else tell(1, _("%s failed; state may be unknown. Inspect the output before continuing."), child.command);
    json_object_put(reply);
    return success;
}
static int helper_log(const void *data, size_t len, void *arg)
{
    if (arg) {
        if (len > REPLY_MAX - helper.out_len) {
            log_text(_("Rescue helper reply exceeded the size limit; stopping it."));
            return -1;
        }
        /* The shared sink stores the bytes after this check. */
    } else {
        ui_log_feed(&output_log, data, len);
        output_pane.top = (int)output_log.count;
    }
    return 0;
}

struct helper_launch { enum helper_kind kind; char *const *argv; };
static int launch_helper(void *opaque)
{
    const struct helper_launch *launch = opaque;
    if (launch->kind == HELPER_TERMINAL) {
        if ((own_keyboard ? setenv("LOCACHY_KEYMAP_TABLE", RESCUE_KEYMAP, 1) :
                            unsetenv("LOCACHY_KEYMAP_TABLE")) < 0) return 126;
    } else signal(SIGPIPE, SIG_DFL);
    if (launch->kind == HELPER_KEYMAP) umask(0077);
    execv(launch->argv[0], launch->argv);
    dprintf(STDERR_FILENO, "rescue: %s: %s\n", launch->argv[0], strerror(errno));
    return 127;
}

static int start_helper(const char *command, const char *argument, const char *password)
{
    if (child.pid) return 0;
    int terminal = !strcmp(command, "nmtui") || !strcmp(command, "target-terminal");
    enum helper_kind kind = terminal ? HELPER_TERMINAL :
                            !strcmp(command, "reboot") || !strcmp(command, "poweroff") ? HELPER_POWER :
                            !strcmp(command, "keytable") ? HELPER_KEYMAP : HELPER_JSON;
    char *const power[] = { RESCUE_SYSTEMCTL, (char *)command, NULL };
    char *const keymap[] = { RESCUE_KEYTABLE, (char *)argument, RESCUE_KEYMAP, NULL };
    char *const command_argv[] = { RESCUE_HELPER, (char *)command, (char *)argument, NULL };
    char *const nmtui[] = { RESCUE_TERM, RESCUE_NMTUI, NULL };
    char *const target[] = { RESCUE_TERM, RESCUE_HELPER, "target-terminal", NULL };
    struct helper_launch launch = { kind, terminal ? (command[0] == 'n' ? nmtui : target) :
                                     kind == HELPER_POWER ? power : kind == HELPER_KEYMAP ? keymap : command_argv };
    struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + RESCUE_TIMEOUT_MS };
    size_t input_len = password ? strlen(password) : 0;
    child.kind = kind;
    if (kind == HELPER_JSON && !(child.reply = malloc(REPLY_MAX + 1))) goto fail;
    if (terminal && !windowed()) { textsel_clear(); pointer_release(); keys_release(); screen_release(); handed_screen = 1; }
    if (input_len) memcpy(child.input, password, input_len);
    struct base_child_spec spec = {
        .flags = BASE_CHILD_GROUP | (terminal ? 0 : BASE_CHILD_CLOSE_FDS | BASE_CHILD_DEFAULT_NULL),
        .input = input_len ? child.input : NULL, .input_len = input_len,
        .deadline = terminal ? NULL : &deadline, .grace_ms = RESCUE_KILL_MS,
        .entry = launch_helper, .entry_arg = &launch,
    };
    if (!terminal) {
        spec.err.feed = spec.out.feed = helper_log;
        if (child.reply) {
            spec.out.buf = spec.out.arg = child.reply;
            spec.out.cap = REPLY_MAX + 1;
        }
    }
    if (base_child_start(&helper, &spec) < 0) goto fail;
    child.pid = helper.pid;
    snprintf(child.command, sizeof child.command, "%s", command);
    if (terminal) { tell(0, "%s", argument); log_text(notice); }
    else {
        char line[384];
        snprintf(line, sizeof line, "> %s%s%s", command, argument ? " " : "", argument ? argument : "");
        log_text(line);
        tell(0, _("Running: %s (close requests stop it, then clean up)."), command);
    }
    return 1;
fail: {
    int error = errno;
    free(child.reply); child.reply = NULL;
    explicit_bzero(child.input, sizeof child.input);
    if (handed_screen) take_screen(0);
    tell(1, terminal ? _("Cannot start %s: %s") : _("Cannot start rescue helper (%s): %s"), command, strerror(error));
    return 0;
}
}

static void pump_child(void)
{
    if (!child.pid) return;
    struct pollfd fds[BASE_CHILD_POLL_MAX];
    size_t n = base_child_pollfds(&helper, fds, NULL);
    int ready = n ? poll(fds, (nfds_t)n, 0) : 0;
    if (ready < 0 && errno != EINTR) {
        log_text(strerror(errno));
        child.stopped = 1;
        base_child_terminate(&helper);
    }
    if (ready <= 0) n = 0;
    int rc = base_child_step(&helper, fds, n), error = errno;
    /* Snapshot the live descriptors without transferring ownership. */
    child.in = helper.fd[0]; child.out = helper.fd[1]; child.err = helper.fd[2];
    if (child.in < 0 && child.input[0]) {
        explicit_bzero(child.input, sizeof child.input);
        if (!child.stopped && helper.in_off != helper.spec.input_len && !helper.error) {
            log_text(_("Rescue helper did not accept the secret; stopping it."));
            child.stopped = 1;
            base_child_terminate(&helper);
        }
    }
    if (helper.phase == BC_DRAINING && helper.spec.deadline && !child.drain_limited) {
        int64_t limit = base_monotonic_ms() + RESCUE_KILL_MS;
        if (limit <= helper.deadline.at_ms) {
            helper.deadline.at_ms = limit;
            child.drain_limited = 1;
        }
    }
    if (!rc) return;
    /* Keep an unreapable process accounted for without blocking input. */
    if (!helper.reaped) {
        pid_t pid = waitpid(child.pid, &helper.status, WNOHANG);
        if (!pid || (pid < 0 && errno != ECHILD)) return;
        helper.reaped = 1;
    }
    base_child_close(&helper);
    if (rc < 0) {
        if (error == ETIMEDOUT)
            log_text(child.drain_limited ? _("A helper descendant kept its output open; the operation was not verified.") :
                                           _("Rescue helper timed out; stopping it. State must be checked again."));
        else if (error != ECANCELED) log_text(strerror(error));
    }
    if (output_log.used) ui_log_feed(&output_log, "\n", 1);
    enum helper_kind kind = child.kind;
    int cleanup = !strcmp(child.command, "cleanup"), failed = rc < 0 || child.stopped;
    int code = WIFEXITED(helper.status) ? WEXITSTATUS(helper.status) : -1, success = 0;
    if (kind == HELPER_POWER) {
        if (code != 0 || failed) tell(1, _("%s failed (status %d); the closed rescue session remains on screen."), child.command, code);
        else tell(0, "%s", _("Shutdown requested. Waiting for the live system."));
        log_text(notice);
    } else if (kind == HELPER_KEYMAP) {
        if (!failed && code == 0 && keys_layout_load(RESCUE_KEYMAP) == 0) {
            snprintf(keyboard, sizeof keyboard, "%s", next_keyboard); own_keyboard = 1;
            tell(0, _("Rescue keyboard layout: %s. F2 can show a passphrase to check it."), keyboard);
        } else tell(1, "%s", _("Keyboard layout was not changed; check keytable output."));
    } else if (kind == HELPER_TERMINAL) {
        if (handed_screen) take_screen(0);
        if (code != 0 || failed) { tell(1, _("%s failed (status %d); Rescue remains open."), child.command, code); log_text(notice); }
    } else {
        known = 0; notice_error = 0;
        if (!failed && helper.out_len) success = parse_reply(child.reply, helper.out_len, code);
        if (!success && !notice_error) tell(1, _("%s failed (status %d); state is not verified. Inspect the output."), child.command, code);
    }
    explicit_bzero(child.input, sizeof child.input);
    free(child.reply);
    child = (struct child){ .in = -1, .out = -1, .err = -1 };
    if (cleanup && exiting) {
        if (success && !strcmp(state.state, "closed") && !state.active) {
            say("rescue: session cleanup verified");
            if (boot_session && !signal_exit) {
                session_closed = 1; exiting = closed_selected = 0; wipe_secrets(); textsel_clear();
                rescue_app.list_sel = rescue_app.list_top = 0;
                rescue_app.focus = UI_FOCUS_LIST;
                tell(0, "%s", _("All rescue resources are closed. Choose what to do next."));
            } else done = 1;
        } else {
            exiting = 0;
            tell(1, "%s", _("Cleanup did not finish; Rescue remains open. Release busy resources and retry Exit."));
            log_text(notice); key_close_kept();
        }
    } else if (exiting) {
        if (!start_helper("cleanup", NULL, NULL)) { exiting = 0; key_close_kept(); }
    } else if (kind == HELPER_TERMINAL && !failed && code == 0) start_helper("status", NULL, NULL);
}
static void begin_exit(void)
{
    wipe_secrets(); textsel_clear(); key_close_kept();
    if (exiting) return;
    if (session_closed && !child.pid) { if (signal_exit) done = 1; return; }
    exiting = 1;
    if (child.pid) {
        ui_notice_set(&rescue_notice, THEME_ERROR, "%s", _("Stopping the current operation before session cleanup."));
        log_text(notice);
        child.stopped = 1;
        base_child_terminate(&helper);
        explicit_bzero(child.input, sizeof child.input);
    } else if (!start_helper("cleanup", NULL, NULL)) exiting = 0;
}
static void help_cb(void *arg)
{
    (void)arg;
    if (ui_help(rescue_app.help.title, rescue_app.help.lines) == ACT_QUIT) begin_exit();
}
static int modal_wait_cb(void *arg)
{
    (void)arg;
    if (interrupted) { interrupted = 0; signal_exit = 1; begin_exit(); return K_CLOSE; }
    pump_child();
    if (done || exiting) return K_CLOSE;
    int timeout = 500;
    size_t nf = child.pid ? base_child_pollfds(&helper, child_fds, &timeout) : 0;
    if (child.pid && helper.phase == BC_DONE) timeout = 20;
    int key = nf ? key_poll_many(child_fds, nf, timeout) : key_poll_timeout(-1, timeout);
    if (interrupted) { interrupted = 0; signal_exit = 1; begin_exit(); return K_CLOSE; }
    pump_child();
    return key;
}
static int secret_validate(const char *buf, void *arg)
{
    int min_chars = *(const int *)arg;
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)buf, *e = p + strlen(buf); p < e; n++) base_utf8_decode(&p, e);
    if (!buf[0]) { tell(1, "%s", _("A nonempty secret is required.")); return 0; }
    if (min_chars > 0 && (int)n < min_chars) { tell(1, _("The debug-link password needs at least %d characters."), min_chars); return 0; }
    return 1;
}

static void rescue_copy_notice(int status, const char *msg, void *arg)
{
    (void)arg;
    if (msg && *msg) textsel_copy_notice(status, msg, &rescue_notice);
}

/* Secret prompt with F2 reveal toggle; never passes secret bytes to textsel,
 * supports full SECRET_MAX length, and wipes buffers before returning. */
static int prompt_secret(const char *title, const char *subtitle, char *out, size_t size, int min_chars)
{
    char buf[SECRET_MAX + 1] = "", hint[LINE_MAXIMUM];
    static const struct ui_edit_spec spec = {
        .flags = UI_EDIT_PASSWORD | UI_EDIT_NO_COPY | UI_EDIT_RANGE | UI_EDIT_PASTE |
                 UI_EDIT_READLINE | UI_EDIT_SECRET_LINE,
        .notice = rescue_copy_notice,
    };
    snprintf(hint, sizeof hint, _("Keyboard: %s   F2 shows/hides the input so you can check the layout."), keyboard);
    struct ui_prompt p = {
        .bar_title = _("Rescue"), .title = title, .subtitle = subtitle, .hint = hint,
        .footer = _("Enter: submit   Esc: cancel   F2: show/hide"), .notice = notice,
        .edit = &spec, .reveal_f2 = 1, .validate = secret_validate, .on_help = help_cb,
        .arg = &min_chars, .modal = { .wait = modal_wait_cb },
    };
    textsel_clear();
    int r = ui_prompt_line(&p, buf, sizeof buf), ok = 0;
    if (r == UI_FORM_QUIT) begin_exit();
    else if (r == 1) { snprintf(out, size, "%s", buf); notice[0] = '\0'; ok = 1; }
    else tell(0, "%s", _("Cancelled; nothing was requested."));
    explicit_bzero(buf, sizeof buf);
    return ok;
}
static const char *pick_label_cb(int i, char *buf, size_t size, void *arg)
{
    if (!*(const int *)arg) {
        const struct device *d = &state.devices[i];
        char sz[64]; text_human_size(d->size, sz, sizeof sz);
        snprintf(buf, size, "%s | %s | %s | %s | UUID %s", d->path, sz, d->label, d->model, d->uuid);
        return buf;
    }
    const struct interface *v = &state.interfaces[i];
    snprintf(buf, size, "%s | %s | %s", v->name, v->address, v->carrier ? _("carrier present") : _("no carrier"));
    return buf;
}
struct keymap_pick_ctx { const char *quick; char typed[128]; };
static int keymap_key_cb(int key, int mods, int sel_item, void *arg)
{
    (void)mods;
    struct keymap_pick_ctx *ctx = arg;
    if (key == K_F1 + 1 || key == K_F1 + 2) { ctx->quick = key == K_F1 + 1 ? "us" : "jp"; return -1; }
    if (key == '\n' && sel_item < 0 && ctx->typed[0]) { ctx->quick = ctx->typed; return -1; }
    if (key == K_F1 + 3) {
        char custom[64] = "";
        int r = ui_prompt_ask(&(struct ui_prompt){ .bar_title = _("Rescue"), .on_help = help_cb,
                                                  .modal = { .wait = modal_wait_cb } },
                              _("Enter console or XKB layout name"), custom, sizeof custom, 0);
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
    int status_h = base_clamp(area.rows / 2, 3, 10);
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
    status_scroll = base_clamp(status_scroll, 0, nstatus > status_h - 1 ? nstatus - (status_h - 1) : 0);
    screen_fill(area.col, area.row, area.cols, 1, BAR);
    screen_text(area.col + 1, area.row, _("Rescue status (a: copy SSH   f: copy fingerprint)"), FG, BAR);
    ui_hit(area.col, area.row, area.cols, status_h + 1, HIT_STATUS);
    for (int i = 0; i < status_h - 1 && status_scroll + i < nstatus; i++)
        textsel_put(area.col + 2, area.row + 1 + i, status_lines[status_scroll + i], known ? FG : ERROR, BG);
    if (act_h < 2) return;
    screen_fill(area.col, act_y, area.cols, 1, focused ? ACCENT : BAR);
    screen_text(area.col + 1, act_y, _("Actions (Enter: run)"), focused ? ON_ACCENT : FG, focused ? ACCENT : BAR);
    int rows = act_h - 1, top = rescue_app.list_top, sel = rescue_app.list_sel;
    ui_scroll_to_entry(sel, NACTIONS, rows, &top, NULL);
    rescue_app.list_top = top;
    for (int i = 0; i < rows && top + i < NACTIONS; i++) {
        int k = top + i, on = k == sel && focused;
        char line[LINE_MAXIMUM];
        snprintf(line, sizeof line, "%s%s", _(actions[k]), k == A_EXIT && (child.pid || exiting) ? _(" (cleanup required)") : "");
        screen_fill(area.col, act_y + 1 + i, area.cols, 1, on ? BAR : BG);
        screen_text(area.col + 1, act_y + 1 + i, line, on ? ACCENT_TEXT : FG, on ? BAR : BG);
        ui_hit(area.col, act_y + 1 + i, area.cols, 1, UI_APP_HIT_LIST + i);
    }
}

static void closed_header(struct ui_rect area, void *arg)
{
    (void)arg;
    ui_put_fit(area.col + 2, area.row, _("Rescue session closed"), area.cols - 2, 0, ACCENT_TEXT, BG);
    if (area.rows > 2)
        ui_put_fit(area.col + 2, area.row + 2, _("The debug link is stopped and target filesystems are unmounted."),
                   area.cols - 2, 0, FG, BG);
}

static void closed_row(int i, struct ui_rect area, int selected, int focused, void *arg)
{
    (void)focused; (void)arg;
    const char *const items[] = { N_("Start a new rescue session"), N_("Reboot"), N_("Power off") };
    ui_put_fit(area.col + 2, area.row, _(items[i]), area.cols - 2, 1, selected ? ACCENT_TEXT : FG, selected ? BAR : BG);
}

static void rescue_post_paint(struct ui_app *app, void *arg)
{
    (void)app; (void)arg;
    if (!session_closed && !handed_screen) textsel_draw(ON_ACCENT, ACCENT);
}

static void sync_app(struct ui_app *app, void *arg)
{
    (void)arg;
    app->timeout_ms = 500;
    app->extra_fds = child_fds;
    app->nextra_fds = child.pid ? base_child_pollfds(&helper, child_fds, &app->timeout_ms) : 0;
    if (child.pid && helper.phase == BC_DONE) app->timeout_ms = 20;
    app->pane_visible = !session_closed && !handed_screen;
    app->draw_body = session_closed ? NULL : draw_body_cb;
    app->header_rows = session_closed ? 3 : 0;
    app->list_count = session_closed ? 3 : NACTIONS;
    if (session_closed && child.pid) app->list_sel = closed_selected;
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
        if (session_closed) return UI_APP_CONT;
        if (e->cancelled) { textsel_pointer(e, 0); return UI_APP_REDRAW; }
        if (e->wheel) {
            if (index == HIT_STATUS) status_scroll -= e->wheel * 3;
            else app->list_sel = base_clamp(app->list_sel - e->wheel, 0, NACTIONS - 1);
            return UI_APP_REDRAW;
        }
        return textsel_pointer_copy(e, index == HIT_STATUS, rescue_copy_notice, NULL) != TEXTSEL_NONE ?
               UI_APP_REDRAW : UI_APP_CONT;
    }
    if (ev == UI_APP_EV_BUTTON) { key = index; mods = 0; }
    else if (ev != UI_APP_EV_KEY && ev != UI_APP_EV_ACTIVATE) return UI_APP_CONT;
    if (session_closed) {
        if (child.pid) return UI_APP_CONT;
        int pick = ev == UI_APP_EV_ACTIVATE ? index : key == 'r' ? 0 : key == 'b' ? 1 : key == 'p' ? 2 :
                   key == ' ' ? app->list_sel : -1;
        if (pick < 0) return UI_APP_CONT;
        closed_selected = app->list_sel = pick;
        if (closed_selected) {
            int poweroff = closed_selected == 2;
            int ok = run_confirm_yes(poweroff ? _("Power off this computer?") : _("Reboot this computer?"),
                                     _("All rescue resources are closed."), _("Y: confirm"), _("N / Esc: cancel"));
            if (ok > 0) start_helper(poweroff ? "poweroff" : "reboot", NULL, NULL);
            else if (ok == 0) tell(0, "%s", _("Cancelled; the rescue session remains closed."));
        } else {
            session_closed = known = status_scroll = 0;
            app->list_sel = app->list_top = 0;
            ui_log_reset(&output_log);
            notice[0] = '\0';
            say("rescue: new session"); start_helper("status", NULL, NULL);
        }
        return done ? UI_APP_EXIT : UI_APP_REDRAW;
    }
    if (ev == UI_APP_EV_ACTIVATE || (app->focus == UI_FOCUS_LIST && (key == '\n' || key == ' '))) {
        int which = ev == UI_APP_EV_ACTIVATE ? index : app->list_sel;
        if (which == A_EXIT) begin_exit();
        else if (child.pid) tell(1, "%s", _("Wait for the current operation, or Exit to stop it and clean up."));
        else if (which == A_SCAN || which == A_STATUS) start_helper(which == A_SCAN ? "scan" : "status", NULL, NULL);
        else if (which == A_NETWORK) start_helper("nmtui", _("Network configuration (nmtui) is open. Exit it to return to Rescue."), NULL);
        else if (which == A_KEYMAP) {
            if (windowed()) {
                tell(0, "%s", _("In a Wayland window, change the keyboard layout in desktop settings; Rescue uses that window's keys."));
            } else {
                static char keymap_names[KEYMAPS_MAX][KEYMAP_NAME_MAX];
                static int nkeymap_names = -1;
                if (nkeymap_names < 0) {
                    const char *dir = getenv("LOCACHY_KEYMAPS_DIR");
                    nkeymap_names = keys_list_keymaps(dir && dir[0] ? dir : RESCUE_KBD_KEYMAPS, keymap_names, KEYMAPS_MAX - 1);
                    if (nkeymap_names < 0) nkeymap_names = 0;
                    int pos = 0;
                    while (pos < nkeymap_names && strcmp(keymap_names[pos], "us") < 0) pos++;
                    if (pos == nkeymap_names || strcmp(keymap_names[pos], "us")) {
                        memmove(keymap_names + pos + 1, keymap_names + pos, (size_t)(nkeymap_names - pos) * sizeof *keymap_names);
                        strcpy(keymap_names[pos], "us");
                        nkeymap_names++;
                    }
                }
                int init = 0, current = -1;
                const char *items[KEYMAPS_MAX];
                for (int i = 0; i < nkeymap_names; i++) {
                    items[i] = keymap_names[i];
                    if (!strcmp(items[i], keyboard)) init = current = i;
                }
                struct keymap_pick_ctx ctx = { 0 };
                struct ui_edit query;
                ui_edit_init(&query, NULL, ctx.typed, sizeof ctx.typed, NULL);
                int chosen = ui_pick_strings(&(struct ui_pick){
                    .bar_title = _("Rescue"),
                    .subtitle = _("Type to filter; F2: US   F3: Japanese JIS   F4: custom   Enter: apply   Esc: cancel"),
                    .query = &query, .filterable = 1, .show_back = 1, .current = &current,
                    .on_key = keymap_key_cb, .on_help = help_cb, .arg = &ctx, .modal = { .wait = modal_wait_cb },
                }, _("Keyboard layout"), items, nkeymap_names, init);
                if (chosen == UI_FORM_QUIT) begin_exit();
                else {
                    const char *pick = ctx.quick ? ctx.quick : chosen >= 0 ? items[chosen] : NULL;
                    for (int i = 0; !ctx.quick && chosen >= 0 && ctx.typed[0] && i < nkeymap_names; i++)
                        if (!strcmp(items[i], ctx.typed)) { pick = items[i]; break; }
                    if (!pick) tell(0, "%s", _("Cancelled; nothing was requested."));
                    else if (!pick[0] || strspn(pick, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-,.+") != strlen(pick))
                        tell(1, "%s", _("Enter a standard console or XKB layout name."));
                    else {
                        snprintf(next_keyboard, sizeof next_keyboard, "%s", pick);
                        unlink(RESCUE_KEYMAP_TMP);
                        start_helper("keytable", next_keyboard, NULL);
                    }
                }
            }
        } else if (!known) tell(1, "%s", _("State is not verified. Rescan or inspect status first."));
        else if (which == A_CLOSE || which == A_STOP_LINK)
            start_helper(which == A_CLOSE ? "close-target" : "stop-link", NULL, NULL);
        else if (which == A_UNLOCK || which == A_START_LINK) {
            int link = which == A_START_LINK, chosen = -1, count = link ? state.ninterfaces : state.ndevices;
            if (link ? state.active : strcmp(state.state, "closed") != 0)
                tell(1, "%s", link ? _("The debug link is already active. Stop it before selecting another interface.") :
                                     _("Close the current target before selecting another."));
            else if (!count)
                tell(1, "%s", link ? _("No eligible wired interface was found. Rescan after attaching one.") :
                                     _("No encrypted target was found. Rescan after attaching its disk."));
            else {
                int r = ui_pick_run(&(struct ui_pick){
                    .bar_title = _("Rescue"), .title = link ? _("Choose the dedicated wired debug interface") :
                                                               _("Choose the encrypted target (read-only unlock)"),
                    .count = count, .filterable = 1, .show_back = 1, .label = pick_label_cb,
                    .on_help = help_cb, .arg = &link, .modal = { .wait = modal_wait_cb },
                }, &chosen);
                count = link ? state.ninterfaces : state.ndevices;
                if (r == UI_FORM_QUIT) begin_exit();
                else if (r != 1 || chosen < 0 || chosen >= count) tell(0, "%s", _("Cancelled; nothing was requested."));
                else {
                    char pending[256];
                    snprintf(pending, sizeof pending, "%s", link ? state.interfaces[chosen].name : state.devices[chosen].path);
                    notice[0] = '\0';
                    if (!link) {
                        if (prompt_secret(_("Disk passphrase (read-only unlock)"), pending, secret, sizeof secret, 0)) {
                            start_helper("unlock-readonly", pending, secret); wipe_secrets();
                        }
                    } else for (;;) {
                        if (!prompt_secret(_("New debug-link password (at least 12 characters)"), pending, first_secret, sizeof first_secret, 12) ||
                            !prompt_secret(_("Repeat the debug-link password"), pending, secret, sizeof secret, 0)) { wipe_secrets(); break; }
                        if (!strcmp(secret, first_secret)) { start_helper("start-link", pending, secret); wipe_secrets(); break; }
                        wipe_secrets();
                        tell(1, "%s", _("The passwords did not match. Set the debug-link password again."));
                    }
                }
            }
        } else if (which == A_REPAIR) {
            if (state.repair_blocked)
                tell(1, _("Repair is blocked: %s"), state.esp_reason[0] ? state.esp_reason : _("the target ESP is not uniquely identified"));
            else if (strcmp(state.state, "readonly")) tell(1, "%s", _("First unlock and inspect the target read-only."));
            else {
                char body[768];
                snprintf(body, sizeof body, "%s | UUID %s\n\n%s\n%s", state.device, state.uuid,
                         _("The read-only target will close and reopen read/write."),
                         _("The next screen asks for the disk passphrase again. Y explicitly authorizes writes."));
                int ok = run_confirm_yes(_("Enable write repairs on this target?"), body, _("Y: enable repair"), _("N: cancel"));
                if (ok == 0) tell(0, "%s", _("Cancelled; nothing was requested."));
                else if (ok > 0) {
                    notice[0] = '\0';
                    if (prompt_secret(_("Disk passphrase (confirmed write repair)"), state.device, secret, sizeof secret, 0)) {
                        start_helper("enable-repair", "--confirm", secret); wipe_secrets();
                    }
                }
            }
        } else if (which == A_TERMINAL) {
            if (strcmp(state.state, "readwrite")) tell(1, "%s", _("Target terminal requires explicitly enabled read/write repair."));
            else start_helper("target-terminal", _("Target terminal is open. Exit it to return to Rescue."), NULL);
        }
        if (handed_screen) { app->dirty = 0; return UI_APP_CONT; }
        return done ? UI_APP_EXIT : UI_APP_REDRAW;
    }
    int act = key_list_action(key, mods), plain = !(mods & (KEYS_ALT | KEYS_META | KEYS_CTRL));
    if (ev == UI_APP_EV_BUTTON && key == K_F1) { help_cb(NULL); return done ? UI_APP_EXIT : UI_APP_REDRAW; }
    if (act == ACT_COPY || (plain && (key == 'a' || key == 'f'))) {
        if (act != ACT_COPY && key == 'a' && known && state.active && ssh[0]) textsel_copy_to_notice(0, ssh, &rescue_notice);
        else if (act != ACT_COPY && key == 'f' && known && state.fingerprint[0]) textsel_copy_to_notice(0, state.fingerprint, &rescue_notice);
        else {
            char *t = textsel_get();
            if (t && t[0]) textsel_copy_to_notice(0, t, &rescue_notice);
            else tell(0, "%s", _("Select status or output text with the pointer; a copies SSH, f copies the fingerprint."));
            free(t);
        }
        return UI_APP_REDRAW;
    }
    if (key == K_PGUP || key == K_PGDN) { ui_pane_key(&output_pane, key, mods); return UI_APP_REDRAW; }
    if (app->focus == UI_FOCUS_LIST) {
        if (key == K_UP || key == K_DOWN || key == K_BOL || key == K_EOL) {
            app->list_sel = base_clamp(key == K_BOL ? 0 : key == K_EOL ? NACTIONS - 1 : app->list_sel + (key == K_UP ? -1 : 1), 0, NACTIONS - 1);
            return UI_APP_REDRAW;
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
    base_language_reload();
    if (ui_log_init(&output_log, &(struct ui_log_spec){
            .max_lines = LOG_MAX, .max_line = LINE_MAXIMUM - 1,
            .flags = UI_LOG_CR_RECORD | UI_LOG_SANITIZE,
        }, NULL) < 0) {
        fprintf(stderr, "rescue: output log: %s\n", strerror(errno));
        restore();
        return 1;
    }
    if (!take_screen(1)) { fprintf(stderr, "rescue: no screen to use\n"); ui_log_dispose(&output_log); restore(); return 1; }
    const char *layout_name = keys_layout_name("console");
    snprintf(keyboard, sizeof keyboard, "%s", windowed() ? _("desktop window layout") : layout_name ? layout_name : "us");
    say("rescue: started"); start_helper("status", NULL, NULL);
    output_pane.line = output_line_cb; output_pane.put = textsel_put;
    rescue_app = (struct ui_app){
        .bar_title = _("Rescue"), .single_click_activate = 1,
        .draw_body = draw_body_cb, .draw_row = closed_row, .draw_header = closed_header, .wheel_moves_sel = 1,
        .pane = &output_pane, .pane_min_rows = 5, .pane_pct = 38,
        .focus = UI_FOCUS_LIST, .notice_buf = &rescue_notice, .help = { _("Rescue keys"), rescue_keys },
        .on_tick = rescue_on_tick, .on_event = rescue_on_event, .on_quit = rescue_on_quit,
        .on_sync = sync_app, .post_paint = rescue_post_paint,
    };
    ui_app_run(&rescue_app);
    ui_log_dispose(&output_log);
    wipe_secrets(); textsel_clear();
    pointer_release(); keys_release(); screen_release();
    keys_leds(0); restore();
    return 0;
}
