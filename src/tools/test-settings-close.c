/* Settings' window close (K_CLOSE), run by test-interaction-regressions.sh.
 * It leaves as q does, also under a package, repositories or boot image
 * job: those are system jobs (locachy-jobs), asked for here and run by the
 * service, which go on without settings; a new run of settings finds the
 * ones that have not ended and follows them again. A question that reads
 * the close is cancelled as Esc cancels it. The queue is a double
 * (jobs-double.h); the screen and the keys are the test's own.
 * Build with -ffunction-sections -fdata-sections -Wl,--gc-sections. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static char fake_term_bin[256] = "/usr/local/bin/term";
#define TERM_BIN fake_term_bin
#define main settings_main
static void settings_signal_programs(const char *comm_name, int sig) { (void)comm_name; (void)sig; }
#define base_signal_programs settings_signal_programs
#include "../progs/settings.c"
#undef base_signal_programs
#include "../base/fontmatch.c" /* without FreeType: fontconfig is not asked */
#include "i18n-stub.h"
#include "jobs-double.h"
/* The base library's conf_read, conf_update and base_valid_app_name; rc.conf
 * itself is this test's (rc_read, rc_set, rc_update below). */
#define rc_read fixture_unused_rc_read
#define rc_set fixture_unused_rc_set
#define rc_update fixture_unused_rc_update
#define conf_write_atomic fixture_unused_conf_write_atomic
#include "../base/rc.c"
#undef conf_write_atomic
#undef rc_update
#undef rc_set
#undef rc_read
#include "../base/text.c"
#include "../base/ui.c" /* the line editor, the scroll, the hit areas */
/* Linked with the base library: what settings names of keys.c, monitors.c,
 * open.c, theme.c, screen.c and tty-backend.c is this test's, so none of
 * those (and what they bring) comes in beside the doubles above; none of
 * these runs here. */
int keys_keyboards(struct keys_keyboard *out, int max) { (void)out; (void)max; return 0; }
int keys_last_name(char *out, size_t size) { if (size) out[0] = '\0'; return -1; }
void keys_name_any(int on) { (void)on; }
int keys_open(void) { return 0; }
void keys_reload(void) {}
int keys_set_keyboard(const char *id, const char *keymap) { (void)id; (void)keymap; return -1; }
const char *keys_layout_name(const char *field) { (void)field; return "us"; }
int monitor_conf(const char *name, struct monitor_conf *out) { (void)name; (void)out; return 0; }
int monitor_modes(const char *connector, struct monitor_mode *out, int max) { (void)connector; (void)out; (void)max; return -1; }
int monitor_panel_transform(const char *connector) { (void)connector; return -1; }
int monitor_transform(const char *connector) { (void)connector; return 0; }
void monitor_identity_sysfs(const char *connector, struct monitor_identity *out) { (void)connector; memset(out, 0, sizeof *out); }
int monitor_profiles_select(const struct monitor_identity *connected, int n) { (void)connected; (void)n; return -1; }
int open_rules(char types[][OPEN_TYPE], char values[][OPEN_NAME], int max) { (void)types; (void)values; (void)max; return 0; }
void open_user_dirs(char *home, size_t hsize, char *dirs, size_t dsize) { if (hsize) home[0] = '\0'; if (dsize) dirs[0] = '\0'; }
int open_host(const char *name) { (void)name; return 0; }
void open_label(const char *name, const char *type, char *label, size_t size) { (void)type; snprintf(label, size, "%s", name ? name : ""); }
int screen_open(const char *font_path) { (void)font_path; return -1; }
int theme_apply_desktop(void) { return 0; }
int theme_parse_accent(const char *value, uint32_t *rgb) { (void)value; (void)rgb; return -1; }
int theme_publish_appearance(void) { return 0; }
void theme_resolve(const struct theme_config *config, struct theme_palette *palette) { (void)config; memset(palette, 0, sizeof *palette); }
void tty_backend_maybe_sudo(int argc, char **argv) { (void)argc; (void)argv; }
uint32_t keys_table_sym(const char *name) { (void)name; return 0; }
const char *clipboard_error(int status) { (void)status; return "unavailable"; }
int keys_modifiers(void) { return 0; }
const char *keys_text(void) { return NULL; } /* absent: K_TEXT types nothing */
const struct pointer_event *pointer_last(void) { static const struct pointer_event none; return &none; }
void screen_cursor(int shape) { (void)shape; }
int screen_is_extended(void) { return 0; }
int screen_output_current(void) { return 0; }
void screen_cells(int *w, int *h, int *top) { if (w) *w = 0; if (h) *h = 0; if (top) *top = 0; }
void screen_fill_px(int x, int y, int w, int h, uint32_t rgb) { (void)x; (void)y; (void)w; (void)h; (void)rgb; }
int screen_list_cards(struct screen_card_info *out, int max) { (void)out; (void)max; return 0; }
int clipboard_get(int primary, int *fd, size_t *size) { (void)primary; (void)fd; (void)size; return -1; }
int clipboard_set(int primary, const void *text, size_t size) { (void)primary; (void)text; (void)size; return -1; }
int base_app_action(const char *action, const char *name, char *why, size_t size) { (void)action; (void)name; (void)why; (void)size; return -1; }
int base_brightness_get(int *cur, int *max_val) { (void)cur; (void)max_val; return -1; }
int base_brightness_set(int target, int max_ref) { (void)target; (void)max_ref; return -1; }
int base_brightness_restore(void) { return 0; }
int files_pick(const char *dir, const char *keep, const char *type, const char *what, char *out, size_t size)
{ (void)dir; (void)keep; (void)type; (void)what; (void)out; (void)size; return 0; }
int files_close_asked(void) { return 0; }
int auth_start(struct auth *a, const char *service, const char *user, int what)
{ (void)a; (void)service; (void)user; (void)what; return -1; }
int auth_read(struct auth *a) { (void)a; return 0; }
int auth_answer(struct auth *a, const char *text) { (void)a; (void)text; return -1; }
void auth_stop(struct auth *a) { (void)a; }
#undef main

