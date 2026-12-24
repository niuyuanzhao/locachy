/*
 * installer: LOCachy's installation on the live medium's screen, in the
 * framebuffer as settings and packages are. It asks; locachy-install decides
 * and does everything: the choices, their defaults and the disks come from
 * its --describe-json, what is chosen goes to it as options (--check first,
 * then the installation), the disk passphrase and the user's password as
 * files only root can read (RUN_DIR), never on a command line. Its output
 * is shown in a pane of its own, its progress as stages above it.
 *   start      install, a terminal (a root shell, for repairs: term), reboot,
 *              power off; the interface's language
 *   steps      network, disk, encryption, user, region, software, system,
 *              summary: a sidebar of them and a page each, as settings'
 *   progress   the stages and the output; then done (reboot) or failed; or
 *              stopped: waiting for source signing keys a person checks
 *              and trusts (in the terminal), or failed on a disk it has
 *              partitioned, and continued from there (c: --resume)
 * What these pages show can be selected with the pointer, as in term, and
 * copied (Ctrl+C) for the terminal: the host clipboard's socket.
 * The live system's process 1 is systemd, not ours: the screen and the
 * keyboards are opened directly, and while this runs the console it was
 * started on (tty1) is in graphics mode with its keyboard off, so what is
 * typed here (a passphrase) never reaches the shell under it. installer
 * --text puts the console back; root's .bash_profile runs it after this,
 * however this ended.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <linux/input-event-codes.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h> /* memfd declarations are also used by the installer harness */
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "base.h"
#include "exec.h"
#include "file-io.h"
#include "internal.h"
#include "json-helpers.h"
#include "monitor-layout.h"
#include "monitor-profile.h"
#include "textsel.h"
#include "ui-app.h"
#include "ui-form.h"

#define FG           theme_rgb(THEME_FG, 0xD0D0D0)
#define BG           theme_rgb(THEME_BG, 0x101820)
#define ACCENT       theme_rgb(THEME_ACCENT, 0x80C0FF)
#define ACCENT_TEXT  theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF)
#define ON_ACCENT    theme_rgb(THEME_ON_ACCENT, 0x101820)
#define DIM          theme_rgb(THEME_DIM, 0x808890)
#define ERROR        theme_rgb(THEME_ERROR, 0xFF9090)
#define WARN         theme_rgb(THEME_WARNING, 0xE0C060)
#define PANE         theme_rgb(THEME_OUTPUT, 0x05080C) /* the output pane, as packages' */

#ifndef INSTALL_CMD /* the places: another for each in tools/test-installer.c */
#define INSTALL_CMD "/usr/local/bin/locachy-install"
#define TERM_CMD    "/usr/local/bin/term"
#define NMTUI       "/usr/bin/nmtui"
#define SYSTEMCTL   "/usr/bin/systemctl"
#define RUN_DIR     "/run/locachy-installer"
#define KEYTABLE    "/usr/local/lib/locachy/keytable"
#define KEYMAP_TABLE "/usr/local/share/locachy/keymap.table" /* keys.c's: term reads it too */
#endif
#define INSTALL_LOG "install.log" /* in RUN_DIR: what the installation prints */

#ifndef RESCUE_CMD
#define RESCUE_CMD "/usr/local/bin/rescue"
#endif
#ifndef AUR_PROVIDERS_FILE
#define AUR_PROVIDERS_FILE AUR_PROVIDERS
#endif

#define MAX_DISKS 16
#define MAX_PARTS 32
#define MAX_ITEMS 64
#define MAX_LANGUAGES 32
#define MAX_LIST  1024
#define MAX_ENTRIES 256
#define LABEL_CELLS 30

/* What locachy-install --describe-json says. */
struct part {
    char path[64], fstype[32], label[64], type[64], mounts[128];
    long long size;
    int winmaint; /* one of Maintenance Windows' partitions */
};
struct disk {
    char path[64], model[64], serial[64], tran[16], in_use[200], pttype[16], fstype[32];
    long long size;
    long long free_tail; /* unallocated after the last partition, as locachy-winmaint measures it; -1: unknown */
    int removable, nparts, log_sec, winmaint;
    struct part parts[MAX_PARTS];
};
struct named {
    char name[64], text[200];
    int flag;
    unsigned char def[MAX_LANGUAGES]; /* def: a module's default per language */
};
static struct disk disks[MAX_DISKS];
static int ndisks;
static struct named modules[MAX_ITEMS], containers[MAX_ITEMS], machines[16], imes[8], kernels[8]; /* kernels: text is the source, flag the running one */
static int nmodules, ncontainers, nmachines, nimes, nkernels;
static char keymaps[MAX_LIST][48], zones[MAX_LIST][48];
static int nkeymaps, nzones;
static char levels[8][16], level_auto[16], cpu_model[48], repo_names[4][16];
static int nlevels, nrepos;
/* A storage vocabulary (the volume roles, the RAID profiles) as described, and
 * its default word: chosen at first, and what an index outside it stands for. */
static struct vocab {
    char word[8][16];
    int n;
    const char *def;
} storage_roles = { .def = "shared" }, storage_raids = { .def = "raid1" };
static int has_winmaint = 1; /* Maintenance Windows is offered on this architecture */
static int winmaint_min_gib = 40, winmaint_default_gib = 48, winmaint_max_gib = 4096;
static int tpm_usable, tpm_setup_mode, net_profiles;
static char tpm_advice[512];
/* fwupd's Host Security ID, and the checks it found failing (as it words
 * them), when the live system has fwupd. */
#define MAX_HSI_CHECKS 32
static char hsi_id[64], hsi_failing[MAX_HSI_CHECKS][160];
static int nhsi_failing;
static char source_text[512]; /* the LOCachy source locachy-install is, as it said */
static int source_not_newest;
static char apps_text[512]; /* and the app presets' catalog it installs */
static int apps_not_newest;
static long long memory_bytes, esp_bytes, min_root_bytes;
/* The defaults the description gives and the choices start from, by name. */
static int described; /* the description was read */
static struct json_object *stopped_installation; /* non-secret backend resume information */
static int recovered_installation; /* choices restored without secrets from an older live interface */

/* What is chosen. */
enum { WHOLE, PARTS, MOUNTED };
enum { ENC_OFF, ENC_PASS, ENC_TPM };
enum { EXTRA_NONE, EXTRA_ATTACH, EXTRA_FMT_EXT4, EXTRA_FMT_BTRFS, EXTRA_ARRAY };
enum { VENC_AUTO, VENC_LUKS, VENC_NONE };
struct extra_disk {
    char disk[64], part[64], name[36]; /* disk first for base_text_index */
    int action, role, encrypt, compute_storage;
};
static struct choices {
    int lang; /* 0 English, 1 Chinese: the system's */
    int disk_mode, swap_gib, encrypt, boot_lock, ntp, ime, machine, kernel, level, rank, copy_network, hibernate;
    int secure_boot, secure_boot_microsoft; /* own Secure Boot keys (firmware in setup mode) */
    char disk[64], esp[64], root[64], swap[64];
    struct extra_disk extra[MAX_DISKS];
    int nextra;
    char array_name[36];
    int array_raid, array_role, array_encrypt, array_compute_storage;
    char winmaint_disk[64];
    int winmaint_gib;
    char passphrase[256], password[256];
    char user[32], full_name[128], hostname[64], keymap[48], timezone[64], cpu[48];
    char screen_rotation[64];
    char update_repo[256], update_branch[128], apps_repo[256], apps_branch[128];
    unsigned char module_on[MAX_ITEMS], container_on[MAX_ITEMS], repo_on[4];
    int lang_touched, modules_touched, containers_touched, ime_touched;
} c;
static struct choices defaults;
static char languages[MAX_LANGUAGES][32] = { "en_US.UTF-8" };
static int nlanguages = 1;
static int ui_lang; /* the interface's: index into languages[] */
static char initial_lang[32]; /* LOCACHY_LANG from environment at startup, if any */

static const char *lang_code(int idx)
{
    if (nlanguages <= 0) return "en_US.UTF-8";
    return idx < 0 || idx >= nlanguages ? languages[0] : languages[idx];
}

static int lang_index(const char *code)
{
    if (!code || !code[0] || nlanguages <= 0) return 0;
    for (int i = 0; i < nlanguages; i++) if (!strcmp(languages[i], code)) return i;
    size_t len = strcspn(code, ".@");
    for (int i = 0; len > 0 && i < nlanguages; i++)
        if (strncmp(languages[i], code, len) == 0 && (!languages[i][len] || strchr("_.@", languages[i][len]))) return i;
    return 0;
}

static const char *lang_label(int idx)
{
    const char *code = lang_code(idx);
    return !strcmp(code, "en_US.UTF-8") || !strcmp(code, "en_US") ? "English" :
           !strcmp(code, "zh_CN.UTF-8") || !strcmp(code, "zh_CN") ? "\xe4\xb8\xad\xe6\x96\x87" : code;
}

static struct ui_notice installer_notice;

/* The console the program was started on: graphics mode, its keyboard
 * off (keys reach this program through evdev only), and back. */
static int console = -1, console_kb = -1;

static void remove_secrets(void)
{
    static const char *const names[] = { "passphrase", "password" };
    char path[512];
    for (size_t i = 0; i < 2; i++) { snprintf(path, sizeof path, "%s/%s", RUN_DIR, names[i]); unlink(path); }
}

static void on_fatal(int sig) { base_console_restore(console, console_kb); remove_secrets(); signal(sig, SIG_DFL); raise(sig); }
static void at_exit(void) { remove_secrets(); base_console_restore(console, console_kb); }

static int jlen(struct json_object *a)
{
    return a && json_object_is_type(a, json_type_array) ? (int)json_object_array_length(a) : 0;
}

static const char *jtext(struct json_object *a, int i)
{
    const char *s = json_object_get_string(json_object_array_get_idx(a, (size_t)i));
    return s ? s : "";
}

static int jhas(struct json_object *a, const char *s)
{
    for (int i = 0; i < jlen(a); i++)
        if (strcmp(jtext(a, i), s) == 0) return 1;
    return 0;
}

/* The nonempty strings of array a into rows of stride bytes, at most max;
 * fallback (NULL-terminated) when there are none: how many. */
static int load_texts(struct json_object *a, char *rows, size_t stride, int max, const char *const *fallback)
{
    int n = 0;
    for (int i = 0; i < jlen(a) && n < max; i++)
        if (jtext(a, i)[0]) base_copy_z(rows + (size_t)n++ * stride, stride, jtext(a, i));
    if (n == 0)
        for (; fallback && *fallback; fallback++) base_copy_z(rows + (size_t)n++ * stride, stride, *fallback);
    return n;
}

/* Named items (name, and text from key) of array a, at most max: how many. */
static int load_named(struct json_object *a, struct named *items, int max, const char *key)
{
    int n = 0;
    for (; n < jlen(a) && n < max; n++) {
        struct json_object *o = json_object_array_get_idx(a, (size_t)n);
        memset(&items[n], 0, sizeof items[n]);
        const struct json_field fields[] = {
            { "name", JSON_F_STR, items[n].name, sizeof items[n].name, 0 },
            { key, JSON_F_STR, items[n].text, sizeof items[n].text, 0 },
        };
        jobj_decode_fields(o, fields, sizeof fields / sizeof *fields);
        items[n].flag = json_object_get_boolean(jobj_get(o, "host"));
    }
    return n;
}

enum { USER_OPT, FULL_NAME_OPT, HOSTNAME_OPT, KEYMAP_OPT, SCREEN_ROTATION_OPT, TIMEZONE_OPT, CPU_OPT,
       UPDATE_REPO_OPT, UPDATE_BRANCH_OPT, APPS_REPO_OPT, APPS_BRANCH_OPT };
static const struct { const char *flag; size_t offset, size; const char *wire_key; int has_default, omit_empty; } text_opts[] = {
    [USER_OPT] = { "--user", offsetof(struct choices, user), sizeof c.user, .wire_key = "user", .has_default = 1 },
    [FULL_NAME_OPT] = { "--full-name", offsetof(struct choices, full_name), .size = sizeof c.full_name, .wire_key = "full_name", .omit_empty = 1 },
    [HOSTNAME_OPT] = { "--hostname", offsetof(struct choices, hostname), sizeof c.hostname, .wire_key = "hostname", .has_default = 1 },
    [KEYMAP_OPT] = { "--keymap", offsetof(struct choices, keymap), sizeof c.keymap, .wire_key = "keymap", .has_default = 1 },
    [SCREEN_ROTATION_OPT] = { "--screen-rotation", offsetof(struct choices, screen_rotation), .size = sizeof c.screen_rotation, .wire_key = "screen_rotation", .omit_empty = 1 },
    [TIMEZONE_OPT] = { "--timezone", offsetof(struct choices, timezone), sizeof c.timezone, .wire_key = "timezone", .has_default = 1 },
    [CPU_OPT] = { "--cpu", offsetof(struct choices, cpu), .size = sizeof c.cpu, .wire_key = "cpu" },
    [UPDATE_REPO_OPT] = { "--update-repo", offsetof(struct choices, update_repo), sizeof c.update_repo, .wire_key = "update_repo", .has_default = 1 },
    [UPDATE_BRANCH_OPT] = { "--update-branch", offsetof(struct choices, update_branch), sizeof c.update_branch, .wire_key = "update_branch", .has_default = 1 },
    [APPS_REPO_OPT] = { "--apps-repo", offsetof(struct choices, apps_repo), sizeof c.apps_repo, .wire_key = "apps_repo", .has_default = 1 },
    [APPS_BRANCH_OPT] = { "--apps-branch", offsetof(struct choices, apps_branch), sizeof c.apps_branch, .wire_key = "apps_branch", .has_default = 1 },
};

enum { FEATURE_LIST, CONTAINER_LIST, REPO_LIST };
static const struct session_list {
    const char *key, *flag, *label;
    const void *rows;
    const int *count;
    size_t stride, offset;
    int reject_nul;
} session_lists[] = {
    /* Order also sets the summary and command line order. */
    [FEATURE_LIST] = { "modules", "--features", N_("Modules"), modules, &nmodules, sizeof modules[0], offsetof(struct choices, module_on), 1 },
    [CONTAINER_LIST] = { "containers", "--containers", N_("Programs"), containers, &ncontainers, sizeof containers[0], offsetof(struct choices, container_on), 1 },
    [REPO_LIST] = { "repos", "--repos", NULL, repo_names, &nrepos, sizeof repo_names[0], offsetof(struct choices, repo_on), 0 },
};

/* The description: what there is to choose, the defaults, the disks. */
static int load_description(void)
{
    static char buf[1 << 20];
    char *const argv[] = { INSTALL_CMD, "--describe-json", NULL };
    if (base_run_capture(argv, buf, sizeof buf, NULL, 0, 0) != 0) return -1;
    struct json_object *d = jobj_parse_object(buf);
    if (!d) return -1;
    if (stopped_installation) json_object_put(stopped_installation);
    stopped_installation = jobj_obj(d, "installation");
    if (stopped_installation) json_object_get(stopped_installation);
    struct json_object *def = jobj_get(d, "defaults"), *a, *o;
    for (size_t i = 0; i < sizeof text_opts / sizeof *text_opts; i++)
        if (text_opts[i].has_default)
            base_copy_z((char *)&defaults + text_opts[i].offset, text_opts[i].size,
                        jobj_str(def, text_opts[i].wire_key, ""));
    defaults.swap_gib = (int)jobj_int64(def, "swap_gib", 0);
    defaults.copy_network = json_object_get_boolean(jobj_get(def, "copy_network"));
    nrepos = load_texts(jobj_get(d, "repo_sections"), (repo_names)[0], sizeof (repo_names)[0], 4, NULL);
    for (int i = 0; i < nrepos; i++) defaults.repo_on[i] = (unsigned char)jhas(jobj_get(def, "repos"), repo_names[i]);
    static const char *const roles[] = { "shared", "data", "compute", NULL };
    static const char *const raids[] = { "single", "raid0", "raid1", "raid10", NULL };
    static const char *const english[] = { "en_US.UTF-8", NULL };
    storage_roles.n = load_texts(jobj_get(d, "storage_roles"), (storage_roles.word)[0], sizeof (storage_roles.word)[0], 8, roles);
    storage_raids.n = load_texts(jobj_get(d, "storage_raids"), (storage_raids.word)[0], sizeof (storage_raids.word)[0], 8, raids);
    o = jobj_get(d, "winmaint");
    struct json_object *offered = jobj_get(o, "has_winmaint");
    has_winmaint = !offered || json_object_get_boolean(offered);
    winmaint_min_gib = (int)jobj_int64(o, "min_gib", 0);
    winmaint_default_gib = (int)jobj_int64(o, "default_gib", 0);
    winmaint_max_gib = (int)jobj_int64(o, "max_gib", 0);
    if (winmaint_min_gib <= 0) winmaint_min_gib = 40;
    if (winmaint_max_gib < winmaint_min_gib) winmaint_max_gib = 4096;
    if (winmaint_default_gib < winmaint_min_gib) winmaint_default_gib = winmaint_min_gib < 48 ? 48 : winmaint_min_gib;
    if (winmaint_default_gib > winmaint_max_gib) winmaint_default_gib = winmaint_max_gib;
    nlanguages = load_texts(jobj_get(d, "languages"), (languages)[0], sizeof (languages)[0], MAX_LANGUAGES, english);
    if (ui_lang < 0 || ui_lang >= nlanguages) ui_lang = 0;
    if (c.lang < 0 || c.lang >= nlanguages) c.lang = 0;
    o = jobj_get(d, "levels");
    nlevels = load_texts(jobj_get(o, "supported"), (levels)[0], sizeof (levels)[0], 8, NULL);
    base_copy_z(level_auto, sizeof level_auto, jobj_str(o, "auto", ""));
    base_copy_z(cpu_model, sizeof cpu_model, jobj_str(o, "cpu_model", ""));
    nimes = load_named(jobj_get(d, "ime"), imes, 8, "label");
    nmodules = load_named(jobj_get(d, "modules"), modules, MAX_ITEMS, "description");
    struct json_object *mdefs = jobj_get(d, "module_defaults");
    for (int i = 0; i < nmodules; i++) {
        for (int l = 0; l < nlanguages; l++) {
            struct json_object *ldef = jobj_get(mdefs, languages[l]);
            modules[i].def[l] = (unsigned char)jhas(ldef ? ldef : jobj_get(mdefs, languages[0]), modules[i].name);
        }
    }
    ncontainers = load_named(jobj_get(d, "containers"), containers, MAX_ITEMS, NULL);
    for (int i = 0; i < ncontainers; i++)
        containers[i].def[0] = (unsigned char)jhas(jobj_get(d, "container_defaults"), containers[i].name);
    nmachines = load_named(jobj_get(d, "machines"), machines, 16, "description");
    defaults.machine = base_text_index(machines, sizeof machines[0], nmachines, jobj_str(d, "machine_detected", ""));
    if (defaults.machine < 0) defaults.machine = 0; /* the generic one */
    a = jobj_get(d, "kernels");
    nkernels = load_named(a, kernels, 8, "source");
    for (int i = 0; i < nkernels; i++)
        kernels[i].flag = json_object_get_boolean(jobj_get(json_object_array_get_idx(a, (size_t)i), "running"));
    nkeymaps = load_texts(jobj_get(d, "keymaps"), (keymaps)[0], sizeof (keymaps)[0], MAX_LIST, NULL);
    base_copy_z(zones[0], sizeof zones[0], "auto"); /* first: from the network */
    nzones = 1 + load_texts(jobj_get(d, "timezones"), (zones + 1)[0], sizeof (zones + 1)[0], MAX_LIST - 1, NULL);
    o = jobj_get(d, "tpm");
    tpm_usable = json_object_get_boolean(jobj_get(o, "usable"));
    tpm_setup_mode = json_object_get_boolean(jobj_get(o, "setup_mode"));
    base_copy_z(tpm_advice, sizeof tpm_advice, jobj_str(o, "advice", ""));
    o = jobj_get(d, "host_security");
    base_copy_z(hsi_id, sizeof hsi_id, jobj_str(o, "id", ""));
    a = jobj_get(o, "checks");
    nhsi_failing = 0;
    for (int i = 0; i < jlen(a) && nhsi_failing < MAX_HSI_CHECKS; i++) {
        if (strncmp(jtext(a, i), "\u2718", strlen("\u2718")) == 0)
            base_copy_z(hsi_failing[nhsi_failing++], sizeof hsi_failing[0], jtext(a, i));
    }
    o = jobj_get(d, "source");
    base_copy_z(source_text, sizeof source_text, jobj_str(o, "text", ""));
    source_not_newest = json_object_get_boolean(jobj_get(o, "not_newest"));
    o = jobj_get(d, "apps");
    base_copy_z(apps_text, sizeof apps_text, jobj_str(o, "text", ""));
    apps_not_newest = json_object_get_boolean(jobj_get(o, "not_newest"));
    net_profiles = (int)jobj_int64(d, "network_profiles", 0);
    memory_bytes = jobj_int64(d, "memory_bytes", 0);
    esp_bytes = jobj_int64(d, "esp_bytes", 0);
    min_root_bytes = jobj_int64(d, "min_root_bytes", 0);
    a = jobj_get(d, "disks");
    for (ndisks = 0; ndisks < jlen(a) && ndisks < MAX_DISKS; ndisks++) {
        struct json_object *j = json_object_array_get_idx(a, (size_t)ndisks), *kids = jobj_get(j, "children");
        struct disk *k = &disks[ndisks];
        memset(k, 0, sizeof *k);
        int64_t free_tail = -1;
        const struct json_field df[] = {
            { "path", JSON_F_STR, k->path, sizeof k->path, 0 }, { "model", JSON_F_STR, k->model, sizeof k->model, 0 },
            { "serial", JSON_F_STR, k->serial, sizeof k->serial, 0 }, { "tran", JSON_F_STR, k->tran, sizeof k->tran, 0 },
            { "in_use", JSON_F_STR, k->in_use, sizeof k->in_use, 0 }, { "pttype", JSON_F_STR, k->pttype, sizeof k->pttype, 0 },
            { "fstype", JSON_F_STR, k->fstype, sizeof k->fstype, 0 }, { "free_tail", JSON_F_I64, &free_tail, 0, 0 },
            { "maintenance_windows", JSON_F_BOOL, &k->winmaint, 0, 0 }, { "removable", JSON_F_BOOL, &k->removable, 0, 0 },
        };
        jobj_decode_fields(j, df, sizeof df / sizeof df[0]);
        k->free_tail = free_tail;
        k->size = jobj_int64(j, "size", 0);
        k->log_sec = (int)jobj_int64(j, "log_sec", 0);
        for (k->nparts = 0; k->nparts < jlen(kids) && k->nparts < MAX_PARTS; k->nparts++) {
            struct json_object *p = json_object_array_get_idx(kids, (size_t)k->nparts), *m = jobj_get(p, "mountpoints");
            struct part *q = &k->parts[k->nparts];
            const struct json_field pf[] = {
                { "path", JSON_F_STR, q->path, sizeof q->path, 0 }, { "fstype", JSON_F_STR, q->fstype, sizeof q->fstype, 0 },
                { "label", JSON_F_STR, q->label, sizeof q->label, 0 }, { "parttypename", JSON_F_STR, q->type, sizeof q->type, 0 },
                { "maintenance_windows", JSON_F_BOOL, &q->winmaint, 0, 0 },
            };
            jobj_decode_fields(p, pf, sizeof pf / sizeof pf[0]);
            q->size = jobj_int64(p, "size", 0);
            for (int i = 0; i < jlen(m); i++) base_append(q->mounts, sizeof q->mounts, ",", "%s", jtext(m, i));
        }
    }
    json_object_put(d);
    described = 1;
    return 0;
}

