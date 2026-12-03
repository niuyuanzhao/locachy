/* Settings' GPU selection, extended display, paired devices, compute node,
 * and Maintenance Windows rows. Includes ../progs/settings.c with doubles,
 * following test-settings-optional.c.
 * Build with -ffunction-sections -fdata-sections -Wl,--gc-sections. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static char fake_vm_conf_dir[256] = "/tmp/nonexistent-vm-conf";
static char fake_vm_disks_dir[256] = "/tmp/nonexistent-vm-disks";
static char fake_vm_run_dir[256] = "/tmp/nonexistent-vm-run";
#define VM_CONF_DIR fake_vm_conf_dir
#define VM_DISKS_DIR fake_vm_disks_dir
#define VM_APPS_RUN_DIR fake_vm_run_dir
#define SETTINGS_COMMAND_OUTPUT
#define SETTINGS_SSH_ADMIN
#define SETTINGS_COMPUTE_RUN
int settings_access(const char *path, int mode);
int settings_kill(pid_t pid, int sig);
struct passwd *settings_getpwuid(uid_t uid);
#define access settings_access
#define kill settings_kill
#define getpwuid settings_getpwuid
#define main settings_main
#include "../progs/settings.c"
#undef main
#undef getpwuid
#undef kill
#undef access
#include "../base/fontmatch.c"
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
int monitor_conf(const char *name, struct monitor_conf *out) { (void)name; (void)out; return -1; }
int monitor_modes(const char *connector, struct monitor_mode *out, int max) { (void)connector; (void)out; (void)max; return -1; }
void monitor_identity_sysfs(const char *connector, struct monitor_identity *out) { (void)connector; memset(out, 0, sizeof *out); }
int monitor_profiles_select(const struct monitor_identity *connected, int n) { (void)connected; (void)n; return -1; }
int open_rules(char types[][OPEN_TYPE], char values[][OPEN_NAME], int max) { (void)types; (void)values; (void)max; return 0; }
void open_user_dirs(char *home, size_t hsize, char *dirs, size_t dsize) { if (hsize) home[0] = '\0'; if (dsize) dirs[0] = '\0'; }
int screen_open(const char *font_path) { (void)font_path; return -1; }
int theme_apply_desktop(void) { return 0; }
int theme_parse_accent(const char *value, uint32_t *rgb) { (void)value; (void)rgb; return -1; }
int theme_publish_appearance(void) { return 0; }
void theme_resolve(const struct theme_config *config, struct theme_palette *palette) { (void)config; memset(palette, 0, sizeof *palette); }
void tty_backend_maybe_sudo(int argc, char **argv) { (void)argc; (void)argv; }
uint32_t keys_table_sym(const char *name) { (void)name; return 0; }
const char *clipboard_error(int status) { (void)status; return "unavailable"; }
const char *keys_text(void) { return NULL; } /* absent: K_TEXT types nothing */
const struct pointer_event *pointer_last(void) { static const struct pointer_event none; return &none; }
void screen_cursor(int shape) { (void)shape; }
int screen_is_extended(void) { return 0; }
int screen_output_current(void) { return 0; }
void screen_cells(int *w, int *h, int *top) { if (w) *w = 0; if (h) *h = 0; if (top) *top = 0; }
void screen_fill_px(int x, int y, int w, int h, uint32_t rgb) { (void)x; (void)y; (void)w; (void)h; (void)rgb; }
int clipboard_get(int primary, int *fd, size_t *size) { (void)primary; (void)fd; (void)size; return -1; }
int base_brightness_get(int *cur, int *max_val) { (void)cur; (void)max_val; return -1; }
int base_brightness_set(int target, int max_ref) { (void)target; (void)max_ref; return -1; }
int base_brightness_restore(void) { return 0; }

/* A managed desktop app (base_app_action, process 1's control channel): the test's answer. */
static int fake_winmaint_app;
static char app_last[64];
int base_app_action(const char *action, const char *name, char *why, size_t size)
{
    snprintf(app_last, sizeof app_last, "%s %s", action, name);
    snprintf(why, size, "%s", "no desktop session in tests");
    return fake_winmaint_app ? 0 : -1;
}

static int reloads, fail_rc;
static char rc_name[32][64], rc_value[32][256];
static int rc_count;
static int fake_pair_installed, fake_winmaint_installed, fake_gpu_unlock_installed;
static int fake_nvidia_installed = 1, fake_compute_installed = 1, fake_winiso_installed = 1;
static int fake_ssh_installed = 1;
static const char *fake_winiso_win_path = "";
static const char *fake_winiso_virtio_path = "";
static int ssh_reload_calls, ssh_regen_calls, ssh_keys_add_calls, ssh_keys_remove_calls;
static int ssh_admin_fail_next;
static char ssh_last_user[64], ssh_last_added[256], ssh_last_removed[16];
static char fake_ssh_keys_list[2048];
static char fake_ssh_host_fp[128];
static const char *fake_pair_output = "";
static const char *fake_winmaint_status = "";
static const char *fake_graphics_status = "";
static const char *fake_nvidia_status = "";
static const char *fake_gpu_power_status = "";
static int fake_gpu_power_installed = 1;
static const char *fake_compute_status = "";
static const char *fake_storage_status = "";
static const char *fake_compute_ssh_config = "";
static const char *fake_compute_exec_err = "";
static int fake_compute_exec_rc;
/* While set: env reset, remove and set refused with it, as locachy-compute
 * refuses them while the instance runs; env stop clears it and makes the
 * status fake_compute_status_stopped (when set). */
static const char *fake_compute_refusal = "";
static const char *fake_compute_status_stopped;
static int compute_exec_calls;
static char compute_exec_last[512];
static char compute_exec_log[1024]; /* every call's arguments after the program, ';' between calls */
static int clip_calls;
static char clip_last[256];
static int term_calls, term_status;
static char term_last[512];
static struct screen_card_info fake_cards[4];
static int nfake_cards;
static int fake_keys[256];
static int nfake_keys, fake_key_pos;
static int capture_storage_form;
static char storage_form_text[4096];

static void push_keys_str(const char *s, int trailing_key)
{
    nfake_keys = fake_key_pos = 0;
    for (size_t i = 0; s && s[i] && nfake_keys < 255; i++) {
        fake_keys[nfake_keys++] = (unsigned char)s[i];
    }
    if (trailing_key && nfake_keys < 256) {
        fake_keys[nfake_keys++] = trailing_key;
    }
}

void key_close_kept(void) {}
int key_get(void)
{
    assert(fake_key_pos < nfake_keys);
    return fake_keys[fake_key_pos++];
}
/* The last key's modifiers as keys.c gives them: a control code (Ctrl+C is
 * 3, Ctrl+U 21) with Ctrl held, but Tab, Enter and Backspace, keys of their
 * own; key_action takes 3 as ACT_COPY only so. */
int keys_modifiers(void)
{
    int key = fake_key_pos > 0 ? fake_keys[fake_key_pos - 1] : 0;
    return key > 0 && key <= 26 && key != '\t' && key != '\n' && key != '\r' && key != '\b' ? KEYS_CTRL : 0;
}
void say(const char *fmt, ...) { (void)fmt; }

struct passwd *settings_getpwuid(uid_t uid)
{
    static struct passwd pw = { .pw_name = "testuser", .pw_uid = 1000, .pw_gid = 1000 };
    return uid == 1000 ? &pw : NULL;
}

static int ssh_admin_run(char *const argv[], const char *stdin_text, char *out, size_t out_size)
{
    if (out && out_size > 0) out[0] = '\0';
    assert(argv[0] && strcmp(argv[0], SSH_ADMIN_CMD) == 0 && argv[1]);
    if (ssh_admin_fail_next) {
        ssh_admin_fail_next = 0;
        if (out && out_size > 0) snprintf(out, out_size, "simulated ssh admin error");
        return 1;
    }
    if (strcmp(argv[1], "--reload") == 0) {
        ssh_reload_calls++;
        return 0;
    }
    if (strcmp(argv[1], "--keys-list") == 0) {
        assert(argv[2]);
        snprintf(ssh_last_user, sizeof ssh_last_user, "%s", argv[2]);
        if (out && out_size > 0) snprintf(out, out_size, "%s", fake_ssh_keys_list);
        return 0;
    }
    if (strcmp(argv[1], "--keys-add") == 0) {
        assert(argv[2] && stdin_text);
        ssh_keys_add_calls++;
        snprintf(ssh_last_user, sizeof ssh_last_user, "%s", argv[2]);
        snprintf(ssh_last_added, sizeof ssh_last_added, "%s", stdin_text);
        if (strstr(stdin_text, "ssh-ed25519") == NULL && strstr(stdin_text, "ssh-rsa") == NULL) {
            if (out && out_size > 0) snprintf(out, out_size, "expected a valid SSH public key");
            return 1;
        }
        size_t cur = strlen(fake_ssh_keys_list);
        int next_idx = 1;
        for (const char *p = fake_ssh_keys_list; *p; p++) {
            if (*p == '\n') next_idx++;
        }
        snprintf(fake_ssh_keys_list + cur, sizeof fake_ssh_keys_list - cur,
                 "%d\tssh-ed25519\tSHA256:addedkey%d\tuser@host\n", next_idx, next_idx);
        if (out && out_size > 0) snprintf(out, out_size, "SHA256:addedkey%d", next_idx);
        return 0;
    }
    if (strcmp(argv[1], "--keys-remove") == 0) {
        assert(argv[2] && argv[3]);
        ssh_keys_remove_calls++;
        snprintf(ssh_last_user, sizeof ssh_last_user, "%s", argv[2]);
        snprintf(ssh_last_removed, sizeof ssh_last_removed, "%s", argv[3]);
        char kept[sizeof fake_ssh_keys_list] = "";
        int target = atoi(argv[3]);
        char copy[sizeof fake_ssh_keys_list];
        snprintf(copy, sizeof copy, "%s", fake_ssh_keys_list);
        char *save = NULL;
        int new_idx = 1;
        for (char *ln = strtok_r(copy, "\n", &save); ln; ln = strtok_r(NULL, "\n", &save)) {
            int cur_idx = atoi(ln);
            if (cur_idx == target) continue;
            char *tab = strchr(ln, '\t');
            if (!tab) continue;
            size_t klen = strlen(kept);
            snprintf(kept + klen, sizeof kept - klen, "%d%s\n", new_idx++, tab);
        }
        snprintf(fake_ssh_keys_list, sizeof fake_ssh_keys_list, "%s", kept);
        return 0;
    }
    if (strcmp(argv[1], "--host-key-fingerprint") == 0) {
        if (out && out_size > 0) snprintf(out, out_size, "%s", fake_ssh_host_fp);
        return 0;
    }
    if (strcmp(argv[1], "--host-key-regen") == 0) {
        ssh_regen_calls++;
        snprintf(fake_ssh_host_fp, sizeof fake_ssh_host_fp, "SHA256:regenfp%d", ssh_regen_calls);
        if (out && out_size > 0) snprintf(out, out_size, "%s", fake_ssh_host_fp);
        return 0;
    }
    return 1;
}

static int compute_exec(char *const argv[], char *out, size_t out_size)
{
    if (out && out_size > 0) out[0] = '\0';
    compute_exec_last[0] = '\0';
    for (int i = 0; argv[i]; i++) {
        size_t len = strlen(compute_exec_last);
        snprintf(compute_exec_last + len, sizeof compute_exec_last - len, "%s%s", len ? " " : "", argv[i]);
    }
    compute_exec_calls++;
    size_t loglen = strlen(compute_exec_log);
    snprintf(compute_exec_log + loglen, sizeof compute_exec_log - loglen, "%s%s", loglen ? ";" : "",
             compute_exec_last + strlen(argv[0]) + (argv[1] ? 1 : 0));
    if (argv[1] && strcmp(argv[1], "env") == 0 && argv[2] && argv[3] && strcmp(argv[2], "stop") == 0) {
        fake_compute_refusal = "";
        if (fake_compute_status_stopped) fake_compute_status = fake_compute_status_stopped;
    } else if (argv[1] && strcmp(argv[1], "env") == 0 && argv[2] && fake_compute_refusal[0] &&
               (!strcmp(argv[2], "reset") || !strcmp(argv[2], "remove") || !strcmp(argv[2], "set"))) {
        if (out && out_size > 0) snprintf(out, out_size, "%s", fake_compute_refusal);
        return 1;
    } else if (argv[1] && strcmp(argv[1], "ssh-config") == 0) {
        if (fake_compute_exec_rc == 0) {
            if (out && out_size > 0) snprintf(out, out_size, "%s", fake_compute_ssh_config);
        } else if (fake_compute_exec_err[0]) {
            if (out && out_size > 0) snprintf(out, out_size, "%s", fake_compute_exec_err);
        }
    } else if (argv[1] && strcmp(argv[1], "job") == 0 && argv[2] && strcmp(argv[2], "log") == 0) {
        if (out && out_size > 0) snprintf(out, out_size, "epoch 1 loss=0.42\n");
    }
    return fake_compute_exec_rc;
}

int clipboard_set(int primary, const void *text, size_t size)
{
    (void)primary;
    clip_calls++;
    size_t n = size < sizeof clip_last - 1 ? size : sizeof clip_last - 1;
    memcpy(clip_last, text, n);
    clip_last[n] = '\0';
    return 0;
}

int screen_list_cards(struct screen_card_info *out, int max)
{
    int n = nfake_cards < max ? nfake_cards : max;
    if (n > 0) memcpy(out, fake_cards, (size_t)n * sizeof *out);
    return n;
}