static int kept, unanswered;
static const int *keys_in;
static int poll_key;

void key_close_kept(void) { kept += unanswered; unanswered = 0; } /* as the window's: only a close that was read */
int key_get(void) { unanswered |= *keys_in == K_CLOSE; return *keys_in++; }
void say(const char *fmt, ...) { (void)fmt; }
int rc_set(const char *name, const char *value) { (void)name; (void)value; return 0; }

/* One transaction: every change through rc_set. */
int rc_update(const struct conf_change *changes, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        if (rc_set(changes[i].name, changes[i].value) < 0) return -1;
    }
    return 0;
}

/* Whole files outside rc.conf: none is written by these rows. */
int conf_write_atomic(const char *path, const void *data, size_t length, mode_t mode)
{
    (void)data;
    (void)length;
    (void)mode;
    fprintf(stderr, "unexpected write of %s\n", path);
    abort();
}
int rc_read(void (*fn)(const char *, const char *, void *), void *arg) { (void)fn; (void)arg; return 0; }
int monitor_internal(const char *name) { (void)name; return 0; }
int monitor_profiles_connected(struct monitor_identity *out, int max) { (void)out; (void)max; abort(); }
int monitor_profiles_save(const struct monitor_profile_entry *entries, int n) { (void)entries; (void)n; abort(); }
double uptime(void) { static double t; return t += 10; }
int screen_cols(void) { return 100; }
int screen_rows(void) { return 30; }
int screen_char_cells(uint32_t cp) { return cp ? 1 : 0; }
void screen_fill(int x, int y, int w, int h, uint32_t color) { (void)x; (void)y; (void)w; (void)h; (void)color; }
void screen_text(int x, int y, const char *text, uint32_t fg, uint32_t bg)
{ (void)x; (void)y; (void)text; (void)fg; (void)bg; }
void screen_flush(void) {}
void screen_bar(const char *title, const char *ime) { (void)title; (void)ime; abort(); }
int key_poll_timeout(int fd, int timeout) { (void)fd; (void)timeout; abort(); }
int key_poll_many(struct pollfd *extra, size_t count, int timeout) {
    if (poll_key) { int k = poll_key; poll_key = 0; return k; }
    poll(extra, (nfds_t)count, timeout > 50 ? 50 : timeout);
    return 0;
}
int screen_rescale(void) { abort(); }
int open_candidates(const char *type, char names[][OPEN_NAME], int max) { (void)type; (void)names; (void)max; abort(); }
int open_set_rule(const char *type, const char *value) { (void)type; (void)value; abort(); }
int open_containers(char names[][OPEN_NAME], int max) { (void)names; (void)max; abort(); }
int base_call(char *const argv[]) { (void)argv; abort(); }

