/*
 * packages: installs and updates of the host and the containers, shown before
 * they are done. The work is locachy-pkg's, locachy-app's and
 * locachy-build's; this shows what they would do and starts them. Three
 * pages, Tab between them:
 *   Updates     where updates come from (LOCachy's source, the app
 *               presets), then the last plan (locachy-pkg plan): a row for
 *               the host, for LOCachy, for the app presets and for each
 *               container, with what an update would do there; c checks
 *               again (on the network), Space marks, a applies the marked
 *               ones, Enter shows a row's packages
 *   Containers  their configurations (/etc/locachy/containers) and builds:
 *               n new (from a preset: the system's host programs, the app
 *               presets' catalog), Enter edits one: its form, a line for each thing it
 *               is made of (its package and extras, as the repositories or
 *               the AUR have them; its command, from what its packages
 *               bring once built; its arguments, network, Tor and
 *               directories; a grant, real system access or its own Tor,
 *               asked for on a screen of its own when saved);
 *               b build, r roll back, Delete remove, l output. Each row: what
 *               its build installed over the host's (its upper's pacman
 *               database), how many packages, how much; its details list
 *               them, each one's version and size (PgUp/PgDn scroll them
 *               when they do not fit)
 *   Host        its manifest (/etc/locachy/packages), each package's version
 *               and size as installed: i adds a package, Delete removes
 *               the selected one, s brings the system to it
 * Above the lists, what the host has installed in all (how many packages,
 * how much, declared, with what they need, foreign; drift and missing).
 * What takes time is a system job (locachy-jobs, tools/JOBS.md): queued with
 * the others, one at a time, in a cgroup of its own; it goes on while home
 * is on the screen, or after this program has ended, is never frozen, and
 * home lists it. This program follows one of its own at a time; reopened,
 * it shows the last one it asked for. Its output is shown in the lower pane
 * (a background of its own, under a title bar: what runs, how it ended,
 * which lines; PgUp/PgDn scroll it).
 * The lower pane and the notice can be selected with the pointer, as in term
 * (textsel.h), and copied: Ctrl+C what is selected (else the command
 * below, else the notice), Ctrl+A then Ctrl+C all the pane holds.
 * A build that stops for source signing keys (locachy-build's "Source key to
 * trust" lines, exit status 3) is not a failure but a person's decision: the
 * pane lists the keys (each one's package, fingerprint, and the recipe whose
 * validpgpkeys name it) and the command that trusts them, which Ctrl+C copies; a
 * person checks them and runs it as root, and g then continues the job: a
 * new job, queued, with what is left of it.
 * How an update takes effect (process 1's state, update-state.h) is a line
 * above the plan while something is pending, and after a job this program
 * followed (a check aside) the outcome: still being checked until process 1
 * writes the state after the job, then what it says.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base.h"
#include "exec.h"
#include "file-io.h"
#include "files.h"
#include "jobs.h"
#include "own-tor.h"
#include "textsel.h"
#include "tty-backend.h"
#include "ui-app.h"
#include "ui-form.h"
#include "update-state.h"

#define FG          theme_rgb(THEME_FG, 0xD0D0D0)
#define BG           theme_rgb(THEME_BG, 0x101820)
#define ACCENT       theme_rgb(THEME_ACCENT, 0x80C0FF)
#define ACCENT_TEXT  theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF)
#define ON_ACCENT    theme_rgb(THEME_ON_ACCENT, 0x101820)
#define DIM          theme_rgb(THEME_DIM, 0x808890)
#define ERROR        theme_rgb(THEME_ERROR, 0xFF9090)
#define WARN         theme_rgb(THEME_WARNING, 0xE0C060)
#define PANE         theme_rgb(THEME_OUTPUT, 0x05080C) /* the output pane: a terminal's black, apart from the lists */

#ifndef PKG /* the places: another for each in tools/test-packages.c */
/* The presets: the system's (its host programs), the app presets' catalog
 * (from their own repository; CATALOG in it says which). */
#define SYSTEM_PRESETS "/usr/local/share/locachy/containers"
#define APPS_CATALOG   "/var/lib/locachy/apps/catalog"
#define SOURCE_COMMIT  "/usr/local/lib/locachy/source-commit" /* the LOCachy source installed */
#define SOURCE_PENDING "/usr/local/lib/locachy/source-pending" /* in place, its update not finished */
#define RC_FILE RC_CONF /* where updates come from: update_repo, update_branch, apps_repo, apps_branch */
#define STATE   "/var/lib/locachy/containers"
#define CONF_DIR CONTAINERS_CONF
#define PKG "/usr/local/bin/locachy-pkg"
#define UNTRUSTED_KEYS "/var/lib/locachy/builder/untrusted-keys" /* locachy-build's: the keys not trusted yet */
#define RECIPES "/usr/local/src/locachy/pkgbuilds" /* LOCachy's own recipes */
#define APP_RUNTIME "/run/locachy/apps" /* locachy-app's: NAME/control.lock */
#define UPDATE_STATE UPDATE_STATE_FILE /* process 1's: how the last update takes effect */
#endif
#ifndef AUR_PROVIDERS_FILE
#define AUR_PROVIDERS_FILE AUR_PROVIDERS
#endif
#define BUILD_TOOL "sudo locachy-build"
#define MANIFEST "/etc/locachy/packages"
/* As locachy-pkg takes them when rc.conf does not say. */
#define DEFAULT_UPDATE_REPO "https://github.com/niuyuanzhao/locachy.git"
#define DEFAULT_APPS_REPO   "https://github.com/niuyuanzhao/locachy-apps.git"

#define MAX_ROWS 1024
#define MAX_TARGETS 64
#define MAX_LEAVES 512
#define MAX_CPKGS 2048 /* the packages of all the containers' builds */
#define VALUE_MAX 480 /* a value of a configuration: its line stays under conf_read's 512 */
#define HIT_PROV_BASE (UI_APP_HIT_USER + 100) /* + provider index in pending_prov.items[] */
#define HIT_KEY (UI_APP_HIT_USER + 1000) /* + the key a button stands for */

enum { UPDATES, CONTAINERS, HOST, PAGES };
static const char *const page_names[PAGES] = { N_("Updates"), N_("Containers"), N_("Host") };
static int page, sel[PAGES], log_from; /* the output: lines back from its end */
static int show_log; /* the job's output in the lower half, not the selected row's details */
static int pane_all; /* Ctrl+A on the pane: the next Ctrl+C copies all of it */
static struct ui_notice pkg_notice;
static int quit_asked; /* Ctrl+Q or the window's close, read in a prompt or a list: the program quits */

/* The plan: target, kind (repo, aur, rebuild, state; the app presets'
 * catalog, merge), what, old, new. */
enum update_kind { PLAN_UNKNOWN, PLAN_REPO, PLAN_AUR, PLAN_MISSING, PLAN_REBUILD, PLAN_LOCAL,
                   PLAN_MERGE, PLAN_STATE, PLAN_NOTE, PLAN_CATALOG };
static const char *const update_kinds[] = {
    [PLAN_REPO] = "repo", [PLAN_AUR] = "aur", [PLAN_MISSING] = "missing", [PLAN_REBUILD] = "rebuild",
    [PLAN_LOCAL] = "local", [PLAN_MERGE] = "merge", [PLAN_STATE] = "state", [PLAN_NOTE] = "note",
    [PLAN_CATALOG] = "catalog",
};
struct row {
    char target[64], kind_name[16], what[200], old[80], new_[80];
    enum update_kind kind;
};
static struct row rows[MAX_ROWS];
static int nrows;
static char checked[40];
static int plan_failed;

struct target {
    char name[64], state[16], why[200], note[300]; /* note: what the check could not do */
    int repo, aur, rebuild, missing, merge, marked; /* missing: declared leaves to install; merge: configurations
                                                        that follow their new presets */
};
static struct target targets[MAX_TARGETS];
static int ntargets;

/* Where updates come from, a line each above the list: LOCachy's source
 * (its commit installed) and the app presets (their catalog's commit and
 * origin). */
static char source_line[600], apps_line[600];
static int apps_missing;

struct container {
    struct base_container_conf conf;
    char name[64], state[16], built[40];
    int prev;
    int pkg_first, pkg_count, pkg_listed; /* its packages: cpkgs[pkg_first], pkg_listed of pkg_count */
    long long pkg_bytes;
};
static struct container conts[MAX_TARGETS];
static int nconts;

/* What the containers' builds installed over the host's (each one's upper's
 * pacman database), by name: their versions and sizes as installed. */
struct cpkg {
    char name[64], version[64];
    long long bytes;
};
static struct cpkg cpkgs[MAX_CPKGS];
static int ncpkgs;
static int details_from, details_total, details_rows; /* a container's details: first line shown, of how many, how many fit */
static char details_name[64];                         /* whose */

/* The host's manifest: its leaves (their versions and sizes as installed),
 * and what differs from it; what is installed in all. */
static char leaves[MAX_LEAVES][64], leaf_versions[MAX_LEAVES][64], others[MAX_LEAVES][80];
static long long leaf_bytes[MAX_LEAVES];
static int nleaves, nothers, nmissing, ndrift;
static char closure[16];
static long long installed = -1, foreign, installed_bytes;
static int status_failed;

/* The job: the queue's id of the one this program follows, until it has
 * ended (0: none); its output (the last one asked for, ended or not); how
 * the last one ended (-1 none yet, 0 done, 1 failed, 2 stopped from home);
 * while it has not ended, its state as the queue said it last (queued,
 * running, stopping). */
static int job_result = -1;
static char job_label[160], job_log[512], job_state[16];
static struct jobs_watch job_watch = { .interval = 0.5 };
/* Its kind and arguments (each followed by a NUL in job_args), to continue
 * it; job_kind "": it cannot be. */
#define JOB_ARGV (MAX_TARGETS + 8)
static char job_kind[24], job_args[4096], *job_argv[JOB_ARGV + 1];

/* The source signing keys the last job stopped for, in its output's order;
 * trusted: no longer in UNTRUSTED_KEYS. Dynamically grown so arbitrary key
 * counts are never silently dropped. */
static struct aur_key *wanted;
static int nwanted, wanted_cap;
/* The AUR dependency providers the last job stopped to choose, in its output's
 * order; chosen: a candidate recorded in AUR_PROVIDERS_FILE. */
static struct aur_prov_list pending_prov;
static int prov_auto_open; /* one-shot: auto-open provider picker on live job->choices transition */
static struct ui_log job_output;
/* How the last update takes effect: the line above the plan ("" when nothing
 * is pending and no job ended here); after_job: a job this program followed
 * ended, its outcome is shown even when nothing is pending; job_seen: when
 * that job was last seen not ended (process 1's state written before then
 * is from before it). */
static char update_line[1024];
static int update_after_job, update_failed;
static struct timespec update_job_seen;

static char said[512]; /* the notice to copy: the last one said, not what a copy says of itself */