static void command_output(char *const argv[], char *buf, size_t size)
{
    buf[0] = '\0';
    if (argv[0] && strcmp(argv[0], LOCACHY_PAIR) == 0 && argv[1] && strcmp(argv[1], "list") == 0 &&
        argv[2] && strcmp(argv[2], "--machine") == 0 && argv[3] == NULL) {
        snprintf(buf, size, "%s", fake_pair_output);
    }
    if (argv[0] && strcmp(argv[0], LOCACHY_WINMAINT) == 0 && argv[1] && strcmp(argv[1], "status") == 0 &&
        argv[2] && strcmp(argv[2], "--json") == 0 && argv[3] == NULL) {
        snprintf(buf, size, "%s", fake_winmaint_status);
    }
    if (argv[0] && strcmp(argv[0], GPU_GRAPHICS_HELPER) == 0 && argv[1] && strcmp(argv[1], "status") == 0 &&
        argv[2] && strcmp(argv[2], "--tsv") == 0 && argv[3] == NULL) {
        snprintf(buf, size, "%s", fake_graphics_status);
    }
    if (argv[0] && strcmp(argv[0], LOCACHY_NVIDIA) == 0 && argv[1] && strcmp(argv[1], "status") == 0 &&
        argv[2] && strcmp(argv[2], "--tsv") == 0 && argv[3] == NULL) {
        snprintf(buf, size, "%s", fake_nvidia_status);
    }
    if (argv[0] && strcmp(argv[0], LOCACHY_COMPUTE) == 0 && argv[1] && strcmp(argv[1], "status") == 0 &&
        argv[2] && strcmp(argv[2], "--tsv") == 0 && argv[3] == NULL) {
        snprintf(buf, size, "%s", fake_compute_status);
    }
    if (argv[0] && strcmp(argv[0], LOCACHY_STORAGE) == 0 && argv[1] && strcmp(argv[1], "status") == 0 &&
        argv[2] && strcmp(argv[2], "--json") == 0 && argv[3] == NULL) {
        snprintf(buf, size, "%s", fake_storage_status);
    }
    if (argv[0] && strcmp(argv[0], LOCACHY_GPU_POWER) == 0 && argv[1] && strcmp(argv[1], "status") == 0 &&
        argv[2] && strcmp(argv[2], "--json") == 0 && argv[3] == NULL) {
        snprintf(buf, size, "%s", fake_gpu_power_status);
    }
    if (argv[0] && strcmp(argv[0], LOCACHY_WINISO) == 0 && argv[1] && strcmp(argv[1], "languages") == 0 &&
        argv[2] && strcmp(argv[2], "--tsv") == 0 && !argv[3]) {
        /* As locachy-winiso prints its table: tag, then the language's name. */
        snprintf(buf, size, "en-US\tEnglish (United States)\nzh-CN\tChinese (Simplified)\nja-JP\tJapanese\n");
    }
    if (argv[0] && strcmp(argv[0], LOCACHY_WINISO) == 0 && argv[1] && strcmp(argv[1], "path") == 0 && argv[2]) {
        if (strcmp(argv[2], "windows") == 0) snprintf(buf, size, "%s", fake_winiso_win_path);
        else if (strcmp(argv[2], "virtio-win") == 0) snprintf(buf, size, "%s", fake_winiso_virtio_path);
    }
}

