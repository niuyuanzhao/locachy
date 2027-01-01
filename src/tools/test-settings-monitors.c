/* Isolated settings UI: fixture sysfs, synthetic keys/pointer, no devices.
 * Build with -ffunction-sections -fdata-sections -Wl,--gc-sections.
 * test-settings-monitors DIR
 * test-settings-monitors --fixture-dir DIR --place right|left|above|below
 * The latter writes DIR/monitors.conf through the actual UI event loop. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static FILE *fixture_fopen(const char *, const char *);
static int fixture_access(const char *, int);
static pid_t fixture_fork(void);
static pid_t fixture_waitpid(pid_t, int *, int);
static DIR *fixture_opendir(const char *);
static int fixture_rename(const char *, const char *);
static int fixture_unlink(const char *);
static int fixture_link(const char *, const char *);
static int fixture_lstat(const char *, struct stat *);
static ssize_t fixture_readlink(const char *, char *, size_t);
static int fixture_fclose(FILE *);
static int make_keymap_table_at(const char *, const char *);
static int fixture_kill(pid_t, int);
static int fixture_sethostname(const char *, size_t);
static int fixture_mkdir(const char *, mode_t);
#define mkdir fixture_mkdir
#define fopen fixture_fopen
#define opendir fixture_opendir
#define rename fixture_rename
#define unlink fixture_unlink
#define link fixture_link
#define lstat fixture_lstat
#define readlink fixture_readlink
#define fclose fixture_fclose
#define kill fixture_kill
#define sethostname fixture_sethostname
#define access fixture_access
#define fork fixture_fork
#define waitpid fixture_waitpid
#define main settings_main
#define SETTINGS_KEYMAP_GENERATOR
#define SETTINGS_NETWORK_SET /* network_set below stands in for locachy_network.py */
#define HW_DISABLE_DEV_IOCTL 1
#define PACMAN_LOCAL "/fixture/pacman-local"
static char modules_json[1024]; /* the source's link/modules.json (main) */
#define MODULES_JSON_PATH modules_json
static char aur_providers_path[1200];
#define AUR_PROVIDERS_FILE aur_providers_path
#include "base.h"
#include "settings-arch-double.h"
#include "periph.h"
static int fixture_periph_status(const char *, const char *, struct periph_status *);
static int fixture_save_transaction(const char *path, conf_transform transform, void *arg);
static int fixture_conf_kv_set(const char *path, const char *key, const char *value);
static int fixture_rc_fields(struct conf_field *fields, size_t count);
static int fixture_conf_fields(const char *path, struct conf_field *fields, size_t count);
static int fixture_tablet_state(const char *path, int *capable, int *on);
#define conf_transaction fixture_save_transaction
#define conf_kv_set fixture_conf_kv_set
#define rc_read_fields fixture_rc_fields
#define conf_read_fields fixture_conf_fields
#define base_tablet_state fixture_tablet_state
static int fixture_control_fd(void);
static int fixture_control_send_fields(int sock, const char *const *fields);
#define control_fd fixture_control_fd
#define control_send_fields fixture_control_send_fields
#define base_periph_status fixture_periph_status
#define SETTINGS_RUN_IO fake_settings_run_io
static int fake_settings_run_io(char *const argv[], const void *input, size_t input_len,
                                char *out, size_t size, char *err, size_t err_size,
                                int timeout, unsigned flags);
#include "../progs/settings.c"
#undef mkdir
#undef base_periph_status
#undef control_send_fields
#undef control_fd
int control_fd(void); /* internal.h named the double */
#undef base_tablet_state
#undef conf_read_fields
#undef rc_read_fields
#undef conf_kv_set
#undef conf_transaction
#include "../progs/battery-model-pins.h"
#include "settings-modules-double.h"
#include "../base/fontmatch.c" /* without FreeType: fontconfig is not asked */
#include "../base/ui.c"
#include "../base/text.c"
#include "../base/file-io.c" /* base_read_line and the rest read the fixture files too */
#include "../base/battery-history.c" /* read fixture battery history and charge status */
/* Render the fixture template; the unused idle reader must not bind host RC. */
#define rc_read_fields fixture_rc_fields
#include "../base/labwc-config.c"
#undef rc_read_fields
/* base_run_status and the rest fork through the doubles above (nmcli for a
 * network's MAC): the library's own copy would start real processes. */
#include "../base/exec.c"
#include "i18n-stub.h"
#define jobs_status fixture_jobs_status
#include "jobs-double.h"
#include "settings-rows-fixture.h"
#undef jobs_status

int jobs_status(int id, struct jobs_row *row, char *why, size_t size)
{
    int result = fixture_jobs_status(id, row, why, size);
    if (result == 0 && id == security_job && !strcmp(jobs_double_last, "security-policy refresh"))
        base_copy_z(row->args, sizeof row->args, "refresh");
    return result;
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

/* / with text: it looks at every category's rows. */
static void fixture_search(const char *text)
{
    for (int i = 0; i < SR_COUNT + nruntime; i++) fixture_load(i);
    snprintf(search, sizeof search, "%s", text);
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

int screen_open(const char *font)
{
    (void)font;
    return 0;
}
int keys_open(void)
{
    return 0;
}
int open_rules(char types[][OPEN_TYPE], char values[][OPEN_NAME], int max)
{
    (void)types; (void)values; (void)max;
    return 0;
}

int base_app_action(const char *action, const char *name, char *why, size_t size)
{
    (void)action;
    (void)name;
    snprintf(why, size, "%s", "no desktop session in tests");
    return -1;
}
#undef main
#undef waitpid
#undef fork
#undef access
#undef sethostname
#undef kill
#undef fclose
#undef readlink
#undef lstat
#undef unlink
#undef link
#undef rename
#undef opendir
#undef fopen

/* Keep rc_read/rc_set doubles for other settings; fixture-file mode uses
 * the real parser and machine-profile layering, redirected below. */
static FILE *fixture_rc_fopen(const char *, const char *);
static int fixture_rc_stat(const char *, struct stat *);
#define fopen fixture_rc_fopen
#define stat(path, st) fixture_rc_stat(path, st)
#define rc_read fixture_file_rc_read
#define rc_set fixture_unused_rc_set
#define rc_update fixture_unused_rc_update
#define rc_get fixture_unused_rc_get
#define rc_has fixture_unused_rc_has
#define conf_read fixture_real_conf_read
#define conf_write_atomic fixture_real_conf_write_atomic
#include "../base/rc.c"
#undef conf_write_atomic
#undef conf_read
#undef rc_has
#undef rc_get
#undef rc_update
#undef rc_set
#undef rc_read
#undef stat
#undef fopen
#include "../base/monitor-layout.c"

static int rc_file_fixture; /* Route rc.conf reads and writes to the fixture file. */

/* Read and resolve exactly the production palette; redirect publication to a
 * double rather than touching /run. */
static int desktop_applies, portal_publishes, fail_desktop_theme, fail_portal_theme;
static int fixture_theme_transaction(const char *, conf_transform, void *);
static int fixture_theme_mkdir(const char *, mode_t);
#define conf_transaction fixture_theme_transaction
#define mkdir fixture_theme_mkdir
#include "../base/theme.c"
#undef mkdir
#undef conf_transaction

static int fixture_theme_transaction(const char *path, conf_transform transform, void *arg)
{
    (void)path;
    char *out = NULL;
    size_t size = 0;
    if (fail_portal_theme) { errno = EACCES; return -1; }
    int result = transform("", 0, 0, &out, &size, arg);
    free(out);
    if (result < 0) return result;
    portal_publishes++;
    return 0;
}

static int fixture_theme_mkdir(const char *path, mode_t mode)
{
    (void)path; (void)mode;
    return 0;
}

int theme_apply_desktop(void)
{
    if (fail_desktop_theme) { errno = EACCES; return -1; }
    desktop_applies++;
    return 0;
}

struct passwd *getpwuid(uid_t uid)
{
    static struct passwd user = { .pw_name = "testuser", .pw_uid = 1000, .pw_gid = 1000, .pw_dir = "/home/testuser" };
    return uid == 1000 ? &user : NULL;
}

static char root[1024];
static int fail_open, fail_close, fail_rename;
static const char *fail_rename_target;
static int labwc_hups;
void say(const char *fmt, ...) { (void)fmt; }
void key_close_kept(void) {} /* no window here: K_CLOSE never comes */
uint32_t keys_table_sym(const char *name) { (void)name; return 0; }
const char *clipboard_error(int status) { (void)status; return "unavailable"; }
void tty_backend_maybe_sudo(int argc, char **argv) { (void)argc; (void)argv; }
int key_poll_many(struct pollfd *extra, size_t count, int timeout_ms) { (void)poll(extra, (nfds_t)count, timeout_ms); return 0; }
void screen_cursor(int shape) { (void)shape; }
void screen_cells(int *w, int *h, int *top) { if (w) *w = 0; if (h) *h = 0; if (top) *top = 0; }
void screen_fill_px(int x, int y, int w, int h, uint32_t rgb) { (void)x; (void)y; (void)w; (void)h; (void)rgb; }
int screen_list_cards(struct screen_card_info *out, int max) { (void)out; (void)max; return 0; }
int clipboard_get(int primary, int *fd, size_t *size) { (void)primary; (void)fd; (void)size; return -1; }
int base_brightness_get(int *cur, int *max_val) { (void)cur; (void)max_val; return -1; }
int base_brightness_set(int target, int max_ref) { (void)target; (void)max_ref; return -1; }
int base_brightness_restore(void) { return 0; }
static FILE *writing;
static int test_cols = 100, test_rows = 35, frames, settings_page;
int screen_is_extended(void) { return 0; }
int screen_output_current(void) { return 0; }
static char canvas[100][256];
static uint32_t colors[100][256];
static int keys[64], nkeys, keypos, key_at = -1, key_mods[64];
static struct pointer_event mouse;
static char snapshot[32];
static const char *camera_listing = "", *pending_command;
static int camera_commands;
static int fake_fwupd, fwupd_asked;
static const char *fake_tpm_status; /* locachy-tpm status --json, as it says it (NULL: not installed) */
static const char *fake_duress_status; /* locachy-duress status, as it says it (NULL: not installed) */
static const char *fake_storage_status; /* locachy-storage status --json (NULL: not installed) */
static const char *fake_winmaint_status; /* locachy-winmaint status --json (NULL: unavailable) */
static const char *fake_model_status; /* locachy-battery-model status --json (NULL: unavailable) */
static int duress_clears, duress_term_calls;
static char periph_commands[64];

static const char *fake_kernel_list; /* locachy-pkg kernel list's output */
static char key_term_args[128];      /* locachy-build in term */
static int fake_devicetree;          /* the firmware gives one */
static void fake_stdout(char *const argv[], char *buf, size_t size)
{
    buf[0] = '\0';
    if (fake_kernel_list && !strcmp(argv[0], "/usr/local/bin/locachy-pkg") && argv[1] && !strcmp(argv[1], "kernel")) {
        assert(argv[2] && !strcmp(argv[2], "list") && !argv[3]);
        snprintf(buf, size, "%s", fake_kernel_list);
        return;
    }
    if (!strcmp(argv[0], "/usr/bin/curl")) {
        assert(!strcmp(argv[5], CLASH_STATE "/controller.sock") && !strcmp(argv[6], "http://localhost/version"));
        snprintf(buf, size, "{\"version\":\"test-version\"}");
    } else if (strcmp(argv[0], FACE_CAMERA_TOOL) == 0) {
        assert(argv[1] && !strcmp(argv[1], "list") && argv[2] == NULL);
        camera_commands++;
        snprintf(buf, size, "%s", camera_listing);
    } else if (strcmp(argv[0], "/usr/local/bin/locachy-tpm") == 0 && argv[1] && !strcmp(argv[1], "status")) {
        snprintf(buf, size, "%s\n", fake_tpm_status ? fake_tpm_status : "");
    } else if (strcmp(argv[0], LOCACHY_DURESS) == 0 && argv[1] && !strcmp(argv[1], "status") && !argv[2]) {
        snprintf(buf, size, "%s\n", fake_duress_status ? fake_duress_status : "");
    } else if (strcmp(argv[0], LOCACHY_DURESS) == 0 && argv[1] && !strcmp(argv[1], "clear") && !argv[2]) {
        duress_clears++;
        fake_duress_status = "not-set luks";
        snprintf(buf, size, "The duress password is removed.\n");
    } else if (strcmp(argv[0], FWUPDMGR) == 0 && argv[1] && !strcmp(argv[1], "security")) {
        /* As fwupdmgr says it: the ID in bold, then the checks. */
        fwupd_asked++;
        snprintf(buf, size, "Host Security ID: \033[1mHSI:1 (v2.0.16)\033[0m\n\n\033[1mHSI-1\033[0m\n"
                 "\u2714 BIOS firmware updates:     Enabled\n");
    } else if (strcmp(argv[0], LOCACHY_REPOS) == 0 && argv[1] && !strcmp(argv[1], "status")) {
        /* As locachy-repos says it: the repositories' names carry the level. */
        snprintf(buf, size, "level\tx86-64-v3\ncpu\tznver4\ncore\ton\nextra\ton\nmultilib\toff\n"
                 "stack\tcachyos-znver4 cachyos-core-znver4 core-x86-64-v3 extra-x86-64-v3 core extra\n"
                 "next\t2026-11-12 03:14\n");
    } else if (strcmp(argv[0], LOCACHY_STORAGE) == 0 && argv[1] && !strcmp(argv[1], "status") &&
               argv[2] && !strcmp(argv[2], "--json") && !argv[3]) {
        snprintf(buf, size, "%s", fake_storage_status ? fake_storage_status : "");
    } else if (strcmp(argv[0], LOCACHY_WINMAINT) == 0 && argv[1] && !strcmp(argv[1], "status") &&
               argv[2] && !strcmp(argv[2], "--json") && !argv[3]) {
        snprintf(buf, size, "%s", fake_winmaint_status ? fake_winmaint_status : "");
    } else if (strcmp(argv[0], HW_LD_SO) == 0 && argv[1] && !strcmp(argv[1], "--help") && !argv[2]) {
        /* As glibc's loader says it: the levels of its glibc-hwcaps directories this CPU runs. */
        snprintf(buf, size, "Subdirectories of glibc-hwcaps directories, in priority order:\n"
                 "  x86-64-v4 (supported, searched)\n  x86-64-v3 (supported, searched)\n"
                 "  x86-64-v2 (supported, searched)\n\n");
    } else {
        pending_command = argv[0];
        pid_t pid = fixture_fork();
        if (pid > 0) {
            fixture_kill(pid, SIGKILL);
            fixture_waitpid(pid, NULL, 0);
        }
        pending_command = NULL;
    }
}

static int fake_merged(char *const argv[], char *out, size_t size, int timeout_ms)
{
    (void)timeout_ms;
    if (out && size) out[0] = '\0';
    if (!argv || !argv[0]) return -1;
    if (!strcmp(argv[0], "/usr/local/bin/locachy-periph")) {
        assert(argv[1] && !argv[2] && timeout_ms > 0);
        size_t used = strlen(periph_commands);
        int n = snprintf(periph_commands + used, sizeof periph_commands - used, "%s;", argv[1]);
        assert(n > 0 && (size_t)n < sizeof periph_commands - used);
        if (!strcmp(argv[1], "status")) snprintf(out, size, "idle\n");
        else if (!strcmp(argv[1], "list")) snprintf(out, size, "hid\thid-0\tGamepad\n");
        else if (strcmp(argv[1], "sessions")) {
            assert(!strcmp(argv[1], "stop-all"));
            snprintf(out, size, "Permission denied\n");
            return 1;
        }
        return 0;
    }
    if (!strcmp(argv[0], LOCACHY_BATTERY_MODEL)) {
        assert(argv[1] && !strcmp(argv[1], "status") && argv[2] && !strcmp(argv[2], "--json") && !argv[3]);
        assert(fake_model_status);
        snprintf(out, size, "%s", fake_model_status);
        return 0;
    }
    if (!strcmp(argv[0], HW_DMIDECODE)) {
        snprintf(out, size,
            "Handle 0x0010, DMI type 16, 23 bytes\n"
            "Physical Memory Array\n"
            "\tMaximum Capacity: 32 GB\n"
            "\tNumber Of Devices: 2\n"
            "\tError Correction Type: None\n\n"
            "Handle 0x0011, DMI type 17, 40 bytes\n"
            "Memory Device\n"
            "\tSize: 16 GiB\n"
            "\tForm Factor: Row Of Chips\n"
            "\tLocator: ChannelA-DIMM0\n"
            "\tType: LPDDR4\n"
            "\tConfigured Memory Speed: 4267 MT/s\n"
            "\tManufacturer: Samsung\n"
            "\tPart Number: K4U6E3S4AA-MGCL\n\n"
            "Handle 0x0012, DMI type 17, 40 bytes\n"
            "Memory Device\n"
            "\tSize: No Module Installed\n"
            "\tLocator: ChannelB-DIMM0\n");
        return 0;
    }
    if (!strcmp(argv[0], HW_SMARTCTL)) {
        snprintf(out, size,
            "{\"temperature\":{\"current\":38},"
            "\"power_on_time\":{\"hours\":1850},"
            "\"power_cycle_count\":412,"
            "\"nvme_smart_health_information_log\":{"
            "\"critical_warning\":0,\"temperature\":38,\"available_spare\":100,"
            "\"percentage_used\":3,\"data_units_read\":25000000,\"data_units_written\":18000000,"
            "\"power_cycles\":412,\"power_on_hours\":1850,\"unsafe_shutdowns\":5,\"media_errors\":0}}\n");
        return 0;
    }
    if (!strcmp(argv[0], HW_LSPCI)) {
        char p2[1400];
        snprintf(p2, sizeof p2, "%s/sys/bus/pci/devices/0000:ff:00.0/class", root);
        int has_gpu2 = access(p2, F_OK) == 0;
        snprintf(out, size,
            "0000:00:02.0 \"VGA compatible controller\" \"Intel Corporation\" \"TigerLake-LP GT2 [Iris Xe Graphics]\" -r01 \"\" \"\"\n"
            "%s",
            has_gpu2 ? "0000:ff:00.0 \"3D controller\" \"Intel Corporation\" \"TigerLake-LP GT2 [Iris Xe Graphics]\" -r01 \"\" \"\"\n" : "");
        return 0;
    }
    if (!strcmp(argv[0], HW_LSUSB)) {
        snprintf(out, size, "Bus 001 Device 004: ID 04f2:b6d9 Chicony Electronics Co., Ltd Integrated IR Camera\n");
        return 0;
    }
    if (!strcmp(argv[0], HW_SENSORS)) {
        snprintf(out, size,
            "{\"coretemp-isa-0000\":{"
            "\"Package id 0\":{\"temp1_input\":47.5,\"temp1_crit\":100.0},"
            "\"CPU Fan\":{\"fan1_input\":2650.0}}}\n");
        return 0;
    }
    fake_stdout(argv, out, size);
    return 0;
}

static int fake_settings_run_io(char *const argv[], const void *input, size_t input_len,
                                char *out, size_t size, char *err, size_t err_size,
                                int timeout, unsigned flags)
{
    if (flags || !out || input || timeout == 30000 || (timeout == 5000 && !strcmp(argv[0], SSH_ADMIN_CMD)))
        return base_run_io(argv, input, input_len, out, size, err, err_size, timeout, flags);
    if (err == out && err) return fake_merged(argv, out, size, timeout);
    if (out && size) fake_stdout(argv, out, size);
    return 0;
}

static const char *map_path(const char *path, char *out, size_t size)
{
    size_t root_len = strlen(root);
    if (root_len && strncmp(path, root, root_len) == 0 &&
        (strcmp(path + root_len, "/sys/class/power_supply") == 0 ||
         strncmp(path + root_len, "/sys/class/power_supply/", sizeof "/sys/class/power_supply/" - 1) == 0 ||
         strcmp(path + root_len, "/battery") == 0 ||
         strncmp(path + root_len, "/battery/", sizeof "/battery/" - 1) == 0))
        snprintf(out, size, "%s", path); /* open() also uses this fixture root */
    else if (strcmp(path, "/sys/class/drm") == 0)
        snprintf(out, size, "%s/drm", root);
    else if (strncmp(path, "/sys/class/drm/", 15) == 0)
        snprintf(out, size, "%s/drm/%s", root, path + 15);
    else if (strcmp(path, MONITOR_PROFILES_CONF) == 0)
        snprintf(out, size, "%s/monitor-profiles.conf", root);
    else if (strcmp(path, MONITOR_PROFILES_CONF ".tmp") == 0)
        snprintf(out, size, "%s/monitor-profiles.conf.tmp", root);
    else if (strcmp(path, MONITORS_CONF) == 0)
        snprintf(out, size, "%s/monitors.conf", root);
    else if (strcmp(path, MONITORS_CONF ".tmp") == 0)
        snprintf(out, size, "%s/monitors.conf.tmp", root);
    else if (strcmp(path, PACMAN_LOCAL) == 0)
        snprintf(out, size, "%s/pacman-local", root);
    else if (strcmp(path, KERNEL_MANIFEST) == 0)
        snprintf(out, size, "%s/packages", root);
    else if (strncmp(path, "/home/", 6) == 0 && strstr(path, "/.config/rclone/rclone.conf"))
        snprintf(out, size, "%s/rclone.conf", root);
    else if (strcmp(path, HOWDY_CONF) == 0)
        snprintf(out, size, "%s/howdy.ini", root);
    else if (strcmp(path, "/etc/locachy/labwc/rc.xml") == 0)
        snprintf(out, size, "%s/absent-labwc.xml", root);
    else if (!strcmp(path, "/fixture/labwc-fragment.xml"))
        snprintf(out, size, "%s/labwc-fragment.xml", root);
    else if (strncmp(path, LABWC_ENV, strlen(LABWC_ENV)) == 0)
        snprintf(out, size, "%s/labwc-environment%s", root, path + strlen(LABWC_ENV));
    else if (!strcmp(path, LABWC_RC) || !strcmp(path, LABWC_RC ".tmp") || !strcmp(path, LABWC_FALLBACK_RC))
        snprintf(out, size, "%s/labwc-rc%s", root, path + sizeof "/run/locachy/labwc-rc" - 1);
    else if (strncmp(path, SYSTEM_KEYMAP_TABLE, strlen(SYSTEM_KEYMAP_TABLE)) == 0)
        snprintf(out, size, "%s/keymap.table%s", root, path + strlen(SYSTEM_KEYMAP_TABLE));
    else if (!strcmp(path, KEYMAP_TABLES) || !strcmp(path, "/run/locachy") ||
             !strcmp(path, TOR_STATE) || !strcmp(path, CLASH_STATE))
        snprintf(out, size, "%s", root);
    else if (strncmp(path, KEYMAP_TABLES "/", strlen(KEYMAP_TABLES) + 1) == 0)
        snprintf(out, size, "%s/%s", root, path + strlen(KEYMAP_TABLES) + 1);
    else if (strncmp(path, "/etc/vconsole.conf", 18) == 0)
        snprintf(out, size, "%s/vconsole.conf%s", root, path + 18);
    else if (strncmp(path, CLASH_STATE "/", sizeof CLASH_STATE) == 0)
        snprintf(out, size, "%s%s", root, path + strlen(CLASH_STATE));
    else if (strcmp(path, LOCALE_DIR) == 0) /* the Language row: no catalog here, English only */
        snprintf(out, size, "%s/locale", root);
    else if (strcmp(path, RC_CONF) == 0)
        snprintf(out, size, "%s/rc.conf", root);
    else if (strcmp(path, MACHINES_DIR) == 0)
        snprintf(out, size, "%s/machines", root);
    else if (strncmp(path, MACHINES_DIR "/", sizeof MACHINES_DIR) == 0)
        snprintf(out, size, "%s/machines/%s", root, path + sizeof MACHINES_DIR);
    else if (strcmp(path, "/etc/hostname") == 0 || strcmp(path, "/etc/hostname.tmp") == 0)
        snprintf(out, size, "%s/hostname%s", root, path + 13);
    else if (strcmp(path, "/etc/hosts") == 0 || strcmp(path, "/etc/hosts.tmp") == 0)
        snprintf(out, size, "%s/hosts%s", root, path + 10);
    else if (strcmp(path, NM_MAC_CONF) == 0 || strcmp(path, NM_MAC_CONF ".new") == 0)
        snprintf(out, size, "%s/nm-mac.conf%s", root, path + strlen(NM_MAC_CONF));
    else if (strcmp(path, "/etc/locale.conf") == 0 || strcmp(path, "/etc/locale.conf.tmp") == 0)
        snprintf(out, size, "%s/locale.conf%s", root, path + 16);
    else if (strcmp(path, LOCAL_QUIRKS) == 0 || strcmp(path, LOCAL_QUIRKS ".tmp") == 0)
        snprintf(out, size, "%s/local-overrides.quirks%s", root, path + strlen(LOCAL_QUIRKS));
    else if (strcmp(path, APPS_CATALOG_INFO) == 0) /* the app presets installed: absent unless a test writes it */
        snprintf(out, size, "%s/apps-CATALOG", root);
    else if (strcmp(path, "/etc/os-release") == 0)
        snprintf(out, size, "%s/os-release", root);
    else if (strcmp(path, "/usr/local/lib/locachy/source-commit") == 0)
        snprintf(out, size, "%s/source-commit", root);
    else if (strcmp(path, "/usr/local/lib/locachy/cpu") == 0)
        snprintf(out, size, "%s/cpu", root);
    else if (strcmp(path, "/usr/local/lib/locachy/level") == 0)
        snprintf(out, size, "%s/level", root);
    else if (strcmp(path, "/var/lib/locachy/battery") == 0 || strncmp(path, "/var/lib/locachy/battery/", 25) == 0)
        snprintf(out, size, "%s/battery%s", root, path + 24);
    else if (strcmp(path, VM_CONF_DIR) == 0 || strncmp(path, VM_CONF_DIR "/", strlen(VM_CONF_DIR) + 1) == 0)
        snprintf(out, size, "%s/containers%s", root, path + strlen(VM_CONF_DIR));
    else if (strcmp(path, VM_APPS_RUN_DIR) == 0 || strncmp(path, VM_APPS_RUN_DIR "/", strlen(VM_APPS_RUN_DIR) + 1) == 0)
        snprintf(out, size, "%s/apps-run%s", root, path + strlen(VM_APPS_RUN_DIR));
    else if (strcmp(path, "/usr/share/hwdata") == 0 || strncmp(path, "/usr/share/hwdata/", 18) == 0)
        snprintf(out, size, "%s/hwdata%s", root, path + 17);
    else if (strcmp(path, TABLET_STATE) == 0)
        snprintf(out, size, "%s/tablet-state", root);
    else if (strcmp(path, MONITOR_RUNTIME_CONF) == 0 || strcmp(path, MONITOR_RUNTIME_CONF ".tmp") == 0)
        snprintf(out, size, "%s/monitor-runtime%s", root, path + strlen(MONITOR_RUNTIME_CONF));
    else if (strcmp(path, "/sys") == 0 || strncmp(path, "/sys/", 5) == 0)
        snprintf(out, size, "%s/sys%s", root, path + 4);
    else if (strcmp(path, "/proc") == 0 || strncmp(path, "/proc/", 6) == 0) /* the programs told */
        snprintf(out, size, "%s/proc%s", root, path + 5);
    else if (strncmp(path, root, strlen(root)) == 0 && path[strlen(root)] == '/') /* a job's log, given by a test */
        snprintf(out, size, "%s", path);
    else { fprintf(stderr, "Unexpected file access: %s\n", path); abort(); }
    return out;
}

static int fixture_mkdir(const char *path, mode_t mode)
{
    char mapped[1400];
    return mkdir(map_path(path, mapped, sizeof mapped), mode);
}

static FILE *fixture_fopen(const char *path, const char *mode)
{
    char mapped[1400];
    map_path(path, mapped, sizeof mapped);
    if (mode[0] == 'w' && fail_open) { errno = EACCES; return NULL; }
    FILE *f = fopen(mapped, mode);
    if (mode[0] == 'w') writing = f;
    return f;
}

static DIR *fixture_opendir(const char *path)
{
    char mapped[1400];
    return opendir(map_path(path, mapped, sizeof mapped));
}

static int fixture_rename(const char *from, const char *to)
{
    char a[1400], b[1400];
    map_path(from, a, sizeof a);
    map_path(to, b, sizeof b);
    if (fail_rename || (fail_rename_target && !strcmp(to, fail_rename_target))) {
        fail_rename_target = NULL;
        errno = EACCES;
        return -1;
    }
    return rename(a, b);
}

static int fixture_link(const char *from, const char *to)
{
    char a[1400], b[1400];
    map_path(from, a, sizeof a);
    map_path(to, b, sizeof b);
    return link(a, b);
}

static int fixture_unlink(const char *path)
{
    char mapped[1400];
    return unlink(map_path(path, mapped, sizeof mapped));
}

static int fixture_lstat(const char *path, struct stat *st)
{
    char mapped[1400];
    return lstat(map_path(path, mapped, sizeof mapped), st);
}

static ssize_t fixture_readlink(const char *path, char *buf, size_t size)
{
    if (!strncmp(path, "/sys/", 5) || !strncmp(path, "/proc/", 6)) {
        char mapped[1400];
        return readlink(map_path(path, mapped, sizeof mapped), buf, size);
    }
    return readlink(path, buf, size);
}

static int fixture_fclose(FILE *f)
{
    int output = f == writing;
    if (output) writing = NULL;
    int result = fclose(f);
    return output && fail_close ? EOF : result;
}

/* The base library's NAME=VALUE reader and whole-file write, on the
 * fixture's files (a path already in the fixture root as it is). */
static const char *fixture_path(const char *path, char *out, size_t size)
{
    return root[0] && strncmp(path, root, strlen(root)) == 0 ? path : map_path(path, out, size);
}

/* Redirect only rc_read's logical paths; other base/rc.c callers already
 * supply their fixture paths or use their normal file-reading contracts. */
static FILE *fixture_rc_fopen(const char *path, const char *mode)
{
    return !strcmp(path, RC_CONF) || !strncmp(path, MACHINES_DIR "/", sizeof MACHINES_DIR)
        ? fixture_fopen(path, mode) : fopen(path, mode);
}

static int fixture_rc_stat(const char *path, struct stat *st)
{
    char mapped[1400];
    return stat(!strcmp(path, RC_CONF) || !strncmp(path, MACHINES_DIR "/", sizeof MACHINES_DIR)
                ? map_path(path, mapped, sizeof mapped) : path, st);
}

int conf_read(const char *path, void (*fn)(const char *name, const char *value, void *arg), void *arg)
{
    char mapped[1400];
    return fixture_real_conf_read(fixture_path(path, mapped, sizeof mapped), fn, arg);
}

int conf_write_atomic(const char *path, const void *data, size_t length, mode_t mode)
{
    char mapped[1400];
    if (fail_open || fail_rename || (fail_rename_target && !strcmp(path, fail_rename_target))) {
        fail_rename_target = NULL;
        errno = EACCES;
        return -1;
    }
    return fixture_real_conf_write_atomic(fixture_path(path, mapped, sizeof mapped), data, length, mode);
}

/* Service rows (allow_rc): rc.conf's lines written, process 1 told,
 * packages "installed" by flags, locachy-pkg and nmcli not run. */
static int allow_rc, hups, bar_hups, forks, fake_tailscale, fake_mihomo, fake_fprintd, fake_nvidia;
static int fake_bluetooth, fake_rime, fake_rime_zh, fake_opt, fake_howdy, fail_rc, term_calls, term_status, track_events;
static int face_term_calls, tailscale_term_calls, fake_nmtui, nmtui_term_calls;

/* The packages of module m the flags have installed: bit k for package k. */
static unsigned fake_module_bits(const struct module *m)
{
    unsigned all = (1u << m->npackages) - 1;
    if (!strcmp(m->id, "tailscale")) return fake_tailscale ? all : 0;
    if (!strcmp(m->id, "clash")) return fake_mihomo ? all : 0;
    if (!strcmp(m->id, "bluetooth")) return (unsigned)fake_bluetooth & all;
    if (!strcmp(m->id, "fprintd")) return fake_fprintd ? all : 0;
    if (!strcmp(m->id, "ime")) return fake_rime ? all : 0;
    if (!strcmp(m->id, "ime-zh")) return fake_rime_zh ? all : 0;
    if (!strcmp(m->id, "howdy")) return fake_howdy ? all : 0;
    for (int i = 0; i < opt_count(); i++) {
        if (opt_module(i) == m) return fake_opt & (1 << i) ? all : 0;
    }
    return 0;
}

/* The fixture's pacman local database as the flags have it (a package two
 * modules share is there when either has it). */
static void packages_changed(void)
{
    char dir[1400];
    snprintf(dir, sizeof dir, "%s/pacman-local", root);
    mkdir(dir, 0755);
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < nmodule_tab; i++) {
            const struct module *m = &module_tab[i];
            unsigned bits = fake_module_bits(m);
            for (int k = 0; k < m->npackages; k++) {
                snprintf(dir, sizeof dir, "%s/pacman-local/%s-1.0-1", root, m->packages[k]);
                if (pass == 0) rmdir(dir);
                else if (bits & (1u << k)) mkdir(dir, 0755);
            }
        }
    }
    pkg_db_forget();
    module_font_present = -1;
}

/* Module id's packages, space-separated, as a job names them. */
static const char *module_packages(const char *id)
{
    static char out[512];
    const struct module *m = module_find(id);
    size_t n = 0;
    out[0] = '\0';
    for (int k = 0; m && k < m->npackages; k++) {
        n += (size_t)snprintf(out + n, sizeof out - n, "%s%s", k ? " " : "", m->packages[k]);
    }
    return out;
}
static char face_term_args[512];
static char rc_log[1024], events[64];

static void event(char what)
{
    if (!track_events) return;
    size_t n = strlen(events);
    assert(n + 1 < sizeof events);
    events[n] = what;
    events[n + 1] = '\0';
}

static int fixture_sethostname(const char *name, size_t len)
{
    (void)name;
    (void)len;
    return 0;
}

static int gestures_hups, periphd_hups;

static int fixture_kill(pid_t pid, int signal)
{
    if (allow_rc && pending_command && signal == SIGKILL) return 0;
    if (allow_rc && pid == 4242 && signal == SIGHUP) { /* the fixture's locachy-bar */
        bar_hups++;
        return 0;
    }
    if (allow_rc && pid == 4243 && signal == SIGHUP) {
        labwc_hups++;
        return 0;
    }
    if (pid == 4244 && signal == SIGHUP) { /* the fixture's gestures daemon */
        gestures_hups++;
        return 0;
    }
    if (pid == 4245 && signal == SIGHUP) { /* the fixture's periphd */
        periphd_hups++;
        return 0;
    }
    if (!allow_rc || pid != 1 || signal != SIGHUP) abort();
    event('H');
    hups++;
    return 0;
}

static int fixture_access(const char *path, int mode)
{
    if (!strcmp(path, "/usr/bin/nmtui")) return fake_nmtui ? 0 : -1;
    if (!strcmp(path, "/sys/firmware/devicetree/base/compatible")) return fake_devicetree ? 0 : -1;
    if (!strcmp(path, FACE_CAMERA_TOOL)) return fake_howdy ? 0 : -1;
    if (!strncmp(path, "/sys/class/input/", 17)) { /* the input devices are the fixture's */
        char mapped[1400];
        return access(map_path(path, mapped, sizeof mapped), mode);
    }
    if (!strcmp(path, HW_LD_SO) || !strcmp(path, HW_DMIDECODE) || !strcmp(path, HW_SMARTCTL) ||
        !strcmp(path, HW_LSPCI) || !strcmp(path, HW_LSUSB) || !strcmp(path, HW_SENSORS))
        return 0; /* upstream hardware tools: the fake command runner answers for them */
    if (!strcmp(path, "/usr/local/bin/locachy-tpm")) return fake_tpm_status ? 0 : -1;
    if (!strcmp(path, LOCACHY_DURESS)) return fake_duress_status ? 0 : -1;
    if (!strcmp(path, LOCACHY_STORAGE)) return fake_storage_status ? 0 : -1;
    if (!strcmp(path, LOCACHY_WINMAINT)) return fake_winmaint_status ? 0 : -1;
    if (!strcmp(path, LOCACHY_BATTERY_MODEL)) return fake_model_status ? 0 : -1;
    if (!strcmp(path, LOCACHY_WINISO)) return -1;
    if (!strcmp(path, SSH_ADMIN_CMD)) return -1;
    if (!strcmp(path, FWUPDMGR)) return fake_fwupd ? 0 : -1;
    if (!strcmp(path, NVIDIA_DRIVER)) return fake_nvidia ? 0 : -1;
    if (!strcmp(path, "/etc/libinput")) return 0; /* its file is the fixture's */
    if (!strcmp(path, MONITOR_RUNTIME_CONF) || !strcmp(path, LABWC_FALLBACK_RC) ||
        !strncmp(path, SYSTEM_KEYMAP_TABLE, strlen(SYSTEM_KEYMAP_TABLE)) ||
        !strncmp(path, LABWC_ENV, strlen(LABWC_ENV)) || !strncmp(path, "/etc/vconsole.conf", 18)) {
        char mapped[1400];
        return access(map_path(path, mapped, sizeof mapped), mode);
    }
    return access(path, mode);
}

/* A system job asked for (jobs-double.h): counted as a fork was. */
static int fail_jobs_submit;
static int submit_hook(void)
{
    event('F');
    if (!allow_rc || fail_jobs_submit) return -1;
    forks++;
    return 0;
}

/* Elsewhere (load_nets' nmcli in the UI loop): no process, no networks. */
static pid_t fixture_fork(void)
{
    if (!allow_rc && pending_command) return -1;
    event('F');
    return allow_rc ? 4000 + ++forks : -1;
}

static pid_t fixture_waitpid(pid_t pid, int *status, int options)
{
    (void)options;
    if (status) *status = 0;
    return pid;
}

static int rescales;
int screen_rescale(void) { rescales++; return 0; }
/* rc.conf: the X230's panel is on DP-3 (monitors.c, the real one, reads it). */
static const char *rc_internal = "DP-3";
/* NAME, VALUE pairs (NULL-ended) rc.conf also has: what a security job left. */
static const char *const *rc_policy;
static const char *const *machine_policy; /* what rc_policy becomes when machine= is written */
/* locachy_network.py as a double: what it was asked (net_last), and the
 * rc.conf lines an applied transition leaves (rc_read gives them). */
static int net_status, net_tor_on, net_clash_on;
static char net_last[80], net_front[16] = "mihomo", net_mode[16] = "tun";
static int network_set(const char *tor, const char *clash, char *why, size_t size)
{
    snprintf(net_last, sizeof net_last, "tor=%s clash=%s", tor ? tor : "-", clash ? clash : "-");
    if (net_status == 0) {
        if (tor) {
            net_tor_on = strcmp(tor, "off") != 0;
            if (net_tor_on) snprintf(net_front, sizeof net_front, "%s", tor);
        }
        if (clash) {
            net_clash_on = strcmp(clash, "off") != 0;
            if (net_clash_on) snprintf(net_mode, sizeof net_mode, "%s", clash);
        }
    }
    snprintf(why, size, "%s", net_status ? "refused: test" : "");
    return net_status;
}
int rc_read(void (*fn)(const char *, const char *, void *), void *arg)
{
    if (rc_file_fixture) return fixture_file_rc_read(fn, arg);
    if (rc_internal[0]) fn("internal_screen", rc_internal, arg);
    for (int i = 0; rc_policy && rc_policy[i]; i += 2) fn(rc_policy[i], rc_policy[i + 1], arg);
    if (net_clash_on) {
        fn("service_clash", CLASH_SERVICE, arg);
        fn("clash_mode", net_mode, arg);
    }
    if (net_tor_on) {
        fn("service_tor", TOR_SERVICE, arg);
        fn("tor_front", net_front, arg);
    }
    /* An installed module: its packages (fake_module_bits) and its rc.conf
     * lines, but its row's switch, which the row's own flag says. */
    for (int i = 0; i < nmodule_tab; i++) {
        const struct module *m = &module_tab[i];
        const struct module_row *row = module_row_id(m->id);
        if (fake_module_bits(m) != (1u << m->npackages) - 1) continue;
        for (int k = 0; k < m->nrc; k++) {
            if (!row || !row->on || strcmp(row->on, m->rc_keys[k]) != 0) fn(m->rc_keys[k], m->rc_vals[k], arg);
        }
    }
    return 0;
}
/* rc_get and rc_has as base/rc.c has them, over this test's rc_read double:
 * the include above renamed rc.c's, whose reader would be rc.c's own, the
 * host's rc.conf (none here: "never the host's file"). */
struct fixture_get { const char *key; char *out; size_t size; int found; };
static void fixture_get_value(const char *name, const char *value, void *arg)
{
    struct fixture_get *g = arg;
    if (strcmp(name, g->key) != 0) return;
    g->found = 1;
    if (g->out && g->size > 0) snprintf(g->out, g->size, "%s", value ? value : "");
}

int rc_get(const char *key, char *out, size_t size)
{
    if (out && size > 0) out[0] = '\0';
    if (!key || !key[0]) return 0;
    struct fixture_get g = { key, out, size, 0 };
    if (rc_read(fixture_get_value, &g) < 0) return 0;
    return g.found;
}

int rc_has(const char *key)
{
    char v[16];
    return rc_get(key, v, sizeof v) && v[strspn(v, " \t")] != '\0';
}

/* Route monitor_profiles_save's conf_transaction through the fixture root and
 * failure injectors (fail_open / fail_close / fail_rename) so tests stay
 * device-free and never touch /etc/locachy/monitor-profiles.conf. */
static int fixture_monitor_transaction(const char *path, conf_transform transform, void *arg)
{
    if (!path || !transform) { errno = EINVAL; return -1; }
    char *orig = NULL;
    size_t len = 0;
    int exists = 0;
    FILE *f = fixture_fopen(path, "rb");
    if (f) {
        exists = 1;
        size_t cap = 256;
        orig = malloc(cap);
        if (!orig) { fclose(f); return -1; }
        for (;;) {
            if (len + 1 >= cap) {
                cap *= 2;
                char *p = realloc(orig, cap);
                if (!p) { free(orig); fclose(f); return -1; }
                orig = p;
            }
            size_t n = fread(orig + len, 1, cap - len - 1, f);
            len += n;
            if (n == 0) break;
        }
        int ferr = ferror(f);
        fclose(f);
        if (ferr) { free(orig); errno = EIO; return -1; }
        orig[len] = '\0';
    } else if (errno != ENOENT) {
        return -1;
    }
    char *rep = NULL;
    size_t rlen = 0;
    int action = transform(orig ? orig : "", len, exists, &rep, &rlen, arg);
    free(orig);
    if (action < 0) { free(rep); return -1; }
    if (action == 1) { free(rep); return 0; }
    char tmp[1400];
    if (snprintf(tmp, sizeof tmp, "%s.tmp", path) >= (int)sizeof tmp) {
        free(rep);
        errno = ENAMETOOLONG;
        return -1;
    }
    FILE *w = fixture_fopen(tmp, "w");
    if (!w) { free(rep); return -1; }
    int err = 0;
    if (rlen > 0 && fwrite(rep, 1, rlen, w) != rlen) err = EIO;
    if (fixture_fclose(w) != 0 && !err) err = errno ? errno : EIO;
    free(rep);
    if (err) { fixture_unlink(tmp); errno = err; return -1; }
    if (fixture_rename(tmp, path) < 0) {
        int saved = errno;
        fixture_unlink(tmp);
        errno = saved;
        return -1;
    }
    return 0;
}
#define conf_transaction fixture_monitor_transaction
#define fopen fixture_fopen
#define opendir fixture_opendir
#define rename fixture_rename
#define unlink fixture_unlink
#define fclose fixture_fclose
#include "../base/monitors.c"
#undef fclose
#undef unlink
#undef rename
#undef opendir
#undef fopen
#undef conf_transaction
int monitor_modes(const char *name, struct monitor_mode *out, int max)
{
    (void)name; (void)out; (void)max;
    return -1; /* sysfs fixture only; advertised-mode selection has its own tests */
}
static int fake_control_fd = -1;
static char control_log[256];
static int fixture_control_fd(void) { return fake_control_fd; }
static int fixture_control_send_fields(int sock, const char *const *fields)
{
    if (sock < 0) return -1;
    size_t n = strlen(control_log);
    for (int i = 0; fields && fields[i]; i++)
        n += (size_t)snprintf(control_log + n, sizeof control_log - n, "%s%s", i ? " " : "", fields[i]);
    snprintf(control_log + n, sizeof control_log - n, ";");
    return 0;
}

static const char *fake_panel_name;
static int fake_panel_orientation = -1;
int monitor_panel_transform(const char *name)
{
    if (fake_panel_name && name && !strcmp(name, fake_panel_name)) return fake_panel_orientation;
    return -1;
}
/* fixture_commit() reaches these for other rows only; the screen rows must not. */
int rc_set(const char *name, const char *value)
{
    if (!allow_rc) abort();
    event('R');
    if (fail_rc) return -1;
    if (rc_file_fixture) {
        char path[1400];
        snprintf(path, sizeof path, "%s/rc.conf", root);
        if (conf_set(path, name, value) < 0) return -1;
    }
    size_t n = strlen(rc_log);
    snprintf(rc_log + n, sizeof rc_log - n, "%s=%s;", name, value ? value : "(none)");
    if (machine_policy && !strcmp(name, "machine")) rc_policy = machine_policy;
    return 0;
}
/* One transaction (one event R): every change logged, or (fail_rc) none. */
int rc_update(const struct conf_change *changes, size_t count)
{
    if (!allow_rc) abort();
    event('R');
    if (fail_rc) return -1;
    for (size_t i = 0; i < count; i++) {
        if (rc_file_fixture) {
            char path[1400];
            snprintf(path, sizeof path, "%s/rc.conf", root);
            if (conf_set(path, changes[i].name, changes[i].value) < 0) return -1;
        }
        size_t n = strlen(rc_log);
        snprintf(rc_log + n, sizeof rc_log - n, "%s=%s;", changes[i].name,
                 changes[i].value ? changes[i].value : "(none)");
    }
    return 0;
}

static int fixture_conf_fields(const char *path, struct conf_field *fields, size_t count)
{
    char mapped[1400];
    return conf_read_fields(fixture_path(path, mapped, sizeof mapped), fields, count);
}

static int fixture_conf_kv_set(const char *path, const char *key, const char *value)
{
    char mapped[1400];
    return conf_kv_set(fixture_path(path, mapped, sizeof mapped), key, value);
}

static int fixture_tablet_state(const char *path, int *capable, int *on)
{
    char mapped[1400];
    return base_tablet_state(fixture_path(path ? path : TABLET_STATE, mapped, sizeof mapped), capable, on);
}

static int fixture_rc_fields(struct conf_field *fields, size_t count)
{
    struct conf_fields ctx = { .fields = fields, .count = count };
    for (size_t i = 0; i < count; i++) fields[i].found = 0;
    return rc_read(take_field, &ctx);
}

static void fixture_snapshot_line(const char *name, const char *value, void *arg)
{
    fprintf(arg, "%s=\"%s\"\n", name, value);
}

static int fixture_save_transaction(const char *path, conf_transform transform, void *arg)
{
    assert(allow_rc && !strcmp(path, RC_CONF));
    char *old = NULL, *out = NULL;
    size_t oldlen = 0, outlen = 0;
    FILE *stream = open_memstream(&old, &oldlen);
    assert(stream && rc_read(fixture_snapshot_line, stream) == 0 && fclose(stream) == 0);
    int rc = transform(old, oldlen, 1, &out, &outlen, arg);
    if (rc == 0) {
        struct conf_change changes[SETTINGS_SAVE_KEYS];
        char before[SETTINGS_SAVE_KEYS][160], after[SETTINGS_SAVE_KEYS][160];
        size_t count = 0;
        for (size_t i = 0; i < sizeof rc_bindings / sizeof *rc_bindings; i++) {
            const struct rc_binding *b = &rc_bindings[i];
            if (!(b->flags & RC_SAVE)) continue;
            struct conf_field a = { b->key, before[count], sizeof before[count], 0 };
            struct conf_field z = { b->key, after[count], sizeof after[count], 0 };
            assert(conf_read_fields_text(old, oldlen, &a, 1) == 0);
            assert(conf_read_fields_text(out, outlen, &z, 1) == 0);
            if (a.found == z.found && (!a.found || !strcmp(a.out, z.out))) continue;
            changes[count++] = (struct conf_change){ b->key, z.found ? z.out : NULL };
        }
        if (count) rc = rc_update(changes, count);
    }
    free(old);
    free(out);
    return rc < 0 ? -1 : 0;
}
int base_call(char *const argv[])
{
    assert(!strcmp(argv[0], "/usr/local/bin/term"));
    if (!strcmp(argv[1], FACE_CAMERA_TOOL)) {
        face_term_args[0] = '\0';
        for (int i = 2; argv[i]; i++) {
            size_t n = strlen(face_term_args);
            snprintf(face_term_args + n, sizeof face_term_args - n, "%s%s", n ? " " : "", argv[i]);
        }
        face_term_calls++;
        return term_status;
    }
    if (!strcmp(argv[1], "/bin/sh") && argv[2] && !strcmp(argv[2], "-c") && argv[3] &&
        !strncmp(argv[3], LOCACHY_DURESS " set;", strlen(LOCACHY_DURESS " set;"))) {
        /* As the Secure Boot row: its words stay until Enter, its status kept. */
        assert(strstr(argv[3], "read -r _; exit $s") && argv[4] == NULL);
        duress_term_calls++;
        if (term_status == 0) fake_duress_status = "set luks";
        return term_status;
    }
    if (!strcmp(argv[1], "/usr/bin/tailscale")) {
        assert(!strcmp(argv[2], "up") && !strcmp(argv[3], "--qr") && argv[4] == NULL);
        tailscale_term_calls++;
        return term_status;
    }
    if (!strcmp(argv[1], "/usr/local/bin/locachy-build")) {
        assert(argv[2] && argv[3] && !argv[4]);
        snprintf(key_term_args, sizeof key_term_args, "%s %s", argv[2], argv[3]);
        return term_status;
    }
    if (!strcmp(argv[1], "/usr/bin/nmtui")) {
        assert(argv[2] == NULL);
        nmtui_term_calls++;
        return term_status;
    }
    assert(!strcmp(argv[1], "/usr/bin/bluetui") && argv[2] == NULL);
    term_calls++;
    return term_status;
}
double uptime(void) { return 0.0; }
int open_candidates(const char *type, char names[][OPEN_NAME], int max)
{ (void)type; (void)names; (void)max; abort(); }
int open_set_rule(const char *type, const char *value) { (void)type; (void)value; abort(); }
int open_containers(char names[][OPEN_NAME], int max) { (void)names; (void)max; abort(); }
int open_host(const char *name) { return strcmp(name, "foot") == 0; }
void open_label(const char *name, const char *type, char *label, size_t size)
{ (void)name; (void)type; (void)label; (void)size; abort(); }
void open_user_dirs(char *home, size_t hsize, char *dirs, size_t dsize)
{ snprintf(home, hsize, "/tmp"); snprintf(dirs, dsize, "Pictures"); }
int screen_cols(void) { return test_cols; }
int screen_char_cells(uint32_t cp) { return cp >= 0x2E80 && cp <= 0xA4CF ? 2 : 1; }
int screen_rows(void) { return test_rows; }
void screen_cell_at(int x, int y, int *col, int *row) { *col = x; *row = y; }
void screen_bar(const char *title, const char *ime) { (void)title; (void)ime; }
void screen_fill(int x, int y, int w, int h, uint32_t color)
{
    for (int row = y; row < y + h; row++) for (int col = x; col < x + w; col++) {
        if (row < 0 || row >= test_rows || col < 0 || col >= test_cols) continue;
        canvas[row][col] = ' ';
        colors[row][col] = color;
    }
}
void screen_text(int x, int y, const char *text, uint32_t fg, uint32_t bg)
{
    (void)fg;
    if (y < 0 || y >= test_rows) return;
    for (int i = 0; text[i] && x + i < test_cols; i++) {
        if (x + i < 0) continue;
        canvas[y][x + i] = text[i];
        colors[y][x + i] = bg;
    }
}
static int canvas_has(const char *text)
{
    size_t len = strlen(text);
    for (int row = 0; row < test_rows; row++) {
        canvas[row][test_cols] = '\0';
        for (int col = 0; col + (int)len <= test_cols; col++) {
            size_t i = 0;
            for (; i < len; i++) {
                if (canvas[row][col + i] != text[i]) break;
            }
            if (i == len) return 1;
        }
    }
    return 0;
}
void screen_flush(void)
{
    frames++;
    if (!settings_page) {
        assert(canvas_has("[Left]") && canvas_has("[Right]"));
        assert(canvas_has("[Above]") && canvas_has("[Below]"));
        /* Each frame of the page has its way out: the back button, or the
         * X,Y prompt drawn over the bottom rows (ui_prompt_ask's box, which
         * says Esc: cancel there). */
        assert(canvas_has("Esc: back") || canvas_has("Esc: cancel"));
    }
    if (snapshot[0]) {
        char path[1400];
        snprintf(path, sizeof path, "%s/%s.txt", root, snapshot);
        FILE *f = fopen(path, "w");
        assert(f);
        for (int i = 0; i < test_rows; i++) {
            fwrite(canvas[i], 1, (size_t)test_cols, f);
            fputc('\n', f);
        }
        assert(fclose(f) == 0);
    }
}
/* The next key of keys[]; -2 is a pointer event: mouse, as K_POINTER. */
const struct pointer_event *pointer_last(void) { return &mouse; }
int key_poll_timeout(int fd, int timeout)
{
    (void)fd; (void)timeout;
    assert(keypos < nkeys);
    key_at = keypos;
    int key = keys[keypos++];
    return key == -2 ? K_POINTER : key;
}

static void file_text(const char *relative, const char *text)
{
    if (!strcmp(relative, "monitors.conf")) {
        char profile[1400];
        snprintf(profile, sizeof profile, "%s/monitor-profiles.conf", root);
        unlink(profile); /* a fixture import starts with legacy settings */
    }
    char path[1400];
    snprintf(path, sizeof path, "%s/%s", root, relative);
    FILE *f = fopen(path, "w");
    assert(f);
    assert(fputs(text, f) >= 0 && fclose(f) == 0);
}

static void connector(const char *name, const char *status, const char *modes)
{
    char path[1400], relative[128];
    snprintf(path, sizeof path, "%s/drm/card9-%s", root, name);
    assert(mkdir(path, 0700) == 0 || errno == EEXIST);
    snprintf(relative, sizeof relative, "drm/card9-%s/status", name);
    file_text(relative, status);
    snprintf(relative, sizeof relative, "drm/card9-%s/modes", name);
    file_text(relative, modes);
}

static int monitor_index(const char *name)
{
    for (int i = 0; i < nmonitors; i++) if (!strcmp(name, monitors[i].name)) return i;
    return -1;
}

/* The screen row of setting idx on the page last drawn, or -1 when it is not shown. */
static int item_row(int idx)
{
    int k = entry_of(idx);
    const struct ui_rect *body = &settings_ui.layout.body;
    int offset = k - settings_ui.list_top;
    return offset < 0 || offset >= body->rows || body->cols <= 0 ? -1 : body->row + offset;
}

static int text_x(void)
{
    int col = settings_ui.layout.body.col;
    return col + (col ? 1 : 2);
}

static int sidebar_cat_at(int row)
{
    int hit = ui_hit_at(1, row);
    return hit >= UI_APP_HIT_SIDEBAR && hit < UI_APP_HIT_TAB ?
           settings_category_at(settings_ui.sidebar_top + hit - UI_APP_HIT_SIDEBAR) : -1;
}

static int sidebar_row(int c)
{
    for (int row = 0; row < screen_rows(); row++)
        if (sidebar_cat_at(row) == c) return row;
    return -1;
}

static int fixture_settings_pointer(void)
{
    struct ui_input input = ui_input_decode(K_POINTER, 0, 1);
    return settings_pointer(&input);
}

static void arrangement_draw(void)
{
    struct ui_app app = { .content_top = 2, .reserve_notice = 1, .draw_body = arrangement_body };
    ui_app_draw(&app);
}

static struct pointer_event arrangement_mouse_at(int id)
{
    int l = test_cols, r = -1, t = test_rows, b = -1;
    for (int y = 0; y < test_rows; y++) for (int x = 0; x < test_cols; x++) if (ui_hit_at(x, y) == id) {
        if (x < l) l = x;
        if (x > r) r = x;
        if (y < t) t = y;
        if (y > b) b = y;
    }
    assert(r >= l && b >= t);
    return (struct pointer_event){ .col = (l + r + 1) / 2, .row = (t + b + 1) / 2,
        .button = BTN_LEFT, .pressed = 1, .clicks = 1 };
}

static void check_geometry(int place)
{
    struct monitor_rect rects[MAX_MONITORS];
    int indices[MAX_MONITORS], n = arrangement_rects(rects, indices), a = -1, b = -1;
    for (int i = 0; i < n; i++) {
        if (!strcmp(rects[i].name, "HEADLESS-1")) a = i;
        if (!strcmp(rects[i].name, "HEADLESS-2")) b = i;
    }
    assert(a >= 0 && b >= 0);
    assert(rects[a].width == 1024 && rects[a].height == 576);
    assert(rects[b].width == 853 && rects[b].height == 480);
    if (place == MONITOR_RIGHT) assert(rects[b].x == rects[a].width && rects[b].y == 0);
    if (place == MONITOR_LEFT) assert(rects[a].x == rects[b].width && rects[b].x == 0);
    if (place == MONITOR_ABOVE) assert(rects[a].y == rects[b].height && rects[b].y == 0);
    if (place == MONITOR_BELOW) assert(rects[b].y == rects[a].height && rects[b].x == 0);
}

static void enter_direction(int place)
{
    int b = monitor_index("HEADLESS-2");
    assert(b >= 0);
    nkeys = keypos = 0;
    int current = monitors[b].place;
    for (int i = 0; i < (place - current + 4) % 4; i++) keys[nkeys++] = K_RIGHT;
    keys[nkeys++] = '\n';
    keys[nkeys++] = 27;
    selected = SR_ARRANGE;
    int before = frames;
    assert(setting_dispatch('\n') == 1);
    assert(keypos == nkeys && frames > before);
}

static void prepare(void)
{
    char path[1400];
    assert(mkdir(root, 0700) == 0 || errno == EEXIST);
    snprintf(path, sizeof path, "%s/drm", root);
    assert(mkdir(path, 0700) == 0 || errno == EEXIST);
    connector("HEADLESS-1", "connected\n", "1280x720\n1920x1080\n");
    connector("HEADLESS-2", "connected\n", "1280x720\n1920x1080\n");
    file_text("monitors.conf", "HEADLESS-1=origin,1280x720,1.25\nHEADLESS-2=right,1280x720,1.5\n");
    load_monitors();
    assert(nmonitors == 2 && monitors[monitor_anchor()].place == MONITOR_ORIGIN);
}

static void quirks_text(char *text, size_t size)
{
    char path[1400];
    snprintf(path, sizeof path, "%s/local-overrides.quirks", root);
    FILE *f = fopen(path, "r");
    size_t n = f ? fread(text, 1, size - 1, f) : 0;
    text[n] = '\0';
    if (f) fclose(f);
}

static char *labwc_fragment(const char *template);

/* Touchpad Scrolling and Middle-button Scrolling: rc.conf lines, labwc
 * <device>/<device category="touchpad"> rendering, and libinput's local quirks
 * (the rest of the file kept; circular-only width/dwell hidden unless circular
 * scrolling is chosen or customized). */
static void circular_step(int dir, const char *rc, const char *note, const char *theirs, const char *section)
{
    char text[1024], expected[1024];
    rc_log[0] = '\0';
    fixture_commit(dir);
    quirks_text(text, sizeof text);
    snprintf(expected, sizeof expected, "%s\n%s", theirs, section);
    assert(strstr(rc_log, rc) && strstr(notice, note) && !strcmp(text, expected));
}

static void test_circular(void)
{
    static const char theirs[] = "[A tablet of theirs]\nMatchName=*Tablet*\nAttrPressureRange=10:8\n";
    static const char libinput_tpl[] =
        "  <libinput>\n"
        "    <device>\n"
        "      <scrollMethod></scrollMethod>\n"
        "      <scrollButton></scrollButton>\n"
        "    </device>\n"
        "    <device category=\"touchpad\">\n"
        "      <scrollMethod></scrollMethod>\n"
        "    </device>\n"
        "  </libinput>\n";
#define CIRCULAR_TEXT(value) "[LOCachy touchpad circular scrolling]\n" \
    "# settings: Touchpad Scrolling (rc.conf touchpad_scroll)\n" \
    "MatchUdevType=touchpad\nModelCircularTouchpad=" value "\n"
    static const char on[] = CIRCULAR_TEXT("1"), off[] = CIRCULAR_TEXT("0");
    char text[1024], path[1400], *xml;
    snprintf(path, sizeof path, "%s/local-overrides.quirks", root);
    assert(setting_category(SR_CIRC) == CAT_INPUT && setting_category(SR_MID_SCROLL) == CAT_INPUT &&
           setting_category(SR_BLANK) == CAT_POWER);
    /* Legacy touchpad_circular fallback when touchpad_scroll is absent. */
    tp_scroll = LABWC_TP_SCROLL_AUTO; tp_scroll_seen = 0;
    on_rc("touchpad_circular", "1", NULL);
    assert(tp_scroll == LABWC_TP_SCROLL_CIRCULAR);
    on_rc("touchpad_circular", "0", NULL);
    assert(tp_scroll == LABWC_TP_SCROLL_TWOFINGER);
    on_rc("touchpad_circular", "yes", NULL);
    assert(tp_scroll == LABWC_TP_SCROLL_AUTO);
    on_rc("touchpad_scroll", "edge", NULL);
    assert(tp_scroll == LABWC_TP_SCROLL_EDGE && tp_scroll_seen);
    on_rc("touchpad_circular", "1", NULL);
    assert(tp_scroll == LABWC_TP_SCROLL_EDGE); /* explicit touchpad_scroll wins */
    on_rc("touchpad_scroll", "auto", NULL);
    assert(tp_scroll == LABWC_TP_SCROLL_AUTO);
    assert(apply_circular() == 0); /* as at boot (settings --apply) */
    quirks_text(text, sizeof text);
    assert(!text[0]); /* auto: no file made */
    file_text("local-overrides.quirks", theirs);
    selected = SR_CIRC;
    circular_step(+1, "touchpad_scroll=twofinger;", "two fingers", theirs, off);
    xml = labwc_fragment(libinput_tpl);
    assert(strstr(xml, "<scrollMethod>twofinger</scrollMethod>") && !strstr(xml, "onbutton"));
    free(xml);
    circular_step(+1, "touchpad_scroll=edge;", "linear edge scrolling", theirs, off);
    xml = labwc_fragment(libinput_tpl);
    assert(strstr(xml, "<scrollMethod>edge</scrollMethod>"));
    free(xml);
    circular_step(+1, "touchpad_scroll=circular;", "circular outer-ring", theirs, on);
    assert(apply_circular() == 0); /* at boot: the same file */
    quirks_text(text, sizeof text);
    assert(strstr(text, on));
    xml = labwc_fragment(libinput_tpl);
    assert(!strstr(xml, "<scrollMethod>"));
    free(xml);
    circular_step(+1, "touchpad_scroll=none;", "turned off", theirs, off);
    xml = labwc_fragment(libinput_tpl);
    assert(strstr(xml, "<scrollMethod>none</scrollMethod>"));
    free(xml);
    circular_step(+1, "touchpad_scroll=auto;", "auto (device default)", theirs, "");
    /* Removing only our section deletes the local quirks file when empty. */
    file_text("local-overrides.quirks", on);
    tp_scroll = LABWC_TP_SCROLL_NONE;
    fixture_commit(+1);
    assert(tp_scroll == LABWC_TP_SCROLL_AUTO && access(path, F_OK) != 0);
    /* Circular-only width/dwell rows are hidden unless circular mode is active. */
    int page_before = settings_page;
    settings_page = 1;
    settings_focus = SETTINGS_ROW;
    entries_dirty = 1;
    draw();
    assert(category == CAT_INPUT && canvas_has("Mouse & Touchpad") && canvas_has("Touchpad Scrolling") &&
           canvas_has("< auto (device default) >") && canvas_has("Middle-button Scrolling") &&
           !canvas_has("Circular scroll range") && !canvas_has("Circular scroll dwell"));
    tp_scroll = LABWC_TP_SCROLL_CIRCULAR;
    entries_dirty = 1;
    draw();
    assert(canvas_has("< circular (outer ring) >") && canvas_has("Circular scroll range") &&
           canvas_has("Circular scroll dwell"));
    settings_focus = SETTINGS_CATEGORY;
    settings_page = page_before;
    tp_scroll = LABWC_TP_SCROLL_AUTO;
    /* Middle-button scrolling cycles auto -> on -> off -> auto and renders <device> only. */
    selected = SR_MID_SCROLL;
    rc_log[0] = '\0';
    fixture_commit(+1);
    assert(mid_scroll == LABWC_MID_SCROLL_ON && strstr(rc_log, "middle_button_scroll=on;"));
    xml = labwc_fragment(libinput_tpl);
    assert(strstr(xml, "<scrollMethod>onbutton</scrollMethod>") && strstr(xml, "<scrollButton>274</scrollButton>"));
    free(xml);
    rc_log[0] = '\0';
    fixture_commit(+1);
    assert(mid_scroll == LABWC_MID_SCROLL_OFF && strstr(rc_log, "middle_button_scroll=off;"));
    xml = labwc_fragment(libinput_tpl);
    assert(strstr(xml, "<scrollMethod>none</scrollMethod>") && !strstr(xml, "<scrollButton>"));
    free(xml);
    rc_log[0] = '\0';
    fixture_commit(+1);
    assert(mid_scroll == LABWC_MID_SCROLL_AUTO && strstr(rc_log, "middle_button_scroll=auto;"));
    xml = labwc_fragment(libinput_tpl);
    assert(!strstr(xml, "<scrollMethod>") && !strstr(xml, "<scrollButton>"));
    free(xml);
    /* Circular scroll width and dwell remain independently adjustable. */
    assert(circular_width == 25 && circular_delay == 300);
    selected = SR_CIRC_WIDTH;
    fixture_commit(-1);
    assert(circular_width == 24 && circular_width_set);
    quirks_text(text, sizeof text);
    assert(strstr(text, "AttrCircularScrollRingWidth=24") && !strstr(text, "ModelCircularTouchpad="));
    selected = SR_CIRC_DWELL;
    fixture_commit(+1);
    assert(circular_delay == 350 && circular_delay_set);
    quirks_text(text, sizeof text);
    assert(strstr(text, "AttrCircularScrollDwell=350") && strstr(text, "AttrCircularScrollRingWidth=24"));
    selected = SR_CIRC_WIDTH;
    fail_open = 1;
    fixture_commit(+1);
    fail_open = 0;
    assert(circular_width == 24 && circular_width_set && strstr(notice, "Cannot write"));
    circular_width = 25; circular_delay = 300;
    circular_width_set = circular_delay_set = 0;
    tp_scroll = LABWC_TP_SCROLL_AUTO; tp_scroll_seen = 0;
    mid_scroll = LABWC_MID_SCROLL_AUTO;
    entries_dirty = 1;
    assert(apply_circular() == 0);
    puts("PASS touchpad scrolling and middle-button scrolling: auto/twofinger/edge/circular/none, "
         "legacy touchpad_circular fallback, circular row visibility, labwc XML profiles, and width/dwell");
}

static void mkp(const char *rel);

/* A fixture input device: /sys/class/input/EVENT/device as sysfs has it
 * (properties: INPUT_PROP_* bits, in hex). */
static void input_device(const char *event, const char *name, const char *props, const char *bus,
                         const char *vendor, const char *product)
{
    char rel[256], text[256];
    snprintf(rel, sizeof rel, "sys/class/input/%s/device/id", event);
    mkp(rel);
    const char *files[5][2] = { { "name", name }, { "properties", props }, { "id/bustype", bus },
                                { "id/vendor", vendor }, { "id/product", product } };
    for (int i = 0; i < 5; i++) {
        snprintf(rel, sizeof rel, "sys/class/input/%s/device/%s", event, files[i][0]);
        snprintf(text, sizeof text, "%s\n", files[i][1]);
        file_text(rel, text);
    }
}

/* Pointing sticks: found by INPUT_PROP_POINTING_STICK, there only with the
 * attributes the rows set (on the input device's parent, whichever serio port
 * it is on); written as the rows say, and "applied" only when the writes
 * took. */
static void read_fixture(const char *relative, char *out, size_t size);

static void test_pointing_stick(void)
{
    char path[1400], value[64];
    input_device("event6", "TPPS/2 IBM TrackPoint", "21", "0011", "0002", "000a");
    input_device("event5", "SynPS/2 Synaptics TouchPad", "5", "0011", "0002", "0007");
    mkp("sys/class/input/event5/device/device");
    file_text("sys/class/input/event5/device/device/sensitivity", "128\n"); /* not a stick: passed over */
    assert(!scan_pointing_devices(1) && ntp_dirs == 0);
    mkp("sys/class/input/event6/device/device");
    file_text("sys/class/input/event6/device/device/sensitivity", "128\n");
    file_text("sys/class/input/event6/device/device/speed", "97\n");
    assert(!scan_pointing_devices(1)); /* press_to_select missing: no rows */
    file_text("sys/class/input/event6/device/device/press_to_select", "0\n");
    assert(scan_pointing_devices(1) && ntp_dirs == 1 && strstr(tp_dirs[0], "event6"));
    tp_present = 1;
    tp_sens = 230;
    tp_speed = 190;
    tp_pts = 1;
    assert(apply_all() == 0);
    read_fixture("sys/class/input/event6/device/device/sensitivity", value, sizeof value);
    assert(atoi(value) == 230);
    read_fixture("sys/class/input/event6/device/device/speed", value, sizeof value);
    assert(atoi(value) == 190);
    read_fixture("sys/class/input/event6/device/device/press_to_select", value, sizeof value);
    assert(atoi(value) == 1);
    /* A write that does not take: saved, but never "applied". */
    snprintf(path, sizeof path, "%s/sys/class/input/event6/device/device/speed", root);
    assert(unlink(path) == 0 && mkdir(path, 0755) == 0);
    selected = SR_TP_SENS;
    rc_log[0] = '\0';
    fixture_commit(+1);
    assert(tp_sens == 240 && strstr(rc_log, "trackpoint_sensitivity=240;") && strstr(notice, "not in effect") &&
           strstr(notice, "speed") && !strstr(notice, "applied"));
    assert(rmdir(path) == 0);
    tp_present = ntp_dirs = 0;
    tp_sens = TP_SENS_DEFAULT;
    tp_speed = TP_SPEED_DEFAULT;
    tp_pts = 0;
    puts("PASS pointing sticks: INPUT_PROP_POINTING_STICK with its writable attributes on any serio port; "
         "a write that fails is reported, never \"applied\"");
}

/* Render a real template fragment with the Settings input state. */
static char *labwc_fragment(const char *template)
{
    char *text = NULL;
    size_t len = 0;
    file_text("labwc-fragment.xml", template);
    assert(render_desktop("/fixture/labwc-fragment.xml", &text, &len) == 0);
    return text;
}

static void labwc_written(const char *line, char *out, size_t size)
{
    char *text = labwc_fragment(line);
    snprintf(out, size, "%s", text);
    free(text);
}

static void clicks_step(int dir, const char *rc, const char *note, const char *when, const char *file,
                        const char *tap, const char *method)
{
    char text[2048], line[128];
    rc_log[0] = '\0';
    fixture_commit(dir);
    quirks_text(text, sizeof text);
    assert(!strcmp(rc_log, rc) && strstr(notice, note) && strstr(notice, when) && !strcmp(text, file));
    labwc_written("      <tap>yes</tap>\n", line, sizeof line);
    assert(!strcmp(line, tap));
    labwc_written("      <clickMethod></clickMethod>\n", line, sizeof line);
    assert(!strcmp(line, method));
}

/* Touchpad Clicks: rc.conf's touchpad_clicks; labwc's tap to click and click
 * method; for "pointing" a section of libinput's local quirks for each
 * clickpad (INPUT_PROP_BUTTONPAD) only, kept while "pointing" stays (a
 * touchpad not probed yet at boot), removed with it; the rest of the file
 * kept. test-touchpad-clicks runs the same section through libinput. */
static void test_touchpad_clicks(void)
{
    static const char theirs[] = "[A tablet of theirs]\nMatchName=*Tablet*\nAttrPressureRange=10:8\n";
#define CLICKPAD_TEXT "[LOCachy touchpad clicks: SynPS/2 Synaptics TouchPad]\n" \
    "# settings: Touchpad Clicks, pointing only (rc.conf touchpad_clicks): this clickpad's own press is no click\n" \
    "MatchUdevType=touchpad\nMatchBus=ps2\nMatchVendor=0x0002\nMatchProduct=0x0007\n" \
    "MatchName=SynPS/2 Synaptics TouchPad\nAttrEventCode=-BTN_LEFT;-BTN_RIGHT;-BTN_MIDDLE\n"
#define ODD_TEXT "[LOCachy touchpad clicks: Odd *1 * *pad*]\n" \
    "# settings: Touchpad Clicks, pointing only (rc.conf touchpad_clicks): this clickpad's own press is no click\n" \
    "MatchUdevType=touchpad\nMatchBus=bluetooth\nMatchVendor=0x05AC\nMatchProduct=0x0265\n" \
    "MatchName=Odd *1 * *pad*\nAttrEventCode=-BTN_LEFT;-BTN_RIGHT;-BTN_MIDDLE\n"
#define ZERO_ID_TEXT "[LOCachy touchpad clicks: ZeroID Pad]\n" \
    "# settings: Touchpad Clicks, pointing only (rc.conf touchpad_clicks): this clickpad's own press is no click\n" \
    "MatchUdevType=touchpad\nMatchBus=i2c\n" \
    "MatchName=ZeroID Pad\nAttrEventCode=-BTN_LEFT;-BTN_RIGHT;-BTN_MIDDLE\n"
#define CIRCULAR_ON "[LOCachy touchpad circular scrolling]\n" \
    "# settings: Touchpad Scrolling (rc.conf touchpad_scroll)\n" \
    "MatchUdevType=touchpad\nModelCircularTouchpad=1\n"
    static const char at_once[] = "programs after home, the shared display at once.";
    static const char restart[] = "programs after home, the shared display from its next start.";
    static const char tap_yes[] = "      <tap>yes</tap>\n", tap_no[] = "      <tap>no</tap>\n";
    static const char none[] = "      <clickMethod>none</clickMethod>\n";
    char text[2048], expected[2048], from[1400], to[1400];
    int pads = -1, changed;
    on_rc("touchpad_clicks", "press", NULL);
    assert(clicks == CLICKS_PRESS);
    on_rc("touchpad_clicks", "pointing", NULL);
    assert(clicks == CLICKS_POINTING);
    on_rc("touchpad_clicks", "yes", NULL);
    assert(clicks == CLICKS_TAP);
    /* A clickpad, a TrackPoint and a touchpad with two buttons of its own
     * (Panasonic's round one): only the clickpad gets a section. */
    input_device("event5", "SynPS/2 Synaptics TouchPad", "5", "0011", "0002", "0007");
    input_device("event6", "TPPS/2 IBM TrackPoint", "21", "0011", "0002", "000a");
    input_device("event7", "SYNA0103:00 06CB:CE53 Touchpad", "1", "0018", "06cb", "ce53");
    mkp("sys/class/input/input5");
    assert(apply_clicks(&pads, &changed) == 0 && pads == 0 && !changed); /* as at boot: tap and press, nothing written */
    quirks_text(text, sizeof text);
    assert(!text[0]);
    file_text("local-overrides.quirks", theirs);
    selected = SR_CLICKS;
    clicks_step(+1, "touchpad_clicks=press;", "Touchpads click when pressed, not when tapped", at_once, theirs,
                tap_no, "");
    snprintf(expected, sizeof expected, "%s\n%s", theirs, CLICKPAD_TEXT);
    clicks_step(+1, "touchpad_clicks=pointing;", "Touchpads only point; separate buttons still click", restart,
                expected, tap_no, none);
    assert(apply_clicks(&pads, &changed) == 0 && pads == 1 && !changed); /* at boot: the same file */
    quirks_text(text, sizeof text);
    assert(!strcmp(text, expected));
    /* At boot before the touchpad's driver: its section stays. */
    snprintf(from, sizeof from, "%s/sys/class/input/event5", root);
    snprintf(to, sizeof to, "%s/sys/class/input-event5-later", root);
    assert(rename(from, to) == 0);
    assert(apply_clicks(&pads, &changed) == 0 && pads == 1 && !changed);
    quirks_text(text, sizeof text);
    assert(!strcmp(text, expected));
    /* Another clickpad (Bluetooth, leading/trailing spaces and characters
     * libinput's parser could not take as-is): leading spaces are trimmed. */
    input_device("event8", "  Odd #1 = [pad]  ", "4", "0005", "05ac", "0265");
    assert(apply_clicks(&pads, &changed) == 0 && pads == 2 && changed);
    snprintf(expected, sizeof expected, "%s\n%s\n%s", theirs, CLICKPAD_TEXT, ODD_TEXT);
    quirks_text(text, sizeof text);
    assert(!strcmp(text, expected));
    /* A clickpad with zero vendor/product omits MatchVendor and MatchProduct. */
    input_device("event9", "  ZeroID Pad  ", "4", "0018", "0000", "0000");
    assert(apply_clicks(&pads, &changed) == 0 && pads == 3 && changed);
    snprintf(expected, sizeof expected, "%s\n%s\n%s\n%s", theirs, CLICKPAD_TEXT, ODD_TEXT, ZERO_ID_TEXT);
    quirks_text(text, sizeof text);
    assert(!strcmp(text, expected));
    char from9[1400], to9[1400];
    snprintf(from9, sizeof from9, "%s/sys/class/input/event9", root);
    snprintf(to9, sizeof to9, "%s/sys/class/input-event9-later", root);
    assert(rename(from9, to9) == 0);
    /* The circular row's section beside them; leaving "pointing" removes
     * only these. */
    tp_scroll = LABWC_TP_SCROLL_CIRCULAR;
    assert(apply_circular() == 0);
    snprintf(expected, sizeof expected, "%s\n%s\n%s\n%s\n%s", theirs, CLICKPAD_TEXT, ODD_TEXT, ZERO_ID_TEXT, CIRCULAR_ON);
    quirks_text(text, sizeof text);
    assert(!strcmp(text, expected));
    snprintf(expected, sizeof expected, "%s\n%s", theirs, CIRCULAR_ON);
    clicks_step(+1, "touchpad_clicks=(none);", "Touchpads click when tapped or pressed", restart, expected,
                tap_yes, "");
    /* Backwards: pointing only again (the first clickpad only now); a file
     * that cannot be written leaves rc.conf and the row as they were. */
    assert(rename(to, from) == 0);
    char from8[1400], to8[1400];
    snprintf(from8, sizeof from8, "%s/sys/class/input/event8", root);
    snprintf(to8, sizeof to8, "%s/sys/class/input-event8-later", root);
    assert(rename(from8, to8) == 0);
    assert(apply_clicks(NULL, NULL) == 0); /* not pointing only: nothing kept of the second */
    fail_open = 1;
    rc_log[0] = '\0';
    fixture_commit(-1);
    fail_open = 0;
    assert(clicks == CLICKS_TAP && !strcmp(rc_log, "touchpad_clicks=pointing;touchpad_clicks=(none);") &&
           strstr(notice, "Cannot write") && strstr(notice, "local-overrides.quirks"));
    snprintf(expected, sizeof expected, "%s\n%s\n%s", theirs, CIRCULAR_ON, CLICKPAD_TEXT);
    clicks_step(-1, "touchpad_clicks=pointing;", "Touchpads only point", restart, expected, tap_no, none);
    snprintf(expected, sizeof expected, "%s\n%s\n", theirs, CIRCULAR_ON);
    clicks_step(-1, "touchpad_clicks=press;", "Touchpads click when pressed", restart, expected, tap_no, "");
    /* No clickpad and no standard touchpad here: pointing only says so, includes
     * the honest HID mouse-emulated note, and nothing waits for a restart. */
    assert(rename(from, to) == 0);
    clicks_step(+1, "touchpad_clicks=pointing;", "Touchpads do not tap; none here clicks by pressing", at_once,
                expected, tap_no, none);
    assert(strstr(notice, "No standard touchpad detected; HID mouse-emulated touchpads handle tapping in hardware."));
    char hint[256];
    row_hint_text(setting_row_at(SR_CLICKS), hint, sizeof hint);
    assert(strstr(hint, "No standard touchpad detected; HID mouse-emulated touchpads handle tapping in hardware."));
    int page_before = settings_page;
    settings_page = 1;
    settings_focus = SETTINGS_ROW;
    draw();
    assert(category == CAT_INPUT && canvas_has("Touchpad Clicks") && canvas_has("< pointing only >"));
    settings_focus = SETTINGS_CATEGORY;
    settings_page = page_before;
    clicks = CLICKS_TAP;
    tp_scroll = LABWC_TP_SCROLL_AUTO;
    assert(apply_clicks(NULL, NULL) == 0 && apply_circular() == 0);
    quirks_text(text, sizeof text);
    assert(!strstr(text, "[LOCachy"));
    snprintf(from, sizeof from, "%s/local-overrides.quirks", root);
    assert(unlink(from) == 0);
    puts("PASS touchpad clicks: tap and press, press only, pointing only; labwc's tap and click method; a "
         "libinput section per clickpad only, kept while pointing only stays, removed with it, the rest kept");
}

/* Maintenance Windows status: unfinalized tail partitions and last shrink
 * errors are surfaced honestly on SR_WIN_STATUS, and Enter finishes setup on
 * the disk holding the unfinalized tail triplet. */
static void test_winmaint_status(void)
{
    char line[256];
    fake_winmaint_status =
        "{\"configured\":false,\"shrink_plan_armed\":false,\"lock_held\":false,"
        "\"unfinalized_disk\":\"/dev/nvme0n1\",\"last_shrink_error\":\"partx_failed_1\","
        "\"candidate_disks\":[]}";
    winmaint_load_targets();
    assert(!winmaint_created && !strcmp(winmaint_unfinalized_disk, "/dev/nvme0n1") &&
           !strcmp(winmaint_last_shrink_err, "partx_failed_1"));
    setting_render(SR_WIN_STATUS, line, sizeof line);
    assert(strstr(line, "tail partitions on /dev/nvme0n1 (Enter: finish)"));
    jobs_double_last[0] = '\0';
    winmaint_job = 0;
    winmaint_action(REP_WINMAINT_RECLAIM);
    assert(winmaint_job != 0 && strstr(jobs_double_last, "winmaint-create --size-gib 48 --disk /dev/nvme0n1") &&
           strstr(notice, "Finishing Maintenance Windows setup on /dev/nvme0n1"));
    winmaint_job = 0;
    fake_winmaint_status =
        "{\"configured\":false,\"shrink_plan_armed\":false,\"lock_held\":false,"
        "\"unfinalized_disk\":null,\"last_shrink_error\":\"fsck_failed_4\","
        "\"candidate_disks\":[]}";
    winmaint_load_targets();
    assert(!winmaint_created && !winmaint_unfinalized_disk[0] && !strcmp(winmaint_last_shrink_err, "fsck_failed_4"));
    setting_render(SR_WIN_STATUS, line, sizeof line);
    assert(strstr(line, "not created (last shrink: fsck_failed_4)"));
    fake_winmaint_status =
        "{\"configured\":false,\"shrink_plan_armed\":true,\"lock_held\":false,"
        "\"unfinalized_disk\":null,\"last_shrink_error\":null,\"candidate_disks\":[]}";
    winmaint_load_targets();
    assert(!winmaint_created && winmaint_shrink_armed && !winmaint_unfinalized_disk[0]);
    setting_render(SR_WIN_STATUS, line, sizeof line);
    assert(strstr(line, "shrink plan armed (reboot to finish; Enter, twice: cancel)"));
    jobs_double_last[0] = '\0';
    winmaint_job = 0;
    winmaint_action(REP_WINMAINT_RECLAIM);
    assert(settings_repeat.action == REP_WINMAINT_RECLAIM && winmaint_job == 0 && !jobs_double_last[0] &&
           strstr(notice, "cancel the armed offline shrink plan"));
    winmaint_action(REP_WINMAINT_RECLAIM);
    assert(settings_repeat.action == 0 && winmaint_job != 0 && !strcmp(jobs_double_last, "winmaint-reclaim"));
    winmaint_job = 0;
    fake_winmaint_status = NULL;
    winmaint_shrink_armed = 0;
    winmaint_unfinalized_disk[0] = winmaint_last_shrink_err[0] = '\0';
    puts("PASS winmaint status: unfinalized tail triplet, shrink-plan cancel, and last shrink error");
}

/* key_get for change_key: keys[] with the modifiers held at each and the
 * name keys_last_name gives it (NULL: none), as keys.c has them; the notice
 * as each key is asked for (what the one before it got). */
static int name_any;
static const char *key_names[64];
static char notices[64][sizeof notice];
int key_get(void)
{
    key_at = keypos;
    snprintf(notices[keypos], sizeof notices[0], "%s", notice);
    return key_poll_timeout(-1, -1);
}
int keys_modifiers(void)
{
    if (key_at >= 0 && key_mods[key_at]) return key_mods[key_at];
    if (key_at >= 0 && keys[key_at] > 0 && keys[key_at] <= 26 &&
        keys[key_at] != '\t' && keys[key_at] != '\n' && keys[key_at] != '\r' && keys[key_at] != '\b')
        return KEYS_CTRL;
    return 0;
}
int keys_last_name(char *out, size_t size)
{
    if (key_at < 0 || !key_names[key_at]) return -1;
    snprintf(out, size, "%s", key_names[key_at]);
    return 0;
}
void keys_name_any(int on) { name_any = on; }
/* K_TEXT's text: a character beyond ASCII (keys.c's, from a de or fr table). */
static const char *key_text = "é";
const char *keys_text(void) { return key_text; }
static void press(int key, int mods, const char *name)
{
    assert(nkeys < 64);
    key_mods[nkeys] = mods;
    key_names[nkeys] = name;
    keys[nkeys++] = key;
}

/* The input method's keys: rc.conf's or keys.c's defaults; recorded alone
 * when they type nothing (one bound to nothing too), not another setting's,
 * not a letter alone; saved, process 1 and the shared display's bar told. */
static void test_ime_keys(void)
{
    char dir[1400];
    snprintf(dir, sizeof dir, "%s/proc", root);
    assert(mkdir(dir, 0700) == 0);
    snprintf(dir, sizeof dir, "%s/proc/4242", root);
    assert(mkdir(dir, 0700) == 0);
    snprintf(dir, sizeof dir, "%s/proc/4243", root);
    assert(mkdir(dir, 0700) == 0);
    file_text("proc/4242/comm", "locachy-bar\n");
    file_text("proc/4243/comm", "labwc\n"); /* not told: rc.conf's keys are not its */
    assert(!strcmp(ime_keys[0], "Ctrl+Space") && !strcmp(ime_keys[1], "Henkan_Mode") &&
           !strcmp(ime_keys[2], "Muhenkan") && !strcmp(ime_keys[3], "Zenkaku_Hankaku"));
    on_rc("key_ime_width", "Shift+Space", NULL);
    assert(!strcmp(ime_keys[3], "Shift+Space"));
    on_rc("key_ime_width", "Zenkaku_Hankaku", NULL);
    int page_before = settings_page, hups_before = hups;
    settings_page = 1;
    rc_log[0] = '\0';
    nkeys = keypos = 0;
    press('a', 0, "A");                              /* a letter alone */
    press(K_ACT_IME_RAW, 0, "Muhenkan");             /* direct input's */
    press(K_ACT_LOCK, KEYS_META, "Super+L");         /* the lock's */
    press(K_NAMED, 0, "Hiragana_Katakana");          /* bound to nothing */
    change_key(_(ime_key_labels[1]), ime_key_names[1], ime_keys[1], sizeof ime_keys[1], 1, 1, 1, NULL, 0);
    assert(keypos == nkeys && !name_any);
    assert(strstr(notices[0], "Chinese input key: press it, alone if it types nothing (Henkan_Mode)"));
    assert(strstr(notices[1], "A key that types nothing (Henkan_Mode), or Ctrl, Alt or Super"));
    assert(strstr(notices[2], "That key is another of rc.conf's") && strstr(notices[3], "another of rc.conf's"));
    assert(!strcmp(notice, "Chinese input key: Hiragana_Katakana, saved and applied."));
    assert(!strcmp(ime_keys[1], "Hiragana_Katakana") && !strcmp(rc_log, "key_ime_cn=Hiragana_Katakana;"));
    assert(hups == hups_before + 1 && bar_hups == 1);

    /* It is the Chinese key's now; the lock's row takes no bare key. */
    nkeys = keypos = 0;
    press(K_NAMED, 0, "Hiragana_Katakana");
    press(K_ACT_IME_RAW, 0, "Muhenkan");             /* its own */
    change_key(_(ime_key_labels[2]), ime_key_names[2], ime_keys[2], sizeof ime_keys[2], 1, 1, 1, NULL, 0);
    assert(strstr(notices[1], "another of rc.conf's") && !strcmp(ime_keys[2], "Muhenkan"));
    nkeys = keypos = 0;
    press(K_NAMED, 0, "Henkan_Mode");
    press(27, 0, NULL);
    change_key(_("Lock key"), "key_lock", lock_key, sizeof lock_key, 0, 1, 0, NULL, 0);
    assert(strstr(notices[1], "Ctrl, Alt or Super with a letter, digit, Space, Enter or Tab") &&
           !strstr(notices[1], "types nothing"));
    assert(!strcmp(notice, "Lock key left as it is.") && !strcmp(lock_key, "Super+L") && !name_any);
    assert(!strcmp(rc_log, "key_ime_cn=Hiragana_Katakana;key_ime_raw=Muhenkan;") && bar_hups == 2);

    selected = fixture_row(SR_IMEK, 1);
    settings_focus = SETTINGS_ROW;
    draw();
    assert(category == CAT_INPUT && canvas_has("Chinese input key") && canvas_has("Hiragana_Katakana") && canvas_has("Punctuation width key"));
    settings_focus = SETTINGS_CATEGORY;
    settings_page = page_before;
    snprintf(ime_keys[1], sizeof ime_keys[1], "Henkan_Mode");
    key_at = -1;
    nkeys = keypos = 0;
    puts("PASS input method keys: Henkan_Mode, Muhenkan, Zenkaku_Hankaku unless rc.conf says; a key that types "
         "nothing alone (bound to nothing too), not another setting's, not a letter alone; the bar told");

    /* English completion mode switch (ime_english): off by default, writes rc.conf, signals locachy-bar. */
    char ime_line[256];
    assert(ime_en == 0);
    setting_render(SR_IME_EN, ime_line, sizeof ime_line);
    assert(strstr(ime_line, "English completion mode") && strstr(ime_line, "[OFF]") && strstr(ime_line, "(input method not installed)"));
    fake_rime = 1;
    packages_changed();
    setting_render(SR_IME_EN, ime_line, sizeof ime_line);
    assert(strstr(ime_line, "[OFF]") && !strstr(ime_line, "not installed"));
    on_rc("ime_english", "1", NULL);
    assert(ime_en == 1);
    on_rc("ime_english", "0", NULL);
    assert(ime_en == 0);
    selected = SR_IME_EN;
    int ime_bar_before = bar_hups;
    rc_log[0] = '\0';
    fixture_commit(+1);
    assert(ime_en == 1 && !strcmp(rc_log, "ime_english=1;") && bar_hups == ime_bar_before + 1);
    setting_render(SR_IME_EN, ime_line, sizeof ime_line);
    assert(strstr(ime_line, "[ON ]"));
    rc_log[0] = '\0';
    fail_rc = 1;
    fixture_commit(+1);
    fail_rc = 0;
    assert(ime_en == 1 && !rc_log[0] && bar_hups == ime_bar_before + 1 && strstr(notice, "Cannot write"));
    rc_log[0] = '\0';
    fixture_commit(-1);
    assert(ime_en == 0 && !strcmp(rc_log, "ime_english=0;") && bar_hups == ime_bar_before + 2);
    fake_rime = 0;
    packages_changed();
    puts("PASS English completion mode switch: default off, rc.conf write, SIGHUP to locachy-bar, rollback on write failure");
}

/* keys.c's keyboards (doubles): the built-in one types the system's keymap,
 * a USB one its own; what keyboards.conf was given. */
static struct keys_keyboard fake_keyboards[2] = {
    { .id = "1:1:AT_Translated_Set_2_keyboard", .name = "AT Translated Set 2 keyboard", .keymap = "jp106" },
    { .id = "1133:49948:USB_Keyboard", .name = "USB Keyboard", .keymap = "us", .own = 1 },
};
static char keyboard_log[256];
static int keys_reloads, fail_keymap;
static char system_keymap[48] = "jp106";
static int make_keymap_table_at(const char *keymap, const char *out)
{
    if (fail_keymap) return -1;
    char mapped[1400];
    FILE *f = fopen(map_path(out, mapped, sizeof mapped), "w");
    assert(f);
    fprintf(f, "console %s\nlayout %s\nmodel %s\nvariant -\noptions -\n", keymap,
            !strcmp(keymap, "jp106") ? "jp" : keymap, !strcmp(keymap, "jp106") ? "jp106" : "pc105");
    assert(fclose(f) == 0);
    return 0;
}
int keys_keyboards(struct keys_keyboard *out, int max)
{
    int n = max < 2 ? max : 2;
    memcpy(out, fake_keyboards, (size_t)n * sizeof *out);
    return n;
}
int keys_set_keyboard(const char *id, const char *keymap)
{
    size_t n = strlen(keyboard_log);
    snprintf(keyboard_log + n, sizeof keyboard_log - n, "%s=%s;", id, keymap ? keymap : "");
    for (int i = 0; i < 2; i++) {
        if (strcmp(fake_keyboards[i].id, id) != 0) continue;
        fake_keyboards[i].own = keymap != NULL;
        snprintf(fake_keyboards[i].keymap, sizeof fake_keyboards[i].keymap, "%s", keymap ? keymap : system_keymap);
    }
    return 0;
}
void keys_reload(void)
{
    keys_reloads++;
    char path[1400], name[32], value[48];
    snprintf(path, sizeof path, "%s/keymap.table", root);
    FILE *f = fopen(path, "r");
    while (f && fscanf(f, "%31s %47s", name, value) == 2) {
        if (!strcmp(name, "console")) snprintf(system_keymap, sizeof system_keymap, "%s", value);
    }
    if (f) fclose(f);
    for (int i = 0; i < 2; i++) {
        if (!fake_keyboards[i].own) snprintf(fake_keyboards[i].keymap, sizeof fake_keyboards[i].keymap, "%s", system_keymap);
    }
}
const char *keys_layout_name(const char *field) { return !strcmp(field, "console") ? system_keymap : NULL; }

/* A row for each keyboard with the keymap it types in; one of its own, or
 * the system's again (Delete, or the system's chosen); process 1 and the
 * shared display's bar told, this program's keys read again. */
static void test_keyboards(void)
{
    int page_before = settings_page, hups_before = hups, bar_before = bar_hups;
    settings_page = 1;
    selected = fixture_row(SR_KB, 1);
    settings_focus = SETTINGS_ROW;
    draw();
    assert(nkeyboards_seen == 2 && category == CAT_INPUT);
    assert(canvas_has("AT Translated Set 2 keyboard") && canvas_has("jp106, the system's"));
    assert(canvas_has("USB Keyboard") && canvas_has("us, its own"));
    apply_keymap(&keyboards_seen[1], NULL);
    assert(!strcmp(keyboard_log, "1133:49948:USB_Keyboard=;") && keys_reloads == 1);
    assert(hups == hups_before + 1 && bar_hups == bar_before + 1);
    assert(!strcmp(notice, "USB Keyboard: the system's layout again."));
    draw();
    assert(canvas_has("USB Keyboard") && !canvas_has("us, its own"));
    apply_keymap(&keyboards_seen[1], "us"); /* its table made (keytable), then keyboards.conf */
    assert(strstr(keyboard_log, "1133:49948:USB_Keyboard=us;") && keys_reloads == 2);
    assert(!strcmp(notice, "USB Keyboard: layout us from now on; the boot unlock takes it from the next boot image."));
    apply_keymap(&keyboards_seen[0], "jp106"); /* equal to the default remains explicit */
    assert(strstr(keyboard_log, "1:1:AT_Translated_Set_2_keyboard=jp106;"));
    assert(fake_keyboards[0].own);
    fake_keyboards[1].missing = 1;
    test_cols = 160;
    draw();
    assert(canvas_has("us, its own: no key table, types as the system's"));
    test_cols = 100;
    fake_keyboards[1].missing = 0;
    settings_focus = SETTINGS_CATEGORY;
    settings_page = page_before;
    puts("PASS keyboards: a row each with the keymap it types in (the system's, its own, its own without a "
         "table); chosen or the system's again; process 1 and the bar told");
}

static void read_fixture(const char *relative, char *out, size_t size)
{
    char path[1400];
    snprintf(path, sizeof path, "%s/%s", root, relative);
    FILE *f = fopen(path, "r");
    assert(f);
    size_t n = fread(out, 1, size - 1, f);
    out[n] = '\0';
    assert(fclose(f) == 0);
}

static char clip_buf[8192];
int clipboard_set(int primary, const void *text, size_t size)
{
    (void)primary;
    size_t n = size < sizeof clip_buf - 1 ? size : sizeof clip_buf - 1;
    memcpy(clip_buf, text, n);
    clip_buf[n] = '\0';
    return 0;
}

static void mkp(const char *rel)
{
    char full[1400], cur[1400];
    snprintf(full, sizeof full, "%s/%s", root, rel);
    size_t len = strlen(full);
    for (size_t i = 1; i <= len; i++) {
        if (full[i] == '/' || full[i] == '\0') {
            memcpy(cur, full, i);
            cur[i] = '\0';
            (void)mkdir(cur, 0700);
        }
    }
}

static void file_bytes(const char *rel, const void *data, size_t n)
{
    char path[1400];
    snprintf(path, sizeof path, "%s/%s", root, rel);
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(data, 1, n, f) == n && fclose(f) == 0);
}

static void file_sized(const char *rel, size_t n)
{
    char path[1400];
    snprintf(path, sizeof path, "%s/%s", root, rel);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0 && ftruncate(fd, (off_t)n) == 0 && close(fd) == 0);
}

static void test_display_off(void)
{
    int expected_hups = hups, saved_lock_after = lock_after, saved_auto_lock = auto_lock;
    char line[512], expected[32];
    int toggle = SR_BLANK, timeout = SR_BLANK_AFTER, title = entry_of(toggle) - 1;
    assert(title >= 0 && entries[title].idx == E_TITLE && !strcmp(entries[title].text, "Display"));
    assert(entry_of(timeout) == title + 2 && !setting_opens(setting_row_at(toggle)) && !setting_opens(setting_row_at(timeout)));
    assert(!auto_blank && blank_after == 5);
    selected = timeout;
    draw();
    assert(canvas_has("Display") && canvas_has("Turn off display automatically") &&
           canvas_has("Turn off display after") && canvas_has("< 5 min >"));
    setting_render(toggle, line, sizeof line);
    assert(strstr(line, "Turn off display automatically") && strstr(line, "[OFF]"));
    setting_render(timeout, line, sizeof line);
    assert(strstr(line, "Turn off display after") && strstr(line, "< 5 min >"));

    selected = timeout;
    const int presets[] = { 10, 15, 30, 60, 1, 2, 5, 10 };
    for (size_t i = 0; i < sizeof presets / sizeof presets[0]; i++) {
        rc_log[0] = '\0';
        fixture_commit(+1);
        snprintf(expected, sizeof expected, "blank_after=%d;", presets[i]);
        expected_hups++;
        assert(!auto_blank && blank_after == presets[i] && !strcmp(rc_log, expected) && hups == expected_hups);
    }
    selected = toggle;
    rc_log[0] = '\0';
    fixture_commit(+1);
    assert(auto_blank && blank_after == 10 && !strcmp(rc_log, "auto_blank=1;") && hups == expected_hups + 1);
    fixture_commit(-1);
    expected_hups += 2;
    assert(!auto_blank && blank_after == 10 && !strcmp(rc_log, "auto_blank=1;auto_blank=0;") && hups == expected_hups);
    setting_render(timeout, line, sizeof line);
    assert(strstr(line, "< 10 min >"));
    assert(lock_after == saved_lock_after && auto_lock == saved_auto_lock);

    rc_log[0] = '\0';
    fail_rc = 1;
    fixture_commit(+1);
    assert(!auto_blank && !rc_log[0] && hups == expected_hups && strstr(notice, "Cannot write"));
    selected = timeout;
    fixture_commit(+1);
    assert(blank_after == 10 && !rc_log[0] && hups == expected_hups && strstr(notice, "Cannot write"));
    fail_rc = 0;

    on_rc("auto_blank", "1", NULL);
    assert(auto_blank);
    const char *invalid[] = { "0", "", "10 min", "-1", "61", "99999999999999999999" };
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; i++) {
        on_rc("blank_after", "60", NULL);
        assert(blank_after == 60);
        on_rc("blank_after", invalid[i], NULL);
        assert(blank_after == 5 && auto_blank);
    }
    on_rc("auto_blank", "0", NULL);
    assert(!auto_blank && blank_after == 5);
    selected = toggle;
    draw();
    assert(canvas_has("Turn off display automatically") && canvas_has("Turn off display after") && canvas_has("< 5 min >"));
    puts("PASS Display: independent toggle and saved idle timeout, preset wrap, rc writes and SIGHUP, invalid time defaults to 5");
}

static void test_power_and_hwinfo(void)
{
    int page_before = settings_page;
    settings_page = 1;
    test_cols = 120;
    test_rows = 36;

    /* 1. Populate sysfs power_supply (AC + inserted BAT0 with thresholds + peripheral mouse)
     *    and saved history/meta with a swapped-out spare pack and SWAP handoff event. */
    mkp("sys/class/power_supply/AC");
    file_text("sys/class/power_supply/AC/type", "Mains\n");
    file_text("sys/class/power_supply/AC/online", "1\n");
    file_text("sys/class/power_supply/AC/voltage_now", "20000000\n");

    mkp("sys/class/power_supply/BAT0");
    file_text("sys/class/power_supply/BAT0/type", "Battery\n");
    file_text("sys/class/power_supply/BAT0/present", "1\n");
    file_text("sys/class/power_supply/BAT0/status", "Charging\n");
    file_text("sys/class/power_supply/BAT0/manufacturer", "LGC\n");
    file_text("sys/class/power_supply/BAT0/model_name", "45N1111\n");
    file_text("sys/class/power_supply/BAT0/serial_number", "4102\n");
    file_text("sys/class/power_supply/BAT0/technology", "Li-ion\n");
    file_text("sys/class/power_supply/BAT0/energy_now", "44100000\n");
    file_text("sys/class/power_supply/BAT0/energy_full", "52400000\n");
    file_text("sys/class/power_supply/BAT0/energy_full_design", "56700000\n");
    file_text("sys/class/power_supply/BAT0/power_now", "18500000\n");
    file_text("sys/class/power_supply/BAT0/voltage_now", "12150000\n");
    file_text("sys/class/power_supply/BAT0/voltage_min_design", "11100000\n");
    file_text("sys/class/power_supply/BAT0/cycle_count", "142\n");
    file_text("sys/class/power_supply/BAT0/temp", "315\n");
    file_text("sys/class/power_supply/BAT0/charge_control_start_threshold", "75\n");
    file_text("sys/class/power_supply/BAT0/charge_control_end_threshold", "80\n");

    mkp("sys/class/power_supply/hidpp_battery_0");
    file_text("sys/class/power_supply/hidpp_battery_0/type", "Battery\n");
    file_text("sys/class/power_supply/hidpp_battery_0/scope", "Device\n");
    file_text("sys/class/power_supply/hidpp_battery_0/present", "1\n");
    file_text("sys/class/power_supply/hidpp_battery_0/model_name", "TrackPoint BT\n");
    file_text("sys/class/power_supply/hidpp_battery_0/capacity", "90\n");
    file_text("sys/class/power_supply/hidpp_battery_0/status", "Discharging\n");

    mkp("battery");
    int64_t t_now = (int64_t)time(NULL);
    power_now_override = t_now;
    {
        char meta[512], hist[1024], ev[256];
        snprintf(meta, sizeof meta,
                 "pack_id=SANYO_45N1029_8899\nslot=BAT0\ninserted=0\nlast_seen=%lld\n"
                 "vendor=SANYO\nmodel=45N1029\nserial=8899\ntechnology=Li-ion\n"
                 "capacity_decipct=182\nenergy_now_mwh=9100\nenergy_full_mwh=50000\n"
                 "energy_design_mwh=56700\nvoltage_design_mv=11100\ncycles=310\n",
                 (long long)(t_now - 1800));
        file_text("battery/SANYO_45N1029_8899.meta", meta);
        snprintf(hist, sizeof hist,
                 "%lld\t420\t12400\t21000\t11400\tD\t0\n"
                 "%lld\t182\t11800\t9100\t10900\tD\t0\n"
                 "%lld\t182\t0\t9100\t0\tR\t1\n",
                 (long long)(t_now - 3600), (long long)(t_now - 1801), (long long)(t_now - 1800));
        file_text("battery/SANYO_45N1029_8899.tsv", hist);

        /* Active pack history with a 2-hour sleep gap */
        snprintf(hist, sizeof hist,
                 "%lld\t650\t9200\t34000\t11600\tD\t0\n"
                 "%lld\t620\t0\t32500\t11500\tC\t1\n"
                 "%lld\t800\t16000\t42000\t12050\tC\t1\n",
                 (long long)(t_now - 10800), (long long)(t_now - 1800), (long long)(t_now - 600));
        file_text("battery/LGC_45N1111_4102.tsv", hist);

        snprintf(ev, sizeof ev, "SWAP\t%lld\tBAT0\tSANYO_45N1029_8899\t182\tLGC_45N1111_4102\t620\n",
                 (long long)(t_now - 1800));
        file_text("battery/events.tsv", ev);
    }

    power_refresh_devices();
    /* Handoffs stay unloaded during power_refresh_devices (used by --apply)
     * and load lazily only when building the Power page notes. */
    assert(!power_handoff_loaded && !power_last_handoff[0]);
    assert(npower_devs == 3 && power_thresh_count() == 2);
    assert(!strcmp(power_devs[0].pack_id, "LGC_45N1111_4102") && !power_devs[0].is_offline_pack);
    assert(!strcmp(power_devs[1].pack_id, "SANYO_45N1029_8899") && power_devs[1].is_offline_pack);
    assert(power_devs[2].is_peripheral);

    show_category(CAT_POWER, 1);
    draw();
    assert(power_handoff_loaded && strstr(power_last_handoff, "Last handoff:"));
    assert(category == CAT_POWER && canvas_has("Power & Battery") && canvas_has("Battery curves & health"));
    assert(canvas_has("Charge start threshold") && canvas_has("Charge stop threshold"));
    assert(canvas_has("Lid Close Holdoff") && canvas_has("Critical Battery Level"));
    assert(canvas_has("+1 spare") && canvas_has("Spare (removed)") && canvas_has("Last handoff:"));
    test_display_off();

    /* Power management: lid holdoff, critical battery */
    rc_log[0] = '\0';
    selected = SR_LID_HOLDOFF; /* lid holdoff: 30 s -> 35 s */
    fixture_commit(+1);
    assert(rc_lid_holdoff == 35 && strstr(rc_log, "lid_holdoff=35;"));
    selected = SR_BAT_CRITICAL; /* critical battery: 5% -> 6% */
    fixture_commit(+1);
    assert(rc_battery_critical == 6 && strstr(rc_log, "battery_critical=6;"));

    /* Search '/' finds both battery curves and SMART */
    fixture_search("SMART");
    assert(first_setting() == SR_HWINFO);
    search[0] = '\0';

    /* Settings saves manual limits and notifies the sole writer. */
    const char *end_path = "sys/class/power_supply/BAT0/charge_control_end_threshold";
    const char *start_path = "sys/class/power_supply/BAT0/charge_control_start_threshold";
    int hup_before = hups;
    rc_log[0] = '\0';
    selected = fixture_row(SR_BAT_THRESH, 1); /* stop threshold: 80% -> 85% */
    fail_rc = 1;
    fixture_commit(+1);
    fail_rc = 0;
    assert(rc_bat_end != 85 && hups == hup_before && !rc_log[0]);
    fixture_commit(+1);
    char th_val[32];
    read_fixture(end_path, th_val, sizeof th_val);
    assert(atoi(th_val) == 80 && rc_bat_end == 85 && hups == hup_before + 1 &&
           strstr(rc_log, "battery_charge_end=85;"));
    selected = fixture_row(SR_BAT_THRESH, 0); /* start threshold: 75% -> 80% */
    fixture_commit(+1);
    read_fixture(start_path, th_val, sizeof th_val);
    assert(atoi(th_val) == 75 && rc_bat_start == 80 && hups == hup_before + 2 &&
           strstr(rc_log, "battery_charge_start=80;"));
    /* Simulate the service acknowledging the saved values. */
    file_text(end_path, "85\n");
    file_text(start_path, "80\n");
    power_refresh_devices();

    /* Interactive battery curves subpage: modes, spans, cursor, spare pack tab, copy */
    clip_buf[0] = '\0';
    nkeys = keypos = 0;
    memset(key_mods, 0, sizeof key_mods);
    keys[nkeys++] = 'm';     /* switch to Power (W) */
    keys[nkeys++] = '1';     /* 1h span */
    keys[nkeys++] = K_LEFT;  /* cursor active */
    keys[nkeys++] = '\t';    /* switch to offline Spare pack SANYO_45N1029_8899 */
    keys[nkeys++] = 3;       /* Ctrl+C: copy battery report */
    keys[nkeys++] = 27;      /* back */
    power_curves_page();
    assert(keypos == nkeys);
    assert(strstr(clip_buf, "LGC_45N1111_4102") && strstr(clip_buf, "[Spare — SANYO_45N1029_8899] (removed)"));
    assert(strstr(clip_buf, "Recent handoffs:") && strstr(clip_buf, "BAT0 swapped"));
    puts("PASS Power & Battery: pack identity, spare pack retention, SWAP handoff markers, curves, cursor and EC thresholds");

    /* 2. Populate hardware fixtures (CPU, Mem, SMBIOS Type 16/17, NVMe & ATA SMART,
     *    EDID monitor, hwmon/RAPL sensors, PCI/USB hwdata, DMI) and exercise hwinfo_page. */
    file_text("os-release", "PRETTY_NAME=\"LOCachy\"\n");
    file_text("source-commit", "fbe2cb1f6a8283a1c198e4bfa3c3deabf406628e\n");
    file_text("proc/cpuinfo",
              "processor\t: 0\nvendor_id\t: GenuineIntel\ncpu family\t: 6\nmodel\t\t: 140\n"
              "model name\t: 11th Gen Intel(R) Core(TM) i7-1185G7 @ 3.00GHz\nstepping\t: 1\n"
              "microcode\t: 0xb4\ncpu cores\t: 4\n"
              "flags\t\t: fpu cx16 lahf_lm popcnt sse4_1 sse4_2 ssse3 avx avx2 bmi1 bmi2 f16c fma abm movbe xsave aes vaes avx512f avx512bw avx512cd avx512dq avx512vl vmx\n\n");
    file_text("proc/meminfo",
              "MemTotal:       16384000 kB\nMemFree:         8000000 kB\n"
              "MemAvailable:   12000000 kB\nBuffers:          256000 kB\n"
              "Cached:          3500000 kB\nSReclaimable:     244000 kB\n"
              "Shmem:            128000 kB\nSwapTotal:      16777216 kB\n"
              "SwapFree:       16000000 kB\n");
    mkp("sys/devices/system/cpu/cpu0/cache/index0");
    file_text("sys/devices/system/cpu/cpu0/cache/index0/level", "1\n");
    file_text("sys/devices/system/cpu/cpu0/cache/index0/type", "Data\n");
    file_text("sys/devices/system/cpu/cpu0/cache/index0/size", "48K\n");
    mkp("sys/devices/system/cpu/cpu0/cpufreq");
    file_text("sys/devices/system/cpu/cpu0/cpufreq/scaling_driver", "intel_pstate\n");
    file_text("sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", "powersave\n");
    file_text("sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", "2400000\n");
    file_text("sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_min_freq", "400000\n");
    file_text("sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", "4800000\n");
    mkp("sys/devices/system/cpu/vulnerabilities");
    file_text("sys/devices/system/cpu/vulnerabilities/meltdown", "Not affected\n");

    /* Binary SMBIOS Type 16 (2 slots, 32 GiB max) + Type 17 (16 GiB LPDDR4-4267 + Empty) + Type 127 */
    {
        uint8_t dmi[256];
        memset(dmi, 0, sizeof dmi);
        size_t o = 0;
        /* Type 16 */
        dmi[o + 0] = 16; dmi[o + 1] = 0x17; dmi[o + 6] = 0x03;
        uint32_t max_kb = 32u * 1024u * 1024u;
        memcpy(dmi + o + 7, &max_kb, 4);
        dmi[o + 13] = 2;
        o += 0x17 + 2; /* double-NUL empty string set */
        /* Type 17 #1: 16384 MiB LPDDR4-4267 SODIMM Samsung */
        uint8_t *t17 = dmi + o;
        t17[0] = 17; t17[1] = 0x28; t17[2] = 1;
        uint16_t sz_mb = 16384;
        memcpy(t17 + 0x0C, &sz_mb, 2);
        t17[0x0E] = 0x0B; /* Row of chips */
        t17[0x10] = 1;    /* "ChannelA-DIMM0" */
        t17[0x12] = 0x1E; /* LPDDR4 */
        uint16_t spd = 4267, mv = 1100;
        memcpy(t17 + 0x15, &spd, 2);
        t17[0x17] = 2;    /* "Samsung" */
        t17[0x1A] = 3;    /* "K4U6E3S4AA-MGCL" */
        t17[0x1B] = 2;    /* 2R */
        memcpy(t17 + 0x20, &spd, 2);
        memcpy(t17 + 0x26, &mv, 2);
        o += 0x28;
        const char s1[] = "ChannelA-DIMM0\0Samsung\0K4U6E3S4AA-MGCL\0";
        memcpy(dmi + o, s1, sizeof s1);
        o += sizeof s1;
        /* Type 17 #2: Empty slot */
        dmi[o + 0] = 17; dmi[o + 1] = 0x15; dmi[o + 0x10] = 1;
        o += 0x15;
        const char s2[] = "ChannelB-DIMM0\0";
        memcpy(dmi + o, s2, sizeof s2);
        o += sizeof s2;
        /* Type 127 end */
        dmi[o + 0] = 127; dmi[o + 1] = 4;
        o += 6;
        mkp("sys/firmware/dmi/tables");
        file_bytes("sys/firmware/dmi/tables/DMI", dmi, o);
    }

    /* Block device nvme0n1 with 512-byte binary NVMe SMART health log */
    mkp("sys/block/nvme0n1/device");
    mkp("sys/block/nvme0n1/queue");
    file_text("sys/block/nvme0n1/size", "1000215216\n");
    file_text("sys/block/nvme0n1/device/model", "SAMSUNG MZVL2512HCJQ\n");
    file_text("sys/block/nvme0n1/device/firmware_rev", "GXA7601Q\n");
    file_text("sys/block/nvme0n1/queue/rotational", "0\n");
    {
        uint8_t nlog[512];
        memset(nlog, 0, sizeof nlog);
        uint16_t kelv = 311; /* 38 C */
        memcpy(nlog + 1, &kelv, 2);
        nlog[3] = 100; /* 100% spare */
        nlog[4] = 10;
        nlog[5] = 3;   /* 3% used -> 97% health */
        uint64_t u_rd = 25000000ULL, u_wr = 18000000ULL, pcyc = 412ULL, poh = 1850ULL;
        memcpy(nlog + 32, &u_rd, 8);
        memcpy(nlog + 48, &u_wr, 8);
        memcpy(nlog + 112, &pcyc, 8);
        memcpy(nlog + 128, &poh, 8);
        file_bytes("sys/block/nvme0n1/smart_nvme.bin", nlog, sizeof nlog);
    }

    /* Connected DRM EDID (128-byte Panasonic MEI 2160x1440 @ 60Hz 14.0" 3:2 panel) */
    mkp("hwdata");
    file_text("hwdata/pnp.ids", "MEI\tPanasonic Industry Company\n");
    file_text("hwdata/pci.ids",
              "8086  Intel Corporation\n\t9a49  TigerLake-LP GT2 [Iris Xe Graphics]\n"
              "C 03  Display controller\n\t00  VGA compatible controller\n");
    file_text("hwdata/usb.ids",
              "04f2  Chicony Electronics Co., Ltd\n\tb6d9  Integrated IR Camera\n");
    {
        uint8_t edid[128];
        memset(edid, 0, sizeof edid);
        const uint8_t hdr[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
        memcpy(edid, hdr, 8);
        /* 'M'=13, 'E'=5, 'I'=9 -> (13<<10)|(5<<5)|9 = 0x34A9 BE */
        edid[8] = 0x34; edid[9] = 0xA9;
        edid[10] = 0x96; edid[11] = 0xA0;
        edid[16] = 12; edid[17] = 31; /* week 12, 2021 */
        edid[18] = 1; edid[19] = 4; edid[20] = 0xA5; /* digital, 8-bit, DP */
        edid[21] = 30; edid[22] = 20; /* 30x20 cm = 14.2" */
        /* DTD: 2160x1440 @ 60.00 Hz -> 203.93 MHz = 20393 * 10kHz, htotal=2320 (hblank=160), vtotal=1465 (vblank=25) */
        uint16_t pclk = 20393;
        memcpy(edid + 54, &pclk, 2);
        edid[54 + 2] = 2160 & 0xFF;
        edid[54 + 3] = 160 & 0xFF;
        edid[54 + 4] = (((2160 >> 8) & 0x0F) << 4) | ((160 >> 8) & 0x0F);
        edid[54 + 5] = 1440 & 0xFF;
        edid[54 + 6] = 25 & 0xFF;
        edid[54 + 7] = (((1440 >> 8) & 0x0F) << 4) | ((25 >> 8) & 0x0F);
        /* Descriptor 2: 0xFE panel string */
        edid[72 + 3] = 0xFE;
        memcpy(edid + 72 + 5, "VVX14P048M00\n", 13);
        file_bytes("drm/card9-HEADLESS-1/edid", edid, sizeof edid);
    }

    /* PCI, USB, hwmon, DMI fixtures */
    mkp("sys/bus/pci/devices/0000:00:02.0");
    file_text("sys/bus/pci/devices/0000:00:02.0/vendor", "0x8086\n");
    file_text("sys/bus/pci/devices/0000:00:02.0/device", "0x9a49\n");
    file_text("sys/bus/pci/devices/0000:00:02.0/class", "0x030000\n");
    file_text("sys/bus/pci/devices/0000:00:02.0/current_link_speed", "16.0 GT/s PCIe\n");
    file_text("sys/bus/pci/devices/0000:00:02.0/current_link_width", "4\n");

    mkp("sys/bus/usb/devices/1-4");
    file_text("sys/bus/usb/devices/1-4/idVendor", "04f2\n");
    file_text("sys/bus/usb/devices/1-4/idProduct", "b6d9\n");
    file_text("sys/bus/usb/devices/1-4/speed", "480\n");
    file_text("sys/bus/usb/devices/1-4/bMaxPower", "500mA\n");

    mkp("sys/class/hwmon/hwmon0");
    file_text("sys/class/hwmon/hwmon0/name", "coretemp\n");
    file_text("sys/class/hwmon/hwmon0/temp1_label", "Package id 0\n");
    file_text("sys/class/hwmon/hwmon0/temp1_input", "47500\n");
    file_text("sys/class/hwmon/hwmon0/temp1_crit", "100000\n");
    file_text("sys/class/hwmon/hwmon0/fan1_label", "CPU Fan\n");
    file_text("sys/class/hwmon/hwmon0/fan1_input", "2650\n");

    mkp("sys/class/dmi/id");
    file_text("sys/class/dmi/id/sys_vendor", "Panasonic Corporation\n");
    file_text("sys/class/dmi/id/product_name", "CF-FV1RDAVS\n");
    file_text("sys/class/dmi/id/bios_version", "V1.02L13\n");
    file_text("sys/class/dmi/id/ec_firmware_release", "1.02\n");

    about_os_ver[0] = '\0';
    show_category(CAT_SYSTEM, 1);
    draw();
    assert(canvas_has("Panasonic Corporation CF-FV1RDAVS") && canvas_has("Hardware & system information"));
    assert(canvas_has("LOCachy (fbe2cb1)")); /* the source applied, as locachy-pkg records it */
    clip_buf[0] = '\0';
    hw_collect_summary(1);
    assert(strstr(clip_buf, "CF-FV1RDAVS") && strstr(clip_buf, "i7-1185G7"));

    /* Draw the collected rows using the hardware page renderer. */
    hw_ui = hw_template;
    hw_ui.sidebar_width = 22;
    hw_populate_category(-1);
    hw_populate_category(HWCAT_CPU);
    hw_ui.sidebar_sel = HWCAT_CPU;
    ui_app_draw(&hw_ui);
    assert(hw_ui.timeout_ms == 1000);
    assert(canvas_has("48K") && canvas_has("intel_pstate"));
    /* The CPU level's row is x86-64's; ARM64 has no levels, and a row of its own names the architecture. */
#if defined(__aarch64__)
    assert(canvas_has("Architecture") && canvas_has("aarch64") && !canvas_has("x86-64"));
#else
    assert(canvas_has("x86-64-v4") && !canvas_has("Architecture"));
#endif

    hw_populate_category(HWCAT_MEMORY);
    hw_ui.sidebar_sel = HWCAT_MEMORY;
    ui_app_draw(&hw_ui);
    assert(canvas_has("16 GiB LPDDR4 @ 4267") && canvas_has("Samsung K4U6E3S4AA-MGCL") && canvas_has("Empty"));

    hw_populate_category(HWCAT_STORAGE);
    hw_ui.sidebar_sel = HWCAT_STORAGE;
    ui_app_draw(&hw_ui);
    assert(hw_ui.timeout_ms == 5000);
    assert(canvas_has("SAMSUNG MZVL2512HCJQ") && canvas_has("97% remaining (3% endurance used") &&
           canvas_has("1850 hours"));

    hw_populate_category(HWCAT_GRAPHICS);
    hw_ui.sidebar_sel = HWCAT_GRAPHICS;
    ui_app_draw(&hw_ui);
    assert(canvas_has("Iris Xe Graphics") && canvas_has("MEI (0xA096)") &&
           canvas_has("VVX14P048M00") && canvas_has("30 x 20 cm"));

    hw_populate_category(HWCAT_SENSORS);
    hw_ui.sidebar_sel = HWCAT_SENSORS;
    hw_sensor_spark(1);
    ui_app_draw(&hw_ui);
    assert(canvas_has("Package id 0") && canvas_has("47.5") && canvas_has("2650 RPM"));

    hw_populate_category(HWCAT_PCI);
    hw_ui.sidebar_sel = HWCAT_PCI;
    ui_app_draw(&hw_ui);
    assert(canvas_has("00:02.0") && canvas_has("16.0 GT/s x4"));

    hw_populate_category(HWCAT_USB);
    hw_ui.sidebar_sel = HWCAT_USB;
    ui_app_draw(&hw_ui);
    assert(canvas_has("04f2:b6d9") && canvas_has("Chicony") && canvas_has("Integrated IR Camera"));

    /* Full interactive loop navigation & copy */
    clip_buf[0] = '\0';
    nkeys = keypos = 0;
    memset(key_mods, 0, sizeof key_mods);
    keys[nkeys++] = K_DOWN; /* Processor */
    keys[nkeys++] = K_DOWN; /* Memory & Slots */
    keys[nkeys++] = 3;      /* Ctrl+C: copy Memory & Slots page */
    keys[nkeys++] = 'q';    /* exit */
    hwinfo_page();
    assert(keypos == nkeys && strstr(clip_buf, "Samsung K4U6E3S4AA-MGCL"));

    hw_ui = hw_template;
    hw_ui.sidebar_width = 22;

    /* GPU discovery must not be capped at 96 PCI entries. */
    for (int d = 0; d < 105; d++) {
        char rel[96];
        snprintf(rel, sizeof rel, "sys/bus/pci/devices/0000:01:%02x.0", d);
        mkp(rel);
        snprintf(rel, sizeof rel, "sys/bus/pci/devices/0000:01:%02x.0/class", d);
        file_text(rel, "0x060400\n");
        snprintf(rel, sizeof rel, "sys/bus/pci/devices/0000:01:%02x.0/vendor", d);
        file_text(rel, "0x8086\n");
        snprintf(rel, sizeof rel, "sys/bus/pci/devices/0000:01:%02x.0/device", d);
        file_text(rel, "0x0001\n");
    }
    mkp("sys/bus/pci/devices/0000:ff:00.0");
    file_text("sys/bus/pci/devices/0000:ff:00.0/class", "0x030200\n");
    file_text("sys/bus/pci/devices/0000:ff:00.0/vendor", "0x8086\n");
    file_text("sys/bus/pci/devices/0000:ff:00.0/device", "0x9a49\n");
    hw_populate_category(-1);
    hw_populate_category(HWCAT_GRAPHICS);
    hw_ui.sidebar_sel = HWCAT_GRAPHICS;
    ui_app_draw(&hw_ui);
    assert(canvas_has("0000:00:02.0") && canvas_has("0000:ff:00.0"));

    power_now_override = 0;
    test_cols = 100;
    test_rows = 35;
    settings_focus = SETTINGS_CATEGORY;
    settings_page = page_before;
    puts("PASS Hardware Information browser: CPU ISA/caches, SMBIOS Type 16/17 DIMMs, NVMe SMART, EDID panel, "
         "hwmon live sensors, PCIe link speed and USB hwdata");
}

static void test_adaptive_charging(void)
{
    const char *end_path = "sys/class/power_supply/BAT0/charge_control_end_threshold";
    char line[256];
    int hup_before = hups, page_before = settings_page;
    settings_page = 1;
    on_rc("battery_charge_adaptive", "0", NULL);
    on_rc("battery_charge_start", "80", NULL);
    on_rc("battery_charge_end", "85", NULL);
    show_category(CAT_POWER, 1);
    power_refresh_devices();
    selected = SR_BAT_ADAPTIVE;
    rc_log[0] = '\0';
    int jobs_before = jobs_double_count;
    jobs_double_last[0] = '\0';
    jobs_double_ended = 0;
    assert(setting_dispatch(K_RIGHT) && !rc_log[0] && hups == hup_before && jobs_double_count == jobs_before);
    assert(setting_dispatch('\n') && settings_focus == SETTINGS_EDIT && setting_dispatch(K_RIGHT));
    assert(rc_bat_adaptive && !strcmp(rc_log, "battery_charge_adaptive=1;") && hups == hup_before + 1);
    assert(bat_model_job != 0 && jobs_double_count == jobs_before + 1 &&
           !strcmp(jobs_double_last, "battery-model-fetch") &&
           strstr(notice, "downloading model in background"));
    setting_render(SR_BAT_ADAPTIVE, line, sizeof line);
    assert(strstr(line, "Downloading model..."));
    assert(setting_dispatch('\n') && settings_focus != SETTINGS_EDIT);
    jobs_double_ended = 1;
    poll_settings_jobs(&bat_model_job);
    assert(!bat_model_job && strstr(notice, "downloaded and verified"));
    assert(rc_bat_start == 80 && rc_bat_end == 85);
    read_fixture(end_path, line, sizeof line);
    assert(atoi(line) == 85);

    char history_dir[1400];
    snprintf(history_dir, sizeof history_dir, "%s/battery", root);
    assert(setenv("LOCACHY_BATTERY_HISTORY_DIR", history_dir, 1) == 0);
    const struct base_watch_spec spec = { bat_history_dir(), IN_MOVED_TO | IN_DELETE };
    int watch = base_inotify_open(&spec, 1, NULL);
    assert(watch >= 0);
    file_text(end_path, "60\n");
    file_text("battery/charge-status.tmp", "1 0 1\nBAT0 LGC_45N1111_4102 manual 60 60 0\n");
    assert(fixture_rename("/var/lib/locachy/battery/charge-status.tmp", "/var/lib/locachy/battery/charge-status") == 0);
    assert(base_inotify_name_changed(watch, "charge-status") && !base_inotify_name_changed(watch, "charge-status"));
    close(watch);
    assert(unsetenv("LOCACHY_BATTERY_HISTORY_DIR") == 0);
    power_refresh_devices();
    draw();
    assert(canvas_has("Adaptive Charging") && canvas_has("Manual charging (limit 60%)"));
    setting_render(fixture_row(SR_BAT_THRESH, 1), line, sizeof line);
    assert(strstr(line, "85% saved for manual charging"));
    rc_log[0] = '\0';
    selected = fixture_row(SR_BAT_THRESH, 1);
    assert(setting_readonly(selected));
    fixture_commit(+1);
    read_fixture(end_path, line, sizeof line);
    assert(atoi(line) == 60 && !rc_log[0] && rc_bat_end == 85);

    /* The service's release time is when the limit is lifted, not a full-charge ETA. */
    const char *forecast = "Expected to resume charging to full at";
    const char *hold = "1 0 1\nBAT0 LGC_45N1111_4102 hold 80 80 1800003600\n";
    assert(setenv("LOCACHY_NOW_TS", "1800000000", 1) == 0);
    file_text(end_path, "80\n");
    file_text("battery/charge-status", hold);
    power_refresh_devices();
    draw();
    time_t release = 1800003600;
    char when[24];
    assert(strftime(when, sizeof when, "%m-%d %H:%M", localtime(&release)) > 0);
    snprintf(line, sizeof line, "%s %s", forecast, when);
    assert(canvas_has("Holding charge (limit 80%)") && canvas_has(line));

    /* An expired prediction disappears after the status is refreshed. */
    assert(setenv("LOCACHY_NOW_TS", "1800003600", 1) == 0);
    power_refresh_devices();
    draw();
    assert(canvas_has("Holding charge") && !canvas_has(forecast));
    assert(setenv("LOCACHY_NOW_TS", "1800000000", 1) == 0);
    const char *invalid[] = {
        "1 0 1\nBAT0 LGC_45N1111_4102 hold 80 80 0\n",
        "1 0 1\nBAT0 LGC_45N1111_4102 hold 80 80 9223372036854775807\n",
        "1 0 1\nBAT0 LGC_45N1111_4102 top-up 100 100 1799999999\n",
        "1 0 1\nBAT0 LGC_45N1111_4102 error 80 80 1800003600\n",
        "1 0 1\nBAT0 LGC_45N1111_9999 hold 80 80 1800003600\n",
    };
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; i++) {
        file_text("battery/charge-status", invalid[i]);
        power_refresh_devices();
        draw();
        assert(!canvas_has(forecast));
    }
    file_text("battery/charge-status", hold);
    file_text("sys/class/power_supply/AC/online", "0\n");
    power_refresh_devices();
    draw();
    assert(!canvas_has(forecast));
    file_text("sys/class/power_supply/AC/online", "1\n");

    /* Daemon model-gate and standby states render their expected labels. */
    file_text("battery/charge-status", "1 0 1\nBAT0 LGC_45N1111_4102 model-missing 85 85 0\n");
    power_refresh_devices();
    draw();
    assert(canvas_has("Model not downloaded") &&
           canvas_has("Press r on Adaptive Charging to download the model."));
    file_text("battery/charge-status", "1 0 1\nBAT0 LGC_45N1111_4102 model-invalid 85 85 0\n");
    power_refresh_devices();
    draw();
    assert(canvas_has("Model verification failed") &&
           canvas_has("Press r on Adaptive Charging to download the model."));
    file_text("battery/charge-status", "1 0 1\nBAT0 LGC_45N1111_4102 inactive 85 85 0\n");
    power_refresh_devices();
    draw();
    assert(canvas_has("Adaptive standby") && !canvas_has("Press r on Adaptive Charging"));
    file_text("battery/charge-status", hold);
    power_refresh_devices();

    selected = SR_BAT_ADAPTIVE;
    jobs_before = jobs_double_count;
    jobs_double_last[0] = '\0';
    fixture_commit(-1);
    assert(!rc_bat_adaptive && !strcmp(rc_log, "battery_charge_adaptive=0;") && hups == hup_before + 2);
    assert(jobs_double_count == jobs_before && !jobs_double_last[0] && !bat_model_job);
    draw();
    assert(!canvas_has(forecast));
    assert(unsetenv("LOCACHY_NOW_TS") == 0);
    puts("PASS Adaptive Charging forecast: local release time, stale and invalid forecasts hidden");
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "< off >") && strstr(line, "Waiting for battery service"));
    assert(setting_readonly(fixture_row(SR_BAT_THRESH, 1)));

    file_text(end_path, "85\n");
    file_text("battery/charge-status", "0 0 1\nBAT0 LGC_45N1111_4102 manual 85 85 0\n");
    power_refresh_devices();
    assert(!setting_readonly(fixture_row(SR_BAT_THRESH, 1)));
    selected = SR_BAT_FULL;
    rc_log[0] = '\0';
    assert(setting_dispatch(K_RIGHT) && !rc_log[0]);
    assert(setenv("LOCACHY_NOW_TS", "1800000000", 1) == 0);
    assert(setting_dispatch('\n'));
    assert(!strcmp(rc_log, "battery_charge_full_until=1800086400;") && hups == hup_before + 3);
    read_fixture(end_path, line, sizeof line);
    assert(atoi(line) == 85 && rc_bat_start == 80 && rc_bat_end == 85);
    file_text("battery/charge-status", "0 1800086400 1\nBAT0 LGC_45N1111_4102 full 100 100 0\n");
    power_refresh_devices();
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "Full charge override active") && setting_readonly(fixture_row(SR_BAT_THRESH, 1)));
    assert(unsetenv("LOCACHY_NOW_TS") == 0);

    file_text("sys/class/power_supply/AC/online", "0\n");
    rc_log[0] = '\0';
    charge_to_full_now();
    assert(strstr(notice, "Plug in AC power first") && !rc_log[0] && hups == hup_before + 3);
    assert(fixture_unlink("/sys/class/power_supply/BAT0/charge_control_end_threshold") == 0);
    power_refresh_devices();
    setting_render(SR_BAT_ADAPTIVE, line, sizeof line);
    assert(strstr(line, "unsupported"));
    setting_render(SR_BAT_FULL, line, sizeof line);
    assert(strstr(line, "unsupported"));
    charge_to_full_now();
    assert(strstr(notice, "unsupported") && !rc_log[0] && hups == hup_before + 3);
    /* Hardware without charge_control_end_threshold but with charge_behaviour
     * supports both adaptive charging and manual limits with an honest note. */
    assert(fixture_unlink("/var/lib/locachy/battery/charge-status") == 0);
    file_text("sys/class/power_supply/AC/online", "1\n");
    assert(fixture_unlink("/sys/class/power_supply/BAT0/charge_control_start_threshold") == 0);
    file_text("sys/class/power_supply/BAT0/charge_behaviour", "[auto] inhibit-charge\n");
    rc_bat_full_until = 0;
    on_rc("battery_charge_start", "75", NULL);
    on_rc("battery_charge_end", "80", NULL);
    power_refresh_devices();
    assert(power_charge_supported && power_thresh_count() == 2);
    setting_render(SR_BAT_ADAPTIVE, line, sizeof line);
    assert(!strstr(line, "unsupported"));
    setting_render(fixture_row(SR_BAT_THRESH, 0), line, sizeof line);
    assert(strstr(line, "Charge start threshold") && strstr(line, "< 75% >"));
    setting_render(fixture_row(SR_BAT_THRESH, 1), line, sizeof line);
    assert(strstr(line, "Charge stop threshold") && strstr(line, "< 80% >"));
    draw();
    assert(canvas_has("Software limit: applies while running; charging resumes in sleep or off."));
    rc_log[0] = '\0';
    selected = fixture_row(SR_BAT_THRESH, 1);
    fixture_commit(+1);
    assert(rc_bat_end == 85 && strstr(rc_log, "battery_charge_end=85;"));
    /* Restore hardware threshold fixture for subsequent model-fetch assertions. */
    assert(fixture_unlink("/sys/class/power_supply/BAT0/charge_behaviour") == 0);
    file_text("sys/class/power_supply/BAT0/charge_control_start_threshold", "80\n");
    file_text(end_path, "85\n");
    on_rc("battery_charge_start", "80", NULL);
    on_rc("battery_charge_end", "85", NULL);
    rc_bat_full_until = 0;
    power_refresh_devices();

    /* Manual retry while off refuses to download; queue failure on opt-in keeps
     * adaptive enabled without rolling back. */
    selected = SR_BAT_ADAPTIVE;
    jobs_before = jobs_double_count;
    jobs_double_last[0] = '\0';
    power_model_job(0, 'r');
    assert(jobs_double_count == jobs_before && !jobs_double_last[0] && !bat_model_job &&
           strstr(notice, "Turn Adaptive Charging on first"));

    rc_log[0] = '\0';
    fail_jobs_submit = 1;
    fixture_commit(+1);
    fail_jobs_submit = 0;
    assert(rc_bat_adaptive && !strcmp(rc_log, "battery_charge_adaptive=1;") &&
           !bat_model_job && strstr(notice, "model download unavailable"));
    rc_log[0] = '\0';
    jobs_before = jobs_double_count;
    jobs_double_last[0] = '\0';
    fixture_commit(-1);
    assert(!rc_bat_adaptive && !strcmp(rc_log, "battery_charge_adaptive=0;") &&
           jobs_double_count == jobs_before && !jobs_double_last[0]);

    /* Correct file sizes alone do not establish verification. With no helper
     * status available the user sees unknown and enabling queues a fetch. */
    mkp("battery/model");
    file_sized("battery/model/" BAT_MODEL_TFLITE_NAME, BAT_MODEL_TFLITE_SIZE);
    file_sized("battery/model/" BAT_MODEL_PREPROC_NAME, BAT_MODEL_PREPROC_SIZE);
    assert(power_model_status() == MODEL_UNKNOWN);
    rc_log[0] = '\0';
    jobs_before = jobs_double_count;
    jobs_double_last[0] = '\0';
    jobs_double_ended = 0;
    fixture_commit(+1);
    assert(rc_bat_adaptive && !strcmp(rc_log, "battery_charge_adaptive=1;") &&
           jobs_double_count == jobs_before + 1 && !strcmp(jobs_double_last, "battery-model-fetch") &&
           bat_model_job != 0 && strstr(notice, "model status unknown") && strstr(notice, "downloading model") &&
           !strstr(notice, "verified"));
    jobs_double_ended = 1;
    poll_settings_jobs(&bat_model_job);
    assert(!bat_model_job);

    /* Retry fetch: an unverified model, healthy or reported invalid, is fetched again. */
    file_text("battery/charge-status", "1 0 1\nBAT0 LGC_45N1111_4102 inactive 85 85 0\n");
    jobs_before = jobs_double_count;
    jobs_double_last[0] = '\0';
    jobs_double_ended = 0;
    power_model_job(0, 'r');
    assert(bat_model_job != 0 && jobs_double_count == jobs_before + 1 &&
           !strcmp(jobs_double_last, "battery-model-fetch"));
    jobs_double_ended = 1;
    poll_settings_jobs(&bat_model_job);
    assert(!bat_model_job);
    file_text("battery/charge-status", "1 0 1\nBAT0 LGC_45N1111_4102 model-invalid 85 85 0\n");
    jobs_before = jobs_double_count;
    jobs_double_ended = 0;
    power_model_job(0, 'r');
    assert(bat_model_job != 0 && jobs_double_count == jobs_before + 1 &&
           !strcmp(jobs_double_last, "battery-model-fetch"));
    jobs_double_ended = 1;
    poll_settings_jobs(&bat_model_job);
    assert(!bat_model_job);

    /* The helper rejects actual symlinks in test-battery-model.py; Settings
     * consumes that result instead of making a second verification decision. */
    fake_model_status = "{\"state\":\"invalid\",\"artifacts\":{\"model\":{\"state\":\"invalid\",\"reason\":\"symlink\"}}}";
    assert(power_model_status() == MODEL_RESIDUAL);

    /* A verified model is not fetched again unless the service disagrees. */
    file_text("battery/charge-status", "1 0 1\nBAT0 LGC_45N1111_4102 inactive 85 85 0\n");
    fake_model_status = "{\"state\":\"ready\"}";
    jobs_before = jobs_double_count;
    power_model_job(0, 'r');
    assert(!bat_model_job && jobs_double_count == jobs_before && strstr(notice, "already installed"));

    /* An invalid installation can still be removed. */
    fake_model_status = "{\"state\":\"incomplete\"}";
    ui_repeat_clear(&settings_repeat);
    jobs_before = jobs_double_count;
    jobs_double_last[0] = '\0';
    power_model_job(0, K_DEL);
    assert(settings_repeat.action == REP_BAT_MODEL_REMOVE && !bat_model_job && jobs_double_count == jobs_before &&
           strstr(notice, "Delete again"));
    jobs_double_ended = 0;
    power_model_job(0, K_DEL);
    assert(!settings_repeat.action && bat_model_job != 0 && jobs_double_count == jobs_before + 1 &&
           !strcmp(jobs_double_last, "battery-model-remove") &&
           strstr(notice, "Removing adaptive charging model"));
    setting_render(SR_BAT_ADAPTIVE, line, sizeof line);
    assert(strstr(line, "Removing model..."));
    jobs_double_ended = 1;
    poll_settings_jobs(&bat_model_job);
    assert(!bat_model_job && strstr(notice, "Adaptive charging model removed."));

    /* adopt_jobs tracks active battery-model-fetch and battery-model-remove jobs. */
    jobs_double_mine[0] = (struct jobs_row){ .id = 7401, .kind = "battery-model-fetch", .state = "running", .position = 0 };
    jobs_double_nmine = 1;
    adopt_jobs();
    assert(bat_model_job == 7401 && !strcmp(bat_model_what, "fetch"));
    bat_model_job = 0;
    bat_model_what[0] = '\0';
    jobs_double_mine[0] = (struct jobs_row){ .id = 7402, .kind = "battery-model-remove", .state = "queued", .position = 1 };
    adopt_jobs();
    assert(bat_model_job == 7402 && !strcmp(bat_model_what, "remove"));
    bat_model_job = 0;
    bat_model_what[0] = '\0';
    jobs_double_nmine = 0;

    /* Missing artifacts can leave metadata behind; it remains removable. */
    fake_model_status = "{\"state\":\"missing\"}";
    char model_dir[1400], metadata[1400];
    snprintf(model_dir, sizeof model_dir, "%s/battery/model", root);
    snprintf(metadata, sizeof metadata, "%s/battery/model/manifest.installed.json", root);
    assert(fixture_unlink("/var/lib/locachy/battery/model/" BAT_MODEL_TFLITE_NAME) == 0);
    assert(fixture_unlink("/var/lib/locachy/battery/model/" BAT_MODEL_PREPROC_NAME) == 0);
    file_text("battery/model/manifest.installed.json", "{}\n");
    power_model_job(0, K_DEL);
    assert(settings_repeat.action == REP_BAT_MODEL_REMOVE && strstr(notice, "Delete again"));
    ui_repeat_clear(&settings_repeat);
    assert(unlink(metadata) == 0 && rmdir(model_dir) == 0);

    /* Remove when absent submits nothing; clean up fixture state. */
    jobs_before = jobs_double_count;
    jobs_double_last[0] = '\0';
    power_model_job(0, K_DEL);
    assert(!bat_model_job && jobs_double_count == jobs_before && !jobs_double_last[0] &&
           strstr(notice, "not installed"));
    fake_model_status = NULL;
    power_model_job(0, K_DEL);
    assert(!bat_model_job && jobs_double_count == jobs_before && strstr(notice, "Model status unknown"));
    ui_repeat_clear(&settings_repeat);
    assert(fixture_unlink("/var/lib/locachy/battery/charge-status") == 0);
    rc_bat_adaptive = 0;
    rc_bat_full_until = 0;
    power_refresh_devices();
    settings_page = page_before;
    puts("PASS Adaptive Charging: configured and applied states, model states and fetch/remove jobs, manual limits preserved, full charge request and unsupported hardware");
}

static void test_system_keymap(void)
{
    int page_before = settings_page;
    settings_page = 1;
    char table[1024], environment[1024], console[1024];
    const char *original_table = "console jp106\nlayout jp\nmodel jp106\nvariant -\noptions -\n";
    const char *original_env = "XCURSOR_SIZE=24\nXKB_DEFAULT_LAYOUT=jp\nXKB_DEFAULT_OPTIONS=ctrl:nocaps\nCUSTOM=kept\n";
    const char *original_console = "KEYMAP=jp106\nFONT=ter-u16b\n";
    file_text("keymap.table", original_table);
    file_text("labwc-environment", original_env);
    file_text("vconsole.conf", original_console);
    apply_keymap(&fake_keyboards[1], NULL);
    int before = keys_reloads, hup_before = hups, bar_before = bar_hups, labwc_before = labwc_hups;
    selected = SR_SYSTEM_KEYMAP;
    settings_focus = SETTINGS_ROW;
    draw();
    assert(canvas_has("System keyboard layout") && setting_opens(setting_row_at(SR_SYSTEM_KEYMAP)));
    assert(fake_keyboards[0].own && !fake_keyboards[1].own);

    fail_keymap = 1;
    apply_keymap(NULL, "us");
    fail_keymap = 0;
    assert(strstr(notice, "nothing changed") && keys_reloads == before);
    fail_rc = 1;
    apply_keymap(NULL, "us");
    fail_rc = 0;
    assert(strstr(notice, "nothing applied") && keys_reloads == before && hups == hup_before);
    for (int i = 0; i < 3; i++) {
        static const char *const paths[] = { SYSTEM_KEYMAP_TABLE, LABWC_ENV, "/etc/vconsole.conf" };
        fail_rename_target = paths[i];
        apply_keymap(NULL, "us");
        assert(keys_reloads == before && hups == hup_before && !strcmp(system_keymap, "jp106"));
        read_fixture("keymap.table", table, sizeof table);
        read_fixture("labwc-environment", environment, sizeof environment);
        read_fixture("vconsole.conf", console, sizeof console);
        assert(!strcmp(table, original_table) && !strcmp(environment, original_env) && !strcmp(console, original_console));
    }
    apply_keymap(NULL, "us");
    assert(!strcmp(system_keymap, "us") && keys_reloads == before + 1);
    assert(hups == hup_before + 1 && bar_hups == bar_before + 1 && labwc_hups == labwc_before + 1);
    assert(strstr(rc_log, "keymap=us;") && strstr(notice, "Explicit keyboard layouts stay unchanged"));
    assert(fake_keyboards[0].own && !strcmp(fake_keyboards[0].keymap, "jp106"));
    assert(!fake_keyboards[1].own && !strcmp(fake_keyboards[1].keymap, "us"));
    read_fixture("labwc-environment", environment, sizeof environment);
    read_fixture("vconsole.conf", console, sizeof console);
    assert(strstr(environment, "XKB_DEFAULT_LAYOUT=us\n") && strstr(environment, "XKB_DEFAULT_MODEL=pc105\n"));
    assert(strstr(environment, "XKB_DEFAULT_OPTIONS=ctrl:nocaps\n") && strstr(environment, "XCURSOR_SIZE=24\n") &&
           strstr(environment, "CUSTOM=kept\n") && !strstr(environment, "XKB_DEFAULT_LAYOUT=jp"));
    assert(!strcmp(console, "FONT=ter-u16b\nKEYMAP=us\n"));
    file_text("labwc-environment", "XCURSOR_SIZE=24\n");
    file_text("keymap.table.new", "layout de\nmodel pc105\nvariant nodeadkeys\noptions compose:ralt\n");
    assert(keymap_environment(SYSTEM_KEYMAP_TABLE ".new", LABWC_ENV ".new") == 0);
    read_fixture("labwc-environment.new", environment, sizeof environment);
    assert(strstr(environment, "XKB_DEFAULT_LAYOUT=de\n") && strstr(environment, "XKB_DEFAULT_VARIANT=nodeadkeys\n") &&
           strstr(environment, "XKB_DEFAULT_OPTIONS=compose:ralt\n") && strstr(environment, "XCURSOR_SIZE=24\n"));
    /* An empty options line, or one with only keytable's caps:capslock, is the
     * table's: a jp table's caps:capslock replaces it, a us table's none that. */
    file_text("labwc-environment", "XKB_DEFAULT_OPTIONS=\nXCURSOR_SIZE=24\n");
    file_text("keymap.table.new", "layout jp\nmodel jp106\nvariant -\noptions caps:capslock\n");
    assert(keymap_environment(SYSTEM_KEYMAP_TABLE ".new", LABWC_ENV ".new") == 0);
    read_fixture("labwc-environment.new", environment, sizeof environment);
    assert(strstr(environment, "XKB_DEFAULT_OPTIONS=caps:capslock\n") && strstr(environment, "XKB_DEFAULT_LAYOUT=jp\n") &&
           strstr(environment, "XCURSOR_SIZE=24\n") && !strstr(environment, "XKB_DEFAULT_OPTIONS=\n"));
    file_text("labwc-environment", environment);
    file_text("keymap.table.new", "layout us\nmodel pc105\nvariant -\noptions -\n");
    assert(keymap_environment(SYSTEM_KEYMAP_TABLE ".new", LABWC_ENV ".new") == 0);
    read_fixture("labwc-environment.new", environment, sizeof environment);
    assert(strstr(environment, "XKB_DEFAULT_OPTIONS=\n") && !strstr(environment, "caps:capslock"));

    /* The same picker handles the system default, including Enter and cancel. */
    nkeys = keypos = 0;
    press('\n', 0, NULL);
    pick_keymap(-1, '\n');
    assert(keypos == nkeys && keys_reloads == before + 2 && !strcmp(system_keymap, "us"));
    nkeys = keypos = 0;
    press(27, 0, NULL);
    pick_keymap(-1, '\n');
    assert(keypos == nkeys && keys_reloads == before + 2 && !strcmp(system_keymap, "us"));
    char path[1400];
    for (int i = 0; i < 3; i++) {
        const char *files[] = { "keymap.table", "labwc-environment", "vconsole.conf" };
        snprintf(path, sizeof path, "%s/%s", root, files[i]);
        unlink(path);
    }
    snprintf(system_keymap, sizeof system_keymap, "jp106");
    settings_focus = SETTINGS_CATEGORY;
    settings_page = page_before;
    puts("PASS system keyboard layout: US default with explicit JIS, inherited USB, staged file/config failures "
         "leave input unchanged; labwc environment preserves user options and reloads");
}

/* A prompt's answer: what it shows taken away (Ctrl+U), text typed, Enter. */
static void type_answer(const char *text)
{
    nkeys = keypos = 0;
    press(21, 0, NULL);
    for (const char *s = text; *s; s++) press(*s, 0, NULL);
    press('\n', 0, NULL);
}

/* A board's own kernel: listed with its source, said to have no headers; its signing key is a person's
 * decision, asked in the terminal, after which the same choice goes on. Its repository has a row where the
 * firmware gives a DeviceTree. */
static void test_board_kernel(void)
{
    static const char key[] = "2FDB7D2828407F888583F6CE11A67EBD04589257D7F091303FB301B33CFB034F";
    char line[512], log[1400];
    fake_kernel_list = "linux-board\tboard\t0\n" DEFAULT_BOOT_KERNEL "\tcore\t1\nodd;name\tx\t1\nlinux-lts\textra\t1\n";
    load_kernel_choices();
    assert(nkernel_choices == 3 && !strcmp(kernel_choices[0].name, DEFAULT_BOOT_KERNEL) && !strcmp(kernel_choices[0].source, "core"));
    pkg_job = repos_job = 0;
    selected = SR_BOOT_KERNEL;
    settings_focus_to(SETTINGS_ROW, 0);
    assert(setting_dispatch('\n') && setting_dispatch(K_RIGHT) && strstr(notice, "no headers package"));
    setting_render(SR_BOOT_KERNEL, line, sizeof line);
    assert(strstr(line, "< linux-board (board) >") && strstr(line, "Enter: apply"));
    assert(setting_dispatch('\n') && pkg_job && !strcmp(jobs_double_last, "kernel-select linux-board"));

    /* The job stopped for the key: the choice stays, and says what its Enter does. */
    struct jobs_row stopped = { .id = pkg_job, .status = 3 };
    snprintf(stopped.state, sizeof stopped.state, "keys");
    snprintf(log, sizeof log, "%s/kernel.log", root);
    snprintf(line, sizeof line, "Source key to trust: linux-board %s\nTrust them: locachy-build --trust-key %s\n", key, key);
    file_text("kernel.log", line);
    pkg_job = 0;
    pkg_done(&stopped, log, -1);
    assert(strstr(notice, "not trusted yet") && kernel_choice == 1 && !strcmp(kernel_key, key));
    setting_render(SR_BOOT_KERNEL, line, sizeof line);
    assert(strstr(line, "< linux-board (board) >") && strstr(line, "Enter: its signing key"));
    jobs_double_last[0] = '\0';
    term_status = 1; /* the answer is no */
    assert(setting_dispatch('\n') && setting_dispatch('\n') && !pkg_job && !jobs_double_last[0]);
    assert(strstr(notice, "the kernel stays as it is"));
    snprintf(line, sizeof line, "--trust-key %s", key);
    assert(!strcmp(key_term_args, line));
    term_status = 0; /* yes */
    assert(setting_dispatch('\n') && setting_dispatch('\n') && !kernel_key[0]);
    assert(pkg_job && !strcmp(jobs_double_last, "kernel-select linux-board"));
    pkg_job = 0;
    puts("PASS board kernel: its source and missing headers shown, the key asked for in term, then the same choice again");

    /* Chosen: no headers to switch on. */
    base_copy_z(boot_kernel, sizeof boot_kernel, "linux-board");
    load_kernel_choices();
    setting_render(SR_BOOT_HEADERS, line, sizeof line);
    assert(strstr(line, "none for this kernel"));
    jobs_double_last[0] = '\0';
    selected = SR_BOOT_HEADERS;
    fixture_commit(+1);
    assert(!pkg_job && !jobs_double_last[0] && strstr(notice, "no headers package"));

    /* Another profile's kernel is installed before its image is made: one job, which does both. */
    static const char *const none[] = { NULL }, *const theirs[] = { "boot_kernel", "linux-lts", "boot_devicetree", "b-*.dtb", NULL };
    const char *const *policy_before = rc_policy;
    find_machines();
    base_copy_z(boot_kernel, sizeof boot_kernel, DEFAULT_BOOT_KERNEL);
    for (int same = 0; same < 2; same++) {
        rc_policy = same ? theirs : none;
        machine_policy = theirs;
        pkg_job = gpu_power_job = boot_job = 0;
        jobs_double_last[0] = '\0';
        int jobs_count = jobs_double_count;
        choose_machine(0);
        assert(!strcmp(boot_kernel, "linux-lts") && !boot_job && jobs_double_count == jobs_count + !same);
        assert(!strcmp(jobs_double_last, same ? "" : "kernel-select linux-lts"));
        assert(!!strstr(notice, "Installing its kernel") == !same);
    }
    /* A package job still runs: the profile waits, its packages could not be queued. */
    rc_log[0] = '\0';
    pkg_job = 7001;
    jobs_double_ended = 0;
    choose_machine(0);
    assert(!rc_log[0] && strstr(notice, "a package job is still running"));
    jobs_double_ended = 1;
    pkg_job = 0;
    machine_policy = NULL;
    rc_policy = policy_before;
    base_copy_z(boot_kernel, sizeof boot_kernel, DEFAULT_BOOT_KERNEL);
    active_machine[0] = rc_log[0] = '\0';
    puts("PASS machine switch: another profile's kernel is one kernel-select job, the same kernel none");

    assert(setting_category(SR_KERNEL_REPO) == CAT_SOFTWARE);
    on_rc("board_kernel_repo", "https://mirror.example.org/main", NULL);
    for (fake_devicetree = 1; fake_devicetree >= 0; fake_devicetree--) {
        assert(setting_row_shown(setting_row_at(SR_KERNEL_REPO)) == fake_devicetree);
        selected = fake_devicetree ? SR_KERNEL_REPO : SR_KEYRING;
        entries_dirty = 1;
        draw();
        assert(canvas_has("Board kernel from") == fake_devicetree);
        assert(canvas_has("https://mirror.example.org/main") == fake_devicetree);
    }
    fake_devicetree = 0;
    assert(valid_kernel_repo("https://mirror.example.org/main") && !valid_kernel_repo("http://mirror.example.org/main") &&
           !valid_kernel_repo("off") && !valid_kernel_repo("git@example.org:x") && !valid_kernel_repo("https://x\"y"));
    board_kernel_repo[0] = '\0';
    fake_kernel_list = NULL;
    nkernel_choices = kernel_choice = 0;
    selected = SR_BOOT_KERNEL;
    puts("PASS board kernel's repository: a Software Sources row on a machine with a DeviceTree only, https only");
}

/* The app presets' rows under Software Update: their repository and branch,
 * edited as the source's (rc.conf apps_repo, apps_branch), and the catalog
 * installed, as its CATALOG says (none without one). */
static void test_apps_rows(void)
{
    char line[512], path[1400];
    snprintf(path, sizeof path, "%s/apps-CATALOG", root);
    unlink(path);
    apps_repo[0] = apps_branch[0] = update_repo[0] = update_branch[0] = '\0';
    assert(setting_opens(setting_row_at(SR_APPS_SOURCE)) && setting_opens(setting_row_at(SR_APPS_BRANCH)) && !setting_opens(setting_row_at(SR_APPS_CATALOG)));
    setting_render(SR_APPS_SOURCE, line, sizeof line);
    assert(strstr(line, "App presets from") && strstr(line, " https://github.com/niuyuanzhao/locachy-apps.git   (Enter: change)"));
    setting_render(SR_APPS_BRANCH, line, sizeof line);
    assert(!strncmp(line, "  App presets branch", 20) && strstr(line, " main   (Enter: change)"));
    setting_render(SR_APPS_CATALOG, line, sizeof line);
    assert(!strncmp(line, "  App presets installed", 23) && !strcmp(line + strlen(line) - 5, " none"));
    file_text("apps-CATALOG", "format=\"1\"\norigin=\"bootstrap\"\nrepo=\"\"\nbranch=\"\"\ncommit=\"\"\n"
                              "installed=\"2026-10-30 10:00\"\nsystem_commit=\"0123456789abcdef0123456789abcdef01234567\"\n");
    setting_render(SR_APPS_CATALOG, line, sizeof line);
    assert(strstr(line, " from the system, not yet from the apps repository") && !strstr(line, "0123456"));
    file_text("apps-CATALOG", "format=\"1\"\norigin=\"medium\"\nrepo=\"https://example.org/apps.git\"\nbranch=\"main\"\n"
                              "commit=\"fedcba9876543210fedcba9876543210fedcba98\"\ninstalled=\"2026-10-30 10:00\"\n");
    setting_render(SR_APPS_CATALOG, line, sizeof line);
    assert(strstr(line, " fedcba9 from the installation medium") && !strstr(line, "fedcba98"));
    file_text("apps-CATALOG", "format=\"1\"\norigin=\"repository\"\nrepo=\"https://example.org/apps.git\"\nbranch=\"main\"\n"
                              "commit=\"89abcdef0123456789abcdef0123456789abcdef\"\ninstalled=\"2026-10-30 10:00\"\n");
    selected = SR_APPS_CATALOG; /* scrolled down to it: the source's rows above */
    draw();
    assert(category == CAT_SOFTWARE && canvas_has("Update repository") && canvas_has("App presets from") &&
           canvas_has("App presets branch") && canvas_has("App presets installed") &&
           canvas_has("89abcde from the apps repository"));
    assert(item_row(SR_APPS_SOURCE) == item_row(SR_UPD_BRANCH) + 1 && item_row(SR_APPS_CATALOG) > 0);
    /* Off: its branch says so; the source's rows are not the app presets'. */
    on_rc("apps_repo", "off", NULL);
    on_rc("apps_branch", "next", NULL);
    setting_render(SR_APPS_SOURCE, line, sizeof line);
    assert(strstr(line, " off   (Enter: change)"));
    setting_render(SR_APPS_BRANCH, line, sizeof line);
    assert(strstr(line, " next   (updates off)"));
    setting_render(SR_UPD_BRANCH, line, sizeof line);
    assert(strstr(line, " main   (Enter: change)"));
    events[0] = rc_log[0] = '\0';
    selected = SR_APPS_SOURCE;
    fixture_commit(+1);
    assert(!rc_log[0] && strstr(notice, "Enter: the git repository the app presets come from (or off)."));
    selected = SR_APPS_CATALOG;
    fixture_commit(-1);
    assert(!rc_log[0] && strstr(notice, "The app presets installed: c in packages checks for newer ones."));
    /* Typed: a git URL, off, or nothing written; a branch name as the source's. */
    apps_repo[0] = apps_branch[0] = '\0';
    settings_focus = SETTINGS_ROW;
    selected = SR_APPS_SOURCE;
    type_answer("https://example.org/me/apps.git");
    setting_dispatch('\n');
    assert(!strcmp(rc_log, "apps_repo=https://example.org/me/apps.git;") && !strcmp(apps_repo, "https://example.org/me/apps.git"));
    assert(!strcmp(notice, "App presets from https://example.org/me/apps.git: c in packages checks it."));
    events[0] = rc_log[0] = '\0';
    type_answer("file:///x");
    setting_dispatch('\n');
    assert(!rc_log[0] && !strcmp(apps_repo, "https://example.org/me/apps.git") && strstr(notice, "Not an https://"));
    nkeys = keypos = 0;
    press(27, 0, NULL);
    setting_dispatch('\n');
    assert(!rc_log[0] && !strcmp(notice, "App presets repository unchanged."));
    type_answer("off");
    setting_dispatch('\n');
    assert(!strcmp(rc_log, "apps_repo=off;") && !strcmp(apps_repo, "off") && !strcmp(notice, "App preset updates off."));
    events[0] = rc_log[0] = '\0';
    selected = SR_APPS_BRANCH;
    type_answer("next");
    setting_dispatch('\n');
    assert(!strcmp(rc_log, "apps_branch=next;") && !strcmp(apps_branch, "next") &&
           !strcmp(notice, "App presets follow branch next: c in packages checks it."));
    events[0] = rc_log[0] = '\0';
    type_answer("main");
    setting_dispatch('\n');
    assert(!strcmp(rc_log, "apps_branch=(none);") && !apps_branch[0]);
    events[0] = rc_log[0] = '\0';
    type_answer("a..b");
    setting_dispatch('\n');
    assert(!rc_log[0] && !apps_branch[0] && strstr(notice, "Not a branch name"));
    assert(!update_repo[0] && !update_branch[0]); /* the source's are their own */
    nkeys = keypos = 0;
    events[0] = rc_log[0] = notice[0] = '\0';
    apps_repo[0] = apps_branch[0] = '\0';
    unlink(path);
    puts("PASS app presets rows: repository and branch edited as the source's (apps_repo, apps_branch), off shown "
         "on the branch; the catalog installed: none, from the system (bootstrap), the medium's or the repository's commit");
}

/* The page's keys: nothing changes before Enter. A component's
 * line installs on Enter and is removed only by Delete pressed twice;
 * Left/Right never do either. A setting opens on Enter, Left/Right change
 * it then, Enter or Esc close it; Left goes back to the categories. */
/* A security-policy job ends with status, rc.conf as it left it (NAME VALUE
 * pairs, NULL-ended; NULL: none of its keys); the program reads it again.
 * rc.conf, sudo's PAM file and the boot image are the job's own
 * (test-security.py); settings writes none of them. */
static void security_job_ends(const char *const *rc, int status)
{
    rc_policy = rc;
    jobs_double_ended = 1;
    jobs_double_status = status;
    poll_settings_jobs(&security_job);
    jobs_double_status = 0;
    rc_policy = NULL;
}

/* Threat level (rc.conf lock_mode): one security-policy job each way and
 * nothing written here (the job removes TPM key slots, writes rc.conf and
 * sudo's PAM file and makes the boot image); shown once it has ended, as
 * rc.conf then says. High shows the fingerprint, face and TPM rows off and
 * refuses them; the saved unlock_fingerprint and unlock_face stay and come
 * back with low. */
static void test_lock_mode(void)
{
    static const char *const before[] = { "unlock_fingerprint", "1", "unlock_face", "1", NULL };
    static const char *const high[] = { "lock_mode", "high", "unlock_fingerprint", "1", "unlock_face", "1", NULL };
    static const char *const low[] = { "lock_mode", "low", "unlock_fingerprint", "1", "unlock_face", "1", NULL };
    char line[512];
    show_category(CAT_SECURITY, 1);
    build_entries();
    assert(entry_of(SR_LOCK_MODE) >= 0 && !setting_opens(setting_row_at(SR_LOCK_MODE)));
    fake_fprintd = fake_howdy = 1;
    packages_changed();
    fingerprint_on = face_on = 1;
    lock_high = duress_on = 0;
    setting_render(SR_LOCK_MODE, line, sizeof line);
    assert(strstr(line, "Threat level") && strstr(line, "[low]"));
    rc_log[0] = '\0';
    int hups_before = hups;
    jobs_double_ended = 0;
    selected = SR_LOCK_MODE;
    fixture_commit(+1);
    assert(!lock_high && !rc_log[0] && hups == hups_before && security_job &&
           !strcmp(jobs_double_last, "security-policy set lock-mode high") &&
           strstr(notice, "Threat level high") && strstr(notice, "boot image"));
    /* One security change at a time. */
    int count = jobs_double_count;
    fixture_commit(-1);
    assert(jobs_double_count == count && strstr(notice, "still being applied"));
    /* Failed: nothing shown changed, the job's last words said. */
    security_job_ends(before, 1);
    assert(!security_job && !lock_high && fingerprint_on && strstr(notice, "Security settings not applied: working"));
    jobs_double_ended = 0;
    fixture_commit(+1);
    security_job_ends(high, 0);
    assert(!security_job && lock_high && fingerprint_on && face_on && strstr(notice, "Security settings applied"));
    setting_render(SR_LOCK_MODE, line, sizeof line);
    assert(strstr(line, "[high]"));
    setting_render(SR_AUTO_LOCK, line, sizeof line);
    assert(strstr(line, "Auto-lock") && strstr(line, "on (high threat level)"));
    count = jobs_double_count;
    selected = SR_AUTO_LOCK;
    fixture_commit(+1);
    assert(auto_lock && !rc_log[0] && jobs_double_count == count &&
           strstr(notice, "requires automatic locking"));
    setting_render(SR_FP_ENABLE, line, sizeof line);
    assert(strstr(line, "Unlock with a fingerprint") && strstr(line, "off (high threat level)") && !strstr(line, "ON"));
    setting_render(SR_FC_ENABLE, line, sizeof line);
    assert(strstr(line, "Unlock with your face") && strstr(line, "off (high threat level)") && !strstr(line, "ON"));
    setting_render(SR_TPM, line, sizeof line);
    assert(strstr(line, "off at high threat level (the passphrase at power-on)"));
    count = jobs_double_count;
    selected = SR_FP_ENABLE;
    fixture_commit(+1);
    assert(fingerprint_on && !rc_log[0] && jobs_double_count == count &&
           strstr(notice, "High threat level: only the password"));
    selected = SR_FC_ENABLE;
    fixture_commit(-1);
    assert(face_on && !rc_log[0] && jobs_double_count == count &&
           strstr(notice, "High threat level: only the password"));
    selected = SR_TPM;
    notice[0] = '\0';
    row_hint();
    assert(strstr(notice, "off at high threat level") && strstr(notice, "passphrase at power-on"));
    assert(tpm_high_refused() && strstr(notice, "off at high threat level"));
    selected = SR_LOCK_MODE;
    jobs_double_ended = 0;
    fixture_commit(-1);
    assert(lock_high && !rc_log[0] && !strcmp(jobs_double_last, "security-policy set lock-mode low") &&
           strstr(notice, "Threat level low"));
    security_job_ends(low, 0);
    assert(!lock_high && fingerprint_on && face_on && hups == hups_before);
    setting_render(SR_FP_ENABLE, line, sizeof line);
    assert(strstr(line, "[ON ]") && !strstr(line, "high threat level"));
    setting_render(SR_TPM, line, sizeof line);
    assert(!strstr(line, "high threat level") && !tpm_high_refused());
    fingerprint_on = face_on = fake_fprintd = fake_howdy = 0;
    packages_changed();
    puts("PASS threat level: one security-policy job each way, nothing written by settings, shown once it has ended "
         "(a failure keeps what rc.conf says, with the job's last words); high: fingerprint, face and TPM rows off "
         "and refused; saved ways back with low");
}

/* Duress (tools/DURESS.md): the password's row from locachy-duress status,
 * set in term as the Secure Boot row runs its tool, cleared on Delete twice
 * (duress off with it); armed only when set on an encrypted disk, with
 * pam_locachy_duress.so before sudo's first auth line (system-auth's faillock
 * ends the stack at a wrong password); the boot image made again
 * whenever what it carries changes. */
static void test_duress(void)
{
    static const char *const armed[] = { "duress_enabled", "1", NULL };
    static const char *const disarmed[] = { NULL };
    char line[512];
    int notes = 0;
    show_category(CAT_SECURITY, 1);
    build_entries();
    assert(entry_of(SR_DURESS) >= 0 && entry_of(SR_DURESS_ENABLE) >= 0);
    assert(setting_opens(setting_row_at(SR_DURESS)) && !setting_opens(setting_row_at(SR_DURESS_ENABLE)));
    for (int k = entry_of(SR_DURESS_ENABLE) + 1; k < nentries && entries[k].idx == E_NOTE; k++) notes++;
    assert(notes == 2);
    assert(strstr(entries[entry_of(SR_DURESS_ENABLE) + 1].text, "wipes the encrypted disk at once and powers off"));
    assert(strstr(entries[entry_of(SR_DURESS_ENABLE) + 2].text, "must differ from both") &&
           strstr(entries[entry_of(SR_DURESS_ENABLE) + 2].text, "Needs an encrypted disk"));
    lock_high = duress_on = fingerprint_on = face_on = 0;
    /* Not installed: not set, nothing to arm. */
    fake_duress_status = NULL;
    load_duress_status();
    setting_render(SR_DURESS, line, sizeof line);
    assert(strstr(line, "Duress password") && strstr(line, "not set"));
    rc_log[0] = '\0';
    selected = SR_DURESS_ENABLE;
    fixture_commit(+1);
    assert(!duress_on && !rc_log[0] && !security_job && strstr(notice, "password set and an encrypted disk"));
    run_term_spec(&duress_set_tool);
    assert(duress_term_calls == 0 && strstr(notice, "locachy-duress is not installed"));
    /* No encrypted disk: set refused by the tool; arming refused here. */
    fake_duress_status = "not-set no-luks";
    term_status = 1;
    run_term_spec(&duress_set_tool);
    assert(duress_term_calls == 1 && strstr(notice, "locachy-duress set did not finish") && !duress_pw_set);
    term_status = 0;
    fake_duress_status = "set no-luks"; /* only an encrypted disk can be wiped at once */
    fixture_commit(+1);
    assert(!duress_on && !rc_log[0] && !security_job && strstr(notice, "encrypted disk"));
    /* Set on an encrypted disk while off: the password only; no job, no image. */
    fake_duress_status = "not-set luks";
    load_duress_status();
    run_term_spec(&duress_set_tool);
    assert(duress_term_calls == 2 && duress_pw_set && duress_luks && !security_job && !boot_job &&
           strstr(notice, "Duress password set"));
    setting_render(SR_DURESS, line, sizeof line);
    assert(strstr(line, "set") && !strstr(line, "not set"));
    setting_render(SR_DURESS_ENABLE, line, sizeof line);
    assert(strstr(line, "Duress wipes the disk") && strstr(line, "[OFF]"));
    /* Armed: one security-policy job; settings writes nothing itself. */
    jobs_double_ended = 0;
    fixture_commit(+1);
    assert(!duress_on && !rc_log[0] && security_job && strstr(notice, "Duress on") &&
           !strcmp(jobs_double_last, "security-policy set duress on"));
    security_job_ends(armed, 0);
    assert(duress_on && !security_job && !rc_log[0] && strstr(notice, "applied"));
    /* While the job runs, nothing else changes: a second change, or the password. */
    jobs_double_ended = 0;
    fixture_commit(-1);
    assert(duress_on && security_job && !strcmp(jobs_double_last, "security-policy set duress off") &&
           strstr(notice, "Duress off"));
    int count = jobs_double_count;
    fixture_commit(+1);
    assert(duress_on && jobs_double_count == count && strstr(notice, "still being applied"));
    run_term_spec(&duress_set_tool);
    assert(duress_term_calls == 2 && strstr(notice, "still being applied"));
    security_job_ends(disarmed, 0);
    assert(!duress_on && !security_job && strstr(notice, "applied"));
    /* Armed again; then the password set again: the boot image carries it, so it is made again. */
    jobs_double_ended = 1;
    fixture_commit(+1);
    security_job_ends(armed, 0);
    assert(duress_on && !security_job);
    jobs_double_ended = 0;
    run_term_spec(&duress_set_tool);
    assert(duress_term_calls == 3 && security_job && !boot_job &&
           !strcmp(jobs_double_last, "security-policy refresh") && strstr(notice, "it carries the password"));
    run_term_spec(&duress_set_tool);
    assert(duress_term_calls == 3 && strstr(notice, "boot image is still being made"));
    security_job_ends(armed, 0);
    assert(duress_on && !security_job && strstr(notice, "Boot image made"));
    struct jobs_row failed_refresh = { .args = "refresh" };
    rc_policy = armed; /* a failed job changes nothing there */
    security_job_done(&failed_refresh, "/job.log", -1);
    rc_policy = NULL;
    assert(!strcmp(notice, "Could not make the boot image; see /job.log."));
    /* Delete once asks again; twice: the job removes the password, duress and sudo's line. */
    ui_repeat_clear(&settings_repeat);
    selected = SR_DURESS;
    assert(setting_dispatch(K_DEL));
    assert(settings_repeat.action == REP_DURESS_CLEAR && !security_job && duress_on && strstr(notice, "Delete again"));
    jobs_double_ended = 0;
    assert(setting_dispatch(K_DEL));
    assert(!settings_repeat.action && security_job && duress_clears == 0 &&
           !strcmp(jobs_double_last, "security-policy remove-duress") && strstr(notice, "queued"));
    fake_duress_status = "not-set luks"; /* what the job's locachy-duress clear leaves */
    security_job_ends(disarmed, 0);
    assert(!duress_on && !duress_pw_set && duress_clears == 0 && strstr(notice, "Duress password removed"));
    setting_render(SR_DURESS, line, sizeof line);
    assert(strstr(line, "not set"));
    /* The row's hint changes nothing. */
    selected = SR_DURESS;
    int f = forks;
    notice[0] = rc_log[0] = '\0';
    row_hint();
    assert(forks == f && !rc_log[0] && duress_term_calls == 3 && strstr(notice, "Delete, twice: remove it"));
    fake_duress_status = NULL;
    load_duress_status();
    puts("PASS duress: password row from locachy-duress status, set in term (exit status kept, words stay till "
         "Enter); armed, disarmed and removed by one security-policy job each (settings writes nothing); armed only "
         "when set on an encrypted disk; the password set again while armed makes the boot image again");
}

static void test_page_keys(void)
{
    int forks_before, hups_before;
    fake_bluetooth = 0;
    packages_changed();
    bluetooth_on = 0;
    settings_focus = SETTINGS_ROW;
    selected = SR_BT;
    draw();
    assert(category == CAT_DEVICES);
    forks_before = forks;
    events[0] = rc_log[0] = '\0';
    assert(setting_dispatch(K_RIGHT) && forks == forks_before && !events[0] && strstr(notice, "Enter: install it"));
    assert(setting_dispatch('+') && setting_dispatch('-') && setting_dispatch('=') && setting_dispatch(' ') && forks == forks_before && !rc_log[0]);
    assert(settings_focus != SETTINGS_EDIT && setting_dispatch(K_LEFT) && settings_focus == SETTINGS_CATEGORY && forks == forks_before);
    settings_focus = SETTINGS_ROW;
    assert(setting_dispatch(K_DEL) && forks == forks_before && strstr(notice, "Not installed"));
    assert(setting_dispatch('\n') && forks == forks_before + 1 && !strcmp(pkg_action, "install") && settings_focus != SETTINGS_EDIT);
    poll_settings_jobs(&pkg_job);
    /* Installed: Enter only says so; Delete asks once, then removes. */
    fake_bluetooth = 7;
    packages_changed();
    forks_before = forks;
    assert(setting_dispatch('\n') && forks == forks_before && strstr(notice, "Installed"));
    assert(setting_dispatch(K_RIGHT) && forks == forks_before && setting_dispatch(K_LEFT) && settings_focus == SETTINGS_CATEGORY && forks == forks_before);
    settings_focus = SETTINGS_ROW;
    assert(setting_dispatch(K_DEL) && forks == forks_before && strstr(notice, "Delete again"));
    ui_repeat_clear(&settings_repeat); /* another key between them (main) asks again */
    assert(setting_dispatch(K_DEL) && forks == forks_before && strstr(notice, "Delete again"));
    assert(setting_dispatch(K_DEL) && forks == forks_before + 1 && !strcmp(pkg_action, "remove"));
    poll_settings_jobs(&pkg_job);

    /* A setting: closed, Right only says; Enter opens it (amber), Left/Right
     * change it, Enter closes it; Esc closes it, Esc again goes back. */
    bluetooth_on = 0;
    selected = SR_BT_ENABLE;
    rc_log[0] = '\0';
    hups_before = hups;
    assert(setting_dispatch(K_RIGHT) && !bluetooth_on && !rc_log[0] && hups == hups_before && strstr(notice, "Enter, then"));
    assert(setting_dispatch('\n') && settings_focus == SETTINGS_EDIT && strstr(notice, "Left/Right: change"));
    draw();
    assert(colors[item_row(selected)][text_x()] == EDIT_BG);
    assert(setting_dispatch(K_RIGHT) && bluetooth_on && settings_focus == SETTINGS_EDIT && strstr(rc_log, "service_bluetooth=") &&
           strstr(rc_log, module_rc_value("bluetooth", "service_bluetooth")));
    assert(setting_dispatch('\n') && settings_focus != SETTINGS_EDIT && settings_focus != SETTINGS_CATEGORY);
    draw();
    assert(colors[item_row(selected)][text_x()] == ACCENT);
    assert(setting_dispatch(K_RIGHT) && setting_dispatch('+') && bluetooth_on); /* closed again */
    assert(setting_dispatch('\n') && setting_dispatch(K_LEFT) && !bluetooth_on && settings_focus == SETTINGS_EDIT && settings_focus != SETTINGS_CATEGORY);
    assert(setting_dispatch(27) && settings_focus != SETTINGS_EDIT && settings_focus != SETTINGS_CATEGORY);
    assert(setting_dispatch(27) && settings_focus == SETTINGS_CATEGORY);
    settings_focus = SETTINGS_ROW;
    /* Up/Down close it and move; Enter activates a row with its own action. */
    assert(setting_dispatch('\n') && settings_focus == SETTINGS_EDIT && setting_dispatch(K_DOWN) && settings_focus != SETTINGS_EDIT && selected == SR_BT_DEVICES);
    assert(setting_dispatch('\n') && settings_focus != SETTINGS_EDIT && setting_dispatch(K_RIGHT) && strstr(notice, "Enter: open Bluetooth"));
    fake_bluetooth = 0;
    packages_changed();
    bluetooth_on = 0;

    /* A chooser: Enter opens it, Left/Right choose, Enter applies. */
    selected = SR_FP_ADD;
    int finger = fp_next;
    assert(setting_dispatch(K_RIGHT) && fp_next == finger && strstr(notice, "Enter, then Left/Right: choose"));
    assert(setting_dispatch('\n') && settings_focus == SETTINGS_EDIT && fp_next == finger && strstr(notice, "Enter: do it"));
    assert(setting_dispatch(K_RIGHT) && fp_next == (finger + 1) % NFINGERS);
    assert(setting_dispatch('\n') && settings_focus != SETTINGS_EDIT);
    fp_next = finger;
    fake_fprintd = 1;
    packages_changed();
    draw();
    int picker_y = item_row(selected);
    assert(picker_y >= PAGE_TOP);
    mouse = (struct pointer_event){ .col = text_x() + 33, .row = picker_y,
                                    .button = BTN_LEFT, .pressed = 1, .clicks = 1 };
    int key = fixture_settings_pointer();
    assert(key == K_LEFT && settings_focus == SETTINGS_EDIT && setting_dispatch(key));
    assert(fp_next == (finger + NFINGERS - 1) % NFINGERS);
    draw();
    char picker_text[512];
    setting_render(selected, picker_text, sizeof picker_text);
    const char *arrow = strchr(picker_text, '>');
    assert(arrow);
    mouse.col = text_x() + (int)(arrow - picker_text);
    key = fixture_settings_pointer();
    assert(key == K_RIGHT && settings_focus == SETTINGS_EDIT && setting_dispatch(key) && fp_next == finger);
    mouse.clicks = 2;
    key = fixture_settings_pointer();
    assert(key == '\n' && settings_focus == SETTINGS_EDIT && setting_dispatch(key) && settings_focus != SETTINGS_EDIT);
    mouse.col = text_x() + 3;
    assert(fixture_settings_pointer() == '\n' && settings_focus == SETTINGS_EDIT && setting_dispatch('\n') && settings_focus != SETTINGS_EDIT);
    fake_fprintd = 0;
    packages_changed();

    /* What row_hint asks of adjust on the lines of their own Enter and on
     * those that only show something changes nothing. */
    for (int c = 0; c < NCATS; c++) {
        show_category(c, 1);
        for (int k = 0; k < nentries; k++) {
            int idx = entries[k].idx;
            if (idx < 0 || setting_row_at(idx)->kind == SK_PICKER || !(setting_opens(setting_row_at(idx)) || setting_readonly(idx))) continue;
            selected = idx;
            int f = forks, h = hups, t = term_calls;
            events[0] = rc_log[0] = notice[0] = '\0';
            row_hint();
            assert(forks == f && hups == h && term_calls == t && !events[0] && !rc_log[0] && notice[0]);
        }
    }
    settings_focus = SETTINGS_ROW;
    puts("PASS page keys: nothing changes before Enter; components install on Enter, go only on Delete twice; "
         "Left/Right change an open setting only; Left goes back to the categories");
}

static void test_bluetooth(void)
{
    /* All three packages' required executables, not merely bluetui. */
    for (fake_bluetooth = 0; fake_bluetooth < 7; fake_bluetooth++) {
        packages_changed();
        assert(!module_id_installed("bluetooth"));
    }
    packages_changed();
    assert(module_id_installed("bluetooth"));
    bluetooth_on = 0;
    on_rc("bluetooth_enabled", "1", NULL);
    assert(!bluetooth_on);
    on_rc("service_bluetooth", module_rc_value("bluetooth", "service_bluetooth"), NULL);
    assert(bluetooth_on);
    bluetooth_on = 0;
    fake_bluetooth = fake_tailscale = fake_mihomo = 0;
    packages_changed();
    tailscale_enabled = clash_on = 0;
    settings_page = 1;
    /* Every row's placement, hit testing and highlight use the same indices,
     * both with and without the three extra TrackPoint rows. */
    for (tp_present = 0; tp_present < 2; tp_present++) {
        assert(setting_category(SR_TR) == CAT_NETWORK && setting_category(SR_BT) == CAT_DEVICES);
        selected = SR_BT;
        settings_focus = SETTINGS_ROW;
        notice[0] = '\0';
        draw();
        /* Its category's page (Connected Devices), under its group's title. */
        assert(category == CAT_DEVICES && canvas_has("Connected Devices") && canvas_has("Bluetooth"));
        assert(canvas_has("Bluetooth tools installed") && canvas_has("Bluetooth service"));
        assert(canvas_has("Bluetooth devices") && canvas_has("not installed") && !canvas_has("Tailscale"));
        assert(item_row(SR_BT) > PAGE_TOP && colors[item_row(SR_BT)][text_x()] == ACCENT);
        assert(colors[item_row(SR_BT)][0] != ACCENT); /* the sidebar is not selected: the page is */
        /* A click on a value opens it and changes it; the component's line
         * (installed) never changes by a click, a double click is its Enter. */
        const int rows[] = { SR_BT, SR_BT_ENABLE, SR_BT_DEVICES };
        for (int i = 0; i < (int)(sizeof rows / sizeof *rows); i++) {
            mouse = (struct pointer_event){ .col = text_x() + 37, .row = item_row(rows[i]),
                                            .button = BTN_LEFT, .pressed = 1, .clicks = 1 };
            assert(mouse.row >= settings_ui.layout.body.row &&
                   entries[settings_ui.list_top + mouse.row - settings_ui.layout.body.row].idx == rows[i]);
            assert(fixture_settings_pointer() == (i == 1 ? K_RIGHT : -1) && (settings_focus == SETTINGS_EDIT) == (i == 1));
            mouse.clicks = 2;
            assert(fixture_settings_pointer() == (i == 1 ? K_RIGHT : '\n') && (settings_focus == SETTINGS_EDIT) == (i == 1));
        }
        settings_focus = SETTINGS_ROW;
    }
    tp_present = 0;
    int forks_before = forks, hups_before = hups;
    track_events = 1;
    events[0] = rc_log[0] = '\0';
    selected = SR_BT_ENABLE;
    fixture_commit(+1);
    assert(!bluetooth_on && !events[0] && strstr(notice, "not installed"));
    selected = SR_BT_DEVICES;
    assert(setting_dispatch(K_RIGHT) && setting_dispatch('\n'));
    assert(term_calls == 0 && !bluetooth_on && strstr(notice, "not installed"));
    /* Installing writes the module's program line (home lists it), not its
     * service switch: one transaction, process 1 told, then the job. */
    char want_log[512];
    const char *bt_label = module_label(module_find("bluetooth"));
    snprintf(want_log, sizeof want_log, "program_bluetooth=%s;", module_rc_value("bluetooth", "program_bluetooth"));
    selected = SR_BT;
    fixture_commit(+1);
    assert(forks == forks_before + 1 && hups == hups_before + 1 && !bluetooth_on && !strcmp(events, "RHF"));
    assert(!strcmp(pkg_action, "install") && !strcmp(pkg_name, module_packages("bluetooth")));
    assert(!strcmp(pkg_title(), bt_label) && !strcmp(rc_log, want_log));
    hups_before = hups;
    selected = SR_BT_ENABLE;
    fixture_commit(+1);
    assert(!bluetooth_on && strstr(notice, bt_label) && strstr(notice, "is still being installed"));
    poll_settings_jobs(&pkg_job);
    assert(!pkg_job && strstr(notice, bt_label) && strstr(notice, "installed") && !strstr(notice, "Tailscale"));
    fake_bluetooth = 7;
    packages_changed();
    selected = SR_BT_DEVICES;
    assert(setting_dispatch('\n') && term_calls == 0 && !bluetooth_on && strstr(notice, "service is off"));
    draw();
    assert(canvas_has("service off"));
    selected = SR_BT_ENABLE;
    fail_rc = 1;
    events[0] = '\0';
    fixture_commit(+1);
    assert(!bluetooth_on && !strcmp(events, "R") && hups == hups_before && strstr(notice, "Cannot write"));
    fail_rc = 0;
    events[0] = rc_log[0] = '\0';
    fixture_commit(+1);
    snprintf(want_log, sizeof want_log, "service_bluetooth=%s;", module_rc_value("bluetooth", "service_bluetooth"));
    assert(bluetooth_on && !strcmp(events, "RH") && !strcmp(rc_log, want_log));
    selected = SR_BT_DEVICES;
    draw();
    assert(canvas_has("Enter: open bluetui"));
    mouse = (struct pointer_event){ .col = text_x() + 38, .row = item_row(selected),
                                    .button = BTN_LEFT, .pressed = 1, .clicks = 2 };
    int key = fixture_settings_pointer();
    assert(setting_dispatch(key) && term_calls == 1 && strstr(notice, "bluetui closed"));
    term_status = 7;
    assert(setting_dispatch('\n') && term_calls == 2 && strstr(notice, "did not finish"));
    term_status = 0;
    events[0] = '\0';
    fixture_commit(+1);
    assert(!events[0] && strstr(notice, "Enter: open Bluetooth"));
    /* Turning off also fails without changing memory or notifying process 1. */
    selected = SR_BT_ENABLE;
    fail_rc = 1;
    hups_before = hups;
    fixture_commit(-1);
    assert(bluetooth_on && hups == hups_before && !strcmp(events, "R"));
    fail_rc = 0;
    events[0] = rc_log[0] = '\0';
    fixture_commit(-1);
    assert(!bluetooth_on && !strcmp(events, "RH") && !strcmp(rc_log, "service_bluetooth=(none);"));
    /* Removing always writes off, then notifies process 1, then starts the
     * package job. A failed write must abort all later steps. */
    for (int enabled = 0; enabled < 2; enabled++) {
        bluetooth_on = enabled;
        selected = SR_BT;
        forks_before = forks;
        hups_before = hups;
        fail_rc = 1;
        events[0] = rc_log[0] = '\0';
        fixture_commit(+1);
        assert(bluetooth_on == enabled && !pkg_job && forks == forks_before && hups == hups_before);
        assert(!strcmp(events, "R") && !rc_log[0] && strstr(notice, "Cannot write"));
        fail_rc = 0;
        events[0] = '\0';
        fixture_commit(+1);
        /* The switch first (its row's), then the module's program line with the job. */
        assert(!bluetooth_on && !strcmp(events, "RHRHF") &&
               !strcmp(rc_log, "service_bluetooth=(none);program_bluetooth=(none);"));
        assert(forks == forks_before + 1 && hups == hups_before + 2);
        assert(!strcmp(pkg_action, "remove") && !strcmp(pkg_name, module_packages("bluetooth")));
        poll_settings_jobs(&pkg_job);
        assert(!pkg_job && strstr(notice, bt_label) && strstr(notice, "removed"));
    }
    /* A stale service can still be switched off if a tool has gone missing. */
    fake_bluetooth = 0;
    packages_changed();
    bluetooth_on = 1;
    selected = SR_BT_ENABLE;
    fixture_commit(-1);
    assert(!bluetooth_on);

    /* Optional modules (modules.json's audio here): install/remove + rc sync. */
    int audio = 0;
    while (audio < opt_count() && (!opt_module(audio) || strcmp(opt_module(audio)->id, "audio") != 0)) audio++;
    assert(audio < opt_count());
    fake_opt = 0;
    packages_changed();
    selected = fixture_row(SR_OPT, audio);
    events[0] = rc_log[0] = '\0';
    fixture_commit(+1);
    assert(!strcmp(pkg_action, "install") && !strcmp(pkg_name, module_packages("audio")));
    snprintf(want_log, sizeof want_log, "service_audio=%s;", module_rc_value("audio", "service_audio"));
    assert(strstr(rc_log, want_log));
    snprintf(want_log, sizeof want_log, "program_mixer=%s;", module_rc_value("audio", "program_mixer"));
    assert(strstr(rc_log, want_log));
    poll_settings_jobs(&pkg_job);
    fake_opt = 1 << audio;
    packages_changed();
    events[0] = rc_log[0] = '\0';
    fixture_commit(+1);
    assert(!strcmp(pkg_action, "remove") && strstr(rc_log, "service_audio=(none)") && strstr(rc_log, "program_mixer=(none)"));
    poll_settings_jobs(&pkg_job);
    fake_opt = 0;
    packages_changed();
    test_page_keys();

    run_term_spec(&tailscale_login_tool);
    assert(tailscale_term_calls == 1 && strstr(notice, "logged in"));
    term_status = 7;
    run_term_spec(&tailscale_login_tool);
    assert(tailscale_term_calls == 2 && strstr(notice, "failed (status 7)"));
    term_status = 0;
    puts("PASS Tailscale login runs the original CLI in term, no QR output parsing or layout");

    /* Source updates: the repository and branch rows, as locachy-pkg takes them. */
    assert(valid_update_repo("https://example.org/me/locachy.git") && valid_update_repo("git@example.org:me/l.git"));
    assert(valid_update_repo("ssh://git@example.org/me/l.git"));
    assert(!valid_update_repo("file:///x") && !valid_update_repo("https://x y") && !valid_update_repo("https://x\"y"));
    assert(!valid_update_repo("https://x$(id)") && !valid_update_repo("-uhttps://x"));
    assert(valid_update_branch("main") && valid_update_branch("release/1.0") && valid_update_branch("x230_fix-2"));
    assert(!valid_update_branch("-x") && !valid_update_branch("a..b") && !valid_update_branch("x.lock"));
    assert(!valid_update_branch("x/") && !valid_update_branch("x//y") && !valid_update_branch("") &&
           !valid_update_branch("a b"));
    update_repo[0] = update_branch[0] = '\0';
    assert(setting_category(SR_UPD) == CAT_SOFTWARE && setting_category(SR_MACH) == CAT_SYSTEM);
    selected = SR_UPD_BRANCH; /* scrolled down to it: both rows shown */
    draw();
    assert(canvas_has("Update repository") && canvas_has("github.com/niuyuanzhao/locachy.git"));
    assert(canvas_has("Update branch") && canvas_has("main"));
    assert(setting_opens(setting_row_at(SR_UPD)) && setting_opens(setting_row_at(SR_UPD_BRANCH)));
    on_rc("update_repo", "off", NULL);
    on_rc("update_branch", "next", NULL);
    selected = SR_UPD_BRANCH;
    draw();
    assert(canvas_has("next") && canvas_has("(updates off)"));
    events[0] = rc_log[0] = '\0';
    fixture_commit(+1);
    assert(!rc_log[0] && strstr(notice, "Enter: the branch"));
    update_repo[0] = update_branch[0] = '\0';
    test_apps_rows();

    /* Boot: the kernel's messages and options in rc.conf, and the image made
     * at once (locachy-boot), as pacman's hooks make it after updates. */
    assert(setting_category(SR_BOOT) == CAT_SYSTEM && setting_category(fixture_row(SR_OPT, 0)) == CAT_SOFTWARE);
    assert(valid_boot_cmdline("i915.enable_psr=0 mitigations=off") &&
           valid_boot_cmdline("i915.force_probe=!4688 xe.force_probe=4688") && valid_boot_cmdline(""));
    assert(!valid_boot_cmdline("a\"b") && !valid_boot_cmdline("$(id)") && !valid_boot_cmdline("a;b") &&
           !valid_boot_cmdline("a\nb") && !valid_boot_cmdline("a\\b"));
    boot_verbose = 0;
    boot_cmdline[0] = notice[0] = '\0';
    selected = SR_BOOT_IMAGE;
    draw();
    assert(category == CAT_SYSTEM);
    char boot_line[512];
    setting_render(SR_BOOT, boot_line, sizeof boot_line);
    assert(strstr(boot_line, "Boot messages") && strstr(boot_line, "hidden (quiet)"));
    setting_render(SR_BOOT_ARGS, boot_line, sizeof boot_line);
    assert(strstr(boot_line, "Kernel options"));
    setting_render(SR_BOOT_IMAGE, boot_line, sizeof boot_line);
    assert(strstr(boot_line, "Boot image") && strstr(boot_line, "Enter: make it again"));
    assert(setting_opens(setting_row_at(SR_BOOT_ARGS)) && setting_opens(setting_row_at(SR_BOOT_IMAGE)) && !setting_opens(setting_row_at(SR_BOOT)));
    int forks_boot = forks;
    events[0] = rc_log[0] = '\0';
    selected = SR_BOOT;
    fixture_commit(+1);
    assert(boot_verbose && strstr(rc_log, "boot_verbose=1;") && forks == forks_boot + 1);
    assert(boot_job && strstr(notice, "Making the boot image") && !strcmp(jobs_double_last, "boot"));
    poll_settings_jobs(&boot_job); /* the queue's job has ended (jobs-double.h) */
    assert(!boot_job && strstr(notice, "Boot image made"));
    fixture_commit(-1);
    assert(!boot_verbose && strstr(rc_log, "boot_verbose=(none);") && forks == forks_boot + 2);
    poll_settings_jobs(&boot_job);
    on_rc("boot_cmdline", "i915.enable_psr=0", NULL);
    selected = SR_BOOT_ARGS;
    draw();
    assert(canvas_has("i915.enable_psr=0"));
    boot_cmdline[0] = '\0';

    /* Headers are declared in the manifest independently of installed state (the kernel: this architecture's). */
    file_text("packages", "base\n" DEFAULT_BOOT_KERNEL "\n");
    load_kernel_state();
    assert(!kernel_headers_declared && !kernel_headers_installed);
    file_text("packages", "base " DEFAULT_BOOT_KERNEL "\t" DEFAULT_BOOT_KERNEL "-headers # chosen headers\n");
    load_kernel_state();
    assert(kernel_headers_declared && !kernel_headers_installed);
    file_text("packages", "base " DEFAULT_BOOT_KERNEL " # " DEFAULT_BOOT_KERNEL "-headers\n");
    load_kernel_state();
    assert(!kernel_headers_declared && !kernel_headers_installed);
    puts("PASS kernel headers reads each whitespace-separated manifest name, not comments");
    fake_kernel_list = DEFAULT_BOOT_KERNEL "\tcachyos\t1\nlinux-lts\n"; /* the second as an older updater prints it */
    load_kernel_choices();
    assert(nkernel_choices == 2 && kernel_choice == 0 && !strcmp(kernel_choices[0].source, "cachyos"));
    selected = SR_BOOT_HEADERS;
    draw();
    assert(canvas_has("Kernel headers") && canvas_has("[OFF]"));
    forks_boot = forks;
    fixture_commit(+1);
    assert(forks == forks_boot + 1 && !strcmp(pkg_action, "kernel") && !strcmp(pkg_name, "headers on"));
    pkg_job = 0;
    file_text("packages", "base\n" DEFAULT_BOOT_KERNEL "\n" DEFAULT_BOOT_KERNEL "-headers\n");
    load_kernel_state();
    assert(kernel_headers_declared && !kernel_headers_installed);
    draw();
    assert(canvas_has("[ON ]") && canvas_has("not installed"));
    fixture_commit(-1);
    assert(!strcmp(pkg_action, "kernel") && !strcmp(pkg_name, "headers off"));
    pkg_job = 0;
    selected = SR_BOOT_KERNEL;
    fixture_commit(+1);
    assert(kernel_choice == 1 && !strcmp(kernel_choices[kernel_choice].name, "linux-lts") && strstr(notice, "stays available"));
    assert(setting_opens(setting_row_at(selected)));
    file_text("packages", "base\n" DEFAULT_BOOT_KERNEL "\n");
    puts("PASS kernel headers ON/OFF follows manifest, jobs use normal package control; kernel choice is separate");
    test_board_kernel();

    char machine_dir[1400];
    snprintf(machine_dir, sizeof machine_dir, "%s/machines", root);
    assert(mkdir(machine_dir, 0700) == 0 || errno == EEXIST);
    file_text("machines/lenovo-test.conf", "brand=\"Lenovo\"\ndescription=\"ThinkPad fixture\"\n");
    file_text("machines/panasonic-test.conf", "brand=\"Panasonic\"\ndescription=\"Let us note fixture\"\n");
    file_text("machines/hp-omen-17-ck1.conf", "brand=\"HP\"\ndescription=\"HP OMEN 17-ck1xxx (8A1A)\"\narch=\"x86_64\"\n");
    file_text("machines/arm-test.conf", "brand=\"Acme\"\ndescription=\"another architecture's\"\narch=\"aarch64\"\n");
    find_machines();
    assert(nmachines == 4 && !machines[0].profile[0] && !strcmp(machines[0].brand, "Generic"));
    assert(!strcmp(machines[1].brand, "HP") && !strcmp(machines[1].label, "HP OMEN 17-ck1xxx (8A1A)"));
    assert(!strcmp(machines[2].brand, "Lenovo") && !strcmp(machines[2].label, "ThinkPad fixture"));
    selected = SR_MACH; rc_log[0] = '\0';
    fixture_commit(+1);
    assert(!rc_log[0] && setting_opens(setting_row_at(selected)));
    test_cols = 100;
    nkeys = keypos = 0; keys[nkeys++] = 'P'; keys[nkeys++] = 27; keys[nkeys++] = 27; /* the filter, then the list */
    pick_machine();
    assert(keypos == nkeys);
    assert(!rc_log[0] && canvas_has("Panasonic") && canvas_has("ThinkPad fixture"));
    nkeys = keypos = 0; keys[nkeys++] = 27;
    pick_machine();
    assert(canvas_has("generic PC") && canvas_has("[*]") && canvas_has("HP OMEN 17-ck1xxx"));
    assert(!canvas_has("hp-omen-17-ck1"));
    snprintf(active_machine, sizeof active_machine, "%s", "hp-omen-17-ck1");
    char profile_line[512];
    setting_render(SR_MACH, profile_line, sizeof profile_line);
    assert(strstr(profile_line, "HP OMEN 17-ck1xxx (8A1A)"));
    active_machine[0] = '\0';
    nkeys = keypos = 0; keys[nkeys++] = 'P'; keys[nkeys++] = 'a'; keys[nkeys++] = 'n'; keys[nkeys++] = '\n';
    pick_machine();
    assert(!strcmp(active_machine, "panasonic-test") && strstr(rc_log, "machine=panasonic-test;"));
    active_machine[0] = rc_log[0] = '\0';
    mouse = (struct pointer_event){ .col = 4, .row = 10, .button = BTN_LEFT, .pressed = 1, .clicks = 2 };
    nkeys = keypos = 0; keys[nkeys++] = -2;
    pick_machine();
    assert(!strcmp(active_machine, "lenovo-test") && strstr(rc_log, "machine=lenovo-test;"));
    active_machine[0] = '\0';
    puts("PASS machine profile Enter picker: only this architecture's, generic retained, brand groups, search, responsive columns, pointer and apply/cancel");

    /* Switching the profile applies the GPU power drop-ins again
     * (gpu-power-apply) when the old or the new profile has a method: the
     * old one's driver stops loading, the new one's starts; with neither,
     * nothing is queued. The new profile's keys come through rc_read. */
    static const char *const method_profile[] = { "gpu_power_method", "module", NULL };
    const char *const *policy_before = rc_policy;
    const struct { const char *old_method; const char *const *new_keys; int queued; } switches[] = {
        { "module", NULL, 1 },         /* the old profile's method only */
        { "", method_profile, 1 },     /* the new profile's only */
        { "", NULL, 0 },               /* neither */
    };
    for (size_t c = 0; c < sizeof switches / sizeof switches[0]; c++) {
        snprintf(gpu_power_method, sizeof gpu_power_method, "%s", switches[c].old_method);
        rc_policy = switches[c].new_keys;
        gpu_power_job = boot_job = 0;
        jobs_double_last[0] = '\0';
        int jobs_count = jobs_double_count;
        choose_machine(2);
        assert(!strcmp(active_machine, machines[2].profile));
        assert(!strcmp(gpu_power_method, switches[c].new_keys ? "module" : ""));
        if (switches[c].queued) {
            assert(gpu_power_job != 0 && jobs_double_count == jobs_count + 1 &&
                   !strcmp(jobs_double_last, "gpu-power-apply") && strstr(notice, "applying GPU power"));
        } else {
            assert(!gpu_power_job && jobs_double_count == jobs_count && !jobs_double_last[0] &&
                   !strstr(notice, "GPU power"));
        }
    }
    rc_policy = policy_before;
    gpu_power_method[0] = active_machine[0] = rc_log[0] = '\0';
    gpu_power_job = 0;
    puts("PASS machine switch: gpu-power-apply queued when the old or the new profile has a GPU power method, "
         "not when neither has");

    /* Switching to or from a profile with module_packages_<id> queues pkg-sync
     * only when that optional module is actually installed. */
    static const char *const mod_pkgs_profile[] = { "module_packages_fprintd", "focaltech-spi-dkms libfprint-ftexx00", NULL };
    nmachine_mod_pkgs = 0;
    fake_fprintd = 0;
    packages_changed();
    rc_policy = mod_pkgs_profile;
    pkg_job = gpu_power_job = boot_job = 0;
    jobs_double_last[0] = '\0';
    choose_machine(2);
    assert(!pkg_job && !jobs_double_last[0]);
    nmachine_mod_pkgs = 0;
    fake_fprintd = 1;
    packages_changed();
    rc_policy = mod_pkgs_profile;
    pkg_job = gpu_power_job = boot_job = 0;
    jobs_double_last[0] = '\0';
    choose_machine(2);
    assert(pkg_job != 0 && !strcmp(jobs_double_last, "pkg-sync") && strstr(notice, "Syncing machine packages"));
    rc_policy = NULL;
    pkg_job = gpu_power_job = boot_job = 0;
    jobs_double_last[0] = '\0';
    choose_machine(2);
    assert(pkg_job != 0 && !strcmp(jobs_double_last, "pkg-sync") && strstr(notice, "Syncing machine packages"));
    rc_policy = policy_before;
    fake_fprintd = nmachine_mod_pkgs = pkg_job = 0;
    packages_changed();
    active_machine[0] = rc_log[0] = '\0';
    puts("PASS machine switch: pkg-sync queued when module_packages_* changes for an installed module only");

    /* Another driver_packages queues pkg-sync, which builds or removes them;
     * another boot_devicetree makes the boot image again. The same ones queue
     * nothing. */
    static const char *const no_keys[] = { NULL }, *const drivers[] = { "driver_packages", "a b", NULL },
        *const devicetree[] = { "boot_devicetree", "board-*.dtb", NULL };
    const struct { const char *const *from, *const *to; const char *job; } keys_change[] = {
        { no_keys, drivers, "pkg-sync" }, { drivers, no_keys, "pkg-sync" }, { drivers, drivers, "" },
        { no_keys, devicetree, "boot" }, { devicetree, devicetree, "" },
    };
    for (size_t c = 0; c < sizeof keys_change / sizeof keys_change[0]; c++) {
        rc_policy = keys_change[c].from;
        machine_policy = keys_change[c].to;
        pkg_job = gpu_power_job = boot_job = 0;
        jobs_double_last[0] = '\0';
        choose_machine(2);
        assert(!strcmp(jobs_double_last, keys_change[c].job));
    }
    rc_policy = policy_before;
    machine_policy = NULL;
    pkg_job = boot_job = 0;
    active_machine[0] = rc_log[0] = '\0';
    puts("PASS machine switch: other driver packages queue pkg-sync, another DeviceTree the boot image");

    track_events = settings_page = 0;
    puts("PASS Bluetooth rows, clicks and Enter; all tools required, install separate from service, bluetui in term "
         "without arguments; remove writes off and reloads before packages, failed writes abort");
}

/* The time zone row: automatic from where the network is, under Clash in
 * either mode too (clash-client sends ipinfo.io direct); paused, the zone
 * kept, while Tor carries the network (timezone-client's test), saying why
 * and that one can be chosen. */
static void test_time_zone(void)
{
    char line[512];
    int page_before = settings_page, hups_before = hups;
    tz_auto = 1;
    tor_on = clash_proxy = 0;
    for (clash_on = 0; clash_on < 2; clash_on++) { /* none, Clash's TUN */
        setting_render(SR_TZ, line, sizeof line);
        assert(strstr(line, "Automatic: ") && !strstr(line, "paused"));
    }
    clash_on = 1;
    selected = SR_TZ;
    fixture_commit(+1);
    assert(!strcmp(notice, "Enter: choose the time zone."));
    rc_log[0] = '\0';
    choose_zone("Automatic");
    assert(!strcmp(rc_log, "service_timezone=" TIMEZONE_SERVICE ";") && hups == hups_before + 1);
    assert(strstr(notice, "asked of ipinfo.io"));
    settings_page = 1;
    settings_focus = SETTINGS_ROW;
    draw();
    assert(category == CAT_TIME && canvas_has("Automatic: ") && !canvas_has("paused") &&
           !canvas_has("ipinfo.io is not asked"));
    /* The picker (its zones given here: the fixture has no zone1970.tab). */
    nzones = 2;
    snprintf(zones[0], sizeof zones[0], "Automatic");
    snprintf(zones[1], sizeof zones[1], "UTC");
    nkeys = keypos = 0;
    keys[nkeys++] = 27;
    pick_zone();
    assert(canvas_has("Automatic: from where the network is   (now)") && canvas_has("UTC"));
    tor_on = 1; /* through Clash or not */
    setting_render(SR_TZ, line, sizeof line);
    assert(strstr(line, "Automatic paused (Tor): "));
    fixture_commit(+1);
    assert(!strcmp(notice, "Automatic paused: Tor carries the network, so ipinfo.io is not asked. "
                           "Enter: choose a zone."));
    notice[0] = '\0';
    choose_zone("Automatic");
    assert(strstr(notice, "Automatic paused: Tor carries the network") && hups == hups_before + 2);
    draw();
    assert(canvas_has("Automatic paused (Tor): ") &&
           canvas_has("Tor carries the network: ipinfo.io is not asked. Enter: choose a zone."));
    nkeys = keypos = 0;
    keys[nkeys++] = 27;
    pick_zone();
    assert(canvas_has("Automatic: paused while Tor carries the network   (now)"));
    nkeys = keypos = 0;
    settings_focus = SETTINGS_CATEGORY;
    settings_page = page_before;
    tz_auto = tor_on = clash_on = 0;
    puts("PASS time zone: automatic under Clash in either mode as without it; paused, the zone kept, while Tor "
         "carries the network, saying why and that one can be chosen");
}

/* At the page's real keyboard/pointer dispatch, play the modal picker events. */
static void pick_color(int key)
{
    assert(setting_dispatch(key));
    assert(keypos == nkeys);
}

static void test_colors(void)
{
    static const char kept[] = "# User settings\nwallpaper=\"/home/testuser/Lake.jpg\"\nextra=\"keep me\"\n";
    char saved[512];
    int page_before = settings_page;
    int bar_before = bar_hups, labwc_before = labwc_hups, pid1_before = hups;
    settings_page = rc_file_fixture = 1;
    rc_log[0] = '\0';
    file_text("rc.conf", kept);
    rc_read(on_rc, NULL);
    theme_reload();
    draw();
    mouse = (struct pointer_event){ .col = 1, .row = sidebar_row(CAT_APPEARANCE),
                                    .button = BTN_LEFT, .pressed = 1, .clicks = 1 };
    assert(fixture_settings_pointer() == -1);
    draw();
    assert(category == CAT_APPEARANCE && settings_focus != SETTINGS_CATEGORY && selected == SR_SCHEME);
    assert(canvas_has("Colors") && canvas_has("LOCachy Dark") && canvas_has("Scheme default #80C0FF") &&
           canvas_has("Wallpaper") && canvas_has("Lake.jpg"));
    int swatch = text_x() + THEME_LABEL_CELLS + 1;
    assert(colors[item_row(SR_SCHEME)][swatch] == BG && colors[item_row(SR_SCHEME)][swatch + 1] == FG);
    assert(colors[item_row(SR_ACCENT)][swatch] == ACCENT);
    assert(setting_dispatch(K_RIGHT) && !rc_log[0]); /* selection is not a change */

    nkeys = keypos = 0;
    press(K_DOWN, 0, NULL);
    press('\n', 0, NULL);
    pick_color('\n');
    draw();
    assert(theme_get()->config.scheme == THEME_LIGHT && !theme_get()->config.custom_accent &&
           canvas_has("LOCachy Light") && colors[0][0] == theme_get()->rgb[THEME_BG] &&
           colors[item_row(SR_ACCENT)][swatch] == theme_get()->config.accent);
    assert(!strcmp(rc_log, "color_scheme=light;") && strstr(notice, "Reopen foot"));

    /* A click on the accent's swatch opens the chooser, a click on its
     * Blue row applies exactly that preset. */
    mouse.row = item_row(SR_ACCENT);
    mouse.col = swatch;
    int key = fixture_settings_pointer();
    assert(key == '\n' && selected == SR_ACCENT);
    mouse.row = 4;
    mouse.col = 3;
    nkeys = keypos = 0;
    press(-2, 0, NULL);
    pick_color(key);
    assert(theme_get()->config.accent == 0x3478D4 && theme_get()->config.custom_accent);
    draw();
    assert(canvas_has("Blue #3478D4") && colors[item_row(SR_ACCENT)][swatch] == 0x3478D4);

    type_answer("#ab12ef");
    for (int i = nkeys - 1; i >= 0; i--) keys[i + 2] = keys[i];
    keys[0] = K_EOL;
    keys[1] = '\n';
    nkeys += 2;
    pick_color('\n');
    draw();
    assert(canvas_has("Custom #AB12EF") && colors[item_row(SR_ACCENT)][swatch] == 0xAB12EF);
    assert(setting_dispatch(K_UP) && selected == SR_SCHEME);
    nkeys = keypos = 0;
    press(K_UP, 0, NULL);
    press('\n', 0, NULL);
    pick_color('\n');
    assert(theme_get()->config.scheme == THEME_DARK && theme_get()->config.accent == 0xAB12EF);
    assert(!strcmp(rc_log, "color_scheme=light;accent_color=#3478D4;accent_color=#AB12EF;color_scheme=dark;"));
    read_fixture("rc.conf", saved, sizeof saved);
    assert(strstr(saved, kept) && strstr(saved, "color_scheme=\"dark\"\naccent_color=\"#AB12EF\"\n"));

    /* Re-read after a separate startup, using the saved file, not a preview. */
    loaded = 0;
    draw();
    assert(canvas_has("LOCachy Dark") && canvas_has("Custom #AB12EF") && canvas_has("Lake.jpg"));
    assert(setting_dispatch(K_DOWN) && selected == SR_ACCENT);
    rc_log[0] = '\0';
    type_answer("#abc");
    for (int i = nkeys - 1; i >= 0; i--) keys[i + 1] = keys[i];
    keys[0] = '\n'; /* current custom option */
    nkeys++;
    pick_color('\n');
    assert(!rc_log[0] && theme_get()->config.accent == 0xAB12EF && strstr(notice, "Nothing was changed"));
    nkeys = keypos = 0;
    press(K_UP, 0, NULL);
    press(27, 0, NULL);
    pick_color('\n');
    assert(!rc_log[0] && theme_get()->config.accent == 0xAB12EF);

    /* A failed rc transaction never signals or runs the derived writers. */
    nkeys = keypos = 0;
    press(K_BOL, 0, NULL);
    press('\n', 0, NULL);
    fail_rc = 1;
    pick_color('\n');
    fail_rc = 0;
    assert(!rc_log[0] && theme_get()->config.accent == 0xAB12EF && strstr(notice, "Cannot write"));
    assert(desktop_applies == 4 && portal_publishes == 4 && bar_hups == bar_before + 4 && labwc_hups == labwc_before + 4);

    /* Partial apply keeps the saved preference and still updates local UI. */
    fail_desktop_theme = 1;
    keypos = 0; /* choose Scheme default again */
    pick_color('\n');
    fail_desktop_theme = 0;
    assert(!theme_get()->config.custom_accent && theme_get()->config.accent == 0x80C0FF &&
           strstr(notice, "Colors saved, but not all desktop settings could be applied"));
    assert(desktop_applies == 4 && portal_publishes == 5 && bar_hups == bar_before + 5 && labwc_hups == labwc_before + 4);
    assert(hups == pid1_before); /* no PID 1 or screen-lock signal */
    fail_portal_theme = 1;
    assert(theme_apply(0) < 0); /* boot/resume also returns failure */
    fail_portal_theme = 0;
    assert(theme_apply(0) == 0 && labwc_hups == labwc_before + 4);

    rc_file_fixture = 0;
    theme_reload();
    settings_page = page_before;
    puts("PASS Appearance colors: keyboard and pointer selection, named swatches, independent scheme and accent, "
         "custom validation, saved re-read, wallpaper preserved, and visible partial apply failures");
}

/* The top bar's pages: --page names and the window manager's request pipe. */
static void test_pages(void)
{
    int page_before = settings_page;
    settings_page = 1;
    fake_nmtui = 0;
    assert(open_page("network") && category == CAT_NETWORK && settings_focus != SETTINGS_CATEGORY && selected == SR_NMTUI);
    assert(setting_opens(setting_row_at(SR_NMTUI)) && setting_dispatch(K_RIGHT));
    draw();
    assert(canvas_has("Connections (Wi-Fi, Ethernet)") && canvas_has("not installed"));
    assert(setting_dispatch('\n') && nmtui_term_calls == 0 && strstr(notice, "nmtui is not installed"));
    fake_nmtui = 1;
    draw();
    assert(canvas_has("Enter: open nmtui"));
    assert(setting_dispatch('\n') && nmtui_term_calls == 1 && strstr(notice, "nmtui closed"));
    term_status = 7;
    assert(setting_dispatch('\n') && nmtui_term_calls == 2 && strstr(notice, "nmtui did not finish"));
    term_status = 0;
    settings_page = page_before;
    assert(open_page("power") && category == CAT_POWER && entry_of(selected) >= 0);
    assert(open_page("devices") && category == CAT_DEVICES && selected == SR_BT);
    assert(open_page("date-time") && category == CAT_TIME && selected == SR_TZ);
    assert(open_page("hardware") && category == CAT_SYSTEM && selected == SR_HWINFO);
    assert(!open_page("../etc") && !open_page("") && !open_page("Network") && category == CAT_SYSTEM);
    int fds[2];
    char number[16];
    assert(pipe(fds) == 0 && fds[0] >= 3);
    snprintf(number, sizeof number, "%d", fds[0]);
    assert(setenv("LOCACHY_REQUEST_FD", number, 1) == 0);
    request_open();
    assert(request_fd == fds[0] && !getenv("LOCACHY_REQUEST_FD"));
    assert(write(fds[1], "page network\npage pow", 21) == 21);
    requests();
    assert(category == CAT_NETWORK);
    assert(write(fds[1], "er\npage nowhere\n", 16) == 16);
    requests();
    assert(category == CAT_POWER);
    requests(); /* nothing waiting: returns at once */
    assert(request_fd == fds[0] && category == CAT_POWER);
    close(fds[1]);
    requests();
    assert(request_fd == -1); /* its end closed it: not waited on again */
    puts("PASS top bar pages: each name opens its settings, others change nothing; a window takes page "
         "requests split across reads and drops a closed request pipe");
}

static void test_power_profile_zram_search(void)
{
    int page_before = settings_page, hups_before = hups;
    char line[512], labwc_out[256];
    settings_page = 1;

    /* 1. Power profile: default auto, on_rc parsing, cycling auto -> power -> balanced -> performance -> auto,
     *    always writing power_profile (including "auto") and signaling PID 1. */
    assert(power_profile == PPROF_AUTO);
    on_rc("power_profile", "performance", NULL);
    assert(power_profile == PPROF_PERF);
    on_rc("power_profile", "balanced", NULL);
    assert(power_profile == PPROF_BALANCED);
    on_rc("power_profile", "power", NULL);
    assert(power_profile == PPROF_POWER);
    on_rc("power_profile", "", NULL);
    assert(power_profile == PPROF_AUTO);
    on_rc("power_profile", "unknown-mode", NULL);
    assert(power_profile == PPROF_AUTO);

    show_category(CAT_POWER, 1);
    selected = SR_POWER_PROFILE;
    draw();
    assert(category == CAT_POWER && !setting_opens(setting_row_at(SR_POWER_PROFILE)));
    assert(canvas_has("Power profile") && canvas_has("< Auto (battery power-saving) >"));

    static const char *const expected_rc[NPPROFS] = {
        "power_profile=power;", "power_profile=balanced;",
        "power_profile=performance;", "power_profile=auto;",
    };
    static const int expected_val[NPPROFS] = {
        PPROF_POWER, PPROF_BALANCED, PPROF_PERF, PPROF_AUTO,
    };
    for (int i = 0; i < NPPROFS; i++) {
        rc_log[0] = '\0';
        fixture_commit(+1);
        hups_before++;
        assert(power_profile == expected_val[i] && !strcmp(rc_log, expected_rc[i]) && hups == hups_before);
    }
    rc_log[0] = '\0';
    fixture_commit(-1);
    hups_before++;
    assert(power_profile == PPROF_PERF && !strcmp(rc_log, "power_profile=performance;") && hups == hups_before);
    rc_log[0] = '\0';
    fail_rc = 1;
    fixture_commit(+1);
    fail_rc = 0;
    assert(power_profile == PPROF_PERF && !rc_log[0] && hups == hups_before && strstr(notice, "Cannot write"));
    rc_log[0] = '\0';
    fixture_commit(+1);
    hups_before++;
    assert(power_profile == PPROF_AUTO && !strcmp(rc_log, "power_profile=auto;") && hups == hups_before);

    /* 2. Compressed RAM swap (zram): default on ("1"), toggle "0"/"1" + SIGHUP. */
    assert(zram_on == 1);
    on_rc("zram", "0", NULL);
    assert(zram_on == 0);
    on_rc("zram", "1", NULL);
    assert(zram_on == 1);
    selected = SR_ZRAM;
    assert(!setting_opens(setting_row_at(SR_ZRAM)));
    draw();
    assert(canvas_has("Compressed RAM swap (zram)") && canvas_has("[ON ]"));
    rc_log[0] = '\0';
    fixture_commit(+1);
    hups_before++;
    assert(zram_on == 0 && !strcmp(rc_log, "zram=0;") && hups == hups_before);
    setting_render(SR_ZRAM, line, sizeof line);
    assert(strstr(line, "Compressed RAM swap (zram)") && strstr(line, "[OFF]"));
    rc_log[0] = '\0';
    fail_rc = 1;
    fixture_commit(+1);
    fail_rc = 0;
    assert(zram_on == 0 && !rc_log[0] && hups == hups_before && strstr(notice, "Cannot write"));
    rc_log[0] = '\0';
    fixture_commit(-1);
    hups_before++;
    assert(zram_on == 1 && !strcmp(rc_log, "zram=1;") && hups == hups_before);
    puts("PASS Power profile and zram: on_rc parsing, cycling/toggling, rc.conf writes (including auto) and SIGHUP");

    /* 3. Global search: key_search (rc.conf + labwc SEARCH-KEY + conflict checks),
     *    service_search, and search_docs. */
    static const char search_bind[] =
        "    <keybind key=\"SEARCH-KEY\"><action name=\"Execute\" command=\"/usr/local/bin/locachy-seat --window search\" /></keybind>\n";
    assert(!strcmp(search_key, "Super+Space") && setting_opens(setting_row_at(SR_SEARCH_KEY)));
    labwc_written(search_bind, labwc_out, sizeof labwc_out);
    assert(strstr(labwc_out, "key=\"W-space\"") && !strstr(labwc_out, "SEARCH-KEY"));

    on_rc("key_search", "Alt+Space", NULL);
    assert(!strcmp(search_key, "Alt+Space"));
    labwc_written(search_bind, labwc_out, sizeof labwc_out);
    assert(strstr(labwc_out, "key=\"A-space\"") && !strstr(labwc_out, "SEARCH-KEY"));

    show_category(CAT_APPEARANCE, 1);
    selected = SR_SEARCH_KEY;
    draw();
    assert(category == CAT_APPEARANCE && canvas_has("Shortcuts") && canvas_has("Global search key") &&
           canvas_has("Alt+Space") && canvas_has("Global Search") &&
           canvas_has("Search index service") && canvas_has("Document content indexing"));

    /* Rebind key_search through change_key: rejects taken lock key, accepts Ctrl+Alt+S. */
    rc_log[0] = '\0';
    nkeys = keypos = 0;
    press(K_ACT_LOCK, KEYS_META, "Super+L");
    press('s' & 0x1F, KEYS_CTRL | KEYS_ALT, "Ctrl+Alt+S");
    change_key(_("Global search key"), "key_search", search_key, sizeof search_key, 0, 1, 0, NULL, 0);
    hups_before++;
    assert(keypos == nkeys && !strcmp(search_key, "Ctrl+Alt+S") &&
           !strcmp(rc_log, "key_search=Ctrl+Alt+S;") && hups == hups_before);
    assert(strstr(notices[1], "another of rc.conf's"));
    assert(key_taken("key_lock", "Ctrl+Alt+S") && !key_taken("key_search", "Ctrl+Alt+S"));
    labwc_written(search_bind, labwc_out, sizeof labwc_out);
    assert(strstr(labwc_out, "key=\"C-A-s\"") && !strstr(labwc_out, "SEARCH-KEY"));

    /* key_lock rejects the key already assigned to key_search. */
    nkeys = keypos = 0;
#if K_ACT_SEARCH != K_POINTER
    press(K_ACT_SEARCH, KEYS_CTRL | KEYS_ALT, "Ctrl+Alt+S");
#else
    press('s' & 0x1F, KEYS_CTRL | KEYS_ALT, "Ctrl+Alt+S");
#endif
    press(27, 0, NULL);
    change_key(_("Lock key"), "key_lock", lock_key, sizeof lock_key, 0, 1, 0, NULL, 0);
    assert(keypos == nkeys && strstr(notices[1], "another of rc.conf's") && !strcmp(lock_key, "Super+L"));

    /* Empty key_search omits the SEARCH-KEY binding line. */
    search_key[0] = '\0';
    labwc_written(search_bind, labwc_out, sizeof labwc_out);
    assert(!labwc_out[0]);
    snprintf(search_key, sizeof search_key, "Super+Space");

    /* service_search toggle */
    search_on = 0;
    on_rc("service_search", SEARCH_SERVICE, NULL);
    assert(search_on == 1);
    selected = SR_SEARCH_SVC;
    assert(!setting_opens(setting_row_at(SR_SEARCH_SVC)));
    rc_log[0] = '\0';
    fixture_commit(+1);
    hups_before++;
    assert(search_on == 0 && !strcmp(rc_log, "service_search=(none);") && hups == hups_before);
    setting_render(SR_SEARCH_DOCS, line, sizeof line);
    assert(strstr(line, "(search service off)"));
    rc_log[0] = '\0';
    fail_rc = 1;
    fixture_commit(+1);
    fail_rc = 0;
    assert(search_on == 0 && !rc_log[0] && hups == hups_before && strstr(notice, "Cannot write"));
    rc_log[0] = '\0';
    fixture_commit(+1);
    hups_before++;
    assert(search_on == 1 && !strcmp(rc_log, "service_search=" SEARCH_SERVICE ";") && hups == hups_before);

    /* search_docs toggle */
    assert(search_docs == 1);
    on_rc("search_docs", "0", NULL);
    assert(search_docs == 0);
    on_rc("search_docs", "1", NULL);
    assert(search_docs == 1);
    selected = SR_SEARCH_DOCS;
    assert(!setting_opens(setting_row_at(SR_SEARCH_DOCS)));
    rc_log[0] = '\0';
    fixture_commit(+1);
    hups_before++;
    assert(search_docs == 0 && !strcmp(rc_log, "search_docs=0;") && hups == hups_before);
    setting_render(SR_SEARCH_DOCS, line, sizeof line);
    assert(strstr(line, "Document content indexing") && strstr(line, "[OFF]"));
    rc_log[0] = '\0';
    fail_rc = 1;
    fixture_commit(+1);
    fail_rc = 0;
    assert(search_docs == 0 && !rc_log[0] && hups == hups_before && strstr(notice, "Cannot write"));
    rc_log[0] = '\0';
    fixture_commit(-1);
    hups_before++;
    assert(search_docs == 1 && !strcmp(rc_log, "search_docs=1;") && hups == hups_before);

    search_on = 0;
    key_at = -1;
    nkeys = keypos = 0;

    /* 4. Fast partial row repaint does not grow ui_hits (nhits stays constant),
     *    and language cache invalidation resets cached translated state. */
    show_category(CAT_POWER, 1);
    fixture_live = 0;
    static_text_dirty = opt_cache_dirty = rule_labels_dirty = 0;
    keyboards_dirty = entries_dirty = 0;
    full_redraw = 1;
    draw();
    int hits_after_full = nhits;
    assert(hits_after_full > 0);
    for (int step = 0; step < 6; step++) {
        /* Drive row navigation and painting without polling jobs. */
        setting_dispatch(step % 2 == 0 ? K_DOWN : K_UP);
        settings_ui.dirty = UI_APP_ROW_DIRTY;
        ui_app_draw(&settings_ui);
        assert(nhits == hits_after_full);
    }
    fixture_live = 1;

    hw_cache[HWCAT_PCI].valid = 1;
    power_handoff_loaded = 1;
    hsi_loaded = 1;
    static_text_dirty = rule_labels_dirty = 0;
    invalidate_translated_caches();
    assert(!hw_cache[HWCAT_PCI].valid && !power_handoff_loaded && !hsi_loaded &&
           static_text_dirty && rule_labels_dirty && entries_dirty && full_redraw);
    tpm_lang_dirty = users_lang_dirty = 0;
    static_text_dirty = opt_cache_dirty = rule_labels_dirty = 0;

    settings_focus = SETTINGS_CATEGORY;
    settings_page = page_before;
    puts("PASS Global search: key_search (rc.conf, labwc SEARCH-KEY, conflict checks), service_search and search_docs");
    puts("PASS Perf invariants: fast partial repaint keeps ui_hits bounded, language switch invalidates cached strings");
}

static void test_xwayland_scaling(void)
{
    const struct setting_row *r = setting_spec(SR_XWAYLAND_SCALE);
    assert(r && r->section == SS_DISPLAY && r->kind == SK_CYCLE_RC && r->view == SV_CHOICE &&
           r->rc == &rc_bindings[RB_XWAYLAND_SCALE] && r->flags == SF_LABWC);
    assert(r > setting_rows && r[-1].id == SR_MONITOR_ROTATION && r[1].id == SR_OVERVIEW_CORNER);
    int category_before = category, selected_before = selected, matches = 0;
    category = CAT_INPUT;
    build_entries();
    for (int i = 0; i < nentries; i++) matches += entries[i].idx == SR_XWAYLAND_SCALE;
    assert(matches == 1);
    char line[256], full[256], fallback[256], value[32];
    assert(xwayland_scale == LABWC_XWAYLAND_SYSTEM && r->rc->def == LABWC_XWAYLAND_SYSTEM);
    setting_render(SR_XWAYLAND_SCALE, line, sizeof line);
    assert(strstr(line, "X11 application scaling") && strstr(line, "< Scaled by the system >"));

    rc_file_fixture = 1;
    file_text("rc.conf", "xwayland_scaling=\"native\"\n");
    assert(rc_read(on_rc, NULL) == 0 && xwayland_scale == LABWC_XWAYLAND_NATIVE);
    file_text("rc.conf", "xwayland_scaling=\"unknown\"\n");
    assert(rc_read(on_rc, NULL) == 0 && xwayland_scale == LABWC_XWAYLAND_SYSTEM);
    file_text("absent-labwc.xml", "<core>\n  <xwaylandScale>system</xwaylandScale>\n</core>\n");
    selected = SR_XWAYLAND_SCALE;
    int before = labwc_hups;

    /* A refused save leaves the previous choice and does not reload. */
    fail_rc = 1;
    fixture_commit(+1);
    fail_rc = 0;
    assert(xwayland_scale == LABWC_XWAYLAND_SYSTEM && labwc_hups == before && strstr(notice, "Cannot write"));
    assert(rc_get("xwayland_scaling", value, sizeof value) && !strcmp(value, "unknown"));

    /* rc_set writes through the base library's locked transaction here. */
    fixture_commit(+1);
    assert(xwayland_scale == LABWC_XWAYLAND_NATIVE && labwc_hups == before + 1);
    assert(rc_get("xwayland_scaling", value, sizeof value) && !strcmp(value, "native"));
    setting_render(SR_XWAYLAND_SCALE, line, sizeof line);
    assert(strstr(line, "< Apply scaling themselves >"));
    read_fixture("labwc-rc.xml", full, sizeof full);
    assert(strstr(full, "<xwaylandScale>native</xwaylandScale>"));
    assert(fixture_access(LABWC_FALLBACK_RC, F_OK) != 0);

    file_text("labwc-rc.fallback.xml", full);
    fixture_commit(+1);
    assert(xwayland_scale == LABWC_XWAYLAND_SYSTEM && labwc_hups == before + 2);
    assert(rc_get("xwayland_scaling", value, sizeof value) && !strcmp(value, "system"));
    read_fixture("labwc-rc.xml", full, sizeof full);
    read_fixture("labwc-rc.fallback.xml", fallback, sizeof fallback);
    assert(strstr(full, "<xwaylandScale>system</xwaylandScale>") && !strcmp(full, fallback));

    /* Do not ask a compositor to reload a file that was not published. */
    fail_rename_target = LABWC_FALLBACK_RC;
    fixture_commit(+1);
    assert(labwc_hups == before + 2 && strstr(notice, "not in effect") && strstr(notice, LABWC_FALLBACK_RC));
    read_fixture("labwc-rc.fallback.xml", fallback, sizeof fallback);
    assert(!strcmp(full, fallback));
    assert(rc_set("xwayland_scaling", NULL) == 0);
    on_rc("xwayland_scaling", NULL, NULL);
    rc_log[0] = '\0';
    assert(fixture_unlink("/etc/locachy/labwc/rc.xml") == 0 && fixture_unlink(LABWC_RC) == 0 &&
           fixture_unlink(LABWC_FALLBACK_RC) == 0);
    rc_file_fixture = 0;
    category = category_before;
    selected = selected_before;
    entries_dirty = 1;
    puts("PASS X11 application scaling: one display row, safe defaults, transactional save and live reload of both labwc configurations");
}

static void test_overview_corner(void)
{
    const struct setting_row *r = setting_spec(SR_OVERVIEW_CORNER);
    assert(r && r->section == SS_DISPLAY && r->kind == SK_CYCLE_RC && r->view == SV_CHOICE &&
           r->rc == &rc_bindings[RB_OVERVIEW_CORNER] && r->flags == SF_BAR && r->hint);
    int category_before = category, selected_before = selected, matches = 0;
    int before = bar_hups;
    category = CAT_INPUT;
    build_entries();
    for (int i = 0; i < nentries; i++) matches += entries[i].idx == SR_OVERVIEW_CORNER;
    assert(matches == 1);

    selected = SR_OVERVIEW_CORNER;
    rc_file_fixture = 1;
    char line[256], value[32];
    assert(overview_corner_hold == 250 && r->rc->def == 250);
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "Top-left corner opens the overview") && strstr(line, "< 250 ms >"));

    file_text("rc.conf", "overview_corner_hold_ms=\"200\"\n");
    assert(rc_read(on_rc, NULL) == 0 && overview_corner_hold == 200);
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "< 200 ms >"));
    fail_rc = 1;
    fixture_commit(+1);
    fail_rc = 0;
    assert(overview_corner_hold == 200 && bar_hups == before && strstr(notice, "Cannot write"));
    assert(rc_get(r->rc->key, value, sizeof value) && !strcmp(value, "200"));
    fixture_commit(-1);
    assert(overview_corner_hold == 150 && bar_hups == ++before);

    const char *const wire[] = { "250", "300", "off", "75", "150" };
    const char *const display[] = { "< 250 ms >", "< 300 ms >", "< Off >", "< 75 ms >", "< 150 ms >" };
    for (size_t i = 0; i < sizeof wire / sizeof *wire; i++) {
        fixture_commit(+1);
        assert(bar_hups == ++before);
        assert(rc_get(r->rc->key, value, sizeof value) && !strcmp(value, wire[i]));
        setting_render(selected, line, sizeof line);
        assert(strstr(line, display[i]));
    }
    file_text("rc.conf", "overview_corner_hold_ms=\"301\"\n");
    assert(rc_read(on_rc, NULL) == 0 && overview_corner_hold == 250);
    assert(rc_set(r->rc->key, NULL) == 0);
    rc_log[0] = '\0';
    rc_file_fixture = 0;
    category = category_before;
    selected = selected_before;
    entries_dirty = 1;
    puts("PASS overview corner: one display row, delay choices and live bar reload after a successful save");
}

static void test_display_rotation(void)
{
    char line[256], saved[4096];
    struct monitor_rect rects[MAX_MONITORS];
    int indices[MAX_MONITORS];

    mkp("proc/4244");
    file_text("proc/4244/comm", "gestures\n");

    connector("HEADLESS-1", "connected\n", "1280x720\n");
    connector("HEADLESS-2", "connected\n", "1920x1080\n");
    connector("HEADLESS-3", "disconnected\n", "1920x1080\n");
    connector("DP-3", "disconnected\n", "2560x1600\n");
    file_text("monitors.conf", "HEADLESS-1=origin,1280x720,1.25\nHEADLESS-2=right,1920x1080,1\n");

    /* The rows are on Input & Output's page (Display & Monitor). */
    int category_before = category;
    category = CAT_INPUT;
    /* Automatic without a kernel panel orientation or runtime turn shows "Automatic (No rotation)" via monitor_transform(). */
    fake_panel_name = NULL;
    fake_panel_orientation = -1;
    load_monitors();
    int h1 = monitor_index("HEADLESS-1");
    int h2 = monitor_index("HEADLESS-2");
    assert(h1 >= 0 && h2 >= 0 && monitors[h1].transform == -1);
    int rot1 = fixture_row(SR_MONITOR_ROTATION, h1);
    int scale1 = fixture_row(SR_MONITOR_SCALE, h1);
    assert(entry_of(rot1) == entry_of(scale1) + 1);
    setting_render(rot1, line, sizeof line);
    assert(strstr(line, "Screen HEADLESS-1") && strstr(line, "Rotation:") && strstr(line, "< Automatic (No rotation) >"));

    /* Runtime automatic rotation (/run/locachy/monitor-runtime) shows in Automatic label via monitor_transform(). */
    file_text("monitor-runtime", "HEADLESS-1=\"90\"\n");
    setting_render(rot1, line, sizeof line);
    assert(strstr(line, "< Automatic (90° counterclockwise) >"));
    char rt_path[1400];
    snprintf(rt_path, sizeof rt_path, "%s/monitor-runtime", root);
    unlink(rt_path);

    /* Automatic with a kernel panel orientation shows the resolved value and rotates arrangement geometry. */
    fake_panel_name = "HEADLESS-1";
    fake_panel_orientation = 3; /* Right Side Up -> 90° clockwise (wl_output 270) */
    load_monitors();
    h1 = monitor_index("HEADLESS-1");
    h2 = monitor_index("HEADLESS-2");
    assert(monitors[h1].transform == -1);
    rot1 = fixture_row(SR_MONITOR_ROTATION, h1);
    setting_render(rot1, line, sizeof line);
    assert(strstr(line, "< Automatic (90° clockwise) >"));
    int n = arrangement_rects(rects, indices);
    int a = -1, b = -1;
    for (int i = 0; i < n; i++) {
        if (!strcmp(rects[i].name, "HEADLESS-1")) a = i;
        if (!strcmp(rects[i].name, "HEADLESS-2")) b = i;
    }
    assert(a >= 0 && b >= 0 && rects[a].width == 576 && rects[a].height == 1024 && rects[b].x == 576);

    /* Cycle through every choice: Automatic -> No rotation -> 90° clockwise -> Upside down -> 90° counterclockwise -> Automatic. */
    static const struct {
        int transform;
        const char *label;
        const char *wire;
        int w, h;
    } steps[] = {
        { 0, "< No rotation >", ",transform=normal", 1024, 576 },
        { 3, "< 90° clockwise >", ",transform=270", 576, 1024 },
        { 2, "< Upside down >", ",transform=180", 1024, 576 },
        { 1, "< 90° counterclockwise >", ",transform=90", 576, 1024 },
        { -1, "< Automatic (90° clockwise) >", NULL, 576, 1024 },
    };
    selected = rot1;
    for (size_t s = 0; s < sizeof steps / sizeof steps[0]; s++) {
        int hups_before = gestures_hups, rescales_before = rescales;
        fixture_commit(+1);
        assert(monitors[h1].transform == steps[s].transform);
        assert(gestures_hups == hups_before && rescales == rescales_before + 1);
        setting_render(rot1, line, sizeof line);
        assert(strstr(line, steps[s].label));
        read_fixture("monitor-profiles.conf", saved, sizeof saved);
        if (steps[s].wire) assert(strstr(saved, steps[s].wire));
        else assert(!strstr(saved, "transform="));
        n = arrangement_rects(rects, indices);
        a = -1;
        for (int i = 0; i < n; i++) if (!strcmp(rects[i].name, "HEADLESS-1")) a = i;
        assert(a >= 0 && rects[a].width == steps[s].w && rects[a].height == steps[s].h);
        load_monitors();
        h1 = monitor_index("HEADLESS-1");
        assert(monitors[h1].transform == steps[s].transform);
        rot1 = fixture_row(SR_MONITOR_ROTATION, h1);
        selected = rot1;
    }

    /* Failed save rolls back transform and does not signal gestures. */
    int hups_before = gestures_hups;
    fail_rename = 1;
    fixture_commit(+1);
    fail_rename = 0;
    assert(monitors[h1].transform == -1 && gestures_hups == hups_before && strstr(notice, "Cannot save"));

    /* Legacy monitors.conf with ,transform= loads into the Rotation row. */
    fake_panel_name = NULL;
    fake_panel_orientation = -1;
    file_text("monitors.conf", "HEADLESS-1=origin,1280x720,1.25,transform=90\nHEADLESS-2=right,1920x1080,1\n");
    load_monitors();
    h1 = monitor_index("HEADLESS-1");
    assert(monitors[h1].transform == 1);
    rot1 = fixture_row(SR_MONITOR_ROTATION, h1);
    setting_render(rot1, line, sizeof line);
    assert(strstr(line, "< 90° counterclockwise >"));
    /* An interlaced mode, as older releases copied it from sysfs: the preferred one here too, as
     * monitor_conf gives every reader of the file. */
    connector("HEADLESS-1", "connected\n", "1280x720\n1280x720i\n");
    file_text("monitors.conf", "HEADLESS-1=origin,1280x720i,1.25,transform=90\nHEADLESS-2=right,1920x1080,1\n");
    load_monitors();
    h1 = monitor_index("HEADLESS-1");
    struct monitor_conf read_back;
    assert(monitor_conf("HEADLESS-1", &read_back) == 1 && !read_back.width && monitors[h1].mode_sel == 0);
    assert(monitors[h1].scale == 1.25 && monitors[h1].transform == 1);
    connector("HEADLESS-1", "connected\n", "1280x720\n");
    file_text("monitors.conf", "HEADLESS-1=origin,1280x720,1.25,transform=90\nHEADLESS-2=right,1920x1080,1\n");
    load_monitors();
    category = category_before;

    puts("PASS display rotation: Automatic shows effective monitor_transform (including runtime turn), all choices cycle and save/remove "
         "transform=, arrangement swaps 90/270 logical sizes, and settings no longer signals gestures directly");
}

static void test_tablet_mode(void)
{
    char line[256];
    int category_before = category;
    category = CAT_INPUT;

    /* 1. Uncapable machine: Tablet mode row says this machine has no tablet mode and is readonly. */
    file_text("tablet-state", "capable=\"0\"\ntablet=\"0\"\n");
    fixture_tablet_state(TABLET_STATE, &tablet_capable, &tablet_on);
    assert(!tablet_capable && !tablet_on && setting_readonly(SR_TABLET_MODE));
    setting_render(SR_TABLET_MODE, line, sizeof line);
    assert(strstr(line, "Tablet mode") && strstr(line, "This machine has no tablet mode"));

    /* 2. Capable machine: reads state and sends "tablet on|off" to process 1. */
    file_text("tablet-state", "capable=\"1\"\ntablet=\"0\"\n");
    fixture_tablet_state(TABLET_STATE, &tablet_capable, &tablet_on);
    assert(tablet_capable && !tablet_on && !setting_readonly(SR_TABLET_MODE));
    setting_render(SR_TABLET_MODE, line, sizeof line);
    assert(strstr(line, "Tablet mode") && strstr(line, "[OFF]"));
    fake_control_fd = 99;
    control_log[0] = '\0';
    selected = SR_TABLET_MODE;
    fixture_commit(+1);
    assert(tablet_on == 1 && !strcmp(control_log, "tablet on;"));
    setting_render(SR_TABLET_MODE, line, sizeof line);
    assert(strstr(line, "[ON ]"));
    fixture_commit(-1);
    assert(tablet_on == 0 && !strcmp(control_log, "tablet on;tablet off;"));
    fake_control_fd = -1;
    notice[0] = '\0';
    fixture_commit(+1);
    assert(tablet_on == 0 && strstr(notice, "Control Center"));

    /* 3. Automatic rotation cycles off / tablet / on, writes rc.conf, and SIGHUPs process 1 and locachy-bar. */
    on_rc("auto_rotate", "tablet", NULL);
    assert(auto_rotate_mode == TABLET_POLICY_TABLET);
    setting_render(SR_AUTO_ROTATE, line, sizeof line);
    assert(strstr(line, "Automatic rotation") && strstr(line, "< In tablet mode >"));
    rc_log[0] = '\0';
    int hups_before = hups, bar_before = bar_hups;
    selected = SR_AUTO_ROTATE;
    fixture_commit(+1);
    assert(auto_rotate_mode == TABLET_POLICY_ON && !strcmp(rc_log, "auto_rotate=on;") &&
           hups == hups_before + 1 && bar_hups == bar_before + 1);
    setting_render(SR_AUTO_ROTATE, line, sizeof line);
    assert(strstr(line, "< Always >"));
    fixture_commit(+1);
    assert(auto_rotate_mode == TABLET_POLICY_OFF && strstr(rc_log, "auto_rotate=off;") &&
           hups == hups_before + 2 && bar_hups == bar_before + 2);
    setting_render(SR_AUTO_ROTATE, line, sizeof line);
    assert(strstr(line, "< Off (locked) >"));
    fixture_commit(+1);
    assert(auto_rotate_mode == TABLET_POLICY_TABLET && hups == hups_before + 3 && bar_hups == bar_before + 3);

    /* 4. Built-in keyboard and touchpad: readonly notice when internal_input is unset, cycles when set. */
    on_rc("internal_input", "", NULL);
    assert(setting_readonly(SR_TABLET_INPUT));
    setting_render(SR_TABLET_INPUT, line, sizeof line);
    assert(strstr(line, "Built-in keyboard and touchpad") && strstr(line, "No built-in devices are declared"));
    on_rc("internal_input", "usb:258a:000c", NULL);
    assert(!setting_readonly(SR_TABLET_INPUT));
    on_rc("tablet_disable_input", "tablet", NULL);
    setting_render(SR_TABLET_INPUT, line, sizeof line);
    assert(strstr(line, "< Off in tablet mode >"));
    rc_log[0] = '\0';
    hups_before = hups;
    bar_before = bar_hups;
    selected = SR_TABLET_INPUT;
    fixture_commit(+1);
    assert(tablet_disable_input_mode == TABLET_POLICY_ON && !strcmp(rc_log, "tablet_disable_input=on;") &&
           hups == hups_before + 1 && bar_hups == bar_before + 1);
    setting_render(SR_TABLET_INPUT, line, sizeof line);
    assert(strstr(line, "< Always off >"));
    fixture_commit(+1);
    assert(tablet_disable_input_mode == TABLET_POLICY_OFF && strstr(rc_log, "tablet_disable_input=off;") &&
           hups == hups_before + 2 && bar_hups == bar_before + 2);
    setting_render(SR_TABLET_INPUT, line, sizeof line);
    assert(strstr(line, "< Stay on >"));
    on_rc("internal_input", "", NULL);

    /* 5. Ignore the lid in tablet mode: toggles tablet_ignore_lid and SIGHUPs process 1. */
    on_rc("tablet_ignore_lid", "0", NULL);
    assert(tablet_ignore_lid == 0);
    setting_render(SR_TABLET_LID, line, sizeof line);
    assert(strstr(line, "Ignore the lid in tablet mode") && strstr(line, "[OFF]"));
    rc_log[0] = '\0';
    hups_before = hups;
    selected = SR_TABLET_LID;
    fixture_commit(+1);
    assert(tablet_ignore_lid == 1 && !strcmp(rc_log, "tablet_ignore_lid=1;") && hups == hups_before + 1);
    fixture_commit(-1);
    assert(tablet_ignore_lid == 0 && strstr(rc_log, "tablet_ignore_lid=0;") && hups == hups_before + 2);

    /* 6. key_tablet shortcut row in Shortcuts section and labwc TABLET-KEY rendering. */
    assert(setting_category(SR_TABLET_KEY) == CAT_APPEARANCE && setting_spec(SR_TABLET_KEY)->section == SS_KEYS);
    static const char tablet_bind[] =
        "    <keybind key=\"TABLET-KEY\"><action name=\"Execute\" command=\"/usr/local/lib/locachy/labwc-control --action tablet\" /></keybind>\n";
    char tablet_xml[512];
    on_rc("key_tablet", "", NULL);
    labwc_written(tablet_bind, tablet_xml, sizeof tablet_xml);
    assert(!tablet_xml[0]);
    on_rc("key_tablet", "Super+T", NULL);
    assert(!strcmp(tablet_key, "Super+T") && key_taken("key_lock", "Super+T") && !key_taken("key_tablet", "Super+T"));
    labwc_written(tablet_bind, tablet_xml, sizeof tablet_xml);
    assert(strstr(tablet_xml, "key=\"W-t\"") && !strstr(tablet_xml, "TABLET-KEY"));
    setting_render(SR_TABLET_KEY, line, sizeof line);
    assert(strstr(line, "Tablet mode key") && strstr(line, "Super+T"));
    on_rc("key_tablet", "", NULL);

    /* 7. On-screen keyboard (osk) and placement (osk_dock): defaults, cycling, rc.conf write, SIGHUP to locachy-bar. */
    assert(setting_category(SR_OSK) == CAT_INPUT && setting_spec(SR_OSK)->section == SS_TABLET);
    assert(setting_category(SR_OSK_DOCK) == CAT_INPUT && setting_spec(SR_OSK_DOCK)->section == SS_TABLET);
    assert(osk_mode == OSK_POLICY_TABLET && osk_dock == 1);
    setting_render(SR_OSK, line, sizeof line);
    assert(strstr(line, "On-screen keyboard") && strstr(line, "< Auto in tablet mode >"));
    rc_log[0] = '\0';
    bar_before = bar_hups;
    selected = SR_OSK;
    fixture_commit(+1);
    assert(osk_mode == OSK_POLICY_ON && !strcmp(rc_log, "osk=on;") && bar_hups == bar_before + 1);
    setting_render(SR_OSK, line, sizeof line);
    assert(strstr(line, "< Always auto >"));
    fixture_commit(+1);
    assert(osk_mode == OSK_POLICY_OFF && strstr(rc_log, "osk=off;") && bar_hups == bar_before + 2);
    setting_render(SR_OSK, line, sizeof line);
    assert(strstr(line, "< Off >"));
    fixture_commit(+1);
    assert(osk_mode == OSK_POLICY_MANUAL && strstr(rc_log, "osk=manual;") && bar_hups == bar_before + 3);
    setting_render(SR_OSK, line, sizeof line);
    assert(strstr(line, "< Manual only >"));
    fixture_commit(+1);
    assert(osk_mode == OSK_POLICY_TABLET && strstr(rc_log, "osk=tablet;") && bar_hups == bar_before + 4);
    on_rc("osk", "bogus", NULL);
    assert(osk_mode == OSK_POLICY_TABLET);

    setting_render(SR_OSK_DOCK, line, sizeof line);
    assert(strstr(line, "On-screen keyboard placement") && strstr(line, "< Dock (resize windows) >"));
    rc_log[0] = '\0';
    bar_before = bar_hups;
    selected = SR_OSK_DOCK;
    fixture_commit(+1);
    assert(osk_dock == 0 && !strcmp(rc_log, "osk_dock=0;") && bar_hups == bar_before + 1);
    setting_render(SR_OSK_DOCK, line, sizeof line);
    assert(strstr(line, "< Float over windows >"));
    fixture_commit(+1);
    assert(osk_dock == 1 && strstr(rc_log, "osk_dock=1;") && bar_hups == bar_before + 2);
    on_rc("osk_dock", "0", NULL);
    assert(osk_dock == 0);
    on_rc("osk_dock", NULL, NULL);
    assert(osk_dock == 1);

    assert(setting_category(SR_OSK_HEIGHT) == CAT_INPUT && setting_spec(SR_OSK_HEIGHT)->section == SS_TABLET);
    assert(osk_row_height == OSK_ROW_HEIGHT_DEF);
    setting_render(SR_OSK_HEIGHT, line, sizeof line);
    assert(strstr(line, "On-screen keyboard height") && strstr(line, "< 48 px >"));
    rc_log[0] = '\0';
    bar_before = bar_hups;
    selected = SR_OSK_HEIGHT;
    fixture_commit(+1);
    assert(osk_row_height == 52 && !strcmp(rc_log, "osk_height=52;") && bar_hups == bar_before + 1);
    fixture_commit(-1);
    assert(osk_row_height == 48 && strstr(rc_log, "osk_height=48;") && bar_hups == bar_before + 2);
    on_rc("osk_height", "64", NULL);
    assert(osk_row_height == 64);
    on_rc("osk_height", NULL, NULL);
    assert(osk_row_height == OSK_ROW_HEIGHT_DEF);

    /* 8. Setting SR_MONITOR_ROTATION to Automatic re-reads auto_rotate from rc.conf:
     *    clears monitor-runtime when auto_rotate is off (even if cached auto_rotate_mode was stale),
     *    and preserves it when auto_rotate is enabled (e.g. toggled on in Control Center). */
    const char *const rc_rot_off[] = { "auto_rotate", "off", NULL };
    const char *const rc_rot_on[] = { "auto_rotate", "on", NULL };
    auto_rotate_mode = TABLET_POLICY_ON; /* stale in-memory cache */
    rc_policy = rc_rot_off;
    file_text("monitors.conf", "HEADLESS-1=origin,1280x720,1.25,transform=90\nHEADLESS-2=right,1920x1080,1\n");
    file_text("monitor-runtime", "HEADLESS-1=\"90\"\nHEADLESS-2=\"180\"\n");
    load_monitors();
    int h1 = monitor_index("HEADLESS-1");
    assert(h1 >= 0 && monitors[h1].transform == 1);
    selected = fixture_row(SR_MONITOR_ROTATION, h1);
    fixture_commit(+1); /* 90° CCW -> Automatic (-1) */
    assert(monitors[h1].transform == -1 && auto_rotate_mode == TABLET_POLICY_OFF);
    char rt_after[256] = "";
    read_fixture("monitor-runtime", rt_after, sizeof rt_after);
    assert(!strstr(rt_after, "HEADLESS-1") && strstr(rt_after, "HEADLESS-2=\"180\""));

    /* Now auto_rotate is turned on externally while cached auto_rotate_mode is still OFF. */
    rc_policy = rc_rot_on;
    file_text("monitors.conf", "HEADLESS-1=origin,1280x720,1.25,transform=90\nHEADLESS-2=right,1920x1080,1\n");
    file_text("monitor-runtime", "HEADLESS-1=\"90\"\nHEADLESS-2=\"180\"\n");
    load_monitors();
    h1 = monitor_index("HEADLESS-1");
    assert(h1 >= 0 && monitors[h1].transform == 1);
    selected = fixture_row(SR_MONITOR_ROTATION, h1);
    fixture_commit(+1); /* 90° CCW -> Automatic (-1) */
    assert(monitors[h1].transform == -1 && auto_rotate_mode == TABLET_POLICY_ON);
    rt_after[0] = '\0';
    read_fixture("monitor-runtime", rt_after, sizeof rt_after);
    assert(strstr(rt_after, "HEADLESS-1=\"90\"") && strstr(rt_after, "HEADLESS-2=\"180\""));
    rc_policy = NULL;
    char rt_path[1400];
    snprintf(rt_path, sizeof rt_path, "%s/monitor-runtime", root);
    unlink(rt_path);

    /* 9. Control Center row (SR_CONTROL_CENTER) in Appearance & Apps, summary, and deep-link open_page(). */
    assert(setting_category(SR_CONTROL_CENTER) == CAT_APPEARANCE &&
           setting_spec(SR_CONTROL_CENTER)->section == SS_CC);
    on_rc("control_center_items", "", NULL);
    setting_render(SR_CONTROL_CENTER, line, sizeof line);
    char all_enabled[64];
    snprintf(all_enabled, sizeof all_enabled, "%d / %d enabled", cc_item_count(), cc_item_count());
    assert(strstr(line, "Control center items") && strstr(line, all_enabled));
    on_rc("control_center_items", "volume rotate", NULL);
    setting_render(SR_CONTROL_CENTER, line, sizeof line);
    char two_enabled[64];
    snprintf(two_enabled, sizeof two_enabled, "2 / %d enabled", cc_item_count());
    assert(strstr(line, two_enabled));
    on_rc("control_center_items", "none", NULL);
    setting_render(SR_CONTROL_CENTER, line, sizeof line);
    assert(strstr(line, "none"));
    assert(open_page("control-center") && category == CAT_APPEARANCE && settings_focus != SETTINGS_CATEGORY && selected == SR_CONTROL_CENTER);
    on_rc("control_center_items", "", NULL);

    /* 10. Do not disturb sits after Control Center items and reloads only the bar on save. */
    assert(setting_category(SR_NOTES_DND) == CAT_APPEARANCE && setting_spec(SR_NOTES_DND)->section == SS_CC);
    assert(setting_dispatch(K_DOWN) && selected == SR_NOTES_DND && !notes_dnd);
    setting_render(SR_NOTES_DND, line, sizeof line);
    assert(strstr(line, "Do not disturb") && strstr(line, "[OFF]"));
    char dnd_value[8];
    rc_file_fixture = 1;
    bar_before = bar_hups;
    hups_before = hups;
    assert(setting_dispatch('\n') && setting_dispatch(K_RIGHT));
    assert(notes_dnd && rc_get("notifications_dnd", dnd_value, sizeof dnd_value) && !strcmp(dnd_value, "1") &&
           bar_hups == bar_before + 1 && hups == hups_before);
    on_rc("notifications_dnd", NULL, NULL);
    assert(!notes_dnd && rc_read(on_rc, NULL) >= 0 && notes_dnd);
    fail_rc = 1;
    assert(setting_dispatch(K_LEFT));
    fail_rc = 0;
    assert(notes_dnd && bar_hups == bar_before + 1 && strstr(notice, "Cannot write"));
    assert(setting_dispatch(K_LEFT) && setting_dispatch('\n'));
    assert(!notes_dnd && rc_get("notifications_dnd", dnd_value, sizeof dnd_value) && !strcmp(dnd_value, "0") &&
           bar_hups == bar_before + 2 && hups == hups_before);
    rc_file_fixture = 0;
    puts("PASS Do not disturb: Control Center placement, rc.conf writes, and bar reload only after a successful save");

    /* Reset tablet state file so later checks see default. */
    file_text("tablet-state", "capable=\"0\"\ntablet=\"0\"\n");
    fixture_tablet_state(TABLET_STATE, &tablet_capable, &tablet_on);
    category = category_before;
    puts("PASS Tablet Mode and Control Center settings: capable/uncapable state and control message, auto_rotate, tablet_disable_input (with/without internal_input), tablet_ignore_lid, key_tablet, osk, osk_dock, osk_height, runtime rotation clear on Automatic, and SR_CONTROL_CENTER");
}

static void test_session_power_gamepad(void)
{
    int pid1_before = hups, bar_before = bar_hups;
    char value[16], line[512];
    rc_file_fixture = 1;
    rc_log[0] = '\0';
    file_text("rc.conf", "");
    assert(rc_read(on_rc, NULL) == 0 && boot_session == 0 && power_button == 0 && gamepad_nav == 1);

    show_category(CAT_SYSTEM, 1);
    assert(setting_category(SR_BOOT_SESSION) == CAT_SYSTEM && setting_spec(SR_BOOT_SESSION)->section == SS_BOOT);
    assert(entry_of(SR_BOOT_SESSION) >= 0 && entry_of(SR_BOOT_SESSION) + 1 == entry_of(SR_BOOT));
    selected = SR_BOOT_SESSION;
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "Start session") && strstr(line, "< Home screen >"));
    assert(setting_dispatch('\n'));
    static const char *const sessions[] = { "desktop", "gaming", "home" };
    for (int i = 0; i < 3; i++) {
        assert(setting_dispatch(K_RIGHT) && boot_session == (i + 1) % 3);
        assert(rc_get("boot_session", value, sizeof value) && !strcmp(value, sessions[i]));
        assert(hups == ++pid1_before && bar_hups == bar_before);
    }
    assert(setting_dispatch(K_LEFT) && boot_session == 2 && setting_dispatch('\n'));
    assert(hups == ++pid1_before);
    on_rc("boot_session", NULL, NULL);
    assert(boot_session == 0 && rc_read(on_rc, NULL) == 0 && boot_session == 2);
    puts("PASS Start session: Boot row, Home default, Desktop/Gaming/Home cycle, and saved choice reload");

    /* Use the actual profile reader for inherited values and the user overlay. */
    mkp("machines");
    file_text("machines/power-test.conf", "power_button=\"poweroff\"\ngamepad_nav=\"0\"\n");
    file_text("rc.conf", "machine=\"power-test\"\n");
    read_rc_policy(RC_MACHINE, RC_POLICY_DEFAULTS);
    assert(rc_read(on_rc, NULL) == 0 && power_button == 3 && gamepad_nav == 0);
    show_category(CAT_POWER, 1);
    assert(setting_category(SR_POWER_BUTTON) == CAT_POWER && setting_spec(SR_POWER_BUTTON)->section == SS_POWER);
    selected = SR_POWER_BUTTON;
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "Power button") && strstr(line, "< Power off >"));
    assert(setting_dispatch('\n'));
    static const char *const pb_wires[] = { "ignore", "sleep", "lock", "ask", "poweroff" };
    for (int i = 0; i < 5; i++) {
        assert(setting_dispatch(K_RIGHT) && power_button == (3 + i + 1) % 5);
        assert(rc_get("power_button", value, sizeof value) && !strcmp(value, pb_wires[i]));
        assert(hups == ++pid1_before && bar_hups == bar_before);
    }
    assert(setting_dispatch(K_LEFT) && power_button == 2 && setting_dispatch('\n'));
    assert(hups == ++pid1_before);
    assert(rc_get("power_button", value, sizeof value) && !strcmp(value, "ask"));
    read_rc_policy(RC_MACHINE, RC_POLICY_DEFAULTS);
    assert(rc_read(on_rc, NULL) == 0 && power_button == 2 && gamepad_nav == 0);
    assert(rc_set("power_button", NULL) == 0 && rc_read(on_rc, NULL) == 0 && power_button == 3);
    file_text("rc.conf", "");
    read_rc_policy(RC_MACHINE, RC_POLICY_DEFAULTS);
    assert(rc_read(on_rc, NULL) == 0 && power_button == 0 && gamepad_nav == 1);
    puts("PASS Power button: Power Management row, sleep default, all 5 choices, machine default, user override, and reset");

    show_category(CAT_INPUT, 1);
    assert(setting_category(SR_GAMEPAD_NAV) == CAT_INPUT && setting_spec(SR_GAMEPAD_NAV)->section == SS_KEYBOARD);
    selected = SR_GAMEPAD_NAV;
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "Gamepad navigation") && strstr(line, "[ON ]"));
    assert(setting_dispatch('\n') && setting_dispatch(K_RIGHT));
    assert(gamepad_nav == 0 && hups == ++pid1_before && bar_hups == ++bar_before);
    assert(rc_get("gamepad_nav", value, sizeof value) && !strcmp(value, "0"));
    read_rc_policy(RC_MACHINE, RC_POLICY_DEFAULTS);
    assert(gamepad_nav == 1 && rc_read(on_rc, NULL) == 0 && gamepad_nav == 0);
    fail_rc = 1;
    assert(setting_dispatch(K_RIGHT));
    fail_rc = 0;
    assert(gamepad_nav == 0 && hups == pid1_before && bar_hups == bar_before && strstr(notice, "Cannot write"));
    assert(rc_get("gamepad_nav", value, sizeof value) && !strcmp(value, "0"));
    assert(setting_dispatch('\n'));
    file_text("rc.conf", "");
    read_rc_policy(RC_MACHINE, RC_POLICY_DEFAULTS);
    on_rc("boot_session", NULL, NULL);
    rc_file_fixture = 0;
    puts("PASS Gamepad navigation: Keyboard row, default on, saved off reload, and failed write without reload signals");
}

/* Software Update: how an update takes effect. Each row writes its choice as
 * a value (the default too) and tells process 1, which reads both. */
static void test_update_rows(void)
{
    int pid1_before = hups, bar_before = bar_hups;
    char value[16], line[512];
    rc_file_fixture = 1;
    file_text("rc.conf", "");
    on_rc("update_apply", NULL, NULL);
    on_rc("kernel_swap", NULL, NULL);
    assert(rc_read(on_rc, NULL) == 0 && update_apply == 0 && kernel_swap == 0);
    show_category(CAT_SOFTWARE, 1);
    assert(setting_category(SR_UPDATE_APPLY) == CAT_SOFTWARE && setting_spec(SR_UPDATE_APPLY)->section == SS_UPDATE);
    assert(setting_category(SR_KERNEL_SWAP) == CAT_SOFTWARE && setting_spec(SR_KERNEL_SWAP)->section == SS_UPDATE);
    assert(entry_of(SR_UPDATE_APPLY) >= 0 && entry_of(SR_UPDATE_APPLY) + 1 == entry_of(SR_KERNEL_SWAP));
    selected = SR_UPDATE_APPLY;
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "Updates take effect") && strstr(line, "< All by themselves >"));
    assert(setting_dispatch('\n'));
    static const char *const applies[] = { "services", "off", "all" };
    for (int i = 0; i < 3; i++) {
        assert(setting_dispatch(K_RIGHT) && update_apply == (i + 1) % 3);
        assert(rc_get("update_apply", value, sizeof value) && !strcmp(value, applies[i]));
        assert(hups == ++pid1_before && bar_hups == bar_before);
    }
    assert(strstr(notice, "Updates take effect by themselves"));
    assert(setting_dispatch(K_LEFT) && update_apply == 2 && strstr(notice, "Nothing restarts by itself"));
    assert(hups == ++pid1_before && setting_dispatch('\n'));
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "< Off (shown only) >"));
    puts("PASS Updates take effect: Software Update row, all by default, services and off written, process 1 told");

    selected = SR_KERNEL_SWAP;
    setting_render(selected, line, sizeof line);
    assert(strstr(line, "System restart for updates") && strstr(line, "< Fast switch (kexec) >"));
    assert(setting_dispatch('\n') && setting_dispatch(K_RIGHT) && kernel_swap == 1);
    assert(rc_get("kernel_swap", value, sizeof value) && !strcmp(value, "reboot") && strstr(notice, "through the firmware"));
    assert(hups == ++pid1_before && bar_hups == bar_before);
    assert(setting_dispatch(K_RIGHT) && kernel_swap == 0 && rc_get("kernel_swap", value, sizeof value) &&
           !strcmp(value, "kexec") && hups == ++pid1_before && setting_dispatch('\n'));
    puts("PASS System restart for updates: fast switch (kexec) by default, full restart written as reboot");

    /* Read back as process 1 reads them: an unknown or empty value is the default. */
    file_text("rc.conf", "update_apply=\"later\"\nkernel_swap=\"\"\n");
    assert(rc_read(on_rc, NULL) == 0 && update_apply == 0 && kernel_swap == 0);
    file_text("rc.conf", "update_apply=\"services\"\nkernel_swap=\"reboot\"\n");
    assert(rc_read(on_rc, NULL) == 0 && update_apply == 1 && kernel_swap == 1);
    file_text("rc.conf", "");
    on_rc("update_apply", NULL, NULL);
    on_rc("kernel_swap", NULL, NULL);
    rc_file_fixture = 0;
    puts("PASS update_apply and kernel_swap reload: written values kept, unknown or empty ones are the defaults");
}

static int periph_fixture_active;

static int fixture_periph_status(const char *state, const char *pid, struct periph_status *out)
{
    assert(!state && !pid && out);
    *out = (struct periph_status){ .active = periph_fixture_active };
    return periph_fixture_active;
}

static void test_peripheral_sharing(void)
{
    /* The service row restarts periphd through process 1 and refreshes the
     * Thunderbolt filter (its port); the share rows make the running periphd
     * reread them, so sharing turned off ends live exports at once. */
    static const struct {
        enum setting_id id;
        int *target;
        const char *key, *on, *off;
        int service;
    } toggles[] = {
        { SR_PERIPH_SVC, &periph_svc_on, "service_periph", "/usr/local/bin/locachy-net /usr/local/lib/locachy/periphd", NULL, 1 },
        { SR_PERIPH_HID, &periph_hid_mode, "periph_share_hid", "controllers", "off", 0 },
        { SR_PERIPH_CAM, &periph_cam_on, "periph_share_camera", "1", "0", 0 },
    };
    char value[128];
    int hups_before = hups, periphd_before = periphd_hups, forks_before = forks;
    mkp("proc/4245");
    file_text("proc/4245/comm", "periphd\n");
    rc_file_fixture = 1;
    rc_log[0] = '\0';
    file_text("rc.conf", "");
    assert(rc_read(on_rc, NULL) == 0 && !periph_svc_on && !periph_hid_mode && !periph_cam_on);
    assert(open_page("peripherals") && category == CAT_DEVICES && settings_focus != SETTINGS_CATEGORY && selected == SR_PERIPH_SVC);
    assert(SS_PERIPH == SS_PAIR + 1 && setting_sections[SS_PERIPH].category == CAT_DEVICES);
    assert(!strcmp(setting_sections[SS_PERIPH].title, "Peripheral Sharing"));
    int pair = entry_of(SR_PAIRED_DEVICES);
    assert(pair >= 0 && entry_of(SR_PERIPH_SVC) == pair + 3); /* E_GAP and section heading in between. */
    for (size_t i = 0; i < sizeof toggles / sizeof *toggles; i++) {
        const char *key = toggles[i].key;
        int *target = toggles[i].target;
        selected = toggles[i].id;
        assert(setting_category(selected) == CAT_DEVICES && setting_spec(selected)->section == SS_PERIPH);
        assert(entry_of(selected) == pair + 3 + (int)i);
        int service = toggles[i].service;
        assert(setting_dispatch('\n') && setting_dispatch(K_RIGHT));
        assert(*target == 1 && hups == (hups_before += service) && periphd_hups == (periphd_before += !service));
        assert(forks == (forks_before += service)); /* the tb-sync job */
        assert(rc_get(key, value, sizeof value) && !strcmp(value, toggles[i].on));
        on_rc(key, NULL, NULL);
        assert(*target == 0 && rc_read(on_rc, NULL) == 0 && *target == 1);
        assert(setting_dispatch(K_LEFT) && setting_dispatch('\n'));
        assert(*target == 0 && hups == (hups_before += service) && periphd_hups == (periphd_before += !service));
        assert(forks == (forks_before += service));
        if (toggles[i].off) {
            assert(rc_get(key, value, sizeof value) && !strcmp(value, toggles[i].off));
            on_rc(key, toggles[i].on, NULL);
            assert(*target == 1 && rc_read(on_rc, NULL) == 0 && *target == 0);
        } else {
            assert(!rc_get(key, value, sizeof value));
            on_rc(key, NULL, NULL);
            assert(rc_read(on_rc, NULL) == 0 && *target == 0);
        }
    }
    assert(entry_of(SR_PERIPH_MANAGE) == pair + 6 && setting_category(SR_PERIPH_MANAGE) == CAT_DEVICES);
    assert(setting_spec(SR_PERIPH_MANAGE)->section == SS_PERIPH && setting_spec(SR_PERIPH_MANAGE)->kind == SK_SUBPAGE);
    periph_fixture_active = 1;
    assert(open_page("peripherals") && category == CAT_DEVICES && settings_focus != SETTINGS_CATEGORY && selected == SR_PERIPH_MANAGE);
    periph_fixture_active = 0;
    file_text("rc.conf", "");
    rc_file_fixture = 0;
    puts("PASS Peripheral sharing: Connected Devices rows, default off, persisted choices and SIGHUP, idle and active deep links");

    int page_before = settings_page;
    settings_page = 1;
    nkeys = keypos = 0;
    press('R', KEYS_SHIFT, NULL); press('q', 0, NULL);
    assert(setting_dispatch('\n') && keypos == nkeys && !closing);
    assert(!strcmp(periph_commands, "status;sessions;list;status;sessions;list;"));
    assert(canvas_has("Peripheral sharing output") && canvas_has("idle") &&
           canvas_has("No entries returned.") && canvas_has("hid hid-0 Gamepad"));
    periph_commands[0] = '\0';
    nkeys = keypos = 0;
    press('S', KEYS_SHIFT, NULL); press(27, 0, NULL);
    assert(setting_dispatch('\n') && keypos == nkeys && !closing);
    assert(!strcmp(periph_commands, "status;sessions;list;stop-all;status;sessions;list;"));
    assert(canvas_has("Command exited with status 1.") && canvas_has("Permission denied"));
    periph_commands[0] = '\0';
    nkeys = keypos = 0;
    press('q' & 0x1f, KEYS_CTRL, NULL);
    assert(setting_dispatch('\n') && keypos == nkeys && closing);
    closing = 0;
    settings_page = page_before;
    puts("PASS Peripheral sharing pane: refresh, stop command and failure, Esc/q back, Ctrl+Q quit");
}

int main(int argc, char **argv)
{
    int generated = argc == 5 && strcmp(argv[1], "--fixture-dir") == 0 && strcmp(argv[3], "--place") == 0;
    assert(generated || argc == 2);
    snprintf(root, sizeof root, "%s", argv[generated ? 2 : 1]);
    assert(root[0] == '/');
    snprintf(aur_providers_path, sizeof aur_providers_path, "%s/aur-providers.conf", root);
    const char *slash = strrchr(__FILE__, '/');
    snprintf(modules_json, sizeof modules_json, "%.*s/../link/modules.json", slash ? (int)(slash - __FILE__) : 1,
             slash ? __FILE__ : ".");
    char battery_sysfs[1400];
    snprintf(battery_sysfs, sizeof battery_sysfs, "%s/sys/class/power_supply", root);
    assert(setenv("LOCACHY_POWER_SUPPLY_DIR", battery_sysfs, 1) == 0);
    prepare();
    jobs_double_hook = submit_hook;
    if (generated) {
        int place = monitor_place_from_name(argv[4]);
        assert(place <= MONITOR_BELOW && !strcmp(places[place], argv[4]));
        snprintf(snapshot, sizeof snapshot, "%s", argv[4]);
        enter_direction(place);
        load_monitors();
        assert(monitors[monitor_index("HEADLESS-2")].place == place);
        check_geometry(place);
        printf("PASS UI generated %s/monitors.conf (%s)\n", root, argv[4]);
        return 0;
    }
    for (int p = MONITOR_RIGHT; p <= MONITOR_BELOW; p++) {
        snprintf(snapshot, sizeof snapshot, "%s", places[p]);
        enter_direction(p);
        load_monitors();
        assert(monitors[monitor_index("HEADLESS-2")].place == p);
        check_geometry(p);
    }
    int frame_before = frames;
    keys[0] = 27; nkeys = 1; keypos = 0;
    selected = SR_ARRANGE;
    assert(setting_dispatch('\n') && frames > frame_before);
    assert(arrangement_button == MONITOR_BELOW && canvas_has("Below of HEADLESS-1"));
    puts("PASS key entry, four direction buttons, saved reload, reopen and fractional geometry");
    int b = monitor_index("HEADLESS-2");
    int previous = monitors[b].place;
    assert(canvas_has("[Below]"));
    int highlighted = 0;
    for (int y = 0; y < test_rows; y++) for (int x = 0; x < test_cols; x++)
        highlighted += colors[y][x] == ACCENT;
    assert(highlighted > 100);
    for (int failure = 0; failure < 3; failure++) {
        fail_open = failure == 0; fail_close = failure == 1; fail_rename = failure == 2;
        enter_direction(MONITOR_RIGHT);
        assert(monitors[b].place == previous && strstr(notice, "Cannot save"));
        fail_open = fail_close = fail_rename = 0;
        load_monitors();
        assert(monitors[monitor_index("HEADLESS-2")].place == previous);
    }
    puts("PASS open, close and rename failures preserve configuration and in-memory placement");
    arrangement_selected = b;
    arrangement_button = MONITOR_LEFT;
    arrangement_draw();
    mouse = arrangement_mouse_at(ARRANGEMENT_PRESET + MONITOR_LEFT);
    nkeys = 2; keypos = 0; keys[0] = -2; keys[1] = 27;
    selected = SR_ARRANGE;
    assert(setting_dispatch('\n'));
    load_monitors();
    assert(monitors[monitor_index("HEADLESS-2")].place == MONITOR_LEFT);
    assert(!canvas_has("+")); /* the screen draws the cursor, not the page */
    struct monitor_rect hit_rects[MAX_MONITORS];
    int hit_indices[MAX_MONITORS], hit_n = arrangement_rects(hit_rects, hit_indices);
    arrangement_selected = monitor_index("HEADLESS-2");
    arrangement_draw();
    struct pointer_event select_event = arrangement_mouse_at(ARRANGEMENT_MONITOR + arrangement_selected);
    arrangement_selected = monitor_anchor();
    arrangement_pointer(&select_event);
    assert(arrangement_selected == monitor_index("HEADLESS-2") && hit_n == 2);
    select_event.pressed = 0;
    arrangement_pointer(&select_event);
    assert(arrangement_drag < 0);
    puts("PASS synthetic pointer clicks through live loop, screen-box selection and visible pointer");
    arrangement_selected = monitor_index("HEADLESS-2");
    arrangement_draw();
    select_event = arrangement_mouse_at(ARRANGEMENT_MONITOR + arrangement_selected);
    struct pointer_event drag_press = select_event;
    struct monitor before_drag[MAX_MONITORS];
    memcpy(before_drag, monitors, sizeof before_drag);
    arrangement_pointer(&select_event);
    assert(arrangement_drag == arrangement_selected);
    int original_x = monitors[arrangement_selected].x, original_y = monitors[arrangement_selected].y;
    select_event.button = 0; select_event.pressed = 0;
    select_event.col += 1; select_event.row += 6;
    arrangement_pointer(&select_event);
    /* Down, beyond the snapping distance; still touching the other screen. */
    assert(monitors[arrangement_selected].x == original_x &&
           monitors[arrangement_selected].y > original_y + ARRANGEMENT_SNAP);
    int moving_monitor = arrangement_selected, moving_preset = arrangement_button;
    struct pointer_event lost_focus = select_event;
    lost_focus.button = BTN_RIGHT;
    lost_focus.cancelled = 1;
    assert(!arrangement_pointer(&lost_focus) && arrangement_drag == moving_monitor);
    lost_focus.button = BTN_LEFT;
    assert(arrangement_pointer(&lost_focus) && arrangement_drag < 0 && !arrangement_drag_moved);
    assert(arrangement_selected == moving_monitor && arrangement_button == moving_preset);
    assert(memcmp(monitors, before_drag, sizeof before_drag) == 0);
    assert(!arrangement_pointer(&(struct pointer_event){ .col = -1, .row = -1 }));
    load_monitors();
    assert(memcmp(monitors, before_drag, sizeof before_drag) == 0);
    puts("PASS monitor arrangement focus loss rolls back preview geometry without saving");

    arrangement_draw();
    assert(arrangement_pointer(&drag_press) && arrangement_drag == moving_monitor);
    arrangement_pointer(&select_event);
    int saved_x = monitors[arrangement_selected].x, saved_y = monitors[arrangement_selected].y;
    select_event.button = BTN_LEFT;
    arrangement_pointer(&select_event);
    assert(arrangement_drag < 0);
    load_monitors();
    b = monitor_index("HEADLESS-2");
    assert(monitors[b].has_position && monitors[b].x == saved_x && monitors[b].y == saved_y);
    arrangement_selected = b;
    fail_open = 1;
    arrangement_edit_position(0, 10, -10);
    fail_open = 0;
    assert(monitors[b].x == saved_x && monitors[b].y == saved_y);
    file_text("monitors.conf", "HEADLESS-1=origin,1280x720,1.25,0,0\nHEADLESS-2=left,1280x720,1.5,-853,-120\n");
    load_monitors();
    b = monitor_index("HEADLESS-2");
    assert(monitors[b].has_position && monitors[b].x == -853 && monitors[b].y == -120);
    file_text("monitors.conf", "HEADLESS-1=origin,1280x720,1.25\nHEADLESS-2=left,1280x720,1.5\n");
    load_monitors();
    arrangement_selected = monitor_index("HEADLESS-2");
    puts("PASS monitor drag saves independent XY, negative positions persist and failed moves roll back");
    /* Snapping as kscreen's: two screens always touch (the nearer side, then
     * edges or centres within 80 lined up); only a corner keeps the screen
     * where it was; with more screens, edges near a neighbour meet or line up. */
    {
        struct monitor_rect two[2] = { { .name = "A", .width = 1024, .height = 576 },
                                       { .name = "B", .width = 853, .height = 480, .x = -853 } };
        int x = -900, y = 300;
        arrangement_snap(two, 2, 1, -853, 0, &x, &y);
        assert(x == -853 && y == 300);
        x = -900; y = -30;
        arrangement_snap(two, 2, 1, -853, 0, &x, &y);
        assert(x == -853 && y == 0); /* tops */
        x = -900; y = 30;
        arrangement_snap(two, 2, 1, -853, 0, &x, &y);
        assert(x == -853 && y == 96); /* bottoms, tried first */
        struct monitor_rect tall[2] = { { .name = "A", .width = 1920, .height = 1080 },
                                        { .name = "B", .width = 800, .height = 480, .x = -800 } };
        x = -850; y = 330;
        arrangement_snap(tall, 2, 1, -800, 0, &x, &y);
        assert(x == -800 && y == 300); /* centres */
        x = 100; y = 600;
        arrangement_snap(two, 2, 1, -853, 0, &x, &y);
        assert(x == 171 && y == 576); /* below, right edges lined up */
        x = -2000; y = 2000;
        arrangement_snap(two, 2, 1, -853, 0, &x, &y);
        assert(x == -853 && y == 0);
        struct monitor_rect three[3] = { { .name = "A", .width = 1024, .height = 576 },
                                         { .name = "B", .width = 1920, .height = 1080, .x = 1024 },
                                         { .name = "C", .width = 800, .height = 600, .x = 5000, .y = 5000 } };
        x = 3000; y = 20;
        arrangement_snap(three, 3, 2, 5000, 5000, &x, &y);
        assert(x == 2944 && y == 0); /* right of B, tops lined up */
        x = 4000; y = 2000;
        arrangement_snap(three, 3, 2, 5000, 5000, &x, &y);
        assert(x == 4000 && y == 2000); /* far from all: free */
    }
    puts("PASS dragging snaps as KDE's display settings: two screens touch, edges meet and line up within 80");
    keys[0] = K_DOWN; keys[1] = 0; keys[2] = 27; nkeys = 3; keypos = 0;
    arrange_screens();
    assert(arrangement_selected == monitor_anchor());
    puts("PASS origin selection survives the arrangement page refresh");
    /* The window's close in its X,Y question: the question is cancelled, and the view leaves at once. */
    closing = 0;
    nkeys = keypos = 0;
    keys[nkeys++] = 'p';
    keys[nkeys++] = K_CLOSE;
    arrange_screens();
    assert(closing && closing && keypos == nkeys);
    closing = 0;
    puts("PASS arrange screens: the window's close in its X,Y question leaves the view at once");
    /* The main page: a click selects a row, on its value it changes it, the
     * wheel moves; a double click is Enter only where Enter acts. */
    refresh_keyboards();
    int scale_slot = nmonitors - 1;
    while (scale_slot >= 0 && !monitors[scale_slot].connected) scale_slot--;
    assert(scale_slot >= 0);
    int scale_item = fixture_row(SR_MONITOR_SCALE, scale_slot);
    assert(scale_item > 0);
    settings_page = 1;
    selected = scale_item; /* the page of its category: Input & Output */
    settings_focus = SETTINGS_ROW;
    draw();
    assert(category == CAT_INPUT && canvas_has("Display & Monitor") && canvas_has("Mouse & Touchpad"));
    int phys = item_row(scale_item);
    selected = SR_BRI;
    mouse = (struct pointer_event){ .col = text_x() + 3, .row = phys, .button = BTN_LEFT, .pressed = 1, .clicks = 1 };
    double scale_before = monitors[setting_ref(scale_item)->slot].scale;
    assert(fixture_settings_pointer() == -1 && selected == scale_item && settings_focus != SETTINGS_EDIT);
    mouse.col = text_x() + 43; /* (text and windows) */
    selected = SR_BRI;
    assert(fixture_settings_pointer() == -1 && selected == scale_item && settings_focus != SETTINGS_EDIT);
    mouse.col = screen_cols() - 1; /* blank past the hint */
    assert(fixture_settings_pointer() == -1 && settings_focus != SETTINGS_EDIT);
    assert(monitors[setting_ref(scale_item)->slot].scale == scale_before);
    mouse.col = text_x() + 38;
    assert(fixture_settings_pointer() == K_RIGHT);
    mouse.col = text_x() + 33;
    assert(fixture_settings_pointer() == K_LEFT);
    mouse.clicks = 2;
    assert(fixture_settings_pointer() == K_LEFT); /* not Enter: Enter here would leave */
    mouse = (struct pointer_event){ .col = text_x() + 3, .row = item_row(SR_ARRANGE),
                                    .button = BTN_LEFT, .pressed = 1, .clicks = 2 };
    assert(fixture_settings_pointer() == '\n' && selected == SR_ARRANGE);
    mouse = (struct pointer_event){ .col = text_x() + 3, .row = item_row(SR_ARRANGE), .wheel = -2 };
    assert(fixture_settings_pointer() == -1);
    int arranged = entry_of(SR_ARRANGE), advanced = 0;
    for (int k = arranged + 1; k <= entry_of(selected); k++) advanced += entries[k].idx >= 0;
    assert(advanced == 2);
    mouse = (struct pointer_event){ .col = 5, .row = 7 }; /* a motion */
    assert(fixture_settings_pointer() == 0);
    test_cols = 48;
    draw();
    assert(!settings_ui.layout.sidebar.cols && canvas_has("[Esc: back]"));
    mouse = (struct pointer_event){ .col = 3, .row = screen_rows() - 1,
                                    .button = BTN_LEFT, .pressed = 1, .clicks = 1 };
    assert(fixture_settings_pointer() == 27 && setting_dispatch(27) && settings_focus == SETTINGS_CATEGORY);
    test_cols = 100;
    draw();
    puts("PASS settings clicks: labels, hints and blank space only select; controls change; double click enters; "
         "wheel moves; narrow page has Back");
    /* The sidebar: every setting is in exactly one category; a click on a
     * category opens its page; keys go to the sidebar or the page. */
    fixture_unique_rows();
    mouse = (struct pointer_event){ .col = 1, .row = sidebar_row(CAT_SYSTEM), .button = BTN_LEFT, .pressed = 1,
                                    .clicks = 1 };
    assert(fixture_settings_pointer() == -1 && category == CAT_SYSTEM && settings_focus != SETTINGS_CATEGORY && selected == SR_HOST);
    draw();
    assert(canvas_has("About This System") && canvas_has("Hostname") && !canvas_has("Mouse & Touchpad"));
    assert(colors[sidebar_row(CAT_SYSTEM)][1] != colors[sidebar_row(CAT_INPUT)][1]); /* selected category is marked */
    /* Clicking a sidebar visual separator row does nothing. */
    assert(sidebar_row(CAT_NETWORK) == sidebar_row(CAT_POWER) + 2);
    assert(sidebar_cat_at(sidebar_row(CAT_NETWORK) - 1) == -1);
    mouse = (struct pointer_event){ .col = 1, .row = sidebar_row(CAT_NETWORK) - 1, .button = BTN_LEFT, .pressed = 1,
                                    .clicks = 1 };
    assert(fixture_settings_pointer() == 0 && category == CAT_SYSTEM && settings_focus != SETTINGS_CATEGORY && selected == SR_HOST);
    /* Short screen (< 21 rows): sidebar omits gaps and maps every category consecutively. */
    test_rows = 18;
    draw();
    assert(page_rows() < NCATS + 5 && sidebar_row(0) == PAGE_TOP);
    for (int c = 0; c < NCATS; c++) {
        if (c > 0) assert(sidebar_row(c) == sidebar_row(c - 1) + 1);
        assert(sidebar_cat_at(sidebar_row(c)) == c);
    }
    assert(sidebar_cat_at(sidebar_row(NCATS - 1) + 1) == -1);
    /* Tall screen (>= 24 rows): sidebar inserts all 5 group gaps and round-trips every category. */
    test_rows = 24;
    draw();
    assert(page_rows() >= NCATS + 5 && sidebar_row(0) == PAGE_TOP);
    assert(sidebar_row(NCATS - 1) - sidebar_row(0) == NCATS - 1 + 5);
    for (int c = 0; c < NCATS; c++) {
        assert(sidebar_cat_at(sidebar_row(c)) == c);
        if (c == CAT_NETWORK || c == CAT_COMPUTE || c == CAT_APPEARANCE || c == CAT_USERS || c == CAT_SOFTWARE) assert(sidebar_cat_at(sidebar_row(c) - 1) == -1);
    }
    test_rows = 35;
    draw();
    settings_focus = SETTINGS_CATEGORY;
    settings_input(&settings_ui, &(const struct ui_input){ .key = K_UP }, NULL);
    assert(category == CAT_SOFTWARE && settings_focus == SETTINGS_CATEGORY && selected == SR_UPD);
    draw();
    assert(colors[sidebar_row(CAT_SOFTWARE)][1] == ACCENT && canvas_has("Software Update") &&
           canvas_has("Software Sources"));
    settings_input(&settings_ui, &(const struct ui_input){ .key = '\n' }, NULL);
    assert(settings_focus != SETTINGS_CATEGORY);
    show_category(CAT_TIME, 1);
    assert(selected == SR_LANG);
    page_move(1);
    assert(selected == SR_TZ);
    page_move(100);
    assert(selected == SR_CLOCK);
    page_move(-100);
    assert(selected == SR_LANG);
    /* / : every category's settings with the text, under "Category: Group". */
    fixture_search("bluetooth");
    assert(first_setting() == SR_BT && entry_of(SR_BT_DEVICES) >= 0 && entry_of(SR_TS) < 0);
    assert(entries[0].idx == E_TITLE && strstr(entries[0].text, "Connected Devices: Bluetooth"));
    fixture_search("MAC on");
    assert(first_setting() == (nnets ? fixture_row(SR_NW, 0) : SR_MAC_DEFAULT)); /* a saved network's, else new networks' */
    search[0] = '\0';
    selected = SR_FC_CAMERA;
    draw();
    assert(category == CAT_USERS && item_row(SR_FC_CAMERA) >= PAGE_TOP && canvas_has("Camera for faces"));
    load_repos(); /* as settings starts: locachy-repos status, above */
    for (int c = 0; c < NCATS; c++) { /* each page as it is shown: ROOT/page-N.txt */
        snprintf(snapshot, sizeof snapshot, "page-%d", c);
        show_category(c, c % 2);
        draw();
        /* No page names a CPU level or architecture: none is chosen in settings. */
        for (int k = 0; k < nentries; k++) {
            assert(!strstr(entries[k].text, "x86-64") && !strstr(entries[k].text, "znver"));
        }
        assert(!canvas_has("x86-64") && !canvas_has("znver"));
    }
    snapshot[0] = '\0';
    /* The Security page: the TPM, Secure Boot and fwupd's Host Security ID,
     * asked of fwupdmgr once, when the page is first shown. */
    assert(!strcmp(hsi_summary, "fwupd is not installed"));
    fake_fwupd = 1;
    hsi_loaded = fwupd_asked = 0;
    show_category(CAT_TIME, 1);
    show_category(CAT_SECURITY, 1);
    show_category(CAT_TIME, 1);
    show_category(CAT_SECURITY, 1);
    draw();
    assert(fwupd_asked == 1 && !strcmp(hsi_summary, "HSI:1 (v2.0.16)"));
    assert(canvas_has("TPM disk auto-unlock") && canvas_has("Secure Boot") && canvas_has("Host security (fwupd)") &&
           canvas_has("HSI:1 (v2.0.16)"));
    fake_fwupd = 0;
    /* The TPM and Secure Boot rows from locachy-tpm status: TPM 1.2 as the
     * VM's swtpm 1.2 gave it (bound by locachy-tpm, then cleared), TPM 2.0
     * bound to this computer's Secure Boot keys, and a binding waiting. */
    static const char tpm12_bound[] =
        "{\"tpm_version\": 1, \"tpm_device\": \"/dev/tpm0\", \"tpm_active\": true, \"secure_boot\": false, "
        "\"setup_mode\": true, \"own_keys\": false, \"secure_boot_own\": false, \"own_keys_in_db\": false, "
        "\"bound_own_keys\": false, \"pending\": false, \"luks_devices\": [\"/dev/sda3\", \"/dev/sda2\"], "
        "\"enrolled\": {\"/dev/sda3\": [{\"type\": \"locachy-tpm12\", \"pcrs\": [0], \"signed_pcrs\": []}], "
        "\"/dev/sda2\": [{\"type\": \"locachy-tpm12\", \"pcrs\": [0], \"signed_pcrs\": []}]}}";
    static const char tpm12_cleared[] =
        "{\"tpm_version\": 1, \"tpm_device\": \"/dev/tpm0\", \"tpm_active\": true, \"secure_boot\": false, "
        "\"setup_mode\": true, \"own_keys\": false, \"secure_boot_own\": false, \"own_keys_in_db\": false, "
        "\"bound_own_keys\": false, \"pending\": false, \"luks_devices\": [\"/dev/sda3\", \"/dev/sda2\"], "
        "\"enrolled\": {\"/dev/sda3\": [], \"/dev/sda2\": []}}";
    static const char tpm12_off[] =
        "{\"tpm_version\": 1, \"tpm_device\": \"/dev/tpm0\", \"tpm_active\": false, \"secure_boot\": null, "
        "\"setup_mode\": false, \"own_keys\": false, \"secure_boot_own\": false, \"own_keys_in_db\": false, "
        "\"bound_own_keys\": false, \"pending\": false, \"luks_devices\": [\"/dev/sda3\"], "
        "\"enrolled\": {\"/dev/sda3\": []}}";
    static const char tpm2_own[] =
        "{\"tpm_version\": 2, \"tpm_device\": \"/dev/tpm0\", \"tpm_active\": true, \"secure_boot\": true, "
        "\"setup_mode\": false, \"own_keys\": true, \"secure_boot_own\": true, \"own_keys_in_db\": true, "
        "\"bound_own_keys\": true, \"pending\": false, \"luks_devices\": [\"/dev/sda3\", \"/dev/sda2\"], "
        "\"enrolled\": {\"/dev/sda3\": [{\"type\": \"systemd-tpm2\", \"pcrs\": [7], \"signed_pcrs\": [11]}], "
        "\"/dev/sda2\": [{\"type\": \"systemd-tpm2\", \"pcrs\": [7], \"signed_pcrs\": [11]}]}}";
    static const char tpm2_pending[] =
        "{\"tpm_version\": 2, \"tpm_device\": \"/dev/tpm0\", \"tpm_active\": true, \"secure_boot\": false, "
        "\"setup_mode\": false, \"own_keys\": true, \"secure_boot_own\": false, \"own_keys_in_db\": true, "
        "\"bound_own_keys\": false, \"pending\": true, \"luks_devices\": [\"/dev/sda3\"], "
        "\"enrolled\": {\"/dev/sda3\": [{\"type\": \"systemd-tpm2\", \"pcrs\": [0, 7], \"signed_pcrs\": []}]}}";
    /* Firmware that measures nothing: not offered; what is bound stays shown as bound. */
    static const char tpm2_refused[] =
        "{\"tpm_version\": 2, \"tpm_active\": true, \"refused\": \"PCR 7 of the TPM shows no measurement\", "
        "\"luks_devices\": [\"/dev/sda3\"], \"enrolled\": {\"/dev/sda3\": []}}";
    static const char tpm2_refused_bound[] =
        "{\"tpm_version\": 2, \"tpm_active\": true, \"refused\": \"PCR 7 of the TPM shows no measurement\", "
        "\"luks_devices\": [\"/dev/sda3\"], "
        "\"enrolled\": {\"/dev/sda3\": [{\"type\": \"systemd-tpm2\", \"pcrs\": [0, 7], \"signed_pcrs\": []}]}}";
    /* Cut off (a status killed mid-answer): nothing of it counts. */
    static const char tpm2_cut[] =
        "{\"tpm_version\": 2, \"tpm_device\": \"/dev/tpm0\", \"tpm_active\": true, \"secure_boot\": true, "
        "\"setup_mode\": false, \"secure_boot_own\": true, \"luks_devices\": [\"/dev/sda3\"], "
        "\"enrolled\": {\"/dev/sda3\": [{\"type\": \"systemd-tpm2\"";
    const struct { const char *status, *tpm, *sb; int bound; } tpm_rows[] = {
        { tpm12_bound, "TPM 1.2 bound (Delete: unbind)", "setup mode (Enter: enroll this computer's keys)", 1 },
        { tpm12_cleared, "TPM 1.2 (Enter: bind auto-unlock)", "setup mode (Enter: enroll this computer's keys)", 0 },
        { tpm12_off, "TPM 1.2 disabled in BIOS", "off", 0 },
        { tpm2_own, "TPM 2.0 bound to this computer's Secure Boot keys (Delete: unbind)",
          "on, with this computer's own keys", 1 },
        { tpm2_pending, "bound at the next start with Secure Boot on this computer's keys", "off", 1 },
        { tpm2_refused, "no: the firmware does not record in the TPM what it starts", "off", 0 },
        { tpm2_refused_bound, "TPM 2.0 bound (Delete: unbind)", "off", 1 },
        { tpm2_cut, "-", "-", 0 },
    };
    for (size_t i = 0; i < sizeof tpm_rows / sizeof tpm_rows[0]; i++) {
        fake_tpm_status = tpm_rows[i].status;
        load_tpm_status();
        if (strcmp(tpm_summary, tpm_rows[i].tpm) || strcmp(sb_summary, tpm_rows[i].sb) || tpm_bound != tpm_rows[i].bound) {
            fprintf(stderr, "tpm row %zu: [%s] [%s] %d\n", i, tpm_summary, sb_summary, tpm_bound);
        }
        assert(!strcmp(tpm_summary, tpm_rows[i].tpm) && !strcmp(sb_summary, tpm_rows[i].sb));
        assert(tpm_bound == tpm_rows[i].bound);
    }
    fake_tpm_status = tpm12_bound;
    load_tpm_status();
    show_category(CAT_TIME, 1);
    show_category(CAT_SECURITY, 1);
    draw();
    assert(canvas_has("TPM 1.2 bound (Delete: unbind)"));
    fake_tpm_status = NULL;
    load_tpm_status();
    tpm_bound = 0;
    settings_page = 0;
    puts("PASS sidebar categories hold every setting once; a click opens a page; Up/Down go through the "
         "categories, Enter into the page; the page moves within its settings; / finds across categories");
    test_cols = 24; test_rows = 10;
    snapshot[0] = '\0';
    arrangement_draw();
    test_cols = 100; test_rows = 35;
    puts("PASS narrow and short screen keeps every button and back action visible");
    connector("HEADLESS-2", "disconnected\n", "1280x720\n");
    load_monitors();
    arrangement_selected = monitor_index("HEADLESS-2");
    arrangement_button = MONITOR_BELOW;
    arrangement_apply();
    assert(monitors[arrangement_selected].place == MONITOR_LEFT);
    arrangement_selected = monitor_anchor();
    arrangement_apply();
    assert(monitors[arrangement_selected].place == MONITOR_ORIGIN);
    arrangement_selected = -1; arrangement_select(1); arrangement_draw();
    assert(arrangement_selected == monitor_anchor() && canvas_has("Selected:"));
    keys[0] = '\n'; keys[1] = 27; nkeys = 2; keypos = 0;
    selected = SR_ARRANGE;
    assert(setting_dispatch('\n'));
    puts("PASS disconnected and origin protection; single screen page opens and returns");
    connector("HEADLESS-1", "disconnected\n", "1280x720\n");
    load_monitors();
    arrangement_selected = -1; arrangement_draw();
    assert(canvas_has("No screens connected"));
    connector("HEADLESS-1", "connected\n", "1280x720\n");
    connector("HEADLESS-2", "connected\n", "1280x720\n");
    connector("HEADLESS-3", "connected\n", "1920x1080\n");
    file_text("monitors.conf", "HEADLESS-1=origin,1280x720,1.25\nHEADLESS-3=right,1920x1080,1\nHEADLESS-2=right,1280x720,1.5\n");
    load_monitors();
    struct monitor_rect rects[MAX_MONITORS];
    int indices[MAX_MONITORS], n = arrangement_rects(rects, indices);
    int first = -1, second = -1;
    for (int i = 0; i < n; i++) {
        if (!strcmp(rects[i].name, "HEADLESS-2")) first = i;
        if (!strcmp(rects[i].name, "HEADLESS-3")) second = i;
    }
    assert(first >= 0 && second >= 0 && rects[second].x == rects[first].x + rects[first].width);
    char names[MAX_MONITORS][32];
    for (int i = 0; i < n; i++) {
        snprintf(names[i], sizeof names[i], "%s", rects[i].name);
        rects[i].name = names[i];
    }
    struct monitor swap = monitors[0]; monitors[0] = monitors[2]; monitors[2] = swap;
    struct monitor_rect reordered[MAX_MONITORS];
    int reordered_indices[MAX_MONITORS];
    assert(arrangement_rects(reordered, reordered_indices) == n);
    for (int i = 0; i < n; i++) for (int j = 0; j < n; j++) if (!strcmp(rects[i].name, reordered[j].name))
        assert(rects[i].x == reordered[j].x && rects[i].y == reordered[j].y);
    puts("PASS no-screen state and stable three-screen layout independent of discovery order");
    file_text("monitors.conf", "HEADLESS-3=right,1920x1080,1\nHEADLESS-2=right,1280x720,1.5\n");
    load_monitors();
    assert(!strcmp(monitors[monitor_anchor()].name, "HEADLESS-1"));
    assert(save_monitors(0) == 0);
    load_monitors();
    assert(monitors[monitor_index("HEADLESS-1")].place == MONITOR_ORIGIN);
    puts("PASS no-internal-screen fallback origin is persisted");
    file_text("monitors.conf", "HEADLESS-1=origin,1280x720,1.25\nHEADLESS-2=right,1280x720,1.5\nHEADLESS-3=above,1920x1080,1\n");
    load_monitors();
    n = arrangement_rects(rects, indices);
    for (int i = 0; i < n; i++) if (!strcmp(rects[i].name, "HEADLESS-3"))
        assert(rects[i].width == 1920 && rects[i].height == 1080 && rects[i].y == 0);
    puts("PASS mixed native resolutions in shared logical geometry");
    file_text("monitors.conf", "HEADLESS-1=origin,1280x720,1.25\nHEADLESS-2=left,1280x720,1.5\nHEADLESS-3=above,1920x1080,1\n");
    load_monitors();
    assert(save_monitors(0) == 0);
    connector("HEADLESS-1", "disconnected\n", "1280x720\n");
    load_monitors();
    monitors[monitor_index("HEADLESS-2")].scale = 1.75;
    assert(save_monitors(0) == 0);
    connector("HEADLESS-1", "connected\n", "1280x720\n");
    load_monitors();
    assert(monitors[monitor_index("HEADLESS-2")].place == MONITOR_LEFT &&
           monitors[monitor_index("HEADLESS-2")].scale == 1.5);
    connector("HEADLESS-1", "disconnected\n", "1280x720\n");
    assert(save_monitors(0) < 0); /* stale form cannot save another topology */
    connector("HEADLESS-1", "connected\n", "1280x720\n");
    load_monitors();
    puts("PASS settings saves each connected set independently; cable races do not save an incomplete topology");
    refresh_keyboards();
    int h1 = monitor_index("HEADLESS-1"), scale_row = fixture_row(SR_MONITOR_SCALE, h1);
    assert(scale_row >= 0 && monitors[h1].scale == 1.25);
    selected = scale_row;
    int before_rescales = rescales;
    fixture_commit(+1);
    assert(rescales == before_rescales + 1 && strstr(notice, "Saved"));
    load_monitors();
    assert(monitors[monitor_index("HEADLESS-1")].scale == 1.5);
    fail_rename = 1;
    fixture_commit(+1);
    fail_rename = 0;
    assert(rescales == before_rescales + 1 && strstr(notice, "Cannot save"));
    load_monitors();
    assert(monitors[monitor_index("HEADLESS-1")].scale == 1.5);
    puts("PASS a saved scale resizes this screen's text at once; a failed save does not");
    connector("DP-3", "connected\n", "2560x1600\n");
    file_text("monitors.conf", "HEADLESS-2=right,1280x720,1.5\n");
    load_monitors();
    assert(!strcmp(monitors[monitor_anchor()].name, "DP-3"));
    assert(save_monitors(0) == 0);
    load_monitors();
    assert(monitors[monitor_index("DP-3")].place == MONITOR_ORIGIN);
    refresh_keyboards();
    test_rows = 10;
    settings_page = 1;
    int last = nmonitors - 1;
    while (last >= 0 && !monitors[last].connected) last--;
    assert(last >= 0);
    selected = fixture_row(SR_MONITOR_SCALE, last);
    draw();
    int physical_row = item_row(selected);
    assert(physical_row >= 2 && physical_row < test_rows - 2 && page_scroll > 0);
    selected = SR_POINTER;
    draw();
    assert(page_scroll == 0 && item_row(SR_POINTER) == PAGE_TOP + 1); /* under its group's title */
    settings_page = 0;
    test_rows = 35;
    puts("PASS internal-screen anchor preference and main-page selected-row scrolling");
    /* The labwc configuration: touch screens and pens on the internal screen. */
    char rendered[128];
    const char *mapping = "    <mapToOutput></mapToOutput>\n";
    labwc_written(mapping, rendered, sizeof rendered);
    assert(!strcmp(rendered, "    <mapToOutput>DP-3</mapToOutput>\n"));
    connector("DP-3", "disconnected\n", "2560x1600\n");
    load_monitors();
    labwc_written(mapping, rendered, sizeof rendered);
    assert(!rendered[0]);
    connector("HEADLESS-2", "disconnected\n", "1280x720\n");
    connector("HEADLESS-3", "disconnected\n", "1920x1080\n");
    load_monitors();
    labwc_written("    <mapToOutput></mapToOutput>\n  <touch>\n", rendered, sizeof rendered);
    assert(!strcmp(rendered, "    <mapToOutput>HEADLESS-1</mapToOutput>\n  <touch>\n"));
    puts("PASS labwc maps touch screens and pens to the internal screen, else the only one, else all");
    /* The terminal keys: a keybind each in labwc's names (base/key-action.c's
     * keys_to_labwc: a media key too; one that is two keys, none); no key, no
     * line. */
#define RUN "><action name=\"Execute\" command=\"/usr/local/bin/locachy-app new foot\" /></keybind>\n"
    const char *bind = "    <keybind key=\"TERMINAL-KEY\"" RUN;
    char *text = labwc_fragment(bind); /* rc.conf has none: Ctrl+Alt+T */
    assert(!strcmp(text, "    <keybind key=\"C-A-t\"" RUN));
    free(text);
    snprintf(terminal_key, sizeof terminal_key, "Super+7,Ctrl+Shift+Enter Alt+Space Ctrl+VolumeUp Ctrl+Alt+T+Y");
    text = labwc_fragment(bind);
    assert(strcmp(text, "    <keybind key=\"W-7\"" RUN "    <keybind key=\"C-S-Return\"" RUN
                        "    <keybind key=\"A-space\"" RUN "    <keybind key=\"C-XF86AudioRaiseVolume\"" RUN) == 0);
    free(text);
    terminal_key[0] = '\0';
    text = labwc_fragment(bind);
    assert(!text[0]);
    free(text);
    puts("PASS labwc opens a window of foot for each of rc.conf's terminal keys, in its names");
    text = labwc_fragment(
        "<keybind key=\"HOME-KEY\"><action name=\"Execute\" command=\"/usr/local/lib/locachy/labwc-control --action home\" /></keybind>\n"
        "<keybind key=\"LOCK-KEY\"><action name=\"Execute\" command=\"/usr/local/lib/locachy/labwc-control --action lock\" /></keybind>\n"
        "<keybind key=\"SEARCH-KEY\"><action name=\"Execute\" command=\"/usr/local/bin/locachy-seat --window search\" /></keybind>\n"
        "<keybind key=\"IME-KEY\"><action name=\"Execute\" command=\"/usr/bin/true\" /></keybind>\n");
    assert(strstr(text, "key=\"W-Escape\"") && strstr(text, "key=\"C-A-Escape\"") &&
           strstr(text, "key=\"C-A-Super_L\"") && strstr(text, "key=\"W-l\"") &&
           strstr(text, "key=\"W-space\"><action name=\"Execute\" command=\"/usr/local/bin/locachy-seat --window search\""));
    assert(strstr(text, "key=\"C-space\"><action name=\"Execute\" command=\"/usr/bin/true\"") &&
           strstr(text, "key=\"Henkan_Mode\"") && strstr(text, "key=\"Muhenkan\"") &&
           strstr(text, "key=\"Zenkaku_Hankaku\""));
    assert(!strstr(text, "HOME-KEY") && !strstr(text, "LOCK-KEY") && !strstr(text, "SEARCH-KEY") && !strstr(text, "IME-KEY"));
    free(text);
    puts("PASS compositor home, lock, search and every input method key are consuming bindings, not observer-only actions");
    rc_internal = "";
    assert(!monitor_internal("DP-3") && monitor_internal("eDP-1") && monitor_internal("LVDS-1"));
    assert(monitor_internal("DSI-1") && !monitor_internal("HDMI-A-1"));
    rc_internal = "DP-3";
    assert(monitor_internal("DP-3") && !monitor_internal("eDP-1"));
    puts("PASS the internal screen: eDP, LVDS or DSI, or only the one rc.conf's internal_screen names");
    /* Installed and on are two rows: on only once installed (off: the network
     * goes direct); removing switches it off first. Then a network's MAC. */
    allow_rc = 1;
    selected = SR_TS_ENABLE;
    fixture_commit(+1);
    assert(!tailscale_enabled && strstr(notice, "not installed") && forks == 0);
    selected = SR_TS;
    fixture_commit(+1);
    assert(forks == 1 && !strcmp(pkg_action, "install") && !strcmp(pkg_name, module_packages("tailscale")) &&
           !tailscale_enabled);
    pkg_job = 0;
    fake_tailscale = 1;
    packages_changed();
    selected = SR_TS_ENABLE;
    fixture_commit(+1);
    char ts_log[256];
    snprintf(ts_log, sizeof ts_log, "service_tailscale=%s;", module_rc_value("tailscale", "service_tailscale"));
    assert(tailscale_enabled && !strcmp(rc_log, ts_log) && hups == 1); /* that key alone */
    rc_log[0] = '\0';
    const char *ts_line[] = { "service_tailscale", module_rc_value("tailscale", "service_tailscale"), NULL };
    rc_policy = ts_line; /* rc.conf has the line now */
    selected = SR_TS;
    fixture_commit(+1);
    rc_policy = NULL;
    assert(!tailscale_enabled && !strcmp(rc_log, "service_tailscale=(none);") && hups == 2);
    assert(forks == 2 && !strcmp(pkg_action, "remove"));
    pkg_job = 0;
    selected = SR_CL_MODE;
    fixture_commit(+1);
    assert(!clash_on && strstr(notice, "not installed"));
    fake_mihomo = 1;
    packages_changed();
    rc_log[0] = '\0';
    fixture_commit(+1);
    assert(clash_on && !clash_proxy && !strcmp(net_last, "tor=- clash=tun") && !rc_log[0]);
    snprintf(clash_host_text, sizeof clash_host_text, "test subscription");
    const char *clash_status = settings_net_status(NET_CLASH, 1);
    assert(strstr(clash_status, "test-version") && strstr(clash_status, "dashboard files unavailable") && !strstr(clash_status, "http://"));
    char dashboard[1200];
    snprintf(dashboard, sizeof dashboard, "%s/runtime/ui/zashboard", root);
    assert(base_mkdir_p(dashboard, 0700) == 0);
    file_text("runtime/ui/zashboard/index.html", "<!doctype html><title>Dashboard</title>\n");
    net_cache[NET_CLASH].line[0] = '\0';
    assert(strstr(settings_net_status(NET_CLASH, 1), "http://127.0.0.1:9090/ui/zashboard/"));
    puts("PASS Clash status hides absent dashboard files and shows the installed dashboard address");
    clash_host_text[0] = '\0';
    net_cache[NET_CLASH].line[0] = '\0';
    fixture_commit(-1);
    assert(!clash_on && !strcmp(net_last, "tor=- clash=off") && !rc_log[0] && strstr(notice, "direct"));
    fixture_commit(+1);
    selected = SR_CL;
    net_last[0] = '\0';
    fixture_commit(+1);
    assert(!clash_on && !strcmp(net_last, "tor=- clash=off") && !rc_log[0] && forks == 3 &&
           !strcmp(pkg_action, "remove"));
    pkg_job = 0;
    puts("PASS installed and on are two rows; on only once installed; each change one network transition "
         "(settings writes no rc.conf line), off goes direct, removing switches off first");
    nnets = 1;
    snprintf(nets[0].uuid, sizeof nets[0].uuid, "11111111-2222-3333-4444-555555555555");
    snprintf(nets[0].name, sizeof nets[0].name, "Home");
    selected = fixture_row(SR_NW, 0);
    fixture_commit(+1);
    assert(nets[0].mac == 1 && forks == 4 && strstr(notice, "a new MAC address each time"));
    fixture_commit(+1);
    assert(nets[0].mac == 2 && forks == 5 && strstr(notice, "the card's real MAC address"));
    fixture_commit(+1);
    assert(nets[0].mac == 0 && forks == 6 && strstr(notice, "the same each time"));
    fixture_commit(-1);
    assert(nets[0].mac == 2 && forks == 7);
    fixture_commit(+1);
    assert(setting_category(SR_WP) == CAT_APPEARANCE);
    puts("PASS a saved network's MAC: its own, a new one each time or the card's real one, through nmcli");
    /* New networks (and saved ones that name none): NetworkManager's drop-in. */
    char nmconf[1400], nmtext[512] = "";
    snprintf(nmconf, sizeof nmconf, "%s/nm-mac.conf", root);
    selected = SR_MAC_DEFAULT;
    fixture_commit(+1);
    int nmfd = open(nmconf, O_RDONLY);
    ssize_t got = nmfd >= 0 ? read(nmfd, nmtext, sizeof nmtext - 1) : 0;
    nmtext[got > 0 ? got : 0] = '\0';
    if (nmfd >= 0) close(nmfd);
    assert(mac_default == 1 && strstr(nmtext, "wifi.cloned-mac-address=random\nethernet.cloned-mac-address=random\n") &&
           strstr(notice, "a new one each time"));
    selected = SR_MAC_DEFAULT;
    fixture_commit(-1);
    assert(mac_default == 0 && access(nmconf, F_OK) != 0 && strstr(notice, "the same each time"));
    nnets = 0;
    puts("PASS new networks' MAC: a drop-in for NetworkManager, none for the default");
    int hups_before = hups;
    rc_log[0] = '\0';
    selected = SR_AUTO_LOCK;
    jobs_double_ended = 0;
    fixture_commit(+1);
    assert(auto_lock && !rc_log[0] && hups == hups_before && security_job &&
           !strcmp(jobs_double_last, "security-policy set auto-lock off"));
    static const char *const auto_off[] = { "auto_lock", "0", NULL };
    security_job_ends(auto_off, 0);
    assert(!auto_lock && hups == hups_before && strstr(notice, "do not lock"));
    char auto_line[512];
    int lock_row = SR_LOCK_AFTER, category_before_lock = category;
    show_category(CAT_SECURITY, 1);
    int screen_locking = entry_of(SR_AUTO_LOCK) - 1;
    assert(screen_locking >= 0 && entries[screen_locking].idx == E_TITLE &&
           !strcmp(entries[screen_locking].text, "Screen Locking") && entry_of(lock_row) == screen_locking + 4);
    setting_render(SR_AUTO_LOCK, auto_line, sizeof auto_line);
    assert(strstr(auto_line, "Auto-lock") && strstr(auto_line, "[OFF]"));
    setting_render(lock_row, auto_line, sizeof auto_line);
    assert(strstr(auto_line, "Lock screen after") && strstr(auto_line, "< 10 min >"));
    selected = lock_row;
    fixture_commit(-1);
    assert(!auto_lock && lock_after == 5 && !strcmp(rc_log, "lock_after=5;") && hups == hups_before + 1);
    setting_render(lock_row, auto_line, sizeof auto_line);
    assert(strstr(auto_line, "< 5 min >"));
    show_category(category_before_lock, 1);
    rc_log[0] = '\0';
    hups_before = hups;
    selected = SR_LOCK_MODE;
    int jobs_before = jobs_double_count;
    fixture_commit(+1);
    assert(!lock_high && jobs_double_count == jobs_before && strstr(notice, "Turn Auto-lock on first"));
    selected = SR_AUTO_LOCK;
    jobs_double_ended = 0;
    fixture_commit(-1);
    assert(!auto_lock && !rc_log[0] && security_job &&
           !strcmp(jobs_double_last, "security-policy set auto-lock on"));
    static const char *const auto_on[] = { "auto_lock", "1", NULL };
    security_job_ends(auto_on, 0);
    assert(auto_lock && lock_after == 5 && hups == hups_before && strstr(notice, "lock the screen"));
    puts("PASS Auto-lock: off and on are one security-policy job each; off retains its editable idle timeout");
    selected = SR_LOGIN;
    jobs_double_ended = 0;
    fixture_commit(+1);
    assert(!login_skip && !rc_log[0] && hups == hups_before && security_job &&
           !strcmp(jobs_double_last, "security-policy set login-skip on"));
    static const char *const skip[] = { "login_skip", "1", NULL };
    security_job_ends(skip, 0);
    assert(login_skip && hups == hups_before && strstr(notice, "home at once"));
    jobs_double_ended = 0;
    fixture_commit(-1);
    assert(login_skip && !rc_log[0] && security_job &&
           !strcmp(jobs_double_last, "security-policy set login-skip off"));
    security_job_ends(NULL, 0);
    assert(!login_skip && hups == hups_before && strstr(notice, "the lock screen first"));
    assert(setting_spec(SR_SEC)->section == setting_spec(SR_FP)->section &&
           setting_spec(SR_FP)->section == setting_spec(SR_FC)->section);
    puts("PASS Password at boot: off and on are one security-policy job each; the job writes login_skip and tells "
         "process 1, the settings window writes nothing");
    rc_log[0] = '\0';
    selected = lock_row;
    fixture_commit(+1);
    assert(lock_after == 10 && !strcmp(rc_log, "lock_after=10;") && hups == hups_before + 1);
    for (int i = 0; i < 4; i++) fixture_commit(-1);
    assert(lock_after == 0 && strstr(rc_log, "lock_after=0;") && strstr(notice, "Never"));
    on_rc("lock_after", "0", NULL);
    setting_render(lock_row, auto_line, sizeof auto_line);
    assert(strstr(auto_line, "< never >"));
    fixture_commit(-1);
    assert(lock_after == 60 && strstr(rc_log, "lock_after=60;") && hups == hups_before + 6);
    puts("PASS Lock screen after: 10 min by default, presets include never, written as lock_after");

    int grace_row = SR_LOCK_GRACE;
    show_category(CAT_SECURITY, 1);
    assert(entry_of(grace_row) == entry_of(lock_row) + 1);
    assert(lock_grace == 5);
    setting_render(grace_row, auto_line, sizeof auto_line);
    assert(strstr(auto_line, "Unlock without password within") && strstr(auto_line, "< 5 s >"));
    rc_log[0] = '\0';
    hups_before = hups;
    selected = grace_row;
    fixture_commit(-1);
    assert(lock_grace == 0 && !strcmp(rc_log, "lock_grace=0;") && hups == hups_before + 1);
    setting_render(grace_row, auto_line, sizeof auto_line);
    assert(strstr(auto_line, "< no >"));
    fixture_commit(+1);
    fixture_commit(+1);
    assert(lock_grace == 30 && strstr(rc_log, "lock_grace=30;") && strstr(notice, "30 seconds"));
    fixture_commit(+1);
    assert(lock_grace == 60);
    setting_render(grace_row, auto_line, sizeof auto_line);
    assert(strstr(auto_line, "< 1 min >"));
    on_rc("lock_grace", "bogus", NULL);
    assert(lock_grace == 5);
    lock_high = 1;
    setting_render(grace_row, auto_line, sizeof auto_line);
    assert(strstr(auto_line, "high threat level"));
    fixture_commit(+1);
    assert(lock_grace == 5 && strstr(notice, "high threat level"));
    lock_high = 0;
    show_category(category_before_lock, 1);
    puts("PASS Unlock without password within: 5 s by default, cycles presets, refused at high threat level");
    /* Software sources: the automatic ranking row cycles rc.conf's repos_rank_days
     * (by hand, 1, 2, 3, 5, 7, 14, and round again); its line says when the next is. */
    rc_log[0] = '\0';
    selected = SR_RANK_AUTO;
    assert(repos_rank_days == 1 && setting_spec(SR_REPO)->section == setting_spec(SR_RANK_AUTO)->section);
    fixture_commit(+1);
    assert(repos_rank_days == 2 && !strcmp(rc_log, "repos_rank_days=2;") && strstr(notice, "every 2 days"));
    fixture_commit(-1);
    assert(repos_rank_days == 1 && !strcmp(rc_log, "repos_rank_days=2;repos_rank_days=1;"));
    fixture_commit(-1);
    assert(repos_rank_days == 0 && strstr(rc_log, "repos_rank_days=0;") && strstr(notice, "by hand only"));
    fixture_commit(-1);
    assert(repos_rank_days == 14); /* past the first, the last */
    fixture_commit(+1);
    assert(repos_rank_days == 0);
    fail_rc = 1;
    snprintf(notice, sizeof notice, "%s", "untouched");
    fixture_commit(+1);
    assert(repos_rank_days == 0 && strstr(notice, "Cannot write") && strstr(notice, "rc.conf"));
    fail_rc = 0;
    int category_before = category, page_before_rank = settings_page;
    settings_page = 1;
    show_category(CAT_SOFTWARE, 1);
    selected = SR_RANK_AUTO;
    draw();
    assert(canvas_has("Rank mirrors automatically") && canvas_has("< only by hand >") && canvas_has("next 2026-11-12 03:14"));
    repos_rank_days = 1;
    draw();
    assert(canvas_has("< every 1 day >") && canvas_has("next 2026-11-12 03:14"));
    show_category(category_before, 1);
    settings_page = page_before_rank;
    puts("PASS Software sources: the automatic ranking cycles repos_rank_days by hand, 1 2 3 5 7 14, and says when next");
    /* Software: AUR Dependency Providers reads aur-providers.conf and clears entries on Delete/Enter. */
    unlink(aur_providers_path);
    load_aur_providers();
    assert(naur_provs == 0);
    int prov_cat_before = category, prov_page_before = settings_page, prov_focus_before = settings_focus;
    settings_page = 1;
    show_category(CAT_SOFTWARE, 1);
    settings_focus = SETTINGS_ROW;
    entries_dirty = 1;
    build_entries();
    draw();
    assert(canvas_has("AUR Dependency Providers") &&
           canvas_has("None yet: recorded when an AUR build asks"));
    file_text("aur-providers.conf", "electron34=electron34-bin\nboca=boca\n");
    load_aur_providers();
    assert(naur_provs == 2);
    entries_dirty = 1;
    build_entries();
    int prov_row0 = fixture_row(SR_AUR_PROVIDER, 0), prov_row1 = fixture_row(SR_AUR_PROVIDER, 1);
    assert(prov_row0 >= SR_COUNT && prov_row1 >= SR_COUNT);
    setting_render(prov_row0, auto_line, sizeof auto_line);
    assert(strstr(auto_line, "electron34") && strstr(auto_line, "electron34-bin"));
    setting_render(prov_row1, auto_line, sizeof auto_line);
    assert(strstr(auto_line, "boca") && strstr(auto_line, "boca"));
    selected = prov_row0;
    assert(setting_dispatch(K_DEL));
    assert(naur_provs == 1 && !strcmp(aur_providers[0].cap, "boca") && !strcmp(aur_providers[0].pkg, "boca"));
    assert(strstr(notice, "Cleared: the next AUR build will ask again."));
    {
        char fbuf[256] = "";
        FILE *pf = fopen(aur_providers_path, "r");
        assert(pf);
        size_t nr = fread(fbuf, 1, sizeof fbuf - 1, pf);
        fbuf[nr] = '\0';
        fclose(pf);
        assert(!strstr(fbuf, "electron34") && strstr(fbuf, "boca=boca\n"));
    }
    entries_dirty = 1;
    build_entries();
    selected = fixture_row(SR_AUR_PROVIDER, 0);
    assert(setting_dispatch('\n'));
    assert(naur_provs == 0);
    unlink(aur_providers_path);
    show_category(prov_cat_before, 1);
    settings_page = prov_page_before;
    settings_focus = prov_focus_before;
    puts("PASS Software: AUR Dependency Providers reads aur-providers.conf, shows empty note, and clears on Delete/Enter");
    /* Fingerprints: installed and on are two rows, as for Tailscale. */
    rc_log[0] = '\0';
    int forks_before = forks;
    selected = SR_FP_ENABLE;
    fixture_commit(+1);
    assert(!fingerprint_on && strstr(notice, "not installed") && !rc_log[0]);
    selected = SR_FP;
    fixture_commit(+1);
    assert(forks == forks_before + 1 && !strcmp(pkg_action, "install") && !strcmp(pkg_name, module_packages("fprintd")));
    selected = SR_FP_ENABLE;
    fixture_commit(+1);
    assert(strstr(notice, "still being installed") && !fingerprint_on);
    pkg_job = 0;
    fake_fprintd = 1;
    packages_changed();
    jobs_double_ended = 0;
    fixture_commit(+1);
    assert(!fingerprint_on && !rc_log[0] && security_job &&
           !strcmp(jobs_double_last, "security-policy set fingerprint on"));
    static const char *const fp_on[] = { "unlock_fingerprint", "1", NULL };
    security_job_ends(fp_on, 0);
    assert(fingerprint_on && strstr(notice, "take a fingerprint"));
    selected = SR_FP_ADD;
    assert(fp_next == 0);
    fixture_commit(-1);
    assert(fp_next == NFINGERS - 1 && !strcmp(fingers[fp_next], "left-little-finger"));
    rc_log[0] = '\0';
    selected = SR_FP;
    fixture_commit(+1);
    char fp_job[256];
    snprintf(fp_job, sizeof fp_job, "pkg-remove %s", module_packages("fprintd"));
    assert(security_job && !rc_log[0] && !strcmp(pkg_action, "remove") && !strcmp(jobs_double_last, fp_job));
    security_job_ends(NULL, 0);
    assert(!fingerprint_on && strstr(notice, "Security settings applied"));
    pkg_job = 0;
    fake_fprintd = 0;
    packages_changed();
    /* Faces use capture capabilities; enumeration never starts streaming. */
    struct face_cam candidates[8];
    camera_listing = "/dev/video0\t0\tColour Camera\n/dev/video128\t1\tIR Camera\n/dev/videobad\t1\tInvalid\n";
    int ncam = face_cameras(candidates, 8);
    assert(ncam == 2 && !candidates[0].ir && candidates[1].ir);
    assert(!strcmp(candidates[1].path, "/dev/video128"));
    fake_howdy = 1;
    packages_changed();
    selected = SR_FC_CAMERA;
    face_choice[0] = '\0';
    fixture_commit(+1); assert(!strcmp(face_choice, "/dev/video0"));
    fixture_commit(+1); assert(!strcmp(face_choice, "/dev/video128"));
    fixture_commit(+1); assert(!face_choice[0]);
    fixture_commit(-1); assert(!strcmp(face_choice, "/dev/video128"));
    assert(setting_opens(setting_row_at(SR_FC_CAMERA)));
    file_text("howdy.ini", "[video]\ndevice_path=/dev/missing\n");
    face_choice_loaded = 0;
    load_face_state(2);
    assert(!face_choice[0]);
    file_text("howdy.ini", "[video]\ndevice_path=/dev/video128\n");
    face_choice_loaded = 0;
    load_face_state(2);
    assert(!strcmp(face_choice, "/dev/video128") && camera_commands > 0);
    face_term_row(2);
    assert(face_term_calls == 1 && strstr(face_term_args, "test /dev/video128 --user ") &&
           strstr(face_term_args, "--apply --interactive") && strstr(notice, "tested and saved"));
    face_choice[0] = '\0';
    term_status = 1;
    face_term_row(2);
    assert(face_term_calls == 2 && strstr(face_term_args, "auto --user ") && strstr(notice, "failed"));
    term_status = fake_howdy = 0;
    packages_changed();
    camera_listing = "";
    face_choice[0] = '\0';
    puts("PASS camera candidates from capture enumeration, automatic choice and preview without configuration writes");
    /* With both unlock ways on, sudo names both PAM services. */
    assert(setting_category(SR_FP) == CAT_USERS && setting_category(SR_FC) == CAT_USERS);
    selected = SR_EXTD;
    fixture_commit(+1);
    assert(extd_decode == EXTD_HW);
    fixture_commit(+1);
    assert(extd_decode == EXTD_SW);
    fixture_commit(+1);
    assert(extd_decode == EXTD_AUTO);
    selected = SR_CPU_OPT;
    fixture_commit(+1);
    assert(cpu_opt_auto >= 0);
    cpu_opt_auto = -1;
    rc_set("cpu_opt", NULL);
    rc_set("extdisplay_decode", NULL);
    puts("PASS extended display video mode and CPU optimization settings rows toggle cleanly");
    forks_before = forks;
    selected = SR_IME;
    fixture_commit(+1);
    assert(forks == forks_before + 1 && !strcmp(pkg_action, "install") && !strcmp(pkg_name, module_packages("ime")));
    pkg_job = 0;
    selected = SR_IME_ZH;
    fixture_commit(+1);
    /* fontconfig has no font for Chinese here: Pinyin brings the CJK fonts, and the input method. */
    char ime_all[512];
    snprintf(ime_all, sizeof ime_all, "%s ", module_packages("cjk-fonts"));
    snprintf(ime_all + strlen(ime_all), sizeof ime_all - strlen(ime_all), "%s ", module_packages("ime"));
    snprintf(ime_all + strlen(ime_all), sizeof ime_all - strlen(ime_all), "%s", module_packages("ime-zh"));
    assert(forks == forks_before + 2 && !strcmp(pkg_action, "install") && !strcmp(pkg_name, ime_all));
    pkg_job = 0;
    fake_rime = 1;
    packages_changed();
    fake_rime_zh = 1;
    packages_changed();
    fixture_commit(+1);
    assert(forks == forks_before + 3 && !strcmp(pkg_action, "remove") && !strcmp(pkg_name, module_packages("ime-zh")));
    pkg_job = 0;
    fake_rime_zh = 0;
    packages_changed();
    selected = SR_IME;
    fixture_commit(+1);
    /* Pinyin is gone already: removing the input method is its packages alone. */
    assert(forks == forks_before + 4 && !strcmp(pkg_action, "remove") && !strcmp(pkg_name, module_packages("ime")));
    pkg_job = 0;
    fake_rime = 0;
    packages_changed();
    puts("PASS optional Rime input method rows: English base and Chinese rime-frost installed/removed separately");
    char local[1400];
    struct face_cam cam;
    int has_camera = face_cameras(&cam, 1);
    forks_before = forks;
    selected = SR_FC;
    fixture_commit(+1);
    assert(has_camera ? forks == forks_before + 1 && !strcmp(pkg_name, module_packages("howdy")) &&
                        !strcmp(pkg_action, "install")
                      : forks == forks_before && strstr(notice, "No camera"));
    pkg_job = 0;
    /* What computes them: without NVIDIA's driver the CPU, nothing to choose. */
    snprintf(local, sizeof local, "%s/pacman-local", root);
    assert(mkdir(local, 0755) == 0 || errno == EEXIST);
    selected = SR_FC_ENGINE;
    rc_log[0] = '\0';
    forks_before = forks;
    fixture_commit(+1);
    assert(!face_cuda() && !rc_log[0] && forks == forks_before && strstr(notice, "NVIDIA's driver"));
    /* With it: CUDA unless rc.conf says the CPU; the row goes between them,
     * and once a dlib is installed, the other takes its place. */
    fake_nvidia = 1;
    assert(face_cuda() && !strcmp(dlib_package(face_cuda()), "python-dlib-cuda"));
    fixture_commit(+1);
    assert(!face_cuda() && !strcmp(rc_log, "face_dlib=cpu;") && forks == forks_before && strstr(notice, "the CPU"));
    snprintf(local, sizeof local, "%s/pacman-local/python-dlib-20.0.1-2", root);
    assert(mkdir(local, 0755) == 0);
    pkg_db_forget();
    assert(dlib_installed() == 1);
    fixture_commit(-1);
    assert(face_cuda() && strstr(rc_log, "face_dlib=cuda;") && forks == forks_before + 1 &&
           !strcmp(pkg_action, "swap") && !strcmp(pkg_name, "python-dlib python-dlib-cuda") &&
           strstr(notice, "python-dlib-cuda"));
    pkg_job = 0;
    rmdir(local);
    pkg_db_forget();
    fake_nvidia = 0;
    face_dlib[0] = '\0';
    selected = SR_FC_ENABLE;
    fixture_commit(+1);
    assert(!face_on && strstr(notice, "not installed"));
    fingerprint_on = face_on = 1;
    fake_howdy = 1;
    packages_changed();
    rc_log[0] = '\0';
    jobs_double_ended = 0;
    selected = SR_FC_ENABLE;
    fixture_commit(+1);
    assert(face_on && !rc_log[0] && security_job && !strcmp(jobs_double_last, "security-policy set face off"));
    security_job_ends(NULL, 0);
    assert(!face_on && strstr(notice, "no longer unlocks"));
    fake_howdy = 0;
    packages_changed();
    test_lock_mode();
    test_duress();
    test_time_zone();
    test_bluetooth();
    test_circular();
    test_touchpad_clicks();
    test_pointing_stick();
    test_ime_keys();
    test_keyboards();
    test_system_keymap();
    test_power_and_hwinfo();
    test_adaptive_charging();
    test_power_profile_zram_search();
    test_colors();
    test_pages();
    test_display_rotation();
    test_xwayland_scaling();
    test_overview_corner();
    test_tablet_mode();
    test_winmaint_status();
    /* Line editing in prompts: cursor movement, Delete and Ctrl+U; Ctrl+A
     * selects it all (what is typed replaces it), Home is the start. */
    char edited[64] = "abc";
    struct ui_edit_spec edit_spec = { .flags = UI_EDIT_RANGE };
    struct ui_edit edit;
    ui_edit_init(&edit, &edit_spec, edited, sizeof edited, NULL);
    ui_edit_step(&edit, &(struct ui_input){ .key = K_LEFT, .mods = 0, .action = key_action(K_LEFT, 0) });
    ui_edit_step(&edit, &(struct ui_input){ .key = 'X', .mods = 0, .action = key_action('X', 0) });
    ui_edit_step(&edit, &(struct ui_input){ .key = K_BOL, .mods = 0, .action = key_action(K_BOL, 0) });
    ui_edit_step(&edit, &(struct ui_input){ .key = K_DEL, .mods = 0, .action = key_action(K_DEL, 0) });
    assert(strcmp(edited, "bXc") == 0);
    /* A character beyond ASCII: inserted whole, gone whole with Backspace. */
    ui_edit_step(&edit, &(struct ui_input){ .key = K_EOL, .mods = 0, .action = key_action(K_EOL, 0) });
    ui_edit_step(&edit, &(struct ui_input){ .key = K_TEXT, .mods = 0, .action = key_action(K_TEXT, 0) });
    ui_edit_step(&edit, &(struct ui_input){ .key = '!', .mods = 0, .action = key_action('!', 0) });
    assert(strcmp(edited, "bXcé!") == 0 && edit.caret == strlen(edited));
    ui_edit_step(&edit, &(struct ui_input){ .key = K_LEFT, .mods = 0, .action = key_action(K_LEFT, 0) });
    ui_edit_step(&edit, &(struct ui_input){ .key = '\b', .mods = 0, .action = key_action('\b', 0) });
    assert(strcmp(edited, "bXc!") == 0 && edit.caret == 3);
    ui_edit_step(&edit, &(struct ui_input){ .key = 'a' & 0x1F, .mods = KEYS_CTRL, .action = key_action('a' & 0x1F, KEYS_CTRL) });
    assert(edit.anchor == 0 && edit.caret == strlen(edited) && strcmp(edited, "bXc!") == 0);
    ui_edit_step(&edit, &(struct ui_input){ .key = 'z', .mods = 0, .action = key_action('z', 0) });
    ui_edit_step(&edit, &(struct ui_input){ .key = K_BOL, .mods = 0, .action = key_action(K_BOL, 0) });
    ui_edit_step(&edit, &(struct ui_input){ .key = 'y', .mods = 0, .action = key_action('y', 0) });
    assert(edit.anchor == edit.caret && strcmp(edited, "yz") == 0 && edit.caret == 1);
    ui_edit_step(&edit, &(struct ui_input){ .key = 'a' & 0x1F, .mods = KEYS_CTRL, .action = key_action('a' & 0x1F, KEYS_CTRL) });
    ui_edit_step(&edit, &(struct ui_input){ .key = '\b', .mods = 0, .action = key_action('\b', 0) });
    assert(edit.anchor == edit.caret && edited[0] == '\0' && edit.caret == 0);
    puts("PASS line editing: Ctrl+A selects it all, typing or Backspace replaces it; Home is the start");
    test_session_power_gamepad();
    test_update_rows();
    test_peripheral_sharing();
    allow_rc = 0;
    puts("PASS faces: installing needs a camera; dlib on the CPU, or CUDA with NVIDIA's driver (rc.conf's face_dlib, "
         "swapped once installed); on only once howdy is installed; sudo's line names both ways");
    puts("PASS index chain: threat level after the host security row, duress password and its switch after it, "
         "brightness after them");
    puts("PASS fingerprints: fprintd installed and unlock on are two rows; on only once installed (sudo's PAM "
         "file gets pam_locachy_any.so before its first auth line), removing switches off first (the line goes); "
         "the finger to add goes round the ten");
    printf("settings monitors: %d UI frames passed; fixtures and snapshots: %s\n", frames, root);
    return 0;
}
