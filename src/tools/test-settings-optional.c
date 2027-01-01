/* Settings' optional modules (Settings > Software & Updates), run by
 * test-interaction-regressions.sh. The rows, their packages, rc.conf lines
 * and requirements come from the source's link/modules.json; installed is
 * what a pacman local database (the test's own, NAME-VERSION-RELEASE/desc)
 * holds. A module that names a program or a service in rc.conf is installed
 * only when those lines are there as well as its packages: FFmpeg present for
 * something else is not the extended display turned on, and Enter on the row
 * then turns it on (the program line, the package job, process 1 reloaded)
 * instead of removing FFmpeg. rc.conf and process 1 are the test's own; the
 * queue is a double.
 * Build with -ffunction-sections -fdata-sections -Wl,--gc-sections. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <errno.h>
#include <ftw.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "settings-arch-double.h"

static char pacman_dir[256], modules_json[1024];
#define PACMAN_LOCAL pacman_dir
#define MODULES_JSON_PATH modules_json
int settings_access(const char *path, int mode);
int settings_kill(pid_t pid, int sig);
#define access settings_access
#define kill settings_kill
#define main settings_main
static void settings_signal_programs(const char *comm_name, int sig) { (void)comm_name; (void)sig; }
#define base_signal_programs settings_signal_programs
#include "../progs/settings.c"
#undef base_signal_programs
#undef main
#undef kill
#undef access
#include "settings-modules-double.h"
#include "../base/fontmatch.c" /* without FreeType: fontconfig is not asked */
#include "i18n-stub.h"
#include "jobs-double.h"
#include "settings-rows-fixture.h"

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
 * itself is this test's (rc_read, rc_set, rc_update below). rc_get and
 * rc_has are this test's too (below, over rc_read). */
#define rc_read fixture_unused_rc_read
#define rc_set fixture_unused_rc_set
#define rc_update fixture_unused_rc_update
#define rc_get fixture_unused_rc_get
#define rc_has fixture_unused_rc_has
#define conf_write_atomic fixture_unused_conf_write_atomic
#include "../base/rc.c"
#undef conf_write_atomic
#undef rc_has
#undef rc_get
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
int base_app_action(const char *action, const char *name, char *why, size_t size) { (void)action; (void)name; (void)why; (void)size; return -1; }
int base_brightness_get(int *cur, int *max_val) { (void)cur; (void)max_val; return -1; }
int base_brightness_set(int target, int max_ref) { (void)target; (void)max_ref; return -1; }
int base_brightness_restore(void) { return 0; }

static int reloads;
static char rc_name[8][64], rc_value[8][256];
static int rc_count;

void key_close_kept(void) {}
int key_get(void) { abort(); }
void say(const char *fmt, ...) { (void)fmt; }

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
        assert(rc_count < 8);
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

/* Called through a volatile pointer, as rc.c's is from another file: inlined,
 * settings' own callbacks would be checked against this table's sizes. */
static void (*volatile rc_callback)(const char *, const char *, void *);

int rc_read(void (*fn)(const char *, const char *, void *), void *arg)
{
    rc_callback = fn;
    for (int i = 0; i < rc_count; i++) rc_callback(rc_name[i], rc_value[i], arg);
    return 0;
}

static const char *test_rc(const char *name)
{
    for (int i = 0; i < rc_count; i++)
        if (strcmp(rc_name[i], name) == 0) return rc_value[i];
    return NULL;
}

/* rc_get and rc_has as base/rc.c has them, over the rc_read above: rc.c's
 * own reader (renamed in the include) would read the host's rc.conf. */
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

int settings_access(const char *path, int mode)
{
    return access(path, mode);
}