int rc_set(const char *name, const char *value)
{
    if (fail_rc) return -1;
    int i = 0;
    while (i < rc_count && strcmp(rc_name[i], name) != 0) i++;
    if (!value) {
        if (i < rc_count) {
            for (int k = i; k + 1 < rc_count; k++) {
                memcpy(rc_name[k], rc_name[k + 1], sizeof rc_name[k]);
                memcpy(rc_value[k], rc_value[k + 1], sizeof rc_value[k]);
            }
            rc_count--;
        }
        return 0;
    }
    if (i == rc_count) {
        assert(rc_count < 32);
        snprintf(rc_name[rc_count++], sizeof rc_name[0], "%s", name);
    }
    snprintf(rc_value[i], sizeof rc_value[i], "%s", value);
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

/* One transaction: every change, or (fail_rc) none. */
int rc_update(const struct conf_change *changes, size_t count)
{
    if (fail_rc) return -1;
    for (size_t i = 0; i < count; i++) rc_set(changes[i].name, changes[i].value);
    return 0;
}

static void (*volatile rc_callback)(const char *, const char *, void *);

int rc_read(void (*fn)(const char *, const char *, void *), void *arg)
{
    rc_callback = fn;
    for (int i = 0; i < rc_count; i++) rc_callback(rc_name[i], rc_value[i], arg);
    return 0;
}

static const char *test_rc(const char *name)
{
    for (int i = 0; i < rc_count; i++) {
        if (strcmp(rc_name[i], name) == 0) return rc_value[i];
    }
    return NULL;
}

int settings_access(const char *path, int mode)
{
    if (strcmp(path, LOCACHY_PAIR) == 0) {
        if (fake_pair_installed) return 0;
        errno = ENOENT;
        return -1;
    }
    if (strcmp(path, LOCACHY_WINMAINT) == 0) {
        if (fake_winmaint_installed) return 0;
        errno = ENOENT;
        return -1;
    }
    if (strcmp(path, GPU_UNLOCK_DOC) == 0) {
        if (fake_gpu_unlock_installed) return 0;
        errno = ENOENT;
        return -1;
    }
    if (strcmp(path, SSH_ADMIN_CMD) == 0) {
        if (fake_ssh_installed) return 0;
        errno = ENOENT;
        return -1;
    }
    if (strcmp(path, LOCACHY_NVIDIA) == 0) {
        if (fake_nvidia_installed) return 0;
        errno = ENOENT;
        return -1;
    }
    if (strcmp(path, LOCACHY_STORAGE) == 0) return 0;
    if (strcmp(path, LOCACHY_COMPUTE) == 0) {
        if (fake_compute_installed) return 0;
        errno = ENOENT;
        return -1;
    }
    if (strcmp(path, LOCACHY_GPU_POWER) == 0) {
        if (fake_gpu_power_installed) return 0;
        errno = ENOENT;
        return -1;
    }
    if (strcmp(path, LOCACHY_WINISO) == 0) {
        if (fake_winiso_installed) return 0;
        errno = ENOENT;
        return -1;
    }
    return access(path, mode);
}

int settings_kill(pid_t pid, int sig)
{
    assert(pid == 1 && sig == SIGHUP);
    reloads++;
    return 0;
}

int base_call(char *const argv[])
{
    assert(argv[0] && strcmp(argv[0], TERM_BIN) == 0);
    term_last[0] = '\0';
    for (int i = 1; argv[i]; i++) {
        size_t len = strlen(term_last);
        snprintf(term_last + len, sizeof term_last - len, "%s%s", len ? " " : "", argv[i]);
    }
    term_calls++;
    return term_status;
}

int monitor_internal(const char *name) { (void)name; return 0; }
int monitor_profiles_connected(struct monitor_identity *out, int max) { (void)out; (void)max; abort(); }
int monitor_profiles_save(const struct monitor_profile_entry *entries, int n) { (void)entries; (void)n; abort(); }
double uptime(void) { static double t; return t += 10; }
int screen_cols(void) { return 100; }
int screen_rows(void) { return 30; }
int screen_char_cells(uint32_t cp) { return cp ? 1 : 0; }
void screen_fill(int x, int y, int w, int h, uint32_t color) { (void)x; (void)y; (void)w; (void)h; (void)color; }
void screen_text(int x, int y, const char *text, uint32_t fg, uint32_t bg)
{
    (void)x; (void)y; (void)fg; (void)bg;
    if (capture_storage_form) {
        size_t len = strlen(storage_form_text);
        snprintf(storage_form_text + len, sizeof storage_form_text - len, "%s\n", text);
    }
}
void screen_flush(void) {}
void screen_bar(const char *title, const char *ime) { (void)title; (void)ime; }
int key_poll_timeout(int fd, int timeout) { (void)fd; (void)timeout; abort(); }
int key_poll_many(struct pollfd *extra, size_t count, int timeout) { (void)extra; (void)count; (void)timeout; abort(); }
int screen_rescale(void) { abort(); }
int open_candidates(const char *type, char names[][OPEN_NAME], int max) { (void)type; (void)names; (void)max; abort(); }
int open_set_rule(const char *type, const char *value) { (void)type; (void)value; abort(); }
int open_containers(char names[][OPEN_NAME], int max) { (void)names; (void)max; abort(); }
int open_host(const char *name) { (void)name; return 0; }
void open_label(const char *name, const char *type, char *label, size_t size)
{ (void)type; snprintf(label, size, "%s", name ? name : ""); }
const char *keys_layout_name(const char *field) { (void)field; return "us"; }

int main(void)
{
    char line[512];
    char tmpdir[] = "/tmp/locachy-settings-feat-XXXXXX";
    assert(mkdtemp(tmpdir) != NULL);
    snprintf(fake_vm_conf_dir, sizeof fake_vm_conf_dir, "%s/containers", tmpdir);
    snprintf(fake_vm_disks_dir, sizeof fake_vm_disks_dir, "%s/vm-disks", tmpdir);
    snprintf(fake_vm_run_dir, sizeof fake_vm_run_dir, "%s/apps-run", tmpdir);
    mkdir(fake_vm_conf_dir, 0755);
    mkdir(fake_vm_disks_dir, 0755);
    mkdir(fake_vm_run_dir, 0755);

    /* 1. Category coverage: every setting index appears exactly once. */
    int counted[512] = { 0 };
    int total = num_hw_items();
    assert(total < 512);
    for (int c = 0; c < NCATS; c++) {
        nentries = 0;
        category_entries(c);
        for (int k = 0; k < nentries; k++) {
            if (entries[k].idx >= 0 && entries[k].idx < total) counted[entries[k].idx]++;
        }
    }
    for (int i = 0; i < total; i++) assert(counted[i] == 1);
    assert(category_of(display_card_index()) == CAT_INPUT);
    assert(category_of(extd_card_index()) == CAT_INPUT);
    assert(category_of(extd_tb_shared_index()) == CAT_INPUT);
    assert(category_of(extd_paired_only_index()) == CAT_INPUT);
    assert(category_of(paired_devices_index()) == CAT_DEVICES);
    assert(category_of(compute_index()) == CAT_COMPUTE);
    assert(category_of(winmaint_index()) == CAT_COMPUTE);
    puts("PASS category placement and unique index chain for all new rows");

    /* 2. Display GPU and Extended display GPU selectors. */
    nfake_cards = 0;
    selected = display_card_index();
    adjust(+1);
    assert(strstr(notice, "no DRM cards found") && reloads == 0);

    nfake_cards = 2;
    snprintf(fake_cards[0].name, sizeof fake_cards[0].name, "card0");
    snprintf(fake_cards[0].driver, sizeof fake_cards[0].driver, "i915");
    snprintf(fake_cards[0].pci, sizeof fake_cards[0].pci, "0000:00:02.0");
    fake_cards[0].connected_outputs = 1;
    snprintf(fake_cards[1].name, sizeof fake_cards[1].name, "card1");
    snprintf(fake_cards[1].driver, sizeof fake_cards[1].driver, "nvidia");
    snprintf(fake_cards[1].pci, sizeof fake_cards[1].pci, "0000:01:00.0");
    fake_cards[1].connected_outputs = 0;

    item_text(display_card_index(), line, sizeof line);
    assert(strstr(line, "Display GPU") && strstr(line, "< auto >"));
    adjust(+1);
    assert(!strcmp(display_card_cfg, "card0") && test_rc("display_card") && !strcmp(test_rc("display_card"), "card0"));
    assert(reloads == 0); /* takes effect on next start */
    item_text(display_card_index(), line, sizeof line);
    assert(strstr(line, "< card0 (i915) >"));
    adjust(+1);
    assert(!strcmp(display_card_cfg, "card1") && !strcmp(test_rc("display_card"), "card1"));
    adjust(+1);
    assert(!strcmp(display_card_cfg, "auto") && !strcmp(test_rc("display_card"), "auto"));

    on_rc("extdisplay_card", "i915", NULL);
    item_text(extd_card_index(), line, sizeof line);
    assert(strstr(line, "Extended display GPU") && strstr(line, "< i915 (card0) >"));
    selected = extd_card_index();
    adjust(+1);
    assert(!strcmp(extdisplay_card_cfg, "card1") && !strcmp(test_rc("extdisplay_card"), "card1"));
    adjust(-1);
    assert(!strcmp(extdisplay_card_cfg, "card0") && !strcmp(test_rc("extdisplay_card"), "card0"));
    puts("PASS display_card and extdisplay_card cycle auto and sysfs DRM cards");

    /* 3. extdisplay_tb_shared (cycles auto/on/off + queues tb-sync) and extdisplay_paired_only. */
    selected = extd_tb_shared_index();
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    adjust(+1);
    assert(extd_tb_shared == 1 && test_rc("extdisplay_tb_shared") && !strcmp(test_rc("extdisplay_tb_shared"), "1"));
    assert(tb_sync_job != 0 && !strcmp(jobs_double_last, "tb-sync"));
    item_text(extd_tb_shared_index(), line, sizeof line);
    assert(strstr(line, "< on >") && strstr(line, "working..."));
    jobs_double_ended = 1;
    tb_sync_check();
    assert(tb_sync_job == 0 && strstr(notice, "Thunderbolt filter updated"));

    adjust(+1);
    assert(extd_tb_shared == 0 && !strcmp(test_rc("extdisplay_tb_shared"), "0") && !strcmp(jobs_double_last, "tb-sync"));
    tb_sync_check();
    adjust(+1);
    assert(extd_tb_shared == -1 && test_rc("extdisplay_tb_shared") == NULL && !strcmp(jobs_double_last, "tb-sync"));
    tb_sync_check();

    selected = extd_paired_only_index();
    assert(!extd_paired_only);
    adjust(+1);
    assert(extd_paired_only == 1 && test_rc("extdisplay_paired_only") && !strcmp(test_rc("extdisplay_paired_only"), "1"));
    adjust(-1);
    assert(extd_paired_only == 0 && !strcmp(test_rc("extdisplay_paired_only"), "0"));
    puts("PASS extdisplay_tb_shared triggers tb-sync and extdisplay_paired_only toggles cleanly");

    /* 4. Paired devices: count parsing + terminal launch (no secrets). */
    fake_pair_installed = 0;
    load_paired_peers();
    assert(paired_peers_count == -1);
    item_text(paired_devices_index(), line, sizeof line);
    assert(strstr(line, "Paired devices") && strstr(line, "Manage"));
    manage_paired_devices();
    assert(term_calls == 0 && strstr(notice, "locachy-pair is not installed"));

    fake_pair_installed = 1;
    fake_pair_output = "0123456789abcdef\tWork Mac\textdisplay,compute\t2026-11-23T00:00:00Z\taabbccdd\n"
                       "fedcba9876543210\tStudio\tcompute\t2026-11-23T01:00:00Z\t11223344\n";
    load_paired_peers();
    assert(paired_peers_count == 2);
    item_text(paired_devices_index(), line, sizeof line);
    assert(strstr(line, "2 paired"));
    assert(enter_row(paired_devices_index()));
    manage_paired_devices();
    assert(term_calls == 1 && strstr(term_last, "/usr/bin/sudo " LOCACHY_PAIR " list"));
    assert(!strstr(term_last, "psk") && !strstr(notice, "psk"));
    puts("PASS paired devices parses list --machine count and opens terminal with sudo locachy-pair list");

    /* 4b. Dedicated 5-row SSH Server (sshd) section under CAT_NETWORK, cleanly
     * separated from Tailscale (3 rows). */
    assert(cl_index() == ts_index() + 3);
    assert(category_of(ssh_index()) == CAT_NETWORK);
    assert(category_of(ssh_index() + 4) == CAT_NETWORK);
    nentries = 0;
    category_entries(CAT_NETWORK);
    int ts_title_k = -1, ssh_title_k = -1, ts_rows = 0, ssh_rows = 0;
    for (int k = 0; k < nentries; k++) {
        if (entries[k].idx == E_TITLE && strcmp(entries[k].text, "Tailscale") == 0) ts_title_k = k;
        if (entries[k].idx == E_TITLE && strcmp(entries[k].text, "SSH Server (sshd)") == 0) ssh_title_k = k;
        if (entries[k].idx >= ts_index() && entries[k].idx < ts_index() + 3) ts_rows++;
        if (entries[k].idx >= ssh_index() && entries[k].idx < ssh_index() + 5) ssh_rows++;
    }
    assert(ts_title_k >= 0 && entries[ts_title_k + 4].idx == E_GAP &&
           ssh_title_k == ts_title_k + 5 && ts_rows == 3 && ssh_rows == 5);
    assert(!enter_row(ssh_index()) && enter_row(ssh_index() + 1) && !enter_row(ssh_index() + 2) &&
           enter_row(ssh_index() + 3) && enter_row(ssh_index() + 4));

    /* Row 0: SSH server (sshd) mode cycling: Off -> Tailscale only -> LAN & Tailscale -> Off. */
    selected = ssh_index();
    reloads = ssh_reload_calls = 0;
    tailscale_enabled = 0;
    tor_on = 0;
    ssh_service_on = ssh_listen_lan = 0;
    item_text(selected, line, sizeof line);
    assert(strstr(line, "SSH server (sshd)") && strstr(line, "< Off >"));

    fail_rc = 1;
    adjust(+1);
    assert(!ssh_service_on && !test_rc("service_tailnet_ssh") && reloads == 0 && ssh_reload_calls == 0);
    fail_rc = 0;

    adjust(+1); /* Off -> Tailscale only (even while Tailscale is off: fail-closed note shown) */
    assert(ssh_service_on == 1 && ssh_listen_lan == 0 && ssh_mode_value() == 1);
    assert(!strcmp(test_rc("service_tailnet_ssh"), TAILNET_SSH_SERVICE));
    assert(!strcmp(test_rc("ssh_listen"), "tailscale"));
    assert(!test_rc("service_compute") && reloads == 1 && ssh_reload_calls == 1);
    assert(strstr(notice, "Tailscale is off"));
    item_text(selected, line, sizeof line);
    assert(strstr(line, "< Tailscale only >") && strstr(line, "(Tailscale is off)"));

    tor_on = 1;
    tailscale_enabled = 1;
    item_text(selected, line, sizeof line);
    assert(strstr(line, "< Tailscale only >") && !strstr(line, "(Tailscale is off)") &&
           strstr(line, "(blocked while Tor is on)"));

    adjust(+1); /* Tailscale only -> LAN & Tailscale */
    assert(ssh_service_on == 1 && ssh_listen_lan == 1 && ssh_mode_value() == 2);
    assert(!strcmp(test_rc("service_tailnet_ssh"), TAILNET_SSH_SERVICE));
    assert(!strcmp(test_rc("ssh_listen"), "lan"));
    assert(reloads == 2 && ssh_reload_calls == 2 && strstr(notice, "blocked while Tor is on"));
    item_text(selected, line, sizeof line);
    assert(strstr(line, "< LAN & Tailscale >") && strstr(line, "(blocked while Tor is on)"));
    tor_on = 0;
    item_text(selected, line, sizeof line);
    assert(strstr(line, "< LAN & Tailscale >") && !strstr(line, "blocked while Tor"));

    adjust(+1); /* LAN & Tailscale -> Off */
    assert(ssh_service_on == 0 && ssh_mode_value() == 0 && !test_rc("service_tailnet_ssh"));
    assert(reloads == 3 && ssh_reload_calls == 3);
    adjust(-1); /* Off -> LAN & Tailscale via Left */
    assert(ssh_service_on == 1 && ssh_listen_lan == 1 && ssh_mode_value() == 2);
    adjust(-1); /* LAN & Tailscale -> Tailscale only */
    assert(ssh_service_on == 1 && ssh_listen_lan == 0 && ssh_mode_value() == 1);
    adjust(-1); /* Tailscale only -> Off */
    assert(ssh_service_on == 0 && ssh_mode_value() == 0);
    on_rc("service_tailnet_ssh", TAILNET_SSH_SERVICE, NULL);
    on_rc("ssh_listen", "lan", NULL);
    assert(ssh_service_on == 1 && ssh_listen_lan == 1 && ssh_mode_value() == 2);
    on_rc("ssh_listen", "tailscale", NULL);
    assert(ssh_listen_lan == 0 && ssh_mode_value() == 1);
    on_rc("service_tailnet_ssh", "", NULL);
    assert(ssh_service_on == 0 && ssh_mode_value() == 0);

    /* Row 1: sshd port validation and persistence. */
    selected = ssh_index() + 1;
    assert(ssh_port == 22);
    item_text(selected, line, sizeof line);
    assert(strstr(line, "sshd port") && strstr(line, "22   (Enter)"));
    int reloads_before_port = ssh_reload_calls;
    push_keys_str("\x15" "0", '\n'); /* Ctrl+U then "0" -> rejected */
    ssh_edit_port_row();
    assert(ssh_port == 22 && !test_rc("ssh_port") && strstr(notice, "Invalid sshd port") &&
           ssh_reload_calls == reloads_before_port);
    push_keys_str("\x15" "70000", '\n');
    ssh_edit_port_row();
    assert(ssh_port == 22 && !test_rc("ssh_port") && strstr(notice, "Invalid sshd port"));
    push_keys_str("\x15" "abc", '\n');
    ssh_edit_port_row();
    assert(ssh_port == 22 && !test_rc("ssh_port") && strstr(notice, "Invalid sshd port"));
    push_keys_str("\x15" "2222", '\n');
    ssh_edit_port_row();
    assert(ssh_port == 2222 && test_rc("ssh_port") && !strcmp(test_rc("ssh_port"), "2222") &&
           ssh_reload_calls == reloads_before_port + 1);
    item_text(selected, line, sizeof line);
    assert(strstr(line, "2222   (Enter)"));
    on_rc("ssh_port", "22", NULL);
    assert(ssh_port == 22);
    on_rc("ssh_port", "99999", NULL);
    assert(ssh_port == 22);

    /* Row 2: sshd password login toggle. */
    selected = ssh_index() + 2;
    assert(ssh_password == 0);
    item_text(selected, line, sizeof line);
    assert(strstr(line, "sshd password login") && strstr(line, "[OFF]"));
    int reloads_before_pw = ssh_reload_calls;
    adjust(+1);
    assert(ssh_password == 1 && !strcmp(test_rc("ssh_password"), "1") &&
           ssh_reload_calls == reloads_before_pw + 1 && strstr(notice, "root login stays disabled"));
    item_text(selected, line, sizeof line);
    assert(strstr(line, "[ON ]"));
    adjust(+1);
    assert(ssh_password == 0 && !strcmp(test_rc("ssh_password"), "0") &&
           ssh_reload_calls == reloads_before_pw + 2 && strstr(notice, "public key only"));
    on_rc("ssh_password", "1", NULL);
    assert(ssh_password == 1);
    on_rc("ssh_password", "0", NULL);
    assert(ssh_password == 0);

    /* Row 3: sshd AuthorizedKeys count, modal add, and double-Delete remove. */
    fake_ssh_installed = 1;
    fake_ssh_keys_list[0] = '\0';
    nssh_keys = -1;
    item_text(ssh_index() + 3, line, sizeof line);
    assert(nssh_keys == 0 && strstr(line, "sshd AuthorizedKeys") && strstr(line, "0 keys   (Enter)"));
    /* Open modal, move down to "[ + Add public key ]" (row 3), paste an ed25519 key, then Esc back. */
    nfake_keys = fake_key_pos = 0;
    fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = '\n';
    const char *sample_key = "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIMockKeyData user@host";
    for (size_t i = 0; sample_key[i]; i++) fake_keys[nfake_keys++] = (unsigned char)sample_key[i];
    fake_keys[nfake_keys++] = '\n';
    fake_keys[nfake_keys++] = 27; /* Esc back */
    manage_ssh_authorized_keys();
    assert(fake_key_pos == nfake_keys);
    assert(ssh_keys_add_calls == 1 && !strcmp(ssh_last_user, "testuser") && strstr(ssh_last_added, "ssh-ed25519"));
    assert(nssh_keys == 1 && !strcmp(ssh_keys[0].type, "ssh-ed25519") &&
           !strcmp(ssh_keys[0].fingerprint, "SHA256:addedkey1"));
    item_text(ssh_index() + 3, line, sizeof line);
    assert(strstr(line, "1 key   (Enter)"));
    /* Open modal, move down to key 1 (row 4), press Delete twice to remove, then q (cancel) back. */
    nfake_keys = fake_key_pos = 0;
    fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = K_DEL;
    fake_keys[nfake_keys++] = K_DEL;
    fake_keys[nfake_keys++] = 'q';
    manage_ssh_authorized_keys();
    assert(fake_key_pos == nfake_keys);
    assert(ssh_keys_remove_calls == 1 && !strcmp(ssh_last_removed, "1") && nssh_keys == 0);
    item_text(ssh_index() + 3, line, sizeof line);
    assert(strstr(line, "0 keys   (Enter)"));

    /* Row 4: sshd host key fingerprint display + two-Enter regen + reset on cursor move. */
    fake_ssh_host_fp[0] = '\0';
    ssh_host_fp_loaded = 0;
    ssh_hostkey_regen_asked = 0;
    item_text(ssh_index() + 4, line, sizeof line);
    assert(strstr(line, "sshd host key") && strstr(line, "not generated yet   (Enter: generate)"));
    snprintf(fake_ssh_host_fp, sizeof fake_ssh_host_fp, "SHA256:initialhostfp");
    load_ssh_host_fp();
    item_text(ssh_index() + 4, line, sizeof line);
    assert(strstr(line, "SHA256:initialhostfp   (Enter: regenerate)"));
    /* First Enter asks confirmation; cursor move clears confirmation. */
    selected = ssh_index() + 4;
    ssh_regen_calls = 0;
    ssh_regen_host_key_row();
    assert(ssh_hostkey_regen_asked == 1 && ssh_regen_calls == 0 && strstr(notice, "Enter again"));
    nentries = 0;
    category_entries(CAT_NETWORK);
    page_move(-1);
    assert(selected == ssh_index() + 3 && ssh_hostkey_regen_asked == 0);
    /* A failed regeneration keeps the fingerprint and clears the confirmation. */
    selected = ssh_index() + 4;
    ssh_regen_host_key_row();
    ssh_admin_fail_next = 1;
    ssh_regen_host_key_row();
    assert(ssh_regen_calls == 0 && ssh_hostkey_regen_asked == 0 && strstr(notice, "Cannot regenerate sshd host key"));
    assert(!strcmp(ssh_host_fp, "SHA256:initialhostfp"));
    /* Two consecutive Enters regenerate and update cached fingerprint. */
    selected = ssh_index() + 4;
    ssh_regen_host_key_row();
    assert(ssh_hostkey_regen_asked == 1 && ssh_regen_calls == 0);
    ssh_regen_host_key_row();
    assert(ssh_hostkey_regen_asked == 0 && ssh_regen_calls == 1 &&
           !strcmp(ssh_host_fp, "SHA256:regenfp1") && strstr(notice, "known_hosts"));
    item_text(ssh_index() + 4, line, sizeof line);
    assert(strstr(line, "SHA256:regenfp1   (Enter: regenerate)"));
    /* Verify sshd row hints are non-empty and match actions. */
    char ssh_hint[256];
    row_hint_text(ssh_index() + 1, ssh_hint, sizeof ssh_hint);
    assert(strstr(ssh_hint, "port"));
    row_hint_text(ssh_index() + 3, ssh_hint, sizeof ssh_hint);
    assert(strstr(ssh_hint, "AuthorizedKeys"));
    row_hint_text(ssh_index() + 4, ssh_hint, sizeof ssh_hint);
    assert(strstr(ssh_hint, "host key"));
    puts("PASS dedicated 5-row SSH Server (sshd) section: mode, port, password, AuthorizedKeys, host key");

    /* 5. Compute node rows: service_compute (SIGHUP), compute_bind_tb (tb-sync), compute_gpu. */
    reloads = 0;
    selected = compute_index();
    adjust(+1);
    assert(compute_on == 1 && test_rc("service_compute") && !strcmp(test_rc("service_compute"), COMPUTE_SERVICE));
    assert(reloads == 1);
    adjust(-1);
    assert(compute_on == 0 && test_rc("service_compute") == NULL && reloads == 2);

    selected = compute_index() + 1;
    jobs_double_last[0] = '\0';
    adjust(+1);
    assert(compute_bind_tb == 1 && !strcmp(test_rc("compute_bind_tb"), "1") && !strcmp(jobs_double_last, "tb-sync"));
    tb_sync_check();

    selected = compute_index() + 2;
    assert(compute_gpu == 1);
    adjust(+1);
    assert(compute_gpu == 0 && !strcmp(test_rc("compute_gpu"), "0"));
    adjust(+1);
    assert(compute_gpu == 1 && !strcmp(test_rc("compute_gpu"), "1"));
    on_rc("compute_gpu", "0", NULL);
    assert(compute_gpu == 0);
    on_rc("compute_gpu", "", NULL);
    assert(compute_gpu == 1);

    /* Compute status TSV parsing, 6-row rendering, SSH config viewer + clipboard copy, and Compute Node Manager TUI. */
    assert(category_of(compute_index() + 3) == CAT_COMPUTE &&
           category_of(compute_index() + 4) == CAT_COMPUTE &&
           category_of(compute_index() + 5) == CAT_COMPUTE);
    assert(enter_row(compute_index() + 3) && enter_row(compute_index() + 4) && enter_row(compute_index() + 5));
    fake_compute_status =
        "meta\tservice_enabled\t1\n"
        "meta\tdaemon_running\t1\n"
        "meta\tport\t27184\n"
        "meta\tbind_tb\t1\n"
        "meta\tgpu_enabled\t1\n"
        "meta\tstorage_volume\tdata\n"
        "meta\tstorage_mounted\t1\n"
        "meta\tstorage_nosuid\t1\n"
        "meta\tstorage_base\t/srv/storage/data/locachy-compute\n"
        "meta\tstorage_free\t536870912000\n"
        "meta\tstorage_total\t1073741824000\n"
        "meta\tstorage_error\t\n"
        "meta\tgpu_devices\t3\n"
        "meta\tgpu_kinds\texample.test/gpu\n"
        "meta\tpaired_peers\t2\n"
        "meta\tssh_host\t100.64.0.9\n"
        "meta\tssh_user\talice\n"
        "meta\tssh_port\t22222\n"
        "meta\tssh_prefix\tcompute-node\n"
        /* A verified import with the init found in it (guest init, then catalog product). */
        "image\tpytorch-cu12\t2026-11-26T00:00:00Z\t/tmp/pt.tar.zst\tuser-sha256\t0123456789ab\t/sbin/init\t\n"
        "env\ttrain1\tpytorch-cu12\t1\tnone\tdata:/volumes/data:rw\t\t16G\t800000 100000\t/root"
        "\t1\t4242\t2026-11-29T10:00:00Z\t2\t/dev/net/tun:/dev/net/tun\n"
        "job\tjob-42\ttrain1\trunning\t\tpython train.py\n"
        "vm\tdevvm\t0\t4096\t4\t2222\troot\n";
    compute_on = 1;
    snprintf(compute_storage_cfg, sizeof compute_storage_cfg, "data");
    load_compute_status();
    assert(compute_snap.loaded && compute_snap.daemon_running && compute_snap.nimages == 1 &&
           compute_snap.nenvs == 1 && compute_snap.njobs == 1 && compute_snap.njobs_running == 1 &&
           compute_snap.nvms == 1 && compute_snap.nvms_running == 0 &&
           strcmp(compute_snap.envs[0].volumes, "data:/volumes/data:rw") == 0 &&
           strcmp(compute_snap.envs[0].memory_max, "16G") == 0 &&
           strcmp(compute_snap.envs[0].cpu_max, "800000 100000") == 0 &&
           strcmp(compute_snap.envs[0].workdir, "/root") == 0 &&
           strcmp(compute_snap.images[0].verification, "user-sha256") == 0 &&
           strcmp(compute_snap.images[0].guest_init, "/sbin/init") == 0 && !compute_snap.images[0].catalog_product[0]);
    /* The instance's columns (10-13) and the env's devices (14). */
    assert(compute_snap.envs[0].running && compute_snap.envs[0].pid == 4242 &&
           strcmp(compute_snap.envs[0].since, "2026-11-29T10:00:00Z") == 0 &&
           compute_snap.envs[0].connections == 2 && compute_snap.nenvs_running == 1 &&
           strcmp(compute_snap.envs[0].devices, "/dev/net/tun:/dev/net/tun") == 0);
    item_text(compute_index(), line, sizeof line);
    assert(strstr(line, "port 27184, running"));
    item_text(compute_index() + 2, line, sizeof line);
    assert(strstr(line, "3 CDI GPU device(s): example.test/gpu"));
    item_text(compute_index() + 3, line, sizeof line);
    assert(compute_snap.storage_nosuid == 1 && strstr(line, "data") && strstr(line, "m: unmount") &&
           strstr(line, "Podman store nosuid") &&
           !strstr(line, "no guest setuid/nested containers"));
    row_hint_text(compute_index() + 3, line, sizeof line);
    assert(strstr(line, "optional storage move") && strstr(line, "repaired in place"));
    item_text(compute_index() + 4, line, sizeof line);
    assert(strstr(line, "imgs:1") && strstr(line, "envs:1/1") && strstr(line, "jobs:1/1") && strstr(line, "vms:0/1"));
    item_text(compute_index() + 5, line, sizeof line);
    assert(strstr(line, "ssh compute-node -p 22222"));

    /* The Settings row opens a form; only Save on a different, mounted target
     * can enqueue a migration. Drive the same form engine as the compute manager. */
    fake_storage_status = "{\"compute_storage\":\"data\",\"volumes\":["
        "{\"name\":\"data\",\"role\":\"shared\",\"mountpoint\":\"/srv/storage/data\",\"mounted\":true,"
            "\"usage\":{\"total_bytes\":1073741824000,\"used_bytes\":1000,\"avail_bytes\":536870912000}},"
        "{\"name\":\"offline\",\"role\":\"compute\",\"mountpoint\":\"/srv/storage/offline\",\"mounted\":false},"
        "{\"name\":\"bulk\",\"role\":\"data\",\"mounted\":true}]}";
    const char *storage_compute_running = fake_compute_status;
    selected = compute_index() + 3;
    jobs_double_last[0] = '\0';
    const int cancel_storage[] = { K_RIGHT, K_RIGHT, K_EOL, '\n' };
    memcpy(fake_keys, cancel_storage, sizeof cancel_storage);
    nfake_keys = sizeof cancel_storage / sizeof *cancel_storage;
    fake_key_pos = 0;
    capture_storage_form = 1;
    assert(page_key('\n') && fake_key_pos == nfake_keys && !storage_job && !jobs_double_last[0]);
    capture_storage_form = 0;
    assert(strstr(storage_form_text, "Current storage: data [MOUNTED] (/srv/storage/data/locachy-compute)") &&
           !strstr(storage_form_text, "[MOUNTED] [nosuid]") &&
           strstr(storage_form_text, "Podman store: nosuid (nested containers unavailable)") &&
           strstr(storage_form_text, "Optional move (space/disk); nested containers work in place; old store kept.") &&
           strstr(storage_form_text, "data [MOUNTED] (/srv/storage/data/locachy-compute, 500.0 GiB free)") &&
           strstr(storage_form_text, "offline [UNMOUNTED] (/srv/storage/offline/locachy-compute") &&
           strstr(storage_form_text, "root disk (/var/lib/locachy/compute)") &&
           strstr(storage_form_text, "Stop containers to move:") && strstr(storage_form_text, "< Yes >") &&
           strstr(storage_form_text, "[ Migrate & Save ]") && strstr(storage_form_text, "[ Cancel ]") &&
           !strstr(storage_form_text, "fix nosuid") && !strstr(storage_form_text, "< bulk"));

    fake_keys[0] = K_EOL; fake_keys[1] = K_UP; fake_keys[2] = '\n';
    nfake_keys = 3; fake_key_pos = 0;
    assert(page_key(K_LEFT) && fake_key_pos == nfake_keys && !storage_job && !jobs_double_last[0] &&
           strstr(notice, "already set to data"));

    /* Submit a mounted or unmounted destination and leave on Esc if refused. */
    const int change_storage[] = { K_RIGHT, K_DOWN, K_DOWN, '\n', 27 };
    memcpy(fake_keys, change_storage, sizeof change_storage);
    nfake_keys = sizeof change_storage / sizeof *change_storage;
    fake_key_pos = 0;
    assert(page_key(K_RIGHT) && fake_key_pos == nfake_keys && !storage_job && !jobs_double_last[0] &&
           strstr(notice, "Volume 'offline' is not mounted; mount it first"));
    fake_keys[0] = K_LEFT;
    fake_key_pos = 0;
    fake_compute_status = "meta\tstorage_volume\tdata\nmeta\tstorage_mounted\t1\nvm\tdevvm\t1\t4096\t4\t2222\troot\n";
    assert(page_key('\n') && fake_key_pos == nfake_keys && !storage_job && !jobs_double_last[0] &&
           strstr(notice, "Running compute VMs must be shut down"));

    fake_compute_status = storage_compute_running;
    fake_key_pos = 0;
    nfake_keys = 4;
    jobs_double_ended = 0;
    assert(page_key('\n') && fake_key_pos == nfake_keys && storage_job &&
           !strcmp(jobs_double_last, "storage-set-compute none --stop-envs") &&
           strstr(notice, "Migrating compute storage to root disk"));
    fake_key_pos = 0;
    assert(page_key(K_RIGHT) && fake_key_pos == 0 && strstr(notice, "storage job is still running"));
    fake_storage_status = "{\"volumes\":[{\"name\":\"data\",\"role\":\"shared\",\"mounted\":true}]}";
    fake_compute_status = "meta\tstorage_volume\t\nmeta\tstorage_mounted\t1\nmeta\tstorage_nosuid\t0\n";
    assert(rc_set("compute_storage", "") == 0);
    jobs_double_ended = 1;
    storage_check();
    item_text(selected, line, sizeof line);
    assert(!storage_job && !compute_storage_cfg[0] && nstorage_vols == 1 && !compute_snap.storage_nosuid &&
           strstr(line, "root disk") && !strstr(line, "nosuid") && strstr(notice, "Compute storage migrated"));

    /* No containers running: an unavailable toggle and no stop flag. A failed
     * job still reports its original reason and leaves the store selected. */
    memcpy(fake_keys, change_storage, sizeof change_storage);
    nfake_keys = 4; fake_key_pos = 0;
    storage_form_text[0] = '\0';
    capture_storage_form = 1;
    assert(page_key('\n') && fake_key_pos == nfake_keys && storage_job &&
           !strcmp(jobs_double_last, "storage-set-compute data"));
    capture_storage_form = 0;
    assert(strstr(storage_form_text, "Podman store: ready") &&
           strstr(storage_form_text, "old store kept") &&
           strstr(storage_form_text, "(no containers running)"));
    jobs_double_status = 1;
    storage_check();
    assert(!storage_job && !compute_storage_cfg[0] && strstr(notice, "Storage operation failed: working"));
    jobs_double_status = 0;
    fake_compute_status = "meta\tstorage_volume\t\nmeta\tstorage_mounted\t1\nmeta\tstorage_nosuid\t0\nmeta\tstorage_error\tnosuid check failed\n";
    fake_keys[0] = 27; nfake_keys = 1; fake_key_pos = 0;
    storage_form_text[0] = '\0';
    capture_storage_form = 1;
    assert(page_key('\n') && fake_key_pos == 1);
    capture_storage_form = 0;
    assert(strstr(storage_form_text, "Podman store: status unavailable") && !strstr(storage_form_text, "Podman store: ready"));
    fake_storage_status = "{\"compute_storage\":\"data\"}";
    fake_compute_status = storage_compute_running;
    const int migrate_without_stopping[] = { K_LEFT, K_DOWN, K_RIGHT, K_DOWN, '\n' };
    memcpy(fake_keys, migrate_without_stopping, sizeof migrate_without_stopping);
    nfake_keys = sizeof migrate_without_stopping / sizeof *migrate_without_stopping;
    fake_key_pos = 0;
    assert(page_key('\n') && fake_key_pos == nfake_keys && storage_job &&
           !strcmp(jobs_double_last, "storage-set-compute none"));
    jobs_double_status = 1;
    storage_check();
    assert(!storage_job && !strcmp(compute_storage_cfg, "data"));
    jobs_double_status = 0;
    assert(rc_set("compute_storage", NULL) == 0);
    fake_storage_status = "";

    /* Client SSH config viewer copies to clipboard on Ctrl+C (the shared copy
     * action; the viewer shows "Copied") and exits cleanly on Esc. */
    fake_compute_ssh_config = "Host compute-node\n    HostName 100.64.0.9\n    User alice\n    Port 22222\n";
    fake_compute_exec_rc = 0;
    clip_calls = 0;
    clip_last[0] = '\0';
    push_keys_str("\003", 27);
    compute_view_ssh_config();
    assert(clip_calls == 1 && strstr(clip_last, "Host compute-node") && strstr(notice, "Closed client SSH config"));

    /* Single-page sectioned Compute Node Manager TUI (zero tabs). Its rows are found
     * as compute_mgr_rebuild lays them out for this status (the default env, each env,
     * + New container, each image, + Download, each VM, + Create, each job, then
     * storage, SSH config, pairing and the API port), never counted by hand.
     * On the job: Enter views its log, Esc leaves it, s runs job stop (the tool reports a
     * job that has ended and refuses an active one with the reason: the host cannot cancel
     * an individual Podman exec session); then up to env(train1): x twice resets it; Esc
     * leaves the manager. */
    int mgr_env = -1, mgr_new_env = -1, mgr_vm = -1, mgr_new_vm = -1, mgr_job = -1;
    {
        struct compute_mgr_ctx mctx;
        struct ui_field mf[UI_FORM_MAX_FIELDS];
        memset(&mctx, 0, sizeof mctx);
        compute_mgr_rebuild(mf, UI_FORM_MAX_FIELDS, &mctx);
        for (int i = 0; i < mctx.nrows; i++) {
            int kind = mctx.rows[i].kind;
            if (kind == CMR_ENV && mgr_env < 0) mgr_env = i;
            else if (kind == CMR_NEW_ENV) mgr_new_env = i;
            else if (kind == CMR_VM && mgr_vm < 0) mgr_vm = i;
            else if (kind == CMR_NEW_VM) mgr_new_vm = i;
            else if (kind == CMR_JOB && mgr_job < 0) mgr_job = i;
        }
        assert(mctx.rows[0].kind == CMR_DEFAULT && mgr_env > 0 && mgr_env < mgr_new_env &&
               mgr_new_env < mgr_vm && mgr_vm < mgr_new_vm && mgr_new_vm < mgr_job);
    }
    compute_exec_calls = 0;
    compute_exec_log[0] = '\0';
    nfake_keys = fake_key_pos = 0;
    for (int d = 0; d < mgr_job; d++) fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = '\n';
    fake_keys[nfake_keys++] = 27;
    fake_keys[nfake_keys++] = 's';
    for (int u = mgr_env; u < mgr_job; u++) fake_keys[nfake_keys++] = K_UP;
    fake_keys[nfake_keys++] = 'x';
    fake_keys[nfake_keys++] = 'x';
    fake_keys[nfake_keys++] = 27;
    manage_compute_node();
    assert(compute_exec_calls == 3 && fake_key_pos == nfake_keys &&
           strcmp(compute_exec_log, "job log job-42;job stop job-42;env reset train1") == 0);

    /* Interactive Container Settings form (Edit mode via 'e' on the default row). Its rows
     * are the form's own: 2 GPU, 3 network, 4 memory, 5 CPU, 6 workdir, 7 start at boot,
     * COMPUTE_ENV_INIT_ROW the guest init, COMPUTE_ENV_VOL_ROW the env's own volume (kept
     * although storage lists none here), then the host mount add row, the env's device, and
     * the add-device row; Save is the last row (K_EOL). Only what changed is sent. */
    char mem_presets[MAX_DYN_PRESETS][16];
    int nmp = compute_build_mem_presets(mem_presets, MAX_DYN_PRESETS);
    assert(nmp >= 2);
    int mi = 0;
    for (int i = 0; i < nmp; i++) {
        if (strcmp(mem_presets[i], "16G") == 0) { mi = i; break; }
    }
    char want_mem_arg[48];
    snprintf(want_mem_arg, sizeof want_mem_arg, "--memory %s --autostart --clear-devices", mem_presets[(mi + 1) % nmp]);
    compute_exec_calls = 0;
    compute_exec_last[0] = '\0';
    nstorage_vols = 0;
    /* One volume (the env's own), one device after the mount add row: add-device is 3 rows past it. */
    int add_device = COMPUTE_ENV_VOL_ROW + 3;
    nfake_keys = fake_key_pos = 0;
    fake_keys[nfake_keys++] = 'e';
    fake_keys[nfake_keys++] = '\n';     /* GPU (2): ON -> OFF */
    fake_keys[nfake_keys++] = K_DOWN;   /* Net (3) */
    fake_keys[nfake_keys++] = '\n';     /* Net: none -> locachy-net */
    fake_keys[nfake_keys++] = K_DOWN;   /* Memory (4) */
    fake_keys[nfake_keys++] = K_RIGHT;  /* step to next host-derived preset */
    for (int r = 5; r <= 7; r++) fake_keys[nfake_keys++] = K_DOWN; /* CPU (5), Workdir (6), Start at boot (7) */
    fake_keys[nfake_keys++] = '\n';     /* Start at boot: OFF -> ON */
    for (int r = 7; r < add_device; r++) fake_keys[nfake_keys++] = K_DOWN; /* guest init, the volume, mount add, device, add device */
    fake_keys[nfake_keys++] = '\n';     /* asks for one */
    for (const char *s = "/dev/fuse"; *s; s++) fake_keys[nfake_keys++] = (unsigned char)*s;
    fake_keys[nfake_keys++] = '\n';     /* /dev/fuse goes in at add_device, which is now the fuse row */
    fake_keys[nfake_keys++] = K_EOL;    /* Save, the form's last row */
    fake_keys[nfake_keys++] = '\n';     /* Save! */
    fake_keys[nfake_keys++] = 27;       /* Exit manager */
    manage_compute_node();
    assert(compute_exec_calls == 1
           && strstr(compute_exec_last, "env set train1 --no-gpu --net locachy-net ")
           && strstr(compute_exec_last, want_mem_arg)
           && strstr(compute_exec_last, "--clear-devices --device /dev/net/tun:/dev/net/tun --device /dev/fuse")
           && !strstr(compute_exec_last, "--volume") && !strstr(compute_exec_last, "--clear-volumes")
           && !strstr(compute_exec_last, "--clear-mounts") && !strstr(compute_exec_last, "--cpu")
           && !strstr(compute_exec_last, "--workdir") && !strstr(compute_exec_last, "--init"));

    /* Saved with nothing changed: no command, and the form says so. */
    compute_exec_calls = 0;
    notice[0] = '\0';
    nfake_keys = fake_key_pos = 0;
    fake_keys[nfake_keys++] = 'e';
    fake_keys[nfake_keys++] = K_EOL;    /* Save, the form's last row */
    fake_keys[nfake_keys++] = '\n';
    fake_keys[nfake_keys++] = 27;
    manage_compute_node();
    assert(compute_exec_calls == 0);

    /* Verify compute_build_*_presets honor compute_snap.host_mem_bytes / host_cpus
     * deterministically on any host (e.g. a 32 GiB / 8 CPU fixture vs a 4 GiB / 2 CPU one). */
    unsigned long long saved_host_mem = compute_snap.host_mem_bytes;
    int saved_host_cpus = compute_snap.host_cpus;
    compute_snap.host_mem_bytes = 32ULL * 1024ULL * 1024ULL * 1024ULL;
    compute_snap.host_cpus = 8;
    int nmp32 = compute_build_mem_presets(mem_presets, MAX_DYN_PRESETS);
    assert(nmp32 >= 2 && strcmp(mem_presets[nmp32 - 1], "32G") == 0);
    int vm_mem_p[MAX_DYN_PRESETS], vm_cpu_p[MAX_DYN_PRESETS];
    int nvm32 = compute_build_vm_mem_presets(vm_mem_p, MAX_DYN_PRESETS);
    int nvc8 = compute_build_vm_cpu_presets(vm_cpu_p, MAX_DYN_PRESETS);
    assert(nvm32 >= 2 && vm_mem_p[nvm32 - 1] == 32768);
    assert(nvc8 >= 2 && vm_cpu_p[nvc8 - 1] == 8);
    compute_snap.host_mem_bytes = 4ULL * 1024ULL * 1024ULL * 1024ULL;
    compute_snap.host_cpus = 2;
    int nmp4 = compute_build_mem_presets(mem_presets, MAX_DYN_PRESETS);
    assert(nmp4 >= 2 && strcmp(mem_presets[nmp4 - 1], "4G") == 0);
    int nvm4 = compute_build_vm_mem_presets(vm_mem_p, MAX_DYN_PRESETS);
    int nvc2 = compute_build_vm_cpu_presets(vm_cpu_p, MAX_DYN_PRESETS);
    assert(nvm4 >= 1 && vm_mem_p[nvm4 - 1] == 4096);
    assert(nvc2 >= 1 && vm_cpu_p[nvc2 - 1] == 2);
    compute_snap.host_mem_bytes = saved_host_mem;
    compute_snap.host_cpus = saved_host_cpus;

    /* Interactive Container Settings form (Create mode: +New container in the manager). The
     * defaults are --gpu and --net locachy-net (NOT --net none), and the base image's own
     * guest init is pre-filled (pytorch-cu12 has one at import). Save is the last row. */
    compute_exec_calls = 0;
    compute_exec_last[0] = '\0';
    nfake_keys = fake_key_pos = 0;
    for (int d = 0; d < mgr_new_env; d++) fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = '\n';     /* Open Create form (starts at row 0) */
    fake_keys[nfake_keys++] = K_EOL;    /* Save & Create (the last row) */
    fake_keys[nfake_keys++] = '\n';
    fake_keys[nfake_keys++] = 27;       /* Exit manager */
    manage_compute_node();
    assert(compute_exec_calls == 1
           && strstr(compute_exec_last, "env create compute2 --image pytorch-cu12 --gpu --net locachy-net")
           && strstr(compute_exec_last, " --init /sbin/init"));

    /* Compute Micro-VM: export to Home ('a' on vm1 at 5x Down) and create form (6x Down). */
    compute_exec_calls = 0;
    compute_exec_last[0] = '\0';
    nfake_keys = fake_key_pos = 0;
    for (int d = 0; d < mgr_vm; d++) fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = 'a';
    fake_keys[nfake_keys++] = 27;
    manage_compute_node();
    assert(compute_exec_calls == 1
           && strstr(compute_exec_last, "vm export-app devvm --display gtk --freeze qmp --network 1"));

    int nvm_host = compute_build_vm_mem_presets(vm_mem_p, MAX_DYN_PRESETS);
    int nvc_host = compute_build_vm_cpu_presets(vm_cpu_p, MAX_DYN_PRESETS);
    int want_vm_mem = 4096;
    if (nvm_host > 0 && want_vm_mem > vm_mem_p[nvm_host - 1]) want_vm_mem = vm_mem_p[nvm_host - 1];
    int want_vm_cpus = 4;
    if (nvc_host > 0 && want_vm_cpus > vm_cpu_p[nvc_host - 1]) want_vm_cpus = vm_cpu_p[nvc_host - 1];
    char want_vm_create[160];
    snprintf(want_vm_create, sizeof want_vm_create,
             "vm create vm1 --disk /var/lib/locachy/vm-disks/base.qcow2 --memory-mb %d --cpus %d --net user",
             want_vm_mem, want_vm_cpus);
    compute_exec_calls = 0;
    compute_exec_last[0] = '\0';
    nfake_keys = fake_key_pos = 0;
    for (int d = 0; d < mgr_new_vm; d++) fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = '\n';     /* Open New Compute Micro-VM form */
    fake_keys[nfake_keys++] = K_DOWN;   /* Row 1: Base qcow2 disk */
    fake_keys[nfake_keys++] = '\n';     /* Prompt for path */
    for (const char *s = "/var/lib/locachy/vm-disks/base.qcow2"; *s; s++) fake_keys[nfake_keys++] = (unsigned char)*s;
    fake_keys[nfake_keys++] = '\n';     /* Confirm path */
    fake_keys[nfake_keys++] = K_EOL;    /* Create Compute Micro-VM: the form's last row */
    fake_keys[nfake_keys++] = '\n';     /* Create! */
    fake_keys[nfake_keys++] = 27;       /* Exit manager */
    manage_compute_node();
    assert(compute_exec_calls == 1 && strstr(compute_exec_last, want_vm_create));

    /* Env rows show the instance (running, connections, pid, since) and the
     * devices; the inventory line counts running envs. */
    const char *status_running = fake_compute_status;
    const char *status_stopped =
        "meta\tservice_enabled\t1\n"
        "meta\tdaemon_running\t1\n"
        "meta\tport\t27184\n"
        "image\tpytorch-cu12\t2026-11-26T00:00:00Z\t/tmp/pt.tar.zst\n"
        "env\ttrain1\tpytorch-cu12\t1\tnone\tdata:/volumes/data:rw\t\t16G\t800000 100000\t/root"
        "\t0\t0\t\t\t/dev/net/tun:/dev/net/tun\n";
    {
        struct compute_mgr_ctx mctx;
        struct ui_field mf[UI_FORM_MAX_FIELDS];
        memset(&mctx, 0, sizeof mctx);
        load_compute_status();
        compute_mgr_rebuild(mf, UI_FORM_MAX_FIELDS, &mctx);
        compute_mgr_format(mgr_env, line, sizeof line, &mctx);
        assert(strstr(line, "train1") && strstr(line, "RUNNING") && strstr(line, "2 connections") &&
               strstr(line, "pid 4242 since 2026-11-29T10:00:00Z") && strstr(line, "dev=/dev/net/tun:/dev/net/tun"));
        assert(strstr(mctx.info[2], "1/1 envs"));
    }

    /* s on a running env with connections asks first, then env stop. */
    fake_compute_status_stopped = NULL;
    compute_exec_calls = 0;
    compute_exec_log[0] = '\0';
    nfake_keys = fake_key_pos = 0;
    for (int d = 0; d < mgr_env; d++) fake_keys[nfake_keys++] = K_DOWN;   /* env(train1) */
    fake_keys[nfake_keys++] = 's';
    fake_keys[nfake_keys++] = 's';
    fake_keys[nfake_keys++] = 27;
    manage_compute_node();
    assert(compute_exec_calls == 1 && strcmp(compute_exec_log, "env stop train1") == 0);

    /* s on a stopped env: env start. */
    fake_compute_status = status_stopped;
    compute_exec_calls = 0;
    compute_exec_log[0] = '\0';
    nfake_keys = fake_key_pos = 0;
    for (int d = 0; d < mgr_env; d++) fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = 's';
    fake_keys[nfake_keys++] = 27;
    manage_compute_node();
    assert(compute_exec_calls == 1 && strcmp(compute_exec_log, "env start train1") == 0);
    fake_compute_status = status_running;

    /* Remove refused while the instance runs: the dialog shows the tool's
     * reason; Esc cancels, so nothing is stopped. */
    fake_compute_refusal = "locachy-compute: env train1 is running (pid 4242, since 2026-11-29T10:00:00Z): "
                           "its instance still uses it; stop it first: locachy-compute env stop train1";
    compute_exec_calls = 0;
    compute_exec_log[0] = '\0';
    nfake_keys = fake_key_pos = 0;
    for (int d = 0; d < mgr_env; d++) fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = K_DEL;
    fake_keys[nfake_keys++] = K_DEL;
    fake_keys[nfake_keys++] = 27;       /* the dialog: Cancel */
    fake_keys[nfake_keys++] = 27;       /* exit manager */
    manage_compute_node();
    assert(compute_exec_calls == 1 && strcmp(compute_exec_log, "env remove train1") == 0);

    /* Reset refused: v views the message, Ctrl+C copies it, Esc goes back to
     * the dialog, s stops the instance and runs the reset again. */
    fake_compute_refusal = "locachy-compute: env train1 is running (pid 4242, since 2026-11-29T10:00:00Z): "
                           "a reset discards the upper layer its instance has mounted; "
                           "stop it first: locachy-compute env stop train1";
    fake_compute_status_stopped = status_stopped;
    compute_exec_calls = 0;
    compute_exec_log[0] = '\0';
    clip_calls = 0;
    clip_last[0] = '\0';
    nfake_keys = fake_key_pos = 0;
    for (int d = 0; d < mgr_env; d++) fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = 'x';
    fake_keys[nfake_keys++] = 'x';
    fake_keys[nfake_keys++] = 'v';      /* View / copy message */
    fake_keys[nfake_keys++] = 3;        /* Ctrl+C */
    fake_keys[nfake_keys++] = 27;       /* back to the dialog */
    fake_keys[nfake_keys++] = 's';      /* Stop, then reset */
    fake_keys[nfake_keys++] = 27;
    manage_compute_node();
    assert(strcmp(compute_exec_log, "env reset train1;env stop train1;env reset train1") == 0);
    assert(clip_calls == 1 && strstr(clip_last, "a reset discards the upper layer") &&
           strstr(clip_last, "stop it first: locachy-compute env stop train1"));
    assert(fake_compute_refusal[0] == '\0' && fake_key_pos == nfake_keys);
    fake_compute_status_stopped = NULL;
    puts("PASS compute envs: instance state and devices in rows, start/stop, refused reset/remove shown "
         "with its reason and a stop offered, devices field, unchanged settings not sent");

    /* A failed start at boot is a row under its env; Enter opens the reason in the
     * copyable viewer, where Ctrl+C copies it. */
    fake_compute_status =
        "meta\tdaemon_running\t1\n"
        "env\ttrain1\tpytorch-cu12\t1\tnone\t\t\t16G\t800000 100000\t/root\t0\t0\t\t\t\t1\tno boot unit: systemd is not running\n";
    load_compute_status();
    {
        struct compute_mgr_ctx mctx;
        struct ui_field mf[UI_FORM_MAX_FIELDS];
        memset(&mctx, 0, sizeof mctx);
        int nrows = compute_mgr_rebuild(mf, UI_FORM_MAX_FIELDS, &mctx), err = -1;
        for (int i = 0; i < nrows; i++) {
            if (mctx.rows[i].kind == CMR_ENV_ERROR) err = i;
        }
        assert(err == 2);
        compute_mgr_format(err, line, sizeof line, &mctx);
        assert(strstr(line, "Start at boot failed: no boot unit: systemd is not running") &&
               strstr(line, "Enter: view and copy"));
        clip_calls = 0;
        clip_last[0] = '\0';
        push_keys_str("\003", 27);
        assert(compute_mgr_act(err, '\n', 0, &mctx) == 1);
        assert(clip_calls == 1 && strstr(clip_last, "no boot unit: systemd is not running") &&
               fake_key_pos == nfake_keys);
    }
    fake_compute_status = status_running;
    puts("PASS compute start at boot: a failed start is a row under its env, its reason copyable in the viewer");

    /* Default working container switching: Left/Right on default row and 'p' in Containers section. */
    fake_compute_status =
        "meta\tservice_enabled\t1\n"
        "meta\tdaemon_running\t1\n"
        "meta\tport\t27184\n"
        "image\tubuntu-24.04\t2026-11-27\tpreset\n"
        "env\ttrain1\tubuntu-24.04\t1\tlocachy-net\t\t\t16G\t\t/root\n"
        "env\teval2\tubuntu-24.04\t0\tnone\t\t\t8G\t\t/root\n";
    compute_default_env[0] = '\0';
    nfake_keys = fake_key_pos = 0;
    fake_keys[nfake_keys++] = K_RIGHT;  /* Default: train1 -> eval2 */
    fake_keys[nfake_keys++] = 27;
    manage_compute_node();
    assert(!strcmp(compute_default_env, "eval2") && !strcmp(test_rc("compute_default_env"), "eval2"));
    nfake_keys = fake_key_pos = 0;
    for (int d = 0; d < mgr_env; d++) fake_keys[nfake_keys++] = K_DOWN;   /* env(train1): the first env row */
    fake_keys[nfake_keys++] = 'p';      /* Pin train1 back as default */
    fake_keys[nfake_keys++] = 27;
    manage_compute_node();
    assert(!strcmp(compute_default_env, "train1") && !strcmp(test_rc("compute_default_env"), "train1"));
    compute_default_env[0] = '\0';

    /* Unmounted compute storage shows [UNMOUNTED] in settings row; failed ssh-config shows the
     * real stderr error and NEVER fabricates a fallback SSH stanza or copies to clipboard. */
    fake_compute_status =
        "meta\tservice_enabled\t1\n"
        "meta\tdaemon_running\t0\n"
        "meta\tport\t27184\n"
        "meta\tstorage_volume\tdata\n"
        "meta\tstorage_mounted\t0\n"
        "meta\tstorage_error\tcompute storage volume 'data' is not mounted\n"
        "meta\tssh_host\t100.64.0.9\n"
        "meta\tssh_user\talice\n"
        "meta\tssh_port\t22222\n"
        "meta\tssh_prefix\tcompute-node\n";
    load_compute_status();
    item_text(compute_index() + 3, line, sizeof line);
    assert(strstr(line, "UNMOUNTED") && strstr(line, "m: mount"));
    fake_compute_exec_rc = 1;
    fake_compute_exec_err = "compute storage volume 'data' is not mounted";
    clip_calls = 0;
    clip_last[0] = '\0';
    notice[0] = '\0';
    push_keys_str("c", 27);
    compute_view_ssh_config();
    assert(clip_calls == 0 && clip_last[0] == '\0' && fake_key_pos == 0
           && strstr(notice, "SSH config failed:") && strstr(notice, "not mounted")
           && !strstr(notice, "Host compute-node"));
    fake_compute_exec_err = "";
    notice[0] = '\0';
    compute_view_ssh_config();
    assert(clip_calls == 0 && strstr(notice, "failed (exit 1)"));
    fake_compute_exec_rc = 0;
    nfake_keys = fake_key_pos = 0;
    compute_on = 0;
    compute_storage_cfg[0] = '\0';
    puts("PASS compute rows, live status, Compute Node Manager TUI, and client SSH config viewer");

    /* 6. Maintenance Windows: size cycling, state.json parsing, create/reclaim, boot-once, heal-boot, vm. */
    selected = winmaint_index();
    assert(winmaint_size_gib == 48);
    adjust(+1);
    assert(winmaint_size_gib == 64 && !strcmp(test_rc("winmaint_size_gib"), "64"));
    adjust(+1);
    assert(winmaint_size_gib == 96);
    adjust(+1);
    assert(winmaint_size_gib == 128);
    adjust(+1);
    assert(winmaint_size_gib == 40);
    adjust(-1);
    assert(winmaint_size_gib == 128);
    on_rc("winmaint_size_gib", "64", NULL);
    assert(winmaint_size_gib == 64);
    on_rc("winmaint_size_gib", "10", NULL); /* out of range: ignored */
    assert(winmaint_size_gib == 64);

    /* Not created -> Enter queues winmaint-create --size-gib 64. */
    fake_winmaint_installed = 1;
    fake_winmaint_status = "{\"configured\": false, \"candidate_disks\": [], \"resolved_disk\": null}";
    item_text(winmaint_index() + 1, line, sizeof line);
    assert(strstr(line, "Maintenance Windows") && strstr(line, "not created"));
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    winmaint_status_row();
    assert(winmaint_job != 0 && !strcmp(jobs_double_last, "winmaint-create --size-gib 64"));
    item_text(winmaint_index() + 1, line, sizeof line);
    assert(strstr(line, "working..."));

    /* locachy-winmaint status --json once it is made: C: of 48 GiB, checked against the GPT. */
    fake_winmaint_status = "{\"configured\": true, \"win_c_gib\": 48.0, \"gpt_verified\": true, "
                           "\"resolved_disk\": \"/dev/nvme0n1\", \"boot_default\": \"locachy\", \"candidate_disks\": []}";
    jobs_double_ended = 1;
    winmaint_check();
    assert(winmaint_job == 0 && winmaint_created == 1 && winmaint_created_gib == 48);
    item_text(winmaint_index() + 1, line, sizeof line);
    assert(strstr(line, "created, 48 GiB") && !strstr(line, "11111111"));

    /* Reclaim requires two consecutive Enters. */
    jobs_double_last[0] = '\0';
    winmaint_status_row();
    assert(winmaint_reclaim_asked == 1 && winmaint_job == 0 && jobs_double_last[0] == '\0');
    assert(!strcmp(notice, "Enter again: reclaim the Windows partition (the second Enter removes it)"));
    jobs_double_ended = 0;
    winmaint_status_row();
    assert(winmaint_reclaim_asked == 0 && winmaint_job != 0 && !strcmp(jobs_double_last, "winmaint-reclaim"));
    jobs_double_ended = 1;
    winmaint_check();
    assert(winmaint_job == 0);

    /* Boot once requires two consecutive Enters (and created state). */
    jobs_double_last[0] = '\0';
    winmaint_boot_once_row();
    assert(winmaint_boot_once_asked == 1 && winmaint_job == 0 && jobs_double_last[0] == '\0');
    jobs_double_ended = 0;
    winmaint_boot_once_row();
    assert(winmaint_boot_once_asked == 0 && winmaint_job != 0 && !strcmp(jobs_double_last, "winmaint-boot-once"));
    jobs_double_ended = 1;
    winmaint_check();
    assert(winmaint_job == 0);

    /* Heal boot queues winmaint-heal-boot immediately. */
    jobs_double_last[0] = '\0';
    jobs_double_ended = 0;
    winmaint_heal_boot_row();
    assert(winmaint_job != 0 && !strcmp(jobs_double_last, "winmaint-heal-boot"));
    jobs_double_ended = 1;
    winmaint_check();
    assert(winmaint_job == 0);

    /* The Windows VM is a managed desktop app (start winmaint), never a terminal. */
    fake_winmaint_installed = 1;
    term_last[0] = '\0';
    int vm_calls_before = term_calls;
    fake_winmaint_app = 1;
    winmaint_vm_row();
    assert(term_calls == vm_calls_before && term_last[0] == '\0' && !strcmp(app_last, "start winmaint") &&
           strstr(notice, "Opening Maintenance Windows on the desktop"));
    fake_winmaint_app = 0;
    winmaint_vm_row();
    assert(strstr(notice, "Cannot open Maintenance Windows on the desktop"));
    char hint[256];
    row_hint_text(winmaint_index() + 4, hint, sizeof hint);
    assert(strstr(hint, "on the desktop") && !strstr(hint, "sudo") && !strstr(hint, "terminal"));
    puts("PASS Maintenance Windows size, status --json, create, two-step reclaim/boot-once, heal-boot, and VM");

    /* 6b. Start in Windows by default (boot-default) and Reboot into Windows now: in the
     * Maintenance Windows group after "Boot Windows once", routed as boot-once is (a
     * winmaint-* job); status --json gives the mode, pending and overridden. */
    assert(category_of(winmaint_mode_index()) == CAT_COMPUTE && category_of(winmaint_mode_index() + 1) == CAT_COMPUTE);
    nentries = 0;
    category_entries(CAT_COMPUTE);
    int k_once = entry_of(winmaint_index() + 2), k_mode = entry_of(winmaint_mode_index());
    int k_reboot = entry_of(winmaint_mode_index() + 1), k_heal = entry_of(winmaint_index() + 3);
    assert(k_once >= 0 && k_mode == k_once + 1 && k_reboot == k_mode + 1 && k_heal == k_reboot + 1);
    build_entries();
    assert(enter_row(winmaint_mode_index()) && enter_row(winmaint_mode_index() + 1));

    fake_winmaint_status = "{\"configured\": true, \"boot_default\": \"locachy\", \"boot_default_overridden\": false, "
                           "\"boot_default_pending_reboot\": false, \"candidate_disks\": [], \"resolved_disk\": null}";
    winmaint_load_targets();
    item_text(winmaint_mode_index(), line, sizeof line);
    assert(strstr(line, "Start in Windows by default (until switched back)") && strstr(line, "[OFF]"));
    item_text(winmaint_mode_index() + 1, line, sizeof line);
    assert(strstr(line, "Reboot into Windows now") && strstr(line, "Enter, twice"));
    row_hint_text(winmaint_mode_index(), hint, sizeof hint);
    assert(strstr(hint, "Enter, twice") && strstr(hint, "until switched back"));
    selected = winmaint_mode_index();
    jobs_double_last[0] = '\0';
    adjust(+1); /* Left/Right only say what Enter does */
    assert(jobs_double_last[0] == '\0' && winmaint_job == 0 && strstr(notice, "Enter, twice"));

    /* Off -> on takes two Enters. */
    jobs_double_ended = 0;
    winmaint_default_row();
    assert(winmaint_default_asked == 1 && winmaint_job == 0 && jobs_double_last[0] == '\0');
    winmaint_default_row();
    assert(winmaint_default_asked == 0 && winmaint_job != 0 && !strcmp(jobs_double_last, "winmaint-boot-default windows"));
    item_text(winmaint_mode_index(), line, sizeof line);
    assert(strstr(line, "working..."));
    fake_winmaint_status = "{\"configured\": true, \"boot_default\": \"windows\", \"boot_default_overridden\": false, "
                           "\"boot_default_pending_reboot\": true, \"candidate_disks\": [], \"resolved_disk\": null}";
    jobs_double_ended = 1;
    winmaint_check();
    assert(winmaint_job == 0 && winmaint_windows_first == 1 && winmaint_first_pending == 1);
    assert(strstr(notice, "Windows starts first until switched back"));
    item_text(winmaint_mode_index(), line, sizeof line);
    assert(strstr(line, "[ON] Windows from the next restart"));

    /* LOCachy picked in the firmware menu: shown, and one Enter switches back. */
    fake_winmaint_status = "{\"configured\": true, \"boot_default\": \"windows\", \"boot_default_overridden\": true, "
                           "\"boot_default_pending_reboot\": false, \"candidate_disks\": [], \"resolved_disk\": null}";
    winmaint_load_targets();
    item_text(winmaint_mode_index(), line, sizeof line);
    assert(strstr(line, "[ON] LOCachy was picked in the firmware menu") && strstr(line, "switch back"));
    row_hint_text(winmaint_mode_index(), hint, sizeof hint);
    assert(strstr(hint, "LOCachy starts first again"));
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    winmaint_default_row();
    assert(winmaint_job != 0 && !strcmp(jobs_double_last, "winmaint-boot-default locachy"));
    fake_winmaint_status = "{\"configured\": true, \"boot_default\": \"locachy\", \"boot_default_overridden\": false, "
                           "\"boot_default_pending_reboot\": false, \"candidate_disks\": [], \"resolved_disk\": null}";
    jobs_double_ended = 1;
    winmaint_check();
    assert(winmaint_job == 0 && winmaint_windows_first == 0 && winmaint_first_overridden == 0);
    assert(!strcmp(notice, "LOCachy starts first again."));

    /* Reboot into Windows now: two Enters, then boot-default windows --reboot. */
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    winmaint_reboot_row();
    assert(winmaint_reboot_asked == 1 && winmaint_job == 0 && jobs_double_last[0] == '\0' &&
           strstr(notice, "restarts now"));
    winmaint_reboot_row();
    assert(winmaint_reboot_asked == 0 && winmaint_job != 0 &&
           !strcmp(jobs_double_last, "winmaint-boot-default windows --reboot"));
    item_text(winmaint_mode_index() + 1, line, sizeof line);
    assert(strstr(line, "working..."));
    jobs_double_ended = 1;
    winmaint_check();
    assert(winmaint_job == 0);

    /* A pending confirmation is dropped by another row's Enter; not created refuses. */
    winmaint_default_row();
    assert(winmaint_default_asked == 1);
    winmaint_reboot_row();
    assert(winmaint_default_asked == 0 && winmaint_reboot_asked == 1);
    winmaint_heal_boot_row();
    assert(winmaint_reboot_asked == 0);
    jobs_double_ended = 1;
    fake_winmaint_status = "{\"configured\": false}";
    winmaint_check();
    jobs_double_last[0] = '\0';
    winmaint_default_row();
    winmaint_reboot_row();
    assert(jobs_double_last[0] == '\0' && strstr(notice, "not created"));
    item_text(winmaint_mode_index(), line, sizeof line);
    assert(strstr(line, "not created"));

    /* An adopted winmaint-boot-default job shows working... on the mode rows. */
    winmaint_job = 0;
    jobs_double_mine[0] = (struct jobs_row){ .id = 7301, .kind = "winmaint-boot-default", .state = "running", .position = 0 };
    jobs_double_nmine = 1;
    adopt_jobs();
    assert(winmaint_job == 7301 && !strcmp(winmaint_what, "boot-default"));
    item_text(winmaint_mode_index(), line, sizeof line);
    assert(strstr(line, "working..."));
    winmaint_job = 0;
    winmaint_what[0] = '\0';
    jobs_double_nmine = 0;
    fake_winmaint_status = "";
    puts("PASS Maintenance Windows start mode: two-step on, one-step back, pending/overridden shown, reboot now");

    /* 6c. Inline Virtual Machines, Maintenance VM settings, and Windows Installation Media. */
    assert(category_of(vm_new_index()) == CAT_COMPUTE && category_of(winmaint_conf_index()) == CAT_COMPUTE &&
           category_of(winiso_index()) == CAT_COMPUTE && category_of(winiso_index() + 2) == CAT_COMPUTE);
    assert(enter_row(vm_new_index()) && enter_row(winmaint_conf_index()) &&
           enter_row(winiso_index()) && !enter_row(winiso_index() + 1) && enter_row(winiso_index() + 2));

    /* Create a new custom Windows VM app via vm_new_app_row(): default profile is win11 (Windows),
     * disk mode 0 (create blank 64 GiB qcow2); move from row 0 to Save (row 16) and press Enter. */
    compute_exec_calls = 0;
    compute_exec_last[0] = '\0';
    fake_compute_exec_rc = 0;
    nfake_keys = fake_key_pos = 0;
    for (int d = 0; d < 16; d++) fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = '\n';
    vm_new_app_row();
    assert(compute_exec_calls == 1 && strstr(compute_exec_last, "qemu-img create -f qcow2") &&
           strstr(compute_exec_last, "win11.qcow2 64G"));
    assert(nvm_apps == 1 && !strcmp(vm_apps[0].name, "win11") && !strcmp(vm_apps[0].vm_kind, "custom") &&
           !strcmp(vm_apps[0].vm_os, "windows") && vm_apps[0].vm_uefi == -1 && vm_apps[0].vm_tpm == -1 &&
           !vm_apps[0].vm_disk_bus[0] && !vm_apps[0].vm_nic[0] &&
           vm_apps[0].running == 0);
    assert(category_of(vm_apps_index()) == CAT_COMPUTE && enter_row(vm_apps_index()));
    item_text(vm_apps_index(), line, sizeof line);
    assert(strstr(line, "VM: win11") && strstr(line, "stopped") && strstr(line, "windows"));

    /* Start, stop, running-marker check (.ready blocks removal), then two-press remove. */
    fake_winmaint_app = 1;
    vm_app_start_row(0);
    assert(!strcmp(app_last, "start win11"));
    vm_app_stop_row(0);
    assert(!strcmp(app_last, "stop win11"));
    char ready_file[320];
    snprintf(ready_file, sizeof ready_file, "%s/win11.ready", fake_vm_run_dir);
    FILE *rf = fopen(ready_file, "w");
    assert(rf != NULL);
    fclose(rf);
    load_vm_apps();
    assert(vm_apps[0].running == 1);
    jobs_double_last[0] = '\0';
    vm_app_remove_row(0);
    assert(strstr(notice, "Stop VM") && !jobs_double_last[0]);
    unlink(ready_file);
    load_vm_apps();
    assert(vm_apps[0].running == 0);
    vm_app_remove_row(0);
    assert(vm_apps_remove_asked == 0 && !jobs_double_last[0]);
    vm_app_remove_row(0);
    assert(vm_remove_job != 0 && !strcmp(jobs_double_last, "app-remove win11"));
    jobs_double_ended = 1;
    winiso_check();
    assert(vm_remove_job == 0);

    /* Maintenance Windows VM settings form writes winmaint.conf with ONLY closed winmaint keys,
     * and shrink_plan_armed / lock_held render live status and QMP stop.
     * Derive the expected memory preset after K_RIGHT from compute_build_vm_mem_presets so the
     * test never assumes host RAM >= 8 GiB. */
    int wm_presets[MAX_DYN_PRESETS];
    int nwm = compute_build_vm_mem_presets(wm_presets, MAX_DYN_PRESETS);
    assert(nwm >= 1);
    int wpi = 0;
    for (int i = 0; i < nwm; i++) {
        if (wm_presets[i] == 4096) { wpi = i; break; }
    }
    int want_wm_mem = wm_presets[(wpi + 1) % nwm];
    char want_wm_kv[48], want_wm_lbl[32];
    snprintf(want_wm_kv, sizeof want_wm_kv, "vm_memory=\"%d\"", want_wm_mem);
    snprintf(want_wm_lbl, sizeof want_wm_lbl, "%d MiB", want_wm_mem);
    nfake_keys = fake_key_pos = 0;
    fake_keys[nfake_keys++] = K_UP;     /* Edit starts at row 1 (vCPUs): go to row 0 (Memory) */
    fake_keys[nfake_keys++] = K_RIGHT;  /* step from 4096 MiB to next host-derived preset */
    for (int d = 0; d < 9; d++) fake_keys[nfake_keys++] = K_DOWN; /* Move 0 -> 9 (Save) */
    fake_keys[nfake_keys++] = '\n';
    winmaint_conf_row();
    char wm_conf[320], wm_text[1024] = "";
    snprintf(wm_conf, sizeof wm_conf, "%s/winmaint.conf", fake_vm_conf_dir);
    FILE *wf = fopen(wm_conf, "r");
    assert(wf != NULL);
    size_t wn = fread(wm_text, 1, sizeof wm_text - 1, wf);
    wm_text[wn] = '\0';
    fclose(wf);
    assert(strstr(wm_text, "vm=\"1\"") && strstr(wm_text, "vm_kind=\"winmaint\"") &&
           strstr(wm_text, want_wm_kv) && !strstr(wm_text, "vm_os=") &&
           !strstr(wm_text, "vm_disk=\"") && !strstr(wm_text, "vm_uefi="));
    item_text(winmaint_conf_index(), line, sizeof line);
    assert(strstr(line, want_wm_lbl));
    fake_winmaint_status = "{\"shrink_plan_armed\": true, \"lock_held\": true}";
    winmaint_load_targets();
    assert(winmaint_shrink_armed == 1 && winmaint_vm_locked == 1);
    item_text(winmaint_index() + 1, line, sizeof line);
    assert(strstr(line, "shrink plan armed"));
    fake_winmaint_status = "{\"configured\": true, \"win_c_gib\": 48.0, \"lock_held\": true}";
    item_text(winmaint_index() + 4, line, sizeof line);
    assert(strstr(line, "RUNNING") && strstr(line, "QMP stop"));
    winmaint_stop_vm_row();
    assert(!strcmp(app_last, "stop winmaint"));
    fake_winmaint_status = "";
    winmaint_load_targets();
    assert(!winmaint_created && !winmaint_vm_locked);

    /* Windows Installation Media: language cycle, winiso-fetch submit, adopt_jobs, winiso_check. */
    fake_winiso_installed = 1;
    fake_winiso_win_path = "";
    fake_winiso_virtio_path = "";
    load_winiso_status();
    selected = winiso_index() + 1;
    assert(!strcmp(winiso_lang_sel, "en-US"));
    adjust(+1);
    assert(!strcmp(winiso_lang_sel, "zh-CN"));
    jobs_double_last[0] = '\0';
    winiso_fetch_row();
    assert(winiso_job != 0 && !strcmp(jobs_double_last, "winiso-fetch --lang zh-CN"));
    item_text(winiso_index(), line, sizeof line);
    assert(strstr(line, "downloading") && strstr(line, "zh-CN"));
    char fake_iso[320];
    snprintf(fake_iso, sizeof fake_iso, "%s/windows-11-zh-CN.iso", tmpdir);
    FILE *isf = fopen(fake_iso, "w");
    assert(isf != NULL);
    fputs("iso-placeholder", isf);
    fclose(isf);
    fake_winiso_win_path = fake_iso;
    jobs_double_ended = 1;
    winiso_check();
    assert(winiso_job == 0 && !strcmp(winiso_st.win_lang, "zh-CN"));
    item_text(winiso_index(), line, sizeof line);
    assert(strstr(line, "READY") && strstr(line, "zh-CN"));
    /* Verify adopt_jobs picks up a running winiso-fetch job after restart. */
    jobs_double_mine[0] = (struct jobs_row){ .id = 7401, .kind = "winiso-fetch", .args = "--lang ja-JP", .state = "running", .position = 0 };
    jobs_double_nmine = 1;
    adopt_jobs();
    assert(winiso_job == 7401 && !strcmp(winiso_job_lang, "ja-JP"));
    winiso_job = 0;
    winiso_job_lang[0] = '\0';
    jobs_double_nmine = 0;
    unlink(fake_iso);
    unlink(wm_conf);
    char w11_conf[320];
    snprintf(w11_conf, sizeof w11_conf, "%s/win11.conf", fake_vm_conf_dir);
    unlink(w11_conf);
    load_vm_apps();
    assert(nvm_apps == 0);
    puts("PASS Virtual Machines apps, Maintenance VM settings, and Windows Installation Media");

    /* 7. Job adoption for winmaint-*, tb-sync, gpu-unlock-*, and gpu-power*. */
    winmaint_job = tb_sync_job = gpu_unlock_job = gpu_power_job = 0;
    winmaint_what[0] = '\0';
    jobs_double_mine[0] = (struct jobs_row){ .id = 7201, .kind = "winmaint-create", .state = "running", .position = 0 };
    jobs_double_mine[1] = (struct jobs_row){ .id = 7202, .kind = "tb-sync", .state = "queued", .position = 1 };
    jobs_double_mine[2] = (struct jobs_row){ .id = 7203, .kind = "gpu-unlock-install", .state = "queued", .position = 2 };
    jobs_double_mine[3] = (struct jobs_row){ .id = 7204, .kind = "gpu-power-apply", .state = "queued", .position = 3 };
    jobs_double_mine[4] = (struct jobs_row){ .id = 7205, .kind = "gpu-driver-set", .state = "queued", .position = 4 };
    jobs_double_nmine = 5;
    adopt_jobs();
    assert(winmaint_job == 7201 && !strcmp(winmaint_what, "create") && tb_sync_job == 7202 &&
           gpu_unlock_job == 7203 && gpu_power_job == 7204 && gpu_driver_job == 7205);
    item_text(winmaint_index() + 1, line, sizeof line);
    assert(strstr(line, "working..."));
    item_text(extd_tb_shared_index(), line, sizeof line);
    assert(strstr(line, "working..."));
    item_text(gpu_driver_index(), line, sizeof line);
    assert(strstr(line, "working..."));
    item_text(gpu_unlock_index(), line, sizeof line);
    assert(strstr(line, "working..."));
    item_text(gpu_power_index(), line, sizeof line);
    assert(strstr(line, "working..."));
    gpu_unlock_job = gpu_power_job = gpu_driver_job = 0;
    puts("PASS adopt_jobs follows winmaint-*, tb-sync, gpu-driver-*, gpu-unlock-*, and gpu-power* jobs");

    /* 7b. The NVIDIA picker uses only the branch IDs advertised by the backend. */
    assert(category_of(gpu_driver_index()) == CAT_INPUT && category_of(gpu_gsp_index()) == CAT_INPUT);
    assert(picker_row(gpu_driver_index()) && enter_row(gpu_driver_index()));
    assert(rc_set("nvidia_driver", "auto") == 0);
    fake_nvidia_status = "branches\tauto,open,580xx-open,proprietary,470xx,off\n"
                         "configured\tauto\ninstalled\toff\nrecommended\topen\ngpu_family\tGA103M\n";
    gpu_driver_refresh();
    item_text(gpu_driver_index(), line, sizeof line);
    assert(strstr(line, "Auto (by detected GPU)") && strstr(line, "detected GA103M, rec open"));
    item_text(gpu_gsp_index(), line, sizeof line);
    assert(strstr(line, "open requires GSP"));
    selected = gpu_driver_index();
    jobs_double_last[0] = '\0';
    const char *const choices[] = {"open", "580xx-open", "proprietary", "470xx", "off", "auto"};
    for (size_t i = 0; i < sizeof choices / sizeof *choices; ++i) {
        adjust(+1);
        assert(!strcmp(gpu_driver_values[gpu_driver_choice], choices[i]) && !gpu_driver_job && !jobs_double_last[0]);
    }
    adjust(-1);
    adjust(-1);
    assert(!strcmp(gpu_driver_values[gpu_driver_choice], "470xx"));
    picker_cancel();
    assert(!strcmp(gpu_driver_values[gpu_driver_choice], "auto"));
    adjust(-1);
    adjust(-1);
    jobs_double_ended = 0;
    gpu_driver_apply_row();
    assert(gpu_driver_job != 0 && !strcmp(jobs_double_last, "gpu-driver-set 470xx"));
    fake_nvidia_status = "branches\tauto,open,proprietary,off\nconfigured\t470xx\ninstalled\t470xx\n"
                         "dkms_version\t470.256.02-1\ngsp_disabled\t1\n";
    assert(rc_set("nvidia_driver", "470xx") == 0);
    jobs_double_ended = 1;
    gpu_driver_check();
    assert(!gpu_driver_job && !strcmp(gpu_driver_installed, "470xx") && gpu_gsp_disabled == 1);
    item_text(gpu_driver_index(), line, sizeof line);
    assert(strstr(line, "installed 470xx 470.256.02-1") && strstr(line, "unavailable"));
    gpu_driver_apply_row();
    assert(!gpu_driver_job);
    item_text(gpu_gsp_index(), line, sizeof line);
    assert(strstr(line, "NVreg_EnableGpuFirmware=0 configured"));

    /* GSP row cycles auto -> off -> on and queues gpu-driver-gsp. */
    selected = gpu_gsp_index();
    gpu_gsp_mode = NVGSP_AUTO;
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    adjust(+1);
    assert(gpu_driver_job != 0 && gpu_gsp_mode == NVGSP_OFF && !strcmp(jobs_double_last, "gpu-driver-gsp off"));
    assert(rc_set("nvidia_gsp", "off") == 0);
    jobs_double_ended = 1;
    gpu_driver_check();
    assert(gpu_driver_job == 0 && gpu_gsp_mode == NVGSP_OFF);
    puts("PASS dynamic NVIDIA DKMS picker and GSP firmware settings rows");

    /* 8. NVIDIA GPU unlock (one-keypress GitHub fetch/toggle/double-Delete remove)
     * and machine GPU power mode + Dynamic Boost (nvidia-powerd). */
    fake_gpu_unlock_installed = 0;
    snprintf(gpu_unlock_cfg, sizeof gpu_unlock_cfg, "off");
    item_text(gpu_unlock_index(), line, sizeof line);
    assert(strstr(line, "NVIDIA GPU unlock") && strstr(line, "not installed"));
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    gpu_unlock_action();
    assert(gpu_unlock_job != 0 && !strcmp(jobs_double_last, "gpu-unlock-install all"));
    fake_gpu_unlock_installed = 1;
    assert(rc_set("gpu_unlock_targets", "all") == 0);
    jobs_double_ended = 1;
    gpu_unlock_check();
    assert(gpu_unlock_job == 0 && !strcmp(gpu_unlock_cfg, "all"));
    item_text(gpu_unlock_index(), line, sizeof line);
    assert(strstr(line, "[ON]"));
    /* Toggle off once installed. */
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    gpu_unlock_action();
    assert(gpu_unlock_job != 0 && !strcmp(jobs_double_last, "gpu-unlock-set off"));
    assert(rc_set("gpu_unlock_targets", NULL) == 0);
    jobs_double_ended = 1;
    gpu_unlock_check();
    assert(gpu_unlock_job == 0 && !strcmp(gpu_unlock_cfg, "off"));
    item_text(gpu_unlock_index(), line, sizeof line);
    assert(strstr(line, "[OFF]"));
    /* Custom PCI BDF displays explicitly. */
    on_rc("gpu_unlock_targets", "0000:01:00.0", NULL);
    item_text(gpu_unlock_index(), line, sizeof line);
    assert(strstr(line, "ON: 0000:01:00.0"));
    /* Double-Delete confirmation before gpu-unlock-remove. */
    jobs_double_last[0] = '\0';
    gpu_unlock_remove_row();
    assert(gpu_unlock_remove_asked == 1 && gpu_unlock_job == 0 && jobs_double_last[0] == '\0');
    jobs_double_ended = 0;
    gpu_unlock_remove_row();
    assert(gpu_unlock_remove_asked == 0 && gpu_unlock_job != 0 && !strcmp(jobs_double_last, "gpu-unlock-remove"));
    fake_gpu_unlock_installed = 0;
    jobs_double_ended = 1;
    gpu_unlock_check();
    assert(gpu_unlock_job == 0);

    /* GPU power mode: disabled when machine has no method; with one it cycles through
     * auto and the modes locachy-gpu-power status --json reports from the profile. */
    gpu_power_method[0] = '\0';
    snprintf(gpu_power_mode, sizeof gpu_power_mode, "auto");
    fake_gpu_power_status = "{\n  \"driver\": \"\",\n  \"effective_mode\": \"\",\n  \"error\": \"\",\n"
                            "  \"method\": \"none\",\n  \"mode\": \"auto\",\n  \"modes\": [],\n  \"module\": \"\"\n}\n";
    load_gpu_power_status();
    assert(ngpu_power_choices == 0);
    selected = gpu_power_index();
    item_text(gpu_power_index(), line, sizeof line);
    assert(strstr(line, "not on this machine"));
    jobs_double_last[0] = '\0';
    adjust(+1);
    assert(gpu_power_job == 0 && jobs_double_last[0] == '\0');

    /* Any driver and modes: nothing in settings names a machine or its modes. A
     * name gpu-power-apply would refuse is left out. */
    fake_gpu_power_status =
        "{\n  \"driver\": \"fake-gpu\",\n  \"effective_mode\": \"quiet\",\n  \"error\": \"\",\n"
        "  \"method\": \"module\",\n  \"mode\": \"auto\",\n  \"modes\": [\n"
        "    {\n      \"label\": \"limit 50 W, \\\"quiet\\\" fan\",\n      \"name\": \"quiet\",\n"
        "      \"params\": \"limit=50 fan=1\"\n    },\n"
        "    {\n      \"label\": \"bad\",\n      \"name\": \"Bad;id\",\n      \"params\": \"x=1\"\n    },\n"
        "    {\n      \"label\": \"\",\n      \"name\": \"turbo_2\",\n      \"params\": \"limit=95\"\n    }\n  ],\n"
        "  \"module\": \"fake_gpu\",\n  \"module_loaded\": false,\n  \"nvidia_powerd\": false,\n"
        "  \"params\": \"limit=50 fan=1\"\n}\n";
    on_rc("gpu_power_method", "module", NULL);
    on_rc("gpu_power_mode", "auto", NULL);
    load_gpu_power_status();
    assert(ngpu_power_choices == 3 && !strcmp(gpu_power_choices[0].name, "auto") &&
           !strcmp(gpu_power_choices[1].name, "quiet") && !strcmp(gpu_power_choices[2].name, "turbo_2"));
    item_text(gpu_power_index(), line, sizeof line);
    assert(strstr(line, "< Auto (follow power profile) >"));
    jobs_double_ended = 0;
    adjust(+1);
    assert(gpu_power_job != 0 && !strcmp(jobs_double_last, "gpu-power-apply quiet"));
    assert(strstr(notice, "quiet (limit 50 W, \"quiet\" fan)"));
    assert(rc_set("gpu_power_mode", "quiet") == 0);
    jobs_double_ended = 1;
    gpu_power_check();
    assert(gpu_power_job == 0 && !strcmp(gpu_power_mode, "quiet"));
    item_text(gpu_power_index(), line, sizeof line);
    assert(strstr(line, "< quiet (limit 50 W, \"quiet\" fan) >"));
    jobs_double_ended = 0;
    adjust(+1);
    assert(gpu_power_job != 0 && !strcmp(jobs_double_last, "gpu-power-apply turbo_2"));
    assert(rc_set("gpu_power_mode", "turbo_2") == 0);
    jobs_double_ended = 1;
    gpu_power_check();
    item_text(gpu_power_index(), line, sizeof line);
    assert(strstr(line, "< turbo_2 >"));
    jobs_double_ended = 0;
    adjust(+1); /* wraps to auto */
    assert(gpu_power_job != 0 && !strcmp(jobs_double_last, "gpu-power-apply auto"));
    jobs_double_ended = 1;
    gpu_power_check(); /* rc.conf still says turbo_2 */
    jobs_double_ended = 0;
    adjust(-1);
    assert(gpu_power_job != 0 && !strcmp(jobs_double_last, "gpu-power-apply quiet"));
    jobs_double_ended = 1;
    gpu_power_check();

    /* A mode the profile does not offer: shown as a profile error, the next step is auto. */
    assert(rc_set("gpu_power_mode", "eco") == 0);
    rc_read(on_rc, NULL);
    item_text(gpu_power_index(), line, sizeof line);
    assert(strstr(line, "profile error"));
    jobs_double_ended = 0;
    adjust(+1);
    assert(gpu_power_job != 0 && !strcmp(jobs_double_last, "gpu-power-apply auto"));
    jobs_double_ended = 1;
    gpu_power_check();

    /* A profile locachy-gpu-power refuses: its error, no job. */
    fake_gpu_power_status = "{\n  \"error\": \"gpu_power_params_quiet: 'limit=$(id)' is not name=value\",\n"
                            "  \"method\": \"module\",\n  \"mode\": \"auto\",\n  \"modes\": []\n}\n";
    load_gpu_power_status();
    assert(ngpu_power_choices == 0 && strstr(gpu_power_error, "limit=$(id)"));
    item_text(gpu_power_index(), line, sizeof line);
    assert(strstr(line, "profile error"));
    jobs_double_last[0] = '\0';
    adjust(+1);
    assert(gpu_power_job == 0 && jobs_double_last[0] == '\0' && strstr(notice, "gpu_power_params_quiet"));
    /* No status at all (the tool missing): unavailable, no job. */
    fake_gpu_power_installed = 0;
    load_gpu_power_status();
    item_text(gpu_power_index(), line, sizeof line);
    assert(ngpu_power_choices == 0 && strstr(line, "unavailable"));
    adjust(+1);
    assert(gpu_power_job == 0 && jobs_double_last[0] == '\0' && strstr(notice, "gave none"));
    fake_gpu_power_installed = 1;
    fake_gpu_power_status = "{\"method\": \"module\", \"mode\": \"auto\", \"error\": \"\", "
                            "\"modes\": [{\"name\": \"quiet\", \"label\": \"\", \"params\": \"limit=50\"}]}";
    load_gpu_power_status();
    assert(ngpu_power_choices == 2);

    /* nvidia-powerd toggle queues gpu-powerd on/off. */
    selected = nvidia_powerd_index();
    nvidia_powerd_on = 0;
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    adjust(+1);
    assert(gpu_power_job != 0 && !strcmp(jobs_double_last, "gpu-powerd on"));
    assert(rc_set("nvidia_powerd", "1") == 0);
    jobs_double_ended = 1;
    gpu_power_check();
    assert(gpu_power_job == 0 && nvidia_powerd_on == 1);
    item_text(nvidia_powerd_index(), line, sizeof line);
    assert(strstr(line, "[ON ]"));

    /* Changing power_profile when gpu_power_mode is auto triggers gpu-power-apply. */
    assert(rc_set("gpu_power_mode", "auto") == 0);
    snprintf(gpu_power_mode, sizeof gpu_power_mode, "auto");
    selected = power_profile_index();
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    adjust(+1);
    assert(gpu_power_job != 0 && !strcmp(jobs_double_last, "gpu-power-apply"));
    jobs_double_ended = 1;
    gpu_power_check();
    assert(gpu_power_job == 0);
    puts("PASS NVIDIA GPU unlock, machine GPU power mode, and nvidia-powerd settings rows");

    int graphics = gpu_graphics_index();
    assert(category_of(graphics) == CAT_INPUT && enter_row(graphics + 1) && enter_row(graphics + 2));
    selected = graphics;
    gpu_graphics_auto = 1;
    fail_rc = 1;
    adjust(1);
    assert(gpu_graphics_auto);
    fail_rc = 0;
    adjust(1);
    assert(!gpu_graphics_auto);
    item_text(graphics, line, sizeof line);
    assert(strstr(line, "leave unchanged"));

    jobs_double_last[0] = '\0';
    fake_graphics_status = "mux\tunsupported\ndgpu\tunsupported\nreboot\tunknown\n";
    gpu_graphics_action(graphics + 1);
    assert(gpu_graphics_asked == -1 && !jobs_double_last[0]);
    item_text(graphics + 1, line, sizeof line);
    assert(strstr(line, "not supported"));

    fake_graphics_status = "mux\thybrid\ndgpu\ton\nreboot\t0\n";
    jobs_double_ended = 0;
    gpu_graphics_action(graphics + 1);
    assert(gpu_graphics_asked == graphics + 1 && !jobs_double_last[0]);
    gpu_graphics_action(graphics + 1);
    assert(gpu_graphics_job && !strcmp(jobs_double_last, "gpu-graphics-mux discrete"));
    fake_graphics_status = "mux\tdiscrete\ndgpu\ton\nreboot\t1\n";
    jobs_double_ended = 1;
    gpu_graphics_check();
    item_text(graphics + 1, line, sizeof line);
    assert(!gpu_graphics_job && strstr(line, "direct NVIDIA") && strstr(line, "pending restart"));
    jobs_double_last[0] = '\0';
    gpu_graphics_action(graphics + 2);
    assert(gpu_graphics_asked == -1 && !jobs_double_last[0]);

    fake_graphics_status = "mux\thybrid\ndgpu\ton\nreboot\t0\n";
    gpu_graphics_action(graphics + 2);
    assert(gpu_graphics_asked == graphics + 2 && !jobs_double_last[0] && strstr(notice, "CUDA"));
    gpu_graphics_action(graphics + 2);
    assert(gpu_graphics_job && !strcmp(jobs_double_last, "gpu-graphics-dgpu off"));
    puts("PASS hybrid policy and separate firmware MUX/dGPU choices with confirmation and reboot state");

    rmdir(fake_vm_conf_dir);
    rmdir(fake_vm_disks_dir);
    rmdir(fake_vm_run_dir);
    rmdir(tmpdir);
    puts("PASS test-settings-features: all checks passed.");
    return 0;
}
