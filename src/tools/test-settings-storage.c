/* Isolated unit tests for Settings > Storage > Storage Volumes (settings.c).
 * Includes ../progs/settings.c with doubles, following test-settings-features.c.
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
#include <unistd.h>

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
#include "../progs/settings.c"
#undef base_signal_programs
#undef main
#undef kill
#undef access
#include "settings-modules-double.h"
#include "../base/fontmatch.c"
#include "i18n-stub.h"
#include "jobs-double.h"
#include "settings-rows-fixture.h"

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
int base_brightness_get(int *cur, int *max_val) { (void)cur; (void)max_val; return -1; }
int base_brightness_set(int target, int max_ref) { (void)target; (void)max_ref; return -1; }
int base_brightness_restore(void) { return 0; }

int base_app_action(const char *action, const char *name, char *why, size_t size)
{
    (void)action;
    (void)name;
    snprintf(why, size, "%s", "no desktop session in tests");
    return -1;
}

static int reloads;
static char rc_name[32][64], rc_value[32][256];
static int rc_count;
static int fake_storage_installed, fake_winmaint_installed;
static const char *fake_winmaint_json = "";
static const char *fake_storage_json = "";
static const char *fake_compute_status = "";
static int term_calls, term_status;
static char term_last[512];

void key_close_kept(void) {}
int key_get(void) { abort(); }
void say(const char *fmt, ...) { (void)fmt; }

static void fake_stdout(char *const argv[], char *buf, size_t size)
{
    buf[0] = '\0';
    if (argv[0] && strcmp(argv[0], LOCACHY_STORAGE) == 0 && argv[1] && strcmp(argv[1], "status") == 0 &&
        argv[2] && strcmp(argv[2], "--json") == 0 && argv[3] == NULL) {
        snprintf(buf, size, "%s", fake_storage_json);
    } else if (argv[0] && strcmp(argv[0], LOCACHY_COMPUTE) == 0 && argv[1] && strcmp(argv[1], "status") == 0 &&
               argv[2] && strcmp(argv[2], "--tsv") == 0 && argv[3] == NULL) {
        snprintf(buf, size, "%s", fake_compute_status);
    } else if (argv[0] && strcmp(argv[0], LOCACHY_WINMAINT) == 0 && argv[1] && strcmp(argv[1], "status") == 0 &&
               argv[2] && strcmp(argv[2], "--json") == 0 && argv[3] == NULL) {
        snprintf(buf, size, "%s", fake_winmaint_json);
    }
}

static int fake_settings_run_io(char *const argv[], const void *input, size_t input_len,
                                char *out, size_t size, char *err, size_t err_size,
                                int timeout, unsigned flags)
{
    if (flags || !out || input || timeout == 30000 || (timeout == 5000 && !strcmp(argv[0], SSH_ADMIN_CMD)))
        return base_run_io(argv, input, input_len, out, size, err, err_size, timeout, flags);
    if (err == out && err) { if (size) out[0] = '\0'; return -1; }
    if (out && size) fake_stdout(argv, out, size);
    return 0;
}

int rc_set(const char *name, const char *value)
{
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

static void (*volatile rc_callback)(const char *, const char *, void *);

int rc_read(void (*fn)(const char *, const char *, void *), void *arg)
{
    rc_callback = fn;
    for (int i = 0; i < rc_count; i++) rc_callback(rc_name[i], rc_value[i], arg);
    return 0;
}

int settings_access(const char *path, int mode)
{
    if (strcmp(path, LOCACHY_STORAGE) == 0) {
        if (fake_storage_installed) return 0;
        errno = ENOENT;
        return -1;
    }
    if (strcmp(path, LOCACHY_COMPUTE) == 0) return 0;
    if (strcmp(path, LOCACHY_WINMAINT) == 0) {
        if (fake_winmaint_installed) return 0;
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
void screen_bar(const char *title, const char *ime) { (void)title; (void)ime; abort(); }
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

static void assert_unique_category_coverage(void)
{
    fixture_unique_rows();
}

int main(void)
{
    char line[512], hint[256];

    /* 1. Absent locachy-storage: zero volumes, clean index chain, safe refusal. */
    fake_storage_installed = 0;
    load_storage_status();
    assert(nstorage_vols == 0 && nstorage_disks == 0);
    assert_unique_category_coverage();
    assert(setting_category(SR_COMPUTE_STORAGE) == CAT_COMPUTE);
    assert(setting_category(SR_STORAGE_DISKS) == CAT_STORAGE);
    assert(setting_opens(setting_row_at(SR_STORAGE_DISKS)));
    setting_render(SR_COMPUTE_STORAGE, line, sizeof line);
    assert(strstr(line, "Compute storage volume") && strstr(line, "< root disk >"));
    setting_render(SR_STORAGE_DISKS, line, sizeof line);
    assert(strstr(line, "Unmanaged disks") && strstr(line, "not installed"));
    selected = SR_STORAGE_DISKS;
    assert(setting_dispatch('\n'));
    assert(term_calls == 0 && strstr(notice, "locachy-storage is not installed"));
    puts("PASS absent locachy-storage keeps index chain intact and reports not installed");

    /* 2. Malformed JSON fails safely without crashing or leaving partial garbage. */
    fake_storage_installed = 1;
    fake_storage_json = "{ \"volumes\": [ { \"name\": \"broken\" ";
    load_storage_status();
    assert(nstorage_vols == 0 && nstorage_disks == 0);
    puts("PASS malformed status JSON fails safely");

    /* 3. Full JSON parsing matching locachy-storage status --json real schema
     * (nested usage, mountpoint, health="healthy", btrfs-array, in_use filtering). */
    fake_storage_json =
        "{\n"
        "  \"schema\": 1,\n"
        "  \"root_encrypted\": true,\n"
        "  \"compute_storage\": \"data\",\n"
        "  \"storage_root\": \"/srv/storage\",\n"
        "  \"volumes\": [\n"
        "    {\n"
        "      \"name\": \"data\",\n"
        "      \"topology\": \"single\",\n"
        "      \"fs\": \"ext4\",\n"
        "      \"raid\": \"\",\n"
        "      \"role\": \"shared\",\n"
        "      \"encrypt\": \"luks\",\n"
        "      \"auto_mount\": true,\n"
        "      \"mountpoint\": \"/srv/storage/data\",\n"
        "      \"mounted\": true,\n"
        "      \"drives_path\": \"/home/user/Drives/data\",\n"
        "      \"drives_projected\": true,\n"
        "      \"health\": \"healthy\",\n"
        "      \"degraded\": false,\n"
        "      \"error\": \"\",\n"
        "      \"usage\": {\"total_bytes\": 2199023255552, \"used_bytes\": 128849018880, \"avail_bytes\": 2070174236672},\n"
        "      \"btrfs_stats\": null,\n"
        "      \"keyfile_on_encrypted_root\": true\n"
        "    },\n"
        "    {\n"
        "      \"name\": \"scratch\",\n"
        "      \"topology\": \"btrfs-array\",\n"
        "      \"fs\": \"btrfs\",\n"
        "      \"raid\": \"raid1\",\n"
        "      \"role\": \"compute\",\n"
        "      \"encrypt\": \"none\",\n"
        "      \"auto_mount\": false,\n"
        "      \"mountpoint\": \"/srv/storage/scratch\",\n"
        "      \"mounted\": false,\n"
        "      \"drives_path\": \"\",\n"
        "      \"health\": \"degraded\",\n"
        "      \"usage\": {\"total_bytes\": 0, \"used_bytes\": 0, \"avail_bytes\": 0}\n"
        "    },\n"
        "    {\n"
        "      \"name\": \"media\",\n"
        "      \"topology\": \"single\",\n"
        "      \"fs\": \"ext4\",\n"
        "      \"raid\": \"\",\n"
        "      \"role\": \"data\",\n"
        "      \"encrypt\": \"none\",\n"
        "      \"auto_mount\": true,\n"
        "      \"mountpoint\": \"/srv/storage/media\",\n"
        "      \"mounted\": true,\n"
        "      \"drives_path\": \"/home/user/Drives/media\",\n"
        "      \"usage\": {\"total_bytes\": 1099511627776, \"used_bytes\": 549755813888, \"avail_bytes\": 0},\n"
        "      \"health\": \"healthy\"\n"
        "    }\n"
        "  ],\n"
        "  \"available_disks\": [\n"
        "    {\n"
        "      \"path\": \"/dev/nvme1n1\",\n"
        "      \"model\": \"KIOXIA-EXCERIA G2 SSD\",\n"
        "      \"size\": 2000398934016,\n"
        "      \"tran\": \"nvme\",\n"
        "      \"in_use\": false,\n"
        "      \"available_for_format\": true,\n"
        "      \"partitions\": [\n"
        "        {\"path\": \"/dev/nvme1n1p1\", \"size\": 2000397885440, \"fstype\": \"ntfs\", \"label\": \"\", \"attachable\": true}\n"
        "      ]\n"
        "    },\n"
        "    {\n"
        "      \"path\": \"/dev/nvme2n1\",\n"
        "      \"model\": \"Managed Disk\",\n"
        "      \"size\": 1000204886016,\n"
        "      \"tran\": \"nvme\",\n"
        "      \"in_use\": true,\n"
        "      \"available_for_format\": false,\n"
        "      \"partitions\": [\n"
        "        {\"path\": \"/dev/nvme2n1p1\", \"size\": 1000203091968, \"fstype\": \"crypto_LUKS\", \"label\": \"\", \"attachable\": false}\n"
        "      ]\n"
        "    }\n"
        "  ]\n"
        "}\n";
    load_storage_status();
    assert(nstorage_vols == 3 && nstorage_disks == 1);
    assert(strcmp(compute_storage_cfg, "data") == 0);
    assert(strcmp(storage_vols[0].name, "data") == 0 && storage_vols[0].mounted == 1 && storage_vols[0].auto_mount == 1);
    assert(storage_vols[0].total_bytes > 0 && storage_vols[0].used_bytes <= storage_vols[0].total_bytes);
    assert(strcmp(storage_vols[1].raid, "raid1") == 0 && strcmp(storage_vols[1].health, "degraded") == 0);
    assert(strcmp(storage_disks[0].path, "/dev/nvme1n1") == 0 && storage_disks[0].size == 2000398934016ULL &&
           !storage_disks[0].in_use);
    assert_unique_category_coverage();
    assert(setting_category(fixture_row(SR_STORAGE_VOLS, 0)) == CAT_STORAGE);
    assert(setting_category(fixture_row(SR_STORAGE_VOLS, 2)) == CAT_STORAGE);
    assert(setting_category(SR_STORAGE_DISKS) == CAT_STORAGE);
    fixture_category(CAT_STORAGE);
    assert(entry_of(SR_STORAGE_DISKS) == entry_of(fixture_row(SR_STORAGE_VOLS, 2)) + 1);

    /* Compute Node exposes the interactive compute storage row showing "< data >". */
    assert(setting_category(SR_COMPUTE_STORAGE) == CAT_COMPUTE);
    setting_render(SR_COMPUTE_STORAGE, line, sizeof line);
    assert(strstr(line, "Compute storage volume") && strstr(line, "< data >"));
    setting_render(fixture_row(SR_STORAGE_VOLS, 0), line, sizeof line);
    assert(strstr(line, "Volume: data") && strstr(line, "< shared >") && strstr(line, "ext4") &&
           strstr(line, "LUKS") && strstr(line, "auto") && strstr(line, "120.0 GiB / 2.0 TiB") &&
           !strstr(line, "[!"));
    setting_render(fixture_row(SR_STORAGE_VOLS, 1), line, sizeof line);
    assert(strstr(line, "Volume: scratch") && strstr(line, "< compute >") && strstr(line, "btrfs raid1") &&
           strstr(line, "plain") && strstr(line, "manual") && strstr(line, "unmounted") &&
           strstr(line, "[!degraded]"));
    setting_render(SR_STORAGE_DISKS, line, sizeof line);
    assert(strstr(line, "1 unmanaged disk: /dev/nvme1n1 (1.8 TiB)"));
    puts("PASS status JSON parsing, dynamic row indexing, Compute Node note, and row formatting");

    /* 4. Enter edits the storage row; the arrows queue a default selection,
     * with exactly one argument and no migration form. */
    selected = SR_COMPUTE_STORAGE;
    fake_compute_status = "meta\tstorage_volume\tdata\nmeta\tstorage_mounted\t1\nmeta\tstorage_nosuid\t1\n"
                          "meta\tstorage_free\t536870912000\nmeta\tstorage_total\t1073741824000\n";
    load_compute_status();
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "Podman store nosuid") && strstr(line, "500.0 GiB free") && strstr(line, "m: unmount"));
    row_hint_text(setting_row_at(selected), hint, sizeof hint);
    assert(!strcmp(hint, "Left/Right: choose compute storage volume   m: mount or unmount selected volume."));
    row_hint();
    assert(strstr(notice, "Enter: edit") && strstr(notice, hint));

    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    assert(!setting_opens(setting_row_at(selected)) && settings_focus != SETTINGS_EDIT && setting_dispatch('\n') && settings_focus == SETTINGS_EDIT);
    assert(!storage_job && !jobs_double_last[0]);
    assert(setting_dispatch(K_RIGHT) && storage_job && !strcmp(jobs_double_last, "storage-set-compute scratch") &&
           strstr(notice, "Setting default compute storage to scratch"));
    assert(setting_dispatch(K_LEFT) && !strcmp(jobs_double_last, "storage-set-compute scratch") &&
           strstr(notice, "storage job is still running"));
    jobs_double_ended = jobs_double_status = 1;
    poll_settings_jobs(&storage_job);
    assert(!storage_job && !strcmp(compute_storage_cfg, "data") && strstr(notice, "Storage operation failed:"));

    jobs_double_ended = jobs_double_status = 0;
    assert(setting_dispatch(K_LEFT) && storage_job && !strcmp(jobs_double_last, "storage-set-compute none") &&
           strstr(notice, "Clearing default compute storage"));
    assert(rc_set("compute_storage", "") == 0);
    fake_compute_status = "meta\tstorage_volume\t\nmeta\tstorage_mounted\t1\nmeta\tstorage_nosuid\t0\n";
    fake_storage_json =
        "{\"compute_storage\":\"\",\"volumes\":["
        "{\"name\":\"data\",\"fs\":\"ext4\",\"role\":\"shared\",\"encrypt\":\"luks\",\"auto_mount\":true,\"mounted\":true,\"total_bytes\":2199023255552,\"used_bytes\":128849018880,\"health\":\"ok\"},"
        "{\"name\":\"scratch\",\"fs\":\"btrfs\",\"raid\":\"raid1\",\"role\":\"compute\",\"encrypt\":\"none\",\"auto_mount\":false,\"mounted\":false,\"health\":\"degraded\"},"
        "{\"name\":\"media\",\"role\":\"data\",\"mounted\":true}"
        "],\"available_disks\":[]}";
    jobs_double_ended = 1;
    poll_settings_jobs(&storage_job);
    setting_render(selected, line, sizeof line);
    assert(!storage_job && !compute_storage_cfg[0] && !compute_snap.storage_nosuid && nstorage_vols == 3 &&
           strstr(line, "root disk") && !strstr(line, "nosuid") && strstr(notice, "Default compute storage updated."));

    /* Left wraps from the root disk to scratch, skipping the data-only media. */
    assert(setting_dispatch(K_LEFT) && storage_job && !strcmp(jobs_double_last, "storage-set-compute scratch"));
    fake_compute_status = "meta\tstorage_mounted\t1\nmeta\tstorage_error\tnosuid check failed\n";
    jobs_double_status = 1;
    poll_settings_jobs(&storage_job);
    jobs_double_status = 0;
    setting_render(selected, line, sizeof line);
    assert(!storage_job && !compute_storage_cfg[0] && strstr(line, "Podman store: status unavailable"));
    assert(setting_dispatch('\n') && settings_focus != SETTINGS_EDIT);
    puts("PASS compute storage cycles eligible volumes and root disk with single-argument jobs and reports store status");

    /* 5. Role cycling on volume row (shared -> data -> compute). */
    selected = fixture_row(SR_STORAGE_VOLS, 0);
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    fixture_commit(+1);
    assert(storage_job != 0 && strcmp(jobs_double_last, "storage-set-role data data") == 0);
    jobs_double_ended = 1;
    poll_settings_jobs(&storage_job);
    assert(storage_job == 0);

    selected = fixture_row(SR_STORAGE_VOLS, 0);
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    fixture_commit(-1);
    assert(storage_job != 0 && strcmp(jobs_double_last, "storage-set-role data compute") == 0);
    jobs_double_ended = 1;
    poll_settings_jobs(&storage_job);
    assert(storage_job == 0);
    puts("PASS volume role cycling submits storage-set-role jobs");

    /* 6. Mount / unmount toggle and auto-mount toggle. */
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    storage_volume_action(0, 'm'); /* data is mounted -> umount */
    assert(storage_job != 0 && strcmp(jobs_double_last, "storage-umount data") == 0);
    jobs_double_ended = 1;
    poll_settings_jobs(&storage_job);
    assert(storage_job == 0 && strstr(notice, "unmounted"));

    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    storage_volume_action(1, 'm'); /* scratch is unmounted -> mount */
    assert(storage_job != 0 && strcmp(jobs_double_last, "storage-mount scratch") == 0);
    jobs_double_ended = 1;
    poll_settings_jobs(&storage_job);
    assert(storage_job == 0 && strstr(notice, "mounted"));

    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    storage_volume_action(0, 'a'); /* auto_mount=true -> off */
    assert(storage_job != 0 && strcmp(jobs_double_last, "storage-set-auto data off") == 0);
    jobs_double_ended = 1;
    poll_settings_jobs(&storage_job);
    assert(storage_job == 0 && strstr(notice, "auto-mount updated"));

    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    storage_volume_action(1, 'a'); /* auto_mount=false -> on */
    assert(storage_job != 0 && strcmp(jobs_double_last, "storage-set-auto scratch on") == 0);
    jobs_double_ended = 1;
    poll_settings_jobs(&storage_job);
    assert(storage_job == 0);
    puts("PASS mount/unmount and auto-mount toggles submit exact jobs");

    /* 7. Two-press Delete confirmation before storage-remove (safe detach). */
    jobs_double_last[0] = '\0';
    storage_volume_action(0, K_DEL);
    assert(settings_repeat.action == REP_STORAGE_REMOVE && settings_repeat.id &&
           strcmp(settings_repeat.id, storage_vols[0].name) == 0 && storage_job == 0 && jobs_double_last[0] == '\0');
    assert(strstr(notice, "Delete again") && strstr(notice, "NOT wiped"));
    /* Pressing Delete on a different volume resets confirmation rather than firing. */
    storage_volume_action(1, K_DEL);
    assert(settings_repeat.action == REP_STORAGE_REMOVE && settings_repeat.id &&
           strcmp(settings_repeat.id, storage_vols[1].name) == 0 && storage_job == 0 && jobs_double_last[0] == '\0');
    /* Second Delete on the same volume submits storage-remove. */
    jobs_double_ended = 0;
    storage_volume_action(1, K_DEL);
    assert(settings_repeat.action == 0 && storage_job != 0 && strcmp(jobs_double_last, "storage-remove scratch") == 0);
    jobs_double_ended = 1;
    poll_settings_jobs(&storage_job);
    assert(storage_job == 0 && strstr(notice, "detached"));
    puts("PASS double-Delete confirmation safely detaches volume via storage-remove");

    /* 8. Unmanaged disks row launches terminal with sudo locachy-storage status,
     * and row hints describe all volume keys clearly. */
    row_hint_text(setting_row_at(SR_STORAGE_DISKS), hint, sizeof hint);
    assert(strstr(hint, "attach, format, or create btrfs array"));
    selected = fixture_row(SR_STORAGE_VOLS, 0);
    row_hint();
    assert(strstr(notice, "m: mount/unmount") && strstr(notice, "a: auto-mount") && strstr(notice, "Delete, twice: detach"));
    term_last[0] = '\0';
    selected = SR_STORAGE_DISKS;
    assert(setting_dispatch('\n'));
    assert(term_calls == 1 && strstr(term_last, "/usr/bin/sudo " LOCACHY_STORAGE " status"));
    puts("PASS unmanaged disks terminal launch and volume key hints");

    /* 9. adopt_jobs follows storage-* jobs. */
    storage_job = 0;
    storage_what[0] = '\0';
    jobs_double_mine[0] = (struct jobs_row){ .id = 7301, .kind = "storage-mount", .state = "running", .position = 0 };
    jobs_double_nmine = 1;
    adopt_jobs();
    assert(storage_job == 7301 && strcmp(storage_what, "mount") == 0);
    setting_render(fixture_row(SR_STORAGE_VOLS, 0), line, sizeof line);
    assert(strstr(line, "working..."));
    storage_job = 0;
    puts("PASS adopt_jobs follows storage-* jobs");

    /* 10. Maintenance Windows target disk: locachy-winmaint status --json offers
     * candidate_disks (the system disk among them, is_root) and resolved_disk.
     * The row cycles the system disk and the other offered disks; Enter creates
     * with --disk for the chosen one and without it for the system disk. */
    fake_winmaint_installed = 1;
    fake_winmaint_json =
        "{\"configured\": false, \"shrink_plan_armed\": false, \"lock_held\": false,"
        " \"last_shrink\": {}, \"state\": null, \"resolved_disk\": null, \"on_root_disk\": false,"
        " \"candidate_disks\": ["
        " {\"path\": \"/dev/nvme0n1\", \"model\": \"System SSD\", \"size_bytes\": 512110190592, \"is_root\": true,"
        "  \"free_tail_gib\": 1.5, \"disk_guid\": \"aaaa\", \"has_maintenance_windows\": false},"
        " {\"path\": \"/dev/nvme1n1\", \"model\": \"KIOXIA-EXCERIA G2 SSD\", \"size_bytes\": 2000398934016,"
        "  \"is_root\": false, \"free_tail_gib\": 1800.0, \"disk_guid\": \"bbbb\", \"has_maintenance_windows\": false}"
        " ]}";
    winmaint_load_targets();
    assert(nwinmaint_cands == 2 && !strcmp(winmaint_cands[0].path, "/dev/nvme0n1") && winmaint_cands[0].is_root &&
           !strcmp(winmaint_cands[1].path, "/dev/nvme1n1") && !winmaint_cands[1].is_root &&
           winmaint_cands[1].size == 2000398934016ULL && !strcmp(winmaint_cands[1].model, "KIOXIA-EXCERIA G2 SSD") &&
           winmaint_resolved[0] == '\0');
    assert(setting_category(SR_LINK) == CAT_DEVICES && setting_category(SR_SEC) == CAT_USERS);
    winmaint_created = 0;
    winmaint_disk_cfg[0] = '\0';
    selected = SR_WIN_DISK;
    setting_render(SR_WIN_DISK, line, sizeof line);
    assert(strstr(line, "Windows target disk") && strstr(line, "< System disk (auto) >"));
    fixture_commit(+1);
    assert(!strcmp(winmaint_disk_cfg, "/dev/nvme1n1") && strstr(notice, "goes on /dev/nvme1n1"));
    setting_render(SR_WIN_DISK, line, sizeof line);
    assert(strstr(line, "/dev/nvme1n1 (KIOXIA-EXCERIA G2 SSD, 1.8 TiB)"));
    fixture_commit(+1);
    assert(winmaint_disk_cfg[0] == '\0' && strstr(notice, "System disk (auto)"));
    fixture_commit(-1);
    assert(!strcmp(winmaint_disk_cfg, "/dev/nvme1n1"));

    selected = SR_WIN_STATUS;
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    winmaint_action(REP_WINMAINT_RECLAIM);
    assert(winmaint_job != 0 && !strcmp(jobs_double_last, "winmaint-create --size-gib 48 --disk /dev/nvme1n1"));
    jobs_double_ended = 1;
    poll_settings_jobs(&winmaint_job);
    assert(winmaint_job == 0);

    winmaint_disk_cfg[0] = '\0';
    jobs_double_ended = 0;
    jobs_double_last[0] = '\0';
    winmaint_action(REP_WINMAINT_RECLAIM);
    assert(winmaint_job != 0 && !strcmp(jobs_double_last, "winmaint-create --size-gib 48"));
    jobs_double_ended = 1;
    poll_settings_jobs(&winmaint_job);
    assert(winmaint_job == 0);

    /* Once created, the row names the disk the partition is on, and it cannot change. */
    fake_winmaint_json = "{\"resolved_disk\": \"/dev/nvme1n1\", \"candidate_disks\": []}";
    winmaint_load_targets();
    assert(nwinmaint_cands == 0 && !strcmp(winmaint_resolved, "/dev/nvme1n1"));
    winmaint_created = 1;
    selected = SR_WIN_DISK;
    setting_render(SR_WIN_DISK, line, sizeof line);
    assert(strstr(line, "< /dev/nvme1n1 >"));
    fixture_commit(+1);
    assert(strstr(notice, "fixed once Maintenance Windows exists"));
    winmaint_created = 0;

    /* An unreadable answer offers the system disk only, and nothing is chosen from it. */
    fake_winmaint_json = "{\"candidate_disks\": [ {\"path\": ";
    winmaint_load_targets();
    assert(nwinmaint_cands == 0 && winmaint_resolved[0] == '\0');
    fake_winmaint_installed = 0;
    winmaint_load_targets();
    assert(nwinmaint_cands == 0);
    winmaint_disk_cfg[0] = '\0';
    assert(setting_category(SR_WINMAINT_PKG) == CAT_COMPUTE && setting_category(SR_WIN_DISK) == CAT_COMPUTE);
    fixture_unique_rows();
    puts("PASS Maintenance Windows target disk: candidates from locachy-winmaint status, the row cycles them, "
         "create passes --disk for the chosen one only, the disk is fixed once created");
    puts("PASS test-settings-storage: all checks passed.");
    return 0;
}