/* The defaults that follow the system's language (modules: CJK fonts;
 * programs: with the desktop; the input method), unless chosen by hand. */
static void follow_language(int lang_changed)
{
    int li = c.lang >= 0 && c.lang < nlanguages ? c.lang : 0;
    if (lang_changed && !c.modules_touched)
        for (int i = 0; i < nmodules; i++) c.module_on[i] = modules[i].def[li];
    if (!c.containers_touched) {
        int desk = base_text_index(modules, sizeof modules[0], nmodules, "desktop");
        int on = desk >= 0 && c.module_on[desk];
        for (int i = 0; i < ncontainers; i++) c.container_on[i] = (unsigned char)(containers[i].def[0] && on);
    }
    if (lang_changed && !c.ime_touched) {
        int idx = base_text_index(imes, sizeof imes[0], nimes, strncmp(lang_code(li), "zh", 2) == 0 ? "zh" : "off");
        c.ime = idx >= 0 ? idx : 0;
    }
}

/* A storage role's or RAID profile's index by name (the first when unknown),
 * and the word at an index (the default word outside the list). */
static int vocab_index(const struct vocab *v, const char *name)
{
    int i = base_text_index(v->word, sizeof v->word[0], v->n, name);
    return i < 0 ? 0 : i;
}

static const char *vocab_word(const struct vocab *v, int idx)
{
    return idx >= 0 && idx < v->n ? v->word[idx] : v->def;
}

static const char *const venc_names[] = { [VENC_AUTO] = "auto", [VENC_LUKS] = "luks", [VENC_NONE] = "none" };

static const char *const rotation_labels[] = {
    N_("No rotation"), N_("90° counterclockwise"), N_("Upside down"), N_("90° clockwise")
};

static int primary_display(struct screen_output *out)
{
    return screen_output_get(0, out) == 0 && out->name[0] &&
           strcmp(out->name, "tty") != 0 && strcmp(out->name, "window") != 0;
}

static int parse_rotation_choice(const char *spec, char *conn, size_t csize, int *transform)
{
    const char *eq = spec ? strchr(spec, '=') : NULL;
    if (!eq || eq == spec || (size_t)(eq - spec) >= csize) return 0;
    int t = monitor_transform_from_name(eq + 1);
    if (t < 0) return 0;
    memcpy(conn, spec, (size_t)(eq - spec));
    conn[eq - spec] = '\0';
    if (transform) *transform = t;
    return 1;
}

static void set_defaults(void)
{
    c.lang = ui_lang;
    c.disk_mode = WHOLE;
    c.swap_gib = defaults.swap_gib;
    c.encrypt = ENC_PASS;
    c.secure_boot = tpm_setup_mode;
    c.boot_lock = c.ntp = c.rank = 1;
    c.copy_network = defaults.copy_network;
    c.machine = defaults.machine;
    c.hibernate = -1;
    c.nextra = 0;
    memset(c.extra, 0, sizeof c.extra);
    base_copy_z(c.array_name, sizeof c.array_name, "pool");
    c.array_raid = vocab_index(&storage_raids, storage_raids.def);
    c.array_role = vocab_index(&storage_roles, storage_roles.def);
    c.array_encrypt = VENC_AUTO;
    c.array_compute_storage = 0;
    c.winmaint_disk[0] = '\0';
    c.winmaint_gib = winmaint_default_gib;
    c.screen_rotation[0] = '\0';
    struct screen_output disp;
    struct monitor_conf mc;
    if (primary_display(&disp) && monitor_conf(disp.name, &mc) && mc.transform >= 0 && mc.transform < 4) {
        const char *tname = monitor_transform_name(mc.transform);
        if (tname) snprintf(c.screen_rotation, sizeof c.screen_rotation, "%s=%s", disp.name, tname);
    }
    for (size_t i = 0; i < sizeof text_opts / sizeof *text_opts; i++)
        if (text_opts[i].has_default) memcpy((char *)&c + text_opts[i].offset,
                                             (const char *)&defaults + text_opts[i].offset, text_opts[i].size);
    base_copy_z(c.cpu, sizeof c.cpu, "auto");
    memcpy(c.repo_on, defaults.repo_on, sizeof c.repo_on);
    follow_language(1);
}

/* A disk (or a partition of any disk) by its path (a struct's first member). */
static int disk_index(const char *path)
{
    return path[0] ? base_text_index(disks, sizeof disks[0], ndisks, path) : -1;
}

static const struct part *find_part(const char *path)
{
    for (int i = 0; i < ndisks && path[0]; i++) {
        int k = base_text_index(disks[i].parts, sizeof disks[i].parts[0], disks[i].nparts, path);
        if (k >= 0) return &disks[i].parts[k];
    }
    return NULL;
}

static void disk_text(const struct disk *k, char *out, size_t size)
{
    char sz[32];
    text_human_size(k->size, sz, sizeof sz);
    snprintf(out, size, "%-14s %10s  %s%s%s%s%s%s%s", k->path, sz, k->model[0] ? k->model : _("(no model name)"),
             k->tran[0] ? " (" : "", k->tran, k->tran[0] ? ")" : "",
             k->serial[0] ? " [" : "", k->serial, k->serial[0] ? "]" : "");
}

static void part_text(const struct part *p, char *out, size_t size)
{
    char sz[32];
    text_human_size(p->size, sz, sizeof sz);
    snprintf(out, size, "%-16s %10s  %-12s %s%s%s%s", p->path, sz, p->fstype[0] ? p->fstype : "-", p->type,
             p->label[0] ? "  \"" : "", p->label, p->label[0] ? "\"" : "");
    if (p->mounts[0]) base_append(out, size, "", _("  in use: %s"), p->mounts);
}

/* The steps, and what still keeps each from being right (locachy-install
 * --check has the last word: these are the ones to show before it). */
enum { S_NETWORK, S_DISK, S_ENCRYPTION, S_USER, S_REGION, S_SOFTWARE, S_SYSTEM, S_SUMMARY, NSTEPS };
static const char *const step_names[NSTEPS] = {
    N_("Network"), N_("Disk"), N_("Encryption"), N_("User"), N_("Region"), N_("Software"), N_("System"),
    N_("Summary"),
};

/* Whether s is a valid name of its kind: a user, a computer, a storage volume. */
enum { IDENT_USER, IDENT_HOST, IDENT_VOLUME };
static int valid_ident(const char *s, int kind)
{
    size_t n = strlen(s);
    if (kind == IDENT_USER) {
        if (!((*s >= 'a' && *s <= 'z') || *s == '_') || n > 31 ||
            strcmp(s, "root") == 0 || strcmp(s, "locachy-builder") == 0) return 0;
    } else if (kind == IDENT_HOST) {
        if (n < 1 || n > 63 || s[0] == '-' || s[n - 1] == '-') return 0;
    } else {
        if (n < 1 || n > 32 || !((s[0] >= 'a' && s[0] <= 'z') || (s[0] >= '0' && s[0] <= '9'))) return 0;
    }
    for (size_t i = 0; i < n; i++) {
        char ch = s[i];
        int ok = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' ||
                 (kind != IDENT_HOST && ch == '_') || (kind == IDENT_HOST && ch >= 'A' && ch <= 'Z') ||
                 (kind == IDENT_VOLUME && ch == '.');
        if (!ok) return 0;
    }
    return 1;
}

enum { E_TITLE = -1, E_NOTE = -2, E_WARN = -3, E_GAP = -4 };
enum {
    R_START_LANG = 1, R_START_KEYMAP, R_START_ROTATION, R_START_INSTALL, R_START_TERM, R_START_RESCUE, R_START_REBOOT, R_START_OFF,
    R_NET_SETUP, R_NET_COPY, R_NEXT,
    R_DISK_MODE, R_SWAP, R_ESP, R_ROOT, R_SWAP_PART, R_TERMINAL, R_RESCAN,
    R_ARR_NAME, R_ARR_RAID, R_ARR_ROLE, R_ARR_ENC, R_ARR_COMPUTE,
    R_WINMAINT_DISK, R_WINMAINT_GIB,
    R_ENC, R_PASS, R_SB, R_SB_MICROSOFT,
    R_USER, R_FULL_NAME, R_PASSWORD, R_HOST, R_LOCK,
    R_LANG, R_TZ, R_NTP, R_IME,
    R_MACHINE, R_KERNEL, R_LEVEL, R_CPU, R_RANK, R_UPD_REPO, R_UPD_BRANCH, R_APPS_REPO, R_APPS_BRANCH, R_HIBERNATE,
    R_INSTALL,
    R_DISK = 1000, R_EXTRA_DISK = 1500, R_MODULE = 2000, R_CONTAINER = 3000, R_REPO = 4000, R_PROBLEM = 5000,
};
static const struct {
    int row, optional;
    char *value;
    size_t size;
    const char *flag, *label, *title;
} partition_slots[] = {
    { R_ESP, 0, c.esp, sizeof c.esp, "--format-esp", N_("EFI system partition"), N_("The EFI system partition (formatted FAT32)") },
    { R_ROOT, 0, c.root, sizeof c.root, "--format-root", N_("Root partition"), N_("The root partition (formatted ext4)") },
    { R_SWAP_PART, 1, c.swap, sizeof c.swap, "--format-swap", N_("Swap partition"), N_("The swap partition (formatted)") },
};

static void extra_remove(int idx)
{
    if (idx < 0) return;
    memmove(&c.extra[idx], &c.extra[idx + 1], (size_t)(c.nextra - idx - 1) * sizeof c.extra[0]);
    c.nextra--;
    memset(&c.extra[c.nextra], 0, sizeof c.extra[0]);
}

static int array_members(char *out, size_t size, const char *sep)
{
    int n = 0;
    if (out) out[0] = '\0';
    for (int i = 0; i < c.nextra; i++) {
        if (c.extra[i].action != EXTRA_ARRAY) continue;
        if (out) base_append(out, size, sep, "%s", c.extra[i].disk);
        n++;
    }
    return n;
}

static int is_secondary_disk(int i)
{
    if (i < 0 || i >= ndisks) return 0;
    if (c.disk_mode == WHOLE && c.disk[0] && strcmp(disks[i].path, c.disk) == 0) return 0;
    if (c.disk_mode == PARTS) {
        for (int k = 0; k < disks[i].nparts; k++)
            for (size_t j = 0; j < sizeof partition_slots / sizeof *partition_slots; j++)
                if (partition_slots[j].value[0] && !strcmp(disks[i].parts[k].path, partition_slots[j].value)) return 0;
    }
    return 1;
}

static void prune_extra(int rescan)
{
    for (int i = 0; i < c.nextra;) {
        const struct extra_disk *e = &c.extra[i];
        if (!is_secondary_disk(disk_index(e->disk)) ||
            (rescan && e->action == EXTRA_ATTACH && !find_part(e->part))) extra_remove(i);
        else i++;
    }
}

static int part_attachable(const struct part *p)
{
    if (!p || p->mounts[0] || p->winmaint) return 0;
    if (strcasestr(p->type, "swap") || strcasestr(p->type, "efi system")) return 0;
    return strcmp(p->fstype, "ext4") == 0 || strcmp(p->fstype, "btrfs") == 0 || strcmp(p->fstype, "xfs") == 0 ||
           strcmp(p->fstype, "ntfs") == 0 || strcmp(p->fstype, "exfat") == 0 || strcmp(p->fstype, "vfat") == 0;
}

enum { WM_UNALLOCATED, WM_SYSTEM, WM_FORMAT, WM_ARRAY };
static const long long winmaint_overhead = 256LL << 20;

static struct winmaint_capacity {
    int mode;
    long long bytes, reserved, need;
} winmaint_capacity(const char *path, const struct disk *disk)
{
    struct winmaint_capacity cap = { .bytes = disk ? disk->free_tail : -1 };
    int i = base_text_index(c.extra, sizeof c.extra[0], c.nextra, path);
    int action = i < 0 ? EXTRA_NONE : c.extra[i].action;
    if (c.disk_mode == WHOLE && c.disk[0] && !strcmp(path, c.disk)) {
        cap.mode = WM_SYSTEM;
        /* Partitioning uses 1 MiB before the first partition and 2 MiB at the end. */
        cap.reserved = (3LL << 20) + esp_bytes + (long long)c.swap_gib * (1LL << 30) + min_root_bytes;
    } else if (action == EXTRA_FMT_EXT4 || action == EXTRA_FMT_BTRFS) {
        cap.mode = WM_FORMAT;
        cap.reserved = (1LL << 30) + (4LL << 20);
    } else if (action == EXTRA_ARRAY) cap.mode = WM_ARRAY;
    if (disk && (cap.mode == WM_SYSTEM || cap.mode == WM_FORMAT)) cap.bytes = disk->size;
    cap.need = cap.reserved;
    if (c.winmaint_disk[0] && !strcmp(path, c.winmaint_disk))
        cap.need += (long long)c.winmaint_gib * (1LL << 30) + winmaint_overhead;
    return cap;
}

static int volume_name_taken(const char *name, int first, int skip, int check_array)
{
    for (int i = first; i < c.nextra; i++)
        if (i != skip && c.extra[i].action != EXTRA_ARRAY && !strcmp(c.extra[i].name, name)) return 1;
    return check_array && !strcmp(c.array_name, name);
}

static int problem(int step, char *out, size_t size)
{
    out[0] = '\0';
    if (step == S_DISK) {
        if (c.disk_mode == WHOLE) {
            int i = disk_index(c.disk);
            long long bytes = winmaint_capacity(c.disk, NULL).need;
            if (i < 0) base_copy_z(out, size, _("Choose the disk to install on."));
            else if (disks[i].in_use[0]) base_copy_z(out, size, disks[i].in_use);
            else if (disks[i].winmaint) snprintf(out, size, _("%s holds Maintenance Windows partitions; installing here would erase them."), disks[i].path);
            else if (disks[i].size < bytes) {
                char need[32];
                text_human_size(bytes, need, sizeof need);
                snprintf(out, size, _("%s is too small: %s are needed."), disks[i].path, need);
            }
        } else if (c.disk_mode == PARTS) {
            const char *wm = NULL;
            int missing = 0, duplicate = 0;
            for (size_t k = 0; k < sizeof partition_slots / sizeof *partition_slots; k++) {
                const char *chosen = partition_slots[k].value;
                if (!chosen[0]) { missing |= !partition_slots[k].optional; continue; }
                const struct part *p = wm ? NULL : find_part(chosen);
                if (p && p->winmaint) wm = chosen;
                for (size_t j = 0; j < k; j++) duplicate |= !strcmp(chosen, partition_slots[j].value);
            }
            if (missing) base_copy_z(out, size, _("Choose the EFI system partition and the root partition."));
            else if (duplicate) base_copy_z(out, size, _("The partitions must be different ones."));
            else if (wm) snprintf(out, size, _("%s is a Maintenance Windows partition; installing here would erase it."), wm);
        }
        if (out[0]) return 1;
        int arr_count = array_members(NULL, 0, NULL);
        if (arr_count == 1) base_copy_z(out, size, _("Btrfs array needs at least 2 disks."));
        else if (arr_count >= 2 && !valid_ident(c.array_name, IDENT_VOLUME))
            base_copy_z(out, size, _("The Btrfs array name must use lowercase letters, digits, ., _ or -."));
        else if (arr_count >= 2 && !strcmp(vocab_word(&storage_raids, c.array_raid), "raid10") && arr_count < 4)
            base_copy_z(out, size, _("Btrfs RAID10 requires at least 4 disks."));
        else if (arr_count >= 2 && c.array_compute_storage && !strcmp(vocab_word(&storage_roles, c.array_role), "data"))
            base_copy_z(out, size, _("Default Compute storage needs role shared or compute."));
        if (out[0]) return 1;
        int compute_count = arr_count >= 2 && c.array_compute_storage;
        for (int i = 0; i < c.nextra; i++) {
            const struct extra_disk *e = &c.extra[i];
            int di = disk_index(e->disk);
            if (di < 0 || !is_secondary_disk(di))
                snprintf(out, size, _("%s is no longer available as an additional disk."), e->disk);
            else if (disks[di].in_use[0]) base_copy_z(out, size, disks[di].in_use);
            else if (e->action != EXTRA_ATTACH && disks[di].winmaint)
                snprintf(out, size, _("%s holds Maintenance Windows partitions and cannot be formatted."), e->disk);
            else if (e->action == EXTRA_ARRAY) continue;
            else if (!valid_ident(e->name, IDENT_VOLUME)) snprintf(out, size, _("Invalid volume name for %s."), e->disk);
            else if (e->action == EXTRA_ATTACH && !part_attachable(find_part(e->part)))
                snprintf(out, size, _("%s cannot be attached (choose a supported partition)."), e->part[0] ? e->part : e->disk);
            else if (e->compute_storage && !strcmp(vocab_word(&storage_roles, e->role), "data"))
                snprintf(out, size, _("Volume %s: default Compute storage needs role shared or compute."), e->name);
            else if (volume_name_taken(e->name, i + 1, -1, arr_count >= 2))
                snprintf(out, size, _("Duplicate volume name: %s."), e->name);
            else { compute_count += e->compute_storage != 0; continue; }
            return 1;
        }
        if (compute_count > 1) base_copy_z(out, size, _("Only one volume may be the default Compute storage."));
        else if (c.winmaint_disk[0]) {
            int wi = disk_index(c.winmaint_disk);
            if (wi < 0) snprintf(out, size, _("Maintenance Windows disk %s is not present."), c.winmaint_disk);
            else if (c.winmaint_gib < winmaint_min_gib || c.winmaint_gib > winmaint_max_gib)
                snprintf(out, size, _("Windows C: size must be between %d and %d GiB."), winmaint_min_gib, winmaint_max_gib);
            else if (disks[wi].log_sec > 0 && disks[wi].log_sec != 512)
                snprintf(out, size, _("%s uses %d-byte sectors; Maintenance Windows needs a disk with 512-byte sectors."), c.winmaint_disk, disks[wi].log_sec);
            else {
                struct winmaint_capacity cap = winmaint_capacity(c.winmaint_disk, &disks[wi]);
                const char *pt = disks[wi].pttype;
                char need_s[32], have_s[32];
                text_human_size(cap.need, need_s, sizeof need_s);
                if (cap.mode == WM_SYSTEM) { /* checked with the whole-disk choice above */ }
                else if (!is_secondary_disk(wi)) base_copy_z(out, size, _("Maintenance Windows on the system disk requires whole-disk installation."));
                else if (disks[wi].in_use[0]) base_copy_z(out, size, disks[wi].in_use);
                else if (cap.mode == WM_ARRAY) snprintf(out, size, _("%s cannot host both Maintenance Windows and a Btrfs array."), c.winmaint_disk);
                else if (cap.mode == WM_FORMAT) {
                    if (cap.bytes < cap.need)
                        snprintf(out, size, _("%s needs at least %s for the formatted volume and Maintenance Windows."), c.winmaint_disk, need_s);
                } else if (disks[wi].winmaint) snprintf(out, size, _("%s already holds Maintenance Windows partitions."), c.winmaint_disk);
                else if (!pt[0] && !disks[wi].nparts && disks[wi].fstype[0])
                    snprintf(out, size, _("%s has a whole-disk filesystem (%s); Maintenance Windows would overwrite it."), c.winmaint_disk, disks[wi].fstype);
                else if (pt[0] && strcmp(pt, "gpt"))
                    snprintf(out, size, _("%s has a partition table of type %s; Maintenance Windows needs GPT."), c.winmaint_disk, !strcmp(pt, "dos") ? "MBR (dos)" : pt);
                else if (cap.bytes < 0) snprintf(out, size, _("The unallocated space at the end of %s cannot be measured."), c.winmaint_disk);
                else if (cap.bytes < cap.need) {
                    text_human_size(cap.bytes, have_s, sizeof have_s);
                    snprintf(out, size, _("%s needs at least %s unallocated after its last partition for Maintenance Windows (%s there)."),
                             c.winmaint_disk, need_s, have_s);
                }
            }
        }
    } else if (step == S_ENCRYPTION && c.encrypt != ENC_OFF && !c.passphrase[0]) {
        base_copy_z(out, size, _("Set the disk passphrase."));
    } else if (step == S_USER) {
        if (!valid_ident(c.user, IDENT_USER)) base_copy_z(out, size, _("The user name: small letters, digits, - and _, starting with a letter."));
        else if (!c.password[0]) base_copy_z(out, size, _("Set the user's password."));
        else if (!valid_ident(c.hostname, IDENT_HOST)) base_copy_z(out, size, _("The computer's name: letters, digits and -, up to 63."));
    }
    return out[0] != '\0';
}