int main(void)
{
    /* No job: the close is q's. */
    assert(close_read('q') == 0 && !closing);
    unanswered = 1;
    assert(close_read(K_CLOSE) == 1 && closing && kept == 0);
    puts("PASS with no job running the close leaves at once, as q does");

    /* A package transaction: asked of the queue, which runs it; the close
     * leaves at once and asks nothing of the job. */
    closing = 0;
    jobs_double_ended = 0;
    start_pkg_job("install", "tailscale");
    assert(pkg_job == 7001 && !strcmp(jobs_double_last, "pkg-install tailscale"));
    unanswered = 1;
    assert(close_read(K_CLOSE) && closing && kept == 0);
    poll_settings_jobs(&pkg_job);
    assert(pkg_job == 7001); /* still running: it is the queue's, not the window's */
    closing = 0;
    unanswered = 1;
    assert(ui_app_step(&settings_ui, K_CLOSE, 0) == UI_APP_QUIT && kept == 0 && pkg_job == 7001);
    puts("PASS a package job does not hold the close: settings leaves, the job is the queue's");

    /* The kinds settings asks for, with their arguments. */
    start_pkg_job("kernel", "select linux-zen");
    assert(!strcmp(jobs_double_last, "kernel-select linux-zen"));
    start_pkg_job("kernel", "headers on");
    assert(!strcmp(jobs_double_last, "kernel-headers on"));
    start_pkg_job("swap", "python-dlib python-dlib-cuda");
    assert(!strcmp(jobs_double_last, "pkg-swap python-dlib python-dlib-cuda"));
    start_pkg_job("remove", "tor lyrebird-proxy");
    assert(!strcmp(jobs_double_last, "pkg-remove tor lyrebird-proxy"));
    selected = SR_MIRRORS;
    assert(setting_dispatch('\n') && !repos_job && strstr(notice, "package job is still running"));
    pkg_job = 0;
    repo_on[1] = 1;
    setting_commit(setting_spec(SR_REPO), 1, 1);
    assert(repos_job && !strcmp(jobs_double_last, "repos-set extra=off") && !strcmp(repos_what, "extra=off"));
    assert(setting_dispatch('\n') && strstr(notice, "repositories' job is still running"));
    repos_job = 0;
    assert(setting_dispatch('\n'));
    assert(repos_job && !strcmp(jobs_double_last, "repos-rank") && !strcmp(repos_what, "rank"));
    selected = SR_KEYRING;
    repos_job = 0;
    assert(setting_dispatch('\n'));
    assert(repos_job && !strcmp(jobs_double_last, "repos-keyring") && !strcmp(repos_what, "keyring"));
    selected = SR_BOOT_IMAGE;
    assert(setting_dispatch('\n'));
    assert(boot_job && !strcmp(jobs_double_last, "boot") && strstr(notice, "Making the boot image"));
    int first_boot = boot_job;
    assert(setting_dispatch('\n'));
    assert(boot_job != first_boot && !strcmp(jobs_double_last, "boot"));
    puts("PASS package, kernel, repositories and repeated boot requests register separate jobs");
    pkg_job = repos_job = boot_job = tpm_job = 0;
    jobs_double_mine[0] = (struct jobs_row){ .id = 7101, .kind = "tpm-pending", .state = "running" };
    jobs_double_mine[1] = (struct jobs_row){ .id = 7102, .kind = "secure-boot", .state = "queued" };
    jobs_double_nmine = 2;
    adopt_jobs();
    assert(tpm_job == 7101);
    closing = 0;
    assert(close_read(K_CLOSE) && closing);
    puts("PASS settings adopts active TPM jobs before queued Secure Boot and closes without cancelling them");

    /* A new run of settings: the queue's jobs it asked for that have not
     * ended are followed again; once they end, it says how. */
    pkg_job = repos_job = boot_job = tpm_job = 0;
    pkg_action[0] = pkg_name[0] = repos_what[0] = '\0';
    jobs_double_mine[0] = (struct jobs_row){ .id = 7001, .kind = "pkg-install", .state = "running", .args = "tailscale" };
    jobs_double_mine[1] = (struct jobs_row){ .id = 7006, .kind = "repos-set", .state = "queued", .args = "extra=off" };
    jobs_double_mine[2] = (struct jobs_row){ .id = 7008, .kind = "boot", .state = "done" };
    jobs_double_nmine = 3;
    adopt_jobs();
    assert(pkg_job == 7001 && !strcmp(pkg_action, "install") && !strcmp(pkg_name, "tailscale"));
    assert(repos_job == 7006 && !strcmp(repos_what, "extra=off") && !boot_job); /* the boot image's has ended */
    jobs_double_ended = 1;
    poll_settings_jobs(&pkg_job);
    assert(!pkg_job && strstr(notice, "installed"));
    pkg_job = repos_job = boot_job = tpm_job = 0;
    repos_what[0] = '\0';
    jobs_double_ended = 0;
    jobs_double_mine[0] = (struct jobs_row){ .id = 7009, .kind = "repos-keyring", .state = "running" };
    jobs_double_nmine = 1;
    adopt_jobs();
    assert(repos_job == 7009 && !strcmp(repos_what, "keyring"));
    jobs_double_ended = 1;
    poll_settings_jobs(&repos_job);
    assert(!repos_job && strstr(notice, "Package keyring rebuilt and verified."));
    puts("PASS reopened, settings follows the jobs it asked for again, and says how they ended");

    /* A question that reads the close: cancelled as Esc, under a job too. */
    closing = kept = unanswered = 0;
    jobs_double_ended = 0;
    start_pkg_job("remove", "tailscale");
    char text[64] = "abc";
    keys_in = (const int[]){ 'x', K_CLOSE };
    assert(ui_prompt_ask(&settings_prompt, "Name: ", text, sizeof text, 0) == UI_FORM_QUIT && closing && kept == 0);
    puts("PASS a question cancelled by the close: due at once, under a job too");

    /* Wayland window mode: in_term spawns TERM_BIN directly (no base_call) with
     * title set and readiness/request descriptors stripped, waits via pidfd, and
     * terminates the child session if K_CLOSE arrives. */
    char tdir[] = "/tmp/settings-interm-XXXXXX", env_out[300];
    assert(mkdtemp(tdir));
    snprintf(fake_term_bin, sizeof fake_term_bin, "%s/term", tdir);
    snprintf(env_out, sizeof env_out, "%s/env", tdir);
    FILE *tf = fopen(fake_term_bin, "w");
    assert(tf && fprintf(tf, "#!/bin/sh\n"
                         "printf 'title=%%s ready=%%s req=%%s args=%%s\\n' "
                         "\"${LOCACHY_WINDOW_TITLE:-}\" \"${LOCACHY_WINDOW_READY_FD:-none}\" "
                         "\"${LOCACHY_REQUEST_FD:-none}\" \"$*\" >'%s'\n"
                         "case \"${LOCACHY_WINDOW_APP_ID:-}\" in settings-terminal-*) ;; *) exit 44 ;; esac\n"
                         "[ \"$1\" = sleep ] && exec sleep 10\n"
                         "[ \"$1\" = fail ] && exit 9\n"
                         "exit 0\n", env_out) > 0 && fclose(tf) == 0 && chmod(fake_term_bin, 0755) == 0);
    closing = poll_key = 0;
    setenv("LOCACHY_BACKEND", "wayland", 1);
    setenv("LOCACHY_WINDOW_READY_FD", "9", 1);
    setenv("LOCACHY_REQUEST_FD", "10", 1);
    setenv("LOCACHY_WINDOW_APP_ID", "window-settings-1", 1);
    char *const ok_cmd[] = { "/usr/bin/nmtui", NULL };
    assert(in_term(ok_cmd) == 0);
    char got_env[256] = "";
    tf = fopen(env_out, "r");
    assert(tf && fgets(got_env, sizeof got_env, tf) && fclose(tf) == 0);
    assert(!strcmp(got_env, "title=nmtui ready=none req=none args=/usr/bin/nmtui\n"));
    char *const fail_cmd[] = { "fail", NULL };
    assert(in_term(fail_cmd) == 9);
    poll_key = K_CLOSE;
    char *const sleep_cmd[] = { "sleep", NULL };
    (void)in_term(sleep_cmd);
    assert(closing);
    unsetenv("LOCACHY_BACKEND");
    unsetenv("LOCACHY_WINDOW_READY_FD");
    unsetenv("LOCACHY_REQUEST_FD");
    unsetenv("LOCACHY_WINDOW_APP_ID");
    unlink(env_out);
    unlink(fake_term_bin);
    rmdir(tdir);
    puts("PASS Wayland window in_term: spawns term with clean env, returns exit status, terminates child on K_CLOSE");
    puts("settings: the window's close passed.");
    return 0;
}