int settings_kill(pid_t pid, int sig)
{
    assert(pid == 1 && sig == SIGHUP); /* process 1 reloads rc.conf; nothing else is signalled here */
    reloads++;
    return 0;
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
int base_call(char *const argv[]) { (void)argv; abort(); }
int open_host(const char *name) { (void)name; return 0; }
void open_label(const char *name, const char *type, char *label, size_t size)
{ (void)type; snprintf(label, size, "%s", name ? name : ""); }
const char *keys_layout_name(const char *field) { (void)field; return "us"; }

/* Package name installed (or not), as pacman's local database records it;
 * provides: what else it provides (NULL: nothing). */
static void fake_pkg(const char *name, int installed, const char *provides)
{
    char dir[512], desc[600];
    snprintf(dir, sizeof dir, "%s/%s-1.0-1", pacman_dir, name);
    snprintf(desc, sizeof desc, "%s/desc", dir);
    if (installed) {
        assert(mkdir(dir, 0755) == 0 || errno == EEXIST);
        FILE *f = fopen(desc, "w");
        assert(f);
        fprintf(f, "%%NAME%%\n%s\n\n%%VERSION%%\n1.0-1\n\n", name);
        if (provides) fprintf(f, "%%PROVIDES%%\n%s\n\n", provides);
        assert(fclose(f) == 0);
    } else {
        unlink(desc);
        rmdir(dir);
    }
    pkg_db_forget();
}

/* Every package of module m installed (or not). */
static void fake_module(const struct module *m, int installed)
{
    for (int k = 0; k < m->npackages; k++) fake_pkg(m->packages[k], installed, NULL);
}

/* Each package of module id is in the job asked for last. */
static int job_has_module(const char *id)
{
    const struct module *m = module_find(id);
    for (int k = 0; m && k < m->npackages; k++) {
        char word[80];
        snprintf(word, sizeof word, " %s", m->packages[k]);
        const char *at = strstr(jobs_double_last, word);
        if (!at || (at[strlen(word)] != ' ' && at[strlen(word)] != '\0')) return 0;
    }
    return m != NULL;
}

static int remove_entry(const char *path, const struct stat *st, int flag, struct FTW *ftw)
{
    (void)st;
    (void)flag;
    (void)ftw;
    return remove(path);
}

/* The generic row of module id, or -1. */
static int opt_row_of(const char *id)
{
    for (int i = 0; i < opt_count(); i++) {
        if (opt_module(i) && strcmp(opt_module(i)->id, id) == 0) return i;
    }
    return -1;
}

int main(void)
{
    char tmp[] = "/tmp/test-settings-optional-XXXXXX", line[512];
    assert(mkdtemp(tmp));
    snprintf(pacman_dir, sizeof pacman_dir, "%s/local", tmp);
    assert(mkdir(pacman_dir, 0755) == 0);
    const char *slash = strrchr(__FILE__, '/');
    snprintf(modules_json, sizeof modules_json, "%.*s/../link/modules.json", slash ? (int)(slash - __FILE__) : 1,
             slash ? __FILE__ : ".");
    load_modules();
    assert(nmodule_tab > 0 && !modules_error[0]);
    int ext = opt_row_of("extdisplay"), audio = opt_row_of("audio");
    assert(ext >= 0 && audio >= 0);
    /* Modules with rows of their own are not in the generic list; every other one is. */
    for (int i = 0; i < nmodule_tab; i++) {
        assert((opt_row_of(module_tab[i].id) < 0) == (module_row_id(module_tab[i].id) != NULL));
    }
    setting_render(fixture_row(SR_OPT, ext), line, sizeof line);
    assert(strstr(line, "extdisplay") && strstr(line, "not installed") &&
           strstr(line, module_find("extdisplay")->description));
    puts("PASS the generic rows are modules.json's modules without rows of their own, each with its description");

    const struct module *extm = opt_module(ext), *audiom = opt_module(audio);
    rc_set("service_jobs", "/usr/local/lib/locachy/locachy-jobs");

    /* FFmpeg there for something else, no program line: not installed. */
    fake_module(extm, 1);
    assert(module_package_state(extm, 1) && !module_installed(extm));
    puts("PASS FFmpeg present without program_extdisplay is not the extended display installed");

    /* Enter installs the missing program line without removing anything. */
    selected = fixture_row(SR_OPT, ext);
    assert(setting_dispatch('\n'));
    assert(test_rc("program_extdisplay") &&
           strcmp(test_rc("program_extdisplay"), module_rc_value("extdisplay", "program_extdisplay")) == 0);
    assert(test_rc("program_sendscreen") && strcmp(test_rc("program_sendscreen"), test_rc("program_extdisplay")) != 0);
    assert(!strncmp(jobs_double_last, "pkg-install ", 12) && job_has_module("extdisplay") && reloads == 1);
    assert(module_installed(extm) && !strcmp(pkg_module, "extdisplay") && !strcmp(pkg_title(), module_label(extm)));
    puts("PASS Enter on it then writes the program line, asks for the package job and reloads process 1");

    /* The low-level toggle removes the line before requesting package removal.
     * UI Enter is informational once installed; only a second Delete removes. */
    pkg_job = 0;
    pkg_action[0] = pkg_name[0] = pkg_module[0] = '\0';
    assert(setting_dispatch('\n') && strstr(notice, "Installed") && reloads == 1);
    assert(setting_dispatch(K_DEL) && strstr(notice, "Delete again") && reloads == 1);
    ui_repeat_clear(&settings_repeat);
    fixture_commit(+1);
    assert(!test_rc("program_extdisplay") && !test_rc("program_sendscreen"));
    assert(!strncmp(jobs_double_last, "pkg-remove ", 11) && job_has_module("extdisplay") && reloads == 2);
    fake_module(extm, 1);
    for (int i = 0; i < extm->nrc; i++) rc_set(extm->rc_keys[i], extm->rc_vals[i]);
    pkg_job = 0;
    assert(setting_dispatch(K_DEL) && test_rc("program_extdisplay"));
    assert(setting_dispatch(K_DEL) && !test_rc("program_extdisplay") && reloads == 3);
    puts("PASS low-level toggle removes; UI Enter gives a hint and Delete twice removes");

    /* The program line without FFmpeg: not installed either. */
    fake_pkg(extm->packages[0], 0, NULL);
    rc_set("program_extdisplay", module_rc_value("extdisplay", "program_extdisplay"));
    assert(module_package_state(extm, 0) && !module_package_state(extm, 1) && !module_installed(extm));
    puts("PASS the program line without FFmpeg is not installed either");

    /* A module with two lines needs both. */
    pkg_job = 0;
    assert(audiom->nrc == 2);
    fake_module(audiom, 1);
    rc_set(audiom->rc_keys[0], audiom->rc_vals[0]);
    assert(!module_installed(audiom));
    rc_set(audiom->rc_keys[1], audiom->rc_vals[1]);
    assert(module_installed(audiom));
    puts("PASS a module with a service and a program line is installed only with both");

    /* Requirements: Chinese Pinyin brings the input method and the CJK fonts
     * when they are not there (fontconfig is not asked here: no font), and
     * removing the input method takes Pinyin with it. */
    const struct module *zh = module_find("ime-zh"), *ime = module_find("ime");
    assert(zh && ime && base_text_index(zh->requires, sizeof zh->requires[0], zh->nrequires, "ime") >= 0 && base_text_index(zh->requires, sizeof zh->requires[0], zh->nrequires, "cjk-fonts") >= 0);
    pkg_job = 0;
    assert(module_job(zh, 1, NULL, NULL) == 0 && !strncmp(jobs_double_last, "pkg-install ", 12) && job_has_module("ime-zh") &&
           job_has_module("ime") && job_has_module("cjk-fonts") && !strcmp(pkg_module, "ime-zh"));
    pkg_module[0] = '\0';
    pkg_module_guess();
    assert(!strcmp(pkg_module, "ime-zh"));
    fake_module(ime, 1);
    pkg_job = 0;
    assert(module_job(zh, 1, NULL, NULL) == 0 && job_has_module("ime-zh") && !job_has_module("ime"));
    fake_module(zh, 1);
    pkg_job = 0;
    assert(module_job(ime, 0, NULL, NULL) == 0 && !strncmp(jobs_double_last, "pkg-remove ", 11) && job_has_module("ime") &&
           job_has_module("ime-zh") && !job_has_module("cjk-fonts"));
    puts("PASS modules.json's requires: what is missing comes with Pinyin, Pinyin goes with the input method");

    /* A package another provides (pacman's %PROVIDES%) counts as there. */
    const struct module *faces = module_find("howdy");
    assert(faces && faces->npackages >= 2);
    fake_pkg("test-provider", 1, faces->packages[0]);
    for (int k = 1; k < faces->npackages; k++) fake_pkg(faces->packages[k], 1, NULL);
    assert(!pkg_has(faces->packages[0], 1) && pkg_has(faces->packages[0], 2) && module_package_state(faces, 1));
    fake_pkg("test-provider", 0, NULL);
    assert(!module_package_state(faces, 1) && module_package_state(faces, 0));
    puts("PASS a package something else provides counts, as pacman resolves it");

    /* Without modules.json there are no modules: one row says why. */
    snprintf(modules_json, sizeof modules_json, "%s/absent.json", tmp);
    load_modules();
    nopt_rows = -1;
    assert(nmodule_tab == 0 && opt_count() == 1 && !opt_module(0) && strstr(modules_error, "absent.json"));
    setting_render(fixture_row(SR_OPT, 0), line, sizeof line);
    assert(strstr(line, "cannot read") && strstr(line, "absent.json"));
    selected = fixture_row(SR_OPT, 0);
    fixture_commit(+1);
    assert(strstr(notice, "cannot read"));
    puts("PASS without modules.json the list says it cannot be read, and Enter installs nothing");
    nftw(tmp, remove_entry, 16, FTW_DEPTH | FTW_PHYS);
    return 0;
}
