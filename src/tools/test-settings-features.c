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
#include <unistd.h>

static char fake_vm_conf_dir[256] = "/tmp/nonexistent-vm-conf";
static char fake_vm_disks_dir[256] = "/tmp/nonexistent-vm-disks";
static char fake_vm_run_dir[256] = "/tmp/nonexistent-vm-run";
#define VM_CONF_DIR fake_vm_conf_dir
#define VM_DISKS_DIR fake_vm_disks_dir
#define VM_APPS_RUN_DIR fake_vm_run_dir
int settings_access(const char *path, int mode);
int settings_kill(pid_t pid, int sig);
#define access settings_access
#define kill settings_kill
#define main settings_main
static void settings_signal_programs(const char *comm_name, int sig) { (void)comm_name; (void)sig; }
#define base_signal_programs settings_signal_programs
#define SETTINGS_RUN_IO fake_settings_run_io
static int fake_settings_run_io(char *const argv[], const void *input, size_t input_len,
                                char *out, size_t size, char *err, size_t err_size,
                                int timeout, unsigned flags);
/* No rc.conf: the one of the machine the test runs on is never read. */
struct conf_field;
static int fake_rc_fields(struct conf_field *fields, size_t count) { (void)fields; (void)count; return -1; }
#define rc_read_fields fake_rc_fields
#include "../progs/settings.c"
#undef rc_read_fields
#undef base_signal_programs
#undef main
#undef kill
#undef access
#include "settings-modules-double.h"
#include "../base/fontmatch.c"
#include "i18n-stub.h"
#include "jobs-double.h"
#include "settings-rows-fixture.h"

/* The rows of Maintenance Windows and of Windows' media are x86-64's alone
 * (locachy_sys.py, has_winmaint). A case that selects one needs them; what the
 * rows do is compiled everywhere, and its cases run everywhere. */
#if defined(__x86_64__)
enum { WINDOWS_ROWS = 1 };
#else
enum { WINDOWS_ROWS = 0 };
#endif

static void fixture_category(int cat)
{
    category = cat;
    build_entries();
}

static void fixture_unique_rows(void)
{
    int saved = category;
    int counts[SR_COUNT + 512] = { 0 };
    for (category = 0; category < NCATS; category++) {
        build_entries();
        assert(nruntime < 512);
        for (int k = 0; k < nentries; k++) {
            int idx = entries[k].idx;
            if (idx < 0) continue;
            assert(setting_category(idx) == category);
            counts[idx]++;
        }
    }
    for (int idx = 0; idx < SR_COUNT + nruntime; idx++) {
        const struct setting_row *r = idx < SR_COUNT ? setting_spec(idx) : setting_row_at(idx);
        int visible = idx >= SR_COUNT || (r && r->provider == SP_SINGLE && setting_row_shown(r));
        assert(counts[idx] == visible);
    }
    category = saved;
    build_entries();
}

static int fixture_row(enum setting_id id, int slot)
{
    build_entries();
    for (int i = 0; i < nruntime; i++)
        if (runtime_rows[i].id == id && runtime_rows[i].slot == slot) return SR_COUNT + i;
    assert(!"runtime row not projected");
    return -1;
}

/* Exercise the commit stage directly when testing a backend transition. */
static void fixture_commit(int dir)
{
    const struct setting_row *r = setting_row_at(selected);
    const struct row_ref *ref = setting_ref(selected);
    assert(r);
    setting_commit(r, ref ? ref->slot : 0, dir);
}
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
int monitor_conf(const char *name, struct monitor_conf *out) { (void)name; (void)out; return 0; }
int monitor_modes(const char *connector, struct monitor_mode *out, int max) { (void)connector; (void)out; (void)max; return -1; }
int monitor_panel_transform(const char *connector) { (void)connector; return -1; }
int monitor_transform(const char *connector) { (void)connector; return 0; }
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
static const char *fake_pair_output = "", *fake_extdisplay_hosts = "";
static int fake_extdisplay_list_status, extdisplay_list_calls;
static const char *fake_winmaint_status = "";
static const char *fake_graphics_status = "";
static const char *fake_nvidia_status = "";
static const char *fake_gpu_power_status = "";
static int fake_gpu_power_installed = 1;
static const char *fake_compute_status = "";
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

/* As libc's: every lookup writes over the last one's result. */
struct passwd *getpwuid(uid_t uid)
{
    static char name[16];
    static struct passwd pw = { .pw_name = name };
    if (uid != 0 && uid != 1000) return NULL;
    snprintf(name, sizeof name, "%s", uid ? "testuser" : "root");
    pw.pw_uid = pw.pw_gid = uid;
    return &pw;
}

