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
#include <linux/kd.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "base.h"
#include "clipboard.h"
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
static struct named modules[MAX_ITEMS], containers[MAX_ITEMS], machines[16], imes[8];
static int nmodules, ncontainers, nmachines, nimes;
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
#define DEFAULT_TEXTS(X) X(user) X(hostname) X(keymap) X(timezone) X(update_repo) X(update_branch) \
    X(apps_repo) X(apps_branch)
static struct {
    char user[32], hostname[64], keymap[48], timezone[64], update_repo[256], update_branch[128];
    char apps_repo[256], apps_branch[128];
    int swap_gib, copy_network;
    unsigned char repos[4];
} dflt;
static int described; /* the description was read */
static struct json_object *stopped_installation; /* non-secret backend resume information */
static int recovered_installation; /* choices restored without secrets from an older live interface */
static char backend_revision[48];

/* What is chosen. */
enum { WHOLE, PARTS, MOUNTED };
enum { ENC_OFF, ENC_PASS, ENC_TPM };
enum { EXTRA_NONE, EXTRA_ATTACH, EXTRA_FMT_EXT4, EXTRA_FMT_BTRFS, EXTRA_ARRAY };
enum { VENC_AUTO, VENC_LUKS, VENC_NONE };
struct extra_disk {
    char disk[64], part[64], name[36]; /* disk first: FIND(c.extra, ...) finds a choice by it */
    int action, role, encrypt, compute_storage;
};
static struct choices {
    int lang; /* 0 English, 1 Chinese: the system's */
    int disk_mode, swap_gib, encrypt, boot_lock, ntp, ime, machine, level, rank, copy_network, hibernate;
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
    for (int i = 0; i < nlanguages; i++) {
        if (strcmp(languages[i], code) == 0) return i;
    }
    size_t len = strcspn(code, ".@");
    for (int i = 0; len > 0 && i < nlanguages; i++) {
        if (strncmp(languages[i], code, len) == 0 &&
            (languages[i][len] == '\0' || languages[i][len] == '_' ||
             languages[i][len] == '.' || languages[i][len] == '@')) {
            return i;
        }
    }
    return 0;
}

static const char *lang_label(int idx)
{
    const char *code = lang_code(idx);
    if (strcmp(code, "en_US.UTF-8") == 0 || strcmp(code, "en_US") == 0) return "English";
    if (strcmp(code, "zh_CN.UTF-8") == 0 || strcmp(code, "zh_CN") == 0) return "\xe4\xb8\xad\xe6\x96\x87";
    return code;
}

static char notice[512];
static int notice_error;