static void say_notice(int error, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void say_notice(int error, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(said, sizeof said, fmt, ap);
    va_end(ap);
    ui_notice_set(&pkg_notice, error ? THEME_ERROR : THEME_ACCENT_TEXT, "%s", said);
}

static int valid_packages(const char *s, int max);

/* A repository and its branch as an update follows them, or off. */
static void follows(char *out, size_t size, const char *repo, const char *branch)
{
    if (!repo[0] || !strcmp(repo, "0") || !strcmp(repo, "off")) base_copy_z(out, size, _("off"));
    else snprintf(out, size, "%.250s (%.120s)", repo, branch[0] ? branch : "main");
}

/* Run the package query directly with a child-only catalog override for search. */
#define CAPTURE_MAX (8u << 20)
static int run_capture_env(char *const argv[], const char *catalog, char **out)
{
    extern char **environ;
    static const char key[] = "LOCACHY_APPS_CATALOG=";
    char *buf = malloc(CAPTURE_MAX), *entry = NULL, **env = NULL;
    *out = NULL;
    if (!buf) return -1;
    int rc = -1;
    if (catalog) {
        size_t n = 0, kept = 0;
        while (environ[n]) n++;
        env = calloc(n + 2, sizeof *env);
        if (!env || asprintf(&entry, "%s%s", key, catalog) < 0) goto done;
        for (size_t i = 0; i < n; i++)
            if (strncmp(environ[i], key, sizeof key - 1)) env[kept++] = environ[i];
        env[kept] = entry;
    }
    rc = base_child_run(&(struct base_child_spec){
        .argv = argv, .envp = env, .flags = BASE_CHILD_GROUP | BASE_CHILD_DEFAULT_NULL,
        .out = { .buf = buf, .cap = CAPTURE_MAX },
    });
    if (rc >= 0 && rc < 128 && strlen(buf) < CAPTURE_MAX - 1) {
        *out = buf;
        buf = NULL;
    } else rc = -1;
done:
    free(env);
    free(entry);
    free(buf);
    return rc;
}

/* Read populated and frozen from one cgroup snapshot. A missing app is closed. */
static void read_state(const char *name, char *out, size_t size)
{
    int state = cgroup_app_state("/sys/fs/cgroup", name);
    base_copy_z(out, size, state == 2 ? "frozen" : state == 1 ? "running" :
                state == 0 || errno == ENOENT ? "closed" : "unknown");
}

static int cmp_first_str(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

static int add_container(const char *name, const char *preset, void *arg)
{
    (void)arg;
    struct container *c = &conts[nconts];
    char path[512], desc[1024], *line = NULL;
    size_t cap = 0;
    struct stat st;
    memset(c, 0, sizeof *c);
    base_copy_z(c->name, sizeof c->name, name);
    base_container_conf_read(preset, &c->conf);
    if (c->conf.vm) return 0; /* a VM app has no package build */
    snprintf(path, sizeof path, "%s/%s/built", STATE, name);
    struct conf_field bf = { "date", c->built, sizeof c->built, 0 };
    conf_read_fields(path, &bf, 1);
    snprintf(path, sizeof path, "%s/%s/upper.prev", STATE, name);
    c->prev = stat(path, &st) == 0;
    read_state(name, c->state, sizeof c->state);
    if (!c->conf.host) {
        /* Packages installed in STATE/NAME/upper/var/lib/pacman/local over the host. */
        snprintf(path, sizeof path, "%s/%s/upper/var/lib/pacman/local", STATE, c->name);
        c->pkg_first = ncpkgs;
        DIR *dir = opendir(path);
        for (struct dirent *e; dir && (e = readdir(dir)) != NULL;) {
            if (e->d_name[0] == '.') continue;
            snprintf(desc, sizeof desc, "%s/%s/desc", path, e->d_name);
            FILE *f = fopen(desc, "re");
            if (!f) continue;
            struct cpkg p = { 0 };
            int tag = 0; /* 1 %NAME%, 2 %VERSION%, 3 %SIZE% */
            while (getline(&line, &cap, f) > 0) {
                line[strcspn(line, "\n")] = '\0';
                if (line[0] == '%') {
                    tag = !strcmp(line, "%NAME%") ? 1 : !strcmp(line, "%VERSION%") ? 2 : !strcmp(line, "%SIZE%") ? 3 : 0;
                    continue;
                }
                if (tag == 1) base_copy_z(p.name, sizeof p.name, line);
                else if (tag == 2) base_copy_z(p.version, sizeof p.version, line);
                else if (tag == 3) p.bytes = atoll(line);
                tag = 0;
            }
            fclose(f);
            if (!p.name[0]) continue;
            c->pkg_count++;
            c->pkg_bytes += p.bytes;
            if (ncpkgs < MAX_CPKGS) { cpkgs[ncpkgs++] = p; c->pkg_listed++; }
        }
        free(line);
        if (dir) closedir(dir);
        qsort(cpkgs + c->pkg_first, (size_t)c->pkg_listed, sizeof cpkgs[0], cmp_first_str);
    }
    return ++nconts == MAX_TARGETS;
}

static void load_containers(void)
{
    nconts = ncpkgs = 0;
    if (base_presets_each(CONF_DIR, add_container, NULL) < 0)
        say("%s: cannot list presets: %s", CONF_DIR, strerror(errno));
}

static void load_all(void)
{
    char rc[4][256] = { DEFAULT_UPDATE_REPO, "", DEFAULT_APPS_REPO, "" }, catalog[2][64] = { "", "" };
    char from[400], commit[64] = "", pending[64] = "", inst[160], path[512];
    struct conf_field rcf[] = {
        { "update_repo", rc[0], sizeof rc[0], 0 }, { "update_branch", rc[1], sizeof rc[1], 0 },
        { "apps_repo", rc[2], sizeof rc[2], 0 },   { "apps_branch", rc[3], sizeof rc[3], 0 },
    };
    conf_read_fields(RC_FILE, rcf, 4);
    base_read_line(SOURCE_COMMIT, commit, sizeof commit);
    commit[strcspn(commit, " \t\r\n")] = '\0';
    base_read_line(SOURCE_PENDING, pending, sizeof pending);
    pending[strcspn(pending, " \t\r\n")] = '\0';
    follows(from, sizeof from, rc[0], rc[1]);
    if (commit[0] && pending[0])
        snprintf(source_line, sizeof source_line, _("LOCachy source: %.7s installed, %.7s not finished; updates: %s"), commit, pending, from);
    else if (pending[0])
        snprintf(source_line, sizeof source_line, _("LOCachy source: its commit is not recorded, %.7s not finished; updates: %s"), pending, from);
    else if (commit[0]) snprintf(source_line, sizeof source_line, _("LOCachy source: %.7s installed; updates: %s"), commit, from);
    else snprintf(source_line, sizeof source_line, _("LOCachy source: its commit is not recorded; updates: %s"), from);
    snprintf(path, sizeof path, "%s/CATALOG", APPS_CATALOG);
    struct conf_field catf[] = { { "origin", catalog[0], sizeof catalog[0], 0 }, { "commit", catalog[1], sizeof catalog[1], 0 } };
    apps_missing = conf_read_fields(path, catf, 2) < 0;
    const char *csha = catalog[1][0] ? catalog[1] : "?";
    if (apps_missing) base_copy_z(inst, sizeof inst, _("none installed"));
    else if (!strcmp(catalog[0], "bootstrap")) base_copy_z(inst, sizeof inst, _("from the system, not yet from the apps repository"));
    else snprintf(inst, sizeof inst, !strcmp(catalog[0], "medium") ? _("%.7s from the installation medium") : _("%.7s from the apps repository"), csha);
    follows(from, sizeof from, rc[2], rc[3]);
    int apps_on = rc[2][0] && strcmp(rc[2], "0") && strcmp(rc[2], "off");
    snprintf(apps_line, sizeof apps_line, _("App presets: %s; updates: %s"), inst, from);

    /* Load cached update plan. */
    char *f[5], *out = NULL;
    nrows = ntargets = plan_failed = 0;
    checked[0] = '\0';
    static const struct target initial[] = { { .name = "host" }, { .name = "locachy" }, { .name = "apps" } };
    ntargets = 2 + apps_on;
    memcpy(targets, initial, (size_t)ntargets * sizeof *targets);
    if (run_capture_env((char *[]){ (char *)PKG, "plan", "--cached", "--machine", NULL }, NULL, &out) != 0) plan_failed = 1;
    else {
        for (char *cur = out; cur && *cur;) {
            int n = base_tsv_next(&cur, f, 5);
            if (n >= 2 && !strcmp(f[0], "checked")) { base_copy_z(checked, sizeof checked, f[1]); continue; }
            if (n < 3 || nrows == MAX_ROWS) continue;
            struct row *r = &rows[nrows++];
            base_copy_z(r->target, sizeof r->target, f[0]);
            base_copy_z(r->kind_name, sizeof r->kind_name, f[1]);
            r->kind = PLAN_UNKNOWN;
            for (size_t k = 1; k < sizeof update_kinds / sizeof *update_kinds; k++)
                if (!strcmp(r->kind_name, update_kinds[k])) { r->kind = (enum update_kind)k; break; }
            base_copy_z(r->what, sizeof r->what, f[2]);
            base_copy_z(r->old, sizeof r->old, n > 3 ? f[3] : "");
            base_copy_z(r->new_, sizeof r->new_, n > 4 ? f[4] : "");
            struct target *t = base_named_slot(targets, &ntargets, MAX_TARGETS, sizeof targets[0],
                offsetof(struct target, name), sizeof targets[0].name, r->target, 1, NULL);
            if (!t) continue;
            if (r->kind == PLAN_REPO) t->repo++;
            else if (r->kind == PLAN_AUR) t->aur++;
            else if (r->kind == PLAN_MISSING) t->missing++;
            else if (r->kind == PLAN_REBUILD || r->kind == PLAN_LOCAL) {
                if (!t->rebuild++) snprintf(t->why, sizeof t->why, r->kind == PLAN_LOCAL ? _("local package %.180s") : "%.180s", r->what);
            } else if (r->kind == PLAN_MERGE) t->merge++;
            else if (r->kind == PLAN_STATE) base_copy_z(t->state, sizeof t->state, r->what);
            else if (r->kind == PLAN_NOTE) {
                size_t len = strlen(t->note);
                snprintf(t->note + len, sizeof t->note - len, "%s%s", len ? "; " : "", r->what);
            }
        }
        for (int i = 0; i < ntargets; i++)
            targets[i].marked = (targets[i].repo || targets[i].aur || targets[i].rebuild || targets[i].missing) &&
                                (!targets[i].state[0] || !strcmp(targets[i].state, "closed"));
    }
    free(out);
    out = NULL;
    load_containers();

    /* Load host manifest and package counts. */
    nleaves = nothers = nmissing = ndrift = status_failed = 0;
    closure[0] = '\0';
    installed = -1;
    foreign = installed_bytes = 0;
    if (run_capture_env((char *[]){ (char *)PKG, "status", "--machine", NULL }, NULL, &out) != 0) status_failed = 1;
    else {
        for (char *cur = out; cur && *cur;) {
            int n = base_tsv_next(&cur, f, 4);
            if (n < 2) continue;
            if (!strcmp(f[0], "leaf") && nleaves < MAX_LEAVES) {
                base_copy_z(leaves[nleaves], sizeof leaves[0], f[1]);
                base_copy_z(leaf_versions[nleaves], sizeof leaf_versions[0], n > 2 ? f[2] : "");
                leaf_bytes[nleaves++] = n > 3 ? atoll(f[3]) : 0;
            } else if (!strcmp(f[0], "closure")) base_copy_z(closure, sizeof closure, f[1]);
            else if (!strcmp(f[0], "installed")) installed = atoll(f[1]);
            else if (!strcmp(f[0], "foreign")) foreign = atoll(f[1]);
            else if (!strcmp(f[0], "bytes")) installed_bytes = atoll(f[1]);
            else if (nothers < MAX_LEAVES) {
                nmissing += !strcmp(f[0], "missing");
                ndrift += !strcmp(f[0], "drift");
                snprintf(others[nothers++], sizeof others[0], "%-8.8s %.70s", f[0], f[1]);
            }
        }
    }
    free(out);
}

/* The job's kind and arguments, kept to continue it. Too many to keep:
 * none, it cannot be continued. */
static void keep_args(const char *kind, char *const args[])
{
    size_t len = 0;
    int n = 0;
    snprintf(job_kind, sizeof job_kind, "%s", kind);
    for (; args[n]; n++) {
        size_t size = strlen(args[n]) + 1;
        if (n == JOB_ARGV || len + size > sizeof job_args) {
            job_kind[0] = '\0';
            n = 0;
            break;
        }
        memcpy(job_args + len, args[n], size);
        job_argv[n] = job_args + len;
        len += size;
    }
    job_argv[n] = NULL;
}

/* A job not ended yet, seen now: process 1's update state written before
 * now cannot be the outcome of that job. */
static void update_job_running(void)
{
    update_after_job = 0;
    clock_gettime(CLOCK_REALTIME, &update_job_seen);
}

/* Process 1's update state read again: 1 when its line changed. */
static int update_refresh(void)
{
    struct update_state s;
    char line[sizeof update_line];
    (void)base_update_state(UPDATE_STATE, &s);
    int fresh = s.written.tv_sec > update_job_seen.tv_sec ||
                (s.written.tv_sec == update_job_seen.tv_sec && s.written.tv_nsec >= update_job_seen.tv_nsec);
    base_update_line(&s, line, sizeof line);
    if (update_after_job && s.step != UPDATE_NONE && !fresh)
        /* TRANSLATORS: packages, after a job: process 1 has not written the update's state since. */
        base_copy_z(line, sizeof line, _("After the update: still being checked (process 1 looks once the job has ended)."));
    else if (update_after_job && s.step == UPDATE_IDLE)
        base_copy_z(line, sizeof line, _("After the update: all of it is in effect; nothing waits."));
    else if (update_after_job && s.step == UPDATE_NONE)
        snprintf(line, sizeof line, _("After the update: no update state recorded (%s is missing)."), UPDATE_STATE);
    update_failed = s.step == UPDATE_FAILED || s.step == UPDATE_UNREADABLE;
    int changed = strcmp(line, update_line) != 0;
    base_copy_z(update_line, sizeof update_line, line);
    return changed;
}

static void reset_job_view(int id, const char *state)
{
    jobs_log_path(id, job_log, sizeof job_log);
    ui_log_reset(&job_output);
    if (!state) return;
    job_result = -1;
    nwanted = pending_prov.count = prov_auto_open = 0;
    base_copy_z(job_state, sizeof job_state, state);
    update_job_running();
}

/* A system job of kind with args (continued: what was left of one that
 * stopped for keys), the one this program follows now. */
static void submit_job(const char *label, const char *kind, char *const args[], int continued)
{
    if (!kind) { say_notice(1, _("Cannot start %s."), label); return; }
    char why[256] = "";
    int id = 0, position = 0;
    if (job_watch.id) {
        say_notice(1, _("Wait: %s is still running."), job_label);
        return;
    }
    /* On resume keep the original kind: the service rejects it if access has since changed. */
    if (!continued && !strcmp(kind, "app-build") && args[0] && args[0][0] && !strchr(args[0], '/')) {
        char path[512];
        int host = 0;
        snprintf(path, sizeof path, "%s/%s.conf", CONF_DIR, args[0]);
        struct conf_field host_field = { "host", &host, CONF_FIELD_BOOL, 0 };
        conf_read_fields(path, &host_field, 1);
        if (host) kind = "app-host-build";
    }
    if (jobs_submit(kind, (const char *const *)args, &id, &position, why, sizeof why) < 0) {
        say_notice(1, _("Cannot start %s: %s"), label, why);
        return;
    }
    job_watch.id = id;
    reset_job_view(id, position ? "queued" : "running");
    log_from = 0;
    show_log = 1;
    base_copy_z(job_label, sizeof job_label, label);
    job_watch.next = 0; /* a job just started or stopped: the next loop checks it */
    keep_args(kind, args);
    if (continued) say_notice(0, _("%s: continuing; it goes on if you leave."), label);
    else if (position) say_notice(0, _("%s: queued (%d before it); it goes on if you leave."), label, position);
    else say_notice(0, _("%s: running; it goes on if you leave."), label);
}

static void key_source(const char *name, char *out, size_t size);

/* Which of them a person has trusted since: locachy-build --trust-key takes
 * each one it trusts out of UNTRUSTED_KEYS. Without that file none is taken
 * as trusted. Read every line dynamically so fingerprints past 8 KiB are never
 * truncated into false "trusted now" status. */
static int wanted_keys_refresh(void)
{
    if (nwanted <= 0) return 0;
    int changed = 0;
    unsigned char *still_untrusted = calloc((size_t)nwanted, 1);
    FILE *f = still_untrusted ? fopen(UNTRUSTED_KEYS, "re") : NULL;
    char *line = NULL;
    size_t cap = 0;
    while (f && getline(&line, &cap, f) > 0) {
        line[strcspn(line, "\r\n")] = '\0';
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t')) line[--len] = '\0';
        char *fpr = line + len;
        while (fpr > line && fpr[-1] != ' ' && fpr[-1] != '\t') fpr--;
        for (int i = 0; i < nwanted; i++)
            if (!strcmp(fpr, wanted[i].fpr)) still_untrusted[i] = 1;
    }
    int ok = f && !ferror(f) && feof(f);
    free(line);
    if (f) fclose(f);
    for (int i = 0; i < nwanted; i++) {
        int trusted = ok && !still_untrusted[i];
        changed |= trusted != wanted[i].trusted;
        wanted[i].trusted = trusted;
    }
    free(still_untrusted);
    return changed;
}

/* Where a key comes from: the validpgpkeys of the recipe it was named in,
 * LOCachy's own of that name, else the AUR's (of that package base). */
static void key_source(const char *name, char *out, size_t size)
{
    char path[400];
    struct stat st;
    snprintf(path, sizeof path, "%s/%.63s", RECIPES, name);
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
        /* TRANSLATORS: validpgpkeys is a recipe's (PKGBUILD's) field; keep it. */
        snprintf(out, size, _("validpgpkeys of LOCachy's recipe: %s"), path);
    } else {
        snprintf(path, sizeof path, "https://aur.archlinux.org/cgit/aur.git/tree/PKGBUILD?h=%.63s", name);
        /* TRANSLATORS: validpgpkeys is a recipe's (PKGBUILD's) field; keep it. */
        snprintf(out, size, _("validpgpkeys of the AUR's recipe: %s"), path);
    }
}

/* locachy-jobs cuts ROW.args at ROW_ARGS (400 bytes, copy_cut): if r->args is
 * close to that limit, splitting it could resubmit a truncated package or
 * container name as a different valid target, so refuse to continue it. */
#define JOBS_ROW_ARGS_SAFE 390

/* Poll/reattach/advance the watched system job (startup: attach last ended too).
 * Returns 1 if job/key state changed and the screen should redraw. */
static int check_job(int force, int startup)
{
    int changed = !startup && !job_watch.id && nwanted ? wanted_keys_refresh() : 0;
    if (!startup && !job_watch.id && pending_prov.count) changed |= aur_prov_refresh(&pending_prov, AUR_PROVIDERS_FILE);
    struct jobs_watch_event ev;
    if (force || startup) job_watch.next = 0;
    if (jobs_watch_step(&job_watch, base_monotonic(), startup ? JOBS_WATCH_LAST_ENDED : 0, &ev) != 1)
        return changed;
    const struct jobs_row *r = &ev.row;
    if (ev.kind == JOBS_WATCH_ATTACH) {
        static const struct { const char *kind, *fmt; int with_arg; } map[] = {
            { "pkg-plan", N_("check for updates"), 0 },
            { "locachy-source", N_("update LOCachy source"), 0 },
            { "pkg-sync", N_("bring the host to its manifest"), 0 },
            { "pkg-install", N_("add %s to the host"), 1 },
            { "pkg-remove", N_("remove %s from the host"), 1 },
            { "pkg-swap", "swap %s", 1 },
            { "kernel-select", "kernel select %s", 1 },
            { "kernel-headers", "kernel headers %s", 1 },
            { "repos-rank", "locachy-repos rank", 0 },
            { "repos-rank-due", "locachy-repos rank --due", 0 },
            { "repos-set", "locachy-repos %s", 1 },
            { "repos-keyring", "locachy-repos keyring", 0 },
            { "boot", "locachy-boot", 0 },
            { "app-rollback", N_("roll back %s"), 1 },
        };
        const char *a = r->args;
        if (!strcmp(r->kind, "pkg-apply")) {
            snprintf(job_label, sizeof job_label, "%s %s", _("Apply:"), a);
        } else if (!strcmp(r->kind, "app-build") || !strcmp(r->kind, "app-host-build")) {
            int host = 0;
            for (int i = 0; i < nconts; i++) host |= !strcmp(conts[i].name, a) && conts[i].conf.host;
            snprintf(job_label, sizeof job_label, host ? _("install %s on the host") : _("build %s"), a);
        } else if (!strcmp(r->kind, "app-remove")) {
            size_t len = strlen(a);
            int data = len > 7 && !strcmp(a + len - 7, " --data");
            char name[sizeof r->args];
            snprintf(name, sizeof name, "%.*s", (int)(data ? len - 7 : len), a);
            snprintf(job_label, sizeof job_label, data ? _("remove %s and its home") : _("remove %s"), name);
        } else {
            int matched = 0;
            for (size_t i = 0; i < sizeof map / sizeof map[0]; i++) {
                if (!strcmp(r->kind, map[i].kind)) {
                    if (map[i].with_arg) snprintf(job_label, sizeof job_label, _(map[i].fmt), a);
                    else snprintf(job_label, sizeof job_label, "%s", _(map[i].fmt));
                    matched = 1;
                    break;
                }
            }
            if (!matched) snprintf(job_label, sizeof job_label, "%s %s", r->kind, a);
        }
        reset_job_view(r->id, jobs_ended(r) ? NULL : r->state);
        if (strlen(r->args) >= JOBS_ROW_ARGS_SAFE) {
            job_kind[0] = '\0';
            job_argv[0] = NULL;
        } else {
            char text[sizeof r->args], *args[JOB_ARGV + 1], *save = NULL;
            int k = 0;
            snprintf(text, sizeof text, "%s", r->args);
            for (char *w = strtok_r(text, " ", &save); w && k < JOB_ARGV; w = strtok_r(NULL, " ", &save))
                args[k++] = w;
            args[k] = NULL;
            keep_args(r->kind, args);
        }
        if (!jobs_ended(r)) {
            say_notice(0, _("%s: %s; it goes on if you leave."), job_label, jobs_state_label(r->state));
            return 1;
        }
        if (!startup) return changed;
    }
    if (ev.kind == JOBS_WATCH_ACTIVE) {
        changed |= strcmp(job_state, r->state) != 0;
        base_copy_z(job_state, sizeof job_state, r->state);
        update_job_running();
        return changed;
    }
    if (ev.kind != JOBS_WATCH_ATTACH && ev.kind != JOBS_WATCH_END) return changed;
    int live_end = ev.kind == JOBS_WATCH_END;
    unsigned fl = jobs_state_flags(r->state);
    int ok = (fl & JOBS_STATE_DONE) != 0;
    if (live_end) {
        job_result = ok ? 0 : (fl & JOBS_STATE_CANCELLED) ? 2 : 1;
        ui_log_reset(&job_output);
        /* Process 1 looks for what the job left stale once it has ended; a
         * check changes nothing, and one stopped for keys or providers is
         * continued (its pane is theirs). */
        update_after_job = strcmp(r->kind, "pkg-plan") != 0 && !(fl & (JOBS_STATE_KEYS | JOBS_STATE_CHOICES));
        update_refresh();
    }
    int read_keys = !ok && (live_end || (fl & JOBS_STATE_KEYS));
    int read_providers = !ok && (live_end || (fl & JOBS_STATE_CHOICES));
    int has_providers = 0;
    if (read_keys || read_providers) {
        char *line = NULL;
        size_t cap = 0;
        FILE *f = job_log[0] ? fopen(job_log, "re") : NULL;
        if (read_keys) nwanted = 0;
        if (read_providers) pending_prov.count = 0;
        while (f && getline(&line, &cap, f) > 0) {
            if (read_keys) {
                int result = aur_key_feed(&wanted, &nwanted, &wanted_cap, line);
                if (result < 0) {
                    say("packages: cannot read source signing keys: %s", strerror(errno));
                    nwanted = read_keys = 0;
                } else if (result > 0) key_source(wanted[nwanted - 1].name, wanted[nwanted - 1].origin, sizeof wanted[0].origin);
            }
            if (read_providers) { line[strcspn(line, "\r\n")] = '\0'; aur_prov_feed(&pending_prov, line); }
        }
        free(line);
        if (f) fclose(f);
        has_providers = read_providers && aur_prov_finalize(&pending_prov, AUR_PROVIDERS_FILE);
    }
    if (has_providers) {
        if (read_keys) nwanted = 0;
        if (!live_end) job_result = show_log = 1;
        else if (show_log && aur_prov_unresolved(&pending_prov) > 0) prov_auto_open = 1;
        /* TRANSLATORS: p and g are key names; keep them. */
        say_notice(1, _("%s: stopped to choose AUR dependency providers (below); p chooses, then g continues."),
                   job_label);
    } else if (read_keys && nwanted) {
        if (!live_end) job_result = show_log = 1;
        else pending_prov.count = prov_auto_open = 0;
        wanted_keys_refresh();
        say_notice(1, _("%s: stopped for source signing keys to trust (below); none is trusted by itself."), job_label);
    } else if (!live_end) return changed;
    else if (job_result == 2)
        /* TRANSLATORS: home is the program's name; keep it. */
        say_notice(1, _("%s: stopped from home; its output is below."), job_label);
    else if (ok)
        /* TRANSLATORS: c is the c key; keep it. */
        say_notice(0, !strcmp(r->kind, "locachy-source") ? _("%s: done; c checks updates.") : _("%s: done."), job_label);
    else if (!strcmp(r->kind, "pkg-plan"))
        /* TRANSLATORS: u is the u key; keep it. */
        say_notice(1, _("%s: failed; u updates LOCachy's source and updater alone. Output below (and in %s)."),
                   job_label, job_log);
    else say_notice(1, _("%s: failed; its output is below (and in %s)."), job_label, job_log);
    if (!live_end) return 1;
    load_all();
    char build_prefix[32];
    snprintf(build_prefix, sizeof build_prefix, _("build %s"), "");
    size_t blen = strlen(build_prefix);
    for (int i = 0; ok && blen > 0 && strncmp(job_label, build_prefix, blen) == 0 && i < nconts; i++) {
        if (strcmp(conts[i].name, job_label + blen) == 0 && !conts[i].conf.command[0])
            /* TRANSLATORS: Enter is the Enter key; keep it. */
            say_notice(0, _("%s built; its command is not set: Enter, then Command, lists what its packages run."),
                       conts[i].name);
    }
    return 1;
}

/* Scrolling bounds of the output pane as last drawn, after any key notices. */
static int log_max_scroll, log_visible_rows;

static const int *const page_counts[PAGES] = { [UPDATES] = &ntargets, [CONTAINERS] = &nconts, [HOST] = &nleaves };

static void row_text(int i, char *line, size_t size, int *dim)
{
    char sbuf[32], nbuf[32];
    *dim = 0;
    if (page == UPDATES) {
        struct target *t = &targets[i];
        char what[512] = "";
        int total = t->repo + t->aur;
        if (total) {
            snprintf(what, sizeof what, !t->aur ? P_("%d update", "%d updates", total) :
                     t->repo ? P_("%d update, some from the AUR", "%d updates, some from the AUR", total) :
                     P_("%d update, from the AUR", "%d updates, from the AUR", total), total);
        }
        if (t->missing) {
            size_t n = strlen(what);
            if (n) {
                snprintf(what + n, sizeof what - n, "; ");
                n = strlen(what);
            }
            snprintf(what + n, sizeof what - n,
                     P_("%d declared to install", "%d declared to install", t->missing), t->missing);
        }
        if (t->rebuild) {
            size_t n = strlen(what);
            snprintf(what + n, sizeof what - n, n ? _("; rebuild: %s") : _("rebuild: %s"), t->why);
        }
        if (t->merge) { /* the app presets: configurations that follow them */
            char merged[160];
            size_t n = strlen(what);
            snprintf(merged, sizeof merged, P_("%d configuration follows its new preset",
                                               "%d configurations follow their new presets", t->merge), t->merge);
            snprintf(what + n, sizeof what - n, "%s%s", n ? "; " : "", merged);
        }
        if (t->note[0]) { /* first: the rest of the row may not fit */
            char rest[300];
            memcpy(rest, what, sizeof rest);
            snprintf(what, sizeof what, "%.200s%s%.290s", t->note, rest[0] ? "; " : "", rest);
        }
        if (!what[0]) {
            snprintf(what, sizeof what, "%s",
                     plan_failed ? _("unavailable (locachy-pkg plan failed)") :
                     checked[0] ? _("up to date") : _("not checked yet"));
            *dim = !plan_failed;
        }
        ui_pad(sbuf, sizeof sbuf, strcmp(t->state, "closed") == 0 ? "" : base_app_state_label(t->state), 8);
        snprintf(line, size, "[%c] %-12.12s %s %s", t->marked ? 'x' : ' ', t->name, sbuf, what);
    } else if (page == CONTAINERS) {
        struct container *c = &conts[i];
        char bbuf[96], bpad[96], cbuf[32], pbuf[96], ppad[96], bytes[32];
        ui_pad(sbuf, sizeof sbuf, base_app_state_label(c->state), 8);
        ui_pad(nbuf, sizeof nbuf, c->conf.network ? C_("row", "network") : "", 8);
        ui_pad(cbuf, sizeof cbuf, c->conf.host ? _("host") : c->conf.camera ? C_("row", "camera") : "", 7);
        snprintf(bbuf, sizeof bbuf, _("built %s"), ui_pad(bpad, sizeof bpad, c->built[0] ? c->built : _("never"), 19));
        pbuf[0] = '\0';
        if (c->conf.host) {
            snprintf(pbuf, sizeof pbuf, "%s", _("packages on the host"));
        } else if (c->built[0] || c->pkg_count) { /* what its build installed over the host's */
            text_human_size(c->pkg_bytes, bytes, sizeof bytes);
            snprintf(pbuf, sizeof pbuf, P_("%d package, %s", "%d packages, %s", c->pkg_count), c->pkg_count, bytes);
        }
        snprintf(line, size, "%-12.12s %s %s %s %s %s%s  %s %.200s", c->name, sbuf, nbuf, cbuf,
                 ui_pad(ppad, sizeof ppad, pbuf, 22), bbuf, c->prev ? _(" (previous kept)") : "", c->conf.package, c->conf.extras);
    } else {
        char vbuf[96], bytes[32];
        text_human_size(leaf_bytes[i], bytes, sizeof bytes);
        *dim = !leaf_versions[i][0];
        snprintf(line, size, "%-32.32s %s %10s", leaves[i],
                 ui_pad(vbuf, sizeof vbuf, leaf_versions[i][0] ? leaf_versions[i] : _("not installed"), 28),
                 leaf_versions[i][0] ? bytes : "");
    }
}

static void pane_put(int *r, int bottom, int col, const char *text, uint32_t color)
{
    if (*r < bottom) textsel_put(col, (*r)++, text, color, PANE);
}

/* Shared textsel_put_command wraps commands with " \" continuations. */

static int key_lines(int i, char *line, size_t lsize, char *origin, size_t osize)
{
    char fpr[96], pad[160];
    const char *src = wanted[i].fpr;
    size_t n = strlen(src), len = 0;
    for (size_t k = 0; k < n && len + 3 < sizeof fpr; k++) {
        if (k && k % 4 == 0) {
            fpr[len++] = ' ';
            if (k == n / 2) fpr[len++] = ' ';
        }
        fpr[len++] = src[k];
    }
    fpr[len] = '\0';
    ui_pad(pad, sizeof pad, wanted[i].name, 24);
    snprintf(line, lsize, "%s %s%s%s", pad, fpr, wanted[i].trusted ? "   " : "",
             wanted[i].trusted ? _("trusted now") : "");
    base_copy_z(origin, osize, wanted[i].origin);
    return ui_cells(pad) + 1;
}

/* What the keys pane says around the keys (shared between display and whole-pane copy). */
enum { KEYS_WAITING, KEYS_ALL_TRUSTED, KEYS_CHECK, KEYS_THEN };
static const char *const keys_says[] = {
    N_("Waiting for you: source signing keys to trust. None is trusted by itself."),
    N_("All of them are trusted now: g continues where it stopped."),
    N_("Check each with its upstream project; then run this in a terminal (sudo asks for your password):"),
    N_("Ctrl+C copies the command; once they are trusted, g continues where it stopped."),
};

#define CONT_ITEMS 10 /* the lines of a container's configuration and build in its details */

/* A details row has one source for display and whole-pane copy. Update
 * records are sparse, so use a cursor rather than indexing through matches. */
static const char *detail_next(int *i, char *line, size_t size, uint32_t *color, int copy)
{
    if (page == UPDATES && sel[page] < ntargets) {
        const char *target_name = targets[sel[page]].name;
        while (*i < nrows) {
            const struct row *w = &rows[(*i)++];
            if (!strcmp(w->target, target_name) && w->kind != PLAN_STATE) {
                *color = FG;
                if (w->kind == PLAN_NOTE) { snprintf(line, size, "%s", w->what); *color = WARN; }
                else if (w->kind == PLAN_MISSING) snprintf(line, size, _("install %-36.100s declared, not installed"), w->what);
                else if (w->kind == PLAN_LOCAL) snprintf(line, size, _("local %-30.100s %.200s (installed %.80s)"), w->what, w->new_, w->old);
                else if (w->kind == PLAN_REBUILD && (w->old[0] || w->new_[0])) snprintf(line, size, _("rebuild: %s (%s -> %s)"), w->what, w->old, w->new_);
                else if (w->kind == PLAN_REBUILD) snprintf(line, size, _("rebuild: %s"), w->what);
                else if (w->kind == PLAN_CATALOG) snprintf(line, size, "%.120s: %.40s -> %.7s", w->what, w->old, w->new_);
                else if (w->kind == PLAN_MERGE) snprintf(line, size, _("%s follows its new preset: %s"), w->what, w->old);
                else snprintf(line, size, "%-5s %-36s %s -> %s", w->kind_name, w->what, w->old, w->new_);
                return line;
            }
        }
    } else if (page == CONTAINERS && sel[page] < nconts) {
        const struct container *c = &conts[sel[page]];
        if (*i < CONT_ITEMS + 1 + (c->pkg_listed ? 1 + c->pkg_listed : 0)) {
            int row_i = (*i)++;
            char kbuf[48], vbuf[96], bytes[32];
            if (row_i < CONT_ITEMS) {
                /* TRANSLATORS: r is the r key; keep it. */
                const char *items[CONT_ITEMS][2] = {
                    { _("package"), c->conf.package }, { _("extras"), c->conf.extras },
                    { _("command"), c->conf.command }, { _("arguments"), c->conf.arguments },
                    { C_("detail", "network"), c->conf.network ? _("yes (locachy-net)") : _("no") },
                    { c->conf.host ? _("Access") : C_("detail", "camera"), c->conf.host ? _("real system and full home") :
                        c->conf.camera ? _("yes (the cameras, as they come and go)") : _("no") },
                    { c->conf.host ? _("devices") : _("directories"), c->conf.host ? _("by your permissions") : c->conf.directories },
                    { _("state"), base_app_state_label(c->state) }, { _("built"), c->built[0] ? c->built : _("never") },
                    { _("previous build"), c->prev ? _("kept (r rolls back to it)") : _("none") },
                };
                snprintf(line, size, "%s %s", ui_pad(kbuf, sizeof kbuf, items[row_i][0], 15), items[row_i][1]);
                *color = FG;
                return line;
            }
            text_human_size(c->pkg_bytes, bytes, sizeof bytes);
            if (row_i == CONT_ITEMS && c->conf.host) {
                snprintf(line, size, "%s", _("Its packages are on the host; their versions and sizes are on the Host page."));
                *color = DIM;
            } else if (row_i == CONT_ITEMS && !c->built[0] && !c->pkg_count) {
                snprintf(line, size, "%s", _("Not built yet: no build has installed anything"));
                *color = DIM;
            } else if (row_i == CONT_ITEMS && !c->pkg_count) {
                snprintf(line, size, "%s", _("Its build installed nothing: all its packages are the host's"));
                *color = DIM;
            } else if (row_i == CONT_ITEMS) {
                snprintf(line, size, P_("Its build installed %d package, %s; the rest is the host's",
                                        "Its build installed %d packages, %s; the rest is the host's", c->pkg_count),
                         c->pkg_count, bytes);
                *color = ACCENT_TEXT;
            } else if (row_i == CONT_ITEMS + 1) {
                snprintf(line, size, "%-32.32s %s %10s", _("Package"), ui_pad(vbuf, sizeof vbuf, _("Version"), 28), _("Size"));
                *color = DIM;
            } else {
                const struct cpkg *p = &cpkgs[c->pkg_first + row_i - CONT_ITEMS - 2];
                text_human_size(p->bytes, bytes, sizeof bytes);
                snprintf(line, size, "%-32.32s %s %10s", p->name, ui_pad(vbuf, sizeof vbuf, p->version, 28), bytes);
                *color = FG;
            }
            return line;
        }
    } else if (page == HOST) {
        if (!copy && status_failed) {
            *color = ERROR;
            if ((*i)++ == 0) return _("Could not read host package status (locachy-pkg status failed).");
        } else if (!nothers) {
            *color = DIM;
            if ((*i)++ == 0) return _("The system is as the manifest says.");
        } else if (*i < nothers) {
            const char *text = others[(*i)++];
            *color = !strncmp(text, "missing", 7) ? ERROR : FG;
            return text;
        }
    }
    return NULL;
}

enum pkg_action {
    PK_NONE, PK_CHECK, PK_MARK, PK_DETAILS, PK_APPLY, PK_SEARCH, PK_NEW, PK_EDIT,
    PK_BUILD, PK_ROLLBACK, PK_REMOVE, PK_HOST_ADD, PK_HOST_REMOVE, PK_HOST_SYNC,
    PK_SOURCE, PK_REBOOT, PK_PROVIDERS, PK_RESUME, PK_LOG, PK_COPY, PK_SELECT_ALL,
    PK_PAGE, PK_PREV_PAGE, PK_QUIT, PK_HELP, PK_SCROLL_UP, PK_SCROLL_DOWN,
};
enum { ON_UPDATES = 1 << UPDATES, ON_CONTAINERS = 1 << CONTAINERS, ON_HOST = 1 << HOST, ON_ALL = (1 << PAGES) - 1 };
/* TRANSLATORS: The part before the colon is the key name; keep it and ": ". */
static const struct pkg_command { int id, key; unsigned pages; const char *footer; } commands[] = {
    { PK_PROVIDERS, 'p', ON_ALL, N_("p: choose provider") }, { PK_RESUME, 'g', ON_ALL, N_("g: continue") },
    { PK_CHECK, 'c', ON_UPDATES, N_("c: check") }, { PK_MARK, ' ', ON_UPDATES, N_("Space: mark") },
    { PK_DETAILS, '\n', ON_UPDATES, N_("Enter: details") }, { PK_APPLY, 'a', ON_UPDATES, N_("a: apply the marked") },
    { PK_SEARCH, '/', ON_CONTAINERS, N_("/: search & install") }, { PK_NEW, 'n', ON_CONTAINERS, N_("n: new") },
    { PK_EDIT, '\n', ON_CONTAINERS, N_("Enter: edit") }, { PK_BUILD, 'b', ON_CONTAINERS, N_("b: build") },
    { PK_ROLLBACK, 'r', ON_CONTAINERS, N_("r: roll back") }, { PK_REMOVE, K_DEL, ON_CONTAINERS, N_("Delete: remove") },
    { PK_SEARCH, '/', ON_HOST, N_("/: search") }, { PK_HOST_ADD, 'i', ON_HOST, N_("i: add a package") },
    { PK_HOST_REMOVE, K_DEL, ON_HOST, N_("Delete: remove the selected one") },
    { PK_HOST_SYNC, 's', ON_HOST, N_("s: bring the system to the manifest") },
    { PK_SOURCE, 'u', ON_UPDATES, NULL }, { PK_REBOOT, 'R', ON_UPDATES, NULL },
    { PK_LOG, 'l', ON_ALL, N_("l: output/details") }, { PK_COPY, K_ACT_COPY, ON_ALL, N_("Ctrl+C: copy") },
    { PK_PAGE, '\t', ON_ALL, N_("Tab: page") }, { PK_QUIT, 'q' & 0x1F, ON_ALL, N_("Ctrl+Q: quit") },
    { PK_HELP, K_F1, ON_ALL, N_("F1: help") }, { PK_SELECT_ALL, K_ACT_SELECT_ALL, ON_ALL, NULL },
    { PK_SCROLL_UP, K_PGUP, ON_ALL, NULL }, { PK_SCROLL_DOWN, K_PGDN, ON_ALL, NULL },
};

/* F1's own keys (ui_help; every program's follow them). */
static const struct ui_help_line packages_keys[] = {
    { "Tab, Shift+Tab", N_("Next or previous page: Updates, Containers, Host") },
    { "Up, Down, PgUp, PgDn, Home, End", N_("Choose a row; PgUp and PgDn scroll the output or the details") },
    { "Enter", N_("Updates: the row's packages; Containers: edit it; a form: its value") },
    { "Space", N_("Updates: mark a row to apply") },
    { "c, a", N_("Updates: check again (on the network); apply the marked rows") },
    { "u", N_("Updates: update LOCachy source and updater alone (without checking repositories)") },
    { "R", N_("Updates: reboot the machine cleanly (waits for any running system job)") },
    { "n, b, r, Delete", N_("Containers: new, build, roll back, remove") },
    { "/, Ctrl+F", N_("Search and install (Containers, Host)") },
    { "i, Delete, s", N_("Host: add a package, remove the selected one, bring the system to the manifest") },
    { "p", N_("Choose and save an AUR dependency provider when a job asks") },
    { "g", N_("Continue a job that stopped for keys or provider choices") },
    { "Ctrl+C", N_("Copy what is selected, else the command or the notice") },
    { "Ctrl+A, Ctrl+C", N_("Select the whole output or details pane, then copy it") },
    { "l", N_("Show the output or the details") },
    { "Ctrl+A, Home, End", N_("In a line you type: select all, the start, the end") },
    { "y, n, Enter", N_("A question: y yes; n, Esc or Enter no") },
    { NULL, NULL },
};

/* F1 over the screen; Ctrl+Q or the window's close there quits. */
static void help_screen(void *arg)
{
    (void)arg;
    if (ui_help(_("Packages keys"), packages_keys) == ACT_QUIT) quit_asked = 1;
}

static int pkg_app_event(struct ui_app *app, enum ui_app_event ev, int index, int key, int mods,
                         const struct ui_pointer *ptr, void *arg);

static const char *pkg_tab_label(int i, char *buf, size_t size, void *arg)
{
    (void)arg;
    int count = *page_counts[i];
    if (i == UPDATES) {
        count = 0;
        for (int k = 0; k < ntargets; k++) count += targets[k].repo || targets[k].aur || targets[k].rebuild;
    }
    snprintf(buf, size, "%s (%d)", _(page_names[i]), count);
    return buf;
}

static void pkg_draw_header(struct ui_rect area, void *arg)
{
    (void)arg;
    char line[512], bytes[32];
    int cols = area.cols, r = area.row;
    if (page == UPDATES && area.row > 1) {
        int x = 1;
        for (int p = 0; p < PAGES; p++) {
            char tb[96];
            pkg_tab_label(p, tb, sizeof tb, NULL);
            x += ui_cells(tb) + 3;
        }
        if (plan_failed) snprintf(line, sizeof line, "%s", _("plan unavailable (locachy-pkg failed)"));
        /* TRANSLATORS: c is the c key; keep it. */
        else snprintf(line, sizeof line, _("checked %s"), checked[0] ? checked : _("never (c checks)"));
        screen_text(x + 2, 1, line, plan_failed ? ERROR : DIM, theme_rgb(THEME_PANEL, 0x203048));
    }
    if (status_failed || installed < 0)
        base_copy_z(line, sizeof line, status_failed ? _("Installed: unknown (locachy-pkg status failed)")
                                                     : _("Installed: unknown (locachy-pkg status gave nothing)"));
    else {
        text_human_size(installed_bytes, bytes, sizeof bytes);
        snprintf(line, sizeof line, P_("Installed: %lld package, %s   %d declared, %s with what they need, "
                                       "%lld foreign (AUR, LOCachy)   drift %d, missing %d",
                                       "Installed: %lld packages, %s   %d declared, %s with what they need, "
                                       "%lld foreign (AUR, LOCachy)   drift %d, missing %d", installed),
                 installed, bytes, nleaves, closure[0] ? closure : "?", foreign, ndrift, nmissing);
    }
    screen_text(1, r++, line, status_failed || installed < 0 ? ERROR : FG, BG);
    if (page == HOST && r < area.row + area.rows) {
        char vbuf[96], hbuf[160];
        snprintf(hbuf, sizeof hbuf, "%-32.32s %s %10s", _("Declared package"),
                 ui_pad(vbuf, sizeof vbuf, _("Version"), 28), _("Size"));
        screen_text(2, r++, hbuf, DIM, BG);
    } else if (page == UPDATES && r + 1 < area.row + area.rows) {
        char fit[512];
        /* TRANSLATORS: u is the u key; keep it and ": ". */
        const char *upd_btn = _("u: update source");
        int btn_w = ui_cells(upd_btn) + 2;
        int src_w = cols > btn_w + 5 ? cols - btn_w - 5 : (cols > 3 ? cols - 3 : 1);
        ui_fit(fit, sizeof fit, source_line, src_w, 0);
        screen_text(2, r, fit, DIM, BG);
        if (cols > btn_w + 5) ui_button(cols - btn_w - 1, r, upd_btn, HIT_KEY + 'u');
        r++;
        ui_fit(fit, sizeof fit, apps_line, cols > 3 ? cols - 3 : 1, 0);
        screen_text(2, r++, fit, apps_missing ? WARN : DIM, BG);
        if (update_line[0] && r < area.row + area.rows) {
            ui_fit(fit, sizeof fit, update_line, cols > 3 ? cols - 3 : 1, 0);
            screen_text(2, r++, fit, update_failed ? ERROR : WARN, BG);
        }
    }
}

static struct ui_pane pkg_pane;
static char lower_title[700];

static void pkg_draw_row(int i, struct ui_rect area, int selected, int focused, void *arg)
{
    (void)focused; (void)arg;
    int dim;
    char line[600];
    row_text(i, line, sizeof line, &dim);
    if (selected) screen_fill(area.col, area.row, area.cols, 1, ACCENT);
    screen_text(area.col + 2, area.row, line, selected ? ON_ACCENT : dim ? DIM : FG, selected ? ACCENT : BG);
}

static int pkg_tick(struct ui_app *, void *);
static int pkg_wake(struct ui_app *, enum ui_wake_reason, const struct pollfd *, size_t, void *);
static int pkg_input(struct ui_app *, const struct ui_input *, void *);

static void pkg_sync(struct ui_app *, void *);
static void pkg_post_paint(struct ui_app *, void *);

static struct ui_app main_app = {
    .tab_count = PAGES, .tab_label = pkg_tab_label,
    .draw_header = pkg_draw_header, .draw_row = pkg_draw_row,
    .focus = UI_FOCUS_LIST, .reserve_notice = 1,
    .pane = &pkg_pane, .pane_visible = 1, .pane_title = lower_title,
    .notice_buf = &pkg_notice,
    .on_event = pkg_app_event, .on_tick = pkg_tick, .on_wake = pkg_wake, .on_input = pkg_input,
    .on_sync = pkg_sync, .post_paint = pkg_post_paint,
};

static void pkg_sync(struct ui_app *app, void *arg)
{
    (void)arg;
    app->bar_title = _("packages");
    app->help = (struct ui_help_spec){ _("Packages keys"), packages_keys };
    app->tab_sel = page;
    app->header_rows = page == UPDATES ? 3 + !!update_line[0] : page == HOST ? 2 : 1;
    app->list_count = *page_counts[page];
    app->list_sel = sel[page] = base_clamp(sel[page], 0, app->list_count > 0 ? app->list_count - 1 : 0);
    app->empty_msg = page == CONTAINERS ? _("No container yet: n makes one.") : _("(nothing)");
    app->timeout_ms = job_watch.id ? 500 : 2000;
    /* Keep the lower pane at the same midpoint across pages with different headers. */
    int rows_n = screen_rows(), avail = rows_n - 4 - app->header_rows, lower = (rows_n - 5) / 2;
    app->pane_pct = avail >= 5 ? (100 * lower + avail - 1) / avail : 50;
    pkg_pane.bg = PANE;
    lower_title[0] = '\0';
    if ((job_watch.id || show_log) && job_output.lines) {
        pkg_pane.top = (int)job_output.top;
        pkg_pane.area.rows = log_visible_rows;
        ui_app_sync_log_pane(app, &job_output, job_log, lower_title);
        pkg_pane.line = NULL; /* colored rows are drawn into the final rect below */
    }
}

static void pkg_post_paint(struct ui_app *app, void *arg)
{
    (void)arg;
    const struct ui_app_layout *l = &app->layout;
    struct ui_rect area = l->pane;
    int log = job_watch.id || show_log;
    int pinned = !job_watch.id && show_log && (nwanted || pending_prov.count);
    textsel_frame();
    if (pinned && area.rows > 0) {
        char line[600];
        int r = area.row, bottom = r + area.rows, cols = area.cols;
        if (nwanted) {
            char origin[600], *command;
            int cmd = aur_key_command(wanted, nwanted, BUILD_TOOL, 1, &command), error = errno;
            pane_put(&r, bottom, 2, _(keys_says[KEYS_WAITING]), WARN);
            int cmd_rows = command && command[0] ? textsel_put_command(4, 6, 0, -1, cols, command, ACCENT_TEXT, PANE) : 0;
            int keys_bottom = bottom - (cmd_rows ? cmd_rows + 2 : 1) > r ? bottom - (cmd_rows ? cmd_rows + 2 : 1) : r;
            int shown_keys = 0;
            for (int i = 0; i < nwanted && r < keys_bottom; i++) {
                if (i < nwanted - 1 && r + 1 >= keys_bottom) break;
                int at = key_lines(i, line, sizeof line, origin, sizeof origin);
                pane_put(&r, keys_bottom, 4, line, wanted[i].trusted ? DIM : FG);
                shown_keys++;
                int col = 4 + at, width = cols - col - 1 > 8 ? cols - col - 1 : 8;
                int origin_bottom = i < nwanted - 1 ? keys_bottom - 1 : keys_bottom;
                for (const char *t = origin; *t && r < origin_bottom;) {
                    size_t cut = ui_cut(t, width, sizeof line - 1);
                    if (!cut) break;
                    snprintf(line, sizeof line, "%.*s", (int)cut, t);
                    pane_put(&r, origin_bottom, col, line, DIM);
                    t += cut;
                }
            }
            if (shown_keys < nwanted && r < keys_bottom) {
                snprintf(line, sizeof line, _("... and %d more (all %d keys are in the command below)"),
                         nwanted - shown_keys, nwanted);
                pane_put(&r, keys_bottom, 4, line, DIM);
            }
            if (cmd < 0) {
                snprintf(line, sizeof line, _("Cannot format the trust command: %s"), strerror(error));
                pane_put(&r, bottom, 2, line, ERROR);
            } else if (!cmd) pane_put(&r, bottom, 2, _(keys_says[KEYS_ALL_TRUSTED]), ACCENT_TEXT);
            else {
                pane_put(&r, bottom, 2, _(keys_says[KEYS_CHECK]), FG);
                r = textsel_put_command(4, 6, r, bottom, cols, command, ACCENT_TEXT, PANE);
                pane_put(&r, bottom, 2, _(keys_says[KEYS_THEN]), DIM);
            }
            free(command);
        } else {
            int unresolved = aur_prov_unresolved(&pending_prov), tail = 1, shown_prov = 0;
            char cmd[256] = "";
            if (unresolved > 0) {
                aur_prov_command(&pending_prov, BUILD_TOOL, cmd, sizeof cmd);
                tail = 1 + textsel_put_command(4, 6, 0, -1, cols, cmd, ACCENT_TEXT, PANE);
            }
            snprintf(line, sizeof line, _("Multiple AUR packages can satisfy a dependency. Choose one for each below (saved to %s):"),
                     AUR_PROVIDERS_FILE);
            pane_put(&r, bottom, 2, line, WARN);
            int prov_bottom = bottom - tail > r ? bottom - tail : r;
            for (int i = 0; i < pending_prov.count && r < prov_bottom; i++) {
                if (i < pending_prov.count - 1 && r + 1 >= prov_bottom) break;
                const struct aur_prov_need *p = &pending_prov.items[i];
                ui_aur_provider_format(p, line, sizeof line);
                pane_put(&r, prov_bottom, 4, line, p->chosen[0] ? DIM : FG);
                ui_hit(0, r - 1, cols, 1, HIT_PROV_BASE + i);
                shown_prov++;
            }
            if (shown_prov < pending_prov.count && r < prov_bottom) {
                snprintf(line, sizeof line, _("... and %d more (press p to choose all)"), pending_prov.count - shown_prov);
                pane_put(&r, prov_bottom, 4, line, DIM);
            }
            if (!unresolved)
                /* TRANSLATORS: g is the g key; keep it. */
                pane_put(&r, bottom, 2, _("All providers chosen: g continues."), ACCENT_TEXT);
            else {
                /* TRANSLATORS: p is the p key; keep it. */
                pane_put(&r, bottom, 2, _("Click a row or press p to choose and save provider(s) (or run in a terminal):"), DIM);
                r = textsel_put_command(4, 6, r, bottom, cols, cmd, ACCENT_TEXT, PANE);
            }
        }
        area.rows -= r - area.row;
        area.row = r;
    }
    int has_copy = 0;
    if (log) {
        int total = (int)(job_output.count + !!job_output.used);
        log_visible_rows = base_clamp(area.rows, 0, 64);
        log_max_scroll = total > log_visible_rows ? total - log_visible_rows : 0;
        log_from = base_clamp(log_from, 0, log_max_scroll);
        int last = total - log_from, first = last > log_visible_rows ? last - log_visible_rows : 0;
        pkg_pane.top = first;
        pkg_pane.nlines = last;
        job_output.top = (size_t)(first == total && total > 0 ? total - 1 : first);
        const char *how = job_watch.id ? jobs_state_label(job_state[0] ? job_state : "running") :
                          nwanted || pending_prov.count ? _("stopped") : job_result == 0 ? _("done") :
                          job_result == 1 ? _("failed") : job_result == 2 ? _("ended") : "";
        char where[64] = "";
        if (first < last && log_visible_rows) snprintf(where, sizeof where, _("lines %d-%d of %d"), first + 1, last, total);
        /* TRANSLATORS: PgUp/PgDn and l are key names; keep them. */
        int len = snprintf(lower_title, sizeof lower_title, _("Output: %s%s%s%s   %s   PgUp/PgDn: scroll   l: %s"),
                           job_watch.id || job_result >= 0 ? job_label : total ? _("the last job") : _("no job yet"),
                           how[0] ? " (" : "", how, how[0] ? ")" : "", where,
                           page == HOST ? _("the manifest") : _("details"));
        has_copy = total && len >= 0;
    } else {
        int n = 0;
        char name[64] = "";
        if (page == HOST) {
            snprintf(lower_title, sizeof lower_title,
                     P_("%s: %d declared, %s installed with what they need   l: output",
                        "%s: %d declared, %s installed with what they need   l: output", nleaves),
                     MANIFEST, nleaves, closure[0] ? closure : "?");
            n = status_failed || !nothers ? 1 : nothers;
        } else if (page == UPDATES && sel[page] < ntargets) {
            base_copy_z(name, sizeof name, targets[sel[page]].name);
            for (int i = 0; i < nrows; i++) n += !strcmp(rows[i].target, name) && rows[i].kind != PLAN_STATE;
        } else if (page == CONTAINERS && sel[page] < nconts) {
            const struct container *c = &conts[sel[page]];
            base_copy_z(name, sizeof name, c->name);
            n = CONT_ITEMS + 1 + (c->pkg_listed ? 1 + c->pkg_listed : 0);
        }
        if (name[0]) snprintf(lower_title, sizeof lower_title, _("Details: %s   l: output"), name);
        else if (page != HOST) snprintf(lower_title, sizeof lower_title, "%s",
                                        page == CONTAINERS ? _("Details") : _("Details: nothing selected"));
        if (page == CONTAINERS && strcmp(details_name, name)) {
            base_copy_z(details_name, sizeof details_name, name);
            details_from = 0;
        }
        details_total = n;
        details_rows = area.rows;
        int max = n > details_rows ? n - details_rows : 0;
        pkg_pane.nlines = n;
        pkg_pane.top = page == CONTAINERS ? (details_from = base_clamp(details_from, 0, max)) : 0;
        if (page == CONTAINERS && max && details_rows > 0) {
            size_t len = strlen(lower_title);
            char where[64];
            snprintf(where, sizeof where, _("lines %d-%d of %d"), details_from + 1, details_from + details_rows, n);
            /* TRANSLATORS: PgUp/PgDn are key names; keep them. */
            snprintf(lower_title + len, sizeof lower_title - len, "   %s   %s", where, _("PgUp/PgDn: scroll"));
        }
        has_copy = n != 0;
    }
    if (has_copy) {
        size_t len = strlen(lower_title);
        snprintf(lower_title + len, sizeof lower_title - len, "   %s", _("Ctrl+A, Ctrl+C: copy all"));
    }
    int cursor = page == UPDATES ? 0 : pkg_pane.top;
    for (int i = 0; i < area.rows && i < pkg_pane.nlines - pkg_pane.top; i++) {
        char line[512];
        uint32_t color = FG;
        const char *text = log ? ui_log_line(&job_output, (size_t)(pkg_pane.top + i), NULL) :
                                 detail_next(&cursor, line, sizeof line, &color, 0);
        if (!text || !text[0]) continue;
        if (log) color = (!strncmp(text, "==>", 3) || !strncmp(text, "::", 2)) ? ACCENT_TEXT :
                         (strcasestr(text, "error") || strcasestr(text, "failed") || strcasestr(text, "fatal")) ? ERROR :
                         strcasestr(text, "warning") ? WARN : FG;
        textsel_put_fit(area.col + 2, area.row + i, text, area.cols - 2, 0, color, PANE);
    }
    if (l->pane_bar.rows > 0) {
        struct ui_rect bar = l->pane_bar;
        uint32_t bg = theme_rgb(THEME_PANEL, 0x203048);
        if (pinned) screen_fill(bar.col, bar.row, bar.cols, 1, bg);
        textsel_put_fit(bar.col + 1, bar.row, lower_title, bar.cols - 2, 0, ACCENT_TEXT, bg);
    }
    /* The package actions precede the selectable status, retaining their historical hit IDs. */
    if (l->notice.rows > 0) {
        int x = 1, r = l->notice.row;
        screen_fill(0, r, l->cols, 1, BG);
        for (size_t i = 0; i < sizeof commands / sizeof *commands; i++) {
            const struct pkg_command *cmd = &commands[i];
            if (!cmd->footer || !(cmd->pages & (1u << page))) continue;
            if (cmd->id == PK_PROVIDERS && (job_watch.id || !pending_prov.count)) continue;
            if (cmd->id == PK_RESUME && (job_watch.id || !(nwanted || pending_prov.count))) continue;
            x = ui_button(x, r, _(cmd->footer), HIT_KEY + cmd->key);
        }
    }
    if (l->footer.rows > 0) {
        screen_fill(0, l->footer.row, l->cols, 1, BG);
        textsel_put_fit(1, l->footer.row, pkg_notice.text, l->cols - 2, 0,
                      pkg_notice.role == THEME_ERROR ? ERROR : ACCENT_TEXT, BG);
    }
    textsel_draw(ON_ACCENT, ACCENT);
}

/* Modal helpers using base/ui-form.c primitives. */
static struct form *active_form; /* the container form open, if any */
static void modal_underlay(void *arg);

/* A line typed at the bottom, starting as text, over the container form when
 * one is open, else over the main screen: 1 with Enter, 0 with Esc (or
 * Ctrl+Q, the window's close: quit_asked). */
static int prompt(const char *label, char *text, size_t size)
{
    int result = ui_prompt_ask(&(struct ui_prompt){
        .on_help = help_screen, .modal = { .underlay = modal_underlay }, .quit_flag = &quit_asked,
    }, label, text, size, UI_LINE_NO_QUOTE);
    if (!active_form && !quit_asked) ui_app_draw(&main_app); /* Dismiss the overlay and restore its covered hit map. */
    return result == 1;
}

/* question, answered: y is yes; n, Esc and Enter are no; other keys (home's,
 * Alt+y) are none, it waits. 0 also with Ctrl+Q or the window's close
 * (quit_asked). */
static int yes(const char *question)
{
    char line[560];
    snprintf(line, sizeof line, "%s [y/N]", question);
    return ui_ask_yes_run(&(struct ui_yes_spec){
        .title = line, .on_help = help_screen, .quit_flag = &quit_asked,
        .modal = { .underlay = modal_underlay },
    }) == 1;
}

/* Return the picked item, or -1 on dismissal. */
static int choose(const char *title, char items[][320], int n)
{
    const char *labels[64];
    if (n < 0 || (size_t)n > sizeof labels / sizeof *labels) return -1;
    for (int i = 0; i < n; i++) labels[i] = items[i];
    int at = ui_pick_strings(&(struct ui_pick){
        .bar_title = _("packages"),
        .footer = _("Up/Down or the wheel   Enter or a double click: choose   Esc: back"),
        .show_back = 1, .on_help = help_screen,
    }, title, labels, n, -1);
    if (at == UI_FORM_QUIT) { quit_asked = 1; return -1; }
    return at;
}

/* A preset: its name and its file (DIR/NAME.conf). */
struct preset {
    char name[64], path[400];
};

struct preset_list { struct preset *p; int n, max; };

/* Keep the earlier catalog's recipe when both declare the same name. A
 * recipe may ask for real system access, granted only when saved. */
static int add_preset(const char *name, const char *path, void *arg)
{
    struct preset_list *list = arg;
    if (list->n == list->max) return 1;
    for (int i = 0; i < list->n; i++) if (!strcmp(list->p[i].name, name)) return 0;
    struct preset *p = &list->p[list->n];
    if (strlen(path) >= sizeof p->path) return 0;
    snprintf(p->name, sizeof p->name, "%s", name);
    snprintf(p->path, sizeof p->path, "%s", path);
    return ++list->n == list->max;
}

/* ---- A container's form: what it is made of, a line each ---- */

#define MAX_PKGS 32
#define MAX_DIRS 16
#define CONF_SNAPSHOT_MAX 16384 /* a configuration's bytes, as a preset's at most */

struct pkg_info { /* a line of locachy-pkg info */
    char name[128], kind[12], repo[40], version[80], description[200], host[80];
};

struct form {
    int is_new, built, changed, tor_mode;
    struct base_container_conf config;
    struct preset preset; /* the preset it was filled from (empty: none) */
    char name[64];
    char dirs[MAX_DIRS][256];
    int ndirs;
    struct pkg_info info[MAX_PKGS];
    int ninfo;
    int button; /* initial action choice for seed (B_SAVE / B_BUILD / B_CANCEL) */
    char header[448]; /* banner info[0], updated whenever name changes */
    /* The configuration as the form was filled from it: Save writes only
     * over these bytes. snapshot_state: 1 these, 0 none there, -1 unread. */
    char snapshot[CONF_SNAPSHOT_MAX];
    size_t snapshot_len;
    int snapshot_state, snapshot_host, snapshot_own_tor;
};

enum { B_SAVE, B_BUILD, B_CANCEL, BUTTONS };

/* Stable ui_field.id encoding: (field_kind << 8) | index (always nonzero). */
enum field { F_PRESET = 1, F_NAME, F_PACKAGE, F_EXTRAS, F_OPTIONAL, F_COMMAND, F_ARGUMENTS, F_NETWORK, F_TOR, F_TOR_PORT,
             F_CAMERA, F_DIRS, F_ACCESS, F_ALWAYS, F_SAVE, F_BUILD, F_CANCEL };
static inline int FID(enum field field, int index) { return ((int)field << 8) | (index & 0xFF); }

static int pkg_form_fmt(const struct ui_field *, char *, size_t, void *);
static int pkg_form_accept(const struct ui_field *, const char *, void *);
static const struct ui_field_ops form_ops = { .format = pkg_form_fmt, .accept = pkg_form_accept };
static const char *const tor_modes[] = { N_("no"), N_("full-system Tor only"), N_("full-system Tor, or its own Tor") };
static const struct ui_field_spec form_specs[] = {
    [F_PRESET] = { .kind = UI_FIELD_ACTION, .label = N_("Preset"), .ops = &form_ops },
    [F_NAME] = { .kind = UI_FIELD_TEXT, .label = N_("Name"), .ops = &form_ops,
                 .offset = offsetof(struct form, name), .size = sizeof ((struct form *)0)->name },
    [F_PACKAGE] = { .kind = UI_FIELD_TEXT, .label = N_("Package"), .ops = &form_ops,
                    .offset = offsetof(struct form, config.package), .size = sizeof ((struct form *)0)->config.package },
    [F_EXTRAS] = { .kind = UI_FIELD_TEXT, .label = N_("Extras"), .ops = &form_ops,
                   .offset = offsetof(struct form, config.extras), .size = sizeof ((struct form *)0)->config.extras },
    [F_OPTIONAL] = { .kind = UI_FIELD_ACTION, .label = N_("Optional"), .ops = &form_ops },
    [F_COMMAND] = { .kind = UI_FIELD_TEXT, .label = N_("Command"), .ops = &form_ops,
                     .offset = offsetof(struct form, config.command), .size = sizeof ((struct form *)0)->config.command },
    [F_ARGUMENTS] = { .kind = UI_FIELD_TEXT, .label = N_("Arguments"), .ops = &form_ops,
                       .hint = N_("separated by spaces; a file or URL it opens goes after them"),
                       .offset = offsetof(struct form, config.arguments), .size = sizeof ((struct form *)0)->config.arguments },
    [F_NETWORK] = { .kind = UI_FIELD_TOGGLE, .label = N_("Network"), .ops = &form_ops,
                     .hint = N_("Enter: switch"),
                     .offset = offsetof(struct form, config.network), .size = sizeof(int) },
    [F_TOR] = { .kind = UI_FIELD_CHOICE, .label = N_("Tor"), .ops = &form_ops,
                 .offset = offsetof(struct form, tor_mode), .size = sizeof(int),
                 .options = tor_modes, .noptions = sizeof tor_modes / sizeof *tor_modes },
    [F_TOR_PORT] = { .kind = UI_FIELD_TEXT, .label = N_("Tor port"), .ops = &form_ops,
                      .offset = offsetof(struct form, config.tor_port), .size = sizeof ((struct form *)0)->config.tor_port },
    [F_CAMERA] = { .kind = UI_FIELD_TOGGLE, .label = N_("Camera"), .ops = &form_ops,
                    .hint = N_("Enter: switch; the cameras (video calls), as they come and go; sound it has always"),
                    .offset = offsetof(struct form, config.camera), .size = sizeof(int) },
    [F_DIRS] = { .kind = UI_FIELD_ACTION, .label = N_("Directories"), .ops = &form_ops },
    [F_ACCESS] = { .kind = UI_FIELD_TOGGLE, .label = N_("Access"), .ops = &form_ops,
                     .offset = offsetof(struct form, config.host), .size = sizeof(int) },
    [F_ALWAYS] = { .kind = UI_FIELD_STATIC, .label = N_("Always"), .flags = UI_FIELD_READONLY, .ops = &form_ops },
    [F_SAVE] = { .kind = UI_FIELD_SUBMIT, .label = N_("Save") },
    [F_BUILD] = { .kind = UI_FIELD_SUBMIT, .label = N_("Save and build") },
    [F_CANCEL] = { .kind = UI_FIELD_SUBMIT, .label = N_("Cancel") },
};

/* The i-th word of s (separated by spaces) into out; 0 if it has fewer. */
static int nth_word(const char *s, int i, char *out, size_t size)
{
    for (;;) {
        s += strspn(s, " ");
        size_t len = strcspn(s, " ");
        if (len == 0) return 0;
        if (i-- == 0) {
            snprintf(out, size, "%.*s", (int)len, s);
            return 1;
        }
        s += len;
    }
}

/* Check whether word is in space-separated extras (toggle 0), or toggle it in
 * or out of extras (toggle 1: 1 added, 0 removed, -1 full). */
static int extra_toggle(char *extras, size_t size, const char *word, int toggle)
{
    char cur[128], out[512] = "";
    size_t len = 0;
    int found = 0, count = 0;
    for (int i = 0; nth_word(extras, i, cur, sizeof cur); i++) {
        count++;
        if (strcmp(cur, word) == 0) { found = 1; continue; }
        if (toggle) len += (size_t)snprintf(out + len, sizeof out - len, "%s%s", len ? " " : "", cur);
    }
    if (!toggle) return found;
    if (!found) {
        if (count >= MAX_PKGS - 1 || len + (len ? 1 : 0) + strlen(word) >= size || len + (len ? 1 : 0) + strlen(word) >= sizeof out)
            return -1;
        snprintf(out + len, sizeof out - len, "%s%s", len ? " " : "", word);
    }
    base_copy_z(extras, size, out);
    return !found;
}

/* Package names separated by spaces, max of them at most: letters, digits,
 * @ . _ + - (not first: no option), which makes them safe in a command line. */
static int valid_packages(const char *s, int max)
{
    int words = 0;
    for (const char *p = s; *p; p++) {
        int starts = *p != ' ' && (p == s || p[-1] == ' ');
        if (*p != ' ' && !isalnum((unsigned char)*p) && !strchr("@._+-", *p)) return 0;
        if (starts && (*p == '-' || *p == '.')) return 0;
        words += starts;
    }
    return words <= max;
}

static int form_load_conf(const char *path, struct form *f)
{
    struct base_container_conf cfg = f->config;
    if (base_container_conf_read(path, &cfg) < 0) return -1;
    f->config = cfg;
    if (cfg.directories_found) {
        f->ndirs = 0;
        for (const char *s = cfg.directories; *s && f->ndirs < MAX_DIRS;) {
            size_t len = strcspn(s, ":");
            if (len > 0 && len < sizeof f->dirs[0])
                snprintf(f->dirs[f->ndirs++], sizeof f->dirs[0], "%.*s", (int)len, s);
            s += len + (s[len] == ':');
        }
    }
    return 0;
}

static void modal_underlay(void *arg)
{
    (void)arg;
    if (!active_form) { ui_app_underlay(&main_app); return; }
    screen_fill(0, 0, screen_cols(), screen_rows(), BG);
    screen_bar(_("packages"), NULL);
    screen_text(2, 2, active_form->header, FG, theme_rgb(THEME_SELECTION, 0x203448));
}

/* Where its package and extras are, as they are now (locachy-pkg info: the
 * AUR is asked on the network, which may take a while). */
static void form_lookup(struct form *f)
{
    char names[sizeof f->config.package + sizeof f->config.extras + sizeof f->config.optional], *w[6], *out = NULL, *save = NULL;
    char *argv[MAX_PKGS + 3] = { PKG, "info" };
    f->ninfo = 0;
    if (!f->config.package[0] && !f->config.extras[0] && !f->config.optional[0]) return;
    if (!valid_packages(f->config.package, 1) || !valid_packages(f->config.extras, MAX_PKGS - 1) ||
        !valid_packages(f->config.optional, MAX_PKGS - 1)) {
        say_notice(1, "%s", _("Its packages are not package names: not looked up."));
        return;
    }
    say_notice(0, _("Looking up %s %s in the repositories and the AUR..."), f->config.package, f->config.extras);
    int argc = 2;
    snprintf(names, sizeof names, "%s %s %s", f->config.package, f->config.extras, f->config.optional);
    for (char *tok = strtok_r(names, " ", &save); tok && argc < MAX_PKGS + 2; tok = strtok_r(NULL, " ", &save)) {
        int dup = 0;
        for (int i = 2; i < argc; i++) dup |= strcmp(argv[i], tok) == 0;
        if (!dup) argv[argc++] = tok;
    }
    argv[argc] = NULL;
    if (argc == 2) { say_notice(0, "%s", ""); return; }
    if (run_capture_env(argv, NULL, &out) != 0) {
        free(out);
        say_notice(1, "%s", _("Package lookup failed (locachy-pkg info failed)."));
        return;
    }
    for (char *cur = out; cur && *cur && f->ninfo < MAX_PKGS;) {
        int k = base_tsv_next(&cur, w, 6);
        if (k < 2) continue;
        struct pkg_info *p = &f->info[f->ninfo++];
        base_copy_z(p->name, sizeof p->name, w[0]);
        base_copy_z(p->kind, sizeof p->kind, w[1]);
        base_copy_z(p->repo, sizeof p->repo, k > 2 ? w[2] : "");
        base_copy_z(p->version, sizeof p->version, k > 3 ? w[3] : "");
        base_copy_z(p->description, sizeof p->description, k > 4 ? w[4] : "");
        base_copy_z(p->host, sizeof p->host, k > 5 ? w[5] : "");
    }
    free(out);
    say_notice(0, "%s", "");
    for (int i = 0; i < f->ninfo; i++)
        if (!strcmp(f->info[i].kind, "none")) say_notice(1, _("Neither the repositories nor the AUR have %s."), f->info[i].name);
}

/* Why path cannot be one of a container's directories (as locachy-app
 * refuses it when it starts) into why: 1; 0 if it can. */
static int directory_refused(const char *path, char *why, size_t size)
{
    char home_[256], dirs_[256], real[PATH_MAX], word[64];
    open_user_dirs(home_, sizeof home_, dirs_, sizeof dirs_);
    size_t hlen = strlen(home_);
    if (!home_[0] || strncmp(path, home_, hlen) != 0 || path[hlen] != '/' || !path[hlen + 1]) {
        snprintf(why, size, _("%.200s is not in your home (%.60s)."), path, home_);
        return 1;
    }
    if (strpbrk(path, ":\"")) {
        snprintf(why, size, _("%.200s has a : or a \" in its path."), path);
        return 1;
    }
    if (!realpath(path, real) || strcmp(real, path) != 0) {
        snprintf(why, size, _("%.200s goes through a link."), path);
        return 1;
    }
    const char *rel = path + hlen + 1;
    size_t len = strcspn(rel, "/");
    for (int i = 0; nth_word(dirs_, i, word, sizeof word); i++) {
        if (strlen(word) == len && strncmp(rel, word, len) == 0) {
            snprintf(why, size, strcmp(word, "Drives") == 0 ?
                     _("%.200s is in %s, which every container has already (as a whole: a drive in it could not be ejected).") :
                     _("%.200s is in %s, which every container has already."), rel, word);
            return 1;
        }
    }
    return 0;
}

/* What each grant allows, said before it is given (grant). */
static const char *const host_details[] = {
    N_("Packages will be installed on the real system."),
    N_("It can read and change your full home and system files as you."),
    N_("It can run terminal commands; sudo still requires authentication."),
    N_("Home still starts, freezes, resumes and stops its whole process tree."),
    NULL,
};
static const char *const own_tor_details[] = {
    N_("While full-system Tor is off, it may run its own Tor, each time only after a warning you confirm."),
    N_("Its own Tor runs without the host Tor firewall: nothing on the host keeps the app to Tor then."),
    N_("It is told its own SOCKS port, the form's Tor port, never full-system Tor's 9050."),
    N_("While full-system Tor is on, it uses only full-system Tor, as every app with Tor does."),
    NULL,
};

static int grant(const char *title, const char *const details[])
{
    char body[2048];
    int width = screen_cols() > 10 ? screen_cols() - 6 : 20;
    size_t pos = 0;
    for (size_t i = 0; details[i] && pos + 2 < sizeof body; i++) {
        for (const char *text = _(details[i]); *text && pos + 2 < sizeof body;) {
            size_t advance, n = ui_wrap_cut(text, width, sizeof body - pos - 2, &advance);
            memcpy(body + pos, text, n);
            pos += n;
            body[pos++] = '\n';
            text += advance;
        }
        if (details[i + 1] && pos + 2 < sizeof body) body[pos++] = '\n';
    }
    body[pos] = '\0';
    return ui_ask_yes_run(&(struct ui_yes_spec){
        .bar_title = _("packages"), .title = title, .text = body,
        .footer = _("Y: allow and save   N, Esc or Enter: cancel without saving"),
        .on_help = help_screen, .quit_flag = &quit_asked,
    }) == 1;
}

/* The bytes of a configuration (a regular file, not a link) into buf: 0, or
 * -1 (errno ENOENT: not there; EFBIG: more than size). */
static int read_conf_bytes(const char *path, char *buf, size_t size, size_t *len)
{
    *len = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    ssize_t n = base_read_regular_fd(fd, buf, size);
    int saved = errno;
    close(fd);
    if (n < 0) { errno = saved; return -1; }
    *len = (size_t)n;
    return 0;
}

static int pkg_form_fmt(const struct ui_field *field, char *buf, size_t size, void *arg)
{
    const struct form *f = arg;
    enum field fld = (enum field)(field->id >> 8);
    int fi = (field->id & 0xFF), role = THEME_DIM;
    char value[600] = "", info[600] = "", lpad[64], vcut[256], vpad[256], home_[256], dirs_[256], word[128];
    if (field->text) base_copy_z(value, sizeof value, *field->text ? field->text : _("(none)"));
    if (field->spec->hint) base_copy_z(info, sizeof info, _(field->spec->hint));
    switch (fld) {
    case F_PRESET:
        snprintf(value, sizeof value, "%s", f->preset.name[0] ? f->preset.name : _("(none)"));
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(info, sizeof info, "%s", _("Enter: choose one; it fills the lines below"));
        break;
    case F_NAME:
        snprintf(info, sizeof info, "%s", f->is_new ? _("letters, digits, . _ - (from a letter or digit)") : _("fixed once made"));
        break;
    case F_PACKAGE:
    case F_EXTRAS:
    case F_OPTIONAL: {
        const char *name = "";
        if (fld == F_PACKAGE) name = f->config.package;
        else if (fld == F_OPTIONAL) name = nth_word(f->config.optional, fi, word, sizeof word) ? word : "";
        else for (int i = 0, seen = 0; nth_word(f->config.extras, i, word, sizeof word); i++)
                 if (!extra_toggle((char *)f->config.optional, 0, word, 0) && seen++ == fi) { name = word; break; }
        if (fld == F_OPTIONAL)
            snprintf(value, sizeof value, "[%c] %s",
                     extra_toggle((char *)f->config.extras, 0, name, 0) ? 'x' : ' ', name);
        else
            base_copy_z(value, sizeof value, name[0] ? name : _("(none)"));
        if (!name[0]) {
            base_copy_z(info, sizeof info, fld == F_PACKAGE ? _("its program's: from the repositories or the AUR")
                                                           : _("more packages, separated by spaces"));
            break;
        }
        const struct pkg_info *p = NULL;
        for (int i = 0; i < f->ninfo && !p; i++)
            if (!strcmp(f->info[i].name, name)) p = &f->info[i];
        if (!p) { base_copy_z(info, sizeof info, _("not looked up")); break; }
        char host[120] = "";
        if (p->host[0]) snprintf(host, sizeof host, _(", the host has %.80s"), p->host);
        const char *src = !strcmp(p->kind, "repo") ? p->repo : !strcmp(p->kind, "aur") ? "AUR" :
                          !strcmp(p->kind, "local") ? "LOCachy" : NULL;
        int unknown = !strcmp(p->kind, "unknown");
        if (src) snprintf(info, sizeof info, "%s %s%s  %s", src, p->version, host, p->description);
        else base_copy_z(info, sizeof info, unknown ? _("not in the repositories; the AUR did not answer (no network?)")
                                                    : _("neither the repositories nor the AUR have it"));
        role = src ? THEME_FG : unknown ? THEME_DIM : THEME_ERROR;
        break;
    }
    case F_COMMAND: {
        char path[600];
        struct stat st;
        if (!f->config.command[0]) {
            /* TRANSLATORS: Enter is the Enter key; keep it. */
            snprintf(info, sizeof info, "%s", f->built ? _("not set: Enter lists what its packages run")
                                                       : _("not set: once it is built, Enter lists what its packages run"));
            role = f->built ? THEME_ERROR : THEME_DIM;
        } else if (!f->config.host && f->built &&
                   (snprintf(path, sizeof path, "%s/%s/upper%s", STATE, f->name, f->config.command), lstat(path, &st) == 0)) {
            /* TRANSLATORS: Enter is the Enter key; keep it. */
            snprintf(info, sizeof info, "%s", _("in its build   Enter: what its packages run"));
            role = THEME_FG;
        } else if (lstat(f->config.command, &st) == 0) {
            /* TRANSLATORS: Enter is the Enter key; keep it. */
            snprintf(info, sizeof info, "%s", f->built ? _("the host's   Enter: what its packages run") : _("the host's"));
            role = THEME_FG;
        } else {
            snprintf(info, sizeof info, "%s", f->config.host ? _("not installed on the host") :
                     f->built ? _("neither in its build nor on the host") : _("not on the host: from its build?"));
            role = f->built ? THEME_ERROR : THEME_DIM;
        }
        break;
    }
    case F_ARGUMENTS: break;
    case F_NETWORK: case F_CAMERA:
        base_copy_z(value, sizeof value, *field->ival ? (fld == F_NETWORK ? _("yes (locachy-net)") : _("yes")) : _("no"));
        break;
    case F_TOR:
        snprintf(value, sizeof value, "%s", _(field->choices[*field->ival]));
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(info, sizeof info, "%s", !f->config.tor ? _("Enter: switch; with Tor, it reaches the network only through Tor") :
                 !f->config.own_tor ? _("Enter: switch; it does not start while full-system Tor is off") :
                 _("Enter: switch; full-system Tor off: its own Tor, without the host Tor firewall"));
        role = f->config.tor && f->config.own_tor ? THEME_WARNING : THEME_DIM;
        break;
    case F_TOR_PORT: {
        int port = own_tor_port(f->config.tor_port);
        if (port) snprintf(value, sizeof value, "%d", port);
        else snprintf(value, sizeof value, _("%s (not a port)"), f->config.tor_port);
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(info, sizeof info, "%s", _("Enter: edit; its own Tor's SOCKS port: 1-65535, not 9050"));
        role = port ? THEME_DIM : THEME_ERROR;
        break;
    }
    case F_DIRS:
        if (fi == f->ndirs) {
            snprintf(value, sizeof value, "%s", _("(add one)"));
            /* TRANSLATORS: Enter is the Enter key; keep it. */
            snprintf(info, sizeof info, "%s", _("Enter: a folder of your home, chosen in files"));
        } else {
            snprintf(value, sizeof value, "%s", f->dirs[fi]);
            snprintf(info, sizeof info, "%s", _("at the same path in it"));
        }
        break;
    case F_ACCESS:
        snprintf(value, sizeof value, "%s", f->config.host ? _("real system and full home") : _("isolated filesystem"));
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(info, sizeof info, "%s", f->config.host ? _("Enter: switch; packages on the host, commands as you") :
                 _("Enter: switch; private app data and shared folders"));
        role = f->config.host ? THEME_WARNING : THEME_DIM;
        break;
    case F_ALWAYS:
        snprintf(value, sizeof value, "%s", _("display, sound, GPU, fonts, its own bus"));
        if (f->config.host) snprintf(info, sizeof info, "%s", _("devices by your permissions; home starts, freezes and stops it"));
        else { open_user_dirs(home_, sizeof home_, dirs_, sizeof dirs_); snprintf(info, sizeof info, _("and of your home: %s"), dirs_); }
        break;
    default: role = THEME_FG; break;
    }
    const char *label = fi ? "" : _(field->label);
    ui_pad(lpad, sizeof lpad, label, 13);
    /* A value keeps its 40 cells at every width; what is known of it takes
     * what is left (the line is cut at the screen's edge). */
    ui_fit(vcut, sizeof vcut, value, 40, 0);
    ui_pad(vpad, sizeof vpad, vcut, 40);
    snprintf(buf, size, "%s %s  %s", lpad, vpad, info);
    return role == THEME_DIM ? THEME_FG : role;
}

static int pkg_form_rebuild(struct ui_field *out, int max, void *arg)
{
    struct form *f = arg;
    static struct ui_field_spec specs[UI_FORM_MAX_FIELDS];
    char word[128];
    int n = 0, extras = 0, optional = 0;
    f->tor_mode = !f->config.tor ? 0 : f->config.own_tor ? 2 : 1;
    if (max > UI_FORM_MAX_FIELDS) max = UI_FORM_MAX_FIELDS;
    snprintf(f->header, sizeof f->header,
             f->is_new ? _("A new container: %s   %s/%s.conf") : _("Container %s   %s/%s.conf"),
             f->name[0] ? f->name : _("(no name yet)"), CONF_DIR, f->name[0] ? f->name : "NAME");
    for (int i = 0; nth_word(f->config.extras, i, word, sizeof word); i++)
        extras += !extra_toggle(f->config.optional, 0, word, 0);
    while (nth_word(f->config.optional, optional, word, sizeof word)) optional++;
    for (enum field fld = F_PRESET; fld <= F_CANCEL && n < max; fld++) {
        if ((fld == F_PRESET && !f->is_new) || (fld == F_OPTIONAL && !optional) || (fld == F_TOR && !f->config.network) ||
            (fld == F_TOR_PORT && !(f->config.network && f->config.tor && f->config.own_tor)) ||
            ((fld == F_CAMERA || fld == F_DIRS) && f->config.host)) continue;
        int count = fld == F_EXTRAS && extras ? extras : fld == F_OPTIONAL ? optional : fld == F_DIRS ? f->ndirs + 1 : 1;
        for (int i = 0; i < count && n < max; i++) {
            specs[n] = form_specs[fld];
            specs[n].id = FID(fld, i);
            if (fld == F_NAME && !f->is_new) specs[n].flags |= UI_FIELD_READONLY;
            if (fld == F_BUILD && f->config.host) specs[n].label = N_("Save and install");
            if (specs[n].kind == UI_FIELD_SUBMIT) specs[n].label = _(specs[n].label);
            n++;
        }
    }
    return (int)ui_form_emit_fields(out, (size_t)max, specs, (size_t)n, f, 0, f);
}

static int pkg_form_accept(const struct ui_field *field, const char *text, void *arg)
{
    struct form *f = arg;
    switch (field->id >> 8) {
    case F_NAME:
        if (text[0] && !base_valid_app_name(text, 0)) {
            say_notice(1, "%s", _("A name is letters, digits, . _ - (from a letter or digit)."));
            return 0;
        }
        f->changed = 1;
        break;
    case F_PACKAGE:
        if (strcmp(text, field->text) && !valid_packages(text, 1)) {
            say_notice(1, "%s", _("One package: letters, digits and @ . _ + -."));
            return 0;
        }
        break;
    case F_EXTRAS:
        if (strcmp(text, field->text) && !valid_packages(text, MAX_PKGS - 1)) {
            const char *msg = P_("Packages separated by spaces, %d at most: letters, digits and @ . _ + -.",
                                  "Packages separated by spaces, %d at most: letters, digits and @ . _ + -.", MAX_PKGS - 1);
            say_notice(1, msg, MAX_PKGS - 1);
            return 0;
        }
        break;
    }
    return 1;
}

static int pkg_form_action(int id, int key, int mods, int dir, void *arg)
{
    struct form *f = arg;
    enum field fld = (enum field)(id >> 8);
    int fi = id & 0xFF;
    const struct ui_field_spec *spec = fld > 0 && fld <= F_CANCEL ? &form_specs[fld] : NULL;
    char text[VALUE_MAX + 1];
    if (key == K_DEL && fld == F_DIRS && fi < f->ndirs) {
        memmove(f->dirs[fi], f->dirs[fi + 1], sizeof f->dirs[0] * (size_t)(f->ndirs - fi - 1));
        f->ndirs--;
        f->changed = 1;
        return 1;
    }
    if (!spec) return 0;
    if (key_action(key, mods) == ACT_SAVE) { fld = F_SAVE; spec = &form_specs[fld]; key = '\n'; dir = 0; }
    if (dir && spec->kind != UI_FIELD_TOGGLE && spec->kind != UI_FIELD_CHOICE && fld != F_OPTIONAL) return 1;
    if (!dir && key != '\n' && key != ' ' && key != K_POINTER) return 0;
    if (fld == F_PRESET) {
        static char items[64][320];
        static struct preset presets[63];
        char typed[64];
        struct preset_list list = { presets, 0, 63 };
        const char *dirs[] = { SYSTEM_PRESETS, APPS_CATALOG };
        for (size_t i = 0; i < sizeof dirs / sizeof dirs[0] && list.n < list.max; i++)
            if (base_presets_each(dirs[i], add_preset, &list) < 0)
                say("%s: cannot list presets: %s", dirs[i], strerror(errno));
        int n = list.n;
        for (int i = 0; i < n; i++) {
            struct base_container_conf c = { 0 };
            base_container_conf_read(presets[i].path, &c);
            snprintf(items[i], sizeof items[i], "%-16.63s %.100s %.150s", presets[i].name, c.package, c.extras);
        }
        snprintf(items[n], sizeof items[n], "%s", _("(blank)"));
        int at = choose(_("A new container: from a preset (its lines filled in; then it is yours), or blank"), items, n + 1);
        if (at >= 0) {
            base_copy_z(typed, sizeof typed, strcmp(f->name, f->preset.name) ? f->name : "");
            f->preset = at < n ? presets[at] : (struct preset){0};
            f->config = (struct base_container_conf){0};
            f->ndirs = f->ninfo = 0;
            if (f->preset.path[0]) form_load_conf(f->preset.path, f);
            base_copy_z(f->name, sizeof f->name, typed[0] ? typed : f->preset.name);
            f->changed = 1;
            form_lookup(f);
        }
    } else if (fld == F_OPTIONAL) {
        char word[128];
        if (nth_word(f->config.optional, fi, word, sizeof word)) {
            if (extra_toggle(f->config.extras, sizeof f->config.extras, word, 1) < 0)
                say_notice(1, "%s", _("Too many extra packages to add another."));
            else
                f->changed = 1;
        }
    } else if (fld == F_NAME && !f->is_new) {
        say_notice(0, "%s", _("The name of a container is fixed once it is made."));
    } else if (spec->kind == UI_FIELD_TEXT && fld != F_COMMAND && fld != F_TOR_PORT) {
        struct ui_field_spec edit = *spec;
        edit.id = id;
        edit.prompt = _(spec->label);
        edit.hint = NULL; /* this is a row annotation, not a prompt subtitle */
        struct ui_field field;
        ui_form_emit_fields(&field, 1, &edit, 1, f, 0, f);
        field.text_flags = UI_LINE_NO_QUOTE;
        base_copy_z(text, sizeof text, field.text);
        char kept[sizeof f->config.extras] = "", before[sizeof f->config.extras] = "";
        if (fld == F_EXTRAS && f->config.optional[0]) {
            char cur[128], nonopt[sizeof f->config.extras] = "";
            for (int i = 0; nth_word(f->config.extras, i, cur, sizeof cur); i++) {
                char *dst = extra_toggle(f->config.optional, 0, cur, 0) ? kept : nonopt;
                extra_toggle(dst, sizeof f->config.extras, cur, 1);
            }
            base_copy_z(f->config.extras, sizeof f->config.extras, nonopt);
        }
        base_copy_z(before, sizeof before, field.text);
        int result = ui_field_step(&field, UI_FIELD_ENTER, NULL, &(struct ui_prompt){
            .on_help = help_screen, .modal = { .underlay = modal_underlay }, .quit_flag = &quit_asked,
        });
        int edited = strcmp(before, field.text) != 0;
        if (fld == F_EXTRAS && kept[0]) {
            if (!edited) base_copy_z(f->config.extras, sizeof f->config.extras, text);
            else for (int i = 0; nth_word(kept, i, before, sizeof before); i++) {
                if (!extra_toggle(f->config.extras, 0, before, 0) &&
                    extra_toggle(f->config.extras, sizeof f->config.extras, before, 1) < 0) {
                    base_copy_z(f->config.extras, sizeof f->config.extras, text);
                    say_notice(1, "%s", _("Too many extra packages to add another."));
                    edited = 0;
                    break;
                }
            }
        }
        if (result == UI_FORM_QUIT) return result;
        if (edited) {
            f->changed = 1;
            if (fld == F_PACKAGE || fld == F_EXTRAS) form_lookup(f);
        }
    } else if (spec->kind == UI_FIELD_TOGGLE || spec->kind == UI_FIELD_CHOICE) {
        struct ui_field field;
        ui_form_emit_fields(&field, 1, spec, 1, f, 0, f);
        ui_field_step(&field, dir < 0 ? UI_FIELD_ADJUST_LEFT : dir > 0 ? UI_FIELD_ADJUST_RIGHT : UI_FIELD_ENTER,
                      NULL, NULL);
        if (fld == F_TOR) {
            f->config.tor = f->tor_mode != 0;
            f->config.own_tor = f->tor_mode == 2;
        }
        f->changed = 1;
    } else if (fld == F_COMMAND) {
        if (!f->built) {
            /* TRANSLATORS: Enter is the Enter key; keep it. */
            say_notice(0, "%s", _("Once it is built, Enter here lists what its packages run."));
        } else {
            static char items[64][320], programs[64][256], arguments[64][256];
            char title[200], *w[3], *out = NULL;
            int n = 0;
            if (run_capture_env((char *[]){ (char *)PKG, "commands", f->name, NULL }, NULL, &out) != 0) {
                say_notice(1, "%s", _("Could not list container commands (locachy-pkg commands failed)."));
            } else {
                for (char *cur = out; cur && *cur && n < 63;) {
                    int k = base_tsv_next(&cur, w, 3);
                    if (k < 1 || !w[0][0]) continue;
                    snprintf(programs[n], sizeof programs[n], "%.255s", w[0]);
                    snprintf(arguments[n], sizeof arguments[n], "%.255s", k > 1 ? w[1] : "");
                    snprintf(items[n], sizeof items[n], "%-24.24s %.150s %.120s", k > 2 ? w[2] : "", programs[n], arguments[n]);
                    n++;
                }
            }
            free(out);
            snprintf(items[n++], sizeof items[0], "%s", _("(type one)"));
            snprintf(title, sizeof title, _("The command of %s: what its packages run, as last built"), f->name);
            int at = choose(title, items, n);
            if (at != n - 1) {
                if (at < 0) return quit_asked ? UI_FORM_QUIT : 1;
                snprintf(f->config.command, sizeof f->config.command, "%s", programs[at]);
                snprintf(f->config.arguments, sizeof f->config.arguments, "%s", arguments[at]);
                f->changed = 1;
                return quit_asked ? UI_FORM_QUIT : 1;
            }
        }
        base_copy_z(text, sizeof text, f->config.command);
        if (prompt(_("Command"), text, sizeof f->config.command) && strcmp(text, f->config.command) != 0) {
            if (strchr(text, ' ')) say_notice(1, "%s", _("The command is one program; its arguments go on the next line."));
            else { base_copy_z(f->config.command, sizeof f->config.command, text); f->changed = 1; }
        }
    } else if (fld == F_TOR_PORT) {
        int port = own_tor_port(f->config.tor_port);
        if (port) snprintf(text, sizeof text, "%d", port);
        else snprintf(text, sizeof text, "%s", f->config.tor_port);
        if (prompt(_("Tor port"), text, sizeof f->config.tor_port)) {
            if (!own_tor_port(text))
                say_notice(1, _("%s is not a port for its own Tor: 1-65535, never full-system Tor's 9050."), text);
            else if (own_tor_port(text) != port) {
                snprintf(f->config.tor_port, sizeof f->config.tor_port, "%.7s", text);
                f->changed = 1;
            }
        }
    } else if (fld == F_DIRS) {
        char home_[256], dirs_[256], path[PATH_MAX], why[400], what[160];
        if (f->ndirs == MAX_DIRS) {
            say_notice(1, P_("%d directory at most.", "%d directories at most.", MAX_DIRS), MAX_DIRS);
        } else {
            open_user_dirs(home_, sizeof home_, dirs_, sizeof dirs_);
            /* TRANSLATORS: o is the o key; keep it. */
            snprintf(what, sizeof what, _("A folder of your home for %.60s: o on it."),
                     f->name[0] ? f->name : _("the container"));
            if (!files_pick(home_, NULL, "inode/directory", what, path, sizeof path)) {
                if (files_close_asked()) quit_asked = 1;
            } else if (directory_refused(path, why, sizeof why)) {
                say_notice(1, "%s", why);
            } else if (strlen(path) >= sizeof f->dirs[0]) {
                say_notice(1, _("%.200s: its path is too long."), path);
            } else {
                int dup = 0;
                for (int i = 0; i < f->ndirs; i++) dup |= strcmp(f->dirs[i], path) == 0;
                if (dup) say_notice(1, _("%.200s is there already."), path);
                else {
                    snprintf(f->dirs[f->ndirs++], sizeof f->dirs[0], "%.255s", path);
                    f->changed = 1;
                    say_notice(0, _("%.200s: at the same path in it, from its next start."), path);
                }
            }
        }
    } else if (fld == F_SAVE || fld == F_BUILD) {
        /* Validate, confirm grants, acquire control.lock, and compare-swap save. */
        char path[320], dirs_[VALUE_MAX + 1] = "", title[200], port_[sizeof f->config.tor_port];
        size_t len = 0;
        struct stat st;
        int own_tor = f->config.tor && f->config.own_tor, port = own_tor_port(f->config.tor_port), saved_ok = 0;
        if (!base_valid_app_name(f->name, 0))
            say_notice(1, "%s", _("A name is letters, digits, . _ - (from a letter or digit)."));
        else if (snprintf(path, sizeof path, "%s/%s.conf", CONF_DIR, f->name), f->is_new && stat(path, &st) == 0)
            say_notice(1, _("There is a container %s already."), f->name);
        else if (!f->config.package[0]) say_notice(1, "%s", _("Its package is not set."));
        else if (f->snapshot_state < 0) say_notice(1, _("Cannot read %s as the form found it: nothing saved."), path);
        else if (own_tor && !port)
            say_notice(1, _("Its own Tor's port %s is not a port: 1-65535, never full-system Tor's 9050."), f->config.tor_port);
        else {
            int dirs_ok = 1;
            for (int i = 0; i < f->ndirs; i++) {
                if (len + strlen(f->dirs[i]) + 1 > VALUE_MAX) {
                    say_notice(1, P_("Its directories are more than a configuration line holds (%d character).",
                                     "Its directories are more than a configuration line holds (%d characters).", VALUE_MAX), VALUE_MAX);
                    dirs_ok = 0;
                    break;
                }
                len += (size_t)snprintf(dirs_ + len, sizeof dirs_ - len, "%s%s", i ? ":" : "", f->dirs[i]);
            }
            if (dirs_ok) {
                snprintf(title, sizeof title, _("Allow %s to access your real system?"), f->name);
                if (f->config.host && !f->snapshot_host && !grant(title, host_details))
                    say_notice(0, _("%s: access not granted; nothing saved or installed."), f->name);
                else if (snprintf(title, sizeof title, _("Allow %s to run its own Tor?"), f->name),
                         own_tor && !f->snapshot_own_tor && !grant(title, own_tor_details))
                    say_notice(0, _("%s: its own Tor not granted; nothing saved or installed."), f->name);
                else {
                    if (port) snprintf(port_, sizeof port_, "%d", port);
                    else base_copy_z(port_, sizeof port_, f->config.tor_port);
                    /* No prompts while holding control.lock, which precedes the config transaction. */
                    const struct conf_change values[] = {
                        { "package", f->config.package }, { "extras", f->config.extras }, { "command", f->config.command },
                        { "arguments", f->config.arguments }, { "network", f->config.network ? "1" : "0" }, { "camera", f->config.camera ? "1" : "0" },
                        { "directories", dirs_ }, { "host", f->config.host ? "1" : "0" }, { "tor", f->config.tor ? "1" : "0" },
                        { "own_tor", own_tor ? "1" : "0" }, { "own_tor_port", port_ }, { "packages", NULL },
                        { "optional", f->config.optional },
                    };
                    size_t nvalues = sizeof values / sizeof values[0] - (f->config.optional[0] ? 0 : 1);
                    char lock_dir[320], lock_path[320];
                    snprintf(lock_dir, sizeof lock_dir, "%s/%s", APP_RUNTIME, f->name);
                    int lock = -1;
                    if ((mkdir(APP_RUNTIME, 0700) == 0 || errno == EEXIST) && (mkdir(lock_dir, 0700) == 0 || errno == EEXIST)) {
                        snprintf(lock_path, sizeof lock_path, "%s/control.lock", lock_dir);
                        lock = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
                        if (lock >= 0 && flock(lock, LOCK_EX | LOCK_NB) != 0) {
                            int saved = errno; close(lock); errno = saved; lock = -1;
                        }
                    }
                    int r = -1, why;
                    if (lock < 0) why = errno;
                    else if (f->is_new) {
                        char base[CONF_SNAPSHOT_MAX], *out_text = NULL;
                        size_t blen = 0, tlen = 0;
                        int applied = -1;
                        if (!f->preset.path[0] || read_conf_bytes(f->preset.path, base, sizeof base, &blen) == 0)
                            applied = conf_changes_apply(base, blen, 0, values, nvalues, &out_text, &tlen);
                        r = applied == 0 ? conf_compare_exchange(path, NULL, 0, out_text, tlen) : -1;
                        why = errno;
                        free(out_text);
                    } else {
                        r = conf_compare_update(path, f->snapshot_state ? f->snapshot : NULL, f->snapshot_len, values, nvalues);
                        why = errno;
                    }
                    if (lock >= 0) close(lock);
                    if (r < 0) {
                        if (why == EWOULDBLOCK) say_notice(1, _("%s is being started or built: nothing saved; save it again in a moment."), f->name);
                        else if (why == ESTALE && f->is_new) say_notice(1, _("There is a container %s already."), f->name);
                        else if (why == ESTALE) say_notice(1, _("%s changed since this form was opened: nothing saved (leave it and open it again)."), f->name);
                        else say_notice(1, _("Cannot write %s."), path);
                    } else {
                        say_notice(0, _("%s saved (%s): it is so from its next start, its packages from its next build."), f->name, path);
                        f->is_new = f->changed = 0;
                        saved_ok = 1;
                    }
                }
            }
        }
        if (!saved_ok) return quit_asked ? UI_FORM_QUIT : 1;
        if (fld == F_BUILD) {
            char state[16], label[160];
            read_state(f->name, state, sizeof state);
            if (strcmp(state, "closed") != 0) {
                /* TRANSLATORS: b is the b key; keep it. */
                say_notice(1, _("%s saved; it is %s: stop it (home), then b builds it."),
                           f->name, base_app_state_label(state));
            } else {
                snprintf(label, sizeof label, f->config.host ? _("install %s on the host") : _("build %s"), f->name);
                submit_job(label, "app-build", (char *[]){ f->name, NULL }, 0);
            }
        }
        return 2;
    } else if (fld == F_CANCEL) {
        if (f->changed) say_notice(0, _("%s: not saved."), f->name[0] ? f->name : _("The new container"));
        return -1;
    } else {
        return 0;
    }
    return quit_asked ? UI_FORM_QUIT : 1;
}

static int pkg_form_wait(void *arg)
{
    (void)arg;
    int key = key_poll_timeout(-1, job_watch.id ? 500 : 2000);
    check_job(key == 0 || key == K_SHOWN, 0);
    return key;
}

/* The form of the container name (NULL: a new one, or pre-filled from seed),
 * until it is left. */
static void edit_container_with(const char *name, const struct form *seed)
{
    static struct form f;
    char path[320];
    struct stat st;
    memset(&f, 0, sizeof f);
    f.is_new = name == NULL;
    int init_sel = 0;
    if (seed) {
        f = *seed;
        form_lookup(&f);
        struct ui_field tmp[UI_FORM_MAX_FIELDS];
        int n0 = pkg_form_rebuild(tmp, UI_FORM_MAX_FIELDS, &f);
        int want = f.button == B_BUILD ? FID(F_BUILD, 0) : FID(F_SAVE, 0);
        for (int i = 0; i < n0; i++) if (tmp[i].id == want) init_sel = i;
    } else if (name) {
        snprintf(f.name, sizeof f.name, "%s", name);
        snprintf(path, sizeof path, "%s/%s.conf", CONF_DIR, name);
        form_load_conf(path, &f);
        if (!f.config.optional[0]) {
            const char *dirs[] = { APPS_CATALOG, SYSTEM_PRESETS };
            for (size_t i = 0; i < sizeof dirs / sizeof dirs[0] && !f.config.optional[0]; i++) {
                char ppath[320];
                struct base_container_conf pc = { 0 };
                snprintf(ppath, sizeof ppath, "%s/%s.conf", dirs[i], name);
                if (base_container_conf_read(ppath, &pc) == 0 && pc.optional[0])
                    base_copy_z(f.config.optional, sizeof f.config.optional, pc.optional);
            }
        }
        f.snapshot_host = f.config.host;
        f.snapshot_own_tor = f.config.tor && f.config.own_tor;
        f.snapshot_state = read_conf_bytes(path, f.snapshot, sizeof f.snapshot, &f.snapshot_len) == 0 ? 1
                         : errno == ENOENT ? 0 : -1;
        snprintf(path, sizeof path, "%s/%s/built", STATE, name);
        f.built = stat(path, &st) == 0;
        form_lookup(&f);
    }
    /* The bytes of a configuration (a regular file, not a link). */
    active_form = &f;
    int r = ui_form_run(&(struct ui_form){
        .bar_title = _("packages"), .info = { f.header }, .initial_sel = init_sel, .tab_nav = 1, .arg = &f,
        .footer = _("Up/Down: line   Enter: edit, choose or switch   Delete: remove a directory   Esc: back, not saved"),
        .notice = pkg_notice.text, .notice_size = sizeof pkg_notice.text,
        .rebuild = pkg_form_rebuild, .on_action = pkg_form_action, .on_help = help_screen, .modal = { .wait = pkg_form_wait },
    });
    active_form = NULL;
    if (r == UI_FORM_QUIT) quit_asked = 1;
    else if (r == 0 && f.changed)
        say_notice(0, _("%s: not saved."), f.name[0] ? f.name : _("The new container"));
    load_containers();
    for (int i = 0; i < nconts; i++) if (!strcmp(conts[i].name, f.name)) sel[CONTAINERS] = i;
}

struct search_hit {
    char name[64], kind[16], package[128], extras[256], command[256], arguments[256];
    int network;
};

static int pkg_save_provider(const char *cap, const char *pkg, char *err, size_t err_size, void *arg)
{
    (void)arg;
    if (conf_kv_set(AUR_PROVIDERS_FILE, cap, pkg) < 0) {
        snprintf(err, err_size, _("Cannot write %s: %s"), AUR_PROVIDERS_FILE, strerror(errno));
        return -1;
    }
    return 0;
}

static void pkg_refresh_providers(void *arg) { (void)arg; aur_prov_refresh(&pending_prov, AUR_PROVIDERS_FILE); }

static int choose_providers(int focus_idx)
{
    prov_auto_open = 0;
    int r = ui_pick_aur_providers(&(struct ui_aur_prov_pick){
        .bar_title = _("packages"), .list = &pending_prov, .focus_idx = focus_idx,
        .save = pkg_save_provider, .refresh = pkg_refresh_providers, .on_help = help_screen,
        .notice = pkg_notice.text, .notice_size = sizeof pkg_notice.text,
    });
    if (r == UI_FORM_QUIT) { quit_asked = 1; return UI_APP_QUIT; }
    aur_prov_refresh(&pending_prov, AUR_PROVIDERS_FILE);
    if (r < 0) { base_copy_z(said, sizeof said, pkg_notice.text); pkg_notice.role = THEME_ERROR; }
    else if (r == 0) say_notice(0, "%s", _("Provider choice cancelled."));
    else if (r == 1 && aur_prov_unresolved(&pending_prov) == 0)
        /* TRANSLATORS: g is the g key; keep it. */
        say_notice(0, _("Saved to %s; g continues."), AUR_PROVIDERS_FILE);
    return quit_asked ? UI_APP_QUIT : UI_APP_REDRAW;
}

static int pkg_command_id(int key)
{
    for (size_t i = 0; i < sizeof commands / sizeof *commands; i++)
        if (commands[i].key == key && (commands[i].pages & (1u << page))) return commands[i].id;
    return PK_NONE;
}

static int pkg_dispatch(int cid, int clear)
{
    if (cid == PK_QUIT) return UI_APP_QUIT;
    if (cid == PK_HELP) { help_screen(NULL); return quit_asked ? UI_APP_QUIT : UI_APP_REDRAW; }
    int dirty = 0;
    if (clear && cid != PK_COPY && cid != PK_SELECT_ALL) {
        dirty = textsel_active() || pane_all;
        textsel_clear();
        pane_all = 0;
    }
    if (cid == PK_COPY) {
        const char *copy = NULL;
        char *text = NULL, *command = NULL, prov_cmd[256] = "";
        if (pane_all) {
            size_t size = 0;
            FILE *out = open_memstream(&text, &size);
            if (out) {
                if (job_watch.id || show_log) {
                    if (!job_watch.id && nwanted) {
                        char line[600], origin[600], *kcmd;
                        wanted_keys_refresh();
                        int cmd = aur_key_command(wanted, nwanted, BUILD_TOOL, 1, &kcmd), error = errno;
                        fprintf(out, "%s\n", _(keys_says[KEYS_WAITING]));
                        for (int i = 0; i < nwanted; i++) {
                            int at = key_lines(i, line, sizeof line, origin, sizeof origin);
                            fprintf(out, "  %s\n  %*s%s\n", line, at, "", origin);
                        }
                        if (cmd > 0) fprintf(out, "%s\n  %s\n%s\n", _(keys_says[KEYS_CHECK]), kcmd, _(keys_says[KEYS_THEN]));
                        else if (!cmd) fprintf(out, "%s\n", _(keys_says[KEYS_ALL_TRUSTED]));
                        else { fprintf(out, _("Cannot format the trust command: %s"), strerror(error)); fputc('\n', out); }
                        free(kcmd);
                    }
                    ui_log_tail_path(&job_output, job_log);
                    const char *raw = ui_log_text(&job_output, 1);
                    size_t len = strlen(raw);
                    if (len && raw[len - 1] == '\n') len--;
                    fwrite(raw, 1, len, out);
                } else {
                    char line[512];
                    const char *value, *sep = "";
                    int cursor = 0;
                    uint32_t color;
                    while ((value = detail_next(&cursor, line, sizeof line, &color, 1))) { fprintf(out, "%s%s", sep, value); sep = "\n"; }
                }
                if (fclose(out) == 0 && text[0]) copy = text;
                else ui_notice_set(&pkg_notice, THEME_ACCENT_TEXT, "%s", _("Nothing to copy here."));
            }
        } else {
            text = textsel_get();
            if ((!text || !text[0]) && !job_watch.id && nwanted) {
                wanted_keys_refresh();
                if (aur_key_command(wanted, nwanted, BUILD_TOOL, 1, &command) < 0) {
                    say_notice(1, _("Cannot format the trust command: %s"), strerror(errno));
                    free(text);
                    return UI_APP_REDRAW;
                }
            } else if (!job_watch.id && pending_prov.count && aur_prov_unresolved(&pending_prov) > 0)
                aur_prov_command(&pending_prov, BUILD_TOOL, prov_cmd, sizeof prov_cmd);
            copy = text && text[0] ? text : command && command[0] ? command : prov_cmd[0] ? prov_cmd : said[0] ? said : NULL;
            if (!copy) ui_notice_set(&pkg_notice, THEME_ACCENT_TEXT, "%s", _("Nothing selected: drag over text, or double-click a word, or triple-click a line."));
        }
        if (copy) textsel_copy_to_notice(0, copy, &pkg_notice);
        free(command);
        free(text);
        pane_all = 0;
        dirty = 1;
    } else if (cid == PK_SELECT_ALL) {
        textsel_clear();
        pane_all = 1;
        ui_notice_set(&pkg_notice, THEME_ACCENT_TEXT, "%s", _("The whole pane is selected: Ctrl+C copies it."));
        dirty = 1;
    } else if (cid == PK_PROVIDERS && !job_watch.id && pending_prov.count) {
        return choose_providers(-1);
    } else if (cid == PK_RESUME && !job_watch.id && (nwanted || pending_prov.count)) {
        if (pending_prov.count) {
            aur_prov_refresh(&pending_prov, AUR_PROVIDERS_FILE);
            if (aur_prov_unresolved(&pending_prov) > 0) {
                /* TRANSLATORS: p is the p key; keep it. */
                say_notice(1, "%s", _("Choose the remaining AUR provider(s) first (p)."));
                return UI_APP_REDRAW;
            }
        }
        char args[sizeof job_args], *argv[JOB_ARGV + 1], label[160], kind[sizeof job_kind];
        int argc = 0, done[JOB_ARGV] = { 0 };
        if (!job_kind[0]) say_notice(1, _("%s cannot be continued: its arguments were not kept."), job_label);
        else {
            memcpy(args, job_args, sizeof args);
            for (; job_argv[argc]; argc++) argv[argc] = args + (job_argv[argc] - job_args);
            argv[argc] = NULL;
            if (argc > 0 && !strcmp(job_kind, "pkg-apply")) {
                char *line = NULL;
                size_t cap = 0;
                FILE *f = job_log[0] ? fopen(job_log, "re") : NULL;
                while (f && getline(&line, &cap, f) > 0) {
                    line[strcspn(line, "\r\n")] = '\0';
                    size_t len = strlen(line);
                    if (strncmp(line, "===> ", 5) != 0 || len < 11 || strcmp(line + len - 6, ": done") != 0) continue;
                    for (int i = 0; i < argc; i++)
                        if (strlen(argv[i]) == len - 11 && strncmp(line + 5, argv[i], len - 11) == 0) done[i] = 1;
                }
                free(line);
                if (f) fclose(f);
                int kept = 0;
                for (int i = 0; i < argc; i++) if (!done[i]) argv[kept++] = argv[i];
                if (kept > 0) argv[kept] = NULL;
            }
            base_copy_z(label, sizeof label, job_label);
            base_copy_z(kind, sizeof kind, job_kind);
            submit_job(label, kind, argv, 1);
        }
        dirty = 1;
    } else if (cid == PK_PAGE || cid == PK_PREV_PAGE) {
        page = (page + (cid == PK_PREV_PAGE ? PAGES - 1 : 1)) % PAGES;
        main_app.list_top = 0;
        dirty = 1;
    } else if (cid == PK_SCROLL_UP || cid == PK_SCROLL_DOWN) {
        int up = cid == PK_SCROLL_UP;
        if (job_watch.id || show_log) {
            if (log_visible_rows > 0) {
                int prev = log_from, step = log_visible_rows > 2 ? log_visible_rows - 2 : 1;
                log_from = base_clamp(log_from + (up ? step : -step), 0, log_max_scroll);
                dirty |= log_from != prev;
            }
        } else if (page == CONTAINERS && nconts && details_total > details_rows) {
            int prev = details_from, step = details_rows > 1 ? details_rows - 1 : 1;
            details_from += up ? -step : step;
            dirty |= details_from != prev;
        }
    } else if (cid == PK_LOG) { show_log = !show_log; dirty = 1; }
    else if (cid >= PK_CHECK && cid <= PK_REBOOT) {
        char text[512] = "", label[160];
        dirty = 1;
        if (cid == PK_SEARCH) {
            static struct search_hit hits[64];
            static char items[64][320];
            int app_search = page == CONTAINERS;
            if (!prompt(app_search ? _("Search container recipes, repositories and the AUR:") : _("Search repositories and the AUR:"),
                        text, app_search ? 128 : sizeof text) || !text[0]) goto done;
            if (!valid_packages(text, 8)) { say_notice(1, "%s", _("Search terms: letters, digits and @ . _ + -.")); goto done; }
            say_notice(0, _("Searching recipes, repositories and the AUR for %s..."), text);
            ui_app_draw(&main_app);
            char query[sizeof text], *argv[11] = { PKG, "search" }, *w[8], *out = NULL, *save = NULL;
            base_copy_z(query, sizeof query, text);
            int argc = 2, n = 0;
            for (char *tok = strtok_r(query, " ", &save); tok && argc < 10; tok = strtok_r(NULL, " ", &save)) argv[argc++] = tok;
            int rc = run_capture_env(argv, APPS_CATALOG, &out);
            for (char *cur = rc == 0 ? out : NULL; cur && *cur && n < 64;) {
                int k = base_tsv_next(&cur, w, 8);
                if (k < 3 || !w[0][0]) continue;
                struct search_hit *h = &hits[n];
                base_copy_z(h->name, sizeof h->name, w[0]);
                base_copy_z(h->kind, sizeof h->kind, w[1]);
                base_copy_z(h->package, sizeof h->package, w[2]);
                base_copy_z(h->extras, sizeof h->extras, k > 3 ? w[3] : "");
                base_copy_z(h->command, sizeof h->command, k > 4 ? w[4] : "");
                base_copy_z(h->arguments, sizeof h->arguments, k > 5 ? w[5] : "");
                h->network = k <= 6 || strcmp(w[6], "0") != 0;
                snprintf(items[n++], sizeof items[0], "[%-6.6s] %-22.22s %.260s", h->kind, h->name, k > 7 ? w[7] : h->package);
            }
            free(out);
            if (rc != 0) say_notice(1, "%s", _("Search failed (could not query package catalog)."));
            else if (!n) say_notice(1, _("Nothing matched %s."), text);
            if (rc != 0 || !n) goto done;
            say_notice(0, "%s", "");
            char title[240];
            /* TRANSLATORS: Enter is the Enter key; keep it. */
            snprintf(title, sizeof title, _("Search results for \"%s\" (Enter: choose)"), text);
            int at = choose(title, items, n);
            if (at < 0) goto done;
            if (!app_search) {
                if (hits[at].package[0]) {
                    snprintf(label, sizeof label, _("add %s to the host"), hits[at].package);
                    submit_job(label, "pkg-install", (char *[]){ hits[at].package, NULL }, 0);
                }
            } else {
                struct form seed = { .is_new = 1, .changed = 1, .button = B_BUILD };
                base_copy_z(seed.name, sizeof seed.name, hits[at].name);
                for (char *ch = seed.name; *ch; ch++)
                    if (!isalnum((unsigned char)*ch) && !strchr("_-.", *ch)) *ch = '-';
                int ok = 1;
                if (!strcmp(hits[at].kind, "recipe")) {
                    snprintf(seed.preset.path, sizeof seed.preset.path, "%s/%.63s.conf", APPS_CATALOG, hits[at].name);
                    const char *base = strrchr(seed.preset.path, '/');
                    base = base ? base + 1 : seed.preset.path;
                    size_t len = strlen(base);
                    snprintf(seed.preset.name, sizeof seed.preset.name, "%.*s", (int)(len > 5 ? len - 5 : len), base);
                    if (form_load_conf(seed.preset.path, &seed) < 0) {
                        say_notice(1, _("Cannot read %s; nothing saved or installed."), seed.preset.path);
                        ok = 0;
                    }
                } else {
                    base_copy_z(seed.config.package, sizeof seed.config.package, hits[at].package);
                    base_copy_z(seed.config.extras, sizeof seed.config.extras, hits[at].extras);
                    base_copy_z(seed.config.command, sizeof seed.config.command, hits[at].command);
                    base_copy_z(seed.config.arguments, sizeof seed.config.arguments, hits[at].arguments);
                    seed.config.network = hits[at].network;
                }
                if (ok) edit_container_with(NULL, &seed);
            }
        } else if (cid == PK_CHECK) submit_job(_("check for updates"), "pkg-plan", (char *[]){ NULL }, 0);
        else if (cid == PK_MARK && sel[UPDATES] < ntargets) targets[sel[UPDATES]].marked ^= 1;
        else if (cid == PK_DETAILS && sel[UPDATES] < ntargets) show_log = 0;
        else if (cid == PK_APPLY) {
            char *argv[MAX_TARGETS + 1];
            size_t qlen = (size_t)snprintf(text, sizeof text, "%s", _("Apply:"));
            int argc = 0;
            for (int i = 0; i < ntargets; i++) {
                if (!targets[i].marked) continue;
                argv[argc++] = targets[i].name;
                if (qlen < sizeof text) qlen += (size_t)snprintf(text + qlen, sizeof text - qlen, " %s", targets[i].name);
            }
            argv[argc] = NULL;
            if (!argc) say_notice(1, "%s", _("Nothing is marked (Space marks)."));
            else if (yes(text)) submit_job(text, "pkg-apply", argv, 0);
        } else if (cid == PK_SOURCE && yes(_("Update LOCachy source and updater now (without host packages)?")))
            submit_job(_("update LOCachy source"), "locachy-source", (char *[]){ NULL }, 0);
        else if (cid == PK_REBOOT) {
            if (!base_power_ready())
                /* TRANSLATORS: Home and SSH reach process 1; a window of this program cannot. */
                say_notice(1, "%s", _("Restart from home or over SSH: this window cannot reach the system."));
            else if (yes(_("Reboot the machine now? (If a system job is running, init waits for it to finish.)"))) base_reboot();
        } else if (cid == PK_NEW) edit_container_with(NULL, NULL);
        else if (cid >= PK_EDIT && cid <= PK_REMOVE && sel[CONTAINERS] < nconts) {
            struct container *c = &conts[sel[CONTAINERS]];
            if (cid == PK_EDIT) { char name[64]; base_copy_z(name, sizeof name, c->name); edit_container_with(name, NULL); }
            else if (cid == PK_ROLLBACK && c->conf.host) say_notice(1, "%s", _("Its packages are on the host; there is no private build to roll back."));
            else if (strcmp(c->state, "closed") != 0) say_notice(1, _("%s is %s: stop it (home) first."), c->name, base_app_state_label(c->state));
            else if (cid == PK_BUILD || cid == PK_ROLLBACK) {
                if (cid == PK_BUILD || yes(_("Roll back to its previous build?"))) {
                    snprintf(label, sizeof label, cid == PK_BUILD ? c->conf.host ? _("install %s on the host") : _("build %s") : _("roll back %s"), c->name);
                    submit_job(label, cid == PK_BUILD ? "app-build" : "app-rollback", (char *[]){ c->name, NULL }, 0);
                }
            } else if (cid == PK_REMOVE) {
                snprintf(text, sizeof text, c->conf.host ? _("Remove %s from home? Host packages and your files will be kept.")
                                                         : _("Remove %s (its configuration and builds)?"), c->name);
                if (yes(text)) {
                    int data = 0;
                    if (!c->conf.host) {
                        snprintf(text, sizeof text, _("Its home too (%s/%s/data: its settings, its files)?"), STATE, c->name);
                        data = yes(text);
                    }
                    snprintf(label, sizeof label, data ? _("remove %s and its home") : _("remove %s"), c->name);
                    submit_job(label, "app-remove", (char *[]){ c->name, data ? "--data" : NULL, NULL }, 0);
                }
            }
        } else if (cid == PK_HOST_ADD) {
            if (prompt(_("Packages to add, separated by spaces (repositories or the AUR):"), text, sizeof text) && text[0]) {
                if (!valid_packages(text, 32)) say_notice(1, "%s", _("Package names: letters, digits and @ . _ + -, at most 32."));
                else {
                    char *argv[33], *save = NULL;
                    int argc = 0;
                    snprintf(label, sizeof label, _("add %s to the host"), text);
                    for (char *w = strtok_r(text, " ", &save); w; w = strtok_r(NULL, " ", &save)) argv[argc++] = w;
                    argv[argc] = NULL;
                    if (argc) submit_job(label, "pkg-install", argv, 0);
                }
            }
        } else if (cid == PK_HOST_REMOVE && sel[HOST] < nleaves) {
            char *name = leaves[sel[HOST]];
            snprintf(text, sizeof text, _("Remove %s from the host (and what only it needs)?"), name);
            if (yes(text)) { snprintf(label, sizeof label, _("remove %s from the host"), name); submit_job(label, "pkg-remove", (char *[]){ name, NULL }, 0); }
        } else if (cid == PK_HOST_SYNC && yes(_("Install what the manifest names and remove what it does not?")))
            submit_job(_("bring the host to its manifest"), "pkg-sync", (char *[]){ NULL }, 0);
    }
done:
    return quit_asked ? UI_APP_QUIT : dirty ? UI_APP_REDRAW : UI_APP_CONT;
}

static int pkg_app_event(struct ui_app *app, enum ui_app_event ev, int index, int key, int mods,
                         const struct ui_pointer *ptr, void *arg)
{
    (void)arg;
    switch (ev) {
    case UI_APP_EV_SHOWN:
        load_all();
        if (nwanted) {
            for (int i = 0; i < nwanted; i++) key_source(wanted[i].name, wanted[i].origin, sizeof wanted[i].origin);
            wanted_keys_refresh();
        }
        return UI_APP_REDRAW;
    case UI_APP_EV_TAB:
    case UI_APP_EV_SELECT:
        textsel_clear();
        pane_all = 0;
        if (ev == UI_APP_EV_TAB) { page = index; app->list_top = 0; }
        else sel[page] = index;
        return UI_APP_REDRAW;
    case UI_APP_EV_ACTIVATE:
        if (key == K_POINTER || !(mods & (KEYS_CTRL | KEYS_ALT | KEYS_META | KEYS_ALTGR))) {
            textsel_clear();
            pane_all = 0;
            sel[page] = index;
            return pkg_dispatch(pkg_command_id('\n'), 0);
        }
        return UI_APP_CONT;
    case UI_APP_EV_CANCEL: {
        int had = textsel_active() || pane_all;
        textsel_clear();
        pane_all = 0;
        return had ? UI_APP_REDRAW : UI_APP_CONT;
    }
    case UI_APP_EV_POINTER: {
        if (!ptr || !ptr->event) return UI_APP_CONT;
        const struct pointer_event *e = ptr->event;
        int n = *page_counts[page];
        if (e->cancelled) return textsel_pointer(e, 0) != TEXTSEL_NONE ? UI_APP_REDRAW : UI_APP_CONT;
        if (e->wheel) {
            int in_pane = ptr->hit == UI_APP_HIT_PANE ||
                          (ptr->hit >= HIT_PROV_BASE && ptr->hit < HIT_PROV_BASE + pending_prov.count);
            if (!in_pane) sel[page] = base_clamp(sel[page] - e->wheel, 0, n > 0 ? n - 1 : 0);
            else if (job_watch.id || show_log) log_from = base_clamp(log_from + 3 * e->wheel, 0, log_max_scroll);
            else if (page == CONTAINERS) details_from -= 3 * e->wheel;
            return UI_APP_REDRAW;
        }
        if (e->button == BTN_LEFT && e->pressed && !job_watch.id &&
            ptr->hit >= HIT_PROV_BASE && ptr->hit < HIT_PROV_BASE + pending_prov.count) {
            textsel_clear();
            pane_all = 0;
            return choose_providers(ptr->hit - HIT_PROV_BASE);
        }
        struct ui_notice copy_feedback = {0};
        if (textsel_pointer_copy(e, ptr->hit == UI_APP_HIT_PANE || e->row == app->layout.footer.row,
                                 textsel_copy_notice, &copy_feedback) != TEXTSEL_NONE) {
            if (copy_feedback.text[0]) pkg_notice = copy_feedback;
            return UI_APP_REDRAW;
        }
        if (e->button == BTN_LEFT && e->pressed && ptr->hit >= HIT_KEY)
            return pkg_dispatch(pkg_command_id(ptr->hit - HIT_KEY), 1);
        return UI_APP_CONT;
    }
    case UI_APP_EV_KEY:
        if (key == K_ACT_HOME) return UI_APP_CONT;
        switch (key_list_action(key, mods)) {
        case ACT_QUIT: return pkg_dispatch(PK_QUIT, 0);
        case ACT_COPY: return pkg_dispatch(PK_COPY, 0);
        case ACT_SELECT_ALL: return pkg_dispatch(PK_SELECT_ALL, 0);
        case ACT_FIND: key = '/'; break;
        case ACT_DELETE: case ACT_DELETE_PERMANENT: key = K_DEL; break;
        case ACT_NEXT_FIELD: return pkg_dispatch(PK_PAGE, 1);
        case ACT_PREV_FIELD: return pkg_dispatch(PK_PREV_PAGE, 1);
        case ACT_NONE: if (key >= ' ' && key < 0x7F && (mods & (KEYS_ALT | KEYS_META))) key = 0; break;
        default: key = 0; break;
        }
        {
            int id = pkg_command_id(key);
            return pkg_dispatch(id == PK_QUIT || id == PK_HELP || id == PK_PAGE ? PK_NONE : id, key > 0);
        }
    default:
        return UI_APP_CONT;
    }
}

static int pkg_tick(struct ui_app *app, void *arg)
{
    (void)arg;
    if (quit_asked) return UI_APP_QUIT;
    if (prov_auto_open && !job_watch.id && show_log && pending_prov.count &&
        aur_prov_unresolved(&pending_prov) > 0) {
        int r = choose_providers(-1);
        if (r == UI_APP_QUIT || quit_asked) return UI_APP_QUIT;
        app->dirty = 1;
    }
    return UI_APP_CONT;
}

static int pkg_wake(struct ui_app *app, enum ui_wake_reason why, const struct pollfd *fds, size_t n, void *arg)
{
    (void)app; (void)why; (void)fds; (void)n; (void)arg;
    return (check_job(1, 0) | update_refresh()) ? UI_APP_REDRAW : UI_APP_CONT;
}

static int pkg_input(struct ui_app *app, const struct ui_input *in, void *arg)
{
    (void)arg;
    int changed = check_job(in->key == K_SHOWN, 0);
    const struct pointer_event *e = in->pointer.event;
    if (changed || in->key == K_REPAINT) app->dirty = 1;
    int hit = in->pointer.hit;
    int in_pane = hit == UI_APP_HIT_PANE || (hit >= HIT_PROV_BASE && hit < HIT_PROV_BASE + pending_prov.count);
    int pointer = e && (e->wheel || e->cancelled || in_pane || e->row == app->layout.footer.row || textsel_active());
    int page_scrolls_pane = (in->key == K_PGUP || in->key == K_PGDN) &&
                            (job_watch.id || show_log || (page == CONTAINERS && details_total > details_rows));
    if (in->action == ACT_NEXT_TAB || in->action == ACT_PREV_TAB)
        return changed ? UI_APP_REDRAW : UI_APP_TAKEN;
    if (pointer || page_scrolls_pane || in->action == ACT_NEXT_FIELD || in->action == ACT_PREV_FIELD) {
        int r = pkg_app_event(app, pointer ? UI_APP_EV_POINTER : UI_APP_EV_KEY, hit, in->key, in->mods,
                              pointer ? &in->pointer : NULL, NULL);
        return r != UI_APP_CONT ? r : changed ? UI_APP_REDRAW : UI_APP_TAKEN;
    }
    if ((in->key == K_UP || in->key == K_DOWN || in->key == K_BOL || in->key == K_EOL ||
         in->key == K_PGUP || in->key == K_PGDN) && (textsel_active() || pane_all)) {
        textsel_clear();
        pane_all = 0;
        app->dirty = 1;
    }
    return UI_APP_PASS;
}

int main(int argc, char **argv)
{
    tty_backend_maybe_sudo(argc, argv);
    if (!job_output.lines && ui_log_init(&job_output, &(struct ui_log_spec){
            .tail_bytes = 32767, .max_lines = 2048, .max_line = 4095,
            .flags = UI_LOG_CR_REPLACE | UI_LOG_SANITIZE | UI_LOG_KEEP_RAW_COPY,
        }, NULL) < 0) {
        fprintf(stderr, "packages: output log: %s\n", strerror(errno));
        return 1;
    }
    screen_open(BASE_FONT);
    keys_open();
    load_all();
    check_job(1, 1); /* after the containers: a build's label says whether it installs on the host */
    update_refresh();
    if (!pkg_notice.text[0]) {
        if (plan_failed || status_failed) {
            say_notice(1, "%s", plan_failed && status_failed ?
                       _("Could not read package status or cached update plan (locachy-pkg failed).") :
                       plan_failed ? _("Could not read cached update plan (locachy-pkg plan failed).") :
                       _("Could not read host package status (locachy-pkg status failed)."));
        } else {
            /* TRANSLATORS: c is the c key; keep it. */
            say_notice(0, "%s", checked[0] ? _("The last check is shown; c checks again.") : _("Not checked yet: c checks."));
        }
    }
    ui_app_run(&main_app);
    ui_log_dispose(&job_output);
    return 0;
}