static int fake_ssh_admin(char *const argv[], const char *stdin_text, char *out, size_t out_size)
{
    if (out && out_size > 0) out[0] = '\0';
    assert(argv[0] && strcmp(argv[0], SSH_ADMIN_CMD) == 0 && argv[1]);
    (void)getpwuid(0); /* somebody looks up root while the list is open: the user stays the user */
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

static int fake_compute(char *const argv[], char *out, size_t out_size)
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

static void fake_stdout(char *const argv[], char *buf, size_t size)
{
    buf[0] = '\0';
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

static int fake_merged(char *const argv[], char *out, size_t size, int timeout_ms)
{
    if (strcmp(argv[0], LOCACHY_PAIR)) { if (size) out[0] = '\0'; return -1; }
    assert(!strcmp(argv[1], "list") && !strcmp(argv[2], "--machine") && timeout_ms > 0);
    if (!argv[3]) {
        snprintf(out, size, "%s", fake_pair_output);
        return 0;
    }
    assert(!strcmp(argv[3], "--scope") && !strcmp(argv[4], "extdisplay") && !argv[5]);
    extdisplay_list_calls++;
    snprintf(out, size, "%s", fake_extdisplay_hosts);
    return fake_extdisplay_list_status;
}

static int fake_settings_run_io(char *const argv[], const void *input, size_t input_len,
                                char *out, size_t size, char *err, size_t err_size,
                                int timeout, unsigned flags)
{
    if (flags || !out) return base_run_io(argv, input, input_len, out, size, err, err_size, timeout, flags);
    if (!strcmp(argv[0], SSH_ADMIN_CMD)) return fake_ssh_admin(argv, input, out, size);
    if (timeout == 30000) {
        if (err && err_size) err[0] = '\0';
        int rc = fake_compute(argv, out, size);
        if (rc && err && err_size && out && out[0]) {
            base_copy_z(err, err_size, out);
            out[0] = '\0';
        }
        return rc;
    }
    if (err == out && err) return fake_merged(argv, out, size, timeout);
    if (out && size) fake_stdout(argv, out, size);
    return 0;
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
{ (void)x; (void)y; (void)text; (void)fg; (void)bg; }
void screen_flush(void) {}
void screen_bar(const char *title, const char *ime) { (void)title; (void)ime; }
int key_poll_timeout(int fd, int timeout) { (void)fd; (void)timeout; return key_get(); }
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
    fixture_unique_rows();
    assert(setting_category(SR_DISPLAY_CARD) == CAT_INPUT);
    assert(setting_category(SR_EXTD_CARD) == CAT_INPUT);
    assert(setting_category(SR_EXTD_TB_SHARED) == CAT_INPUT);
    assert(setting_category(SR_EXTD_PAIRED_ONLY) == CAT_INPUT);
    assert(setting_category(SR_EXTD_LAN) == CAT_INPUT);
    assert(setting_category(SR_EXTD_CHOOSE_SECONDS) == CAT_INPUT);
    assert(setting_category(SR_EXTD_DEFAULT_HOST) == CAT_INPUT);
    assert(setting_category(SR_EXTD_SEND) == CAT_INPUT && setting_category(SR_EXTD_SEND_SCREENS) == CAT_INPUT);
    assert(setting_category(SR_PAIRED_DEVICES) == CAT_DEVICES);
    assert(setting_category(SR_COMPUTE) == CAT_COMPUTE);
    assert(setting_category(SR_WINMAINT) == CAT_COMPUTE);
    puts("PASS category placement and unique index chain for all new rows");

    /* 2. Display GPU and Extended display GPU selectors. */
    nfake_cards = 0;
    selected = SR_DISPLAY_CARD;
    fixture_commit(+1);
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

    setting_render(SR_DISPLAY_CARD, line, sizeof line);
    assert(strstr(line, "Display GPU") && strstr(line, "< auto >"));
    fixture_commit(+1);
    assert(!strcmp(display_card_cfg, "card0") && test_rc("display_card") && !strcmp(test_rc("display_card"), "card0"));
    assert(reloads == 0); /* takes effect on next start */
    setting_render(SR_DISPLAY_CARD, line, sizeof line);
    assert(strstr(line, "< card0 (i915) >"));
    fixture_commit(+1);
    assert(!strcmp(display_card_cfg, "card1") && !strcmp(test_rc("display_card"), "card1"));
    fixture_commit(+1);
    assert(!strcmp(display_card_cfg, "auto") && !strcmp(test_rc("display_card"), "auto"));

    on_rc("extdisplay_card", "i915", NULL);
    setting_render(SR_EXTD_CARD, line, sizeof line);
    assert(strstr(line, "Extended display GPU") && strstr(line, "< i915 (card0) >"));
    selected = SR_EXTD_CARD;
    fixture_commit(+1);
    assert(!strcmp(extdisplay_card_cfg, "card1") && !strcmp(test_rc("extdisplay_card"), "card1"));
    fixture_commit(-1);
    assert(!strcmp(extdisplay_card_cfg, "card0") && !strcmp(test_rc("extdisplay_card"), "card0"));
    puts("PASS display_card and extdisplay_card cycle auto and sysfs DRM cards");

    /* 3. extdisplay_tb_shared (cycles auto/on/off + queues tb-sync) and extdisplay_paired_only. */
    selected = SR_EXTD_TB_SHARED;
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    fixture_commit(+1);
    assert(extd_tb_shared == 1 && test_rc("extdisplay_tb_shared") && !strcmp(test_rc("extdisplay_tb_shared"), "1"));
    assert(tb_sync_job != 0 && !strcmp(jobs_double_last, "tb-sync"));
    setting_render(SR_EXTD_TB_SHARED, line, sizeof line);
    assert(strstr(line, "< on >") && strstr(line, "working..."));
    jobs_double_ended = 1;
    poll_settings_jobs(&tb_sync_job);
    assert(tb_sync_job == 0 && strstr(notice, "Thunderbolt filter updated"));

    fixture_commit(+1);
    assert(extd_tb_shared == 0 && !strcmp(test_rc("extdisplay_tb_shared"), "0") && !strcmp(jobs_double_last, "tb-sync"));
    poll_settings_jobs(&tb_sync_job);
    fixture_commit(+1);
    assert(extd_tb_shared == -1 && test_rc("extdisplay_tb_shared") == NULL && !strcmp(jobs_double_last, "tb-sync"));
    poll_settings_jobs(&tb_sync_job);

    selected = SR_EXTD_PAIRED_ONLY;
    assert(!extd_paired_only);
    fixture_commit(+1);
    assert(extd_paired_only == 1 && test_rc("extdisplay_paired_only") && !strcmp(test_rc("extdisplay_paired_only"), "1"));
    fixture_commit(-1);
    assert(extd_paired_only == 0 && !strcmp(test_rc("extdisplay_paired_only"), "0"));
    puts("PASS extdisplay_tb_shared triggers tb-sync and extdisplay_paired_only toggles cleanly");

    /* 3b. Lobby rows: one place in Display & Monitor, bounded countdown, peer ID as host. */
    fixture_category(CAT_INPUT);
    int paired_only_k = entry_of(SR_EXTD_PAIRED_ONLY);
    assert(paired_only_k >= 0 && entry_of(SR_EXTD_LAN) == paired_only_k + 1 &&
           entry_of(SR_EXTD_CHOOSE_SECONDS) == paired_only_k + 2 && entry_of(SR_EXTD_DEFAULT_HOST) == paired_only_k + 3);
    const char *lan_key = rc_bindings[RB_EXTD_LAN].key;
    /* The runner compiles this source by absolute path. Read the shipped rc.conf,
     * not the settings default in memory or the fixture's runtime rc store. */
    char rc_template[1024], lan_default[16] = "";
    const char *file_name = strrchr(__FILE__, '/');
    int path_len = snprintf(rc_template, sizeof rc_template, "%.*s/../rc.conf",
                            file_name ? (int)(file_name - __FILE__) : 1, file_name ? __FILE__ : ".");
    assert(path_len > 0 && (size_t)path_len < sizeof rc_template);
    struct conf_field lan_field[] = { { lan_key, lan_default, sizeof lan_default, 0 } };
    assert(conf_read_fields(rc_template, lan_field, 1) == 0 && !strcmp(lan_default, "0"));
    on_rc(lan_key, lan_default, NULL);
    assert(!extd_lan);
    selected = SR_EXTD_LAN;
    fixture_commit(+1);
    assert(extd_lan == 1 && !strcmp(test_rc(lan_key), "1"));
    int tor_saved = tor_on;
    tor_on = 1;
    setting_render(SR_EXTD_LAN, line, sizeof line);
    assert(strstr(line, "(off while full-system Tor is on)"));
    tor_on = 0;
    setting_render(SR_EXTD_LAN, line, sizeof line);
    assert(!strstr(line, "full-system Tor"));
    fixture_commit(-1);
    assert(extd_lan == 0 && !strcmp(test_rc(lan_key), "0"));
    tor_on = tor_saved;
    puts("PASS extdisplay_lan defaults to off, toggles both ways and shows the Tor note");
    static const struct { const char *value; int want; } choose_values[] = {
        { NULL, 3 }, { "0", 0 }, { "30", 30 }, { "31", 3 }, { "-1", 3 }, { "2x", 3 }, { "", 3 },
    };
    for (size_t i = 0; i < sizeof choose_values / sizeof *choose_values; i++) {
        on_rc("extdisplay_choose_seconds", choose_values[i].value, NULL);
        assert(extd_choose_seconds == choose_values[i].want);
    }
    on_rc("extdisplay_choose_seconds", "0", NULL);
    setting_render(SR_EXTD_CHOOSE_SECONDS, line, sizeof line);
    assert(strstr(line, "Extended display countdown (s)") && strstr(line, "< 0 >"));
    selected = SR_EXTD_CHOOSE_SECONDS;
    fixture_commit(-1);
    assert(extd_choose_seconds == 0 && !strcmp(test_rc("extdisplay_choose_seconds"), "0"));
    fixture_commit(+1);
    assert(extd_choose_seconds == 1 && !strcmp(test_rc("extdisplay_choose_seconds"), "1") &&
           strstr(notice, "Extended display countdown saved: 1 s."));
    on_rc("extdisplay_choose_seconds", "30", NULL);
    fixture_commit(+1);
    assert(extd_choose_seconds == 30 && !strcmp(test_rc("extdisplay_choose_seconds"), "30"));
    fail_rc = 1;
    fixture_commit(-1);
    assert(extd_choose_seconds == 30 && !strcmp(test_rc("extdisplay_choose_seconds"), "30") && strstr(notice, "Cannot write"));
    fail_rc = 0;

    fake_pair_installed = 1;
    fake_pair_output = "locachy_peers: skipping invalid peer record /fixture/bad.json\n"
                       "1111111111111111\tMac\textdisplay\t2026-12-19T00:00:00Z\taa\n"
                       "2222222222222222\tMac\tcompute,extdisplay\t2026-12-19T01:00:00Z\tbb\n"
                       "3333333333333333\tStudio\tcompute\t2026-12-19T02:00:00Z\tcc\n";
    on_rc("extdisplay_default_host", "", NULL);
    paired_hosts(0);
    setting_render(SR_EXTD_DEFAULT_HOST, line, sizeof line);
    assert(paired_peers_count == 3 && strstr(line, "Extended display default host") && strstr(line, "None"));
    on_rc("extdisplay_default_host", "2222222222222222", NULL);
    paired_hosts(0);
    setting_render(SR_EXTD_DEFAULT_HOST, line, sizeof line);
    assert(strstr(line, "Mac (2222222222222222)"));
    on_rc("extdisplay_default_host", "3333333333333333", NULL); /* paired, but not for extended display */
    paired_hosts(0);
    setting_render(SR_EXTD_DEFAULT_HOST, line, sizeof line);
    assert(strstr(line, "3333333333333333 (not listed)"));
    fake_pair_installed = 0;
    paired_hosts(0);
    setting_render(SR_EXTD_DEFAULT_HOST, line, sizeof line);
    assert(paired_peers_count == -1 && strstr(line, "3333333333333333 (not checked)"));

    fake_pair_installed = 1;
    fake_extdisplay_hosts = "locachy_peers: skipping invalid peer record /fixture/bad.json\n"
                            "1111111111111111\tMac\textdisplay\t2026-12-19T00:00:00Z\taa\n"
                            "2222222222222222\tMac\tcompute,extdisplay\t2026-12-19T01:00:00Z\tbb\n"
                            "4444444444444444\t\textdisplay\t2026-12-19T03:00:00Z\tdd\n";
    on_rc("extdisplay_default_host", "", NULL);
    nfake_keys = fake_key_pos = 0;
    fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = '\n';
    selected = SR_EXTD_DEFAULT_HOST;
    settings_focus_to(SETTINGS_ROW, 0);
    assert(setting_dispatch('\n') && extdisplay_list_calls == 1 && fake_key_pos == nfake_keys);
    assert(!strcmp(test_rc("extdisplay_default_host"), "2222222222222222") && !strcmp(extd_default_name, "Mac"));
    setting_render(SR_EXTD_DEFAULT_HOST, line, sizeof line);
    assert(strstr(line, "Mac (2222222222222222)") && !strstr(line, "psk") && !strstr(notice, "psk"));

    nfake_keys = fake_key_pos = 0;
    fake_keys[nfake_keys++] = 27;
    assert(setting_dispatch('\n') && extdisplay_list_calls == 2 &&
           !strcmp(test_rc("extdisplay_default_host"), "2222222222222222"));
    nfake_keys = fake_key_pos = 0;
    fake_keys[nfake_keys++] = K_UP;
    fake_keys[nfake_keys++] = K_UP;
    fake_keys[nfake_keys++] = '\n';
    assert(setting_dispatch('\n') && extdisplay_list_calls == 3);
    assert(test_rc("extdisplay_default_host") && !test_rc("extdisplay_default_host")[0] && !extd_default_host[0]);
    setting_render(SR_EXTD_DEFAULT_HOST, line, sizeof line);
    assert(strstr(line, "None"));

    fake_extdisplay_list_status = 1;
    fake_extdisplay_hosts = "locachy-pair: test peer store unreadable\n";
    nfake_keys = fake_key_pos = 0;
    fake_keys[nfake_keys++] = 27;
    assert(setting_dispatch('\n') && extdisplay_list_calls == 4 && !test_rc("extdisplay_default_host")[0]);
    assert(strstr(notice, "Cannot list paired hosts: locachy-pair: test peer store unreadable"));
    fake_extdisplay_list_status = 0;
    fake_pair_installed = 0;
    rc_set("extdisplay_choose_seconds", NULL);
    rc_set("extdisplay_default_host", NULL);
    on_rc("extdisplay_choose_seconds", NULL, NULL);
    on_rc("extdisplay_default_host", NULL, NULL);
    puts("PASS extdisplay countdown is bounded and default host stores a live extdisplay peer ID or None");

    /* 3c. Whether paired computers may show this screen while Extended display is
     * open: a permission beside its other rows, off as shipped. */
    char send_default[8] = "", screens_default[8] = "";
    struct conf_field send_fields[] = { { "extdisplay_send", send_default, sizeof send_default, 0 },
                                        { "extdisplay_send_screens", screens_default, sizeof screens_default, 0 } };
    assert(conf_read_fields(rc_template, send_fields, 2) == 0 && !strcmp(send_default, "0") && !strcmp(screens_default, "only"));
    fixture_category(CAT_INPUT);
    int send_k = entry_of(SR_EXTD_SEND);
    assert(send_k == entry_of(SR_EXTD_DEFAULT_HOST) + 1 && entry_of(SR_EXTD_SEND_SCREENS) == send_k + 2);
    assert(!strcmp(entries[send_k + 1].text, "Only while Extended display is open. Nothing is sent until one of them asks."));
    on_rc("extdisplay_send", send_default, NULL);
    setting_render(SR_EXTD_SEND, line, sizeof line);
    assert(!extd_send && strstr(line, "Allow paired computers to show this screen") && strstr(line, "[OFF]"));
    selected = SR_EXTD_SEND;
    int send_reloads = reloads;
    fixture_commit(+1);
    setting_render(SR_EXTD_SEND, line, sizeof line);
    assert(extd_send && !strcmp(test_rc("extdisplay_send"), "1") && strstr(line, "[ON ]") &&
           strstr(notice, "While Extended display is open, paired computers may show this computer's screen"));
    fail_rc = 1;
    fixture_commit(-1);
    fail_rc = 0;
    assert(extd_send && !strcmp(test_rc("extdisplay_send"), "1") && strstr(notice, "Cannot write"));
    fixture_commit(-1);
    assert(!extd_send && !strcmp(test_rc("extdisplay_send"), "0") && strstr(notice, "cannot show this computer's screen"));
    assert(reloads == send_reloads); /* nothing runs for it: extdisplay reads rc.conf itself */
    assert(rc_bindings[RB_EXTD_SEND].flags & RC_EXTD_LOBBY); /* S there changes it too: read again with the default host */
    selected = SR_EXTD_SEND_SCREENS;
    on_rc("extdisplay_send_screens", "bogus", NULL);
    setting_render(SR_EXTD_SEND_SCREENS, line, sizeof line);
    assert(!extd_send_screens && strstr(line, "Screens while it is shown elsewhere") && strstr(line, "only there >"));
    fixture_commit(+1);
    assert(extd_send_screens == 1 && !strcmp(test_rc("extdisplay_send_screens"), "extend"));
    fixture_commit(+1);
    assert(extd_send_screens == 0 && !strcmp(test_rc("extdisplay_send_screens"), "only"));
    rc_set("extdisplay_send", NULL);
    rc_set("extdisplay_send_screens", NULL);
    puts("PASS extdisplay_send is a permission, off as shipped, and toggles both ways without touching process 1");

    /* 4. Paired devices: count parsing + terminal launch (no secrets). */
    fake_pair_installed = 0;
    paired_hosts(0);
    assert(paired_peers_count == -1);
    setting_render(SR_PAIRED_DEVICES, line, sizeof line);
    assert(strstr(line, "Paired devices") && strstr(line, "Manage"));
    selected = SR_PAIRED_DEVICES;
    assert(setting_dispatch('\n'));
    assert(term_calls == 0 && strstr(notice, "locachy-pair is not installed"));

    fake_pair_installed = 1;
    fake_pair_output = "0123456789abcdef\tWork Mac\textdisplay,compute\t2026-11-23T00:00:00Z\taabbccdd\n"
                       "fedcba9876543210\tStudio\tcompute\t2026-11-23T01:00:00Z\t11223344\n";
    paired_hosts(0);
    assert(paired_peers_count == 2);
    setting_render(SR_PAIRED_DEVICES, line, sizeof line);
    assert(strstr(line, "2 paired"));
    assert(setting_opens(setting_row_at(SR_PAIRED_DEVICES)));
    selected = SR_PAIRED_DEVICES;
    assert(setting_dispatch('\n'));
    assert(term_calls == 1 && strstr(term_last, "/usr/bin/sudo " LOCACHY_PAIR " list"));
    assert(!strstr(term_last, "psk") && !strstr(notice, "psk"));
    puts("PASS paired devices parses list --machine count and opens terminal with sudo locachy-pair list");

    /* 4b. Dedicated 5-row SSH Server (sshd) section under CAT_NETWORK, cleanly
     * separated from Tailscale (3 rows). */

    assert(setting_category(SR_SSH) == CAT_NETWORK);
    assert(setting_category(SR_SSH_HOST) == CAT_NETWORK);
    fixture_category(CAT_NETWORK);
    int ts_title_k = -1, ssh_title_k = -1, ts_rows = 0, ssh_rows = 0;
    for (int k = 0; k < nentries; k++) {
        if (entries[k].idx == E_TITLE && strcmp(entries[k].text, "Tailscale") == 0) ts_title_k = k;
        if (entries[k].idx == E_TITLE && strcmp(entries[k].text, "SSH Server (sshd)") == 0) ssh_title_k = k;
        if (setting_row_at(entries[k].idx) && setting_row_at(entries[k].idx)->section == SS_TS) ts_rows++;
        if (setting_row_at(entries[k].idx) && setting_row_at(entries[k].idx)->section == SS_SSH) ssh_rows++;
    }
    assert(ts_title_k >= 0 && entries[ts_title_k + 4].idx == E_GAP &&
           ssh_title_k == ts_title_k + 5 && ts_rows == 3 && ssh_rows == 5);
    assert(!setting_opens(setting_row_at(SR_SSH)) && setting_opens(setting_row_at(SR_SSH_PORT)) && !setting_opens(setting_row_at(SR_SSH_PASSWORD)) &&
           setting_opens(setting_row_at(SR_SSH_KEYS)) && setting_opens(setting_row_at(SR_SSH_HOST)));

    /* Row 0: SSH server (sshd) mode cycling: Off -> Tailscale only -> LAN & Tailscale -> Off. */
    selected = SR_SSH;
    reloads = ssh_reload_calls = 0;
    tailscale_enabled = 0;
    tor_on = 0;
    ssh_service_on = ssh_listen_lan = 0;
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "SSH server (sshd)") && strstr(line, "< Off >"));

    fail_rc = 1;
    fixture_commit(+1);
    assert(!ssh_service_on && !test_rc("service_tailnet_ssh") && reloads == 0 && ssh_reload_calls == 0);
    fail_rc = 0;

    fixture_commit(+1); /* Off -> Tailscale only (even while Tailscale is off: fail-closed note shown) */
    assert(ssh_service_on == 1 && ssh_listen_lan == 0 && ssh_mode_value() == 1);
    assert(!strcmp(test_rc("service_tailnet_ssh"), TAILNET_SSH_SERVICE));
    assert(!strcmp(test_rc("ssh_listen"), "tailscale"));
    assert(!test_rc("service_compute") && reloads == 1 && ssh_reload_calls == 1);
    assert(strstr(notice, "Tailscale is off"));
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "< Tailscale only >") && strstr(line, "(Tailscale is off)"));

    tor_on = 1;
    tailscale_enabled = 1;
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "< Tailscale only >") && !strstr(line, "(Tailscale is off)") &&
           strstr(line, "(blocked while Tor is on)"));

    fixture_commit(+1); /* Tailscale only -> LAN & Tailscale */
    assert(ssh_service_on == 1 && ssh_listen_lan == 1 && ssh_mode_value() == 2);
    assert(!strcmp(test_rc("service_tailnet_ssh"), TAILNET_SSH_SERVICE));
    assert(!strcmp(test_rc("ssh_listen"), "lan"));
    assert(reloads == 2 && ssh_reload_calls == 2 && strstr(notice, "blocked while Tor is on"));
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "< LAN & Tailscale >") && strstr(line, "(blocked while Tor is on)"));
    tor_on = 0;
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "< LAN & Tailscale >") && !strstr(line, "blocked while Tor"));

    fixture_commit(+1); /* LAN & Tailscale -> Off */
    assert(ssh_service_on == 0 && ssh_mode_value() == 0 && !test_rc("service_tailnet_ssh"));
    assert(reloads == 3 && ssh_reload_calls == 3);
    fixture_commit(-1); /* Off -> LAN & Tailscale via Left */
    assert(ssh_service_on == 1 && ssh_listen_lan == 1 && ssh_mode_value() == 2);
    fixture_commit(-1); /* LAN & Tailscale -> Tailscale only */
    assert(ssh_service_on == 1 && ssh_listen_lan == 0 && ssh_mode_value() == 1);
    fixture_commit(-1); /* Tailscale only -> Off */
    assert(ssh_service_on == 0 && ssh_mode_value() == 0);
    on_rc("service_tailnet_ssh", TAILNET_SSH_SERVICE, NULL);
    on_rc("ssh_listen", "lan", NULL);
    assert(ssh_service_on == 1 && ssh_listen_lan == 1 && ssh_mode_value() == 2);
    on_rc("ssh_listen", "tailscale", NULL);
    assert(ssh_listen_lan == 0 && ssh_mode_value() == 1);
    on_rc("service_tailnet_ssh", "", NULL);
    assert(ssh_service_on == 0 && ssh_mode_value() == 0);

    /* Row 1: sshd port validation and persistence. */
    selected = SR_SSH_PORT;
    assert(ssh_port == 22);
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "sshd port") && strstr(line, "22   (Enter)"));
    int reloads_before_port = ssh_reload_calls;
    push_keys_str("\x15" "0", '\n'); /* Ctrl+U then "0" -> rejected */
    settings_tcp_port(0);
    assert(ssh_port == 22 && !test_rc("ssh_port") && strstr(notice, "Invalid sshd port") &&
           ssh_reload_calls == reloads_before_port);
    push_keys_str("\x15" "70000", '\n');
    settings_tcp_port(0);
    assert(ssh_port == 22 && !test_rc("ssh_port") && strstr(notice, "Invalid sshd port"));
    push_keys_str("\x15" "abc", '\n');
    settings_tcp_port(0);
    assert(ssh_port == 22 && !test_rc("ssh_port") && strstr(notice, "Invalid sshd port"));
    push_keys_str("\x15" "2222", '\n');
    settings_tcp_port(0);
    assert(ssh_port == 2222 && test_rc("ssh_port") && !strcmp(test_rc("ssh_port"), "2222") &&
           ssh_reload_calls == reloads_before_port + 1);
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "2222   (Enter)"));
    on_rc("ssh_port", "22", NULL);
    assert(ssh_port == 22);
    on_rc("ssh_port", "99999", NULL);
    assert(ssh_port == 22);

    /* Row 2: sshd password login toggle. */
    selected = SR_SSH_PASSWORD;
    assert(ssh_password == 0);
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "sshd password login") && strstr(line, "[OFF]"));
    int reloads_before_pw = ssh_reload_calls;
    fixture_commit(+1);
    assert(ssh_password == 1 && !strcmp(test_rc("ssh_password"), "1") &&
           ssh_reload_calls == reloads_before_pw + 1 && strstr(notice, "root login stays disabled"));
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "[ON ]"));
    fixture_commit(+1);
    assert(ssh_password == 0 && !strcmp(test_rc("ssh_password"), "0") &&
           ssh_reload_calls == reloads_before_pw + 2 && strstr(notice, "public key only"));
    on_rc("ssh_password", "1", NULL);
    assert(ssh_password == 1);
    on_rc("ssh_password", "0", NULL);
    assert(ssh_password == 0);

    /* Row 3: sshd AuthorizedKeys count, modal add, and double-Delete remove. */
    fake_ssh_installed = 1;
    fake_ssh_keys_list[0] = '\0';
    ssh_load_keys(NULL, 0);
    setting_render(SR_SSH_KEYS, line, sizeof line);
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
    setting_render(SR_SSH_KEYS, line, sizeof line);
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
    setting_render(SR_SSH_KEYS, line, sizeof line);
    assert(strstr(line, "0 keys   (Enter)"));

    /* Row 4: sshd host key fingerprint display + two-Enter regen + reset on cursor move. */
    fake_ssh_host_fp[0] = '\0';
    ssh_host_key(0);
    ui_repeat_clear(&settings_repeat);
    setting_render(SR_SSH_HOST, line, sizeof line);
    assert(strstr(line, "sshd host key") && strstr(line, "not generated yet   (Enter: generate)"));
    snprintf(fake_ssh_host_fp, sizeof fake_ssh_host_fp, "SHA256:initialhostfp");
    ssh_host_key(0);
    setting_render(SR_SSH_HOST, line, sizeof line);
    assert(strstr(line, "SHA256:initialhostfp   (Enter: regenerate)"));
    /* First Enter asks confirmation; cursor move clears confirmation. */
    selected = SR_SSH_HOST;
    ssh_regen_calls = 0;
    ssh_host_key(1);
    assert(settings_repeat.action == REP_SSH_HOSTKEY && ssh_regen_calls == 0 && strstr(notice, "Enter again"));
    fixture_category(CAT_NETWORK);
    page_move(-1);
    assert(selected == SR_SSH_KEYS && settings_repeat.action == 0);
    /* A failed regeneration keeps the fingerprint and clears the confirmation. */
    selected = SR_SSH_HOST;
    ssh_host_key(1);
    ssh_admin_fail_next = 1;
    ssh_host_key(1);
    assert(ssh_regen_calls == 0 && settings_repeat.action == 0 && strstr(notice, "Cannot regenerate sshd host key"));
    assert(!strcmp(ssh_host_fp, "SHA256:initialhostfp"));
    /* Two consecutive Enters regenerate and update cached fingerprint. */
    selected = SR_SSH_HOST;
    ssh_host_key(1);
    assert(settings_repeat.action == REP_SSH_HOSTKEY && ssh_regen_calls == 0);
    ssh_host_key(1);
    assert(settings_repeat.action == 0 && ssh_regen_calls == 1 &&
           !strcmp(ssh_host_fp, "SHA256:regenfp1") && strstr(notice, "known_hosts"));
    setting_render(SR_SSH_HOST, line, sizeof line);
    assert(strstr(line, "SHA256:regenfp1   (Enter: regenerate)"));
    /* Verify sshd row hints are non-empty and match actions. */
    char ssh_hint[256];
    row_hint_text(setting_row_at(SR_SSH_PORT), ssh_hint, sizeof ssh_hint);
    assert(strstr(ssh_hint, "port"));
    row_hint_text(setting_row_at(SR_SSH_KEYS), ssh_hint, sizeof ssh_hint);
    assert(strstr(ssh_hint, "AuthorizedKeys"));
    row_hint_text(setting_row_at(SR_SSH_HOST), ssh_hint, sizeof ssh_hint);
    assert(strstr(ssh_hint, "host key"));
    puts("PASS dedicated 5-row SSH Server (sshd) section: mode, port, password, AuthorizedKeys, host key");

    /* 5. Compute node rows: service_compute (SIGHUP), compute_bind_tb (tb-sync), compute_gpu. */
    reloads = 0;
    selected = SR_COMPUTE;
    fixture_commit(+1);
    assert(compute_on == 1 && test_rc("service_compute") && !strcmp(test_rc("service_compute"), COMPUTE_SERVICE));
    assert(reloads == 1);
    fixture_commit(-1);
    assert(compute_on == 0 && test_rc("service_compute") == NULL && reloads == 2);

    selected = SR_COMPUTE_TB;
    jobs_double_last[0] = '\0';
    fixture_commit(+1);
    assert(compute_bind_tb == 1 && !strcmp(test_rc("compute_bind_tb"), "1") && !strcmp(jobs_double_last, "tb-sync"));
    poll_settings_jobs(&tb_sync_job);

    selected = SR_COMPUTE_GPU;
    assert(compute_gpu == 1);
    fixture_commit(+1);
    assert(compute_gpu == 0 && !strcmp(test_rc("compute_gpu"), "0"));
    fixture_commit(+1);
    assert(compute_gpu == 1 && !strcmp(test_rc("compute_gpu"), "1"));
    on_rc("compute_gpu", "0", NULL);
    assert(compute_gpu == 0);
    on_rc("compute_gpu", "", NULL);
    assert(compute_gpu == 1);

    /* Compute status TSV parsing, 6-row rendering, SSH config viewer + clipboard copy, and Compute Node Manager TUI. */
    assert(setting_category(SR_COMPUTE_STORAGE) == CAT_COMPUTE &&
           setting_category(SR_COMPUTE_MANAGER) == CAT_COMPUTE &&
           setting_category(SR_COMPUTE_SSH) == CAT_COMPUTE);
    assert(!setting_opens(setting_row_at(SR_COMPUTE_STORAGE)) && setting_opens(setting_row_at(SR_COMPUTE_MANAGER)) && setting_opens(setting_row_at(SR_COMPUTE_SSH)));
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
        "\t1\t4242\t2026-11-29T10:00:00Z\t\t/dev/net/tun:/dev/net/tun\n"
        "vm\tdevvm\t0\t4096\t4\t2222\troot\n";
    compute_on = 1;
    snprintf(compute_storage_cfg, sizeof compute_storage_cfg, "data");
    load_compute_status();
    assert(compute_snap.loaded && compute_snap.daemon_running && compute_snap.nimages == 1 &&
           compute_snap.nenvs == 1 &&
           compute_snap.nvms == 1 && compute_snap.nvms_running == 0 &&
           strcmp(compute_snap.envs[0].volumes, "data:/volumes/data:rw") == 0 &&
           strcmp(compute_snap.envs[0].memory_max, "16G") == 0 &&
           strcmp(compute_snap.envs[0].cpu_max, "800000 100000") == 0 &&
           strcmp(compute_snap.envs[0].workdir, "/root") == 0 &&
           strcmp(compute_snap.images[0].verification, "user-sha256") == 0 &&
           strcmp(compute_snap.images[0].guest_init, "/sbin/init") == 0 && !compute_snap.images[0].catalog_product[0]);
    /* The instance's columns (10-12) and fields after the reserved column (13). */
    assert(compute_snap.envs[0].running && compute_snap.envs[0].pid == 4242 &&
           strcmp(compute_snap.envs[0].since, "2026-11-29T10:00:00Z") == 0 &&
           compute_snap.nenvs_running == 1 &&
           strcmp(compute_snap.envs[0].devices, "/dev/net/tun:/dev/net/tun") == 0);
    setting_render(SR_COMPUTE, line, sizeof line);
    assert(strstr(line, "port 27184, running"));
    setting_render(SR_COMPUTE_GPU, line, sizeof line);
    assert(strstr(line, "3 CDI GPU device(s): example.test/gpu"));
    setting_render(SR_COMPUTE_STORAGE, line, sizeof line);
    assert(compute_snap.storage_nosuid == 1 && strstr(line, "data") && strstr(line, "m: unmount") &&
           strstr(line, "Podman store nosuid") &&
           !strstr(line, "no guest setuid/nested containers"));
    row_hint_text(setting_row_at(SR_COMPUTE_STORAGE), line, sizeof line);
    assert(!strcmp(line, "Left/Right: choose compute storage volume   m: mount or unmount selected volume."));
    setting_render(SR_COMPUTE_MANAGER, line, sizeof line);
    assert(strstr(line, "imgs:1") && strstr(line, "envs:1/1") && !strstr(line, "jobs:") && strstr(line, "vms:0/1"));
    setting_render(SR_COMPUTE_SSH, line, sizeof line);
    assert(strstr(line, "ssh compute-node -p 22222"));

    {
        struct compute_mgr_ctx mctx;
        compute_mgr_rebuild(&mctx);
        assert(strstr(mctx.info[1], "Podman store: nosuid") && strstr(mctx.info[1], "[MOUNTED]"));
        compute_parse_status_tsv("meta\tstorage_volume\tdata\nmeta\tstorage_mounted\t1\n"
                                 "meta\tstorage_nosuid\t0\nmeta\tstorage_error\tnosuid check failed\n");
        compute_mgr_rebuild(&mctx);
        assert(strstr(mctx.info[1], "Podman store: status unavailable") && !strstr(mctx.info[1], "Podman store: ready"));
        setting_render(SR_COMPUTE_STORAGE, line, sizeof line);
        assert(strstr(line, "Podman store: status unavailable") && !strstr(line, "Podman store nosuid"));
        load_compute_status();
    }

    /* Client SSH config viewer copies to clipboard on Ctrl+C (the shared copy
     * action; the viewer shows "Copied") and exits cleanly on Esc. */
    fake_compute_ssh_config = "Host compute-node\n    HostName 100.64.0.9\n    User alice\n    Port 22222\n";
    fake_compute_exec_rc = 0;
    clip_calls = 0;
    clip_last[0] = '\0';
    push_keys_str("\003", 27);
    compute_view_ssh_config();
    assert(clip_calls == 1 && strstr(clip_last, "Host compute-node") && strstr(notice, "Closed client SSH config"));

    /* Single-page Compute Node Manager TUI (ui_app_run, zero tabs). Rows come
     * directly from compute_mgr_rebuild (default env, envs, + New container,
     * images, + Download, VMs, + Create, storage, SSH config, pairing, API port).
     * On env(train1): x twice resets it; on vm(devvm): s stops it; Esc leaves. */
    int mgr_env = -1, mgr_new_env = -1, mgr_vm = -1, mgr_new_vm = -1;
    {
        struct compute_mgr_ctx mctx;
        memset(&mctx, 0, sizeof mctx);
        compute_mgr_rebuild(&mctx);
        for (int i = 0; i < mctx.nrows; i++) {
            int kind = mctx.rows[i].kind;
            if (kind == CMR_ENV && mgr_env < 0) mgr_env = i;
            else if (kind == CMR_NEW_ENV) mgr_new_env = i;
            else if (kind == CMR_VM && mgr_vm < 0) mgr_vm = i;
            else if (kind == CMR_NEW_VM) mgr_new_vm = i;
        }
        assert(mctx.rows[0].kind == CMR_DEFAULT && mgr_env > 0 && mgr_env < mgr_new_env &&
               mgr_new_env < mgr_vm && mgr_vm < mgr_new_vm);
    }
    compute_exec_calls = 0;
    compute_exec_log[0] = '\0';
    nfake_keys = fake_key_pos = 0;
    for (int d = 0; d < mgr_env; d++) fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = 'x';
    fake_keys[nfake_keys++] = 'x';
    for (int d = mgr_env; d < mgr_vm; d++) fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = 's';
    fake_keys[nfake_keys++] = 27;
    manage_compute_node();
    assert(compute_exec_calls == 2 && fake_key_pos == nfake_keys &&
           strcmp(compute_exec_log, "env reset train1;vm stop devvm") == 0);

    /* Interactive Container Settings form (Edit mode via 'e' on the default row). Its rows
     * are the form's own: 2 GPU, 3 network, 4 memory, 5 CPU, 6 workdir, 7 start at boot,
     * COMPUTE_ENV_INIT_ROW the guest init, COMPUTE_ENV_VOL_ROW the env's own volume (kept
     * although storage lists none here), then the host mount add row, the env's device, and
     * the add-device row; Save is the last row (K_EOL). Only what changed is sent. */
    int mem_presets[MAX_DYN_PRESETS] = {0};
    int nmp = 1 + compute_host_presets(PRESET_ENV_MEM, mem_presets + 1, MAX_DYN_PRESETS - 1);
    assert(nmp >= 2);
    int mi = 0;
    for (int i = 0; i < nmp; i++) {
        if (mem_presets[i] == 16) { mi = i; break; }
    }
    char want_mem_arg[48];
    int mem_next = mem_presets[(mi + 1) % nmp];
    if (mem_next) snprintf(want_mem_arg, sizeof want_mem_arg, "--memory %dG --autostart --clear-devices", mem_next);
    else base_copy_z(want_mem_arg, sizeof want_mem_arg, "--memory  --autostart --clear-devices");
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
    int nmp32 = 1 + compute_host_presets(PRESET_ENV_MEM, mem_presets + 1, MAX_DYN_PRESETS - 1);
    assert(nmp32 >= 2 && mem_presets[nmp32 - 1] == 32);
    int vm_mem_p[MAX_DYN_PRESETS], vm_cpu_p[MAX_DYN_PRESETS];
    int nvm32 = compute_host_presets(PRESET_VM_MEM, vm_mem_p, MAX_DYN_PRESETS);
    int nvc8 = compute_host_presets(PRESET_VM_CPU, vm_cpu_p, MAX_DYN_PRESETS);
    assert(nvm32 >= 2 && vm_mem_p[nvm32 - 1] == 32768);
    assert(nvc8 >= 2 && vm_cpu_p[nvc8 - 1] == 8);
    compute_snap.host_mem_bytes = 4ULL * 1024ULL * 1024ULL * 1024ULL;
    compute_snap.host_cpus = 2;
    int nmp4 = 1 + compute_host_presets(PRESET_ENV_MEM, mem_presets + 1, MAX_DYN_PRESETS - 1);
    assert(nmp4 >= 2 && mem_presets[nmp4 - 1] == 4);
    int nvm4 = compute_host_presets(PRESET_VM_MEM, vm_mem_p, MAX_DYN_PRESETS);
    int nvc2 = compute_host_presets(PRESET_VM_CPU, vm_cpu_p, MAX_DYN_PRESETS);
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

    int nvm_host = compute_host_presets(PRESET_VM_MEM, vm_mem_p, MAX_DYN_PRESETS);
    int nvc_host = compute_host_presets(PRESET_VM_CPU, vm_cpu_p, MAX_DYN_PRESETS);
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

    /* Env rows show running status, PID, start time and devices; the
     * inventory line counts running envs, not sessions. */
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
        memset(&mctx, 0, sizeof mctx);
        load_compute_status();
        compute_mgr_rebuild(&mctx);
        compute_mgr_format(mgr_env, line, sizeof line, &mctx);
        assert(strstr(line, "train1") && strstr(line, "RUNNING") && !strstr(line, "connection") &&
               strstr(line, "pid 4242 since 2026-11-29T10:00:00Z") && strstr(line, "dev=/dev/net/tun:/dev/net/tun"));
        assert(strstr(mctx.info[2], "1/1 envs"));

        /* Column 13 carries structured activity summary when reported. */
        compute_parse_status_tsv(
            "meta\tservice_enabled\t1\nmeta\tdaemon_running\t1\nmeta\tport\t27184\n"
            "env\ttrain1\tpytorch-cu12\t1\tnone\t\t\t16G\t\t/root\t1\t4242\t2026-11-29T10:00:00Z\t"
            "1 SSH; GPU active\t/dev/net/tun:/dev/net/tun\t1\t\t/sbin/init\n");
        assert(strcmp(compute_snap.envs[0].activity, "1 SSH; GPU active") == 0);
        compute_mgr_rebuild(&mctx);
        compute_mgr_format(0, line, sizeof line, &mctx);
        assert(strstr(line, "RUNNING (1 SSH; GPU active)"));
        compute_mgr_format(mgr_env, line, sizeof line, &mctx);
        assert(strstr(line, "RUNNING (1 SSH; GPU active)") && strstr(line, "pid 4242 since 2026-11-29T10:00:00Z"));
        fake_compute_status = status_running;
        load_compute_status();
    }

    /* s on a running env asks first, then env stop. */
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
        memset(&mctx, 0, sizeof mctx);
        int nrows = compute_mgr_rebuild(&mctx), err = -1;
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
        struct ui_app app = { .list_sel = err };
        assert(compute_mgr_event(&app, UI_APP_EV_ACTIVATE, err, 0, 0, NULL, &mctx) == UI_APP_REDRAW);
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
    setting_render(SR_COMPUTE_STORAGE, line, sizeof line);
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
    if (WINDOWS_ROWS) {
        selected = SR_WINMAINT;
        assert(winmaint_size_gib == 48);
        fixture_commit(+1);
        assert(winmaint_size_gib == 64 && !strcmp(test_rc("winmaint_size_gib"), "64"));
        fixture_commit(+1);
        assert(winmaint_size_gib == 96);
        fixture_commit(+1);
        assert(winmaint_size_gib == 128);
        fixture_commit(+1);
        assert(winmaint_size_gib == 40);
        fixture_commit(-1);
        assert(winmaint_size_gib == 128);
    }
    on_rc("winmaint_size_gib", "64", NULL);
    assert(winmaint_size_gib == 64);
    on_rc("winmaint_size_gib", "10", NULL); /* out of range: ignored */
    assert(winmaint_size_gib == 64);

    /* Not created -> Enter queues winmaint-create --size-gib 64. */
    fake_winmaint_installed = 1;
    fake_winmaint_status = "{\"configured\": false, \"candidate_disks\": [], \"resolved_disk\": null}";
    setting_render(SR_WIN_STATUS, line, sizeof line);
    assert(strstr(line, "Maintenance Windows") && strstr(line, "not created"));
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    winmaint_action(REP_WINMAINT_RECLAIM);
    assert(winmaint_job != 0 && !strcmp(jobs_double_last, "winmaint-create --size-gib 64"));
    setting_render(SR_WIN_STATUS, line, sizeof line);
    assert(strstr(line, "working..."));

    /* locachy-winmaint status --json once it is made: C: of 48 GiB, checked against the GPT. */
    fake_winmaint_status = "{\"configured\": true, \"win_c_gib\": 48.0, \"gpt_verified\": true, "
                           "\"resolved_disk\": \"/dev/nvme0n1\", \"boot_default\": \"locachy\", \"candidate_disks\": []}";
    jobs_double_ended = 1;
    poll_settings_jobs(&winmaint_job);
    assert(winmaint_job == 0 && winmaint_created == 1 && winmaint_created_gib == 48);
    setting_render(SR_WIN_STATUS, line, sizeof line);
    assert(strstr(line, "created, 48 GiB") && !strstr(line, "11111111"));

    /* Reclaim requires two consecutive Enters. */
    jobs_double_last[0] = '\0';
    winmaint_action(REP_WINMAINT_RECLAIM);
    assert(settings_repeat.action == REP_WINMAINT_RECLAIM && winmaint_job == 0 && jobs_double_last[0] == '\0');
    assert(!strcmp(notice, "Enter again: reclaim the Windows partition (the second Enter removes it)"));
    jobs_double_ended = 0;
    winmaint_action(REP_WINMAINT_RECLAIM);
    assert(settings_repeat.action == 0 && winmaint_job != 0 && !strcmp(jobs_double_last, "winmaint-reclaim"));
    jobs_double_ended = 1;
    poll_settings_jobs(&winmaint_job);
    assert(winmaint_job == 0);

    /* Boot once requires two consecutive Enters (and created state). */
    jobs_double_last[0] = '\0';
    winmaint_action(REP_WINMAINT_BOOT_ONCE);
    assert(settings_repeat.action == REP_WINMAINT_BOOT_ONCE && winmaint_job == 0 && jobs_double_last[0] == '\0');
    jobs_double_ended = 0;
    winmaint_action(REP_WINMAINT_BOOT_ONCE);
    assert(settings_repeat.action == 0 && winmaint_job != 0 && !strcmp(jobs_double_last, "winmaint-boot-once"));
    jobs_double_ended = 1;
    poll_settings_jobs(&winmaint_job);
    assert(winmaint_job == 0);

    /* Heal boot queues winmaint-heal-boot immediately. */
    jobs_double_last[0] = '\0';
    jobs_double_ended = 0;
    winmaint_action(0);
    assert(winmaint_job != 0 && !strcmp(jobs_double_last, "winmaint-heal-boot"));
    jobs_double_ended = 1;
    poll_settings_jobs(&winmaint_job);
    assert(winmaint_job == 0);

    /* The Windows VM is a managed desktop app (open winmaint), never a terminal. */
    fake_winmaint_installed = 1;
    term_last[0] = '\0';
    int vm_calls_before = term_calls;
    fake_winmaint_app = 1;
    vm_app_action_row(-1, '\n');
    assert(term_calls == vm_calls_before && term_last[0] == '\0' && !strcmp(app_last, "open winmaint") &&
           strstr(notice, "Opening Maintenance Windows on the desktop"));
    fake_winmaint_app = 0;
    vm_app_action_row(-1, '\n');
    assert(strstr(notice, "Cannot open Maintenance Windows on the desktop"));
    char hint[256];
    row_hint_text(setting_row_at(SR_WIN_VM), hint, sizeof hint);
    assert(strstr(hint, "on the desktop") && !strstr(hint, "sudo") && !strstr(hint, "terminal"));

    /* windows_installed and tools_ready states gate SR_WIN_VM and enrich SR_WIN_STATUS. */
    fake_winmaint_status = "{\"configured\": true, \"win_c_gib\": 48.0, \"windows_installed\": false, \"tools_ready\": false}";
    winmaint_load_targets();
    assert(winmaint_win_installed == 0 && winmaint_tools_ready == 0);
    setting_render(SR_WIN_STATUS, line, sizeof line);
    assert(strstr(line, "created, 48 GiB (Windows not installed)"));
    setting_render(SR_WIN_VM, line, sizeof line);
    assert(strstr(line, "install Maintenance Windows packages above first"));
    app_last[0] = '\0';
    fake_winmaint_app = 1;
    vm_app_action_row(-1, '\n');
    assert(!app_last[0] && strstr(notice, "Install Maintenance Windows packages above first"));

    fake_winmaint_status = "{\"configured\": true, \"win_c_gib\": 48.0, \"windows_installed\": false, \"tools_ready\": true}";
    fake_winiso_win_path = "";
    winmaint_load_targets();
    load_winiso_status();
    assert(winmaint_win_installed == 0 && winmaint_tools_ready == 1);
    setting_render(SR_WIN_VM, line, sizeof line);
    assert(strstr(line, "needs Windows ISO"));
    vm_app_action_row(-1, '\n');
    assert(!app_last[0] && strstr(notice, "Download the Windows 11 ISO below"));

    fake_winiso_win_path = "/var/lib/locachy/isos/windows-11-en-US.iso";
    load_winiso_status();
    setting_render(SR_WIN_VM, line, sizeof line);
    assert(strstr(line, "Enter: start Windows installer VM"));
    vm_app_action_row(-1, '\n');
    assert(!strcmp(app_last, "open winmaint"));
    fake_winiso_win_path = "";
    load_winiso_status();

    fake_winmaint_status = "{\"configured\": true, \"win_c_gib\": 48.0, \"windows_installed\": true, \"tools_ready\": true}";
    winmaint_load_targets();
    assert(winmaint_win_installed == 1 && winmaint_tools_ready == 1);
    setting_render(SR_WIN_STATUS, line, sizeof line);
    assert(strstr(line, "created, 48 GiB (Windows installed)"));
    setting_render(SR_WIN_VM, line, sizeof line);
    assert(strstr(line, "Enter: open Windows VM"));

    fake_winmaint_status = "{\"configured\": true, \"win_c_gib\": 48.0, \"windows_installed\": null}";
    winmaint_load_targets();
    assert(winmaint_win_installed == -1 && winmaint_tools_ready == 1);
    puts("PASS Maintenance Windows size, status --json, create, two-step reclaim/boot-once, heal-boot, and VM");

    /* 6b. Chronological Maintenance Windows row order and Start in Windows by default (boot-default) /
     * Reboot into Windows now: routed as winmaint-* jobs; status --json gives mode, pending and overridden. */
    assert(setting_category(SR_WINMAINT_PKG) == CAT_COMPUTE &&
           setting_category(SR_WINMAINT_MODE) == CAT_COMPUTE && setting_category(SR_WIN_REBOOT) == CAT_COMPUTE);
    fixture_category(CAT_COMPUTE);
    static const enum setting_id win_rows[] = {
        SR_WINMAINT_PKG, SR_WIN_DISK, SR_WINMAINT, SR_WIN_STATUS, SR_WIN_VM, SR_WINMAINT_CONF,
        SR_WIN_BOOT_ONCE, SR_WINMAINT_MODE, SR_WIN_REBOOT, SR_WIN_HEAL
    }, media_rows[] = { SR_WINISO, SR_WINISO_LANG, SR_WINISO_CHECK };
    int k_pkg = entry_of(SR_WINMAINT_PKG);
    assert((k_pkg >= 0) == WINDOWS_ROWS);
    for (int i = 0; i < (int)(sizeof win_rows / sizeof *win_rows); i++)
        assert(entry_of(win_rows[i]) == (WINDOWS_ROWS ? k_pkg + i : -1));
    for (int i = 0; i < (int)(sizeof media_rows / sizeof *media_rows); i++)
        assert((entry_of(media_rows[i]) >= 0) == WINDOWS_ROWS);
    build_entries();
    assert(setting_opens(setting_row_at(SR_WINMAINT_MODE)) && setting_opens(setting_row_at(SR_WIN_REBOOT)));

    fake_winmaint_status = "{\"configured\": true, \"boot_default\": \"locachy\", \"boot_default_overridden\": false, "
                           "\"boot_default_pending_reboot\": false, \"candidate_disks\": [], \"resolved_disk\": null}";
    winmaint_load_targets();
    setting_render(SR_WINMAINT_MODE, line, sizeof line);
    assert(strstr(line, "Start in Windows by default (until switched back)") && strstr(line, "[OFF]"));
    setting_render(SR_WIN_REBOOT, line, sizeof line);
    assert(strstr(line, "Reboot into Windows now") && strstr(line, "Enter, twice"));
    row_hint_text(setting_row_at(SR_WINMAINT_MODE), hint, sizeof hint);
    assert(strstr(hint, "Enter, twice") && strstr(hint, "until switched back"));
    jobs_double_last[0] = '\0';
    if (WINDOWS_ROWS) {
        selected = SR_WINMAINT_MODE;
        fixture_commit(+1); /* Left/Right only say what Enter does */
        assert(jobs_double_last[0] == '\0' && winmaint_job == 0 && strstr(notice, "Enter, twice"));
    }

    /* Off -> on takes two Enters. */
    jobs_double_ended = 0;
    winmaint_action(REP_WINMAINT_DEFAULT);
    assert(settings_repeat.action == REP_WINMAINT_DEFAULT && winmaint_job == 0 && jobs_double_last[0] == '\0');
    winmaint_action(REP_WINMAINT_DEFAULT);
    assert(settings_repeat.action == 0 && winmaint_job != 0 && !strcmp(jobs_double_last, "winmaint-boot-default windows"));
    setting_render(SR_WINMAINT_MODE, line, sizeof line);
    assert(strstr(line, "working..."));
    fake_winmaint_status = "{\"configured\": true, \"boot_default\": \"windows\", \"boot_default_overridden\": false, "
                           "\"boot_default_pending_reboot\": true, \"candidate_disks\": [], \"resolved_disk\": null}";
    jobs_double_ended = 1;
    poll_settings_jobs(&winmaint_job);
    assert(winmaint_job == 0 && winmaint_windows_first == 1 && winmaint_first_pending == 1);
    assert(strstr(notice, "Windows starts first until switched back"));
    setting_render(SR_WINMAINT_MODE, line, sizeof line);
    assert(strstr(line, "[ON] Windows from the next restart"));

    /* LOCachy picked in the firmware menu: shown, and one Enter switches back. */
    fake_winmaint_status = "{\"configured\": true, \"boot_default\": \"windows\", \"boot_default_overridden\": true, "
                           "\"boot_default_pending_reboot\": false, \"candidate_disks\": [], \"resolved_disk\": null}";
    winmaint_load_targets();
    setting_render(SR_WINMAINT_MODE, line, sizeof line);
    assert(strstr(line, "[ON] LOCachy was picked in the firmware menu") && strstr(line, "switch back"));
    row_hint_text(setting_row_at(SR_WINMAINT_MODE), hint, sizeof hint);
    assert(strstr(hint, "LOCachy starts first again"));
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    winmaint_action(REP_WINMAINT_DEFAULT);
    assert(winmaint_job != 0 && !strcmp(jobs_double_last, "winmaint-boot-default locachy"));
    fake_winmaint_status = "{\"configured\": true, \"boot_default\": \"locachy\", \"boot_default_overridden\": false, "
                           "\"boot_default_pending_reboot\": false, \"candidate_disks\": [], \"resolved_disk\": null}";
    jobs_double_ended = 1;
    poll_settings_jobs(&winmaint_job);
    assert(winmaint_job == 0 && winmaint_windows_first == 0 && winmaint_first_overridden == 0);
    assert(!strcmp(notice, "LOCachy starts first again."));

    /* Reboot into Windows now: two Enters, then boot-default windows --reboot. */
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    winmaint_action(REP_WINMAINT_REBOOT);
    assert(settings_repeat.action == REP_WINMAINT_REBOOT && winmaint_job == 0 && jobs_double_last[0] == '\0' &&
           strstr(notice, "restarts now"));
    winmaint_action(REP_WINMAINT_REBOOT);
    assert(settings_repeat.action == 0 && winmaint_job != 0 &&
           !strcmp(jobs_double_last, "winmaint-boot-default windows --reboot"));
    setting_render(SR_WIN_REBOOT, line, sizeof line);
    assert(strstr(line, "working..."));
    jobs_double_ended = 1;
    poll_settings_jobs(&winmaint_job);
    assert(winmaint_job == 0);

    /* A pending confirmation is dropped by another row's Enter; not created refuses. */
    winmaint_action(REP_WINMAINT_DEFAULT);
    assert(settings_repeat.action == REP_WINMAINT_DEFAULT);
    winmaint_action(REP_WINMAINT_REBOOT);
    assert(settings_repeat.action == REP_WINMAINT_REBOOT);
    winmaint_action(0);
    assert(settings_repeat.action == 0);
    jobs_double_ended = 1;
    fake_winmaint_status = "{\"configured\": false}";
    poll_settings_jobs(&winmaint_job);
    jobs_double_last[0] = '\0';
    winmaint_action(REP_WINMAINT_DEFAULT);
    winmaint_action(REP_WINMAINT_REBOOT);
    assert(jobs_double_last[0] == '\0' && strstr(notice, "not created"));
    setting_render(SR_WINMAINT_MODE, line, sizeof line);
    assert(strstr(line, "not created"));

    /* An adopted winmaint-boot-default job shows working... on the mode rows. */
    winmaint_job = 0;
    jobs_double_mine[0] = (struct jobs_row){ .id = 7301, .kind = "winmaint-boot-default", .state = "running", .position = 0 };
    jobs_double_nmine = 1;
    adopt_jobs();
    assert(winmaint_job == 7301 && !strcmp(winmaint_what, "boot-default"));
    setting_render(SR_WINMAINT_MODE, line, sizeof line);
    assert(strstr(line, "working..."));
    winmaint_job = 0;
    winmaint_what[0] = '\0';
    jobs_double_nmine = 0;
    fake_winmaint_status = "";
    puts("PASS Maintenance Windows start mode: two-step on, one-step back, pending/overridden shown, reboot now");

    /* 6c. Inline Virtual Machines, Maintenance VM settings, and Windows Installation Media. */
    assert(setting_category(SR_VM_NEW) == CAT_COMPUTE && setting_category(SR_WINMAINT_CONF) == CAT_COMPUTE &&
           setting_category(SR_WINISO) == CAT_COMPUTE && setting_category(SR_WINISO_CHECK) == CAT_COMPUTE);
    assert(setting_opens(setting_row_at(SR_VM_NEW)) && setting_opens(setting_row_at(SR_WINMAINT_CONF)) &&
           setting_opens(setting_row_at(SR_WINISO)) && !setting_opens(setting_row_at(SR_WINISO_LANG)) && setting_opens(setting_row_at(SR_WINISO_CHECK)));

    /* Create a new custom Windows VM app via vm_app_action_row(VM_APP_NEW, 'e'): default profile is win11 (Windows),
     * disk mode 0 (create blank 64 GiB qcow2); move from row 0 to Save (row 16) and press Enter. */
    compute_exec_calls = 0;
    compute_exec_last[0] = '\0';
    fake_compute_exec_rc = 0;
    nfake_keys = fake_key_pos = 0;
    for (int d = 0; d < 16; d++) fake_keys[nfake_keys++] = K_DOWN;
    fake_keys[nfake_keys++] = '\n';
    vm_app_action_row(VM_APP_NEW, 'e');
    assert(compute_exec_calls == 1 && strstr(compute_exec_last, "qemu-img create -f qcow2") &&
           strstr(compute_exec_last, "win11.qcow2 64G"));
    assert(nvm_apps == 1 && !strcmp(vm_apps[0].name, "win11") && !strcmp(vm_apps[0].vm_kind, "custom") &&
           !strcmp(vm_apps[0].vm_os, "windows") && vm_apps[0].vm_uefi == -1 && vm_apps[0].vm_tpm == -1 &&
           !vm_apps[0].vm_disk_bus[0] && !vm_apps[0].vm_nic[0] &&
           vm_apps[0].running == 0);
    assert(setting_category(fixture_row(SR_VM_APPS, 0)) == CAT_COMPUTE && setting_opens(setting_row_at(fixture_row(SR_VM_APPS, 0))));
    setting_render(fixture_row(SR_VM_APPS, 0), line, sizeof line);
    assert(strstr(line, "VM: win11") && strstr(line, "stopped") && strstr(line, "windows"));

    /* Open, stop, running-marker check (.ready blocks removal), then two-press remove. */
    fake_winmaint_app = 1;
    vm_app_action_row(0, '\n');
    assert(!strcmp(app_last, "open win11"));
    vm_app_action_row(0, 's');
    assert(!strcmp(app_last, "stop win11"));
    char ready_file[320];
    snprintf(ready_file, sizeof ready_file, "%s/win11.ready", fake_vm_run_dir);
    FILE *rf = fopen(ready_file, "w");
    assert(rf != NULL);
    fclose(rf);
    load_vm_apps();
    assert(vm_apps[0].running == 1);
    jobs_double_last[0] = '\0';
    vm_app_action_row(0, K_DEL);
    assert(strstr(notice, "Stop VM") && !jobs_double_last[0]);
    unlink(ready_file);
    load_vm_apps();
    assert(vm_apps[0].running == 0);
    vm_app_action_row(0, K_DEL);
    assert(settings_repeat.action == REP_VM_REMOVE && settings_repeat.id && !strcmp(settings_repeat.id, "win11") && !jobs_double_last[0]);
    vm_app_action_row(0, K_DEL);
    assert(vm_remove_job != 0 && !strcmp(jobs_double_last, "app-remove win11"));
    jobs_double_ended = 1;
    poll_settings_jobs(&vm_remove_job);
    assert(vm_remove_job == 0);

    /* Maintenance Windows VM settings refuses before creation so a broken winmaint.conf is never written. */
    fake_winmaint_status = "{\"configured\": false}";
    vm_app_action_row(VM_APP_MAINTENANCE, 'e');
    assert(strstr(notice, "Create the Maintenance Windows partition first"));
    char wm_conf[320], wm_text[1024] = "";
    snprintf(wm_conf, sizeof wm_conf, "%s/winmaint.conf", fake_vm_conf_dir);
    assert(access(wm_conf, F_OK) != 0);

    /* Once created, Maintenance Windows VM settings writes winmaint.conf with ONLY closed winmaint keys
     * plus vm_attach/vm_detach hooks, and shrink_plan_armed / lock_held render live status and QMP stop.
     * Derive the expected memory preset after K_RIGHT from the host table so the
     * test never assumes host RAM >= 8 GiB. */
    fake_winmaint_status = "{\"configured\": true, \"win_c_gib\": 48.0}";
    /* Without the file the form starts from network on: switching it off is written, never dropped. */
    static const int network_off[] = { K_DOWN, K_DOWN, K_DOWN, K_RIGHT, K_DOWN, K_DOWN, K_DOWN, K_DOWN, K_DOWN, '\n' };
    nfake_keys = fake_key_pos = 0;
    for (size_t i = 0; i < sizeof network_off / sizeof *network_off; i++) fake_keys[nfake_keys++] = network_off[i];
    vm_app_action_row(VM_APP_MAINTENANCE, 'e');
    assert(base_read_text(wm_conf, wm_text, sizeof wm_text) > 0 && strstr(wm_text, "network=\"0\""));
    assert(unlink(wm_conf) == 0);
    int wm_presets[MAX_DYN_PRESETS];
    int nwm = compute_host_presets(PRESET_VM_MEM, wm_presets, MAX_DYN_PRESETS);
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
    vm_app_action_row(VM_APP_MAINTENANCE, 'e');
    FILE *wf = fopen(wm_conf, "r");
    assert(wf != NULL);
    size_t wn = fread(wm_text, 1, sizeof wm_text - 1, wf);
    wm_text[wn] = '\0';
    fclose(wf);
    assert(strstr(wm_text, "vm=\"1\"") && strstr(wm_text, "vm_kind=\"winmaint\"") &&
           strstr(wm_text, "vm_attach=\"/usr/local/bin/locachy-winmaint vm-attach\"") &&
           strstr(wm_text, "vm_detach=\"/usr/local/bin/locachy-winmaint vm-detach\"") &&
           strstr(wm_text, want_wm_kv) && !strstr(wm_text, "vm_os=") &&
           !strstr(wm_text, "vm_disk=\"") && !strstr(wm_text, "vm_uefi="));
    setting_render(SR_WINMAINT_CONF, line, sizeof line);
    assert(strstr(line, want_wm_lbl));
    fake_winmaint_status = "{\"shrink_plan_armed\": true, \"lock_held\": true}";
    winmaint_load_targets();
    assert(winmaint_shrink_armed == 1 && winmaint_vm_locked == 1);
    setting_render(SR_WIN_STATUS, line, sizeof line);
    assert(strstr(line, "shrink plan armed (reboot to finish; Enter, twice: cancel)"));
    jobs_double_last[0] = '\0';
    jobs_double_ended = 0;
    winmaint_action(REP_WINMAINT_RECLAIM);
    assert(settings_repeat.action == REP_WINMAINT_RECLAIM && winmaint_job == 0 && !jobs_double_last[0] &&
           strstr(notice, "cancel the armed offline shrink plan"));
    winmaint_action(REP_WINMAINT_RECLAIM);
    assert(settings_repeat.action == 0 && winmaint_job != 0 && !strcmp(jobs_double_last, "winmaint-reclaim"));
    jobs_double_ended = 1;
    poll_settings_jobs(&winmaint_job);
    assert(winmaint_job == 0);
    fake_winmaint_status = "{\"configured\": true, \"win_c_gib\": 48.0, \"lock_held\": true}";
    setting_render(SR_WIN_VM, line, sizeof line);
    assert(strstr(line, "RUNNING") && strstr(line, "Enter: show") && strstr(line, "QMP stop"));
    vm_app_action_row(-1, 's');
    assert(!strcmp(app_last, "stop winmaint"));
    /* Wayland backend routes open/stop through locachy-seat when no control_fd is present. */
    setenv("LOCACHY_BACKEND", "wayland", 1);
    compute_exec_calls = 0;
    compute_exec_last[0] = '\0';
    fake_compute_exec_rc = 0;
    fake_winmaint_status = "{\"configured\": true, \"win_c_gib\": 48.0, \"windows_installed\": true, \"tools_ready\": true}";
    vm_app_action_row(-1, '\n');
    assert(compute_exec_calls == 1 && !strcmp(compute_exec_last, LOCACHY_SEAT " --open winmaint"));
    vm_app_action_row(-1, 's');
    assert(compute_exec_calls == 2 && !strcmp(compute_exec_last, LOCACHY_SEAT " --stop winmaint"));
    unsetenv("LOCACHY_BACKEND");
    fake_winmaint_status = "";
    winmaint_load_targets();
    assert(!winmaint_created && !winmaint_vm_locked);

    /* Windows Installation Media: language cycle, winiso-fetch submit, adopt_jobs and polling. */
    fake_winiso_installed = 1;
    fake_winiso_win_path = "";
    fake_winiso_virtio_path = "";
    load_winiso_status();
    char fake_iso[320];
    snprintf(fake_iso, sizeof fake_iso, "%s/windows-11-zh-CN.iso", tmpdir);
    if (WINDOWS_ROWS) {
        selected = SR_WINISO_LANG;
        assert(!strcmp(winiso_lang_sel, "en-US"));
        fixture_commit(+1);
        assert(!strcmp(winiso_lang_sel, "zh-CN"));
        jobs_double_last[0] = '\0';
        selected = SR_WINISO;
        settings_focus = SETTINGS_ROW;
        assert(setting_dispatch('\n'));
        assert(winiso_job != 0 && !strcmp(jobs_double_last, "winiso-fetch --lang zh-CN"));
        setting_render(SR_WINISO, line, sizeof line);
        assert(strstr(line, "downloading") && strstr(line, "zh-CN"));
        FILE *isf = fopen(fake_iso, "w");
        assert(isf != NULL);
        fputs("iso-placeholder", isf);
        fclose(isf);
        fake_winiso_win_path = fake_iso;
        jobs_double_ended = 1;
        poll_settings_jobs(&winiso_job);
        assert(winiso_job == 0 && !strcmp(winiso_st.win_lang, "zh-CN"));
        setting_render(SR_WINISO, line, sizeof line);
        assert(strstr(line, "READY") && strstr(line, "zh-CN"));
    }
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
    setting_render(SR_WIN_STATUS, line, sizeof line);
    assert(strstr(line, "working..."));
    setting_render(SR_EXTD_TB_SHARED, line, sizeof line);
    assert(strstr(line, "working..."));
    setting_render(SR_GPU_DRIVER, line, sizeof line);
    assert(strstr(line, "working..."));
    setting_render(SR_GPU_UNLOCK, line, sizeof line);
    assert(strstr(line, "working..."));
    setting_render(SR_GPU_POWER, line, sizeof line);
    assert(strstr(line, "working..."));
    gpu_unlock_job = gpu_power_job = gpu_driver_job = 0;
    puts("PASS adopt_jobs follows winmaint-*, tb-sync, gpu-driver-*, gpu-unlock-*, and gpu-power* jobs");

    /* 7b. The NVIDIA picker uses only the branch IDs advertised by the backend. */
    assert(setting_category(SR_GPU_DRIVER) == CAT_INPUT && setting_category(SR_GPU_GSP) == CAT_INPUT);
    assert(setting_row_at(SR_GPU_DRIVER)->kind == SK_PICKER && setting_opens(setting_row_at(SR_GPU_DRIVER)));
    assert(rc_set("nvidia_driver", "auto") == 0);
    fake_nvidia_status = "branches\tauto,open,580xx-open,proprietary,470xx,off\n"
                         "configured\tauto\ninstalled\toff\nrecommended\topen\ngpu_family\tGA103M\n";
    gpu_driver_cfg[0] = '\0';
    rc_read(on_rc, NULL);
    load_gpu_driver_status();
    setting_render(SR_GPU_DRIVER, line, sizeof line);
    assert(strstr(line, "Auto (by detected GPU)") && strstr(line, "detected GA103M, rec open"));
    setting_render(SR_GPU_GSP, line, sizeof line);
    assert(strstr(line, "open requires GSP"));
    selected = SR_GPU_DRIVER;
    jobs_double_last[0] = '\0';
    const char *const choices[] = {"open", "580xx-open", "proprietary", "470xx", "off", "auto"};
    for (size_t i = 0; i < sizeof choices / sizeof *choices; ++i) {
        fixture_commit(+1);
        assert(!strcmp(gpu_driver_values[gpu_driver_choice], choices[i]) && !gpu_driver_job && !jobs_double_last[0]);
    }
    fixture_commit(-1);
    fixture_commit(-1);
    assert(!strcmp(gpu_driver_values[gpu_driver_choice], "470xx"));
    settings_focus_to(SETTINGS_EDIT, 0);
    settings_focus_to(SETTINGS_ROW, 0);
    assert(!strcmp(gpu_driver_values[gpu_driver_choice], "auto"));
    fixture_commit(-1);
    fixture_commit(-1);
    jobs_double_ended = 0;
    settings_focus = SETTINGS_EDIT;
    assert(setting_dispatch('\n'));
    assert(gpu_driver_job != 0 && !strcmp(jobs_double_last, "gpu-driver-set 470xx"));
    fake_nvidia_status = "branches\tauto,open,proprietary,off\nconfigured\t470xx\ninstalled\t470xx\n"
                         "dkms_version\t470.256.02-1\ngsp_disabled\t1\n";
    assert(rc_set("nvidia_driver", "470xx") == 0);
    jobs_double_ended = 1;
    poll_settings_jobs(&gpu_driver_job);
    assert(!gpu_driver_job && !strcmp(gpu_driver_installed, "470xx") && gpu_gsp_disabled == 1);
    setting_render(SR_GPU_DRIVER, line, sizeof line);
    assert(strstr(line, "installed 470xx 470.256.02-1") && strstr(line, "unavailable"));
    settings_focus = SETTINGS_EDIT;
    assert(setting_dispatch('\n'));
    assert(!gpu_driver_job);
    setting_render(SR_GPU_GSP, line, sizeof line);
    assert(strstr(line, "NVreg_EnableGpuFirmware=0 configured"));

    /* GSP row cycles auto -> off -> on and queues gpu-driver-gsp. */
    selected = SR_GPU_GSP;
    gpu_gsp_mode = NVGSP_AUTO;
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    fixture_commit(+1);
    assert(gpu_driver_job != 0 && gpu_gsp_mode == NVGSP_OFF && !strcmp(jobs_double_last, "gpu-driver-gsp off"));
    assert(rc_set("nvidia_gsp", "off") == 0);
    jobs_double_ended = 1;
    poll_settings_jobs(&gpu_driver_job);
    assert(gpu_driver_job == 0 && gpu_gsp_mode == NVGSP_OFF);
    puts("PASS dynamic NVIDIA DKMS picker and GSP firmware settings rows");

    /* 8. NVIDIA GPU unlock (one-keypress GitHub fetch/toggle/double-Delete remove)
     * and machine GPU power mode + Dynamic Boost (nvidia-powerd). */
    fake_gpu_unlock_installed = 0;
    snprintf(gpu_unlock_cfg, sizeof gpu_unlock_cfg, "off");
    setting_render(SR_GPU_UNLOCK, line, sizeof line);
    assert(strstr(line, "NVIDIA GPU unlock") && strstr(line, "not installed"));
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    gpu_unlock_row(0, '\n');
    assert(gpu_unlock_job != 0 && !strcmp(jobs_double_last, "gpu-unlock-install all"));
    fake_gpu_unlock_installed = 1;
    assert(rc_set("gpu_unlock_targets", "all") == 0);
    jobs_double_ended = 1;
    poll_settings_jobs(&gpu_unlock_job);
    assert(gpu_unlock_job == 0 && !strcmp(gpu_unlock_cfg, "all"));
    setting_render(SR_GPU_UNLOCK, line, sizeof line);
    assert(strstr(line, "[ON]"));
    /* Toggle off once installed. */
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    gpu_unlock_row(0, '\n');
    assert(gpu_unlock_job != 0 && !strcmp(jobs_double_last, "gpu-unlock-set off"));
    assert(rc_set("gpu_unlock_targets", NULL) == 0);
    jobs_double_ended = 1;
    poll_settings_jobs(&gpu_unlock_job);
    assert(gpu_unlock_job == 0 && !strcmp(gpu_unlock_cfg, "off"));
    setting_render(SR_GPU_UNLOCK, line, sizeof line);
    assert(strstr(line, "[OFF]"));
    /* Custom PCI BDF displays explicitly. */
    on_rc("gpu_unlock_targets", "0000:01:00.0", NULL);
    setting_render(SR_GPU_UNLOCK, line, sizeof line);
    assert(strstr(line, "ON: 0000:01:00.0"));
    /* Double-Delete confirmation before gpu-unlock-remove. */
    jobs_double_last[0] = '\0';
    gpu_unlock_row(0, K_DEL);
    assert(settings_repeat.action == REP_GPU_UNLOCK_REMOVE && gpu_unlock_job == 0 && jobs_double_last[0] == '\0');
    jobs_double_ended = 0;
    gpu_unlock_row(0, K_DEL);
    assert(settings_repeat.action == 0 && gpu_unlock_job != 0 && !strcmp(jobs_double_last, "gpu-unlock-remove"));
    fake_gpu_unlock_installed = 0;
    jobs_double_ended = 1;
    poll_settings_jobs(&gpu_unlock_job);
    assert(gpu_unlock_job == 0);

    /* GPU power mode: disabled when machine has no method; with one it cycles through
     * auto and the modes locachy-gpu-power status --json reports from the profile. */
    gpu_power_method[0] = '\0';
    snprintf(gpu_power_mode, sizeof gpu_power_mode, "auto");
    fake_gpu_power_status = "{\n  \"driver\": \"\",\n  \"effective_mode\": \"\",\n  \"error\": \"\",\n"
                            "  \"method\": \"none\",\n  \"mode\": \"auto\",\n  \"modes\": [],\n  \"module\": \"\"\n}\n";
    load_gpu_power_status();
    assert(ngpu_power_choices == 0);
    selected = SR_GPU_POWER;
    setting_render(SR_GPU_POWER, line, sizeof line);
    assert(strstr(line, "not on this machine"));
    jobs_double_last[0] = '\0';
    fixture_commit(+1);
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
    setting_render(SR_GPU_POWER, line, sizeof line);
    assert(strstr(line, "< Auto (follow power profile) >"));
    jobs_double_ended = 0;
    fixture_commit(+1);
    assert(gpu_power_job != 0 && !strcmp(jobs_double_last, "gpu-power-apply quiet"));
    assert(strstr(notice, "quiet (limit 50 W, \"quiet\" fan)"));
    assert(rc_set("gpu_power_mode", "quiet") == 0);
    jobs_double_ended = 1;
    poll_settings_jobs(&gpu_power_job);
    assert(gpu_power_job == 0 && !strcmp(gpu_power_mode, "quiet"));
    setting_render(SR_GPU_POWER, line, sizeof line);
    assert(strstr(line, "< quiet (limit 50 W, \"quiet\" fan) >"));
    jobs_double_ended = 0;
    fixture_commit(+1);
    assert(gpu_power_job != 0 && !strcmp(jobs_double_last, "gpu-power-apply turbo_2"));
    assert(rc_set("gpu_power_mode", "turbo_2") == 0);
    jobs_double_ended = 1;
    poll_settings_jobs(&gpu_power_job);
    setting_render(SR_GPU_POWER, line, sizeof line);
    assert(strstr(line, "< turbo_2 >"));
    jobs_double_ended = 0;
    fixture_commit(+1); /* wraps to auto */
    assert(gpu_power_job != 0 && !strcmp(jobs_double_last, "gpu-power-apply auto"));
    jobs_double_ended = 1;
    poll_settings_jobs(&gpu_power_job); /* rc.conf still says turbo_2 */
    jobs_double_ended = 0;
    fixture_commit(-1);
    assert(gpu_power_job != 0 && !strcmp(jobs_double_last, "gpu-power-apply quiet"));
    jobs_double_ended = 1;
    poll_settings_jobs(&gpu_power_job);

    /* A mode the profile does not offer: shown as a profile error, the next step is auto. */
    assert(rc_set("gpu_power_mode", "eco") == 0);
    rc_read(on_rc, NULL);
    setting_render(SR_GPU_POWER, line, sizeof line);
    assert(strstr(line, "profile error"));
    jobs_double_ended = 0;
    fixture_commit(+1);
    assert(gpu_power_job != 0 && !strcmp(jobs_double_last, "gpu-power-apply auto"));
    jobs_double_ended = 1;
    poll_settings_jobs(&gpu_power_job);

    /* A profile locachy-gpu-power refuses: its error, no job. */
    fake_gpu_power_status = "{\n  \"error\": \"gpu_power_params_quiet: 'limit=$(id)' is not name=value\",\n"
                            "  \"method\": \"module\",\n  \"mode\": \"auto\",\n  \"modes\": []\n}\n";
    load_gpu_power_status();
    assert(ngpu_power_choices == 0 && strstr(gpu_power_error, "limit=$(id)"));
    setting_render(SR_GPU_POWER, line, sizeof line);
    assert(strstr(line, "profile error"));
    jobs_double_last[0] = '\0';
    fixture_commit(+1);
    assert(gpu_power_job == 0 && jobs_double_last[0] == '\0' && strstr(notice, "gpu_power_params_quiet"));
    /* No status at all (the tool missing): unavailable, no job. */
    fake_gpu_power_installed = 0;
    load_gpu_power_status();
    setting_render(SR_GPU_POWER, line, sizeof line);
    assert(ngpu_power_choices == 0 && strstr(line, "unavailable"));
    fixture_commit(+1);
    assert(gpu_power_job == 0 && jobs_double_last[0] == '\0' && strstr(notice, "gave none"));
    fake_gpu_power_installed = 1;
    fake_gpu_power_status = "{\"method\": \"module\", \"mode\": \"auto\", \"error\": \"\", "
                            "\"modes\": [{\"name\": \"quiet\", \"label\": \"\", \"params\": \"limit=50\"}]}";
    load_gpu_power_status();
    assert(ngpu_power_choices == 2);

    /* nvidia-powerd toggle queues gpu-powerd on/off. */
    selected = SR_NVIDIA_POWERD;
    nvidia_powerd_on = 0;
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    fixture_commit(+1);
    assert(gpu_power_job != 0 && !strcmp(jobs_double_last, "gpu-powerd on"));
    assert(rc_set("nvidia_powerd", "1") == 0);
    jobs_double_ended = 1;
    poll_settings_jobs(&gpu_power_job);
    assert(gpu_power_job == 0 && nvidia_powerd_on == 1);
    setting_render(SR_NVIDIA_POWERD, line, sizeof line);
    assert(strstr(line, "[ON ]"));

    /* Changing power_profile when gpu_power_mode is auto triggers gpu-power-apply. */
    assert(rc_set("gpu_power_mode", "auto") == 0);
    snprintf(gpu_power_mode, sizeof gpu_power_mode, "auto");
    selected = SR_POWER_PROFILE;
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    fixture_commit(+1);
    assert(gpu_power_job != 0 && !strcmp(jobs_double_last, "gpu-power-apply"));
    jobs_double_ended = 1;
    poll_settings_jobs(&gpu_power_job);
    assert(gpu_power_job == 0);
    puts("PASS NVIDIA GPU unlock, machine GPU power mode, and nvidia-powerd settings rows");

    int graphics = SR_GPU_GRAPHICS;
    assert(setting_category(graphics) == CAT_INPUT && setting_opens(setting_row_at(SR_GPU_MUX)) && setting_opens(setting_row_at(SR_GPU_DGPU)));
    selected = graphics;
    gpu_graphics_auto = 1;
    fail_rc = 1;
    fixture_commit(1);
    assert(gpu_graphics_auto);
    fail_rc = 0;
    fixture_commit(1);
    assert(!gpu_graphics_auto);
    setting_render(graphics, line, sizeof line);
    assert(strstr(line, "leave unchanged"));

    jobs_double_last[0] = '\0';
    fake_graphics_status = "mux\tunsupported\ndgpu\tunsupported\nreboot\tunknown\n";
    gpu_graphics_action(SR_GPU_MUX);
    assert(settings_repeat.action == 0 && !jobs_double_last[0]);
    setting_render(SR_GPU_MUX, line, sizeof line);
    assert(strstr(line, "not supported"));

    fake_graphics_status = "mux\thybrid\ndgpu\ton\nreboot\t0\n";
    jobs_double_ended = 0;
    gpu_graphics_action(SR_GPU_MUX);
    assert(settings_repeat.action == REP_GPU_GRAPHICS && !jobs_double_last[0]);
    gpu_graphics_action(SR_GPU_MUX);
    assert(gpu_graphics_job && !strcmp(jobs_double_last, "gpu-graphics-mux discrete"));
    fake_graphics_status = "mux\tdiscrete\ndgpu\ton\nreboot\t1\n";
    jobs_double_ended = 1;
    poll_settings_jobs(&gpu_graphics_job);
    setting_render(SR_GPU_MUX, line, sizeof line);
    assert(!gpu_graphics_job && strstr(line, "direct NVIDIA") && strstr(line, "pending restart"));
    jobs_double_last[0] = '\0';
    gpu_graphics_action(SR_GPU_DGPU);
    assert(settings_repeat.action == 0 && !jobs_double_last[0]);

    fake_graphics_status = "mux\thybrid\ndgpu\ton\nreboot\t0\n";
    gpu_graphics_action(SR_GPU_DGPU);
    assert(settings_repeat.action == REP_GPU_GRAPHICS && !jobs_double_last[0] && strstr(notice, "CUDA"));
    gpu_graphics_action(SR_GPU_DGPU);
    assert(gpu_graphics_job && !strcmp(jobs_double_last, "gpu-graphics-dgpu off"));
    puts("PASS hybrid policy and separate firmware MUX/dGPU choices with confirmation and reboot state");

    rmdir(fake_vm_conf_dir);
    rmdir(fake_vm_disks_dir);
    rmdir(fake_vm_run_dir);
    rmdir(tmpdir);
    puts("PASS test-settings-features: all checks passed.");
    return 0;
}