static void tell(int error, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void tell(int error, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(notice, sizeof notice, fmt, ap);
    va_end(ap);
    notice_error = error;
}

/* The console the program was started on: graphics mode, its keyboard
 * off (keys reach this program through evdev only), and back. */
static int console = -1, console_kb = K_UNICODE;

static void console_restore(void)
{
    if (console < 0) return;
    ioctl(console, KDSKBMODE, console_kb);
    ioctl(console, KDSETMODE, KD_TEXT);
    tcflush(console, TCIFLUSH); /* nothing typed here is left for the shell */
}

static void remove_secrets(void)
{
    static const char *const names[] = { "passphrase", "password" };
    char path[512];
    for (size_t i = 0; i < 2; i++) {
        snprintf(path, sizeof path, "%s/%s", RUN_DIR, names[i]);
        unlink(path);
    }
}

static void on_fatal(int sig) { console_restore(); remove_secrets(); signal(sig, SIG_DFL); raise(sig); }
static void at_exit(void) { remove_secrets(); console_restore(); }

/* Only the live refresh needs separate machine-readable stdout and a
 * persistent diagnostic log. Ordinary captures keep their original policy. */
static const char *capture_error_log;

/* Run argv and keep what it prints (and its errors, with both), at most
 * size - 1 bytes: its exit status, or -1. With capture_error_log, its errors
 * (their last 64 KiB, where the reason is) go to that file instead. */
static int capture(char *const argv[], char *out, size_t size, int both)
{
    static char errors[64 * 1024];
    int rc = capture_error_log ? base_run_io(argv, NULL, 0, out, size, errors, sizeof errors, 0, BASE_RUN_ERR_TAIL)
                               : base_run_capture(argv, out, size, both ? out : NULL, both ? size : 0, 0);
    if (capture_error_log) {
        int fd = open(capture_error_log, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) {
            size_t n = strlen(errors);
            if (write(fd, errors, n) != (ssize_t)n) {} /* a diagnostic log, as the child's own writes were */
            close(fd);
        }
    }
    return rc >= 128 ? -1 : rc;
}

/* The description's fields by name are json-helpers.h's; jint takes any
 * number (jobj_int64 only an integer). */
static long long jint(struct json_object *o, const char *key)
{
    return json_object_get_int64(jobj_get(o, key));
}

static int jlen(struct json_object *a)
{
    return a && json_object_is_type(a, json_type_array) ? (int)json_object_array_length(a) : 0;
}

static const char *jtext(struct json_object *a, int i)
{
    const char *s = json_object_get_string(json_object_array_get_idx(a, (size_t)i));
    return s ? s : "";
}

/* The index of name in n rows of stride bytes (each starting with its
 * name: a char[][] or an array of structs whose name comes first), or -1. */
static int find_text(const void *rows, size_t stride, int n, const char *name)
{
    for (int i = 0; i < n; i++) {
        if (name && strcmp((const char *)rows + (size_t)i * stride, name) == 0) return i;
    }
    return -1;
}
#define FIND(rows, n, name) find_text((rows), sizeof (rows)[0], (n), (name))

static int jhas(struct json_object *a, const char *s)
{
    for (int i = 0; i < jlen(a); i++) {
        if (strcmp(jtext(a, i), s) == 0) return 1;
    }
    return 0;
}

/* The nonempty strings of array a into rows of stride bytes, at most max;
 * fallback (NULL-terminated) when there are none: how many. */
static int load_texts(struct json_object *a, char *rows, size_t stride, int max, const char *const *fallback)
{
    int n = 0;
    for (int i = 0; i < jlen(a) && n < max; i++) {
        if (jtext(a, i)[0]) base_copy_z(rows + (size_t)n++ * stride, stride, jtext(a, i));
    }
    if (n == 0) {
        for (; fallback && *fallback; fallback++) base_copy_z(rows + (size_t)n++ * stride, stride, *fallback);
    }
    return n;
}
#define LOAD_TEXTS(a, rows, max, fallback) load_texts((a), (rows)[0], sizeof (rows)[0], (max), (fallback))

/* Named items (name, and text from key) of array a, at most max: how many. */
static int load_named(struct json_object *a, struct named *items, int max, const char *key)
{
    int n = 0;
    for (; n < jlen(a) && n < max; n++) {
        struct json_object *o = json_object_array_get_idx(a, (size_t)n);
        memset(&items[n], 0, sizeof items[n]);
        base_copy_z(items[n].name, sizeof items[n].name, jobj_str(o, "name", ""));
        if (key) base_copy_z(items[n].text, sizeof items[n].text, jobj_str(o, key, ""));
        items[n].flag = json_object_get_boolean(jobj_get(o, "host"));
    }
    return n;
}

/* The description: what there is to choose, the defaults, the disks. */
static int load_description(void)
{
    static char buf[1 << 20];
    char *const argv[] = { INSTALL_CMD, "--describe-json", NULL };
    if (capture(argv, buf, sizeof buf, 0) != 0) return -1;
    struct json_object *d = json_tokener_parse(buf);
    if (!d) return -1;
    if (stopped_installation) json_object_put(stopped_installation);
    stopped_installation = jobj_obj(d, "installation");
    if (stopped_installation) json_object_get(stopped_installation);
    struct json_object *def = jobj_get(d, "defaults"), *a, *o;
#define LOAD_DEFAULT(k) base_copy_z(dflt.k, sizeof dflt.k, jobj_str(def, #k, ""));
    DEFAULT_TEXTS(LOAD_DEFAULT)
#undef LOAD_DEFAULT
    dflt.swap_gib = (int)jint(def, "swap_gib");
    dflt.copy_network = json_object_get_boolean(jobj_get(def, "copy_network"));
    nrepos = LOAD_TEXTS(jobj_get(d, "repo_sections"), repo_names, 4, NULL);
    for (int i = 0; i < nrepos; i++) dflt.repos[i] = (unsigned char)jhas(jobj_get(def, "repos"), repo_names[i]);
    static const char *const roles[] = { "shared", "data", "compute", NULL };
    static const char *const raids[] = { "single", "raid0", "raid1", "raid10", NULL };
    static const char *const english[] = { "en_US.UTF-8", NULL };
    storage_roles.n = LOAD_TEXTS(jobj_get(d, "storage_roles"), storage_roles.word, 8, roles);
    storage_raids.n = LOAD_TEXTS(jobj_get(d, "storage_raids"), storage_raids.word, 8, raids);
    o = jobj_get(d, "winmaint");
    winmaint_min_gib = (int)jint(o, "min_gib");
    winmaint_default_gib = (int)jint(o, "default_gib");
    winmaint_max_gib = (int)jint(o, "max_gib");
    if (winmaint_min_gib <= 0) winmaint_min_gib = 40;
    if (winmaint_max_gib < winmaint_min_gib) winmaint_max_gib = 4096;
    if (winmaint_default_gib < winmaint_min_gib) winmaint_default_gib = winmaint_min_gib < 48 ? 48 : winmaint_min_gib;
    if (winmaint_default_gib > winmaint_max_gib) winmaint_default_gib = winmaint_max_gib;
    nlanguages = LOAD_TEXTS(jobj_get(d, "languages"), languages, MAX_LANGUAGES, english);
    if (ui_lang < 0 || ui_lang >= nlanguages) ui_lang = 0;
    if (c.lang < 0 || c.lang >= nlanguages) c.lang = 0;
    o = jobj_get(d, "levels");
    nlevels = LOAD_TEXTS(jobj_get(o, "supported"), levels, 8, NULL);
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
    nkeymaps = LOAD_TEXTS(jobj_get(d, "keymaps"), keymaps, MAX_LIST, NULL);
    base_copy_z(zones[0], sizeof zones[0], "auto"); /* first: from the network */
    nzones = 1 + LOAD_TEXTS(jobj_get(d, "timezones"), zones + 1, MAX_LIST - 1, NULL);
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
    base_copy_z(backend_revision, sizeof backend_revision, jobj_str(jobj_get(d, "source_revision"), "commit", ""));
    net_profiles = (int)jint(d, "network_profiles");
    memory_bytes = jint(d, "memory_bytes");
    esp_bytes = jint(d, "esp_bytes");
    min_root_bytes = jint(d, "min_root_bytes");
    a = jobj_get(d, "disks");
    for (ndisks = 0; ndisks < jlen(a) && ndisks < MAX_DISKS; ndisks++) {
        struct json_object *j = json_object_array_get_idx(a, (size_t)ndisks), *kids = jobj_get(j, "children");
        struct disk *k = &disks[ndisks];
        memset(k, 0, sizeof *k);
        int64_t free_tail = -1;
        const struct json_field df[] = {
            { "path", JSON_F_STR, k->path, sizeof k->path, 0 },
            { "model", JSON_F_STR, k->model, sizeof k->model, 0 },
            { "serial", JSON_F_STR, k->serial, sizeof k->serial, 0 },
            { "tran", JSON_F_STR, k->tran, sizeof k->tran, 0 },
            { "in_use", JSON_F_STR, k->in_use, sizeof k->in_use, 0 },
            { "pttype", JSON_F_STR, k->pttype, sizeof k->pttype, 0 },
            { "fstype", JSON_F_STR, k->fstype, sizeof k->fstype, 0 },
            { "free_tail", JSON_F_I64, &free_tail, 0, 0 },
            { "maintenance_windows", JSON_F_BOOL, &k->winmaint, 0, 0 },
            { "removable", JSON_F_BOOL, &k->removable, 0, 0 },
        };
        jobj_decode_fields(j, df, sizeof df / sizeof df[0]);
        k->free_tail = free_tail;
        k->size = jint(j, "size");
        k->log_sec = (int)jint(j, "log_sec");
        for (k->nparts = 0; k->nparts < jlen(kids) && k->nparts < MAX_PARTS; k->nparts++) {
            struct json_object *p = json_object_array_get_idx(kids, (size_t)k->nparts), *m = jobj_get(p, "mountpoints");
            struct part *q = &k->parts[k->nparts];
            const struct json_field pf[] = {
                { "path", JSON_F_STR, q->path, sizeof q->path, 0 },
                { "fstype", JSON_F_STR, q->fstype, sizeof q->fstype, 0 },
                { "label", JSON_F_STR, q->label, sizeof q->label, 0 },
                { "parttypename", JSON_F_STR, q->type, sizeof q->type, 0 },
                { "maintenance_windows", JSON_F_BOOL, &q->winmaint, 0, 0 },
            };
            jobj_decode_fields(p, pf, sizeof pf / sizeof pf[0]);
            q->size = jint(p, "size");
            for (int i = 0; i < jlen(m); i++) {
                size_t n = strlen(q->mounts);
                snprintf(q->mounts + n, sizeof q->mounts - n, "%s%s", n ? "," : "", jtext(m, i));
            }
        }
    }
    json_object_put(d);
    described = 1;
    return 0;
}

/* The defaults that follow the system's language (modules: CJK fonts;
 * programs: with the desktop; the input method), unless chosen by hand. */
static void follow_modules(void)
{
    if (c.containers_touched) return;
    int desk = FIND(modules, nmodules, "desktop");
    int on = desk >= 0 && c.module_on[desk];
    for (int i = 0; i < ncontainers; i++) c.container_on[i] = (unsigned char)(containers[i].def[0] && on);
}

static void follow_language(void)
{
    int li = c.lang >= 0 && c.lang < nlanguages ? c.lang : 0;
    if (!c.modules_touched) {
        for (int i = 0; i < nmodules; i++) c.module_on[i] = modules[i].def[li];
    }
    follow_modules();
    if (!c.ime_touched) {
        const char *want = strncmp(lang_code(li), "zh", 2) == 0 ? "zh" : "off";
        int idx = FIND(imes, nimes, want);
        c.ime = idx >= 0 ? idx : 0;
    }
}

/* A storage role's or RAID profile's index by name (the first when unknown),
 * and the word at an index (the default word outside the list). */
static int vocab_index(const struct vocab *v, const char *name)
{
    int i = FIND(v->word, v->n, name);
    return i < 0 ? 0 : i;
}

static const char *vocab_word(const struct vocab *v, int idx)
{
    return idx >= 0 && idx < v->n ? v->word[idx] : v->def;
}

static const char *venc_name(int enc)
{
    return enc == VENC_LUKS ? "luks" : enc == VENC_NONE ? "none" : "auto";
}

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

static void format_rotation_label(const struct screen_output *out, char *buf, size_t size)
{
    char conn[32];
    int t = -1;
    if (parse_rotation_choice(c.screen_rotation, conn, sizeof conn, &t) &&
        (!out || strcmp(conn, out->name) == 0)) {
        base_copy_z(buf, size, _(rotation_labels[t]));
        return;
    }
    int eff = out ? (out->transform & 3) : -1;
    if (eff >= 0 && eff < 4) snprintf(buf, size, _("Automatic (%s)"), _(rotation_labels[eff]));
    else base_copy_z(buf, size, _("Automatic"));
}

static void set_defaults(void)
{
    c.lang = ui_lang;
    c.disk_mode = WHOLE;
    c.swap_gib = dflt.swap_gib;
    c.encrypt = ENC_PASS;
    c.secure_boot = tpm_setup_mode;
    c.boot_lock = c.ntp = c.rank = 1;
    c.copy_network = dflt.copy_network;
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
#define SET_DEFAULT(k) base_copy_z(c.k, sizeof c.k, dflt.k);
    DEFAULT_TEXTS(SET_DEFAULT)
#undef SET_DEFAULT
    base_copy_z(c.cpu, sizeof c.cpu, "auto");
    memcpy(c.repo_on, dflt.repos, sizeof c.repo_on);
    follow_language();
}

/* A disk (or a partition of any disk) by its path (a struct's first member). */
static int disk_index(const char *path)
{
    return path[0] ? FIND(disks, ndisks, path) : -1;
}

static const struct part *find_part(const char *path)
{
    for (int i = 0; i < ndisks && path[0]; i++) {
        int k = FIND(disks[i].parts, disks[i].nparts, path);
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
    if (p->mounts[0]) {
        size_t n = strlen(out);
        snprintf(out + n, size - n, _("  in use: %s"), p->mounts);
    }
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

static void extra_clear_disk(const char *disk)
{
    int idx = FIND(c.extra, c.nextra, disk);
    if (idx < 0) return;
    memmove(&c.extra[idx], &c.extra[idx + 1], (size_t)(c.nextra - idx - 1) * sizeof c.extra[0]);
    c.nextra--;
    memset(&c.extra[c.nextra], 0, sizeof c.extra[0]);
}

static int array_member_count(void)
{
    int n = 0;
    for (int i = 0; i < c.nextra; i++) {
        if (c.extra[i].action == EXTRA_ARRAY) n++;
    }
    return n;
}

static void clear_other_compute_storage(int keep_extra_idx, int keep_array)
{
    for (int i = 0; i < c.nextra; i++) {
        if (i != keep_extra_idx) c.extra[i].compute_storage = 0;
    }
    if (!keep_array) c.array_compute_storage = 0;
}

static int is_secondary_disk(int i)
{
    if (i < 0 || i >= ndisks) return 0;
    if (c.disk_mode == WHOLE && c.disk[0] && strcmp(disks[i].path, c.disk) == 0) return 0;
    if (c.disk_mode == PARTS) {
        for (int k = 0; k < disks[i].nparts; k++) {
            const char *p = disks[i].parts[k].path;
            if ((c.esp[0] && strcmp(p, c.esp) == 0) || (c.root[0] && strcmp(p, c.root) == 0) ||
                (c.swap[0] && strcmp(p, c.swap) == 0)) {
                return 0;
            }
        }
    }
    return 1;
}

static int part_attachable(const struct part *p)
{
    if (!p || p->mounts[0] || p->winmaint) return 0;
    if (strcasestr(p->type, "swap") || strcasestr(p->type, "efi system")) return 0;
    return strcmp(p->fstype, "ext4") == 0 || strcmp(p->fstype, "btrfs") == 0 || strcmp(p->fstype, "xfs") == 0 ||
           strcmp(p->fstype, "ntfs") == 0 || strcmp(p->fstype, "exfat") == 0 || strcmp(p->fstype, "vfat") == 0;
}

static int disk_has_extra_format(const char *disk)
{
    int idx = FIND(c.extra, c.nextra, disk);
    return idx >= 0 && (c.extra[idx].action == EXTRA_FMT_EXT4 || c.extra[idx].action == EXTRA_FMT_BTRFS);
}

static long long winmaint_tail_bytes(void)
{
    return (long long)c.winmaint_gib * (1LL << 30) + (256LL << 20);
}

static long long disk_needs(void)
{
    /* With what locachy-install's partitioning takes besides the partitions: the 1 MiB
     * before the first one and the 2 MiB it keeps free at the end. */
    long long need = (3LL << 20) + esp_bytes + (long long)c.swap_gib * (1LL << 30) + min_root_bytes;
    if (c.disk_mode == WHOLE && c.winmaint_disk[0] && c.disk[0] && strcmp(c.winmaint_disk, c.disk) == 0) {
        need += winmaint_tail_bytes();
    }
    return need;
}

static int problem_extra_storage(char *out, size_t size)
{
#define FAIL(...) do { snprintf(out, size, __VA_ARGS__); return 1; } while (0)
    int arr_count = array_member_count();
    if (arr_count == 1) FAIL("%s", _("Btrfs array needs at least 2 disks."));
    if (arr_count >= 2) {
        if (!valid_ident(c.array_name, IDENT_VOLUME)) FAIL("%s", _("The Btrfs array name must use lowercase letters, digits, ., _ or -."));
        if (strcmp(vocab_word(&storage_raids, c.array_raid), "raid10") == 0 && arr_count < 4)
            FAIL("%s", _("Btrfs RAID10 requires at least 4 disks."));
        if (c.array_compute_storage && strcmp(vocab_word(&storage_roles, c.array_role), "data") == 0)
            FAIL("%s", _("Default Compute storage needs role shared or compute."));
    }
    int compute_count = arr_count >= 2 && c.array_compute_storage;
    for (int i = 0; i < c.nextra; i++) {
        const struct extra_disk *e = &c.extra[i];
        int di = disk_index(e->disk);
        if (di < 0 || !is_secondary_disk(di)) FAIL(_("%s is no longer available as an additional disk."), e->disk);
        if (disks[di].in_use[0]) FAIL("%s", disks[di].in_use);
        if (e->action != EXTRA_ATTACH && disks[di].winmaint) FAIL(_("%s holds Maintenance Windows partitions and cannot be formatted."), e->disk);
        if (e->action == EXTRA_ARRAY) continue;
        if (!valid_ident(e->name, IDENT_VOLUME)) FAIL(_("Invalid volume name for %s."), e->disk);
        if (e->action == EXTRA_ATTACH) {
            const struct part *p = find_part(e->part);
            if (!p || !part_attachable(p)) FAIL(_("%s cannot be attached (choose a supported partition)."), e->part[0] ? e->part : e->disk);
        }
        if (e->compute_storage) {
            if (strcmp(vocab_word(&storage_roles, e->role), "data") == 0)
                FAIL(_("Volume %s: default Compute storage needs role shared or compute."), e->name);
            compute_count++;
        }
        if (arr_count >= 2 && strcmp(e->name, c.array_name) == 0) FAIL(_("Duplicate volume name: %s."), e->name);
        for (int j = i + 1; j < c.nextra; j++) {
            if (c.extra[j].action != EXTRA_ARRAY && strcmp(e->name, c.extra[j].name) == 0) FAIL(_("Duplicate volume name: %s."), e->name);
        }
    }
    if (compute_count > 1) FAIL("%s", _("Only one volume may be the default Compute storage."));
    if (c.winmaint_disk[0]) {
        int wi = disk_index(c.winmaint_disk);
        if (wi < 0) FAIL(_("Maintenance Windows disk %s is not present."), c.winmaint_disk);
        if (c.winmaint_gib < winmaint_min_gib || c.winmaint_gib > winmaint_max_gib)
            FAIL(_("Windows C: size must be between %d and %d GiB."), winmaint_min_gib, winmaint_max_gib);
        if (disks[wi].log_sec > 0 && disks[wi].log_sec != 512)
            FAIL(_("%s uses %d-byte sectors; Maintenance Windows needs a disk with 512-byte sectors."), c.winmaint_disk, disks[wi].log_sec);
        int on_primary = c.disk_mode == WHOLE && c.disk[0] && strcmp(c.winmaint_disk, c.disk) == 0;
        int ex_i = FIND(c.extra, c.nextra, c.winmaint_disk);
        if (on_primary) { /* included in disk_needs() */ }
        else if (!is_secondary_disk(wi)) FAIL("%s", _("Maintenance Windows on the system disk requires whole-disk installation."));
        else if (disks[wi].in_use[0]) FAIL("%s", disks[wi].in_use);
        else if (ex_i >= 0 && c.extra[ex_i].action == EXTRA_ARRAY) FAIL(_("%s cannot host both Maintenance Windows and a Btrfs array."), c.winmaint_disk);
        else if (disk_has_extra_format(c.winmaint_disk)) {
            long long need = (1LL << 30) + winmaint_tail_bytes() + (4LL << 20);
            if (disks[wi].size < need) {
                char need_s[32];
                text_human_size(need, need_s, sizeof need_s);
                FAIL(_("%s needs at least %s for the formatted volume and Maintenance Windows."), c.winmaint_disk, need_s);
            }
        } else {
            long long need = winmaint_tail_bytes();
            const char *pt = disks[wi].pttype;
            if (disks[wi].winmaint) FAIL(_("%s already holds Maintenance Windows partitions."), c.winmaint_disk);
            if (!pt[0] && disks[wi].nparts == 0 && disks[wi].fstype[0])
                FAIL(_("%s has a whole-disk filesystem (%s); Maintenance Windows would overwrite it."), c.winmaint_disk, disks[wi].fstype);
            if (pt[0] && strcmp(pt, "gpt") != 0)
                FAIL(_("%s has a partition table of type %s; Maintenance Windows needs GPT."), c.winmaint_disk, strcmp(pt, "dos") == 0 ? "MBR (dos)" : pt);
            if (disks[wi].free_tail < 0) FAIL(_("The unallocated space at the end of %s cannot be measured."), c.winmaint_disk);
            if (disks[wi].free_tail < need) {
                char need_s[32], have_s[32];
                text_human_size(need, need_s, sizeof need_s);
                text_human_size(disks[wi].free_tail, have_s, sizeof have_s);
                FAIL(_("%s needs at least %s unallocated after its last partition for Maintenance Windows (%s there)."),
                     c.winmaint_disk, need_s, have_s);
            }
        }
    }
#undef FAIL
    return 0;
}

static int problem(int step, char *out, size_t size)
{
    out[0] = '\0';
    if (step == S_DISK && c.disk_mode == WHOLE) {
        int i = disk_index(c.disk);
        char need[32];
        text_human_size(disk_needs(), need, sizeof need);
        if (i < 0) snprintf(out, size, "%s", _("Choose the disk to install on."));
        else if (disks[i].in_use[0]) snprintf(out, size, "%s", disks[i].in_use);
        else if (disks[i].winmaint) snprintf(out, size, _("%s holds Maintenance Windows partitions; installing here would erase them."), disks[i].path);
        else if (disks[i].size < disk_needs()) snprintf(out, size, _("%s is too small: %s are needed."), disks[i].path, need);
        else problem_extra_storage(out, size);
    } else if (step == S_DISK && c.disk_mode == PARTS) {
        const char *chosen[3] = { c.esp, c.root, c.swap }, *wm = NULL;
        for (int k = 0; k < 3 && !wm; k++) {
            const struct part *p = chosen[k][0] ? find_part(chosen[k]) : NULL;
            if (p && p->winmaint) wm = chosen[k];
        }
        if (!c.esp[0] || !c.root[0]) snprintf(out, size, "%s", _("Choose the EFI system partition and the root partition."));
        else if (!strcmp(c.esp, c.root) || (c.swap[0] && (!strcmp(c.swap, c.root) || !strcmp(c.swap, c.esp))))
            snprintf(out, size, "%s", _("The partitions must be different ones."));
        else if (wm) snprintf(out, size, _("%s is a Maintenance Windows partition; installing here would erase it."), wm);
        else problem_extra_storage(out, size);
    } else if (step == S_DISK && c.disk_mode == MOUNTED) {
        problem_extra_storage(out, size);
    } else if (step == S_ENCRYPTION && c.encrypt != ENC_OFF && !c.passphrase[0]) {
        snprintf(out, size, "%s", _("Set the disk passphrase."));
    } else if (step == S_USER) {
        if (!valid_ident(c.user, IDENT_USER)) snprintf(out, size, "%s", _("The user name: small letters, digits, - and _, starting with a letter."));
        else if (!c.password[0]) snprintf(out, size, "%s", _("Set the user's password."));
        else if (!valid_ident(c.hostname, IDENT_HOST)) snprintf(out, size, "%s", _("The computer's name: letters, digits and -, up to 63."));
    }
    return out[0] != '\0';
}

/* A page: lines of titles, notes and items (what can be selected: an id
 * from the R_ ones), built from the choices each time it is drawn. */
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
    R_MACHINE, R_LEVEL, R_CPU, R_RANK, R_UPD_REPO, R_UPD_BRANCH, R_APPS_REPO, R_APPS_BRANCH, R_HIBERNATE,
    R_INSTALL,
    R_DISK = 1000, R_EXTRA_DISK = 1500, R_MODULE = 2000, R_CONTAINER = 3000, R_REPO = 4000, R_PROBLEM = 5000,
};
struct entry {
    int id;
    char text[512];
};
static struct entry entries[MAX_ENTRIES];
static int nentries;

static void add(int id, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void add(int id, const char *fmt, ...)
{
    if (nentries == MAX_ENTRIES) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(entries[nentries].text, sizeof entries[0].text, fmt, ap);
    va_end(ap);
    entries[nentries++].id = id;
}

/* An item: its label, padded to the column of the values, and its value. */
static void add_item(int id, const char *label, const char *value)
{
    char pad[160];
    add(id, "%s %s", ui_pad(pad, sizeof pad, label, LABEL_CELLS), value);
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

static const char *yes_no(int on) { return on ? _("yes") : _("no"); }
static const char *zone_label(const char *zone) { return strcmp(zone, "auto") == 0 ? _("automatic (from the network)") : zone; }

/* "< value >": what Left and Right change. */
static const char *choice(const char *value)
{
    static char buf[4][600];
    static int i;
    i = (i + 1) % 4;
    snprintf(buf[i], sizeof buf[i], "< %s >", value);
    return buf[i];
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

/* Direct wizard rows share their label, storage and editor. Runtime pickers
 * and rows with side effects keep their existing handlers. */
#define WIZ_FIELD(r, k, member, name_, prompt_) [r] = { .id = r, .kind = k, .label = name_, .prompt = prompt_, \
    .offset = offsetof(struct choices, member), .size = sizeof c.member }
static const struct ui_field_spec wizard_fields[R_INSTALL] = {
    WIZ_FIELD(R_NET_COPY, UI_FIELD_TOGGLE, copy_network, NULL, NULL),
    WIZ_FIELD(R_PASS, UI_FIELD_TEXT, passphrase, N_("Passphrase"), N_("Disk passphrase:")),
    WIZ_FIELD(R_SB, UI_FIELD_TOGGLE, secure_boot, N_("Secure Boot with this computer's own keys"), NULL),
    WIZ_FIELD(R_SB_MICROSOFT, UI_FIELD_TOGGLE, secure_boot_microsoft, N_("Microsoft's keys too"), NULL),
    WIZ_FIELD(R_USER, UI_FIELD_TEXT, user, N_("User name"), N_("User name:")),
    WIZ_FIELD(R_FULL_NAME, UI_FIELD_TEXT, full_name, N_("Full name"), N_("Full name:")),
    WIZ_FIELD(R_PASSWORD, UI_FIELD_TEXT, password, N_("Password"), N_("The user's password:")),
    WIZ_FIELD(R_HOST, UI_FIELD_TEXT, hostname, N_("Computer name"), N_("Computer name:")),
    WIZ_FIELD(R_LOCK, UI_FIELD_TOGGLE, boot_lock, N_("Lock the screen at power-on"), NULL),
    WIZ_FIELD(R_NTP, UI_FIELD_TOGGLE, ntp, N_("Network time"), NULL),
    WIZ_FIELD(R_RANK, UI_FIELD_TOGGLE, rank, N_("Rank the mirrors first"), NULL),
    WIZ_FIELD(R_UPD_REPO, UI_FIELD_TEXT, update_repo, N_("Updates from"), N_("Updates from (a git URL, or off):")),
    WIZ_FIELD(R_UPD_BRANCH, UI_FIELD_TEXT, update_branch, N_("Branch"), N_("Branch:")),
    WIZ_FIELD(R_APPS_REPO, UI_FIELD_TEXT, apps_repo, N_("App presets from"), N_("App presets from (a git URL, or off):")),
    WIZ_FIELD(R_APPS_BRANCH, UI_FIELD_TEXT, apps_branch, N_("App presets branch"), N_("App presets branch:")),
};
#undef WIZ_FIELD

static void add_fields(int first, int last)
{
    struct ui_field fields[R_INSTALL];
    size_t n = ui_form_emit_fields(fields, R_INSTALL, wizard_fields + first, (size_t)(last - first + 1), &c, 0, NULL);
    for (size_t i = 0; i < n; i++) {
        const struct ui_field *f = &fields[i];
        int id = f->id;
        char secret[64];
        const char *value = f->ival ? choice(yes_no(*f->ival)) : f->text;
        if (id == R_PASS || id == R_PASSWORD) {
            if (!value[0]) value = _("not set");
            else {
                snprintf(secret, sizeof secret, P_("set (%d character)", "set (%d characters)", (unsigned long)strlen(value)),
                         (int)strlen(value));
                value = secret;
            }
        } else if (id == R_FULL_NAME && !value[0]) value = "-";
        else if (id == R_LOCK && c.encrypt == ENC_TPM) value = _("yes (the TPM opens the disk)");
        add_item(id, _(f->label), value);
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
                 venc_name(e->encrypt), e->name, vocab_word(&storage_roles, e->role), comp);
    } else {
        snprintf(out, size, _("array (%s, %s) as %s [%s]%s"), vocab_word(&storage_raids, c.array_raid),
                 venc_name(c.array_encrypt), c.array_name, vocab_word(&storage_roles, c.array_role), comp);
    }
}

static void winmaint_label(char *out, size_t size)
{
    if (!c.winmaint_disk[0]) base_copy_z(out, size, _("off"));
    else if (c.disk_mode == WHOLE && c.disk[0] && !strcmp(c.winmaint_disk, c.disk))
        snprintf(out, size, _("on system disk (%s)"), c.winmaint_disk);
    else if (disk_has_extra_format(c.winmaint_disk))
        snprintf(out, size, _("on %s (reserved tail)"), c.winmaint_disk);
    else
        snprintf(out, size, _("on %s"), c.winmaint_disk);
}

/* Join selected names from items[] with sep (fallback empty when none). */
static void join_chosen(char *out, size_t size, const struct named *items, const unsigned char *on, int n,
                        const char *sep, const char *empty)
{
    out[0] = '\0';
    for (int i = 0; i < n; i++) {
        size_t len = strlen(out);
        if (on[i]) snprintf(out + len, size - len, "%s%s", len ? sep : "", items[i].name);
    }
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
        const char *const parts[] = { c.esp, c.root, c.swap };
        for (int k = 0; k < 3; k++) {
            const struct part *p = find_part(parts[k]);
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
            if (p) {
                part_text(p, line, sizeof line);
                add(E_NOTE, _("    attached (keep data, volume %s): %s"), vname, line);
            } else if (ex->part[0]) {
                add(E_NOTE, _("    attached (keep data, volume %s): %s"), vname, ex->part);
            }
        } else if (ex->action == EXTRA_FMT_EXT4 || ex->action == EXTRA_FMT_BTRFS || ex->action == EXTRA_ARRAY) {
            int di = disk_index(ex->disk);
            if (di >= 0) {
                int with_wm = (ex->action == EXTRA_FMT_EXT4 || ex->action == EXTRA_FMT_BTRFS) &&
                              c.winmaint_disk[0] && strcmp(c.winmaint_disk, ex->disk) == 0;
                disk_text(&disks[di], line, sizeof line);
                add(E_WARN, with_wm ? _("    erased (volume %s, Maintenance Windows tail): %s")
                                    : _("    erased (volume %s): %s"),
                    vname, line);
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
        add_item(R_START_LANG, _("Language"), choice(lang_label(ui_lang)));
        add_item(R_START_KEYMAP, _("Keyboard layout"), c.keymap);
        struct screen_output disp;
        if (primary_display(&disp)) {
            char rot[128];
            format_rotation_label(&disp, rot, sizeof rot);
            add_item(R_START_ROTATION, _("Screen rotation"), choice(rot));
        }
        add(E_GAP, " ");
        static const struct { int id; const char *label; } start_rows[] = {
            { R_START_INSTALL, N_("Install LOCachy") },
            { R_START_TERM, N_("Terminal (a root shell, for repairs)") },
            { R_START_RESCUE, N_("Rescue mode") },
            { R_START_REBOOT, N_("Reboot") },
            { R_START_OFF, N_("Power off") },
        };
        for (size_t i = 0; i < sizeof start_rows / sizeof start_rows[0]; i++)
            add(start_rows[i].id, "%s", _(start_rows[i].label));
        add(E_GAP, " ");
        add_wrapped(E_NOTE, _("The terminal is a root shell on this live system: nmtui, cryptsetup, arch-chroot, "
                              "locachy-install --help. exit comes back here."), width);
        return;
    }
    switch (step) {
    case S_NETWORK: {
        struct status_fields st;
        base_status_fields(&st);
        add(E_TITLE, "%s", _("Network"));
        add_wrapped(E_NOTE, _("The installation downloads its packages: it needs the network."), width);
        snprintf(line, sizeof line, "%s %s", st.network[0] ? st.network : _("not connected"), st.address);
        add_item(E_NOTE, _("Now"), line);
        add_item(R_NET_SETUP, _("Set up Wi-Fi or a wire"), _("Enter: nmtui"));
        snprintf(line, sizeof line, P_("%s (%d network saved here)", "%s (%d networks saved here)", (unsigned long)net_profiles),
                 yes_no(c.copy_network), net_profiles);
        add_item(R_NET_COPY, _("Saved networks for the system"), choice(line));
        break;
    }
    case S_DISK: {
        static const char *const modes[] = { N_("the whole of a disk"), N_("partitions chosen here"),
                                             N_("filesystems mounted at /mnt") };
        add(E_TITLE, "%s", _("Disk"));
        add_item(R_DISK_MODE, _("Install on"), choice(_(modes[c.disk_mode])));
        if (c.disk_mode == WHOLE) {
            add_wrapped(E_NOTE, _("Everything on the chosen disk is erased; it gets an EFI system partition, swap and the root."),
                        width);
            for (int i = 0; i < ndisks; i++) {
                int on = strcmp(disks[i].path, c.disk) == 0;
                disk_text(&disks[i], line, sizeof line);
                add(R_DISK + i, "(%c) %s%s%s", on ? '*' : ' ', line, disks[i].removable ? _("  removable") : "",
                    disks[i].in_use[0] ? _("  in use") : "");
                for (int k = 0; on && k < disks[i].nparts; k++) {
                    part_text(&disks[i].parts[k], list, sizeof list);
                    add(E_WARN, _("      erased: %s"), list);
                }
                if (on && disks[i].nparts == 0) add(E_NOTE, "      %s", _("no partitions on it"));
            }
            if (ndisks == 0) add(E_WARN, "%s", _("No disk to install on was found (the live medium is not one)."));
            snprintf(line, sizeof line, P_("%d GiB", "%d GiB", (unsigned long)c.swap_gib), c.swap_gib);
            add_item(R_SWAP, _("Swap"), choice(line));
            text_human_size(memory_bytes, size, sizeof size);
            snprintf(line, sizeof line, _("Hibernation writes the memory into the swap: this computer has %s."), size);
            add_wrapped(E_NOTE, line, width);
        } else if (c.disk_mode == PARTS) {
            add_item(R_ESP, _("EFI system partition"), c.esp[0] ? c.esp : _("Enter: choose"));
            add_item(R_ROOT, _("Root partition"), c.root[0] ? c.root : _("Enter: choose"));
            add_item(R_SWAP_PART, _("Swap partition"), c.swap[0] ? c.swap : _("none"));
            add_wrapped(E_WARN, _("Each of them is formatted: what is on it is lost."), width);
        } else {
            add_wrapped(E_NOTE, _("Prepared in the terminal: an empty ext4 labelled locachy-root at /mnt, an empty FAT32 at /mnt/efi."),
                        width);
            add_item(R_TERMINAL, _("Terminal"), _("Enter: open it"));
        }
        if (ndisks > 1) {
            int any_secondary = 0;
            for (int i = 0; i < ndisks; i++) any_secondary |= is_secondary_disk(i);
            if (any_secondary) {
                add(E_GAP, " ");
                add(E_TITLE, "%s", _("Additional disks & arrays"));
                for (int i = 0; i < ndisks; i++) {
                    if (!is_secondary_disk(i)) continue;
                    int ei = FIND(c.extra, c.nextra, disks[i].path);
                    extra_disk_summary(ei >= 0 ? &c.extra[ei] : NULL, why, sizeof why);
                    text_human_size(disks[i].size, size, sizeof size);
                    snprintf(line, sizeof line, "%.63s (%.31s)", disks[i].path, size);
                    add_item(R_EXTRA_DISK + i, line, why);
                }
                int arr = array_member_count();
                if (arr >= 2) {
                    const char *elabel = c.array_encrypt == VENC_LUKS ? _("LUKS2") :
                                         c.array_encrypt == VENC_NONE ? _("none") : _("auto (follow system)");
                    add_item(R_ARR_NAME, _("Btrfs array name"), c.array_name);
                    add_item(R_ARR_RAID, _("Array RAID mode"), choice(vocab_word(&storage_raids, c.array_raid)));
                    add_item(R_ARR_ROLE, _("Array role"), choice(vocab_word(&storage_roles, c.array_role)));
                    add_item(R_ARR_ENC, _("Array encryption"), choice(elabel));
                    if (strcmp(vocab_word(&storage_roles, c.array_role), "data") != 0)
                        add_item(R_ARR_COMPUTE, _("Array as Compute storage"), choice(yes_no(c.array_compute_storage)));
                } else if (arr == 1) {
                    add(E_WARN, "%s", _("Btrfs array needs at least 2 disks."));
                }
            }
        }
        if (ndisks > 0) {
            add(E_GAP, " ");
            add(E_TITLE, "%s", _("Maintenance Windows"));
            winmaint_label(why, sizeof why);
            add_item(R_WINMAINT_DISK, _("Hosted on"), choice(why));
            if (c.winmaint_disk[0]) {
                snprintf(line, sizeof line, P_("%d GiB", "%d GiB", (unsigned long)c.winmaint_gib), c.winmaint_gib);
                add_item(R_WINMAINT_GIB, _("Windows C: size"), choice(line));
                if (disk_has_extra_format(c.winmaint_disk)) {
                    snprintf(line, sizeof line, _("Formatting %s reserves the tail for Maintenance Windows."),
                             c.winmaint_disk);
                    add_wrapped(E_NOTE, line, width);
                }
            }
        }
        add(E_GAP, " ");
        add_item(R_RESCAN, _("Disks changed"), _("Enter: look again"));
        break;
    }
    case S_ENCRYPTION:
        add(E_TITLE, "%s", _("Encryption"));
        add_item(R_ENC, _("Encrypt the disk"), choice(c.encrypt == ENC_OFF ? _("off") :
                 c.encrypt == ENC_PASS ? _("with a passphrase") : _("passphrase and TPM auto-unlock")));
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
    case S_USER:
        add(E_TITLE, "%s", _("User"));
        add_fields(R_USER, R_LOCK);
        break;
    case S_REGION:
        add(E_TITLE, "%s", _("Region"));
        add_item(R_LANG, _("Language"), choice(lang_label(c.lang)));
        add_item(R_TZ, _("Time zone"), zone_label(c.timezone));
        add_fields(R_NTP, R_NTP);
        add_item(R_IME, _("Input method"), choice(nimes ? imes[c.ime].text : "-"));
        break;
    case S_SOFTWARE:
        add(E_TITLE, "%s", _("Modules"));
        for (int i = 0; i < nmodules; i++) {
            add(R_MODULE + i, "[%c] %s %s", c.module_on[i] ? 'x' : ' ', ui_pad(pad, sizeof pad, modules[i].name, 12),
                modules[i].text);
        }
        add(E_GAP, " ");
        add(E_TITLE, "%s", _("Programs"));
        for (int i = 0; i < ncontainers; i++) {
            add(R_CONTAINER + i, "[%c] %s %s", c.container_on[i] ? 'x' : ' ', ui_pad(pad, sizeof pad, containers[i].name, 12),
                containers[i].flag ? _("a host program") : _("in a container"));
        }
        break;
    case S_SYSTEM:
        add(E_TITLE, "%s", _("System"));
        add_item(R_MACHINE, _("Machine profile"),
                 choice(!nmachines ? "-" : machines[c.machine].text[0] ? machines[c.machine].text : machines[c.machine].name));
        add_item(R_LEVEL, _("Packages' CPU level"),
                 choice(auto_label(c.level == 0, c.level > 0 ? levels[c.level - 1] : "", level_auto)));
        add_item(R_CPU, _("Own builds for the CPU"), auto_label(strcmp(c.cpu, "auto") == 0, c.cpu, cpu_model));
        for (int i = 0; i < nrepos; i++) {
            snprintf(line, sizeof line, _("Repository section %s"), repo_names[i]);
            add_item(R_REPO + i, line, choice(yes_no(c.repo_on[i])));
        }
        add_fields(R_RANK, R_APPS_BRANCH);
        snprintf(line, sizeof line, P_("%d second", "%d seconds", (unsigned long)c.hibernate), c.hibernate);
        add_item(R_HIBERNATE, _("Hibernate after"), c.hibernate < 0 ? _("as the system has it") : line);
        break;
    default: {
        add(E_TITLE, "%s", _("Summary"));
        int problems = 0;
        for (int s = 0; s < NSTEPS; s++) {
            if (problem(s, why, sizeof why)) {
                add(R_PROBLEM + s, "! %s: %s", _(step_names[s]), why);
                problems++;
            }
        }
        if (!problems) add(E_NOTE, "%s", _("Nothing is missing. Install asks once more before it writes anything."));
        add(E_GAP, " ");
        if (c.disk_mode == WHOLE) {
            int i = disk_index(c.disk);
            if (i >= 0) {
                disk_text(&disks[i], list, sizeof list);
                snprintf(line, sizeof line, P_("all of %s; swap %d GiB", "all of %s; swap %d GiB", (unsigned long)c.swap_gib),
                         list, c.swap_gib);
            } else {
                snprintf(line, sizeof line, "%s", _("not chosen"));
            }
        } else if (c.disk_mode == PARTS) {
            snprintf(line, sizeof line, _("EFI %s, root %s, swap %s"), c.esp[0] ? c.esp : "?", c.root[0] ? c.root : "?",
                     c.swap[0] ? c.swap : _("none"));
        } else {
            snprintf(line, sizeof line, "%s", _("the filesystems mounted at /mnt and /mnt/efi"));
        }
        add_item(E_NOTE, _("Disk"), line);
        if (c.nextra > 0) {
            char arr_devs[512] = "";
            int arr_n = 0;
            for (int e = 0; e < c.nextra; e++) {
                const struct extra_disk *ex = &c.extra[e];
                if (ex->action == EXTRA_ARRAY) {
                    size_t n = strlen(arr_devs);
                    snprintf(arr_devs + n, sizeof arr_devs - n, "%s%s", n ? " + " : "", ex->disk);
                    arr_n++;
                    continue;
                }
                extra_disk_summary(ex, list, sizeof list);
                snprintf(line, sizeof line, "%s: %s", ex->disk, list);
                add_item(E_NOTE, _("Storage volume"), line);
            }
            if (arr_n > 0) {
                snprintf(line, sizeof line, _("%s (%s, %s, %s) on %s%s"), c.array_name, vocab_word(&storage_raids, c.array_raid),
                         venc_name(c.array_encrypt), vocab_word(&storage_roles, c.array_role), arr_devs,
                         c.array_compute_storage ? _(" [Compute storage]") : "");
                add_item(E_NOTE, _("Btrfs array"), line);
            }
        }
        if (c.winmaint_disk[0]) {
            winmaint_label(why, sizeof why);
            snprintf(line, sizeof line, _("%s, Windows C: %d GiB"), why, c.winmaint_gib);
            add_item(E_NOTE, _("Maintenance Windows"), line);
        }
        add_erased();
        add_item(E_NOTE, _("Encryption"), c.encrypt == ENC_OFF ? _("off") :
                 c.encrypt == ENC_PASS ? _("with a passphrase") : _("passphrase and TPM auto-unlock"));
        if (tpm_setup_mode) {
            add_item(E_NOTE, _("Secure Boot"), !c.secure_boot ? _("as the firmware has it") :
                     c.secure_boot_microsoft ? _("this computer's own keys and Microsoft's") :
                     _("this computer's own keys"));
        }
        snprintf(line, sizeof line, _("%s%s%s%s on %s; lock at power-on: %s"), c.user, c.full_name[0] ? " (" : "",
                 c.full_name, c.full_name[0] ? ")" : "", c.hostname, yes_no(c.boot_lock || c.encrypt == ENC_TPM));
        add_item(E_NOTE, _("User"), line);
        snprintf(line, sizeof line, _("%s; keyboard %s; time zone %s; network time %s"), lang_label(c.lang),
                 c.keymap, zone_label(c.timezone), yes_no(c.ntp));
        add_item(E_NOTE, _("Region"), line);
        add_item(E_NOTE, _("Input method"), nimes ? imes[c.ime].text : "-");
        join_chosen(list, sizeof list, modules, c.module_on, nmodules, ", ", _("none"));
        add_item(E_NOTE, _("Modules"), list);
        join_chosen(list, sizeof list, containers, c.container_on, ncontainers, ", ", _("none"));
        add_item(E_NOTE, _("Programs"), list);
        snprintf(line, sizeof line, _("%s; packages for %s; own builds for %s"),
                 !nmachines ? "-" : machines[c.machine].text[0] ? machines[c.machine].text : machines[c.machine].name,
                 auto_label(c.level == 0, c.level > 0 ? levels[c.level - 1] : "", level_auto),
                 auto_label(strcmp(c.cpu, "auto") == 0, c.cpu, cpu_model));
        add_item(E_NOTE, _("System"), line);
        if (c.screen_rotation[0]) {
            char rconn[32];
            int rt = -1;
            if (parse_rotation_choice(c.screen_rotation, rconn, sizeof rconn, &rt)) {
                snprintf(line, sizeof line, "%s: %s", rconn, _(rotation_labels[rt]));
                add_item(E_NOTE, _("Screen rotation"), line);
            }
        }
        list[0] = '\0';
        for (int i = 0; i < nrepos; i++) {
            size_t n = strlen(list);
            if (c.repo_on[i]) snprintf(list + n, sizeof list - n, "%s%s", n ? ", " : "", repo_names[i]);
        }
        snprintf(line, sizeof line, _("%s; mirrors %s"), list[0] ? list : _("none"),
                 c.rank ? _("ranked first") : _("as they are"));
        add_item(E_NOTE, _("Repositories"), line);
        for (int k = 0; k < 2; k++) {
            const char *rp = k ? c.apps_repo : c.update_repo, *br = k ? c.apps_branch : c.update_branch;
            const char *now_txt = k ? apps_text : source_text;
            int stale = k ? apps_not_newest : source_not_newest;
            snprintf(line, sizeof line, "%s (%s)", rp, br);
            add_item(E_NOTE, k ? _("App presets from") : _("Updates from"), line);
            add_item(E_NOTE, k ? _("App presets") : _("LOCachy source"), strcmp(rp, "off") == 0
                     ? _("this medium's own (updates are off)")
                     : _("the newest from the repository above, fetched when it installs"));
            if (now_txt[0]) {
                snprintf(line, sizeof line, _("Now: %s"), now_txt);
                add_wrapped(stale ? E_WARN : E_NOTE, line, width);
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
    int vt;
    if (ioctl(STDIN_FILENO, KDGETMODE, &vt) == 0) {
        console = STDIN_FILENO;
        if (ioctl(console, KDGKBMODE, &console_kb) < 0 || console_kb == K_OFF) console_kb = K_UNICODE;
        ioctl(console, KDSETMODE, KD_GRAPHICS);
        ioctl(console, KDSKBMODE, K_OFF);
    }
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
static int run_on_screen(char *const argv[])
{
    textsel_clear();
    devices_control(0);
    const char *what = argv[1] ? argv[1] : argv[0];
    say("installer: running %s", what);
    pid_t pid = fork();
    if (pid == 0) {
        execv(argv[0], argv);
        _exit(127);
    }
    int status = -1;
    while (pid > 0 && waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    devices_control(1); /* the independent child may have restored text input */
    int code = pid > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    say("installer: %s ended %d", what, code);
    return code;
}

static void draw(void);
static int quit_setup(void *arg);
static void help_screen(void *arg);

/* A line typed at the bottom via ui_prompt_line: 1 with Enter, 0 with Esc. */
static int prompt(const char *label, char *text, size_t size, int hidden)
{
    static const struct ui_edit_spec secret_edit = {
        .flags = UI_EDIT_PASSWORD | UI_EDIT_NO_COPY | UI_EDIT_RANGE | UI_EDIT_PASTE,
    };
    struct ui_prompt p = {
        .title = label, .edit = hidden ? &secret_edit : NULL,
        .on_help = help_screen,
    };
    for (;;) {
        int r = ui_prompt_line(&p, text, size);
        if (r == UI_FORM_QUIT) { quit_setup(NULL); continue; }
        return r == 1;
    }
}

static void screen_title(const char *title)
{
    screen_fill(0, 0, screen_cols(), screen_rows(), BG);
    screen_bar(_("installer"), NULL);
    screen_text(2, 2, title, ACCENT_TEXT, BG);
}

static const char *pick_item_label(int i, char *buf, size_t size, void *arg)
{
    (void)buf; (void)size;
    return ((const char *const *)arg)[i];
}

/* One of n items, filtered by what is typed via ui_pick_run: index, or -1 (Esc). */
static int pick(const char *title, const char *const *items, int n, int current)
{
    struct ui_pick p = {
        .bar_title = _("installer"), .title = title,
        .empty = _("Nothing has that in its name."),
        .count = n, .initial = current, .filterable = 1,
        .label = pick_item_label, .on_help = help_screen, .arg = (void *)items,
    };
    int chosen = -1;
    for (;;) {
        int r = ui_pick_run(&p, &chosen);
        if (r == UI_FORM_QUIT) { quit_setup(NULL); continue; }
        return r == 1 ? chosen : -1;
    }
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
        if (only) tell(1, _("No supported unmounted partitions on %s."), only->path);
        else tell(1, "%s", _("No partitions were found: make them in the terminal, then look again."));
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
    int r = ui_ask_yes_run(&(struct ui_yes_spec){
        .bar_title = bar_title, .title = title ? title : qline, .text = title ? text : "",
        .on_help = help_screen,
    });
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

static void arg(struct args *a, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void arg(struct args *a, const char *fmt, ...)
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

static int append_common_args(struct args *a, int encrypt_flags, int include_secrets, int include_repos)
{
    if (include_secrets) {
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
    }
    if (include_repos) {
        arg(a, "--update-repo=%s", c.update_repo);
        arg(a, "--update-branch=%s", c.update_branch);
        arg(a, "--apps-repo=%s", c.apps_repo);
        arg(a, "--apps-branch=%s", c.apps_branch);
    }
    return 0;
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
        arg(a, "--format-esp=%s", c.esp);
        arg(a, "--format-root=%s", c.root);
        if (c.swap[0]) arg(a, "--format-swap=%s", c.swap);
    } else {
        arg(a, "--root=/mnt");
        arg(a, "--esp=/mnt/efi");
    }
    if (append_common_args(a, 1, 1, 0) < 0) return -1;
    arg(a, "--user=%s", c.user);
    if (c.full_name[0]) arg(a, "--full-name=%s", c.full_name);
    arg(a, "--hostname=%s", c.hostname);
    if (!c.boot_lock && c.encrypt != ENC_TPM) arg(a, "--login-skip");
    if (tpm_setup_mode && c.secure_boot) {
        arg(a, "--secure-boot");
        if (c.secure_boot_microsoft) arg(a, "--secure-boot-microsoft");
    }
    arg(a, "--language=%s", lang_code(c.lang));
    arg(a, "--keymap=%s", c.keymap);
    if (c.screen_rotation[0]) arg(a, "--screen-rotation=%s", c.screen_rotation);
    arg(a, "--timezone=%s", c.timezone);
    if (!c.ntp) arg(a, "--no-ntp");
    if (nimes) arg(a, "--ime=%s", imes[c.ime].name);
    arg(a, "%s", c.copy_network ? "--copy-network" : "--no-copy-network");
    join_chosen(list, sizeof list, modules, c.module_on, nmodules, ",", NULL);
    arg(a, "--features=%s", list);
    join_chosen(list, sizeof list, containers, c.container_on, ncontainers, ",", NULL);
    arg(a, "--containers=%s", list);
    if (c.machine > 0) arg(a, "--machine=%s", machines[c.machine].name);
    arg(a, "--level=%s", c.level == 0 ? "auto" : levels[c.level - 1]);
    arg(a, "--cpu=%s", c.cpu);
    char repos[64] = "";
    for (int i = 0; i < nrepos; i++) {
        size_t len = strlen(repos);
        if (c.repo_on[i]) snprintf(repos + len, sizeof repos - len, "%s%s", len ? "," : "", repo_names[i]);
    }
    arg(a, "--repos=%s", repos);
    if (!c.rank) arg(a, "--no-rank-mirrors");
    append_common_args(a, 0, 0, 1);
    if (c.hibernate >= 0) arg(a, "--hibernate-after=%d", c.hibernate);
    /* The --extra-volume options (locachy-install's SPEC) and Maintenance Windows'. */
    char spec[1600], devs[1200] = "";
    for (int e = 0; e < c.nextra; e++) {
        const struct extra_disk *ex = &c.extra[e];
        const char *compute = ex->compute_storage ? ",compute_storage=1" : "";
        if (ex->action == EXTRA_ATTACH) {
            snprintf(spec, sizeof spec, "name=%s,mode=attach,dev=%s,role=%s%s", ex->name, ex->part,
                     vocab_word(&storage_roles, ex->role), compute);
        } else if (ex->action == EXTRA_FMT_EXT4 || ex->action == EXTRA_FMT_BTRFS) {
            snprintf(spec, sizeof spec, "name=%s,mode=format,dev=%s,fs=%s,role=%s,encrypt=%s%s", ex->name, ex->disk,
                     ex->action == EXTRA_FMT_BTRFS ? "btrfs" : "ext4", vocab_word(&storage_roles, ex->role), venc_name(ex->encrypt),
                     compute);
        } else {
            if (ex->action == EXTRA_ARRAY) {
                size_t n = strlen(devs);
                snprintf(devs + n, sizeof devs - n, "%s%s", n ? "+" : "", ex->disk);
            }
            continue;
        }
        arg(a, "--extra-volume=%s", spec);
    }
    if (array_member_count() >= 2) {
        snprintf(spec, sizeof spec, "name=%s,mode=array,devs=%s,raid=%s,role=%s,encrypt=%s%s", c.array_name, devs,
                 vocab_word(&storage_raids, c.array_raid), vocab_word(&storage_roles, c.array_role), venc_name(c.array_encrypt),
                 c.array_compute_storage ? ",compute_storage=1" : "");
        arg(a, "--extra-volume=%s", spec);
    }
    if (c.winmaint_disk[0]) {
        arg(a, "--winmaint-disk=%s", c.winmaint_disk);
        arg(a, "--winmaint-gib=%d", c.winmaint_gib);
    }
    if (a->overflow) {
        tell(1, "%s", _("Too many choices to pass to locachy-install; nothing was started."));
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
struct wanted_key {
    char name[64], key[72];
};
static struct wanted_key *wanted;
static int nwanted, wanted_cap, resumable, resumed_run;
static char trust_command_empty[1];
static char *trust_command = trust_command_empty;
static size_t trust_command_cap;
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
    nwanted = 0;
    trust_command[0] = '\0';
}

static void rebuild_trust_command(void)
{
    if (!nwanted) {
        trust_command[0] = '\0';
        return;
    }
    const char *cmd_path = INSTALL_CMD;
    size_t need = strlen(cmd_path) + sizeof " --trust-key";
    for (int i = 0; i < nwanted; i++) {
        int seen = 0;
        for (int j = 0; j < i; j++) seen |= !strcmp(wanted[j].key, wanted[i].key);
        if (!seen) need += 1 + strlen(wanted[i].key);
    }
    if (need > trust_command_cap) {
        size_t ncap = trust_command_cap ? trust_command_cap : 1024;
        while (ncap < need) ncap *= 2;
        char *buf = realloc(trust_command == trust_command_empty ? NULL : trust_command, ncap);
        if (!buf) return;
        trust_command = buf;
        trust_command_cap = ncap;
    }
    size_t l = (size_t)snprintf(trust_command, trust_command_cap, "%s --trust-key", cmd_path);
    for (int i = 0; i < nwanted && l < trust_command_cap; i++) {
        int seen = 0;
        for (int j = 0; j < i; j++) seen |= !strcmp(wanted[j].key, wanted[i].key);
        if (!seen) l += (size_t)snprintf(trust_command + l, trust_command_cap - l, " %s", wanted[i].key);
    }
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
        char name[64], key[72];
        size_t klen;
        int known = 0;
        if (sscanf(s + 21, "%63s %71s", name, key) == 2 &&
            ((klen = strlen(key)) == 40 || klen == 64) && strspn(key, "0123456789ABCDEFabcdef") == klen) {
            for (int i = 0; i < nwanted; i++) known |= !strcmp(wanted[i].key, key) && !strcmp(wanted[i].name, name);
            if (!known) {
                if (nwanted == wanted_cap) {
                    int ncap = wanted_cap ? wanted_cap * 2 : 32;
                    struct wanted_key *nw = realloc(wanted, (size_t)ncap * sizeof *nw);
                    if (!nw) goto check_err;
                    wanted = nw;
                    wanted_cap = ncap;
                }
                base_copy_z(wanted[nwanted].name, sizeof wanted[0].name, name);
                base_copy_z(wanted[nwanted++].key, sizeof wanted[0].key, key);
                rebuild_trust_command();
            }
        }
    } else if (!strncmp(s, "Continue with: ", 15)) resumable = 1;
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

static void refresh_providers(void)
{
    char path[512];
    aur_prov_refresh(&pending_prov, installer_providers_path(path, sizeof path));
}

static void installer_provider_command(char *out, size_t size)
{
    const char *cap = "CAPABILITY";
    for (int i = 0; i < pending_prov.count; i++) {
        if (!pending_prov.items[i].chosen[0]) { cap = pending_prov.items[i].cap; break; }
    }
    snprintf(out, size, "%s --set-provider %s PACKAGE", INSTALL_CMD, cap);
}

/* Explicit wizard states: WaitingForTrust, WaitingForProviders, ResumableFailure
 * and NonresumableFailure are separate modes rather than conflated flags. */
enum { M_START, M_STEPS, M_RUN, M_DONE, M_TRUST, M_PROVIDERS, M_RESUMABLE, M_FAILED };
/* What each mode is: one showing the run and its output, one where the run
 * stopped unfinished, one where c continues it. */
enum { MODE_OUTCOME = 1, MODE_STOPPED = 2, MODE_RESUMABLE = 4 };
static const unsigned char mode_is[] = {
    [M_RUN] = MODE_OUTCOME,
    [M_DONE] = MODE_OUTCOME,
    [M_TRUST] = MODE_OUTCOME | MODE_STOPPED | MODE_RESUMABLE,
    [M_PROVIDERS] = MODE_OUTCOME | MODE_STOPPED | MODE_RESUMABLE,
    [M_RESUMABLE] = MODE_OUTCOME | MODE_STOPPED | MODE_RESUMABLE,
    [M_FAILED] = MODE_OUTCOME | MODE_STOPPED,
};
static int mode = M_START, step, selected, log_all;
static struct ui_app app;
static struct ui_pane out_pane;
static int log_follow = 1; /* keep output pane pinned to the newest lines unless scrolled */
static int log_total_lines;
static struct ui_log install_log;
static char pane_title_buf[640];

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
        tell(1, _("Cannot write %s."), path);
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
        tell(1, "%s", _("Cannot start locachy-install."));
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
    tell(0, "%s", "");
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
    if (ok) {
        mode = M_DONE;
        say("installer: installation completed");
    } else {
        say("installer: installation failed (%d)", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        /* A backend can reject a continued run before printing "Continue with",
         * or pause for AUR providers in preflight or target: fetch the public,
         * secret-free resume status so c stays available and providers read from
         * the right root. */
        if (!resumable || pending_prov.count > 0) {
            char out[8192];
            char *const argv[] = { INSTALL_CMD, "--resume-status", NULL };
            if (capture(argv, out, sizeof out, 0) == 0) {
                struct json_object *record = json_tokener_parse(out);
                const char *phase = jobj_str(record, "phase", "");
                if (json_object_is_type(record, json_type_object) && jlen(jobj_get(record, "argv")) &&
                    (!phase[0] || !strcmp(phase, "target") || !strcmp(phase, "preflight"))) {
                    if (stopped_installation) json_object_put(stopped_installation);
                    stopped_installation = record;
                    resumable = 1;
                } else if (record) {
                    json_object_put(record);
                }
            }
        }
        char prov_path[512];
        aur_prov_finalize(&pending_prov, installer_providers_path(prov_path, sizeof prov_path));
        prov_sel = prov_prompted = 0;
        mode = pending_prov.count ? M_PROVIDERS : nwanted ? M_TRUST : resumable ? M_RESUMABLE : M_FAILED;
    }
    return ok ? 0 : 1;
}

static void power(const char *how)
{
    char *const argv[] = { SYSTEMCTL, (char *)how, NULL };
    char out[512];
    remove_secrets();
    say("installer: %s", how);
    if (capture(argv, out, sizeof out, 1) != 0) tell(1, "systemctl %s: %s", how, out);
}

/* F1 over the screen, then the screen again; Ctrl+Q or the window's close
 * there quits as anywhere else. */
static void help_screen(void *arg)
{
    (void)arg;
    struct ui_help_line rows[16];
    int n = 0;
#define ROW(k, w) (rows[n++] = (struct ui_help_line){ (k), (w) })
    if (mode == M_STEPS) ROW("Ctrl+Q", N_("Quit setup: asks first, since the choices made here are lost"));
    else if (mode == M_RUN) ROW("Ctrl+Q", N_("Setup can be left when the installation ends"));
    else ROW("Ctrl+Q", N_("Quit setup (the console comes back)"));
    if (mode == M_START || mode == M_STEPS) {
        ROW("Up, Down, Home, End", N_("Choose an item"));
        ROW("Enter, Space", N_("Choose, open or change the item"));
        ROW("Left, Right", N_("Change a choice"));
    }
    if (mode == M_STEPS) {
        ROW("Tab, Shift+Tab", N_("Between the steps and the step's page"));
        ROW("PgUp, PgDn", N_("The step before or after"));
        ROW("Esc, q", N_("From a step's page to the steps; from the steps to the start"));
        ROW("Ctrl+A, Home, End", N_("In a line you type: select all, the start, the end"));
        ROW("Ctrl+C, Ctrl+X", N_("In a line you type, after Ctrl+A: copy or cut it"));
        ROW("Ctrl+V", N_("In a line you type: paste"));
        ROW("Ctrl+W, Ctrl+U, Ctrl+K", N_("In a line you type: delete the word before the cursor, to the start, to the end"));
        ROW("y, n", N_("A question: y yes; n, Esc or Enter no"));
    }
    if (mode_is[mode] & MODE_OUTCOME) {
        ROW("t", N_("A terminal (a root shell)"));
        ROW("Ctrl+C", N_("Copy what is selected, else the command shown"));
        ROW("Ctrl+A, Ctrl+C", N_("Copy the whole output"));
        ROW("PgUp, PgDn", N_("Scroll the output"));
        ROW("Esc, q", N_("Clear the selection"));
    }
    if (mode == M_DONE || (mode_is[mode] & MODE_STOPPED)) {
        ROW("r", N_("Reboot (asks first)"));
        ROW("p", N_("Power off (asks first)"));
    }
    if (mode == M_PROVIDERS) ROW("Up, Down, Enter, s", N_("Select and save AUR dependency provider(s)"));
    if (mode_is[mode] & MODE_RESUMABLE) ROW("c", N_("Continue where the installation stopped"));
    else if (mode == M_FAILED) ROW("b", N_("Back to the summary after a failure"));
#undef ROW
    rows[n] = (struct ui_help_line){ NULL, NULL };
    if (ui_help(_("Installer keys"), rows) == ACT_QUIT) quit_setup(NULL);
    draw();
}

#ifndef LEAVE_SETUP
#define LEAVE_SETUP() exit(0)
#endif
static int quit_setup(void *arg)
{
    (void)arg;
    if (mode == M_RUN) {
        tell(1, "%s", _("The installation is running: setup can be left when it ends."));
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

static void elapsed(double seconds, char *out, size_t size)
{
    int s = (int)seconds;
    if (s >= 3600) snprintf(out, size, "%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60);
    else snprintf(out, size, "%d:%02d", s / 60, s % 60);
}

static void copy_notice(int status, const char *msg, void *arg)
{
    (void)arg;
    log_all = 0;
    if (msg[0]) tell(status != CLIPBOARD_TRUNCATED && status != CLIPBOARD_TERMINAL_ONLY, "%s", msg);
}

static void copy_text(int primary, const char *text)
{
    char msg[512];
    int failed = textsel_copy(primary, text, msg, sizeof msg) == 1;
    if (msg[0]) tell(failed, "%s", msg);
}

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
    if (e->id == E_TITLE) screen_text(area.col + 1, area.row, e->text, ACCENT_TEXT, BG);
    else if (e->id == E_NOTE || e->id == E_GAP) screen_text(area.col + 2, area.row, e->text, DIM, BG);
    else if (e->id == E_WARN) screen_text(area.col + 2, area.row, e->text, ERROR, BG);
    else {
        int on = is_sel && (focused || mode == M_START);
        uint32_t fg = e->id >= R_PROBLEM ? ERROR : FG, bg = on ? ACCENT : BG;
        screen_fill(area.col, area.row, area.cols, 1, bg);
        screen_text(area.col + 2, area.row, e->text, on ? ON_ACCENT : fg, bg);
    }
}

/* Progress/outcome top body rendered inside ui_app's body rect with textsel_put;
 * the scrollable output log below it is rendered by ui_app's split ui_pane! */
#define PAGE_TOP 2
#define IHIT_PROV_BASE (UI_APP_HIT_USER + 100)

static int progress_body_rows_needed(int cols)
{
    if (mode == M_TRUST) {
        int cmd_rows = textsel_put_command(4, 6, 0, -1, cols, trust_command ? trust_command : "", 0, 0);
        return 1 + 1 + nwanted + 1 + cmd_rows + 1 + (run_source[0] ? 1 : 0);
    }
    if (mode == M_PROVIDERS) {
        int unresolved = aur_prov_unresolved(&pending_prov);
        int tail = 1;
        if (unresolved > 0) {
            char cmd[512];
            installer_provider_command(cmd, sizeof cmd);
            tail = 1 + textsel_put_command(4, 6, 0, -1, cols, cmd, 0, 0) + 1;
        }
        return 1 + 1 + pending_prov.count + tail + (run_source[0] ? 1 : 0);
    }
    return 0;
}

static void draw_progress_body(struct ui_rect area, int focused, void *arg)
{
    (void)focused; (void)arg;
    char line[1024], t[32];
    int cols = area.cols, bottom = area.row + area.rows;
    int r = area.row + 1; /* PAGE_TOP == 2 when area.row == 1 */
    if (r >= bottom) return;
    double until = job ? base_monotonic() : ended;
    elapsed(until - started, t, sizeof t);
    if (mode == M_RUN) {
        snprintf(line, sizeof line, resumed_run ? _("Continuing the installation   %s") : _("Installing LOCachy   %s"), t);
        textsel_put(2, r, line, ACCENT_TEXT, BG);
    } else if (mode == M_DONE) {
        snprintf(line, sizeof line, _("LOCachy is installed (%s). Take the installation medium out, then reboot."), t);
        textsel_put(2, r, line, ACCENT_TEXT, BG);
    } else if (mode == M_TRUST) {
        /* Not a failure: a person's decision, which nothing makes by itself. */
        const char *cmd = trust_command ? trust_command : "";
        int cmd_rows = textsel_put_command(4, 6, 0, -1, cols, cmd, 0, 0);
        int tail = 1 + cmd_rows + 1;
        int keys_bottom = bottom - tail > r + 1 ? bottom - tail : r + 1;
        int key_slots = keys_bottom - (r + 1);
        textsel_put(2, r, _("Waiting for you: source signing keys to trust. None is trusted by itself."), WARN, BG);
        int show = nwanted;
        int hidden = 0;
        if (show > key_slots) {
            show = key_slots > 1 ? key_slots - 1 : 0;
            hidden = nwanted - show;
        }
        for (int i = 0; i < show && r + 1 < bottom; i++) {
            char pad[96];
            snprintf(line, sizeof line, "%s %s", ui_pad(pad, sizeof pad, wanted[i].name, 28), wanted[i].key);
            textsel_put(4, ++r, line, FG, BG);
        }
        if (hidden > 0 && r + 1 < bottom) {
            snprintf(line, sizeof line, _("... and %d more (all %d keys are in the command below)"), hidden, nwanted);
            textsel_put(4, ++r, line, DIM, BG);
        }
        if (r + 1 < bottom)
            textsel_put(2, ++r, _("Check each with its upstream project; then trust them in the terminal (t):"), FG, BG);
        if (cmd[0] && r + 1 < bottom)
            r = textsel_put_command(4, 6, r + 1, bottom, cols, cmd, ACCENT_TEXT, BG) - 1;
        if (r + 1 < bottom)
            textsel_put(2, ++r, _("Ctrl+C copies the command; c then continues where the installation stopped."), DIM, BG);
    } else if (mode == M_PROVIDERS) {
        int unresolved = aur_prov_unresolved(&pending_prov);
        char cmd[512] = "";
        int tail = 1;
        if (unresolved > 0) {
            installer_provider_command(cmd, sizeof cmd);
            tail = 1 + textsel_put_command(4, 6, 0, -1, cols, cmd, 0, 0) + 1;
        }
        int list_bottom = bottom - tail > r + 1 ? bottom - tail : r + 1;
        if (pending_prov.count > 0) prov_sel = base_clamp(prov_sel, 0, pending_prov.count - 1);
        else prov_sel = 0;
        textsel_put(2, r, _("Waiting for you: AUR dependency providers to choose. None is guessed by itself."), WARN, BG);
        for (int i = 0; i < pending_prov.count && r + 1 < list_bottom; i++) {
            const struct aur_prov_need *p = &pending_prov.items[i];
            int sel = i == prov_sel;
            uint32_t row_bg = sel ? ACCENT : BG;
            uint32_t row_fg = sel ? ON_ACCENT : p->chosen[0] ? DIM : FG;
            if (p->chosen[0]) {
                snprintf(line, sizeof line, _("%s -> %s (saved)"), p->spec, p->chosen);
            } else {
                char opts_str[320];
                aur_prov_names(p, opts_str, sizeof opts_str);
                if (p->previous[0]) {
                    snprintf(line, sizeof line, _("%s: recorded %s is no longer valid (%d options): %s"),
                             p->spec, p->previous, p->nopts, opts_str);
                } else {
                    snprintf(line, sizeof line, _("%s (%d options): %s"), p->spec, p->nopts, opts_str);
                }
            }
            ++r;
            if (sel) screen_fill(0, r, cols, 1, row_bg);
            textsel_put(4, r, line, row_fg, row_bg);
            ui_hit(0, r, cols, 1, IHIT_PROV_BASE + i);
        }
        if (unresolved == 0) {
            /* TRANSLATORS: c is the c key; keep it. */
            if (r + 1 < bottom)
                textsel_put(2, ++r, _("All providers chosen: c continues where the installation stopped."), ACCENT_TEXT, BG);
        } else {
            /* TRANSLATORS: s and t are key names; keep them. */
            if (r + 1 < bottom)
                textsel_put(2, ++r, _("Press Enter or s to choose from the list, or record each choice in the terminal (t):"), FG, BG);
            if (cmd[0] && r + 1 < bottom)
                r = textsel_put_command(4, 6, r + 1, bottom, cols, cmd, ACCENT_TEXT, BG) - 1;
            if (r + 1 < bottom)
                textsel_put(2, ++r, _("Ctrl+C copies the command; c then continues where the installation stopped."), DIM, BG);
        }
    } else {
        textsel_put(2, r, _("The installation failed. Nothing more is written; the output below says why."), ERROR, BG);
        if (error_line[0] && r + 1 < bottom) textsel_put(4, ++r, error_line, ERROR, BG);
        if (mode == M_RESUMABLE && r + 1 < bottom) {
            textsel_put(2, ++r, _("Deal with the cause (t: a terminal); then c continues where the installation stopped."), DIM, BG);
        }
    }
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
        if (from > 0 && !skipped) elapsed(to - from, t, sizeof t);
        snprintf(line, sizeof line, "[%s] %s", skipped ? "-" : done ? "x" : now_on ? ">" : " ", _(stage_names[s]));
        char pad[160];
        ui_pad(pad, sizeof pad, line, 44);
        if (s == G_PACKAGES && pkg_total) {
            snprintf(line, sizeof line, _("%s %8s   fetched %d, installed %d of %d"), pad, t, pkg_fetched, pkg_done, pkg_total);
        } else {
            snprintf(line, sizeof line, "%s %8s", pad, t);
        }
        uint32_t col = skipped ? DIM : now_on ? ACCENT_TEXT : stage == s && (mode_is[mode] & MODE_STOPPED) ? ERROR : FG;
        textsel_put(4, r, line, col, BG);
    }
}

enum {
    IBTN_CHOOSE = 1, IBTN_HELP, IBTN_QUIT, IBTN_STEPS, IBTN_PREV, IBTN_NEXT, IBTN_START,
    IBTN_TERM, IBTN_COPY, IBTN_REBOOT, IBTN_POWEROFF, IBTN_BACK_SUM, IBTN_CONTINUE, IBTN_PROVIDERS,
};
struct ibtn_spec { int id; const char *label; };
static struct ui_app_button footer_btns[10];

static void draw(void)
{
    static const struct ibtn_spec
        b_start[] = { { IBTN_CHOOSE, N_("Enter: choose") }, { IBTN_HELP, N_("F1: help") }, { IBTN_QUIT, N_("Ctrl+Q: quit") }, { 0, NULL } },
        b_steps[] = { { IBTN_STEPS, N_("Tab: steps") }, { IBTN_PREV, N_("PgUp: back") }, { IBTN_NEXT, N_("PgDn: next") },
                      { IBTN_START, N_("Esc: start") }, { IBTN_HELP, N_("F1: help") }, { IBTN_QUIT, N_("Ctrl+Q: quit") }, { 0, NULL } },
        b_run[] = { { IBTN_TERM, N_("t: terminal") }, { IBTN_COPY, N_("Ctrl+C: copy") }, { IBTN_HELP, N_("F1: help") }, { 0, NULL } },
        b_done[] = { { IBTN_REBOOT, N_("r: reboot") }, { IBTN_POWEROFF, N_("p: power off") }, { IBTN_TERM, N_("t: terminal") },
                     { IBTN_COPY, N_("Ctrl+C: copy") }, { IBTN_HELP, N_("F1: help") }, { IBTN_QUIT, N_("Ctrl+Q: quit") }, { 0, NULL } },
        b_prov[] = { { IBTN_PROVIDERS, N_("s: choose provider") }, { IBTN_CONTINUE, N_("c: continue") },
                     { IBTN_TERM, N_("t: terminal") }, { IBTN_COPY, N_("Ctrl+C: copy") },
                     { IBTN_REBOOT, N_("r: reboot") }, { IBTN_POWEROFF, N_("p: power off") },
                     { IBTN_HELP, N_("F1: help") }, { IBTN_QUIT, N_("Ctrl+Q: quit") }, { 0, NULL } },
        b_stop[] = { { IBTN_TERM, N_("t: terminal") }, { IBTN_CONTINUE, N_("c: continue") }, { IBTN_COPY, N_("Ctrl+C: copy") },
                     { IBTN_REBOOT, N_("r: reboot") }, { IBTN_POWEROFF, N_("p: power off") }, { IBTN_HELP, N_("F1: help") },
                     { IBTN_QUIT, N_("Ctrl+Q: quit") }, { 0, NULL } },
        b_fail[] = { { IBTN_TERM, N_("t: terminal") }, { IBTN_BACK_SUM, N_("b: back to the summary") }, { IBTN_COPY, N_("Ctrl+C: copy") },
                     { IBTN_REBOOT, N_("r: reboot") }, { IBTN_POWEROFF, N_("p: power off") }, { IBTN_HELP, N_("F1: help") },
                     { IBTN_QUIT, N_("Ctrl+Q: quit") }, { 0, NULL } };
    const struct ibtn_spec *src =
        mode == M_START ? b_start : mode == M_STEPS ? b_steps : mode == M_RUN ? b_run :
        mode == M_DONE ? b_done : mode == M_PROVIDERS ? b_prov :
        (mode_is[mode] & MODE_RESUMABLE) ? b_stop : b_fail;
    int cols = screen_cols(), rows = screen_rows(), nb = 0;
    for (; src[nb].label; nb++) footer_btns[nb] = (struct ui_app_button){ src[nb].id, _(src[nb].label), 0 };
    app.bar_title = _("installer");
    app.notice = notice;
    app.notice_role = notice_error ? THEME_ERROR : THEME_ACCENT_TEXT;
    app.timeout_ms = job ? 500 : 1000;
    app.single_click_activate = app.wheel_moves_sel = 1;
    app.on_help = help_screen;
    app.on_quit = quit_setup;
    app.buttons = footer_btns;
    app.nbuttons = nb;

    if (mode == M_START || mode == M_STEPS) {
        int sw = 0;
        if (mode == M_STEPS) {
            for (int s = 0; s < NSTEPS; s++) { int w = ui_cells(_(step_names[s])); if (w > sw) sw = w; }
            sw += 4;
        }
        app.sidebar_width = sw;
        app.sidebar_count = mode == M_STEPS ? NSTEPS : 0;
        app.sidebar_sel = step;
        app.sidebar_label = sidebar_step_label;
        app.draw_body = NULL;
        app.draw_row = draw_entry_row;
        app.list_is_title = entry_is_title;
        app.pane = NULL;
        app.pane_visible = 0;
        build_step(mode == M_START ? -1 : step, cols - (sw ? sw + 2 : 0) - 4);
        app.list_count = nentries;
        app.list_sel = -1;
        for (int k = 0; k < nentries; k++) {
            if (!entry_is_title(k, NULL) && entries[k].id == selected) { app.list_sel = k; break; }
        }
        if (app.list_sel < 0) {
            for (int k = 0; k < nentries; k++) {
                if (!entry_is_title(k, NULL)) { selected = entries[k].id; app.list_sel = k; break; }
            }
        }
    } else {
        app.sidebar_width = app.sidebar_count = app.list_count = 0;
        app.draw_body = draw_progress_body;
        app.draw_row = NULL;
        app.focus = UI_FOCUS_LIST;
        char logp[512], where[64] = "";
        snprintf(logp, sizeof logp, "%s/%s", RUN_DIR, INSTALL_LOG);
        int fd = open(logp, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd >= 0) {
            if (ui_log_tail_fd(&install_log, fd) < 0 && errno != EAGAIN) ui_log_reset(&install_log);
            close(fd);
        } else ui_log_reset(&install_log);
        out_pane.nlines = log_total_lines = (int)(install_log.count + !!install_log.used);
        out_pane.line = out_pane_line;
        out_pane.put = textsel_put;
        out_pane.bg = PANE;
        out_pane.fg = FG;
        out_pane.flags = 0;
        app.pane = &out_pane;
        app.pane_visible = 1;
        app.pane_pct = 55;
        app.pane_min_rows = 5;
        int need_body = progress_body_rows_needed(cols);
        if (need_body > 0) {
            int avail = rows - 2 - (notice[0] ? 1 : 0);
            int want_pane = avail - need_body - 1;
            if (want_pane < app.pane_min_rows) want_pane = app.pane_min_rows;
            if (avail > 0) {
                int pct = want_pane * 100 / avail;
                if (pct < 1) pct = 1;
                if (pct < app.pane_pct) app.pane_pct = pct;
            }
        }
        ui_app_layout_calc(&app, cols, rows);
        int vis = app.layout.pane.rows;
        if (log_follow && vis > 0) out_pane.top = log_total_lines > vis ? log_total_lines - vis : 0;
        if (log_total_lines > 0 && vis > 0) {
            int first = out_pane.top + 1;
            int last = out_pane.top + vis;
            if (last > log_total_lines) last = log_total_lines;
            snprintf(where, sizeof where, _("lines %d-%d of %d"), first, last, log_total_lines);
        }
        /* TRANSLATORS: PgUp/PgDn and Ctrl+A, Ctrl+C are key names; keep them. */
        snprintf(pane_title_buf, sizeof pane_title_buf,
                 _("Output: %s   %s   Ctrl+A, Ctrl+C: copy all   PgUp/PgDn: scroll"), logp, where);
        app.pane_title = pane_title_buf;
    }
    if (mode_is[mode] & MODE_OUTCOME) textsel_frame();
    ui_app_draw(&app);
    if (mode_is[mode] & MODE_OUTCOME) {
        textsel_draw(ON_ACCENT, ACCENT);
        screen_flush();
    }
}

static void set_ui_language(void)
{
    setenv("LOCACHY_LANG", lang_code(ui_lang), 1);
    base_language_reload();
}

static void go_step(int s)
{
    step = s < 0 ? 0 : s >= NSTEPS ? NSTEPS - 1 : s;
    app.sidebar_sel = step;
    app.focus = UI_FOCUS_LIST;
    app.list_top = 0;
    selected = 0;
}

/* The description again: the disks or the networks may have changed (in
 * the terminal, in nmtui). What was chosen and is gone is chosen no more. */
static void reread(void)
{
    screen_title(_("Looking at this computer: its disks, its TPM, its CPU..."));
    screen_flush();
    int first = !described;
    if (load_description() < 0) {
        tell(1, "%s", _("locachy-install --describe-json failed; the terminal shows why."));
        return;
    }
    if (first) {
        ui_lang = initial_lang[0] ? lang_index(initial_lang) : 0;
        set_ui_language();
        set_defaults();
    }
    if (disk_index(c.disk) < 0) c.disk[0] = '\0';
    if (!find_part(c.esp)) c.esp[0] = '\0';
    if (!find_part(c.root)) c.root[0] = '\0';
    if (!find_part(c.swap)) c.swap[0] = '\0';
    for (int i = 0; i < c.nextra; ) {
        int di = disk_index(c.extra[i].disk);
        if (di < 0 || !is_secondary_disk(di) || (c.extra[i].action == EXTRA_ATTACH && !find_part(c.extra[i].part)))
            extra_clear_disk(c.extra[i].disk);
        else i++;
    }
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
            tell(1, "%s: %s", _(step_names[s]), why);
            go_step(s);
            return;
        }
    }
    int rc = install_args(&a, 1);
    if (rc < 0) {
        remove_secrets();
        if (rc == -1) tell(1, _("Cannot write %s."), RUN_DIR);
        return;
    }
    screen_fill(0, screen_rows() - 1, screen_cols(), 1, BG);
    screen_text(1, screen_rows() - 1, _("Checking the choices with locachy-install --check..."), ACCENT_TEXT, BG);
    screen_flush();
    if (capture(a.v, out, sizeof out, 1) != 0) {
        remove_secrets();
        char *end = out + strlen(out);
        while (end > out && (end[-1] == '\n' || end[-1] == ' ')) *--end = '\0';
        char *line = strrchr(out, '\n');
        tell(1, _("locachy-install does not take it: %s"), line ? line + 1 : out[0] ? out : "?");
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
    size_t used = 0;
    for (int i = 0; i < nentries && used + 2 < sizeof body; i++) {
        used += (size_t)snprintf(body + used, sizeof body - used, "%s%s", i ? "\n" : "", entries[i].text);
    }
    if (!ask_explicit(_("installer"), title, body, _("Erase and install?"))) {
        remove_secrets();
        tell(0, "%s", _("Nothing was written."));
        return;
    }
    rc = install_args(&a, 0);
    if (rc < 0) {
        remove_secrets();
        if (rc == -1) tell(1, _("Cannot write %s."), RUN_DIR);
        return;
    }
    start_install(a.v, 0);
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
            tell(1, "%s", _("A nonempty password and disk passphrase are needed to continue."));
            return;
        }
    }
    a.n = a.overflow = 0;
    a.used = 0;
    arg(&a, "%s", INSTALL_CMD);
    arg(&a, "%s", "--resume");
    arg(&a, "%s", "--yes");
    if (append_common_args(&a, 0, 1, 1) < 0) { tell(1, _("Cannot write %s."), RUN_DIR); return; }
    say("installer: continuing");
    start_install(a.v, 1);
}

static int volume_name_taken(const char *name, const char *ignore_disk)
{
    for (int i = 0; i < c.nextra; i++) {
        if (c.extra[i].action != EXTRA_ARRAY && (!ignore_disk || strcmp(c.extra[i].disk, ignore_disk) != 0) &&
            strcmp(c.extra[i].name, name) == 0) return 1;
    }
    return ignore_disk && array_member_count() >= 2 && strcmp(c.array_name, name) == 0;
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

static int extra_disk_fmt_part(int idx, char *buf, size_t size, void *arg)
{
    (void)idx;
    const struct extra_disk_form *f = arg;
    char pad[128];
    ui_pad(pad, sizeof pad, _("Partition to attach (existing data is kept)"), 32);
    snprintf(buf, size, "%s %s", pad, f->part[0] ? f->part : _("Enter: choose"));
    return 0;
}

static int extra_disk_form_rebuild(struct ui_field *out, int max, void *arg)
{
    struct extra_disk_form *f = arg;
    int n = 0;
    if (n < max) out[n++] = (struct ui_field){
        .id = EDF_ACTION, .label = _("Disk mode:"), .kind = UI_FIELD_CHOICE,
        .ival = &f->action, .choices = f->actions, .nchoices = 5,
    };
    if (f->action == EXTRA_ATTACH && n < max) out[n++] = (struct ui_field){
        .id = EDF_PART, .label = _("Partition to attach (existing data is kept)"),
        .kind = UI_FIELD_ACTION, .format = extra_disk_fmt_part,
    };
    if (f->action >= EXTRA_ATTACH && f->action <= EXTRA_FMT_BTRFS) {
        if (n < max) out[n++] = (struct ui_field){
            .id = EDF_NAME, .label = _("Volume name:"), .kind = UI_FIELD_TEXT,
            .text = f->name, .text_size = sizeof f->name,
        };
        if (n < max) out[n++] = (struct ui_field){
            .id = EDF_ROLE, .label = _("Volume role"), .kind = UI_FIELD_CHOICE,
            .ival = &f->role, .choices = f->ritems, .nchoices = storage_roles.n,
        };
        if ((f->action == EXTRA_FMT_EXT4 || f->action == EXTRA_FMT_BTRFS) && n < max) out[n++] = (struct ui_field){
            .id = EDF_ENCRYPT, .label = _("Volume encryption"), .kind = UI_FIELD_CHOICE,
            .ival = &f->encrypt, .choices = f->eitems, .nchoices = 3,
        };
        if (strcmp(vocab_word(&storage_roles, f->role), "data") != 0 && n < max) out[n++] = (struct ui_field){
            .id = EDF_COMPUTE, .label = _("Use as default Compute storage?"), .kind = UI_FIELD_TOGGLE,
            .ival = &f->compute_storage, .on_label = _("yes"), .off_label = _("no"),
        };
    }
    if (n < max) out[n++] = (struct ui_field){
        .id = EDF_SAVE, .label = _("Save"), .kind = UI_FIELD_SUBMIT,
    };
    return n;
}

static int extra_disk_form_action(int id, int key, int mods, int dir, void *arg)
{
    (void)mods;
    struct extra_disk_form *f = arg;
    int pressed = key == '\n' || key == ' ' || key == K_POINTER;
    if (id == EDF_PART && pressed) {
        f->notice[0] = '\0';
        if (!pick_part(_("Partition to attach (existing data is kept)"), f->part, sizeof f->part, 0, f->d) &&
            notice[0]) base_copy_z(f->notice, sizeof f->notice, notice);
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
    if (volume_name_taken(f->name, f->d->path)) {
        snprintf(f->notice, sizeof f->notice, _("Volume name %s is already used."), f->name);
        return 0;
    }
    return 1;
}

static void configure_extra_disk(int di)
{
    if (di < 0 || di >= ndisks || !is_secondary_disk(di)) return;
    const struct disk *d = &disks[di];
    int existing = FIND(c.extra, c.nextra, d->path);
    struct extra_disk cur = existing >= 0 ? c.extra[existing] : (struct extra_disk){0};

    struct extra_disk_form f = {
        .d = d,
        .action = cur.action,
        .role = cur.role,
        .encrypt = existing >= 0 && (cur.action == EXTRA_FMT_EXT4 || cur.action == EXTRA_FMT_BTRFS) ?
                   cur.encrypt : VENC_AUTO,
        .compute_storage = cur.compute_storage,
        .actions = {
            _("Leave untouched"),
            _("Attach existing partition (keep data)"),
            _("Format whole disk (ext4)"),
            _("Format whole disk (btrfs)"),
            _("Add to Btrfs array"),
        },
        .eitems = {
            _("Follow system disk (auto)"),
            _("LUKS2"),
            _("None"),
        },
    };
    base_copy_z(f.part, sizeof f.part, cur.part);
    if (existing >= 0 && cur.action != EXTRA_ARRAY && cur.name[0]) {
        base_copy_z(f.name, sizeof f.name, cur.name);
    } else {
        base_copy_z(f.name, sizeof f.name, "data");
        if (volume_name_taken(f.name, d->path)) {
            for (int n = 2; n <= 32; n++) {
                snprintf(f.name, sizeof f.name, "data%d", n);
                if (!volume_name_taken(f.name, d->path)) break;
            }
        }
    }
    for (int i = 0; i < storage_roles.n; i++) {
        const char *rn = storage_roles.word[i];
        if (strcmp(rn, "shared") == 0) snprintf(f.rtexts[i], sizeof f.rtexts[0], "%s", _("shared (System Drives + Compute)"));
        else if (strcmp(rn, "data") == 0) snprintf(f.rtexts[i], sizeof f.rtexts[0], "%s", _("data (System Drives only)"));
        else if (strcmp(rn, "compute") == 0) snprintf(f.rtexts[i], sizeof f.rtexts[0], "%s", _("compute (Compute only)"));
        else base_copy_z(f.rtexts[i], sizeof f.rtexts[0], rn);
        f.ritems[i] = f.rtexts[i];
    }

    char title[256], info_disk[512];
    snprintf(title, sizeof title, _("Additional disk %s"), d->path);
    disk_text(d, info_disk, sizeof info_disk);
    struct ui_form form = {
        .bar_title = _("installer"),
        .info = { title, info_disk, NULL },
        .label_width = 32,
        .show_back = 1,
        .notice = f.notice,
        .notice_size = sizeof f.notice,
        .rebuild = extra_disk_form_rebuild,
        .on_action = extra_disk_form_action,
        .validate = extra_disk_form_validate,
        .on_help = help_screen,
        .tab_nav = 1,
        .arg = &f,
    };
    int res;
    for (;;) {
        res = ui_form_run(&form);
        if (res == UI_FORM_QUIT) { quit_setup(NULL); continue; }
        break;
    }
    if (res != 1) return;

    if (f.action == EXTRA_NONE) {
        extra_clear_disk(d->path);
        tell(0, _("%s left untouched."), d->path);
        return;
    }
    if (f.action == EXTRA_ARRAY) {
        if (existing < 0) {
            if (c.nextra >= MAX_DISKS) return;
            existing = c.nextra++;
        }
        memset(&c.extra[existing], 0, sizeof c.extra[existing]);
        base_copy_z(c.extra[existing].disk, sizeof c.extra[existing].disk, d->path);
        c.extra[existing].action = EXTRA_ARRAY;
        if (!c.array_name[0]) base_copy_z(c.array_name, sizeof c.array_name, "pool");
        tell(0, _("%s added to Btrfs array %s."), d->path, c.array_name);
        return;
    }

    int echoice = (f.action == EXTRA_FMT_EXT4 || f.action == EXTRA_FMT_BTRFS) ? f.encrypt : VENC_NONE;
    int cs = strcmp(vocab_word(&storage_roles, f.role), "data") != 0 ? f.compute_storage : 0;
    if (existing < 0) {
        if (c.nextra >= MAX_DISKS) return;
        existing = c.nextra++;
    }
    memset(&c.extra[existing], 0, sizeof c.extra[existing]);
    base_copy_z(c.extra[existing].disk, sizeof c.extra[existing].disk, d->path);
    base_copy_z(c.extra[existing].part, sizeof c.extra[existing].part, f.action == EXTRA_ATTACH ? f.part : "");
    base_copy_z(c.extra[existing].name, sizeof c.extra[existing].name, f.name);
    c.extra[existing].action = f.action;
    c.extra[existing].role = f.role;
    c.extra[existing].encrypt = echoice;
    c.extra[existing].compute_storage = cs;
    if (cs) clear_other_compute_storage(existing, 0);
    tell(0, "%s", "");
}

static int winmaint_effective_max_gib(void)
{
    int limit = winmaint_max_gib;
    int wi = disk_index(c.winmaint_disk);
    if (wi < 0) return limit;
    int has_avail = 0;
    long long avail = 0;
    int on_primary = c.disk_mode == WHOLE && c.disk[0] && strcmp(c.winmaint_disk, c.disk) == 0;
    if (on_primary) {
        long long base = (3LL << 20) + esp_bytes + (long long)c.swap_gib * (1LL << 30) + min_root_bytes;
        avail = disks[wi].size - base - (256LL << 20);
        has_avail = 1;
    } else if (disk_has_extra_format(c.winmaint_disk)) {
        avail = disks[wi].size - (1LL << 30) - (256LL << 20) - (4LL << 20);
        has_avail = 1;
    } else if (disks[wi].free_tail >= 0) {
        avail = disks[wi].free_tail - (256LL << 20);
        has_avail = 1;
    }
    if (has_avail) {
        long long avail_gib = avail > 0 ? avail / (1LL << 30) : 0;
        if (avail_gib < limit) limit = (int)avail_gib;
    }
    return limit;
}

static void act(int id, int key)
{
    int dir = key == K_LEFT ? -1 : 1;
    char text[256];
    if (id > 0 && id < R_INSTALL && wizard_fields[id].id) {
        const struct ui_field_spec *spec = &wizard_fields[id];
        char *value = (char *)&c + spec->offset;
        if (spec->kind == UI_FIELD_TOGGLE) {
            int *on = (int *)value;
            if (id != R_LOCK || c.encrypt != ENC_TPM) *on = !*on;
        } else if (id == R_PASS || id == R_PASSWORD) {
            char one[256] = "", two[256] = "";
            int ok = prompt(_(spec->prompt), one, sizeof one, 1) && one[0] &&
                     prompt(_("The same again:"), two, sizeof two, 1);
            if (ok && strcmp(one, two) != 0) tell(1, "%s", _("The two were not the same; nothing changed."));
            else if (ok) { base_copy_z(value, spec->size, one); tell(0, "%s", ""); }
            explicit_bzero(one, sizeof one);
            explicit_bzero(two, sizeof two);
        } else {
            prompt(_(spec->prompt), value, spec->size, 0);
        }
        return;
    }
    switch (id) {
    case R_START_LANG:
        if (nlanguages > 0) ui_lang = (ui_lang + nlanguages + dir) % nlanguages;
        set_ui_language();
        if (!c.lang_touched) { c.lang = ui_lang; follow_language(); }
        break;
    case R_START_KEYMAP: {
        /* The layout chosen: installer, disk passphrase prompt and rescue terminal type with it. */
        static const char *items[MAX_LIST];
        int current = 0;
        char next[512], out[512];
        if (!described) reread();
        for (int i = 0; i < nkeymaps; i++) {
            items[i] = keymaps[i];
            if (strcmp(keymaps[i], c.keymap) == 0) current = i;
        }
        int got = pick(_("Keyboard layout: this installer, the disk passphrase at boot and the system type with it"),
                       items, nkeymaps, current);
        if (got < 0 || strcmp(keymaps[got], c.keymap) == 0) break;
        snprintf(next, sizeof next, "%s.next", KEYMAP_TABLE);
        char *const argv[] = { KEYTABLE, keymaps[got], next, NULL };
        if (capture(argv, out, sizeof out, 1) != 0 || keys_layout_load(next) < 0) {
            tell(1, _("No key table for %s: %s"), keymaps[got], out);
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
            tell(0, "%s", _("The passphrase and the password were typed with the other layout: set them again."));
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
            tell(1, "%s", _("Cannot save screen rotation."));
            break;
        }
        if (next >= 0) snprintf(c.screen_rotation, sizeof c.screen_rotation, "%s=%s", disp.name, monitor_transform_name(next));
        else c.screen_rotation[0] = '\0';
        screen_rescale();
        say("installer: screen rotation %s %s", disp.name, next >= 0 ? monitor_transform_name(next) : "auto");
        tell(0, "%s", "");
        break;
    }
    case R_START_INSTALL:
        if (!described) reread();
        if (described) { mode = M_STEPS; go_step(S_NETWORK); }
        break;
    case R_START_RESCUE: run_on_screen((char *const[]){ RESCUE_CMD, NULL }); break;
    case R_START_TERM:
    case R_TERMINAL: run_on_screen((char *const[]){ TERM_CMD, NULL }); reread(); break;
    case R_START_REBOOT: if (ask_explicit(NULL, NULL, NULL, _("Reboot now?"))) power("reboot"); break;
    case R_START_OFF: if (ask_explicit(NULL, NULL, NULL, _("Power off now?"))) power("poweroff"); break;
    case R_NEXT: go_step(step + 1); break;
    case R_NET_SETUP: run_on_screen((char *const[]){ TERM_CMD, NMTUI, NULL }); reread(); break;
    case R_DISK_MODE: c.disk_mode = (c.disk_mode + 3 + dir) % 3; break;
    case R_SWAP:
        if (key == K_LEFT || key == K_RIGHT) c.swap_gib += dir;
        else {
            snprintf(text, sizeof text, "%d", c.swap_gib);
            if (prompt(_("Swap in GiB (0: none):"), text, sizeof text, 0)) c.swap_gib = atoi(text);
        }
        c.swap_gib = c.swap_gib < 0 ? 0 : c.swap_gib > 1024 ? 1024 : c.swap_gib;
        break;
    case R_ESP:
    case R_ROOT:
    case R_SWAP_PART:
        if (id == R_ESP) pick_part(_("The EFI system partition (formatted FAT32)"), c.esp, sizeof c.esp, 0, NULL);
        else if (id == R_ROOT) pick_part(_("The root partition (formatted ext4)"), c.root, sizeof c.root, 0, NULL);
        else pick_part(_("The swap partition (formatted)"), c.swap, sizeof c.swap, 1, NULL);
        for (int i = 0; i < c.nextra; ) {
            if (!is_secondary_disk(disk_index(c.extra[i].disk))) extra_clear_disk(c.extra[i].disk);
            else i++;
        }
        break;
    case R_ARR_NAME:
        base_copy_z(text, sizeof text, c.array_name);
        if (prompt(_("Btrfs array name:"), text, sizeof text, 0)) {
            if (!valid_ident(text, IDENT_VOLUME)) tell(1, "%s", _("Volume name: lowercase letters, digits, ., _ or - (start with letter or digit)."));
            else if (volume_name_taken(text, NULL)) tell(1, _("Volume name %s is already used."), text);
            else { base_copy_z(c.array_name, sizeof c.array_name, text); tell(0, "%s", ""); }
        }
        break;
    case R_ARR_RAID: if (storage_raids.n) c.array_raid = (c.array_raid + storage_raids.n + dir) % storage_raids.n; break;
    case R_ARR_ROLE:
        if (storage_roles.n) c.array_role = (c.array_role + storage_roles.n + dir) % storage_roles.n;
        if (strcmp(vocab_word(&storage_roles, c.array_role), "data") == 0) c.array_compute_storage = 0;
        break;
    case R_ARR_ENC: c.array_encrypt = (c.array_encrypt + 3 + dir) % 3; break;
    case R_ARR_COMPUTE:
        if (strcmp(vocab_word(&storage_roles, c.array_role), "data") != 0) {
            c.array_compute_storage = !c.array_compute_storage;
            if (c.array_compute_storage) clear_other_compute_storage(-1, 1);
        }
        break;
    case R_WINMAINT_DISK: {
        const char *opts[MAX_DISKS + 2];
        int n = 0, cur = 0;
        opts[n++] = "";
        if (c.disk_mode == WHOLE && c.disk[0]) opts[n++] = c.disk;
        for (int i = 0; i < ndisks; i++) if (is_secondary_disk(i)) opts[n++] = disks[i].path;
        for (int i = 0; i < n; i++) if (strcmp(opts[i], c.winmaint_disk) == 0) { cur = i; break; }
        base_copy_z(c.winmaint_disk, sizeof c.winmaint_disk, opts[(cur + n + dir) % n]);
        if (c.winmaint_disk[0]) {
            int hi = winmaint_effective_max_gib();
            if (c.winmaint_gib < winmaint_min_gib)
                c.winmaint_gib = (hi >= winmaint_default_gib || hi < winmaint_min_gib) ? winmaint_default_gib : winmaint_min_gib;
            if (hi >= winmaint_min_gib && c.winmaint_gib > hi) c.winmaint_gib = hi;
        }
        break;
    }
    case R_WINMAINT_GIB: {
        static const int presets[] = { 40, 48, 64, 96, 128, 256, 512, 1024, 2048, 4096 };
        int lo = winmaint_min_gib, hi = winmaint_effective_max_gib();
        int clamp_hi = hi >= lo ? hi : winmaint_max_gib;
        if (key != K_LEFT && key != K_RIGHT) {
            snprintf(text, sizeof text, "%d", c.winmaint_gib);
            if (prompt(_("Windows C: size in GiB:"), text, sizeof text, 0)) {
                int val = atoi(text);
                c.winmaint_gib = val < lo ? lo : val > clamp_hi ? clamp_hi : val;
            }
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
    case R_ENC: { int n = tpm_usable ? 3 : 2; c.encrypt = (c.encrypt + n + dir) % n; break; }
    case R_LANG:
        if (nlanguages > 0) c.lang = (c.lang + nlanguages + dir) % nlanguages;
        c.lang_touched = 1;
        follow_language();
        break;
    case R_TZ: {
        static const char *items[MAX_LIST];
        int current = 0;
        for (int i = 0; i < nzones; i++) {
            items[i] = zone_label(zones[i]);
            if (strcmp(zones[i], c.timezone) == 0) current = i;
        }
        int got = pick(_("Time zone"), items, nzones, current);
        if (got >= 0) base_copy_z(c.timezone, sizeof c.timezone, zones[got]);
        break;
    }
    case R_IME: if (nimes) c.ime = (c.ime + nimes + dir) % nimes; c.ime_touched = 1; break;
    case R_MACHINE: if (nmachines) c.machine = (c.machine + nmachines + dir) % nmachines; break;
    case R_LEVEL: c.level = (c.level + nlevels + 1 + dir) % (nlevels + 1); break;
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
        if (id >= R_PROBLEM && id < R_PROBLEM + NSTEPS) go_step(id - R_PROBLEM);
        else if (id >= R_REPO && id < R_REPO + nrepos) c.repo_on[id - R_REPO] ^= 1;
        else if (id >= R_CONTAINER && id < R_CONTAINER + ncontainers) {
            c.container_on[id - R_CONTAINER] ^= 1;
            c.containers_touched = 1;
        } else if (id >= R_MODULE && id < R_MODULE + nmodules) {
            c.module_on[id - R_MODULE] ^= 1;
            c.modules_touched = 1;
            follow_modules();
        } else if (id >= R_EXTRA_DISK && id < R_EXTRA_DISK + ndisks) configure_extra_disk(id - R_EXTRA_DISK);
        else if (id >= R_DISK && id < R_DISK + ndisks) {
            base_copy_z(c.disk, sizeof c.disk, disks[id - R_DISK].path);
            extra_clear_disk(c.disk);
        }
    }
}

static int save_provider_cb(const char *cap, const char *pkg, char *err, size_t err_size, void *arg)
{
    (void)arg;
    char out[512];
    char *const argv[] = { INSTALL_CMD, "--set-provider", (char *)cap, (char *)pkg, NULL };
    if (capture(argv, out, sizeof out, 1) != 0) {
        out[strcspn(out, "\r\n")] = '\0';
        base_copy_z(err, err_size, out);
        return -1;
    }
    return 0;
}

static void refresh_providers_cb(void *arg)
{
    (void)arg;
    refresh_providers();
}

static void choose_providers(int focus_idx)
{
    struct ui_aur_prov_pick spec = {
        .bar_title = _("installer"),
        .list = &pending_prov,
        .focus_idx = focus_idx,
        .save = save_provider_cb,
        .refresh = refresh_providers_cb,
        .on_help = help_screen,
        .notice = notice,
        .notice_size = sizeof notice,
        .notice_error = &notice_error,
    };
    int r;
    for (;;) {
        r = ui_pick_aur_providers(&spec);
        if (r == UI_FORM_QUIT) { quit_setup(NULL); continue; }
        break;
    }
    refresh_providers();
    if (r == 1 && aur_prov_unresolved(&pending_prov) == 0) {
        /* TRANSLATORS: c is the c key; keep it. */
        tell(0, "%s", _("AUR providers saved; c continues."));
    } else if (r == 0) {
        tell(0, "%s", _("Provider choice cancelled."));
    }
}

static void handle_outcome_key(int key, int mods)
{
    int act_id = key_list_action(key, mods);
    int is_copy = act_id == ACT_COPY || key == K_ACT_COPY;
    int select_all = log_all && is_copy;
    if (!is_copy) log_all = 0;
    if (act_id == ACT_SELECT_ALL || key == K_ACT_SELECT_ALL) {
        textsel_clear();
        log_all = 1;
        tell(0, "%s", _("The whole output is selected: Ctrl+C copies it."));
        return;
    }
    if (is_copy) {
        if (select_all) {
            char path[512];
            snprintf(path, sizeof path, "%s/%s", RUN_DIR, INSTALL_LOG);
            int fd = open(path, O_RDONLY | O_CLOEXEC);
            off_t end = fd < 0 ? 0 : lseek(fd, 0, SEEK_END);
            if (fd < 0 || end <= 0) {
                if (fd >= 0) close(fd);
                tell(1, "%s", _("There is no output to copy yet."));
                return;
            }
            off_t start = end > COPY_OUTPUT_MAX ? end - COPY_OUTPUT_MAX : 0;
            size_t size = (size_t)(end - start);
            char *text = malloc(size + 1);
            ssize_t got = text ? pread(fd, text, size, start) : -1;
            close(fd);
            if (got <= 0) {
                free(text);
                tell(1, "%s", _("There is no output to copy yet."));
                return;
            }
            text[got] = '\0';
            char *from = text;
            if (start > 0) {
                char *nl = memchr(text, '\n', (size_t)got);
                from = nl ? nl + 1 : text;
            }
            copy_text(0, from);
            free(text);
        } else {
            char *text = textsel_get();
            if (text && text[0]) copy_text(0, text);
            else if (mode == M_PROVIDERS && aur_prov_unresolved(&pending_prov) > 0) {
                char cmd[512];
                installer_provider_command(cmd, sizeof cmd);
                copy_text(0, cmd);
            } else if (nwanted && trust_command && trust_command[0]) copy_text(0, trust_command);
            else if (error_line[0]) copy_text(0, error_line);
            else tell(0, "%s", _("Nothing selected: drag over text, or double-click a word, or triple-click a line."));
            free(text);
        }
        return;
    }
    if (key >= ' ' && key < 0x7F && (mods & (KEYS_ALT | KEYS_META))) return;
    if (mode == M_PROVIDERS && pending_prov.count > 0) {
        if (key == K_UP) {
            if (prov_sel > 0) prov_sel--;
            return;
        }
        if (key == K_DOWN) {
            if (prov_sel + 1 < pending_prov.count) prov_sel++;
            return;
        }
        if (key == '\n' || key == ' ') {
            textsel_clear();
            choose_providers(prov_sel);
            return;
        }
    }
    if (key == 't') {
        run_on_screen((char *const[]){ TERM_CMD, NULL });
        if (mode == M_PROVIDERS) refresh_providers();
    } else if (key == K_PGUP || key == K_PGDN) {
        int delta = key == K_PGUP ? -10 : 10;
        int max_top = log_total_lines > out_pane.area.rows ? log_total_lines - out_pane.area.rows : 0;
        out_pane.top += delta;
        if (out_pane.top < 0) out_pane.top = 0;
        if (out_pane.top > max_top) out_pane.top = max_top;
        log_follow = out_pane.top >= max_top;
    } else if (mode == M_PROVIDERS && key == 's') {
        textsel_clear();
        choose_providers(-1);
    } else if (mode != M_RUN && key == 'r' && ask_explicit(NULL, NULL, NULL, _("Reboot now?"))) {
        power("reboot");
    } else if (mode != M_RUN && key == 'p' && ask_explicit(NULL, NULL, NULL, _("Power off now?"))) {
        power("poweroff");
    } else if (mode == M_FAILED && key == 'b') {
        mode = M_STEPS;
        go_step(S_SUMMARY);
        reread();
    } else if ((mode_is[mode] & MODE_RESUMABLE) && key == 'c') {
        if (mode == M_PROVIDERS) {
            refresh_providers();
            if (aur_prov_unresolved(&pending_prov) > 0) {
                /* TRANSLATORS: s is the s key; keep it. */
                tell(1, "%s", _("Choose the remaining AUR provider(s) first (s)."));
                return;
            }
        }
        textsel_clear();
        if (refresh_installer("continue") == 0) continue_install_current();
    }
}

static void go_start(struct ui_app *a)
{
    mode = M_START;
    selected = R_START_INSTALL;
    a->focus = UI_FOCUS_LIST;
    a->list_top = 0;
}

static int app_on_event(struct ui_app *a, enum ui_app_event ev, int index, int key, int mods,
                        const struct ui_pointer *ptr, void *arg)
{
    (void)ptr; (void)arg;
    switch (ev) {
    case UI_APP_EV_SIDEBAR:
        step = index;
        a->list_top = 0;
        selected = 0;
        return UI_APP_REDRAW;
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
        if (!(mode_is[mode] & MODE_OUTCOME)) return UI_APP_CONT;
        log_all = 0;
        textsel_clear();
        return UI_APP_REDRAW;
    case UI_APP_EV_BACK:
        if (mode != M_STEPS) return UI_APP_CONT;
        go_start(a);
        return UI_APP_REDRAW;
    case UI_APP_EV_BUTTON: {
        static const int btn_outcome_key[] = {
            [IBTN_TERM] = 't', [IBTN_COPY] = K_ACT_COPY, [IBTN_REBOOT] = 'r',
            [IBTN_POWEROFF] = 'p', [IBTN_BACK_SUM] = 'b', [IBTN_CONTINUE] = 'c',
            [IBTN_PROVIDERS] = 's',
        };
        if (index > 0 && index < (int)(sizeof btn_outcome_key / sizeof btn_outcome_key[0]) && btn_outcome_key[index])
            handle_outcome_key(btn_outcome_key[index], 0);
        else if (index == IBTN_CHOOSE) act(selected, '\n');
        else if (index == IBTN_HELP) help_screen(NULL);
        else if (index == IBTN_QUIT) quit_setup(NULL);
        else if (index == IBTN_STEPS && mode == M_STEPS)
            a->focus = app.focus == UI_FOCUS_LIST ? UI_FOCUS_SIDEBAR : UI_FOCUS_LIST;
        else if ((index == IBTN_PREV || index == IBTN_NEXT) && mode == M_STEPS)
            go_step(step + (index == IBTN_PREV ? -1 : 1));
        else if (index == IBTN_START) go_start(a);
        return UI_APP_REDRAW;
    }
    case UI_APP_EV_KEY: {
        if (mode_is[mode] & MODE_OUTCOME) { handle_outcome_key(key, mods); return UI_APP_REDRAW; }
        if (key >= ' ' && key < 0x7F && (mods & (KEYS_ALT | KEYS_META))) return UI_APP_CONT;
        if (mode == M_STEPS && app.focus != UI_FOCUS_LIST) {
            if (key == ' ') { a->focus = UI_FOCUS_LIST; return UI_APP_REDRAW; }
            return UI_APP_CONT;
        }
        int id = selected;
        int choice_row = (id > 0 && id < R_INSTALL && wizard_fields[id].kind == UI_FIELD_TOGGLE) ||
                         id == R_START_LANG || id == R_START_ROTATION || id == R_DISK_MODE || id == R_SWAP ||
                         id == R_ENC || id == R_LANG ||
                         id == R_IME || id == R_MACHINE || id == R_LEVEL || (id >= R_REPO && id < R_REPO + 4) ||
                         id == R_ARR_RAID || id == R_ARR_ROLE || id == R_ARR_ENC || id == R_ARR_COMPUTE ||
                         id == R_WINMAINT_DISK || id == R_WINMAINT_GIB;
        if (key == ' ' || ((key == K_LEFT || key == K_RIGHT) && choice_row)) {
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
    (void)arg;
    if (job) check_install();
    else if (mode == M_PROVIDERS) refresh_providers();
    if (mode == M_PROVIDERS && !prov_prompted && aur_prov_unresolved(&pending_prov) > 0) {
        prov_prompted = 1;
        textsel_clear();
        choose_providers(-1);
    }
    /* Preserve the outcome scrollbar and selection overlay on every wake. */
    draw();
    a->dirty = 0;
    return UI_APP_CONT;
}

static int installer_input(struct ui_app *a, const struct ui_input *in, void *arg)
{
    (void)arg;
    int key = in->key;
    if (mode == M_STEPS && (key == K_PGUP || key == K_PGDN)) {
        int was_in = a->focus == UI_FOCUS_LIST;
        go_step(step + (key == K_PGUP ? -1 : 1));
        if (!was_in) a->focus = UI_FOCUS_SIDEBAR;
        return UI_APP_REDRAW;
    }
    const struct pointer_event *e = in->pointer.event;
    if (!(mode_is[mode] & MODE_OUTCOME) || !e) return UI_APP_PASS;
    int hit = in->pointer.hit;
    if (e->wheel && hit == UI_APP_HIT_PANE) {
        ui_pane_key(&out_pane, key, in->mods);
        log_follow = out_pane.top + out_pane.area.rows >= log_total_lines;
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
    if (!e->wheel && textsel_pointer_copy(e, !on_btn && !on_prov, copy_notice, NULL) != TEXTSEL_NONE)
        return UI_APP_REDRAW;
    return UI_APP_PASS;
}

int main(int argc, char **argv)
{
    int vt, state_fd = -1;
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
        if (ioctl(STDIN_FILENO, KDGETMODE, &vt) == 0) {
            console = STDIN_FILENO;
            console_restore();
        }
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
    if (initial_lang[0]) {
        ui_lang = lang_index(initial_lang);
        base_language_reload();
    } else {
        ui_lang = 0;
        set_ui_language();
    }
    atexit(at_exit);
    static const int fatal[] = { SIGTERM, SIGHUP, SIGINT, SIGQUIT, SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
    for (size_t i = 0; i < sizeof fatal / sizeof fatal[0]; i++) signal(fatal[i], on_fatal);
    if (!devices_control(1)) {
        console_restore();
        fprintf(stderr, "installer: no screen to use; locachy-install --help is the installer on the console\n");
        return 1;
    }
    say("installer: started");
    reread();
    tell(0, "%s", "");
    if (!described) tell(1, "%s", _("locachy-install --describe-json failed; the terminal shows why."));
    selected = R_START_INSTALL;
    memset(&app, 0, sizeof app);
    app.focus = UI_FOCUS_LIST;
    app.on_event = app_on_event;
    if (stopped_installation) {
        /* Only the backend's non-secret status enters the new UI. Secrets
         * are deliberately absent and are asked again before resume. */
        if (recover_installation() < 0) {
            tell(1, "%s", _("The stopped installation record cannot be restored safely; nothing was continued."));
        }
    }
    if (state_fd >= 0) {
        char action[16];
        int restored = described ? restore_session(state_fd, action, sizeof action) : -1;
        if (!described) close(state_fd);
        if (restored < 0) {
            tell(1, "%s", _("The updated installer cannot restore the choices. Nothing was continued."));
        } else {
            set_ui_language();
            if (!strcmp(action, "continue")) {
                continue_install_current();
            } else {
                mode = M_STEPS;
                go_step(S_SUMMARY);
                begin_install_current();
            }
        }
    }
    app.on_tick = installer_tick;
    app.on_input = installer_input;
    ui_app_run(&app);
    ui_log_dispose(&install_log);
    free(wanted);
    wanted = NULL;
    nwanted = wanted_cap = 0;
    if (trust_command != trust_command_empty) {
        free(trust_command);
        trust_command = trust_command_empty;
        trust_command_cap = 0;
    }
    return 0;
}