/* A page: lines of titles, notes and items (what can be selected: an id
 * from the R_ ones), built from the choices each time it is drawn. */
struct entry {
    int id;
    char text[512];
};
static struct entry entries[MAX_ENTRIES];
static int nentries;

__attribute__((format(printf, 2, 3))) static void add(int id, const char *fmt, ...)
{
    if (nentries == MAX_ENTRIES) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(entries[nentries].text, sizeof entries[0].text, fmt, ap);
    va_end(ap);
    entries[nentries++].id = id;
}

/* An item: its label, padded to the column of the values, and its value. */
__attribute__((format(printf, 4, 5))) static void add_value(int id, const char *label, int adjust, const char *fmt, ...)
{
    char pad[160], value[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(value, sizeof value, fmt, ap);
    va_end(ap);
    add(id, adjust ? "%s < %s >" : "%s %s", ui_pad(pad, sizeof pad, label, LABEL_CELLS), value);
}

/* Text over as many lines as it takes, width cells each, broken at spaces
 * where there are some (Chinese has none: anywhere). */
static void add_wrapped(int id, const char *text, int width)
{
    for (const char *s = text; *s;) {
        size_t advance, n = ui_wrap_cut(s, width, sizeof entries[0].text - 1, &advance);
        add(id, "%.*s", (int)n, s);
        s += advance;
    }
}

/* val, or "auto (detected)" when is_auto (the packages' CPU level, the own
 * builds' CPU); two can be in use at a time. */
static const char *auto_label(int is_auto, const char *val, const char *detected)
{
    static char buf[2][96];
    static int slot;
    if (!is_auto) return val;
    slot ^= 1;
    snprintf(buf[slot], sizeof buf[slot], _("auto (%s)"), detected);
    return buf[slot];
}

static const char *machine_label(void)
{
    const struct named *m = &machines[c.machine];
    return !nmachines ? "-" : m->text[0] ? m->text : m->name;
}

static const char *kernel_label(void)
{
    static char buf[160];
    snprintf(buf, sizeof buf, kernels[c.kernel].flag ? _("%s (this session runs on it)") : _("%s (not tried on this computer)"),
             kernels[c.kernel].name);
    return buf;
}

/* A choice row declares its storage and kind once; rows with external effects
 * still run their own action. Repositories are a repeated byte-valued toggle. */
static const char *const disk_modes[] = {
    N_("the whole of a disk"), N_("partitions chosen here"), N_("filesystems mounted at /mnt"),
};
static const char *const encryption_modes[] = {
    N_("off"), N_("with a passphrase"), N_("passphrase and TPM auto-unlock"),
};
static const char *const volume_encryption[] = { N_("auto (follow system)"), N_("LUKS2"), N_("none") };

static const struct ui_field_spec wizard_fields[R_INSTALL] = {
    [R_NET_COPY] = { .id = R_NET_COPY, .kind = UI_FIELD_TOGGLE, .offset = offsetof(struct choices, copy_network), .size = sizeof c.copy_network, .label = NULL },
    [R_PASS] = { .id = R_PASS, .kind = UI_FIELD_TEXT, .offset = offsetof(struct choices, passphrase), .size = sizeof c.passphrase, .label = N_("Passphrase"), .prompt = N_("Disk passphrase:") },
    [R_SB] = { .id = R_SB, .kind = UI_FIELD_TOGGLE, .offset = offsetof(struct choices, secure_boot), .size = sizeof c.secure_boot, .label = N_("Secure Boot with this computer's own keys") },
    [R_SB_MICROSOFT] = { .id = R_SB_MICROSOFT, .kind = UI_FIELD_TOGGLE, .offset = offsetof(struct choices, secure_boot_microsoft), .size = sizeof c.secure_boot_microsoft, .label = N_("Microsoft's keys too") },
    [R_USER] = { .id = R_USER, .kind = UI_FIELD_TEXT, .offset = offsetof(struct choices, user), .size = sizeof c.user, .label = N_("User name"), .prompt = N_("User name:") },
    [R_FULL_NAME] = { .id = R_FULL_NAME, .kind = UI_FIELD_TEXT, .offset = offsetof(struct choices, full_name), .size = sizeof c.full_name, .label = N_("Full name"), .prompt = N_("Full name:") },
    [R_PASSWORD] = { .id = R_PASSWORD, .kind = UI_FIELD_TEXT, .offset = offsetof(struct choices, password), .size = sizeof c.password, .label = N_("Password"), .prompt = N_("The user's password:") },
    [R_HOST] = { .id = R_HOST, .kind = UI_FIELD_TEXT, .offset = offsetof(struct choices, hostname), .size = sizeof c.hostname, .label = N_("Computer name"), .prompt = N_("Computer name:") },
    [R_LOCK] = { .id = R_LOCK, .kind = UI_FIELD_TOGGLE, .offset = offsetof(struct choices, boot_lock), .size = sizeof c.boot_lock, .label = N_("Lock the screen at power-on") },
    [R_NTP] = { .id = R_NTP, .kind = UI_FIELD_TOGGLE, .offset = offsetof(struct choices, ntp), .size = sizeof c.ntp, .label = N_("Network time") },
    [R_RANK] = { .id = R_RANK, .kind = UI_FIELD_TOGGLE, .offset = offsetof(struct choices, rank), .size = sizeof c.rank, .label = N_("Rank the mirrors first") },
    [R_UPD_REPO] = { .id = R_UPD_REPO, .kind = UI_FIELD_TEXT, .offset = offsetof(struct choices, update_repo), .size = sizeof c.update_repo, .label = N_("Updates from"), .prompt = N_("Updates from (a git URL, or off):") },
    [R_UPD_BRANCH] = { .id = R_UPD_BRANCH, .kind = UI_FIELD_TEXT, .offset = offsetof(struct choices, update_branch), .size = sizeof c.update_branch, .label = N_("Branch"), .prompt = N_("Branch:") },
    [R_APPS_REPO] = { .id = R_APPS_REPO, .kind = UI_FIELD_TEXT, .offset = offsetof(struct choices, apps_repo), .size = sizeof c.apps_repo, .label = N_("App presets from"), .prompt = N_("App presets from (a git URL, or off):") },
    [R_APPS_BRANCH] = { .id = R_APPS_BRANCH, .kind = UI_FIELD_TEXT, .offset = offsetof(struct choices, apps_branch), .size = sizeof c.apps_branch, .label = N_("App presets branch"), .prompt = N_("App presets branch:") },
    [R_DISK_MODE] = { .id = R_DISK_MODE, .kind = UI_FIELD_CHOICE, .offset = offsetof(struct choices, disk_mode), .size = sizeof c.disk_mode, .label = N_("Install on"), .options = disk_modes, .noptions = sizeof disk_modes / sizeof *disk_modes },
    [R_ENC] = { .id = R_ENC, .kind = UI_FIELD_CHOICE, .offset = offsetof(struct choices, encrypt), .size = sizeof c.encrypt, .label = N_("Encrypt the disk"), .options = encryption_modes, .noptions = sizeof encryption_modes / sizeof *encryption_modes },
    [R_ARR_RAID] = { .id = R_ARR_RAID, .kind = UI_FIELD_CHOICE, .offset = offsetof(struct choices, array_raid), .size = sizeof c.array_raid, .label = N_("Array RAID mode") },
    [R_ARR_ROLE] = { .id = R_ARR_ROLE, .kind = UI_FIELD_CHOICE, .offset = offsetof(struct choices, array_role), .size = sizeof c.array_role, .label = N_("Array role") },
    [R_ARR_ENC] = { .id = R_ARR_ENC, .kind = UI_FIELD_CHOICE, .offset = offsetof(struct choices, array_encrypt), .size = sizeof c.array_encrypt, .label = N_("Array encryption"), .options = volume_encryption, .noptions = sizeof volume_encryption / sizeof *volume_encryption },
    [R_IME] = { .id = R_IME, .kind = UI_FIELD_CHOICE, .offset = offsetof(struct choices, ime), .size = sizeof c.ime, .label = N_("Input method") },
    [R_MACHINE] = { .id = R_MACHINE, .kind = UI_FIELD_CHOICE, .offset = offsetof(struct choices, machine), .size = sizeof c.machine, .label = N_("Machine profile") },
    [R_KERNEL] = { .id = R_KERNEL, .kind = UI_FIELD_CHOICE, .offset = offsetof(struct choices, kernel), .size = sizeof c.kernel, .label = N_("Kernel") },
    [R_LEVEL] = { .id = R_LEVEL, .kind = UI_FIELD_CHOICE, .offset = offsetof(struct choices, level), .size = sizeof c.level, .label = N_("Packages' CPU level") },
    [R_ARR_COMPUTE] = { .id = R_ARR_COMPUTE, .kind = UI_FIELD_TOGGLE, .offset = offsetof(struct choices, array_compute_storage), .size = sizeof c.array_compute_storage, .label = N_("Array as Compute storage") },
    [R_START_LANG] = { .kind = UI_FIELD_CHOICE },
    [R_START_ROTATION] = { .kind = UI_FIELD_CHOICE },
    [R_LANG] = { .kind = UI_FIELD_CHOICE },
    [R_SWAP] = { .id = R_SWAP, .kind = UI_FIELD_INT, .offset = offsetof(struct choices, swap_gib), .size = sizeof c.swap_gib, .max = 1024 },
    [R_WINMAINT_DISK] = { .kind = UI_FIELD_CHOICE },
    [R_WINMAINT_GIB] = { .kind = UI_FIELD_CHOICE },
};
static const struct ui_field_spec *wizard_field(int id)
{
    return id > 0 && id < R_INSTALL && (wizard_fields[id].size || wizard_fields[id].kind == UI_FIELD_CHOICE)
         ? &wizard_fields[id] : NULL;
}

static void add_fields(int first, int last)
{
    for (int id = first; id <= last; id++) {
        if (id >= R_REPO && id < R_REPO + nrepos) {
            char label[128];
            snprintf(label, sizeof label, _("Repository section %s"), repo_names[id - R_REPO]);
            add_value(id, label, 1, "%s", c.repo_on[id - R_REPO] ? _("yes") : _("no"));
            continue;
        }
        const struct ui_field_spec *spec = wizard_field(id);
        if (!spec || !spec->label) continue;
        struct ui_field f;
        ui_form_emit_fields(&f, 1, spec, 1, &c, 0, NULL);
        const char *label = _(f.label), *value = f.text;
        char text[128];
        if (f.kind == UI_FIELD_TOGGLE) value = *f.ival ? _("yes") : _("no");
        else if (f.kind == UI_FIELD_CHOICE) {
            int i = *f.ival;
            if (f.choices) value = _(f.choices[i]);
            else switch (id) {
            case R_ARR_RAID: value = vocab_word(&storage_raids, i); break;
            case R_ARR_ROLE: value = vocab_word(&storage_roles, i); break;
            case R_IME: value = nimes ? imes[i].text : "-"; break;
            case R_MACHINE:
                value = machine_label();
                if (i && i == defaults.machine) { snprintf(text, sizeof text, _("%s, recognised"), value); value = text; }
                break;
            case R_KERNEL: value = kernel_label(); break;
            case R_LEVEL: value = auto_label(!i, i ? levels[i - 1] : "", level_auto); break;
            default: value = ""; break;
            }
        }
        if (id == R_PASS || id == R_PASSWORD) {
            if (!value[0]) value = _("not set");
            else {
                snprintf(text, sizeof text, P_("set (%d character)", "set (%d characters)", (unsigned long)strlen(value)),
                         (int)strlen(value));
                value = text;
            }
        } else if (id == R_FULL_NAME && !value[0]) value = "-";
        int adjust = f.kind == UI_FIELD_TOGGLE || f.kind == UI_FIELD_CHOICE;
        if (id == R_LOCK && c.encrypt == ENC_TPM) { value = _("yes (the TPM opens the disk)"); adjust = 0; }
        add_value(id, label, adjust, "%s", value);
    }
}

static void extra_disk_summary(const struct extra_disk *e, char *out, size_t size)
{
    if (!e || e->action == EXTRA_NONE) { base_copy_z(out, size, _("leave untouched")); return; }
    const char *comp = (e->action == EXTRA_ARRAY ? c.array_compute_storage : e->compute_storage) ? _(" *compute") : "";
    if (e->action == EXTRA_ATTACH) {
        const struct part *p = find_part(e->part);
        snprintf(out, size, _("attach %s (%s) as %s [%s]%s"), e->part, p && p->fstype[0] ? p->fstype : "?",
                 e->name, vocab_word(&storage_roles, e->role), comp);
    } else if (e->action == EXTRA_FMT_EXT4 || e->action == EXTRA_FMT_BTRFS) {
        snprintf(out, size, _("format (%s, %s) as %s [%s]%s"), e->action == EXTRA_FMT_BTRFS ? "btrfs" : "ext4",
                 venc_names[e->encrypt], e->name, vocab_word(&storage_roles, e->role), comp);
    } else {
        snprintf(out, size, _("array (%s, %s) as %s [%s]%s"), vocab_word(&storage_raids, c.array_raid),
                 venc_names[c.array_encrypt], c.array_name, vocab_word(&storage_roles, c.array_role), comp);
    }
}

static void winmaint_label(char *out, size_t size)
{
    if (!c.winmaint_disk[0]) base_copy_z(out, size, _("off"));
    else {
        int mode = winmaint_capacity(c.winmaint_disk, NULL).mode;
        snprintf(out, size, mode == WM_SYSTEM ? _("on system disk (%s)") :
                 mode == WM_FORMAT ? _("on %s (reserved tail)") : _("on %s"), c.winmaint_disk);
    }
}

/* Join selected names from items[] with sep (fallback empty when none). */
static void join_chosen(char *out, size_t size, int which, const char *sep, const char *empty)
{
    const struct session_list *list = &session_lists[which];
    const unsigned char *on = (const unsigned char *)&c + list->offset;
    out[0] = '\0';
    for (int i = 0; i < *list->count; i++)
        if (on[i]) base_append(out, size, sep, "%s", (const char *)list->rows + (size_t)i * list->stride);
    if (!out[0] && empty) snprintf(out, size, "%s", empty);
}

/* What will be erased (and what is kept attached), a line each (for the summary and confirmation). */
static void add_erased(void)
{
    char line[512];
    if (c.disk_mode == WHOLE) {
        int i = disk_index(c.disk);
        for (int k = 0; i >= 0 && k < disks[i].nparts; k++) {
            part_text(&disks[i].parts[k], line, sizeof line);
            add(E_WARN, _("    erased: %s"), line);
        }
    } else if (c.disk_mode == PARTS) {
        for (size_t k = 0; k < sizeof partition_slots / sizeof *partition_slots; k++) {
            const struct part *p = find_part(partition_slots[k].value);
            if (!p) continue;
            part_text(p, line, sizeof line);
            add(E_WARN, _("    formatted: %s"), line);
        }
    }
    for (int e = 0; e < c.nextra; e++) {
        const struct extra_disk *ex = &c.extra[e];
        const char *vname = ex->action == EXTRA_ARRAY ? c.array_name : ex->name;
        if (ex->action == EXTRA_ATTACH) {
            const struct part *p = find_part(ex->part);
            if (p) { part_text(p, line, sizeof line); add(E_NOTE, _("    attached (keep data, volume %s): %s"), vname, line); }
            else if (ex->part[0]) add(E_NOTE, _("    attached (keep data, volume %s): %s"), vname, ex->part);
        } else if (ex->action == EXTRA_FMT_EXT4 || ex->action == EXTRA_FMT_BTRFS || ex->action == EXTRA_ARRAY) {
            int di = disk_index(ex->disk);
            if (di >= 0) {
                int with_wm = (ex->action == EXTRA_FMT_EXT4 || ex->action == EXTRA_FMT_BTRFS) &&
                              c.winmaint_disk[0] && !strcmp(c.winmaint_disk, ex->disk);
                disk_text(&disks[di], line, sizeof line);
                add(E_WARN, with_wm ? _("    erased (volume %s, Maintenance Windows tail): %s")
                                    : _("    erased (volume %s): %s"), vname, line);
                for (int k = 0; k < disks[di].nparts; k++) {
                    part_text(&disks[di].parts[k], line, sizeof line);
                    add(E_WARN, _("      erased (volume %s): %s"), vname, line);
                }
            }
        }
    }
}

/* Build the entries for any wizard step (0..NSTEPS-1), or the start page (step < 0). */
static void build_step(int step, int width)
{
    char line[1024], list[512], why[256], pad[96], size[32];
    nentries = 0;
    if (step < 0) {
        add(E_TITLE, "%s", _("Install LOCachy on this computer"));
        add(E_GAP, " ");
        add_value(R_START_LANG, _("Language"), 1, "%s", lang_label(ui_lang));
        add_value(R_START_KEYMAP, _("Keyboard layout"), 0, "%s", c.keymap);
        struct screen_output disp;
        if (primary_display(&disp)) {
            char conn[32], rot[128];
            int t;
            if (parse_rotation_choice(c.screen_rotation, conn, sizeof conn, &t) && !strcmp(conn, disp.name))
                base_copy_z(rot, sizeof rot, _(rotation_labels[t]));
            else {
                int eff = disp.transform & 3;
                if (eff >= 0 && eff < 4) snprintf(rot, sizeof rot, _("Automatic (%s)"), _(rotation_labels[eff]));
                else base_copy_z(rot, sizeof rot, _("Automatic"));
            }
            add_value(R_START_ROTATION, _("Screen rotation"), 1, "%s", rot);
        }
        add(E_GAP, " ");
        add(R_START_INSTALL, "%s", _("Install LOCachy"));
        add(R_START_TERM, "%s", _("Terminal (a root shell, for repairs)"));
        add(R_START_RESCUE, "%s", _("Rescue mode"));
        add(R_START_REBOOT, "%s", _("Reboot"));
        add(R_START_OFF, "%s", _("Power off"));
        add(E_GAP, " ");
        add_wrapped(E_NOTE, _("The terminal is a root shell on this live system: nmtui, cryptsetup, arch-chroot, "
                              "locachy-install --help. exit comes back here."), width);
        return;
    }
    add(E_TITLE, "%s", step == S_SOFTWARE ? _("Modules") :
        _(step_names[step >= 0 && step < NSTEPS ? step : S_SUMMARY]));
    switch (step) {
    case S_NETWORK: {
        struct status_fields st;
        base_status_fields(&st);
        add_wrapped(E_NOTE, _("The installation downloads its packages: it needs the network."), width);
        add_value(E_NOTE, _("Now"), 0, "%s %s", st.network[0] ? st.network : _("not connected"), st.address);
        add_value(R_NET_SETUP, _("Set up Wi-Fi or a wire"), 0, "%s", _("Enter: nmtui"));
        add_value(R_NET_COPY, _("Saved networks for the system"), 1,
                  P_("%s (%d network saved here)", "%s (%d networks saved here)", (unsigned long)net_profiles),
                  c.copy_network ? _("yes") : _("no"), net_profiles);
        break;
    }
    case S_DISK: {
        add_fields(R_DISK_MODE, R_DISK_MODE);
        if (c.disk_mode == WHOLE) {
            add_wrapped(E_NOTE, _("Everything on the chosen disk is erased; it gets an EFI system partition, swap and the root."), width);
            for (int i = 0; i < ndisks; i++) {
                int on = strcmp(disks[i].path, c.disk) == 0;
                disk_text(&disks[i], line, sizeof line);
                add(R_DISK + i, "(%c) %s%s%s", on ? '*' : ' ', line, disks[i].removable ? _("  removable") : "",
                    disks[i].in_use[0] ? _("  in use") : "");
                for (int k = 0; on && k < disks[i].nparts; k++) {
                    part_text(&disks[i].parts[k], list, sizeof list);
                    add(E_WARN, _("      erased: %s"), list);
                }
                if (on && !disks[i].nparts) add(E_NOTE, "      %s", _("no partitions on it"));
            }
            if (!ndisks) add(E_WARN, "%s", _("No disk to install on was found (the live medium is not one)."));
            add_value(R_SWAP, _("Swap"), 1, P_("%d GiB", "%d GiB", (unsigned long)c.swap_gib), c.swap_gib);
            text_human_size(memory_bytes, size, sizeof size);
            snprintf(line, sizeof line, _("Hibernation writes the memory into the swap: this computer has %s."), size);
            add_wrapped(E_NOTE, line, width);
        } else if (c.disk_mode == PARTS) {
            for (size_t k = 0; k < sizeof partition_slots / sizeof *partition_slots; k++)
                add_value(partition_slots[k].row, _(partition_slots[k].label), 0, "%s", partition_slots[k].value[0] ?
                          partition_slots[k].value : partition_slots[k].optional ? _("none") : _("Enter: choose"));
            add_wrapped(E_WARN, _("Each of them is formatted: what is on it is lost."), width);
        } else {
            add_wrapped(E_NOTE, _("Prepared in the terminal: an empty ext4 labelled locachy-root at /mnt, an empty FAT32 at /mnt/efi."), width);
            add_value(R_TERMINAL, _("Terminal"), 0, "%s", _("Enter: open it"));
        }
        int any_secondary = 0;
        for (int i = 0; ndisks > 1 && i < ndisks; i++) any_secondary |= is_secondary_disk(i);
        if (any_secondary) {
            add(E_GAP, " ");
            add(E_TITLE, "%s", _("Additional disks & arrays"));
            for (int i = 0; i < ndisks; i++) {
                if (!is_secondary_disk(i)) continue;
                int ei = base_text_index(c.extra, sizeof c.extra[0], c.nextra, disks[i].path);
                extra_disk_summary(ei >= 0 ? &c.extra[ei] : NULL, why, sizeof why);
                text_human_size(disks[i].size, size, sizeof size);
                snprintf(line, sizeof line, "%.63s (%.31s)", disks[i].path, size);
                add_value(R_EXTRA_DISK + i, line, 0, "%s", why);
            }
            int arr = array_members(NULL, 0, NULL);
            if (arr >= 2) {
                add_value(R_ARR_NAME, _("Btrfs array name"), 0, "%s", c.array_name);
                add_fields(R_ARR_RAID, strcmp(vocab_word(&storage_roles, c.array_role), "data") ? R_ARR_COMPUTE : R_ARR_ENC);
            } else if (arr == 1) add(E_WARN, "%s", _("Btrfs array needs at least 2 disks."));
        }
        if (ndisks > 0 && has_winmaint) {
            add(E_GAP, " ");
            add(E_TITLE, "%s", _("Maintenance Windows"));
            winmaint_label(why, sizeof why);
            add_value(R_WINMAINT_DISK, _("Hosted on"), 1, "%s", why);
            if (c.winmaint_disk[0]) {
                add_value(R_WINMAINT_GIB, _("Windows C: size"), 1, P_("%d GiB", "%d GiB", (unsigned long)c.winmaint_gib), c.winmaint_gib);
                if (winmaint_capacity(c.winmaint_disk, NULL).mode == WM_FORMAT) {
                    snprintf(line, sizeof line, _("Formatting %s reserves the tail for Maintenance Windows."), c.winmaint_disk);
                    add_wrapped(E_NOTE, line, width);
                }
            }
        }
        add(E_GAP, " ");
        add_value(R_RESCAN, _("Disks changed"), 0, "%s", _("Enter: look again"));
        break;
    }
    case S_ENCRYPTION:
        add_fields(R_ENC, R_ENC);
        if (c.encrypt != ENC_OFF) {
            add_fields(R_PASS, R_PASS);
            /* TRANSLATORS: %s is the selected keyboard layout name (e.g. us, de). */
            snprintf(why, sizeof why,
                     _("Typed at every power-on, with the keyboard as here (layout %s). Ten characters or more."),
                     c.keymap[0] ? c.keymap : "us");
            add_wrapped(E_NOTE, why, width);
        }
        add_wrapped(E_NOTE, tpm_advice, width);
        if (tpm_setup_mode) {
            add_fields(R_SB, c.secure_boot ? R_SB_MICROSOFT : R_SB);
            add_wrapped(E_NOTE, _("The firmware is in setup mode: its Secure Boot keys can be this computer's own. "
                                  "Then, with Secure Boot on, only boot images signed here start, and the TPM opens "
                                  "the disk for them alone. Microsoft's keys too: Windows, Microsoft-signed boot "
                                  "media, and the firmware drivers some computers need."), width);
        }
        if (hsi_id[0]) {
            /* TRANSLATORS: %s is fwupd's Host Security ID, such as HSI:1 (v2.0.16). */
            snprintf(why, sizeof why, _("Host security (fwupd): %s"), hsi_id);
            add_wrapped(E_NOTE, why, width);
            for (int i = 0; i < nhsi_failing; i++) add_wrapped(E_NOTE, hsi_failing[i], width);
        }
        break;
    case S_USER: add_fields(R_USER, R_LOCK); break;
    case S_REGION:
        add_value(R_LANG, _("Language"), 1, "%s", lang_label(c.lang));
        add_value(R_TZ, _("Time zone"), 0, "%s", !strcmp(c.timezone, "auto") ? _("automatic (from the network)") : c.timezone);
        add_fields(R_NTP, R_IME);
        break;
    case S_SOFTWARE:
        for (int i = 0; i < nmodules; i++)
            add(R_MODULE + i, "[%c] %s %s", c.module_on[i] ? 'x' : ' ', ui_pad(pad, sizeof pad, modules[i].name, 12), modules[i].text);
        add(E_GAP, " ");
        add(E_TITLE, "%s", _("Programs"));
        for (int i = 0; i < ncontainers; i++)
            add(R_CONTAINER + i, "[%c] %s %s", c.container_on[i] ? 'x' : ' ', ui_pad(pad, sizeof pad, containers[i].name, 12),
                containers[i].flag ? _("a host program") : _("in a container"));
        break;
    case S_SYSTEM:
        add_fields(R_MACHINE, nkernels > 1 ? R_KERNEL : R_MACHINE);
        if (nkernels > 1) {
            const char *source = kernels[c.kernel].text;
            snprintf(line, sizeof line, _("The kernel comes from %s."), source[0] ? source : _("the distribution's repositories"));
            add_wrapped(E_NOTE, line, width);
        }
        add_fields(R_LEVEL, R_LEVEL);
        add_value(R_CPU, _("Own builds for the CPU"), 0, "%s", auto_label(strcmp(c.cpu, "auto") == 0, c.cpu, cpu_model));
        add_fields(R_REPO, R_REPO + nrepos - 1);
        add_fields(R_RANK, R_APPS_BRANCH);
        snprintf(line, sizeof line, P_("%d second", "%d seconds", (unsigned long)c.hibernate), c.hibernate);
        add_value(R_HIBERNATE, _("Hibernate after"), 0, "%s", c.hibernate < 0 ? _("as the system has it") : line);
        break;
    default: {
        int problems = 0;
        for (int s = 0; s < NSTEPS; s++)
            if (problem(s, why, sizeof why)) { add(R_PROBLEM + s, "! %s: %s", _(step_names[s]), why); problems++; }
        if (!problems) add(E_NOTE, "%s", _("Nothing is missing. Install asks once more before it writes anything."));
        add(E_GAP, " ");
        if (c.disk_mode == WHOLE) {
            int i = disk_index(c.disk);
            if (i >= 0) {
                disk_text(&disks[i], list, sizeof list);
                snprintf(line, sizeof line, P_("all of %s; swap %d GiB", "all of %s; swap %d GiB", (unsigned long)c.swap_gib), list, c.swap_gib);
            } else base_copy_z(line, sizeof line, _("not chosen"));
        } else if (c.disk_mode == PARTS) {
            snprintf(line, sizeof line, _("EFI %s, root %s, swap %s"), c.esp[0] ? c.esp : "?", c.root[0] ? c.root : "?",
                     c.swap[0] ? c.swap : _("none"));
        } else base_copy_z(line, sizeof line, _("the filesystems mounted at /mnt and /mnt/efi"));
        add_value(E_NOTE, _("Disk"), 0, "%s", line);
        if (c.nextra > 0) {
            char arr_devs[512];
            for (int e = 0; e < c.nextra; e++) {
                if (c.extra[e].action == EXTRA_ARRAY) continue;
                extra_disk_summary(&c.extra[e], list, sizeof list);
                add_value(E_NOTE, _("Storage volume"), 0, "%s: %s", c.extra[e].disk, list);
            }
            if (array_members(arr_devs, sizeof arr_devs, " + ") > 0)
                add_value(E_NOTE, _("Btrfs array"), 0, _("%s (%s, %s, %s) on %s%s"), c.array_name,
                          vocab_word(&storage_raids, c.array_raid), venc_names[c.array_encrypt],
                          vocab_word(&storage_roles, c.array_role), arr_devs, c.array_compute_storage ? _(" [Compute storage]") : "");
        }
        if (c.winmaint_disk[0]) {
            winmaint_label(why, sizeof why);
            add_value(E_NOTE, _("Maintenance Windows"), 0, _("%s, Windows C: %d GiB"), why, c.winmaint_gib);
        }
        add_erased();
        add_value(E_NOTE, _("Encryption"), 0, "%s", _(encryption_modes[c.encrypt]));
        if (tpm_setup_mode)
            add_value(E_NOTE, _("Secure Boot"), 0, "%s", !c.secure_boot ? _("as the firmware has it") :
                      c.secure_boot_microsoft ? _("this computer's own keys and Microsoft's") : _("this computer's own keys"));
        add_value(E_NOTE, _("User"), 0, _("%s%s%s%s on %s; lock at power-on: %s"), c.user, c.full_name[0] ? " (" : "",
                  c.full_name, c.full_name[0] ? ")" : "", c.hostname, (c.boot_lock || c.encrypt == ENC_TPM) ? _("yes") : _("no"));
        add_value(E_NOTE, _("Region"), 0, _("%s; keyboard %s; time zone %s; network time %s"), lang_label(c.lang),
                  c.keymap, !strcmp(c.timezone, "auto") ? _("automatic (from the network)") : c.timezone, c.ntp ? _("yes") : _("no"));
        add_value(E_NOTE, _("Input method"), 0, "%s", nimes ? imes[c.ime].text : "-");
        for (int i = FEATURE_LIST; i <= CONTAINER_LIST; i++) {
            join_chosen(list, sizeof list, i, ", ", _("none"));
            add_value(E_NOTE, _(session_lists[i].label), 0, "%s", list);
        }
        add_value(E_NOTE, _("System"), 0, _("%s; packages for %s; own builds for %s"),
                  machine_label(),
                  auto_label(c.level == 0, c.level > 0 ? levels[c.level - 1] : "", level_auto),
                  auto_label(strcmp(c.cpu, "auto") == 0, c.cpu, cpu_model));
        if (nkernels > 1) add_value(E_NOTE, _("Kernel"), 0, "%s", kernel_label());
        char rconn[32];
        int rt = -1;
        if (c.screen_rotation[0] && parse_rotation_choice(c.screen_rotation, rconn, sizeof rconn, &rt))
            add_value(E_NOTE, _("Screen rotation"), 0, "%s: %s", rconn, _(rotation_labels[rt]));
        join_chosen(list, sizeof list, REPO_LIST, ", ", _("none"));
        add_value(E_NOTE, _("Repositories"), 0, _("%s; mirrors %s"), list, c.rank ? _("ranked first") : _("as they are"));
        for (int k = 0; k < 2; k++) {
            const char *rp = k ? c.apps_repo : c.update_repo, *br = k ? c.apps_branch : c.update_branch;
            const char *now_txt = k ? apps_text : source_text;
            add_value(E_NOTE, k ? _("App presets from") : _("Updates from"), 0, "%s (%s)", rp, br);
            add_value(E_NOTE, k ? _("App presets") : _("LOCachy source"), 0, "%s", strcmp(rp, "off") == 0
                      ? _("this medium's own (updates are off)")
                      : _("the newest from the repository above, fetched when it installs"));
            if (now_txt[0]) {
                snprintf(line, sizeof line, _("Now: %s"), now_txt);
                add_wrapped((k ? apps_not_newest : source_not_newest) ? E_WARN : E_NOTE, line, width);
            }
        }
        add(E_GAP, " ");
        add(R_INSTALL, "%s", _("Install"));
        return;
    }
    }
    add(E_GAP, " ");
    if (step + 1 < NSTEPS) add(R_NEXT, _("Next: %s"), _(step_names[step + 1]));
}

/* Take or release the virtual console, screen, keyboard and pointer devices.
 * No process 1 lends pointer devices here, so they are opened as it would. */
static int devices_control(int take)
{
    if (!take) {
        pointer_release();
        keys_release();
        screen_release();
        return 1;
    }
    if (base_console_take(STDIN_FILENO, &console_kb) == 0) console = STDIN_FILENO;
    if (!screen_open(BASE_FONT)) return 0;
    keys_leds(1); /* the console's keyboard, which showed Caps Lock, is off */
    keys_open();
    char paths[32][POINTER_PATH];
    size_t n = 0;
    pointer_open();
    int *fds = pointer_lend(&n, paths, 32);
    for (size_t i = 0; i < n; i++) pointer_take(fds[i], paths[i]);
    free(fds);
    return 1;
}

/* Another program on the screen (term, nmtui in term): this one gives the
 * screen and the input up, waits for it, and takes them back. */
static void run_on_screen(char *const argv[])
{
    textsel_clear();
    devices_control(0);
    const char *what = argv[1] ? argv[1] : argv[0];
    say("installer: running %s", what);
    pid_t pid = base_child_spawn(argv[0], argv, NULL);
    int status;
    int code = pid > 0 && base_child_wait(pid, 0, 0, &status) == 0 && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    devices_control(1);
    say("installer: %s ended %d", what, code);
}

static struct ui_app app;
static int quit_setup(void *arg);
static void help_screen(void *arg);
static int confirmation_open;

static int installer_modal_wait(void *arg)
{
    int key = key_get();
    if (key_action(key, keys_modifiers()) != ACT_QUIT) return key;
    quit_setup(arg);
    return K_REPAINT;
}

/* A line typed at the bottom via ui_prompt_ask: 1 with Enter, 0 with Esc. */
static int prompt(const char *label, char *text, size_t size, int hidden)
{
    static const struct ui_edit_spec secret_edit = {
        .flags = UI_EDIT_PASSWORD | UI_EDIT_NO_COPY | UI_EDIT_RANGE | UI_EDIT_PASTE,
    };
    struct ui_prompt p = {
        .edit = hidden ? &secret_edit : NULL, .on_help = help_screen, .on_quit = quit_setup,
    };
    return ui_prompt_ask(&p, label, text, size, 0) == 1;
}

/* One of n items, filtered by what is typed: index, or -1 (Esc). */
static int pick(const char *title, const char *const *items, int n, int current)
{
    struct ui_pick p = {
        .bar_title = _("installer"), .empty = _("Nothing has that in its name."),
        .filterable = 1, .on_help = help_screen, .modal.wait = installer_modal_wait,
    };
    return ui_pick_strings(&p, title, items, n, current);
}

/* Pick a partition across all disks, or an attachable one on a single disk. */
static int pick_part(const char *title, char *out, size_t size, int none, const struct disk *only)
{
    static char texts[MAX_DISKS * MAX_PARTS + 1][400];
    static const char *items[MAX_DISKS * MAX_PARTS + 1];
    static const struct part *parts[MAX_DISKS * MAX_PARTS + 1];
    int n = 0, current = 0;
    if (none) {
        items[n] = _("none");
        parts[n++] = NULL;
    }
    for (int i = 0; i < ndisks; i++) {
        if (only && only != &disks[i]) continue;
        for (int k = 0; k < disks[i].nparts; k++) {
            const struct part *p = &disks[i].parts[k];
            if (only && !part_attachable(p)) continue;
            part_text(p, texts[n], sizeof texts[0]);
            items[n] = texts[n];
            if (strcmp(p->path, out) == 0) current = n;
            parts[n++] = p;
        }
    }
    if (n == 0) {
        if (only) ui_notice_set(&installer_notice, THEME_ERROR, _("No supported unmounted partitions on %s."), only->path);
        else ui_notice_set(&installer_notice, THEME_ERROR, "%s", _("No partitions were found: make them in the terminal, then look again."));
        return 0;
    }
    int got = pick(title, items, n, current);
    if (got < 0) return 0;
    base_copy_z(out, size, parts[got] ? parts[got]->path : "");
    return 1;
}

/* Explicit-key confirmation via ui_ask_buttons_run: ONLY plain y/Y or clicking
 * the Yes button answers yes; n/N/Enter/Esc/Ctrl+Q/close answer no (keeping
 * the window open: a question is never a way out). Without a title, the
 * question alone. */
static int ask_explicit(const char *bar_title, const char *title, const char *body, const char *question)
{
    char qline[512], text[4096];
    snprintf(qline, sizeof qline, "%s [y/N]", question);
    if (body && body[0]) snprintf(text, sizeof text, "%s\n%s", body, qline);
    else base_copy_z(text, sizeof text, qline);
    confirmation_open = 1;
    int r = ui_ask_yes_run(&(struct ui_yes_spec){
        .bar_title = bar_title, .title = title ? title : qline, .text = title ? text : "",
        .on_help = help_screen,
    });
    confirmation_open = 0;
    if (r == UI_FORM_QUIT) key_close_kept();
    return r == 1;
}

/* locachy-install's options for what is chosen. An option that does not fit
 * is never dropped silently: overflow makes install_args fail. */
struct args {
    char *v[160];
    int n, overflow;
    char buf[16384];
    size_t used;
};

__attribute__((format(printf, 2, 3))) static void arg(struct args *a, const char *fmt, ...)
{
    va_list ap;
    if (a->n + 1 >= (int)(sizeof a->v / sizeof a->v[0])) {
        a->overflow = 1;
        return;
    }
    va_start(ap, fmt);
    int len = vsnprintf(a->buf + a->used, sizeof a->buf - a->used, fmt, ap);
    va_end(ap);
    if (len < 0 || a->used + (size_t)len + 1 > sizeof a->buf) {
        a->overflow = 1;
        return;
    }
    a->v[a->n++] = a->buf + a->used;
    a->v[a->n] = NULL;
    a->used += (size_t)len + 1;
}

static int append_secrets(struct args *a, int encrypt_flags)
{
    const struct { const char *name, *text, *opt; int active; } secs[2] = {
        { "passphrase", c.passphrase, "--luks-passphrase-file", c.encrypt != ENC_OFF },
        { "password", c.password, "--password-file", 1 },
    };
    mkdir(RUN_DIR, 0700);
    for (int i = 0; i < 2; i++) {
        if (!secs[i].active) continue;
        char path[512];
        snprintf(path, sizeof path, "%s/%s", RUN_DIR, secs[i].name);
        unlink(path);
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return -1;
        size_t len = strlen(secs[i].text);
        int ok = write(fd, secs[i].text, len) == (ssize_t)len;
        if (close(fd) != 0 || !ok) return -1;
        if (i == 0 && encrypt_flags) {
            arg(a, "--encrypt");
            if (c.encrypt == ENC_TPM) arg(a, "--tpm");
        }
        arg(a, "%s=%s", secs[i].opt, path);
    }
    return 0;
}

static void append_text_args(struct args *a, int first, int last)
{
    for (int i = first; i <= last; i++) {
        const char *value = (const char *)&c + text_opts[i].offset;
        if (value[0] || !text_opts[i].omit_empty) arg(a, "%s=%s", text_opts[i].flag, value);
    }
}

/* The options, the secrets written for them: 0; -1 when a secret cannot be
 * written, -2 when the options do not fit (said in the notice). */
static int install_args(struct args *a, int check)
{
    char list[1024];
    a->n = a->overflow = 0;
    a->used = 0;
    arg(a, "%s", INSTALL_CMD);
    arg(a, "%s", check ? "--check" : "--yes");
    if (c.disk_mode == WHOLE) {
        arg(a, "--disk=%s", c.disk);
        arg(a, "--swap-gib=%d", c.swap_gib);
    } else if (c.disk_mode == PARTS) {
        for (size_t k = 0; k < sizeof partition_slots / sizeof *partition_slots; k++)
            if (!partition_slots[k].optional || partition_slots[k].value[0])
                arg(a, "%s=%s", partition_slots[k].flag, partition_slots[k].value);
    } else {
        arg(a, "--root=/mnt");
        arg(a, "--esp=/mnt/efi");
    }
    if (append_secrets(a, 1) < 0) return -1;
    append_text_args(a, USER_OPT, HOSTNAME_OPT);
    if (!c.boot_lock && c.encrypt != ENC_TPM) arg(a, "--login-skip");
    if (tpm_setup_mode && c.secure_boot) {
        arg(a, "--secure-boot");
        if (c.secure_boot_microsoft) arg(a, "--secure-boot-microsoft");
    }
    arg(a, "--language=%s", lang_code(c.lang));
    append_text_args(a, KEYMAP_OPT, TIMEZONE_OPT);
    if (!c.ntp) arg(a, "--no-ntp");
    if (nimes) arg(a, "--ime=%s", imes[c.ime].name);
    arg(a, "%s", c.copy_network ? "--copy-network" : "--no-copy-network");
    for (int i = FEATURE_LIST; i <= CONTAINER_LIST; i++) {
        join_chosen(list, sizeof list, i, ",", NULL);
        arg(a, "%s=%s", session_lists[i].flag, list);
    }
    if (nmachines) arg(a, "--machine=%s", machines[c.machine].name);
    if (nkernels > 1) arg(a, "--kernel=%s", kernels[c.kernel].name);
    arg(a, "--level=%s", c.level == 0 ? "auto" : levels[c.level - 1]);
    append_text_args(a, CPU_OPT, CPU_OPT);
    join_chosen(list, sizeof list, REPO_LIST, ",", NULL);
    arg(a, "%s=%s", session_lists[REPO_LIST].flag, list);
    if (!c.rank) arg(a, "--no-rank-mirrors");
    append_text_args(a, UPDATE_REPO_OPT, APPS_BRANCH_OPT);
    if (c.hibernate >= 0) arg(a, "--hibernate-after=%d", c.hibernate);
    /* The --extra-volume options (locachy-install's SPEC) and Maintenance Windows'. */
    char spec[1600], devs[1200];
    for (int e = 0; e < c.nextra; e++) {
        const struct extra_disk *ex = &c.extra[e];
        const char *compute = ex->compute_storage ? ",compute_storage=1" : "";
        if (ex->action == EXTRA_ATTACH) {
            snprintf(spec, sizeof spec, "name=%s,mode=attach,dev=%s,role=%s%s", ex->name, ex->part,
                     vocab_word(&storage_roles, ex->role), compute);
        } else if (ex->action == EXTRA_FMT_EXT4 || ex->action == EXTRA_FMT_BTRFS) {
            snprintf(spec, sizeof spec, "name=%s,mode=format,dev=%s,fs=%s,role=%s,encrypt=%s%s", ex->name, ex->disk,
                     ex->action == EXTRA_FMT_BTRFS ? "btrfs" : "ext4", vocab_word(&storage_roles, ex->role), venc_names[ex->encrypt],
                     compute);
        } else continue;
        arg(a, "--extra-volume=%s", spec);
    }
    if (array_members(devs, sizeof devs, "+") >= 2) {
        snprintf(spec, sizeof spec, "name=%s,mode=array,devs=%s,raid=%s,role=%s,encrypt=%s%s", c.array_name, devs,
                 vocab_word(&storage_raids, c.array_raid), vocab_word(&storage_roles, c.array_role), venc_names[c.array_encrypt],
                 c.array_compute_storage ? ",compute_storage=1" : "");
        arg(a, "--extra-volume=%s", spec);
    }
    if (c.winmaint_disk[0]) {
        arg(a, "--winmaint-disk=%s", c.winmaint_disk);
        arg(a, "--winmaint-gib=%d", c.winmaint_gib);
    }
    if (a->overflow) {
        ui_notice_set(&installer_notice, THEME_ERROR, "%s", _("Too many choices to pass to locachy-install; nothing was started."));
        return -2;
    }
    return 0;
}

/* The installation, a job of its own (its session, its output in the log):
 * it goes on while the terminal is open. Its stages, from what it prints. */
enum { G_DISK, G_MIRRORS, G_PACKAGES, G_HELPERS, G_OWN, G_FINISH, NSTAGES };
static const char *const stage_names[NSTAGES] = {
    N_("Partition and format"), N_("Rank the mirrors"), N_("Download and install the packages"),
    N_("Package helpers and the AUR"), N_("Build LOCachy's own programs"), N_("User, settings and boot files"),
};
static pid_t job;
static int stage = -1, completed, pkg_done, pkg_fetched, pkg_total;
static double started, stage_at[NSTAGES], ended;
static char error_line[512], run_source[512];
static int run_source_not_newest;
/* What a stopped installation waits for: source signing keys for a person
 * to check and trust (each package, its key), the command that does it; and
 * whether it can be continued where it stopped (locachy-install --resume).
 * The command is this medium's own locachy-install, by its path, with the
 * keys' full fingerprints (nothing else from the output): it is there in
 * the terminal (t) whatever the output said (locachy-build's "Trust them:"
 * names a program of the target only) and whatever that shell's PATH. */
static struct aur_key *wanted;
static int nwanted, wanted_cap, resumable, resumed_run, key_feed_failed;
static int untouched; /* it stopped before anything was written: the choices can still change */
static char *trust_command;
static struct aur_prov_list pending_prov;
static int prov_sel, prov_prompted;
static off_t log_read;
static char progress_buf[1024];
static int progress_line(const char *s, size_t len, void *arg);
static struct base_lines progress = {
    .buf = progress_buf, .cap = sizeof progress_buf,
    .flags = BASE_LINES_LF | BASE_LINES_CR | BASE_LINES_KEEP_PREFIX, .line = progress_line,
};

static void reset_wanted(void)
{
    nwanted = key_feed_failed = untouched = 0;
    free(trust_command);
    trust_command = NULL;
}

static int progress_line(const char *s, size_t len, void *arg)
{
    (void)len; (void)arg;
    static const struct { const char *prefix; int stage; } markers[] = {
        { "Ranking the mirrors", G_MIRRORS }, { "== sources and package helpers", G_HELPERS },
        { "== our part", G_OWN }, { "== ", G_PACKAGES }, { "make-root: target built", G_FINISH },
    };
    int n, m;
    for (size_t i = 0; i < sizeof markers / sizeof markers[0]; i++) {
        if (!strncmp(s, markers[i].prefix, strlen(markers[i].prefix))) {
            if (markers[i].stage > stage) { stage = markers[i].stage; stage_at[stage] = base_monotonic(); }
            goto check_err;
        }
    }
    if (!strncmp(s, "Continuing the installation ", 28) || !strncmp(s, "Continuing installation preflight;", 34)) {
        reset_wanted();
        pending_prov.count = 0;
        error_line[0] = '\0';
    } else if (!strncmp(s, "Installation completed.", 23)) completed = 1;
    else if (!strncmp(s, "Source: ", 8)) { base_copy_z(run_source, sizeof run_source, s + 8); run_source_not_newest = 0; }
    else if (!strncmp(s, "Source (not the newest): ", 25)) { base_copy_z(run_source, sizeof run_source, s + 25); run_source_not_newest = 1; }
    else if (aur_prov_feed(&pending_prov, s)) {}
    else if (!strncmp(s, "Source key to trust: ", 21)) {
        int added = aur_key_feed(&wanted, &nwanted, &wanted_cap, s);
        if (added) {
            key_feed_failed |= added < 0;
            free(trust_command);
            trust_command = NULL;
        }
    } else if (!strncmp(s, "Continue with: ", 15)) resumable = 1;
    else if (!strcmp(s, "Nothing was written to a disk.")) untouched = 1;
    else if (sscanf(s, "(%d/%d) ", &n, &m) == 2 && strstr(s, ") installing ")) { pkg_done = n; pkg_total = m; }
    else if (sscanf(s, "(%d/%d) ", &n, &m) == 2 && strstr(s, ") downloading ")) { pkg_fetched = n; pkg_total = m; }
check_err:
    if (!strncmp(s, "locachy-install: ", 17) || !strncmp(s, "make-root: ", 11)) base_copy_z(error_line, sizeof error_line, s);
    return 0;
}

static void read_progress(void)
{
    char path[512], buf[16384];
    snprintf(path, sizeof path, "%s/%s", RUN_DIR, INSTALL_LOG);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    for (ssize_t got; (got = pread(fd, buf, sizeof buf, log_read)) > 0;) {
        log_read += got;
        base_lines_feed(&progress, buf, (size_t)got);
    }
    close(fd);
    if (!trust_command && !key_feed_failed && aur_key_command(wanted, nwanted, INSTALL_CMD, 0, &trust_command) < 0)
        trust_command = NULL;
}

static const char *installer_providers_path(char *out, size_t size)
{
    if (stopped_installation) {
        const char *pf = jobj_str(stopped_installation, "providers_file", "");
        if (pf[0] == '/') return pf;
        const char *phase = jobj_str(stopped_installation, "phase", "");
        const char *root = jobj_str(stopped_installation, "root", "");
        if (strcmp(phase, "preflight") != 0 && root[0] == '/' && strcmp(root, "/") != 0) {
            char builder_home[512];
            struct stat st;
            snprintf(builder_home, sizeof builder_home, "%s/var/lib/locachy/builder/home", root);
            if (stat(builder_home, &st) == 0 && S_ISDIR(st.st_mode)) {
                snprintf(out, size, "%s/etc/locachy/aur-providers.conf", root);
                return out;
            }
        }
    }
    return AUR_PROVIDERS_FILE;
}

static void refresh_providers(void *arg)
{
    (void)arg;
    char path[512];
    aur_prov_refresh(&pending_prov, installer_providers_path(path, sizeof path));
}

/* Explicit wizard states: WaitingForTrust, WaitingForProviders, ResumableFailure
 * and NonresumableFailure are separate modes rather than conflated flags. */
enum { M_START, M_STEPS, M_RUN, M_DONE, M_TRUST, M_PROVIDERS, M_RESUMABLE, M_FAILED };
/* What each mode is: one showing the run and its output, one where the run
 * stopped unfinished, one where c continues it. */
enum { I_START = 1 << M_START, I_STEPS = 1 << M_STEPS, I_RUN = 1 << M_RUN, I_DONE = 1 << M_DONE,
       I_PROVIDERS = 1 << M_PROVIDERS, I_FAILED = 1 << M_FAILED,
       I_RESUME = (1 << M_TRUST) | I_PROVIDERS | (1 << M_RESUMABLE),
       I_STOPPED = I_RESUME | I_FAILED, I_SETTLED = I_STOPPED | I_DONE,
       I_OUTCOME = I_SETTLED | I_RUN, I_WIZARD = I_START | I_STEPS, I_ALL = I_OUTCOME | I_WIZARD };
static int mode = M_START, step, selected, log_all;
static struct ui_pane out_pane = { .put = textsel_put };
static int log_follow = 1; /* keep output pane pinned to the newest lines unless scrolled */
static struct ui_log install_log;

/* resumed: an installation continued; its output after what it printed. */
static void start_install(char *const argv[], int resumed)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", RUN_DIR, INSTALL_LOG);
    mkdir(RUN_DIR, 0700);
    if (!resumed) unlink(path);
    int out = open(path, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC | (resumed ? O_APPEND : O_EXCL), 0600);
    struct stat st;
    if (out < 0 || fstat(out, &st) < 0 || !S_ISREG(st.st_mode)) {
        if (out >= 0) close(out);
        ui_notice_set(&installer_notice, THEME_ERROR, _("Cannot write %s."), path);
        remove_secrets();
        return;
    }
    /* Take the offset before the child can print to the log. A fast failure
     * can otherwise leave even its first error and resume hint unread. */
    off_t previous = resumed ? st.st_size : 0;
    pid_t pid = base_child_spawn(NULL, argv, &(struct base_child_setup){
        .fd = { BASE_CHILD_NULL, out, out }, .flags = BASE_CHILD_SESSION,
        .env_name = "PYTHONUNBUFFERED", .env_value = "1",
    });
    close(out);
    if (pid < 0) {
        ui_notice_set(&installer_notice, THEME_ERROR, "%s", _("Cannot start locachy-install."));
        return;
    }
    job = pid;
    stage = c.disk_mode == MOUNTED || resumed ? -1 : G_DISK;
    memset(stage_at, 0, sizeof stage_at);
    started = base_monotonic();
    if (stage == G_DISK) stage_at[G_DISK] = started;
    completed = pkg_done = pkg_fetched = pkg_total = 0;
    error_line[0] = run_source[0] = '\0';
    progress.len = progress.overflow = progress.after_cr = 0;
    ui_log_reset(&install_log);
    reset_wanted();
    resumable = 0;
    pending_prov.count = 0;
    prov_sel = prov_prompted = 0;
    resumed_run = resumed;
    log_read = previous;
    log_follow = 1;
    out_pane.top = 0;
    mode = M_RUN;
    installer_notice.text[0] = '\0';
    say("installer: installing");
}

/* The installation ended: 0 done, 1 failed/stopped; -1 still going. */
static int check_install(void)
{
    int status;
    read_progress();
    if (!job || waitpid(job, &status, WNOHANG) != job) return -1;
    job = 0;
    ended = base_monotonic();
    read_progress();
    remove_secrets();
    int ok = WIFEXITED(status) && WEXITSTATUS(status) == 0 && completed;
    if (ok) { mode = M_DONE; say("installer: installation completed"); }
    else {
        say("installer: installation failed (%d)", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        /* A backend can reject a continued run before printing "Continue with",
         * or pause for AUR providers in preflight or target: fetch the public,
         * secret-free resume status so c stays available and providers read from
         * the right root. */
        if (!resumable || pending_prov.count > 0) {
            char out[8192];
            if (base_run_capture((char *const[]){ INSTALL_CMD, "--resume-status", NULL }, out, sizeof out, NULL, 0, 0) == 0) {
                struct json_object *record = jobj_parse_object(out);
                const char *phase = jobj_str(record, "phase", "");
                if (jlen(jobj_arr(record, "argv")) && (!phase[0] || !strcmp(phase, "target") || !strcmp(phase, "preflight"))) {
                    if (stopped_installation) json_object_put(stopped_installation);
                    stopped_installation = record;
                    resumable = 1;
                } else if (record) json_object_put(record);
            }
        }
        char prov_path[512];
        aur_prov_finalize(&pending_prov, installer_providers_path(prov_path, sizeof prov_path));
        prov_sel = prov_prompted = 0;
        mode = pending_prov.count ? M_PROVIDERS : (nwanted || key_feed_failed) ? M_TRUST : resumable ? M_RESUMABLE : M_FAILED;
    }
    return ok ? 0 : 1;
}

static void power(int reboot)
{
    if (!ask_explicit(NULL, NULL, NULL, reboot ? _("Reboot now?") : _("Power off now?"))) return;
    const char *how = reboot ? "reboot" : "poweroff";
    char out[512];
    remove_secrets();
    say("installer: %s", how);
    if (base_run_capture((char *const[]){ SYSTEMCTL, (char *)how, NULL }, out, sizeof out, out, sizeof out, 0) != 0)
        ui_notice_set(&installer_notice, THEME_ERROR, "systemctl %s: %s", how, out);
}

enum {
    IBTN_CHOOSE = 1, IBTN_QUIT, IBTN_STEPS, IBTN_PREV, IBTN_NEXT, IBTN_START,
    IBTN_TERM, IBTN_COPY, IBTN_REBOOT, IBTN_POWEROFF, IBTN_BACK_SUM, IBTN_CONTINUE, IBTN_PROVIDERS,
    IC_SELECT_ALL, IC_SCROLL, IC_PROV_MOVE, IC_PROV_OPEN, IBTN_HELP = K_F1,
};
static const struct {
    int id, key, alternate;
    unsigned modes;
    const char *label;
    struct ui_help_line help;
} commands[] = {
    { IBTN_QUIT, 0, 0, I_STEPS, N_("Ctrl+Q: quit"), { "Ctrl+Q", N_("Quit setup: asks first, since the choices made here are lost") } },
    { IBTN_QUIT, 0, 0, I_RUN, NULL, { "Ctrl+Q", N_("Setup can be left when the installation ends") } },
    { IBTN_QUIT, 0, 0, I_START | I_SETTLED, N_("Ctrl+Q: quit"), { "Ctrl+Q", N_("Quit setup (the console comes back)") } },
    { 0, 0, 0, I_WIZARD, NULL, { "Up, Down, Home, End", N_("Choose an item") } },
    { IBTN_CHOOSE, 0, 0, I_WIZARD, N_("Enter: choose"), { "Enter, Space", N_("Choose, open or change the item") } },
    { 0, 0, 0, I_WIZARD, NULL, { "Left, Right", N_("Change a choice") } },
    { IBTN_STEPS, 0, 0, I_STEPS, N_("Tab: steps"), { "Tab, Shift+Tab", N_("Between the steps and the step's page") } },
    { IBTN_PREV, K_PGUP, 0, I_STEPS, N_("PgUp: back"), { "PgUp, PgDn", N_("The step before or after") } },
    { IBTN_NEXT, K_PGDN, 0, I_STEPS, N_("PgDn: next"), {0} },
    { IBTN_START, 0, 0, I_STEPS, N_("Esc: start"), { "Esc, q", N_("From a step's page to the steps; from the steps to the start") } },
    { 0, 0, 0, I_STEPS, NULL, { "Ctrl+A, Home, End", N_("In a line you type: select all, the start, the end") } },
    { 0, 0, 0, I_STEPS, NULL, { "Ctrl+C, Ctrl+X", N_("In a line you type, after Ctrl+A: copy or cut it") } },
    { 0, 0, 0, I_STEPS, NULL, { "Ctrl+V", N_("In a line you type: paste") } },
    { 0, 0, 0, I_STEPS, NULL, { "Ctrl+W, Ctrl+U, Ctrl+K", N_("In a line you type: delete the word before the cursor, to the start, to the end") } },
    { 0, 0, 0, I_STEPS, NULL, { "y, n", N_("A question: y yes; n, Esc or Enter no") } },
    { IBTN_TERM, 't', 0, I_OUTCOME, N_("t: terminal"), { "t", N_("A terminal (a root shell)") } },
    { IBTN_COPY, K_ACT_COPY, 0, I_OUTCOME, N_("Ctrl+C: copy"), { "Ctrl+C", N_("Copy what is selected, else the command shown") } },
    { IC_SELECT_ALL, K_ACT_SELECT_ALL, 0, I_OUTCOME, NULL, { "Ctrl+A, Ctrl+C", N_("Copy the whole output") } },
    { IC_SCROLL, K_PGUP, K_PGDN, I_OUTCOME, NULL, { "PgUp, PgDn", N_("Scroll the output") } },
    { 0, 0, 0, I_OUTCOME, NULL, { "Esc, q", N_("Clear the selection") } },
    { IBTN_REBOOT, 'r', 0, I_SETTLED, N_("r: reboot"), { "r", N_("Reboot (asks first)") } },
    { IBTN_POWEROFF, 'p', 0, I_SETTLED, N_("p: power off"), { "p", N_("Power off (asks first)") } },
    { IBTN_PROVIDERS, 's', 0, I_PROVIDERS, N_("s: choose provider"), { "Up, Down, Enter, s", N_("Select and save AUR dependency provider(s)") } },
    { IC_PROV_MOVE, K_UP, K_DOWN, I_PROVIDERS, NULL, {0} },
    { IC_PROV_OPEN, '\n', ' ', I_PROVIDERS, NULL, {0} },
    { IBTN_CONTINUE, 'c', 0, I_RESUME, N_("c: continue"), { "c", N_("Continue where the installation stopped") } },
    { IBTN_BACK_SUM, 'b', 0, I_FAILED | I_RESUME, N_("b: back to the summary"), { "b", N_("Back to the summary after a failure") } },
    { IBTN_HELP, 0, 0, I_ALL, N_("F1: help"), {0} },
};

static int command_offered(size_t i)
{
    return (commands[i].modes & (1u << mode)) && (commands[i].id != IBTN_BACK_SUM || mode == M_FAILED || untouched);
}

static int command_key(int key)
{
    for (size_t i = 0; i < sizeof commands / sizeof *commands; i++)
        if (command_offered(i) && (commands[i].key == key || commands[i].alternate == key))
            return key ? commands[i].id : 0;
    return 0;
}

static void help_screen(void *arg)
{
    (void)arg;
    struct ui_help_line lines[sizeof commands / sizeof *commands + 1];
    size_t n = 0;
    for (size_t i = 0; i < sizeof commands / sizeof *commands; i++)
        if (commands[i].help.keys && command_offered(i)) lines[n++] = commands[i].help;
    lines[n] = (struct ui_help_line){0};
    if (ui_help(_("Installer keys"), lines) == ACT_QUIT) {
        if (confirmation_open) key_close_kept(); /* no recursive quit from a confirmation */
        else quit_setup(NULL);
    }
    ui_app_draw(&app);
}

#ifndef LEAVE_SETUP
#define LEAVE_SETUP() exit(0)
#endif
static int quit_setup(void *arg)
{
    (void)arg;
    if (mode == M_RUN) {
        ui_notice_set(&installer_notice, THEME_ERROR, "%s", _("The installation is running: setup can be left when it ends."));
        key_close_kept();
        return 0;
    }
    if (mode == M_STEPS && !ask_explicit(NULL, NULL, NULL, _("Leave setup? The choices made here are lost."))) {
        key_close_kept(); /* the answer was no: setup stays */
        return 0;
    }
    LEAVE_SETUP();
    return 0;
}

static int entry_is_title(int k, void *arg) { (void)arg; return k < 0 || k >= nentries || entries[k].id <= 0; }

#define COPY_OUTPUT_MAX (256 * 1024)

static struct ui_kv_row out_pane_line(int index, char *buf, size_t size, void *arg)
{
    (void)buf; (void)size; (void)arg;
    return (struct ui_kv_row){ .value = ui_log_line(&install_log, (size_t)index, NULL), .indent = 2 };
}

static const char *sidebar_step_label(int i, char *buf, size_t size, void *arg)
{
    (void)arg;
    char why[256];
    snprintf(buf, size, "%c %s", problem(i, why, sizeof why) ? '!' : ' ', _(step_names[i]));
    return buf;
}

static void draw_entry_row(int i, struct ui_rect area, int is_sel, int focused, void *arg)
{
    (void)arg;
    const struct entry *e = &entries[i];
    int on = e->id > 0 && is_sel && (focused || mode == M_START);
    uint32_t fg = on ? ON_ACCENT : e->id == E_TITLE ? ACCENT_TEXT :
                  e->id == E_WARN || e->id >= R_PROBLEM ? ERROR : e->id <= 0 ? DIM : FG;
    uint32_t bg = on ? ACCENT : BG;
    int indent = e->id == E_TITLE ? 1 : 2;
    if (e->id > 0) screen_fill(area.col, area.row, area.cols, 1, bg);
    ui_put_fit(area.col + indent, area.row, e->text, area.cols - indent, 0, fg, bg);
}

/* Progress/outcome top body rendered inside ui_app's body rect with textsel_put;
 * the scrollable output log below it is rendered by ui_app's split ui_pane! */
enum { PAGE_TOP = 2 }; /* first progress row; also used by pointer coverage */
#define IHIT_PROV_BASE (UI_APP_HIT_USER + 100)

struct stopped_layout {
    const char *command;
    char provider_cmd[512];
    int unresolved, tail;
};

static void draw_progress_body(struct ui_rect area, int focused, void *arg)
{
    (void)focused;
    const struct stopped_layout *pause = arg;
    const char *cmd = pause->command;
    int unresolved = pause->unresolved, tail = pause->tail;
    char line[1024], t[32];
    int cols = area.cols, bottom = area.row + area.rows;
    int r = area.row + PAGE_TOP - 1;
    if (r >= bottom) return;
    double until = job ? base_monotonic() : ended;
    int sec = (int)(until - started);
    if (sec >= 3600) snprintf(t, sizeof t, "%d:%02d:%02d", sec / 3600, sec / 60 % 60, sec % 60);
    else snprintf(t, sizeof t, "%d:%02d", sec / 60, sec % 60);
    if (mode == M_RUN) {
        snprintf(line, sizeof line, resumed_run ? _("Continuing the installation   %s") : _("Installing LOCachy   %s"), t);
        textsel_put(2, r, line, ACCENT_TEXT, BG);
    } else if (mode == M_DONE) {
        snprintf(line, sizeof line, _("LOCachy is installed (%s). Take the installation medium out, then reboot."), t);
        textsel_put(2, r, line, ACCENT_TEXT, BG);
    } else if (mode == M_TRUST) {
        /* Not a failure: a person's decision, which nothing makes by itself. */
        int keys_bottom = bottom - tail > r + 1 ? bottom - tail : r + 1;
        int key_slots = keys_bottom - (r + 1);
        textsel_put(2, r, _("Waiting for you: source signing keys to trust. None is trusted by itself."), WARN, BG);
        int show = nwanted > key_slots ? (key_slots > 1 ? key_slots - 1 : 0) : nwanted, hidden = nwanted - show;
        for (int i = 0; i < show && r + 1 < bottom; i++) {
            char pad[96];
            snprintf(line, sizeof line, "%s %s", ui_pad(pad, sizeof pad, wanted[i].name, 28), wanted[i].fpr);
            textsel_put(4, ++r, line, FG, BG);
        }
        if (hidden > 0 && r + 1 < bottom) {
            if (cmd[0]) snprintf(line, sizeof line, _("... and %d more (all %d keys are in the command below)"), hidden, nwanted);
            else snprintf(line, sizeof line, _("... and %d more (see the output for fingerprints)"), hidden);
            textsel_put(4, ++r, line, DIM, BG);
        }
    } else if (mode == M_PROVIDERS) {
        int list_bottom = bottom - tail > r + 1 ? bottom - tail : r + 1;
        prov_sel = pending_prov.count > 0 ? base_clamp(prov_sel, 0, pending_prov.count - 1) : 0;
        textsel_put(2, r, _("Waiting for you: AUR dependency providers to choose. None is guessed by itself."), WARN, BG);
        for (int i = 0; i < pending_prov.count && r + 1 < list_bottom; i++) {
            const struct aur_prov_need *p = &pending_prov.items[i];
            int sel = i == prov_sel;
            uint32_t row_bg = sel ? ACCENT : BG, row_fg = sel ? ON_ACCENT : p->chosen[0] ? DIM : FG;
            ui_aur_provider_format(p, line, sizeof line);
            ++r;
            if (sel) screen_fill(0, r, cols, 1, row_bg);
            textsel_put(4, r, line, row_fg, row_bg);
            ui_hit(0, r, cols, 1, IHIT_PROV_BASE + i);
        }
        /* TRANSLATORS: c is the c key; keep it. */
        if (!unresolved && r + 1 < bottom)
            textsel_put(2, ++r, _("All providers chosen: c continues where the installation stopped."), ACCENT_TEXT, BG);
    } else {
        textsel_put(2, r, _("The installation failed. Nothing more is written; the output below says why."), ERROR, BG);
        if (error_line[0] && r + 1 < bottom) textsel_put(4, ++r, error_line, ERROR, BG);
        if (mode == M_RESUMABLE && r + 1 < bottom)
            textsel_put(2, ++r, _("Deal with the cause (t: a terminal); then c continues where the installation stopped."), DIM, BG);
    }
    if (mode == M_TRUST || unresolved > 0) {
        /* TRANSLATORS: Enter, s and t are key names; keep them. */
        if (r + 1 < bottom)
            textsel_put(2, ++r, mode == M_TRUST
                        ? cmd[0] ? _("Check each with its upstream project; then trust them in the terminal (t):")
                                 : _("Cannot prepare the complete key command; see the output for fingerprints.")
                        : _("Press Enter or s to choose from the list, or record each choice in the terminal (t):"), FG, BG);
        if (cmd[0] && r + 1 < bottom)
            r = textsel_put_command(4, 6, r + 1, bottom, cols, cmd, ACCENT_TEXT, BG) - 1;
        if (cmd[0] && r + 1 < bottom)
            textsel_put(2, ++r, _("Ctrl+C copies the command; c then continues where the installation stopped."), DIM, BG);
    }
    /* TRANSLATORS: b is the b key; keep it. */
    if (untouched && r + 1 < bottom)
        textsel_put(2, ++r, _("Nothing was written to a disk: b goes back to the choices."), ACCENT_TEXT, BG);
    if (run_source[0] && r + 1 < bottom) {
        snprintf(line, sizeof line, _("LOCachy source: %s"), run_source);
        textsel_put(4, ++r, line, run_source_not_newest ? WARN : DIM, BG);
    }
    r += 2;
    for (int s = 0; s < NSTAGES && r < bottom; s++, r++) {
        int done = stage > s || (mode == M_DONE && stage_at[s] > 0), now_on = stage == s && mode == M_RUN;
        int skipped = stage_at[s] == 0 && (stage > s || mode == M_DONE);
        double from = stage_at[s], to = 0;
        for (int k = s + 1; k < NSTAGES && !to; k++) to = stage_at[k];
        if (!to) to = until;
        t[0] = '\0';
        if (from > 0 && !skipped) {
            int ds = (int)(to - from);
            if (ds >= 3600) snprintf(t, sizeof t, "%d:%02d:%02d", ds / 3600, ds / 60 % 60, ds % 60);
            else snprintf(t, sizeof t, "%d:%02d", ds / 60, ds % 60);
        }
        snprintf(line, sizeof line, "[%s] %s", skipped ? "-" : done ? "x" : now_on ? ">" : " ", _(stage_names[s]));
        char pad[160];
        ui_pad(pad, sizeof pad, line, 44);
        if (s == G_PACKAGES && pkg_total)
            snprintf(line, sizeof line, _("%s %8s   fetched %d, installed %d of %d"), pad, t, pkg_fetched, pkg_done, pkg_total);
        else snprintf(line, sizeof line, "%s %8s", pad, t);
        uint32_t col = skipped ? DIM : now_on ? ACCENT_TEXT : stage == s && ((1u << mode) & I_STOPPED) ? ERROR : FG;
        textsel_put(4, r, line, col, BG);
    }
}

static void draw_selection(struct ui_app *a, void *arg)
{
    (void)a; (void)arg;
    if ((1u << mode) & I_OUTCOME) textsel_draw(ON_ACCENT, ACCENT);
}

static void installer_sync(struct ui_app *a, void *arg)
{
    (void)arg;
    static const uint16_t order[][10] = {
        [M_START] = { IBTN_CHOOSE, IBTN_HELP, IBTN_QUIT },
        [M_STEPS] = { IBTN_STEPS, IBTN_PREV, IBTN_NEXT, IBTN_START, IBTN_HELP, IBTN_QUIT },
        [M_RUN] = { IBTN_TERM, IBTN_COPY, IBTN_HELP },
        [M_DONE] = { IBTN_REBOOT, IBTN_POWEROFF, IBTN_TERM, IBTN_COPY, IBTN_HELP, IBTN_QUIT },
        [M_PROVIDERS] = { IBTN_PROVIDERS, IBTN_CONTINUE, IBTN_BACK_SUM, IBTN_TERM, IBTN_COPY, IBTN_REBOOT, IBTN_POWEROFF, IBTN_HELP, IBTN_QUIT },
        [M_RESUMABLE] = { IBTN_TERM, IBTN_CONTINUE, IBTN_BACK_SUM, IBTN_COPY, IBTN_REBOOT, IBTN_POWEROFF, IBTN_HELP, IBTN_QUIT },
        [M_FAILED] = { IBTN_TERM, IBTN_BACK_SUM, IBTN_COPY, IBTN_REBOOT, IBTN_POWEROFF, IBTN_HELP, IBTN_QUIT },
    };
    static struct ui_app_button footer_btns[sizeof order[0] / sizeof **order];
    int cols = screen_cols(), rows = screen_rows(), nb = 0;
    const uint16_t *src = order[mode == M_TRUST ? M_RESUMABLE : mode];
    for (int k = 0; src[k]; k++) {
        for (size_t i = 0; i < sizeof commands / sizeof *commands; i++) {
            if (commands[i].id != src[k] || !commands[i].label || !command_offered(i)) continue;
            footer_btns[nb++] = (struct ui_app_button){ src[k], commands[i].label, 0 };
            break;
        }
    }
    a->bar_title = _("installer");
    a->timeout_ms = job ? 500 : 1000;
    a->buttons = footer_btns;
    a->nbuttons = nb;

    if (mode == M_START || mode == M_STEPS) {
        int sw = 0;
        if (mode == M_STEPS) {
            for (int s = 0; s < NSTEPS; s++) { int w = ui_cells(_(step_names[s])); if (w > sw) sw = w; }
            sw += 4;
        }
        a->sidebar_width = sw;
        a->sidebar_count = mode == M_STEPS ? NSTEPS : 0;
        a->sidebar_sel = step;
        a->sidebar_label = sidebar_step_label;
        a->draw_body = NULL;
        a->draw_row = draw_entry_row;
        a->arg = NULL;
        a->list_is_title = entry_is_title;
        a->pane = NULL;
        a->pane_visible = 0;
        build_step(mode == M_START ? -1 : step, cols - (sw ? sw + 2 : 0) - 4);
        a->list_count = nentries;
        a->list_sel = -1;
        for (int k = 0; k < nentries; k++) {
            if (entries[k].id == selected && !entry_is_title(k, NULL)) { a->list_sel = k; break; }
            if (a->list_sel < 0 && !entry_is_title(k, NULL)) a->list_sel = k;
        }
        if (a->list_sel >= 0) selected = entries[a->list_sel].id;
    } else {
        a->sidebar_width = a->sidebar_count = a->list_count = 0;
        a->draw_body = draw_progress_body;
        a->draw_row = NULL;
        a->focus = UI_FOCUS_LIST;
        char logp[512], where[64] = "";
        snprintf(logp, sizeof logp, "%s/%s", RUN_DIR, INSTALL_LOG);
        if (ui_log_tail_path(&install_log, logp) < 0 && errno != EAGAIN) {
            ui_notice_set(&installer_notice, THEME_ERROR, _("Cannot read %s: %s"), logp, strerror(errno));
            ui_log_reset(&install_log);
        }
        out_pane.nlines = (int)(install_log.count + !!install_log.used);
        out_pane.line = out_pane_line;
        out_pane.bg = PANE;
        out_pane.fg = FG;
        a->pane = &out_pane;
        a->pane_visible = 1;
        a->pane_pct = 55;
        a->pane_min_rows = 5;
        /* Size and paint the same paused state and wrapped command. */
        static struct stopped_layout pause;
        pause.unresolved = mode == M_PROVIDERS ? aur_prov_unresolved(&pending_prov) : 0;
        if (pause.unresolved) aur_prov_command(&pending_prov, INSTALL_CMD, pause.provider_cmd, sizeof pause.provider_cmd);
        pause.command = mode == M_TRUST && trust_command ? trust_command : pause.unresolved ? pause.provider_cmd : "";
        pause.tail = (mode == M_TRUST || pause.unresolved ? 2 : 1) + untouched +
                     textsel_put_command(4, 6, 0, -1, cols, pause.command, 0, 0);
        a->arg = &pause;
        int need_body = (mode == M_TRUST || mode == M_PROVIDERS)
                      ? 2 + (mode == M_TRUST ? nwanted : pending_prov.count) + pause.tail + !!run_source[0] : 0;
        if (need_body > 0) {
            int avail = rows - 2 - (installer_notice.text[0] ? 1 : 0);
            int want_pane = avail - need_body - 1;
            if (want_pane < a->pane_min_rows) want_pane = a->pane_min_rows;
            if (avail > 0) {
                int pct = base_clamp(want_pane * 100 / avail, 1, a->pane_pct);
                a->pane_pct = pct;
            }
        }
        ui_app_layout_calc(a, cols, rows);
        int vis = a->layout.pane.rows;
        if (log_follow && vis > 0) out_pane.top = out_pane.nlines > vis ? out_pane.nlines - vis : 0;
        if (out_pane.nlines > 0 && vis > 0)
            snprintf(where, sizeof where, _("lines %d-%d of %d"), out_pane.top + 1,
                     out_pane.top + vis > out_pane.nlines ? out_pane.nlines : out_pane.top + vis, out_pane.nlines);
        static char pane_title_buf[640];
        /* TRANSLATORS: PgUp/PgDn and Ctrl+A, Ctrl+C are key names; keep them. */
        snprintf(pane_title_buf, sizeof pane_title_buf,
                 _("Output: %s   %s   Ctrl+A, Ctrl+C: copy all   PgUp/PgDn: scroll"), logp, where);
        a->pane_title = pane_title_buf;
        textsel_frame();
    }
}

static void go_page(int next_mode, int s)
{
    mode = next_mode;
    if (mode == M_STEPS) app.sidebar_sel = step = base_clamp(s, 0, NSTEPS - 1);
    app.focus = UI_FOCUS_LIST;
    app.list_top = 0;
    selected = mode == M_START ? R_START_INSTALL : 0;
}

/* The description again: the disks or the networks may have changed (in
 * the terminal, in nmtui). What was chosen and is gone is chosen no more. */
static void reread(void)
{
    screen_fill(0, 0, screen_cols(), screen_rows(), BG);
    screen_bar(_("installer"), NULL);
    screen_text(2, 2, _("Looking at this computer: its disks, its TPM, its CPU..."), ACCENT_TEXT, BG);
    screen_flush();
    int first = !described;
    if (load_description() < 0) {
        ui_notice_set(&installer_notice, THEME_ERROR, "%s", _("locachy-install --describe-json failed; the terminal shows why."));
        return;
    }
    if (first) {
        ui_lang = initial_lang[0] ? lang_index(initial_lang) : 0;
        setenv("LOCACHY_LANG", lang_code(ui_lang), 1);
        base_language_reload();
        set_defaults();
    }
    if (disk_index(c.disk) < 0) c.disk[0] = '\0';
    for (size_t k = 0; k < sizeof partition_slots / sizeof *partition_slots; k++)
        if (!find_part(partition_slots[k].value)) partition_slots[k].value[0] = '\0';
    prune_extra(1);
    if (c.winmaint_disk[0] && disk_index(c.winmaint_disk) < 0) c.winmaint_disk[0] = '\0';
    if (c.winmaint_gib < winmaint_min_gib || c.winmaint_gib > winmaint_max_gib) c.winmaint_gib = winmaint_default_gib;
}

#include "installer-session.inc"

static void begin_install_current(void)
{
    static struct args a;
    char why[256], out[8192];
    for (int s = 0; s < NSTEPS; s++) {
        if (problem(s, why, sizeof why)) {
            ui_notice_set(&installer_notice, THEME_ERROR, "%s: %s", _(step_names[s]), why);
            go_page(M_STEPS, s);
            return;
        }
    }
    int rc = install_args(&a, 1);
    if (rc < 0) goto args_error;
    screen_fill(0, screen_rows() - 1, screen_cols(), 1, BG);
    screen_text(1, screen_rows() - 1, _("Checking the choices with locachy-install --check..."), ACCENT_TEXT, BG);
    screen_flush();
    if (base_run_capture(a.v, out, sizeof out, out, sizeof out, 0) != 0) {
        remove_secrets();
        char *end = out + strlen(out);
        while (end > out && (end[-1] == '\n' || end[-1] == ' ')) *--end = '\0';
        char *line = strrchr(out, '\n');
        ui_notice_set(&installer_notice, THEME_ERROR, _("locachy-install does not take it: %s"), line ? line + 1 : out[0] ? out : "?");
        return;
    }
    say("installer: waiting for erase confirmation");
    char line[512], title[256], body[3500] = "";
    int width = screen_cols() - 6;
    nentries = 0;
    if (c.disk_mode == WHOLE) {
        disk_text(&disks[disk_index(c.disk)], line, sizeof line);
        snprintf(title, sizeof title, _("Erase %s and install LOCachy on it?"), c.disk);
        add(E_NOTE, "%s", line);
    } else if (c.disk_mode == PARTS) {
        base_copy_z(title, sizeof title, _("Format these partitions and install LOCachy on them?"));
    } else {
        base_copy_z(title, sizeof title, _("Install LOCachy into the filesystems mounted at /mnt?"));
    }
    add_erased();
    add(E_GAP, " ");
    add_wrapped(E_NOTE, _("This cannot be undone. Y erases and installs; N goes back to the summary."), width);
    for (int i = 0; i < nentries; i++) base_append(body, sizeof body, "\n", "%s", entries[i].text);
    if (!ask_explicit(_("installer"), title, body, _("Erase and install?"))) {
        remove_secrets();
        ui_notice_set(&installer_notice, THEME_ACCENT_TEXT, "%s", _("Nothing was written."));
        return;
    }
    rc = install_args(&a, 0);
    if (rc >= 0) { start_install(a.v, 0); return; }
args_error:
    remove_secrets();
    if (rc == -1) ui_notice_set(&installer_notice, THEME_ERROR, _("Cannot write %s."), RUN_DIR);
}

/* c on the stopped installation's page: on where it stopped, its disk as
 * it is (locachy-install --resume), with the secrets written again. */
static void continue_install_current(void)
{
    static struct args a;
    if (recovered_installation) {
        if (c.encrypt != ENC_OFF && !c.passphrase[0] &&
            !prompt(_("Disk passphrase:"), c.passphrase, sizeof c.passphrase, 1)) return;
        if (!c.password[0] && !prompt(_("Installed user's password:"), c.password, sizeof c.password, 1)) return;
        if (!c.password[0] || (c.encrypt != ENC_OFF && !c.passphrase[0])) {
            ui_notice_set(&installer_notice, THEME_ERROR, "%s", _("A nonempty password and disk passphrase are needed to continue."));
            return;
        }
    }
    a.n = a.overflow = 0;
    a.used = 0;
    arg(&a, "%s", INSTALL_CMD);
    arg(&a, "%s", "--resume");
    arg(&a, "%s", "--yes");
    if (append_secrets(&a, 0) < 0) {
        remove_secrets();
        ui_notice_set(&installer_notice, THEME_ERROR, _("Cannot write %s."), RUN_DIR);
        return;
    }
    append_text_args(&a, UPDATE_REPO_OPT, APPS_BRANCH_OPT);
    say("installer: continuing");
    start_install(a.v, 1);
}

enum { EDF_ACTION = 1, EDF_PART, EDF_NAME, EDF_ROLE, EDF_ENCRYPT, EDF_COMPUTE, EDF_SAVE };

struct extra_disk_form {
    const struct disk *d;
    int action, role, encrypt, compute_storage;
    char part[64], name[36], notice[256];
    const char *actions[5];
    char rtexts[8][96];
    const char *ritems[8];
    const char *eitems[3];
};

static int extra_disk_form_rebuild(struct ui_field *out, int max, void *arg)
{
    struct extra_disk_form *f = arg;
    enum { ATTACH = 1, FORMAT = 2, COMPUTE = 4 };
    static const struct ui_field_spec fields[] = {
        { .id = EDF_ACTION, .kind = UI_FIELD_CHOICE, .label = N_("Disk mode:"),
          .offset = offsetof(struct extra_disk_form, action), .size = sizeof f->action, .noptions = 5 },
        { .id = EDF_PART, .kind = UI_FIELD_ACTION, .label = N_("Partition to attach (existing data is kept)"), .modes = ATTACH },
        { .id = EDF_NAME, .kind = UI_FIELD_TEXT, .label = N_("Volume name:"), .modes = ATTACH | FORMAT,
          .offset = offsetof(struct extra_disk_form, name), .size = sizeof f->name },
        { .id = EDF_ROLE, .kind = UI_FIELD_CHOICE, .label = N_("Volume role"), .modes = ATTACH | FORMAT,
          .offset = offsetof(struct extra_disk_form, role), .size = sizeof f->role },
        { .id = EDF_ENCRYPT, .kind = UI_FIELD_CHOICE, .label = N_("Volume encryption"), .modes = FORMAT,
          .offset = offsetof(struct extra_disk_form, encrypt), .size = sizeof f->encrypt, .noptions = 3 },
        { .id = EDF_COMPUTE, .kind = UI_FIELD_TOGGLE, .label = N_("Use as default Compute storage?"), .modes = COMPUTE,
          .offset = offsetof(struct extra_disk_form, compute_storage), .size = sizeof f->compute_storage },
        { .id = EDF_SAVE, .kind = UI_FIELD_SUBMIT, .label = N_("Save") },
    };
    unsigned modes = f->action == EXTRA_ATTACH ? ATTACH :
                     f->action == EXTRA_FMT_EXT4 || f->action == EXTRA_FMT_BTRFS ? FORMAT : 0;
    if (modes && strcmp(vocab_word(&storage_roles, f->role), "data")) modes |= COMPUTE;
    size_t n = ui_form_emit_fields(out, (size_t)max, fields, sizeof fields / sizeof *fields, f, modes, f);
    for (size_t i = 0; i < n; i++) {
        struct ui_field *row = &out[i];
        row->label = _(row->label);
        switch (row->id) {
        case EDF_ACTION: row->choices = f->actions; break;
        case EDF_PART: row->empty_hint = f->part[0] ? f->part : _("Enter: choose"); break;
        case EDF_ROLE: row->choices = f->ritems; row->nchoices = storage_roles.n; break;
        case EDF_ENCRYPT: row->choices = f->eitems; break;
        case EDF_COMPUTE: row->on_label = _("yes"); row->off_label = _("no"); break;
        }
    }
    return (int)n;
}

static int extra_disk_form_action(int id, int key, int mods, int dir, void *arg)
{
    (void)mods;
    struct extra_disk_form *f = arg;
    int pressed = key == '\n' || key == ' ' || key == K_POINTER;
    if (id == EDF_PART && pressed) {
        f->notice[0] = '\0';
        if (!pick_part(_("Partition to attach (existing data is kept)"), f->part, sizeof f->part, 0, f->d) &&
            installer_notice.text[0]) base_copy_z(f->notice, sizeof f->notice, installer_notice.text);
        return 1;
    }
    if ((pressed || dir) && id != EDF_SAVE) f->notice[0] = '\0';
    return 0;
}

static int extra_disk_form_validate(void *arg)
{
    struct extra_disk_form *f = arg;
    f->notice[0] = '\0';
    if (f->action < EXTRA_ATTACH || f->action > EXTRA_FMT_BTRFS) return 1;
    if (f->action == EXTRA_ATTACH) {
        const struct part *p = f->part[0] ? find_part(f->part) : NULL;
        if (!p || !part_attachable(p)) {
            snprintf(f->notice, sizeof f->notice, _("%s cannot be attached (choose a supported partition)."),
                     f->part[0] ? f->part : f->d->path);
            return 0;
        }
    }
    if (!valid_ident(f->name, IDENT_VOLUME)) {
        base_copy_z(f->notice, sizeof f->notice,
                    _("Volume name: lowercase letters, digits, ., _ or - (start with letter or digit)."));
        return 0;
    }
    if (volume_name_taken(f->name, 0, base_text_index(c.extra, sizeof c.extra[0], c.nextra, f->d->path), array_members(NULL, 0, NULL) >= 2)) {
        snprintf(f->notice, sizeof f->notice, _("Volume name %s is already used."), f->name);
        return 0;
    }
    return 1;
}

static void act(int id, int key)
{
    int dir = key == K_LEFT ? -1 : 1;
    char text[256];
    if (id >= R_REPO && id < R_REPO + nrepos) { c.repo_on[id - R_REPO] ^= 1; return; }
    const struct ui_field_spec *spec = wizard_field(id);
    if (spec && spec->size && (id != R_SWAP || key == K_LEFT || key == K_RIGHT)) {
        struct ui_field_spec translated = *spec;
        if (spec->prompt) translated.prompt = _(spec->prompt);
        struct ui_field field;
        ui_form_emit_fields(&field, 1, &translated, 1, &c, 0, NULL);
        switch (id) {
        case R_ENC: field.nchoices -= !tpm_usable; break;
        case R_ARR_RAID: field.nchoices = storage_raids.n; break;
        case R_ARR_ROLE: field.nchoices = storage_roles.n; break;
        case R_IME: field.nchoices = nimes; break;
        case R_MACHINE: field.nchoices = nmachines; break;
        case R_KERNEL: field.nchoices = nkernels; break;
        case R_LEVEL: field.nchoices = nlevels + 1; break;
        case R_LOCK: if (c.encrypt == ENC_TPM) return; break;
        case R_ARR_COMPUTE: if (!strcmp(vocab_word(&storage_roles, c.array_role), "data")) return; break;
        case R_PASS: case R_PASSWORD: {
            char one[256] = "", two[256] = "";
            int ok = prompt(translated.prompt, one, sizeof one, 1) && one[0] &&
                     prompt(_("The same again:"), two, sizeof two, 1);
            if (ok && strcmp(one, two) != 0) ui_notice_set(&installer_notice, THEME_ERROR, "%s", _("The two were not the same; nothing changed."));
            else if (ok) { base_copy_z(field.text, field.text_size, one); installer_notice.text[0] = '\0'; }
            explicit_bzero(one, sizeof one);
            explicit_bzero(two, sizeof two);
            return;
        }
        }
        enum ui_field_event event = key == K_LEFT ? UI_FIELD_ADJUST_LEFT : key == K_RIGHT ? UI_FIELD_ADJUST_RIGHT : UI_FIELD_ENTER;
        ui_field_step(&field, event, NULL, &(struct ui_prompt){ .on_help = help_screen, .on_quit = quit_setup });
        if (id == R_IME) c.ime_touched = 1;
        if (id == R_ARR_ROLE && !strcmp(vocab_word(&storage_roles, c.array_role), "data")) c.array_compute_storage = 0;
        if (id == R_ARR_COMPUTE && c.array_compute_storage)
            for (int i = 0; i < c.nextra; i++) c.extra[i].compute_storage = 0;
        return;
    }
    for (size_t k = 0; k < sizeof partition_slots / sizeof *partition_slots; k++) {
        if (partition_slots[k].row != id) continue;
        pick_part(_(partition_slots[k].title), partition_slots[k].value, partition_slots[k].size,
                  partition_slots[k].optional, NULL);
        prune_extra(0);
        return;
    }
    switch (id) {
    case R_START_LANG:
        if (nlanguages > 0) ui_lang = (ui_lang + nlanguages + dir) % nlanguages;
        setenv("LOCACHY_LANG", lang_code(ui_lang), 1);
        base_language_reload();
        if (!c.lang_touched) { c.lang = ui_lang; follow_language(1); }
        break;
    case R_START_KEYMAP: {
        /* The layout chosen: installer, disk passphrase prompt and rescue terminal type with it. */
        static const char *items[MAX_LIST];
        char next[512], out[512];
        if (!described) reread();
        for (int i = 0; i < nkeymaps; i++) items[i] = keymaps[i];
        int got = pick(_("Keyboard layout: this installer, the disk passphrase at boot and the system type with it"),
                       items, nkeymaps, base_text_index(keymaps, sizeof keymaps[0], nkeymaps, c.keymap));
        if (got < 0 || strcmp(keymaps[got], c.keymap) == 0) break;
        snprintf(next, sizeof next, "%s.next", KEYMAP_TABLE);
        char *const argv[] = { KEYTABLE, keymaps[got], next, NULL };
        if (base_run_capture(argv, out, sizeof out, out, sizeof out, 0) != 0 || keys_layout_load(next) < 0) {
            ui_notice_set(&installer_notice, THEME_ERROR, _("No key table for %s: %s"), keymaps[got], out);
            remove(next);
            keys_layout_load(KEYMAP_TABLE); /* the layout before (US, without its table) */
            break;
        }
        rename(next, KEYMAP_TABLE);
        base_copy_z(c.keymap, sizeof c.keymap, keymaps[got]);
        say("installer: keymap %s", c.keymap);
        if (c.passphrase[0] || c.password[0]) {
            memset(c.passphrase, 0, sizeof c.passphrase);
            memset(c.password, 0, sizeof c.password);
            ui_notice_set(&installer_notice, THEME_ACCENT_TEXT, "%s", _("The passphrase and the password were typed with the other layout: set them again."));
        }
        break;
    }
    case R_START_ROTATION: {
        struct screen_output disp;
        if (!primary_display(&disp)) break;
        char conn[32];
        int cur = -1;
        if (!parse_rotation_choice(c.screen_rotation, conn, sizeof conn, &cur) || strcmp(conn, disp.name) != 0)
            cur = -1;
        int next = monitor_transform_step(cur, dir);
        if (monitor_profiles_set_transform(disp.name, next) < 0) {
            ui_notice_set(&installer_notice, THEME_ERROR, "%s", _("Cannot save screen rotation."));
            break;
        }
        if (next >= 0) snprintf(c.screen_rotation, sizeof c.screen_rotation, "%s=%s", disp.name, monitor_transform_name(next));
        else c.screen_rotation[0] = '\0';
        screen_rescale();
        say("installer: screen rotation %s %s", disp.name, next >= 0 ? monitor_transform_name(next) : "auto");
        installer_notice.text[0] = '\0';
        break;
    }
    case R_START_INSTALL:
        if (!described) reread();
        if (described) go_page(M_STEPS, S_NETWORK);
        break;
    case R_START_RESCUE: run_on_screen((char *const[]){ RESCUE_CMD, NULL }); break;
    case R_START_TERM:
    case R_TERMINAL: run_on_screen((char *const[]){ TERM_CMD, NULL }); reread(); break;
    case R_START_REBOOT: power(1); break;
    case R_START_OFF: power(0); break;
    case R_NEXT: go_page(M_STEPS, step + 1); break;
    case R_NET_SETUP: run_on_screen((char *const[]){ TERM_CMD, NMTUI, NULL }); reread(); break;
    case R_SWAP:
        snprintf(text, sizeof text, "%d", c.swap_gib);
        if (prompt(_("Swap in GiB (0: none):"), text, sizeof text, 0)) c.swap_gib = atoi(text);
        c.swap_gib = base_clamp(c.swap_gib, 0, 1024);
        break;
    case R_ARR_NAME:
        base_copy_z(text, sizeof text, c.array_name);
        if (prompt(_("Btrfs array name:"), text, sizeof text, 0)) {
            if (!valid_ident(text, IDENT_VOLUME)) ui_notice_set(&installer_notice, THEME_ERROR, "%s", _("Volume name: lowercase letters, digits, ., _ or - (start with letter or digit)."));
            else if (volume_name_taken(text, 0, -1, 0)) ui_notice_set(&installer_notice, THEME_ERROR, _("Volume name %s is already used."), text);
            else { base_copy_z(c.array_name, sizeof c.array_name, text); installer_notice.text[0] = '\0'; }
        }
        break;
    case R_WINMAINT_DISK:
    case R_WINMAINT_GIB: {
        if (id == R_WINMAINT_DISK) {
            const char *opts[MAX_DISKS + 2];
            int n = 0, cur = 0;
            opts[n++] = "";
            if (c.disk_mode == WHOLE && c.disk[0]) opts[n++] = c.disk;
            for (int i = 0; i < ndisks; i++) if (is_secondary_disk(i)) opts[n++] = disks[i].path;
            for (int i = 0; i < n; i++) if (!strcmp(opts[i], c.winmaint_disk)) { cur = i; break; }
            base_copy_z(c.winmaint_disk, sizeof c.winmaint_disk, opts[(cur + n + dir) % n]);
            if (!c.winmaint_disk[0]) break;
        }
        int lo = winmaint_min_gib, hi = winmaint_max_gib, wi = disk_index(c.winmaint_disk);
        struct winmaint_capacity cap = winmaint_capacity(c.winmaint_disk, wi >= 0 ? &disks[wi] : NULL);
        if (cap.bytes >= 0) {
            long long avail = cap.bytes - cap.reserved - winmaint_overhead;
            long long gib = avail > 0 ? avail / (1LL << 30) : 0;
            if (gib < hi) hi = (int)gib;
        }
        if (id == R_WINMAINT_DISK) {
            if (c.winmaint_gib < lo) c.winmaint_gib = (hi >= winmaint_default_gib || hi < lo) ? winmaint_default_gib : lo;
            if (hi >= lo && c.winmaint_gib > hi) c.winmaint_gib = hi;
            break;
        }
        static const int presets[] = { 40, 48, 64, 96, 128, 256, 512, 1024, 2048, 4096 };
        int clamp_hi = hi >= lo ? hi : winmaint_max_gib;
        if (key != K_LEFT && key != K_RIGHT) {
            snprintf(text, sizeof text, "%d", c.winmaint_gib);
            if (prompt(_("Windows C: size in GiB:"), text, sizeof text, 0))
                c.winmaint_gib = base_clamp(atoi(text), lo, clamp_hi);
            break;
        }
        int steps[16], nsteps = 0, cand[16] = { lo, winmaint_default_gib }, ncand = 2;
        for (size_t i = 0; i < sizeof presets / sizeof presets[0]; i++) cand[ncand++] = presets[i];
        for (int i = 0; i < ncand; i++) {
            int v = cand[i], dup = 0;
            if (v < lo || v > hi) continue;
            for (int j = 0; j < nsteps; j++) dup |= steps[j] == v;
            if (!dup && nsteps < 16) {
                int pos = nsteps++;
                while (pos > 0 && steps[pos - 1] > v) { steps[pos] = steps[pos - 1]; pos--; }
                steps[pos] = v;
            }
        }
        if (!nsteps) steps[nsteps++] = lo;
        int cur = 0;
        for (int i = 0; i < nsteps; i++) if (steps[i] <= c.winmaint_gib) cur = i;
        c.winmaint_gib = steps[(cur + nsteps + dir) % nsteps];
        break;
    }
    case R_RESCAN: reread(); break;
    case R_LANG:
        if (nlanguages > 0) c.lang = (c.lang + nlanguages + dir) % nlanguages;
        c.lang_touched = 1;
        follow_language(1);
        break;
    case R_TZ: {
        static const char *items[MAX_LIST];
        for (int i = 0; i < nzones; i++) items[i] = !strcmp(zones[i], "auto") ? _("automatic (from the network)") : zones[i];
        int got = pick(_("Time zone"), items, nzones, base_text_index(zones, sizeof zones[0], nzones, c.timezone));
        if (got >= 0) base_copy_z(c.timezone, sizeof c.timezone, zones[got]);
        break;
    }
    case R_CPU:
        base_copy_z(text, sizeof text, c.cpu);
        if (prompt(_("Own builds for the CPU (gcc -march; auto: this one):"), text, sizeof text, 0))
            base_copy_z(c.cpu, sizeof c.cpu, text[0] ? text : "auto");
        break;
    case R_HIBERNATE:
        if (c.hibernate >= 0) snprintf(text, sizeof text, "%d", c.hibernate);
        else text[0] = '\0';
        if (prompt(_("Hibernate after (seconds asleep; empty: as the system has it):"), text, sizeof text, 0))
            c.hibernate = text[0] ? atoi(text) : -1;
        break;
    case R_INSTALL:
        if (refresh_installer("begin") == 0) begin_install_current();
        break;
    default:
        if (id >= R_PROBLEM && id < R_PROBLEM + NSTEPS) go_page(M_STEPS, id - R_PROBLEM);
        else if (id >= R_CONTAINER && id < R_CONTAINER + ncontainers) {
            c.container_on[id - R_CONTAINER] ^= 1;
            c.containers_touched = 1;
        } else if (id >= R_MODULE && id < R_MODULE + nmodules) {
            c.module_on[id - R_MODULE] ^= 1;
            c.modules_touched = 1;
            follow_language(0);
        } else if (id >= R_EXTRA_DISK && id < R_EXTRA_DISK + ndisks) {
            int di = id - R_EXTRA_DISK;
            if (!is_secondary_disk(di)) return;
            const struct disk *d = &disks[di];
            int existing = base_text_index(c.extra, sizeof c.extra[0], c.nextra, d->path);
            struct extra_disk cur = existing >= 0 ? c.extra[existing] : (struct extra_disk){0};
            struct extra_disk_form f = {
                .d = d, .action = cur.action, .role = cur.role, .compute_storage = cur.compute_storage,
                .encrypt = existing >= 0 && (cur.action == EXTRA_FMT_EXT4 || cur.action == EXTRA_FMT_BTRFS) ? cur.encrypt : VENC_AUTO,
                .actions = { _("Leave untouched"), _("Attach existing partition (keep data)"),
                             _("Format whole disk (ext4)"), _("Format whole disk (btrfs)"), _("Add to Btrfs array") },
                .eitems = { _("Follow system disk (auto)"), _("LUKS2"), _("None") },
            };
            base_copy_z(f.part, sizeof f.part, cur.part);
            if (existing >= 0 && cur.action != EXTRA_ARRAY && cur.name[0]) base_copy_z(f.name, sizeof f.name, cur.name);
            else {
                base_copy_z(f.name, sizeof f.name, "data");
                for (int n = 2; volume_name_taken(f.name, 0, existing, array_members(NULL, 0, NULL) >= 2) && n <= 32; n++)
                    snprintf(f.name, sizeof f.name, "data%d", n);
            }
            for (int i = 0; i < storage_roles.n; i++) {
                const char *rn = storage_roles.word[i];
                base_copy_z(f.rtexts[i], sizeof f.rtexts[0],
                            !strcmp(rn, "shared") ? _("shared (System Drives + Compute)") :
                            !strcmp(rn, "data") ? _("data (System Drives only)") :
                            !strcmp(rn, "compute") ? _("compute (Compute only)") : rn);
                f.ritems[i] = f.rtexts[i];
            }
            char title[256], info_disk[512];
            snprintf(title, sizeof title, _("Additional disk %s"), d->path);
            disk_text(d, info_disk, sizeof info_disk);
            if (ui_form_run(&(struct ui_form){
                .bar_title = _("installer"), .info = { title, info_disk, NULL }, .label_width = 32, .show_back = 1,
                .notice = f.notice, .rebuild = extra_disk_form_rebuild,
                .on_action = extra_disk_form_action, .validate = extra_disk_form_validate,
                .on_help = help_screen, .tab_nav = 1, .arg = &f, .modal.wait = installer_modal_wait,
            }) != 1) return;
            if (f.action == EXTRA_NONE) {
                extra_remove(existing);
                ui_notice_set(&installer_notice, THEME_ACCENT_TEXT, _("%s left untouched."), d->path);
                return;
            }
            if (existing < 0) { if (c.nextra >= MAX_DISKS) return; existing = c.nextra++; }
            struct extra_disk *ex = &c.extra[existing];
            *ex = (struct extra_disk){ .action = f.action };
            base_copy_z(ex->disk, sizeof ex->disk, d->path);
            if (f.action == EXTRA_ARRAY) {
                if (!c.array_name[0]) base_copy_z(c.array_name, sizeof c.array_name, "pool");
                ui_notice_set(&installer_notice, THEME_ACCENT_TEXT, _("%s added to Btrfs array %s."), d->path, c.array_name);
                return;
            }
            if (f.action == EXTRA_ATTACH) base_copy_z(ex->part, sizeof ex->part, f.part);
            base_copy_z(ex->name, sizeof ex->name, f.name);
            ex->role = f.role;
            ex->encrypt = f.action == EXTRA_ATTACH ? VENC_NONE : f.encrypt;
            ex->compute_storage = strcmp(vocab_word(&storage_roles, f.role), "data") != 0 ? f.compute_storage : 0;
            if (ex->compute_storage) {
                for (int i = 0; i < c.nextra; i++) if (i != existing) c.extra[i].compute_storage = 0;
                c.array_compute_storage = 0;
            }
            installer_notice.text[0] = '\0';
        } else if (id >= R_DISK && id < R_DISK + ndisks) {
            base_copy_z(c.disk, sizeof c.disk, disks[id - R_DISK].path);
            extra_remove(base_text_index(c.extra, sizeof c.extra[0], c.nextra, c.disk));
        }
    }
}

static int save_provider_cb(const char *cap, const char *pkg, char *err, size_t err_size, void *arg)
{
    (void)arg;
    char out[512];
    char *const argv[] = { INSTALL_CMD, "--set-provider", (char *)cap, (char *)pkg, NULL };
    if (base_run_capture(argv, out, sizeof out, out, sizeof out, 0) != 0) {
        out[strcspn(out, "\r\n")] = '\0';
        base_copy_z(err, err_size, out);
        return -1;
    }
    return 0;
}

static void choose_providers(int focus_idx)
{
    int notice_error = 0;
    struct ui_aur_prov_pick spec = {
        .bar_title = _("installer"), .list = &pending_prov, .focus_idx = focus_idx,
        .save = save_provider_cb, .refresh = refresh_providers, .on_help = help_screen,
        .notice = installer_notice.text,
        .notice_error = &notice_error, .modal.wait = installer_modal_wait,
    };
    int r = ui_pick_aur_providers(&spec);
    if (notice_error) installer_notice.role = THEME_ERROR;
    refresh_providers(NULL);
    if (r == 1 && aur_prov_unresolved(&pending_prov) == 0)
        /* TRANSLATORS: c is the c key; keep it. */
        ui_notice_set(&installer_notice, THEME_ACCENT_TEXT, "%s", _("AUR providers saved; c continues."));
    else if (r == 0) ui_notice_set(&installer_notice, THEME_ACCENT_TEXT, "%s", _("Provider choice cancelled."));
}

static void outcome_command(int id, int key)
{
    int is_copy = id == IBTN_COPY, select_all = log_all && is_copy;
    if (!is_copy) log_all = 0;
    if (id == IC_SELECT_ALL) {
        textsel_clear();
        log_all = 1;
        ui_notice_set(&installer_notice, THEME_ACCENT_TEXT, "%s", _("The whole output is selected: Ctrl+C copies it."));
        return;
    }
    if (is_copy) {
        char *text, cmd[512];
        const char *from;
        if (select_all) {
            char path[512];
            snprintf(path, sizeof path, "%s/%s", RUN_DIR, INSTALL_LOG);
            int fd = open(path, O_RDONLY | O_CLOEXEC);
            off_t end = fd < 0 ? 0 : lseek(fd, 0, SEEK_END), start = end > COPY_OUTPUT_MAX ? end - COPY_OUTPUT_MAX : 0;
            size_t size = end > 0 ? (size_t)(end - start) : 0;
            text = fd >= 0 && end > 0 ? malloc(size + 1) : NULL;
            ssize_t got = text ? pread(fd, text, size, start) : -1;
            if (fd >= 0) close(fd);
            if (got <= 0) {
                free(text);
                ui_notice_set(&installer_notice, THEME_ERROR, "%s", _("There is no output to copy yet."));
                return;
            }
            text[got] = '\0';
            char *nl = start > 0 ? memchr(text, '\n', (size_t)got) : NULL;
            from = nl ? nl + 1 : text;
        } else {
            text = textsel_get();
            if (text && text[0]) from = text;
            else if (mode == M_PROVIDERS && aur_prov_unresolved(&pending_prov) > 0) {
                aur_prov_command(&pending_prov, INSTALL_CMD, cmd, sizeof cmd);
                from = cmd;
            } else from = trust_command ? trust_command : error_line;
        }
        if (*from || select_all) textsel_copy_to_notice(0, from, &installer_notice);
        else ui_notice_set(&installer_notice, THEME_ACCENT_TEXT, "%s", _("Nothing selected: drag over text, or double-click a word, or triple-click a line."));
        free(text);
        return;
    }
    if (pending_prov.count > 0) {
        if (id == IC_PROV_MOVE) { prov_sel = base_clamp(prov_sel + (key == K_UP ? -1 : 1), 0, pending_prov.count - 1); return; }
        if (id == IC_PROV_OPEN) { textsel_clear(); choose_providers(prov_sel); return; }
    }
    if (id == IBTN_TERM) { run_on_screen((char *const[]){ TERM_CMD, NULL }); if (mode == M_PROVIDERS) refresh_providers(NULL); }
    else if (id == IC_SCROLL) {
        int max_top = out_pane.nlines > out_pane.area.rows ? out_pane.nlines - out_pane.area.rows : 0;
        out_pane.top = base_clamp(out_pane.top + (key == K_PGUP ? -10 : 10), 0, max_top);
        log_follow = out_pane.top >= max_top;
    } else if (id == IBTN_PROVIDERS) { textsel_clear(); choose_providers(-1); }
    else if (id == IBTN_REBOOT || id == IBTN_POWEROFF) power(id == IBTN_REBOOT);
    else if (id == IBTN_BACK_SUM) { go_page(M_STEPS, S_SUMMARY); reread(); }
    else if (id == IBTN_CONTINUE) {
        if (mode == M_PROVIDERS) {
            refresh_providers(NULL);
            if (aur_prov_unresolved(&pending_prov) > 0) {
                /* TRANSLATORS: s is the s key; keep it. */
                ui_notice_set(&installer_notice, THEME_ERROR, "%s", _("Choose the remaining AUR provider(s) first (s)."));
                return;
            }
        }
        textsel_clear();
        if (refresh_installer("continue") == 0) continue_install_current();
    }
}

static int app_on_event(struct ui_app *a, enum ui_app_event ev, int index, int key, int mods,
                        const struct ui_pointer *ptr, void *arg)
{
    (void)ptr; (void)arg;
    switch (ev) {
    case UI_APP_EV_SIDEBAR: { /* moving through the steps keeps the focus where it is */
        enum ui_app_focus focus = a->focus;
        go_page(M_STEPS, index);
        a->focus = focus;
        return UI_APP_REDRAW;
    }
    case UI_APP_EV_SELECT:
        if (index >= 0 && index < nentries) selected = entries[index].id;
        for (int k = 0; k < nentries; k++) {
            if (!entry_is_title(k, NULL)) { if (index == k) a->list_top = 0; break; }
        }
        return UI_APP_REDRAW;
    case UI_APP_EV_ACTIVATE:
        if (index >= 0 && index < nentries) { selected = entries[index].id; act(selected, '\n'); }
        return UI_APP_REDRAW;
    case UI_APP_EV_CANCEL:
        if (!((1u << mode) & I_OUTCOME)) return UI_APP_CONT;
        log_all = 0;
        textsel_clear();
        return UI_APP_REDRAW;
    case UI_APP_EV_BACK:
        if (mode != M_STEPS) return UI_APP_CONT;
        go_page(M_START, 0);
        return UI_APP_REDRAW;
    case UI_APP_EV_BUTTON: {
        if (index >= IBTN_TERM && index <= IBTN_PROVIDERS) outcome_command(index, 0);
        else if (index == IBTN_CHOOSE) act(selected, '\n');
        else if (index == IBTN_QUIT) quit_setup(NULL);
        else if (index == IBTN_STEPS && mode == M_STEPS)
            a->focus = app.focus == UI_FOCUS_LIST ? UI_FOCUS_SIDEBAR : UI_FOCUS_LIST;
        else if ((index == IBTN_PREV || index == IBTN_NEXT) && mode == M_STEPS)
            go_page(M_STEPS, step + (index == IBTN_PREV ? -1 : 1));
        else if (index == IBTN_START) go_page(M_START, 0);
        return UI_APP_REDRAW;
    }
    case UI_APP_EV_KEY: {
        if ((1u << mode) & I_OUTCOME) {
            int action = key_list_action(key, mods);
            int id = action == ACT_COPY ? IBTN_COPY : action == ACT_SELECT_ALL ? IC_SELECT_ALL :
                     key >= ' ' && key < 0x7F && (mods & (KEYS_ALT | KEYS_META)) ? 0 : command_key(key);
            outcome_command(id, key);
            return UI_APP_REDRAW;
        }
        if (key >= ' ' && key < 0x7F && (mods & (KEYS_ALT | KEYS_META))) return UI_APP_CONT;
        if (mode == M_STEPS && app.focus != UI_FOCUS_LIST) {
            if (key == ' ') { a->focus = UI_FOCUS_LIST; return UI_APP_REDRAW; }
            return UI_APP_CONT;
        }
        const struct ui_field_spec *f = wizard_field(selected);
        int adjustable = (f && f->kind != UI_FIELD_TEXT) || (selected >= R_REPO && selected < R_REPO + nrepos);
        if (key == ' ' || ((key == K_LEFT || key == K_RIGHT) && adjustable)) {
            act(selected, key);
            return UI_APP_REDRAW;
        }
        if (mode == M_STEPS && key == K_LEFT) { a->focus = UI_FOCUS_SIDEBAR; return UI_APP_REDRAW; }
        break;
    }
    default: break;
    }
    return UI_APP_CONT;
}

static int installer_tick(struct ui_app *a, void *arg)
{
    (void)a; (void)arg;
    if (job) check_install();
    else if (mode == M_PROVIDERS) refresh_providers(NULL);
    if (mode == M_PROVIDERS && !prov_prompted && aur_prov_unresolved(&pending_prov) > 0) {
        prov_prompted = 1;
        textsel_clear();
        choose_providers(-1);
    }
    return UI_APP_REDRAW;
}

static int installer_input(struct ui_app *a, const struct ui_input *in, void *arg)
{
    (void)arg;
    int key = in->key, command = command_key(key);
    if (command == IBTN_PREV || command == IBTN_NEXT) {
        int was_in = a->focus == UI_FOCUS_LIST;
        go_page(M_STEPS, step + (command == IBTN_PREV ? -1 : 1));
        if (!was_in) a->focus = UI_FOCUS_SIDEBAR;
        return UI_APP_REDRAW;
    }
    const struct pointer_event *e = in->pointer.event;
    if (!((1u << mode) & I_OUTCOME) || !e) return UI_APP_PASS;
    int hit = in->pointer.hit;
    if (e->wheel && hit == UI_APP_HIT_PANE) {
        ui_pane_key(&out_pane, key, in->mods);
        log_follow = out_pane.top + out_pane.area.rows >= out_pane.nlines;
        return UI_APP_REDRAW;
    }
    int on_prov = mode == M_PROVIDERS && hit >= IHIT_PROV_BASE && hit < IHIT_PROV_BASE + pending_prov.count;
    if (on_prov && e->button == BTN_LEFT && e->pressed) {
        prov_sel = hit - IHIT_PROV_BASE;
        textsel_clear();
        choose_providers(prov_sel);
        return UI_APP_REDRAW;
    }
    int on_btn = hit >= UI_APP_HIT_BUTTON && hit < UI_APP_HIT_USER;
    struct ui_notice copy_feedback = {0};
    if (!e->wheel && textsel_pointer_copy(e, !on_btn && !on_prov, textsel_copy_notice, &copy_feedback) != TEXTSEL_NONE) {
        if (copy_feedback.text[0]) installer_notice = copy_feedback;
        log_all = 0;
        return UI_APP_REDRAW;
    }
    return UI_APP_PASS;
}

int main(int argc, char **argv)
{
    int state_fd = -1;
    if (argc > 1 && strncmp(argv[1], "--state-fd=", 11) == 0) {
        char *end;
        errno = 0;
        long n = strtol(argv[1] + 11, &end, 10);
        if (errno || *end || n < 3 || n > 1048576) return 2;
        state_fd = (int)n;
        /* The descriptor crosses exactly one exec. No description helper,
         * terminal or backend may inherit the sealed choices and secrets. */
        int flags = fcntl(state_fd, F_GETFD);
        if (flags < 0 || fcntl(state_fd, F_SETFD, flags | FD_CLOEXEC) < 0) {
            close(state_fd);
            return 2;
        }
    }
    if (argc > 1 && strcmp(argv[1], "--text") == 0) { /* after a crash: the console as it was */
        base_console_restore(STDIN_FILENO, -1);
        return 0;
    }
    if (!install_log.lines && ui_log_init(&install_log, &(struct ui_log_spec){
            .max_lines = 4096, .max_line = 4095, .flags = UI_LOG_CR_REPLACE,
        }, NULL) < 0) {
        if (state_fd >= 0) close(state_fd);
        fprintf(stderr, "installer: output log: %s\n", strerror(errno));
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    const char *lang = getenv("LOCACHY_LANG");
    base_copy_z(initial_lang, sizeof initial_lang, lang ? lang : "");
    ui_lang = initial_lang[0] ? lang_index(initial_lang) : 0;
    if (!initial_lang[0]) setenv("LOCACHY_LANG", lang_code(ui_lang), 1);
    base_language_reload();
    atexit(at_exit);
    static const int fatal[] = { SIGTERM, SIGHUP, SIGINT, SIGQUIT, SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
    for (size_t i = 0; i < sizeof fatal / sizeof fatal[0]; i++) signal(fatal[i], on_fatal);
    if (!devices_control(1)) {
        base_console_restore(console, console_kb);
        fprintf(stderr, "installer: no screen to use; locachy-install --help is the installer on the console\n");
        return 1;
    }
    say("installer: started");
    reread();
    installer_notice.text[0] = '\0';
    /* The description again: the disks or the networks may have changed. */
    if (!described) ui_notice_set(&installer_notice, THEME_ERROR, "%s", _("locachy-install --describe-json failed; the terminal shows why."));
    selected = R_START_INSTALL;
    app = (struct ui_app){
        .focus = UI_FOCUS_LIST, .notice_buf = &installer_notice, .single_click_activate = 1, .wheel_moves_sel = 1,
        .translate_buttons = 1,
        .on_event = app_on_event, .on_input = installer_input, .on_tick = installer_tick,
        .on_help = help_screen, .on_quit = quit_setup, .post_paint = draw_selection, .on_sync = installer_sync,
    };
    if (stopped_installation) {
        /* Only the backend's non-secret status enters the new UI. Secrets
         * are deliberately absent and are asked again before resume. */
        if (recover_installation() < 0) {
            ui_notice_set(&installer_notice, THEME_ERROR, "%s", _("The stopped installation record cannot be restored safely; nothing was continued."));
        }
    }
    if (state_fd >= 0) {
        char action[16];
        int restored = described ? restore_session(state_fd, action, sizeof action) : -1;
        if (!described) close(state_fd);
        if (restored < 0) ui_notice_set(&installer_notice, THEME_ERROR, "%s", _("The updated installer cannot restore the choices. Nothing was continued."));
        else {
            setenv("LOCACHY_LANG", lang_code(ui_lang), 1);
            base_language_reload();
            if (!strcmp(action, "continue")) continue_install_current();
            else { go_page(M_STEPS, S_SUMMARY); begin_install_current(); }
        }
    }
    ui_app_run(&app);
    return 0;
}
