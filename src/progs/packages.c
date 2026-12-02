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
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "base.h"
#include "exec.h"
#include "file-io.h"
#include "files.h"
#include "jobs.h"
#include "own-tor.h"
#include "textsel.h"
#include "tty-backend.h"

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
#define APP "/usr/local/bin/locachy-app"
#define UNTRUSTED_KEYS "/var/lib/locachy/builder/untrusted-keys" /* locachy-build's: the keys not trusted yet */
#define RECIPES "/usr/local/src/locachy/pkgbuilds" /* LOCachy's own recipes */
#define APP_RUNTIME "/run/locachy/apps" /* locachy-app's: NAME/control.lock */
#endif
#define TRUST_TOOL "locachy-build --trust-key"
#define MANIFEST "/etc/locachy/packages"
/* As locachy-pkg takes them when rc.conf does not say. */
#define DEFAULT_UPDATE_REPO "https://github.com/niuyuanzhao/locachy.git"
#define DEFAULT_APPS_REPO   "https://github.com/niuyuanzhao/locachy-apps.git"

#define MAX_ROWS 1024
#define MAX_TARGETS 64
#define MAX_LEAVES 512
#define MAX_CPKGS 2048 /* the packages of all the containers' builds */
#define VALUE_MAX 480 /* a value of a configuration: its line stays under conf_read's 512 */
#define HIT_ROW    0       /* + a list's or the form's line */
#define HIT_TAB    100000  /* + the page */
#define HIT_LOWER  200000  /* the output/details pane */
#define HIT_BUTTON 300000  /* + a button of the form */
#define HIT_REMOVE 400000  /* + a shared folder row */
#define HIT_KEY    0x1000000 /* + the key a button stands for, with MODS(its modifiers) */
#define MODS(m)    ((m) << 16)

enum { UPDATES, CONTAINERS, HOST, PAGES };
static const char *const page_names[PAGES] = { N_("Updates"), N_("Containers"), N_("Host") };
static int page, sel[PAGES], log_from; /* the output: lines back from its end */
static int show_log; /* the job's output in the lower half, not the selected row's details */
static int pane_all; /* Ctrl+A on the pane: the next Ctrl+C copies all of it */
static char notice[512];
static int notice_error;
static int quit_asked; /* Ctrl+Q or the window's close, read in a prompt or a list: the program quits */

/* The plan: target, kind (repo, aur, rebuild, state; the app presets'
 * catalog, merge), what, old, new. */
struct row {
    char target[64], kind[16], what[200], old[80], new_[80];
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
 * origin); apps_on: rc.conf does not turn the app presets' updates off. */
static char source_line[600], apps_line[600];
static int apps_on, apps_missing;

struct container {
    char name[64], package[128], extras[VALUE_MAX + 1], command[256], arguments[256], network[8], camera[8];
    char directories[VALUE_MAX + 1], state[16], built[40];
    int prev, host, vm;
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
static int job;
static int job_result = -1;
static char job_label[160], job_log[512], job_state[16];
static double last_job_check;
/* Its kind and arguments (each followed by a NUL in job_args), to continue
 * it; job_kind "": it cannot be. */
#define JOB_ARGV (MAX_TARGETS + 8)
static char job_kind[24], job_args[4096], *job_argv[JOB_ARGV + 1];

/* The source signing keys the last job stopped for, in its output's order;
 * trusted: no longer in UNTRUSTED_KEYS. */
#define MAX_KEYS 32
struct wanted_key {
    char name[64], fpr[72], origin[600];
    int trusted;
};
static struct wanted_key wanted[MAX_KEYS];
static int nwanted;
static int log_cache_valid, log_cache_total;
static char log_cache_path[512];
static ino_t log_cache_ino;
static off_t log_cache_size;
static struct timespec log_cache_mtim;

static double pkg_now(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
    }
    return 0.0;
}

static char said[512]; /* the notice to copy: the last one said, not what a copy says of itself */

static void say_notice(int error, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void say_notice(int error, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(notice, sizeof notice, fmt, ap);
    va_end(ap);
    notice_error = error;
    snprintf(said, sizeof said, "%s", notice);
}

static int valid_packages(const char *s, int max);

static struct target *target(const char *name)
{
    for (int i = 0; i < ntargets; i++) {
        if (strcmp(targets[i].name, name) == 0) {
            return &targets[i];
        }
    }
    if (ntargets == MAX_TARGETS) {
        return NULL;
    }
    struct target *t = &targets[ntargets++];
    memset(t, 0, sizeof *t);
    snprintf(t->name, sizeof t->name, "%s", name);
    return t;
}

/* rc.conf's update_repo, update_branch, apps_repo, apps_branch into arg's
 * four values (none there: what they already are). */
static void source_value(const char *name, const char *value, void *arg)
{
    static const char *const keys[4] = { "update_repo", "update_branch", "apps_repo", "apps_branch" };
    char (*values)[256] = arg;
    for (int i = 0; i < 4; i++) {
        if (strcmp(name, keys[i]) == 0) {
            snprintf(values[i], 256, "%s", value);
        }
    }
}

/* The app presets' CATALOG: its origin and commit into arg's two values. */
static void catalog_value(const char *name, const char *value, void *arg)
{
    char (*values)[64] = arg;
    if (strcmp(name, "origin") == 0) {
        snprintf(values[0], 64, "%s", value);
    } else if (strcmp(name, "commit") == 0) {
        snprintf(values[1], 64, "%s", value);
    }
}

/* rc.conf's "", "0" or "off": no updates from there. */
static int repo_off(const char *repo)
{
    return !repo[0] || strcmp(repo, "0") == 0 || strcmp(repo, "off") == 0;
}

/* A repository and its branch as an update follows them, or off. */
static void follows(char *out, size_t size, const char *repo, const char *branch)
{
    if (repo_off(repo)) {
        snprintf(out, size, "%s", _("off"));
    } else {
        snprintf(out, size, "%.250s (%.120s)", repo, branch[0] ? branch : "main");
    }
}

/* The two lines of where updates come from: what is installed first, the
 * repository last (a long one cuts only itself). */
/* The first word of file path's first line, or "". */
static void read_word(const char *path, char *out, size_t size)
{
    base_read_line(path, out, size);
    out[strcspn(out, " \t\r\n")] = '\0';
}

static void load_sources(void)
{
    char rc[4][256] = { DEFAULT_UPDATE_REPO, "", DEFAULT_APPS_REPO, "" }, catalog[2][64] = { "", "" };
    char from[400], commit[64], pending[64], installed[160], path[512];
    conf_read(RC_FILE, source_value, rc);
    read_word(SOURCE_COMMIT, commit, sizeof commit);
    read_word(SOURCE_PENDING, pending, sizeof pending);
    follows(from, sizeof from, rc[0], rc[1]);
    if (commit[0] && pending[0]) { /* an update that stopped: in place, not all applied */
        snprintf(source_line, sizeof source_line, _("LOCachy source: %.7s installed, %.7s not finished; updates: %s"),
                 commit, pending, from);
    } else if (pending[0]) {
        snprintf(source_line, sizeof source_line,
                 _("LOCachy source: its commit is not recorded, %.7s not finished; updates: %s"), pending, from);
    } else if (commit[0]) {
        snprintf(source_line, sizeof source_line, _("LOCachy source: %.7s installed; updates: %s"), commit, from);
    } else {
        snprintf(source_line, sizeof source_line, _("LOCachy source: its commit is not recorded; updates: %s"), from);
    }
    snprintf(path, sizeof path, "%s/CATALOG", APPS_CATALOG);
    apps_missing = conf_read(path, catalog_value, catalog) < 0;
    if (apps_missing) {
        snprintf(installed, sizeof installed, "%s", _("none installed"));
    } else if (strcmp(catalog[0], "bootstrap") == 0) {
        snprintf(installed, sizeof installed, "%s", _("from the system, not yet from the apps repository"));
    } else if (strcmp(catalog[0], "medium") == 0) {
        snprintf(installed, sizeof installed, _("%.7s from the installation medium"), catalog[1][0] ? catalog[1] : "?");
    } else {
        snprintf(installed, sizeof installed, _("%.7s from the apps repository"), catalog[1][0] ? catalog[1] : "?");
    }
    follows(from, sizeof from, rc[2], rc[3]);
    apps_on = !repo_off(rc[2]);
    snprintf(apps_line, sizeof apps_line, _("App presets: %s; updates: %s"), installed, from);
}

/* Run argv directly (no shell) and capture stdout into a malloc'd,
 * NUL-terminated buffer (*out; the caller frees it), with env_key=env_val in
 * the child's environment when given. Returns the child's exit status, or -1
 * when it could not run, was killed, or wrote CAPTURE_MAX bytes or more (never
 * a silently cut answer). */
#define CAPTURE_MAX (8u << 20)
static int run_capture_env(char *const argv[], const char *env_key, const char *env_val, char **out)
{
    char *buf = malloc(CAPTURE_MAX), *saved = NULL;
    *out = NULL;
    if (!buf) return -1;
    if (env_key && env_val) { /* the child inherits it; this program is single-threaded here */
        const char *was = getenv(env_key);
        saved = was ? strdup(was) : NULL;
        setenv(env_key, env_val, 1);
    }
    int rc = base_run_capture(argv, buf, CAPTURE_MAX, NULL, 0, 0);
    if (env_key && env_val) {
        if (saved) setenv(env_key, saved, 1);
        else unsetenv(env_key);
        free(saved);
    }
    if (rc < 0 || rc >= 128 || strlen(buf) >= CAPTURE_MAX - 1) {
        free(buf);
        return -1;
    }
    *out = buf;
    return rc;
}

static void load_plan(void)
{
    char *f[5], *out = NULL;
    nrows = ntargets = 0;
    checked[0] = '\0';
    plan_failed = 0;
    target("host");
    target("locachy");
    if (apps_on) {
        target("apps");
    }
    char *argv[] = { (char *)PKG, "plan", "--cached", "--machine", NULL };
    int rc = run_capture_env(argv, NULL, NULL, &out);
    if (rc != 0) {
        plan_failed = 1;
        free(out);
        return;
    }
    for (char *s = out, *nl = NULL; s && *s; s = nl ? nl + 1 : NULL) {
        nl = strchr(s, '\n');
        if (nl) *nl = '\0';
        int n = base_split_tsv(s, f, 5);
        if (n >= 2 && strcmp(f[0], "checked") == 0) {
            snprintf(checked, sizeof checked, "%s", f[1]);
            continue;
        }
        if (n < 3 || nrows == MAX_ROWS) {
            continue;
        }
        struct row *r = &rows[nrows++];
        snprintf(r->target, sizeof r->target, "%s", f[0]);
        snprintf(r->kind, sizeof r->kind, "%s", f[1]);
        snprintf(r->what, sizeof r->what, "%s", f[2]);
        snprintf(r->old, sizeof r->old, "%s", n > 3 ? f[3] : "");
        snprintf(r->new_, sizeof r->new_, "%s", n > 4 ? f[4] : "");
        struct target *t = target(r->target);
        if (!t) {
            continue;
        }
        if (strcmp(r->kind, "repo") == 0) {
            t->repo++;
        } else if (strcmp(r->kind, "aur") == 0) {
            t->aur++;
        } else if (strcmp(r->kind, "missing") == 0) {
            t->missing++;
        } else if (strcmp(r->kind, "rebuild") == 0 || strcmp(r->kind, "local") == 0) {
            if (!t->rebuild++) {
                snprintf(t->why, sizeof t->why, strcmp(r->kind, "local") == 0 ?
                         _("local package %.180s") : "%.180s", r->what);
            }
        } else if (strcmp(r->kind, "merge") == 0) {
            t->merge++;
        } else if (strcmp(r->kind, "state") == 0) {
            snprintf(t->state, sizeof t->state, "%s", r->what);
        } else if (strcmp(r->kind, "note") == 0) { /* each one: the app presets can have two */
            size_t len = strlen(t->note);
            snprintf(t->note + len, sizeof t->note - len, "%s%s", len ? "; " : "", r->what);
        }
    }
    free(out);
    for (int i = 0; i < ntargets; i++) {
        struct target *t = &targets[i];
        t->marked = (t->repo || t->aur || t->rebuild || t->missing) &&
                    (!t->state[0] || strcmp(t->state, "closed") == 0);
    }
}

static void container_value(const char *name, const char *value, void *arg)
{
    struct container *c = arg;
    if (strcmp(name, "package") == 0) {
        snprintf(c->package, sizeof c->package, "%s", value);
    } else if (strcmp(name, "extras") == 0) {
        snprintf(c->extras, sizeof c->extras, "%s", value);
    } else if (strcmp(name, "command") == 0) {
        snprintf(c->command, sizeof c->command, "%s", value);
    } else if (strcmp(name, "arguments") == 0) {
        snprintf(c->arguments, sizeof c->arguments, "%s", value);
    } else if (strcmp(name, "network") == 0) {
        snprintf(c->network, sizeof c->network, "%s", value);
    } else if (strcmp(name, "camera") == 0) {
        snprintf(c->camera, sizeof c->camera, "%s", value);
    } else if (strcmp(name, "directories") == 0) {
        snprintf(c->directories, sizeof c->directories, "%s", value);
    } else if (strcmp(name, "host") == 0) {
        c->host = strcmp(value, "1") == 0;
    } else if (strcmp(name, "vm") == 0) {
        c->vm = strcmp(value, "1") == 0;
    }
}

static void built_value(const char *name, const char *value, void *arg)
{
    struct container *c = arg;
    if (strcmp(name, "date") == 0) {
        snprintf(c->built, sizeof c->built, "%s", value);
    }
}

/* Its app cgroup's state: closed (nothing in it, cgroup_populated), else
 * frozen or running (the same file's "frozen" key, which base has no reader
 * for). */
static void read_state(const char *name, char *out, size_t size)
{
    char path[160];
    snprintf(path, sizeof path, "/sys/fs/cgroup/app_%s/cgroup.events", name);
    snprintf(out, size, "%s", !cgroup_populated(path) ? "closed" : cgroup_frozen(path) ? "frozen" : "running");
}

static int by_name(const void *a, const void *b)
{
    return strcmp(((const struct container *)a)->name, ((const struct container *)b)->name);
}

static int by_cpkg(const void *a, const void *b)
{
    return strcmp(((const struct cpkg *)a)->name, ((const struct cpkg *)b)->name);
}

/* The packages its build installed (STATE/NAME/upper/var/lib/pacman/local,
 * as locachy-pkg reads them: the rest it has from the host), into cpkgs.
 * An entry without a desc (ALPM_DB_VERSION, the whiteout of a host package
 * it replaced) is none. */
static void load_packages(struct container *c)
{
    char path[512], desc[1024], *line = NULL;
    size_t cap = 0;
    snprintf(path, sizeof path, "%s/%s/upper/var/lib/pacman/local", STATE, c->name);
    c->pkg_first = ncpkgs;
    DIR *dir = opendir(path);
    struct dirent *e;
    while (dir && (e = readdir(dir)) != NULL) {
        snprintf(desc, sizeof desc, "%s/%s/desc", path, e->d_name);
        FILE *f = e->d_name[0] != '.' ? fopen(desc, "re") : NULL;
        struct cpkg p = { 0 };
        int tag = 0; /* the value under: 1 %NAME%, 2 %VERSION%, 3 %SIZE% */
        while (f && getline(&line, &cap, f) > 0) {
            line[strcspn(line, "\n")] = '\0';
            if (line[0] == '%') {
                tag = strcmp(line, "%NAME%") == 0 ? 1 : strcmp(line, "%VERSION%") == 0 ? 2 :
                      strcmp(line, "%SIZE%") == 0 ? 3 : 0;
                continue;
            }
            if (tag == 1) {
                snprintf(p.name, sizeof p.name, "%.63s", line);
            } else if (tag == 2) {
                snprintf(p.version, sizeof p.version, "%.63s", line);
            } else if (tag == 3) {
                p.bytes = atoll(line);
            }
            tag = 0;
        }
        if (f) {
            fclose(f);
        }
        if (!p.name[0]) {
            continue;
        }
        c->pkg_count++;
        c->pkg_bytes += p.bytes;
        if (ncpkgs < MAX_CPKGS) {
            cpkgs[ncpkgs++] = p;
            c->pkg_listed++;
        }
    }
    free(line);
    if (dir) {
        closedir(dir);
    }
    qsort(cpkgs + c->pkg_first, (size_t)c->pkg_listed, sizeof cpkgs[0], by_cpkg);
}

static void load_containers(void)
{
    nconts = ncpkgs = 0;
    DIR *dir = opendir(CONF_DIR);
    struct dirent *e;
    while (dir && (e = readdir(dir)) != NULL && nconts < MAX_TARGETS) {
        size_t len = strlen(e->d_name);
        if (len <= 5 || len - 5 >= sizeof conts[0].name || strcmp(e->d_name + len - 5, ".conf") != 0) {
            continue;
        }
        struct container *c = &conts[nconts];
        char path[512];
        struct stat st;
        memset(c, 0, sizeof *c);
        snprintf(c->name, sizeof c->name, "%.*s", (int)(len - 5), e->d_name);
        snprintf(path, sizeof path, "%s/%s", CONF_DIR, e->d_name);
        conf_read(path, container_value, c);
        if (c->vm) {
            continue; /* a VM app (vm="1") has no package build: it is not listed here */
        }
        nconts++;
        snprintf(path, sizeof path, "%s/%s/built", STATE, c->name);
        conf_read(path, built_value, c);
        snprintf(path, sizeof path, "%s/%s/upper.prev", STATE, c->name);
        c->prev = stat(path, &st) == 0;
        read_state(c->name, c->state, sizeof c->state);
        if (!c->host) load_packages(c);
    }
    if (dir) {
        closedir(dir);
    }
    qsort(conts, (size_t)nconts, sizeof conts[0], by_name);
}

static void load_host(void)
{
    char *f[4], *out = NULL;
    nleaves = nothers = nmissing = ndrift = 0;
    closure[0] = '\0';
    installed = -1;
    foreign = installed_bytes = 0;
    status_failed = 0;
    char *argv[] = { (char *)PKG, "status", "--machine", NULL };
    int rc = run_capture_env(argv, NULL, NULL, &out);
    if (rc != 0) {
        status_failed = 1;
        free(out);
        return;
    }
    for (char *s = out, *nl = NULL; s && *s; s = nl ? nl + 1 : NULL) {
        nl = strchr(s, '\n');
        if (nl) *nl = '\0';
        int n = base_split_tsv(s, f, 4);
        if (n < 2) {
            continue;
        }
        if (strcmp(f[0], "leaf") == 0 && nleaves < MAX_LEAVES) {
            snprintf(leaves[nleaves], sizeof leaves[0], "%s", f[1]);
            snprintf(leaf_versions[nleaves], sizeof leaf_versions[0], "%s", n > 2 ? f[2] : "");
            leaf_bytes[nleaves++] = n > 3 ? atoll(f[3]) : 0;
        } else if (strcmp(f[0], "closure") == 0) {
            snprintf(closure, sizeof closure, "%s", f[1]);
        } else if (strcmp(f[0], "installed") == 0) {
            installed = atoll(f[1]);
        } else if (strcmp(f[0], "foreign") == 0) {
            foreign = atoll(f[1]);
        } else if (strcmp(f[0], "bytes") == 0) {
            installed_bytes = atoll(f[1]);
        } else if (nothers < MAX_LEAVES) {
            nmissing += strcmp(f[0], "missing") == 0;
            ndrift += strcmp(f[0], "drift") == 0;
            snprintf(others[nothers++], sizeof others[0], "%-8.8s %.70s", f[0], f[1]);
        }
    }
    free(out);
}

/* What is installed on the host, in a line: how many, how much, of what. */
static void installed_summary(char *line, size_t size)
{
    char bytes[32];
    if (status_failed) {
        snprintf(line, size, "%s", _("Installed: unknown (locachy-pkg status failed)"));
        return;
    }
    if (installed < 0) {
        snprintf(line, size, "%s", _("Installed: unknown (locachy-pkg status gave nothing)"));
        return;
    }
    text_human_size(installed_bytes, bytes, sizeof bytes);
    snprintf(line, size, P_("Installed: %lld package, %s   %d declared, %s with what they need, "
                            "%lld foreign (AUR, LOCachy)   drift %d, missing %d",
                            "Installed: %lld packages, %s   %d declared, %s with what they need, "
                            "%lld foreign (AUR, LOCachy)   drift %d, missing %d", installed),
             installed, bytes, nleaves, closure[0] ? closure : "?", foreign, ndrift, nmissing);
}

static void load_all(void)
{
    load_sources();
    load_plan();
    load_containers();
    load_host();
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

/* Whether the container NAME is a host program (host="1"), read from its
 * configuration as it is now: a form may have saved it just before (a new
 * recipe is in no list yet). The job service checks the same again when it
 * takes the job. */
static int container_is_host(const char *name)
{
    struct container c;
    char path[512];
    if (!name[0] || strchr(name, '/')) {
        return 0;
    }
    memset(&c, 0, sizeof c);
    snprintf(path, sizeof path, "%s/%s.conf", CONF_DIR, name);
    conf_read(path, container_value, &c);
    return c.host;
}

/* The queue's kind of argv (PKG's or APP's command, its own arguments from
 * argv[2]); NULL if it is none. A host program's build is a host package
 * transaction: a kind of its own (app-host-build), in the package domain. */
static const char *job_kind_of(char *const argv[])
{
    static const char *const pkg[][2] = { { "install", "pkg-install" }, { "remove", "pkg-remove" },
                                          { "sync", "pkg-sync" }, { "plan", "pkg-plan" }, { "apply", "pkg-apply" },
                                          { "source-update", "locachy-source" } };
    static const char *const app[][2] = { { "build", "app-build" }, { "rollback", "app-rollback" },
                                          { "remove", "app-remove" } };
    int of_pkg = strcmp(argv[0], PKG) == 0;
    if (!argv[1] || (!of_pkg && strcmp(argv[0], APP) != 0)) {
        return NULL;
    }
    for (size_t i = 0; of_pkg && i < sizeof pkg / sizeof pkg[0]; i++) {
        if (strcmp(argv[1], pkg[i][0]) == 0) return pkg[i][1];
    }
    for (size_t i = 0; !of_pkg && i < sizeof app / sizeof app[0]; i++) {
        if (strcmp(argv[1], app[i][0]) == 0) {
            if (strcmp(app[i][1], "app-build") == 0 && argv[2] && container_is_host(argv[2])) {
                return "app-host-build";
            }
            return app[i][1];
        }
    }
    return NULL;
}

/* A system job of kind with args (continued: what was left of one that
 * stopped for keys), the one this program follows now. */
static void submit_job(const char *label, const char *kind, char *const args[], int continued)
{
    char why[256] = "";
    int id = 0, position = 0;
    if (job) {
        say_notice(1, _("Wait: %s is still running."), job_label);
        return;
    }
    if (jobs_submit(kind, (const char *const *)args, &id, &position, why, sizeof why) < 0) {
        say_notice(1, _("Cannot start %s: %s"), label, why);
        return;
    }
    job = id;
    job_result = -1;
    snprintf(job_state, sizeof job_state, "%s", position ? "queued" : "running");
    log_from = 0;
    show_log = 1;
    nwanted = 0;
    snprintf(job_label, sizeof job_label, "%s", label);
    jobs_log_path(id, job_log, sizeof job_log);
    log_cache_valid = 0;
    last_job_check = 0; /* a job just started or stopped: the next loop checks it */
    keep_args(kind, args);
    if (continued) {
        say_notice(0, _("%s: continuing; it goes on if you leave."), label);
    } else if (position) {
        say_notice(0, _("%s: queued (%d before it); it goes on if you leave."), label, position);
    } else {
        say_notice(0, _("%s: running; it goes on if you leave."), label);
    }
}

/* The job argv (PKG's or APP's command). */
static void start_job(const char *label, char *const argv[])
{
    const char *kind = job_kind_of(argv);
    if (!kind) {
        say_notice(1, _("Cannot start %s."), label);
        return;
    }
    submit_job(label, kind, argv + 2, 0);
}

/* A fingerprint, as locachy-build writes them: 40 or 64 hexadecimal digits,
 * upper case (nothing else goes into a command to copy). */
static int valid_fpr(const char *s)
{
    size_t n = strspn(s, "0123456789ABCDEF");
    return (n == 40 || n == 64) && s[n] == '\0';
}

static void key_source(const char *name, char *out, size_t size);

/* The source signing keys the last job stopped for: locachy-build's "Source
 * key to trust: NAME FINGERPRINT" lines in its output; how many. */
static int parse_keys(void)
{
    char *line = NULL, name[64], fpr[72], more;
    size_t cap = 0;
    FILE *f = job_log[0] ? fopen(job_log, "re") : NULL;
    nwanted = 0;
    while (f && getline(&line, &cap, f) > 0) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strncmp(line, "Source key to trust: ", 21) != 0 || sscanf(line + 21, "%63s %71s %c", name, fpr, &more) != 2 ||
            !valid_fpr(fpr) || !valid_packages(name, 1)) {
            continue;
        }
        int known = 0;
        for (int i = 0; i < nwanted && !known; i++) {
            known = strcmp(wanted[i].name, name) == 0 && strcmp(wanted[i].fpr, fpr) == 0;
        }
        if (!known && nwanted < MAX_KEYS) {
            memcpy(wanted[nwanted].name, name, sizeof name);
            memcpy(wanted[nwanted].fpr, fpr, sizeof fpr);
            key_source(name, wanted[nwanted].origin, sizeof wanted[nwanted].origin);
            wanted[nwanted++].trusted = 0;
        }
    }
    free(line);
    if (f) {
        fclose(f);
    }
    return nwanted;
}

/* Which of them a person has trusted since: locachy-build --trust-key takes
 * each one it trusts out of UNTRUSTED_KEYS. Without that file none is taken
 * as trusted. Read every line dynamically so fingerprints past 8 KiB are never
 * truncated into false "trusted now" status. */
static void wanted_keys_refresh(void)
{
    FILE *f = fopen(UNTRUSTED_KEYS, "re");
    if (!f) {
        for (int i = 0; i < nwanted; i++) {
            wanted[i].trusted = 0;
        }
        return;
    }
    int still_untrusted[MAX_KEYS] = { 0 };
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, f) > 0) {
        line[strcspn(line, "\r\n")] = '\0';
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t')) {
            line[--len] = '\0';
        }
        char *fpr = line + len;
        while (fpr > line && fpr[-1] != ' ' && fpr[-1] != '\t') {
            fpr--;
        }
        for (int i = 0; i < nwanted; i++) {
            if (strcmp(fpr, wanted[i].fpr) == 0) {
                still_untrusted[i] = 1;
            }
        }
    }
    int err = ferror(f) || !feof(f);
    free(line);
    fclose(f);
    for (int i = 0; i < nwanted; i++) {
        wanted[i].trusted = !err && !still_untrusted[i];
    }
}

static int wanted_keys_refresh_changed(void)
{
    int prev[MAX_KEYS];
    for (int i = 0; i < nwanted; i++) prev[i] = wanted[i].trusted;
    wanted_keys_refresh();
    for (int i = 0; i < nwanted; i++) {
        if (prev[i] != wanted[i].trusted) return 1;
    }
    return 0;
}

static int by_text(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* The command that trusts those not trusted yet, as locachy-build prints it
 * ("Trust them: ..."): their fingerprints sorted, each once; "" if none is
 * left. */
#define COMMAND_MAX (sizeof TRUST_TOOL + MAX_KEYS * 65)
static void trust_command(char *out, size_t size)
{
    const char *fprs[MAX_KEYS];
    int n = 0;
    for (int i = 0; i < nwanted; i++) {
        int known = wanted[i].trusted;
        for (int k = 0; k < n && !known; k++) {
            known = strcmp(fprs[k], wanted[i].fpr) == 0;
        }
        if (!known) {
            fprs[n++] = wanted[i].fpr;
        }
    }
    qsort(fprs, (size_t)n, sizeof fprs[0], by_text);
    size_t len = (size_t)snprintf(out, size, "%s", n ? TRUST_TOOL : "");
    for (int i = 0; i < n && len < size; i++) {
        len += (size_t)snprintf(out + len, size - len, " %s", fprs[i]);
    }
}

/* A fingerprint as gpg shows it: groups of four, two spaces at the middle. */
static void group_fpr(const char *fpr, char *out, size_t size)
{
    size_t n = strlen(fpr), len = 0;
    for (size_t i = 0; i < n && len + 3 < size; i++) {
        if (i && i % 4 == 0) {
            out[len++] = ' ';
            if (i == n / 2) {
                out[len++] = ' ';
            }
        }
        out[len++] = fpr[i];
    }
    out[len] = '\0';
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

/* The targets of locachy-pkg apply targets[0..n) its output says it has
 * applied ("===> NAME: done"): done[i] for targets[i]. */
static void targets_done(char *const targets[], int n, int *done)
{
    char *line = NULL;
    size_t cap = 0;
    FILE *f = job_log[0] ? fopen(job_log, "re") : NULL;
    while (f && getline(&line, &cap, f) > 0) {
        line[strcspn(line, "\r\n")] = '\0';
        size_t len = strlen(line);
        if (strncmp(line, "===> ", 5) != 0 || len < 11 || strcmp(line + len - 6, ": done") != 0) {
            continue;
        }
        for (int i = 0; i < n; i++) {
            if (strlen(targets[i]) == len - 11 && strncmp(line + 5, targets[i], len - 11) == 0) {
                done[i] = 1;
            }
        }
    }
    free(line);
    if (f) {
        fclose(f);
    }
}

/* g: the job that stopped for source signing keys, once a person has
 * trusted them, on from where it stopped (locachy-build checks them again,
 * and stops again for any not trusted), as a new job. locachy-pkg apply
 * keeps the plan it stopped with: the targets it applied are not applied
 * again, the others are, from that plan. Another job (a container's build,
 * an install) is asked for again as it was: its builds check their keys
 * before anything is built. */
static void continue_job(void)
{
    char args[sizeof job_args], *argv[JOB_ARGV + 1], label[160], kind[sizeof job_kind];
    int n = 0, done[JOB_ARGV] = { 0 };
    if (!job_kind[0]) {
        say_notice(1, _("%s cannot be continued: its arguments were not kept."), job_label);
        return;
    }
    memcpy(args, job_args, sizeof args); /* submit_job keeps the new ones in job_args */
    for (; job_argv[n]; n++) {
        argv[n] = args + (job_argv[n] - job_args);
    }
    argv[n] = NULL;
    if (n > 0 && strcmp(job_kind, "pkg-apply") == 0) {
        int kept = 0;
        targets_done(argv, n, done);
        for (int i = 0; i < n; i++) {
            if (!done[i]) {
                argv[kept++] = argv[i];
            }
        }
        if (kept > 0) { /* none left: all of them again, never apply without targets (all of the plan) */
            argv[kept] = NULL;
        }
    }
    snprintf(label, sizeof label, "%s", job_label);
    snprintf(kind, sizeof kind, "%s", job_kind);
    submit_job(label, kind, argv, 1);
}

/* A job's label as start_job's callers give it, from its kind and
 * arguments (a new run of this program knows the job from the queue). */
static void label_of(const struct jobs_row *r, char *out, size_t size)
{
    char name[sizeof r->args];
    const char *a = r->args;
    size_t len = strlen(a);
    int host = 0, data = len > 7 && strcmp(a + len - 7, " --data") == 0;
    snprintf(name, sizeof name, "%.*s", (int)(data ? len - 7 : len), a); /* a container's name alone */
    for (int i = 0; i < nconts; i++) {
        host |= strcmp(conts[i].name, a) == 0 && conts[i].host;
    }
    if (strcmp(r->kind, "pkg-apply") == 0) {
        snprintf(out, size, "%s %s", _("Apply:"), a);
    } else if (strcmp(r->kind, "pkg-plan") == 0) {
        snprintf(out, size, "%s", _("check for updates"));
    } else if (strcmp(r->kind, "locachy-source") == 0) {
        snprintf(out, size, "%s", _("update LOCachy source"));
    } else if (strcmp(r->kind, "pkg-sync") == 0) {
        snprintf(out, size, "%s", _("bring the host to its manifest"));
    } else if (strcmp(r->kind, "pkg-install") == 0) {
        snprintf(out, size, _("add %s to the host"), a);
    } else if (strcmp(r->kind, "pkg-remove") == 0) {
        snprintf(out, size, _("remove %s from the host"), a);
    } else if (strcmp(r->kind, "pkg-swap") == 0) {
        snprintf(out, size, "swap %s", a);
    } else if (strcmp(r->kind, "kernel-select") == 0) {
        snprintf(out, size, "kernel select %s", a);
    } else if (strcmp(r->kind, "kernel-headers") == 0) {
        snprintf(out, size, "kernel headers %s", a);
    } else if (strcmp(r->kind, "repos-rank") == 0) {
        snprintf(out, size, "%s", "locachy-repos rank");
    } else if (strcmp(r->kind, "repos-rank-due") == 0) {
        snprintf(out, size, "%s", "locachy-repos rank --due");
    } else if (strcmp(r->kind, "repos-set") == 0) {
        snprintf(out, size, "locachy-repos %s", a);
    } else if (strcmp(r->kind, "boot") == 0) {
        snprintf(out, size, "%s", "locachy-boot");
    } else if (strcmp(r->kind, "app-build") == 0 || strcmp(r->kind, "app-host-build") == 0) {
        snprintf(out, size, host ? _("install %s on the host") : _("build %s"), a);
    } else if (strcmp(r->kind, "app-rollback") == 0) {
        snprintf(out, size, _("roll back %s"), a);
    } else if (strcmp(r->kind, "app-remove") == 0) {
        snprintf(out, size, data ? _("remove %s and its home") : _("remove %s"), name);
    } else {
        snprintf(out, size, "%s %s", r->kind, a);
    }
}

/* locachy-jobs cuts ROW.args at ROW_ARGS (400 bytes, copy_cut): if r->args is
 * close to that limit, splitting it could resubmit a truncated package or
 * container name as a different valid target, so refuse to continue it. */
#define JOBS_ROW_ARGS_SAFE 390

static void bind_job_row(const struct jobs_row *r)
{
    char text[sizeof r->args], *args[JOB_ARGV + 1], *save = NULL;
    int k = 0;
    label_of(r, job_label, sizeof job_label);
    jobs_log_path(r->id, job_log, sizeof job_log);
    if (strlen(r->args) >= JOBS_ROW_ARGS_SAFE) {
        job_kind[0] = '\0';
        job_argv[0] = NULL;
        return;
    }
    snprintf(text, sizeof text, "%s", r->args);
    for (char *w = strtok_r(text, " ", &save); w && k < JOB_ARGV; w = strtok_r(NULL, " ", &save)) {
        args[k++] = w;
    }
    args[k] = NULL;
    keep_args(r->kind, args);
}

/* Pick the running/stopping job first, else the earliest queued job, else (when
 * allow_ended) the newest ended job of our own. */
static const struct jobs_row *pick_job_row(const struct jobs_row *rows, int n, int allow_ended)
{
    const struct jobs_row *queued_row = NULL;
    for (int i = 0; i < n; i++) {
        if (!jobs_ended(&rows[i]) && rows[i].position == 0) return &rows[i];
        if (!jobs_ended(&rows[i]) && !queued_row) queued_row = &rows[i];
    }
    if (queued_row) return queued_row;
    return allow_ended && n > 0 ? &rows[n - 1] : NULL;
}

/* The active job in the queue (including one started from settings or
 * firmware), or the last job this program asked for (stopped for source
 * signing keys, or its output for l). */
static void find_job(void)
{
    static struct jobs_row rows[JOBS_ROWS_MAX];
    int n = jobs_mine(rows, JOBS_ROWS_MAX);
    const struct jobs_row *r = pick_job_row(rows, n, 1);
    if (!r) {
        return;
    }
    bind_job_row(r);
    if (!jobs_ended(r)) {
        job = r->id;
        snprintf(job_state, sizeof job_state, "%s", r->state);
        say_notice(0, _("%s: %s; it goes on if you leave."), job_label, jobs_state_label(r->state));
    } else if (strcmp(r->state, "keys") == 0 && parse_keys()) {
        wanted_keys_refresh();
        job_result = 1;
        show_log = 1;
        say_notice(1, _("%s: stopped for source signing keys to trust (below); none is trusted by itself."), job_label);
    }
    log_cache_valid = 0;
    last_job_check = pkg_now();
}

/* Returns 1 if job/key state changed and the screen should redraw. */
static int check_job(void)
{
    struct jobs_row r;
    char why[256];
    last_job_check = pkg_now();
    if (!job) {
        int changed = 0;
        if (nwanted) {
            changed = wanted_keys_refresh_changed();
        }
        static struct jobs_row rows[JOBS_ROWS_MAX];
        int n = jobs_mine(rows, JOBS_ROWS_MAX);
        const struct jobs_row *active_row = pick_job_row(rows, n, 0);
        if (active_row) {
            bind_job_row(active_row);
            job = active_row->id;
            job_result = -1;
            nwanted = 0;
            log_cache_valid = 0;
            snprintf(job_state, sizeof job_state, "%s", active_row->state);
            say_notice(0, _("%s: %s; it goes on if you leave."), job_label, jobs_state_label(active_row->state));
            return 1;
        }
        return changed;
    }
    if (jobs_status(job, &r, why, sizeof why) < 0) {
        return 0;
    }
    if (!jobs_ended(&r)) {
        int changed = strcmp(job_state, r.state) != 0;
        snprintf(job_state, sizeof job_state, "%s", r.state); /* queued until the one before it ends */
        return changed;
    }
    int ok = strcmp(r.state, "done") == 0;
    job_result = ok ? 0 : strcmp(r.state, "cancelled") == 0 ? 2 : 1;
    job = 0;
    log_cache_valid = 0;
    if (!ok && parse_keys()) {
        wanted_keys_refresh();
        /* Not a failure: a person's decision, which nothing makes by itself. */
        say_notice(1, _("%s: stopped for source signing keys to trust (below); none is trusted by itself."), job_label);
    } else if (job_result == 2) {
        /* TRANSLATORS: home is the program's name; keep it. */
        say_notice(1, _("%s: stopped from home; its output is below."), job_label);
    } else if (ok) {
        if (strcmp(r.kind, "locachy-source") == 0) {
            /* TRANSLATORS: c is the c key; keep it. */
            say_notice(0, _("%s: done; c checks updates."), job_label);
        } else {
            say_notice(0, _("%s: done."), job_label);
        }
    } else if (strcmp(r.kind, "pkg-plan") == 0) {
        /* A Check that fails leaves the others' updates unchecked: say where the
         * updater's own way is (u), whatever the reason (its output is below). */
        /* TRANSLATORS: u is the u key; keep it. */
        say_notice(1, _("%s: failed; u updates LOCachy's source and updater alone. Output below (and in %s)."),
                   job_label, job_log);
    } else {
        say_notice(1, _("%s: failed; its output is below (and in %s)."), job_label, job_log);
    }
    load_all();
    char build_prefix[32];
    snprintf(build_prefix, sizeof build_prefix, _("build %s"), "");
    size_t blen = strlen(build_prefix);
    for (int i = 0; ok && blen > 0 && strncmp(job_label, build_prefix, blen) == 0 && i < nconts; i++) {
        if (strcmp(conts[i].name, job_label + blen) == 0 && !conts[i].command[0]) {
            /* TRANSLATORS: Enter is the Enter key; keep it. */
            say_notice(0, _("%s built; its command is not set: Enter, then Command, lists what its packages run."),
                       conts[i].name);
        }
    }
    return 1;
}

/* The job's output as the pane has it: its last 32 KiB, read into log_buf,
 * a line each in log_all (a line rewritten with \r: its last form); how
 * many. */
#define LOG_LINES 2048
static char log_buf[32768], *log_all[LOG_LINES];

static int log_file_changed(void)
{
    if (!job_log[0]) {
        return log_cache_valid && log_cache_total > 0;
    }
    struct stat st;
    if (stat(job_log, &st) < 0) {
        return log_cache_valid && log_cache_total > 0;
    }
    if (!log_cache_valid || strcmp(log_cache_path, job_log) != 0) {
        return 1;
    }
    return log_cache_ino != st.st_ino ||
           log_cache_size != st.st_size ||
           log_cache_mtim.tv_sec != st.st_mtim.tv_sec ||
           log_cache_mtim.tv_nsec != st.st_mtim.tv_nsec;
}

static int log_split(void)
{
    if (!job_log[0]) {
        log_cache_valid = 0;
        log_cache_total = 0;
        return 0;
    }
    struct stat st;
    if (stat(job_log, &st) < 0) {
        log_cache_valid = 0;
        log_cache_total = 0;
        return 0;
    }
    if (log_cache_valid &&
        strcmp(log_cache_path, job_log) == 0 &&
        log_cache_ino == st.st_ino &&
        log_cache_size == st.st_size &&
        log_cache_mtim.tv_sec == st.st_mtim.tv_sec &&
        log_cache_mtim.tv_nsec == st.st_mtim.tv_nsec) {
        return log_cache_total;
    }
    int fd = open(job_log, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        log_cache_valid = 0;
        log_cache_total = 0;
        return 0;
    }
    if (fstat(fd, &st) < 0) {
        close(fd);
        log_cache_valid = 0;
        log_cache_total = 0;
        return 0;
    }
    off_t end = st.st_size;
    off_t start = end > (off_t)sizeof log_buf - 1 ? end - (off_t)sizeof log_buf + 1 : 0;
    ssize_t got = pread(fd, log_buf, sizeof log_buf - 1, start);
    close(fd);
    int count = 0;
    if (got > 0) {
        log_buf[got] = '\0';
        char *save = NULL;
        for (char *s = strtok_r(log_buf, "\n", &save); s && count < LOG_LINES; s = strtok_r(NULL, "\n", &save)) {
            char *cr = strrchr(s, '\r');
            while (cr && cr[1] == '\0' && cr > s) { /* a line ending in \r */
                *cr = '\0';
                cr = strrchr(s, '\r');
            }
            log_all[count++] = cr ? cr + 1 : s;
        }
    }
    snprintf(log_cache_path, sizeof log_cache_path, "%s", job_log);
    log_cache_ino = st.st_ino;
    log_cache_size = st.st_size;
    log_cache_mtim = st.st_mtim;
    log_cache_total = count;
    log_cache_valid = 1;
    return count;
}

/* Scrolling bounds of the output pane as last drawn, after any key notices. */
static int log_max_scroll, log_visible_rows;

static void scroll_log(int delta)
{
    log_from += delta;
    if (log_from < 0) log_from = 0;
    if (log_from > log_max_scroll) log_from = log_max_scroll;
}

static int list_len(void)
{
    return page == UPDATES ? ntargets : page == CONTAINERS ? nconts : nleaves;
}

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
        ui_pad(nbuf, sizeof nbuf, strcmp(c->network, "1") == 0 ? C_("row", "network") : "", 8);
        ui_pad(cbuf, sizeof cbuf, c->host ? _("host") : strcmp(c->camera, "1") == 0 ? C_("row", "camera") : "", 7);
        snprintf(bbuf, sizeof bbuf, _("built %s"), ui_pad(bpad, sizeof bpad, c->built[0] ? c->built : _("never"), 19));
        pbuf[0] = '\0';
        if (c->host) {
            snprintf(pbuf, sizeof pbuf, "%s", _("packages on the host"));
        } else if (c->built[0] || c->pkg_count) { /* what its build installed over the host's */
            text_human_size(c->pkg_bytes, bytes, sizeof bytes);
            snprintf(pbuf, sizeof pbuf, P_("%d package, %s", "%d packages, %s", c->pkg_count), c->pkg_count, bytes);
        }
        snprintf(line, size, "%-12.12s %s %s %s %s %s%s  %s %.200s", c->name, sbuf, nbuf, cbuf,
                 ui_pad(ppad, sizeof ppad, pbuf, 22), bbuf, c->prev ? _(" (previous kept)") : "", c->package, c->extras);
    } else {
        char vbuf[96], bytes[32];
        text_human_size(leaf_bytes[i], bytes, sizeof bytes);
        *dim = !leaf_versions[i][0];
        snprintf(line, size, "%-32.32s %s %10s", leaves[i],
                 ui_pad(vbuf, sizeof vbuf, leaf_versions[i][0] ? leaf_versions[i] : _("not installed"), 28),
                 leaf_versions[i][0] ? bytes : "");
    }
}

static uint32_t log_color(const char *s)
{
    if (strncmp(s, "===>", 4) == 0 || strncmp(s, "==>", 3) == 0 || strncmp(s, "::", 2) == 0) {
        return ACCENT_TEXT;
    }
    if (strcasestr(s, "error") || strcasestr(s, "failed") || strcasestr(s, "fatal")) {
        return ERROR;
    }
    return strcasestr(s, "warning") ? WARN : FG;
}

/* The pane's title: a bar across, apart from the lists above; with Y when
 * the pane has something to copy. */
static void pane_title(int row, const char *text, int copy)
{
    char line[700];
    /* TRANSLATORS: Ctrl+A and Ctrl+C are key names; keep them. */
    snprintf(line, sizeof line, "%s%s%s", text, copy ? "   " : "", copy ? _("Ctrl+A, Ctrl+C: copy all") : "");
    uint32_t bg = theme_rgb(THEME_PANEL, 0x808890), fg = theme_rgb(THEME_FG, 0x101820);
    screen_fill(0, row, screen_cols(), 1, bg);
    textsel_put(1, row, line, fg, bg);
}

/* A line of the pane at row *r (and the row after it next), above bottom. */
static void pane_put(int *r, int bottom, int col, const char *text, uint32_t color)
{
    if (*r < bottom) {
        textsel_put(col, (*r)++, text, color, PANE);
    }
}

/* text from row *r at col, cut into lines as wide as the pane has room for
 * from col (by cells: a fingerprint's origin, an address with no space to
 * break at). */
static void pane_wrap(int *r, int bottom, int col, const char *text, uint32_t color)
{
    char line[600], ch[5];
    int width = screen_cols() - col - 1 > 8 ? screen_cols() - col - 1 : 8;
    while (*text && *r < bottom) {
        size_t n = 0;
        int cells = 0;
        while (text[n]) {
            size_t len = 1;
            while (len < 4 && ((unsigned char)text[n + len] & 0xC0) == 0x80) len++;
            memcpy(ch, text + n, len);
            ch[len] = '\0';
            int w = ui_cells(ch);
            if (n > 0 && (cells + w > width || n + len >= sizeof line)) break;
            cells += w;
            n += len;
        }
        snprintf(line, sizeof line, "%.*s", (int)n, text);
        pane_put(r, bottom, col, line, color);
        text += n;
    }
}

/* Where the command's line starting at command is cut, width cells wide: at
 * a space, never inside a fingerprint. */
static size_t command_cut(const char *command, int width)
{
    size_t len = strlen(command), cut = len;
    if ((int)len > width && width > 2) {
        for (cut = (size_t)width - 2; cut > 0 && command[cut] != ' '; cut--) {
        }
        cut = cut ? cut : strcspn(command, " ");
    }
    return cut;
}

/* How many rows draw_command takes for command. */
static int command_rows(const char *command)
{
    int n = 0;
    while (*command) {
        size_t cut = command_cut(command, screen_cols() - 8);
        command += cut + (command[cut] == ' ');
        n++;
    }
    return n;
}

/* The command that trusts the keys, from row r: a line, or more when it is
 * wider than the pane, each but the last ending in " \" (a shell takes them
 * as one, selected and pasted together): the row after it. */
static int draw_command(int r, int bottom, const char *command)
{
    char line[COMMAND_MAX + 8];
    int width = screen_cols() - 8, col = 4;
    while (*command && r < bottom) {
        size_t cut = command_cut(command, width);
        snprintf(line, sizeof line, "%.*s%s", (int)cut, command, command[cut] ? " \\" : "");
        pane_put(&r, bottom, col, line, ACCENT_TEXT);
        command += cut + (command[cut] == ' ');
        col = 6;
    }
    return r;
}

/* The source signing keys the job stopped for, from row r of the pane: each
 * one's package, fingerprint and where it comes from; the command that
 * trusts those not trusted yet, or, all trusted, how to go on. The row after
 * them. */
/* Key i's line (package, fingerprint as gpg groups it, whether trusted now)
 * into line, its origin's into origin; the origin's column after the line's
 * start. */
static int key_lines(int i, char *line, size_t lsize, char *origin, size_t osize)
{
    char fpr[96], pad[160];
    group_fpr(wanted[i].fpr, fpr, sizeof fpr);
    ui_pad(pad, sizeof pad, wanted[i].name, 24);
    snprintf(line, lsize, "%s %s%s%s", pad, fpr, wanted[i].trusted ? "   " : "",
             wanted[i].trusted ? _("trusted now") : "");
    snprintf(origin, osize, "%s", wanted[i].origin);
    return ui_cells(pad) + 1;
}

static const char *keys_waiting(void)
{
    return _("Waiting for you: source signing keys to trust. None is trusted by itself.");
}

static const char *keys_all_trusted(void)
{
    /* TRANSLATORS: g is the g key; keep it. */
    return _("All of them are trusted now: g continues where it stopped.");
}

static const char *keys_check(void)
{
    return _("Check each with its upstream project; then run this as root (admin, from home):");
}

static const char *keys_then(void)
{
    /* TRANSLATORS: y and g are the y and g keys; keep them. */
    return _("Ctrl+C copies the command; once they are trusted, g continues where it stopped.");
}

/* The keys and their origins whole (each origin wrapped to the pane, not
 * cut at its edge), the rows of what follows them kept for it: the command
 * and how to go on are never pushed out of a short pane by long origins. */
static int draw_keys(int r, int bottom)
{
    char line[600], origin[600], command[COMMAND_MAX];
    trust_command(command, sizeof command);
    pane_put(&r, bottom, 2, keys_waiting(), WARN);
    int tail = command[0] ? command_rows(command) + 2 : 1;
    int keys_bottom = bottom - tail > r ? bottom - tail : bottom;
    for (int i = 0; i < nwanted; i++) {
        int at = key_lines(i, line, sizeof line, origin, sizeof origin);
        pane_put(&r, keys_bottom, 4, line, wanted[i].trusted ? DIM : FG);
        pane_wrap(&r, keys_bottom, 4 + at, origin, DIM);
    }
    if (!command[0]) {
        pane_put(&r, bottom, 2, keys_all_trusted(), ACCENT_TEXT);
        return r;
    }
    pane_put(&r, bottom, 2, keys_check(), FG);
    r = draw_command(r, bottom, command);
    pane_put(&r, bottom, 2, keys_then(), DIM);
    return r;
}

/* What draw_keys shows, a line each, as text (the command on one line). */
static void key_list_text(FILE *out)
{
    char line[600], origin[600], command[COMMAND_MAX];
    wanted_keys_refresh();
    trust_command(command, sizeof command);
    fprintf(out, "%s\n", keys_waiting());
    for (int i = 0; i < nwanted; i++) {
        int at = key_lines(i, line, sizeof line, origin, sizeof origin);
        fprintf(out, "  %s\n  %*s%s\n", line, at, "", origin);
    }
    if (command[0]) {
        fprintf(out, "%s\n  %s\n%s\n", keys_check(), command, keys_then());
    } else {
        fprintf(out, "%s\n", keys_all_trusted());
    }
}

#define CONT_ITEMS 10 /* the lines of a container's configuration and build in its details */

/* How many lines a container's details have: its configuration and build,
 * what its build installed in all, then those packages (under a header),
 * one a line. */
static int detail_lines(const struct container *c)
{
    return CONT_ITEMS + 1 + (c->pkg_listed ? 1 + c->pkg_listed : 0);
}

/* The i-th line of a container's details into line: its colour. */
static uint32_t detail_line(const struct container *c, int i, char *line, size_t size)
{
    char kbuf[48], vbuf[96], bytes[32];
    if (i < CONT_ITEMS) {
        /* TRANSLATORS: r is the r key; keep it. */
        const char *items[CONT_ITEMS][2] = {
            { _("package"), c->package }, { _("extras"), c->extras },
            { _("command"), c->command }, { _("arguments"), c->arguments },
            { C_("detail", "network"), strcmp(c->network, "1") == 0 ? _("yes (locachy-net)") : _("no") },
            { c->host ? _("Access") : C_("detail", "camera"), c->host ? _("real system and full home") :
                strcmp(c->camera, "1") == 0 ? _("yes (the cameras, as they come and go)") : _("no") },
            { c->host ? _("devices") : _("directories"), c->host ? _("by your permissions") : c->directories },
            { _("state"), base_app_state_label(c->state) }, { _("built"), c->built[0] ? c->built : _("never") },
            { _("previous build"), c->prev ? _("kept (r rolls back to it)") : _("none") },
        };
        snprintf(line, size, "%s %s", ui_pad(kbuf, sizeof kbuf, items[i][0], 15), items[i][1]);
        return FG;
    }
    text_human_size(c->pkg_bytes, bytes, sizeof bytes);
    if (i == CONT_ITEMS && c->host) {
        snprintf(line, size, "%s", _("Its packages are on the host; their versions and sizes are on the Host page."));
        return DIM;
    } else if (i == CONT_ITEMS && !c->built[0] && !c->pkg_count) {
        snprintf(line, size, "%s", _("Not built yet: no build has installed anything"));
        return DIM;
    } else if (i == CONT_ITEMS && !c->pkg_count) {
        snprintf(line, size, "%s", _("Its build installed nothing: all its packages are the host's"));
        return DIM;
    } else if (i == CONT_ITEMS) {
        snprintf(line, size, P_("Its build installed %d package, %s; the rest is the host's",
                                "Its build installed %d packages, %s; the rest is the host's", c->pkg_count),
                 c->pkg_count, bytes);
        return ACCENT_TEXT;
    } else if (i == CONT_ITEMS + 1) { /* a header over the columns, as the Host page's */
        snprintf(line, size, "%-32.32s %s %10s", _("Package"), ui_pad(vbuf, sizeof vbuf, _("Version"), 28), _("Size"));
        return DIM;
    }
    const struct cpkg *p = &cpkgs[c->pkg_first + i - CONT_ITEMS - 2];
    text_human_size(p->bytes, bytes, sizeof bytes);
    snprintf(line, size, "%-32.32s %s %10s", p->name, ui_pad(vbuf, sizeof vbuf, p->version, 28), bytes);
    return FG;
}

/* A row of the plan as the details show it into line: its colour. */
static uint32_t update_line(const struct row *w, char *line, size_t size)
{
    if (strcmp(w->kind, "note") == 0) {
        snprintf(line, size, "%s", w->what);
        return WARN;
    } else if (strcmp(w->kind, "missing") == 0) {
        snprintf(line, size, _("install %-36.100s declared, not installed"), w->what);
    } else if (strcmp(w->kind, "local") == 0) {
        snprintf(line, size, _("local %-30.100s %.200s (installed %.80s)"), w->what, w->new_, w->old);
    } else if (strcmp(w->kind, "rebuild") == 0 && (w->old[0] || w->new_[0])) {
        snprintf(line, size, _("rebuild: %s (%s -> %s)"), w->what, w->old, w->new_);
    } else if (strcmp(w->kind, "rebuild") == 0) {
        snprintf(line, size, _("rebuild: %s"), w->what);
    } else if (strcmp(w->kind, "catalog") == 0) { /* the app presets: which commit */
        snprintf(line, size, "%.120s: %.40s -> %.7s", w->what, w->old, w->new_);
    } else if (strcmp(w->kind, "merge") == 0) {
        snprintf(line, size, _("%s follows its new preset: %s"), w->what, w->old);
    } else {
        snprintf(line, size, "%-5s %-36s %s -> %s", w->kind, w->what, w->old, w->new_);
    }
    return FG;
}

/* The lower pane, on a background of its own under a title bar: the job's
 * output (while it runs, or l; stopped for source signing keys, those
 * first), else the selected row's details (on Host: how the system stands
 * to its manifest; of a container, its packages too, scrolled by
 * details_from). */
static void draw_lower(int top, int height)
{
    char line[512];
    int r = top + 1, bottom = top + height;
    screen_fill(0, top, screen_cols(), height, PANE);
    log_visible_rows = 0;
    if (job || show_log) {
        int stopped = !job && nwanted;
        if (stopped) {
            r = draw_keys(r, bottom);
        }
        int total = log_split();
        log_visible_rows = bottom > r ? bottom - r : 0;
        if (log_visible_rows > 64) log_visible_rows = 64;
        log_max_scroll = total > log_visible_rows ? total - log_visible_rows : 0;
        scroll_log(0);
        int last = total - log_from, first = last > log_visible_rows ? last - log_visible_rows : 0;
        const char *how = job ? jobs_state_label(job_state[0] ? job_state : "running") :
                          stopped ? _("stopped") : job_result == 0 ? _("done") :
                          job_result == 1 ? _("failed") : job_result == 2 ? _("ended") : "";
        char where[64] = "";
        if (first < last) {
            snprintf(where, sizeof where, _("lines %d-%d of %d"), first + 1, last, total);
        }
        /* TRANSLATORS: PgUp/PgDn and l are key names; keep them. */
        snprintf(line, sizeof line, _("Output: %s%s%s%s   %s   PgUp/PgDn: scroll   l: %s"),
                 job || job_result >= 0 ? job_label : total ? _("the last job") : _("no job yet"),
                 how[0] ? " (" : "", how, how[0] ? ")" : "", where, page == HOST ? _("the manifest") : _("details"));
        pane_title(top, line, total > 0);
        for (int i = first; i < last; i++) {
            char text[256];
            snprintf(text, sizeof text, "%s", log_all[i]);
            pane_put(&r, bottom, 2, text, log_color(text));
        }
        return;
    }
    if (page == HOST) {
        /* TRANSLATORS: l is the l key; keep it. */
        snprintf(line, sizeof line, P_("%s: %d declared, %s installed with what they need   l: output",
                                       "%s: %d declared, %s installed with what they need   l: output", nleaves),
                 MANIFEST, nleaves, closure[0] ? closure : "?");
        pane_title(top, line, 1);
        if (status_failed) {
            pane_put(&r, bottom, 2, _("Could not read host package status (locachy-pkg status failed)."), ERROR);
        } else if (nothers == 0) {
            pane_put(&r, bottom, 2, _("The system is as the manifest says."), DIM);
        } else {
            for (int i = 0; i < nothers && r < bottom; i++) {
                uint32_t color = strncmp(others[i], "missing", 7) == 0 ? ERROR : FG;
                pane_put(&r, bottom, 2, others[i], color);
            }
        }
        return;
    }
    if (page == UPDATES && sel[page] < ntargets) {
        struct target *t = &targets[sel[page]];
        int first_match = -1;
        for (int k = 0; k < nrows; k++) {
            if (strcmp(rows[k].target, t->name) == 0 && strcmp(rows[k].kind, "state") != 0) {
                first_match = k;
                break;
            }
        }
        /* TRANSLATORS: l is the l key; keep it. */
        snprintf(line, sizeof line, _("Details: %s   l: output"), t->name);
        pane_title(top, line, first_match >= 0);
        if (first_match >= 0) {
            for (int k = first_match; k < nrows && r < bottom; k++) {
                const struct row *w = &rows[k];
                if (strcmp(w->target, t->name) == 0 && strcmp(w->kind, "state") != 0) {
                    uint32_t color = update_line(w, line, sizeof line);
                    pane_put(&r, bottom, 2, line, color);
                }
            }
        }
    } else if (page == CONTAINERS && sel[page] < nconts) {
        struct container *c = &conts[sel[page]];
        if (strcmp(details_name, c->name) != 0) { /* another one: from its first line */
            snprintf(details_name, sizeof details_name, "%s", c->name);
            details_from = 0;
        }
        details_total = detail_lines(c);
        details_rows = height - 1 > 0 ? height - 1 : 0;
        int most = details_total > details_rows ? details_total - details_rows : 0;
        details_from = details_from < 0 ? 0 : details_from > most ? most : details_from;
        /* TRANSLATORS: l is the l key; keep it. */
        snprintf(line, sizeof line, _("Details: %s   l: output"), c->name);
        if (most > 0) { /* more than the pane holds: which lines, and how to see the rest */
            char where[64];
            size_t len = strlen(line);
            snprintf(where, sizeof where, _("lines %d-%d of %d"), details_from + 1, details_from + details_rows,
                     details_total);
            /* TRANSLATORS: PgUp/PgDn are key names; keep them. */
            snprintf(line + len, sizeof line - len, "   %s   %s", where, _("PgUp/PgDn: scroll"));
        }
        pane_title(top, line, 1);
        for (int i = details_from; i < details_total && r < bottom; i++) {
            uint32_t color = detail_line(c, i, line, sizeof line);
            pane_put(&r, bottom, 2, line, color);
        }
    } else {
        pane_title(top, page == CONTAINERS ? _("Details") : _("Details: nothing selected"), 0);
    }
}

static void show_notice(int error, const char *text)
{
    snprintf(notice, sizeof notice, "%s", text);
    notice_error = error;
}

/* text to the clipboard, or (primary) to the primary selection; the notice
 * says what was copied, or why not, without becoming the notice to copy. */
static void copy_text(int primary, const char *text)
{
    char msg[512];
    int failed = textsel_copy(primary, text, msg, sizeof msg) == 1; /* 2: partly copied, said in msg */
    if (msg[0]) {
        show_notice(failed, msg);
    }
}

/* Ctrl+C: what is selected; else, stopped for source signing keys, the
 * command that trusts those not trusted yet; else the notice. */
static void copy_key(void)
{
    char command[COMMAND_MAX];
    char *text = textsel_get();
    command[0] = '\0';
    if (!job && nwanted) {
        wanted_keys_refresh();
        trust_command(command, sizeof command);
    }
    if (text && text[0]) {
        copy_text(0, text);
    } else if (command[0]) {
        copy_text(0, command);
    } else if (said[0]) {
        copy_text(0, said);
    } else {
        show_notice(0, _("Nothing selected: drag over text, or double-click a word, or triple-click a line."));
    }
    free(text);
}

/* Y: all the lower pane holds, a line each: the job's output (its lines the
 * pane counts), after the source signing keys it stopped for, with where
 * they come from; or the details. */
static void copy_pane(void)
{
    char *text = NULL, line[512];
    size_t size = 0;
    FILE *out = open_memstream(&text, &size);
    if (!out) {
        return;
    }
    if (job || show_log) {
        if (!job && nwanted) {
            key_list_text(out);
        }
        int n = log_split();
        for (int i = 0; i < n; i++) {
            fprintf(out, "%s%s", i ? "\n" : "", log_all[i]);
        }
    } else if (page == HOST) {
        if (nothers == 0) {
            fprintf(out, "%s", _("The system is as the manifest says."));
        } else {
            for (int i = 0; i < nothers; i++) {
                fprintf(out, "%s%s", i ? "\n" : "", others[i]);
            }
        }
    } else if (page == UPDATES && sel[page] < ntargets) {
        const struct target *t = &targets[sel[page]];
        int emitted = 0;
        for (int k = 0; k < nrows; k++) {
            const struct row *w = &rows[k];
            if (strcmp(w->target, t->name) == 0 && strcmp(w->kind, "state") != 0) {
                update_line(w, line, sizeof line);
                fprintf(out, "%s%s", emitted++ ? "\n" : "", line);
            }
        }
    } else if (page == CONTAINERS && sel[page] < nconts) {
        const struct container *c = &conts[sel[page]];
        int n = detail_lines(c);
        for (int i = 0; i < n; i++) {
            detail_line(c, i, line, sizeof line);
            fprintf(out, "%s%s", i ? "\n" : "", line);
        }
    }
    if (fclose(out) == 0 && text[0]) {
        copy_text(0, text);
    } else {
        show_notice(0, _("Nothing to copy here."));
    }
    free(text);
}

/* Each page's actions: label, then the key they stand for; the buttons at the bottom. */
/* TRANSLATORS: The part before the colon (c, Space, a, l, /, n, Enter, b, r, Delete, i, s) is the key; keep it and ": ". */
static const struct { const char *label; int key; } help[PAGES][8] = {
    { { N_("c: check"), 'c' }, { N_("Space: mark"), ' ' }, { N_("Enter: details"), '\n' },
      { N_("a: apply the marked"), 'a' }, { N_("l: output/details"), 'l' } },
    { { N_("/: search & install"), '/' }, { N_("n: new"), 'n' }, { N_("Enter: edit"), '\n' }, { N_("b: build"), 'b' },
      { N_("r: roll back"), 'r' }, { N_("Delete: remove"), K_DEL }, { N_("l: output/details"), 'l' } },
    { { N_("/: search"), '/' }, { N_("i: add a package"), 'i' }, { N_("Delete: remove the selected one"), K_DEL },
      { N_("s: bring the system to the manifest"), 's' }, { N_("l: output/details"), 'l' } },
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
    { "g", N_("Continue a job that stopped for source signing keys") },
    { "Ctrl+C", N_("Copy what is selected, else the command or the notice") },
    { "Ctrl+A, Ctrl+C", N_("Select the whole output or details pane, then copy it") },
    { "l", N_("Show the output or the details") },
    { "Ctrl+A, Home, End", N_("In a line you type: select all, the start, the end") },
    { "y, n, Enter", N_("A question: y yes; n, Esc or Enter no") },
    { NULL, NULL },
};

/* F1 over the screen; Ctrl+Q or the window's close there quits. */
static void help_screen(void)
{
    if (ui_help(_("Packages keys"), packages_keys) == ACT_QUIT) quit_asked = 1;
}

static void draw(void)
{
    char line[512];
    int cols = screen_cols(), rows_n = screen_rows();
    screen_fill(0, 0, cols, rows_n, BG);
    ui_hits_clear();
    textsel_frame();
    screen_bar(_("packages"), NULL);
    int x = 1, pending = 0;
    for (int i = 0; i < ntargets; i++) {
        pending += targets[i].repo || targets[i].aur || targets[i].rebuild;
    }
    const int counts[PAGES] = { pending, nconts, nleaves };
    for (int p = 0; p < PAGES; p++) {
        snprintf(line, sizeof line, " %s (%d) ", _(page_names[p]), counts[p]);
        int w = ui_cells(line);
        screen_text(x, 1, line, p == page ? ON_ACCENT : FG, p == page ? ACCENT : BG);
        ui_hit(x, 1, w, 1, HIT_TAB + p);
        x += w + 1;
    }
    if (page == UPDATES) {
        if (plan_failed) {
            snprintf(line, sizeof line, "%s", _("plan unavailable (locachy-pkg failed)"));
            screen_text(x + 2, 1, line, ERROR, BG);
        } else {
            /* TRANSLATORS: c is the c key; keep it. */
            snprintf(line, sizeof line, _("checked %s"), checked[0] ? checked : _("never (c checks)"));
            screen_text(x + 2, 1, line, DIM, BG);
        }
    }
    installed_summary(line, sizeof line);
    screen_text(1, 2, line, status_failed || installed < 0 ? ERROR : FG, BG);
    int top = 3, height = (rows_n - 6) / 2, n = list_len();
    if (page == HOST) { /* a header over its columns */
        char vbuf[96], hbuf[160];
        snprintf(hbuf, sizeof hbuf, "%-32.32s %s %10s", _("Declared package"),
                 ui_pad(vbuf, sizeof vbuf, _("Version"), 28), _("Size"));
        screen_text(2, top++, hbuf, DIM, BG);
        height--;
    } else if (page == UPDATES) { /* where updates come from, over the list; the pane stays where it is */
        screen_text(2, top++, source_line, DIM, BG);
        screen_text(2, top++, apps_line, apps_missing ? WARN : DIM, BG);
        height -= 2;
    }
    int first = sel[page] >= height ? sel[page] - height + 1 : 0;
    if (n == 0) {
        /* TRANSLATORS: n is the n key; keep it. */
        screen_text(2, top, page == CONTAINERS ? _("No container yet: n makes one.") : _("(nothing)"), DIM, BG);
    }
    for (int i = first; i < n && i < first + height; i++) {
        int dim, on = i == sel[page];
        row_text(i, line, sizeof line, &dim);
        screen_fill(0, top + i - first, cols, 1, on ? ACCENT : BG);
        screen_text(2, top + i - first, line, on ? ON_ACCENT : dim ? DIM : FG, on ? ACCENT : BG);
        ui_hit(0, top + i - first, cols, 1, HIT_ROW + i);
    }
    draw_lower(top + height, rows_n - 2 - (top + height));
    ui_hit(0, top + height, cols, rows_n - 2 - (top + height), HIT_LOWER);
    x = 1;
    for (int b = 0; b < 8 && help[page][b].label; b++) {
        x = ui_button(x, rows_n - 2, _(help[page][b].label), HIT_KEY + help[page][b].key);
    }
    if (!job && nwanted) {
        /* TRANSLATORS: g is the g key; keep "g: ". */
        x = ui_button(x, rows_n - 2, _("g: continue"), HIT_KEY + 'g');
    }
    /* TRANSLATORS: Ctrl+C is a key name; keep it. */
    x = ui_button(x, rows_n - 2, _("Ctrl+C: copy"), HIT_KEY + K_ACT_COPY);
    /* TRANSLATORS: Tab is the Tab key; keep "Tab: ". */
    x = ui_button(x, rows_n - 2, _("Tab: page"), HIT_KEY + '\t');
    /* TRANSLATORS: Ctrl+Q and F1 are key names; keep them. */
    x = ui_button(x, rows_n - 2, _("Ctrl+Q: quit"), HIT_KEY + MODS(KEYS_CTRL) + ('q' & 0x1F));
    ui_button(x, rows_n - 2, _("F1: help"), HIT_KEY + K_F1);
    textsel_put(1, rows_n - 1, notice, notice_error ? ERROR : ACCENT_TEXT, BG);
    textsel_draw(ON_ACCENT, ACCENT);
    screen_flush();
}

/* ui_line_edit_key's copy of a line all selected (Ctrl+C, Ctrl+X): to the
 * clipboard, the notice saying so (copy_text). */
static void copy_line(const char *text, int cut)
{
    (void)cut;
    copy_text(0, text);
}

/* The line at row from col: label, then text with the cursor (pos), the
 * whole of it marked while it is all selected. */
static void draw_line(int row, const char *label, const char *text, size_t pos, int all)
{
    char line[512];
    int col = 1;
    screen_fill(0, row, screen_cols(), 1, BG);
    if (label[0]) {
        screen_text(col, row, label, ACCENT_TEXT, BG);
        col += ui_cells(label) + 1;
    }
    if (all) {
        screen_text(col, row, text, ON_ACCENT, ACCENT);
        screen_text(col + ui_cells(text), row, "_", ACCENT_TEXT, BG);
    } else {
        snprintf(line, sizeof line, "%.*s_%s", (int)pos, text, text + pos);
        screen_text(col, row, line, ACCENT_TEXT, BG);
    }
}

/* A line typed at the bottom, starting as text: 1 with Enter, 0 with Esc (or
 * Ctrl+Q, the window's close: quit_asked). */
static int prompt(const char *label, char *text, size_t size)
{
    size_t pos = strlen(text);
    int all = 0;
    for (;;) {
        size_t len = strlen(text);
        if (pos > len) pos = len;
        draw_line(screen_rows() - 1, label, text, pos, all);
        screen_flush();
        int key = key_get(), mods = keys_modifiers(), act = key_action(key, mods);
        if (act == ACT_QUIT) {
            quit_asked = 1;
            return 0;
        } else if (act == ACT_CANCEL) {
            return 0;
        } else if (key == '\n' && act == ACT_NONE) {
            return 1;
        } else if (act == ACT_HELP) {
            help_screen();
            if (quit_asked) return 0;
            draw();
        } else if (key == K_SHOWN || key == K_REPAINT) {
            draw();
        } else {
            ui_line_edit_key(key, mods, text, size, &pos, &all, UI_LINE_NO_QUOTE, copy_line);
        }
    }
}

static int confirmation_click(void)
{
    const struct pointer_event *e = pointer_last();
    if (e->cancelled || e->button != BTN_LEFT || !e->pressed) return 0;
    int hit = ui_hit_at(e->col, e->row);
    if (hit == HIT_KEY + 'y') return 'y';
    if (hit == HIT_KEY + 'n') return 'n';
    return 0;
}

/* question, answered: y is yes; n, Esc and Enter are no; other keys (home's,
 * Alt+y) are none, it waits. 0 also with Ctrl+Q or the window's close
 * (quit_asked). */
static int yes(const char *question)
{
    char line[512];
    snprintf(line, sizeof line, "%s [y/N] ", question);
    int redraw = 1;
    for (;;) {
        if (redraw) {
            int row = screen_rows() - 1;
            ui_hits_clear();
            screen_fill(0, row, screen_cols(), 1, BG);
            int c = 2 + ui_cells(line);
            if (c + ui_cells(_("Y: yes")) + ui_cells(_("N: no")) + 5 > screen_cols()) {
                screen_fill(0, row - 1, screen_cols(), 1, BG);
                screen_text(1, row - 1, line, ACCENT_TEXT, BG);
                c = 1;
            } else {
                screen_text(1, row, line, ACCENT_TEXT, BG);
            }
            /* TRANSLATORS: Y is the Y key; keep "Y: ". */
            c = ui_button(c, row, _("Y: yes"), HIT_KEY + 'y');
            /* TRANSLATORS: N is the N key; keep "N: ". */
            ui_button(c, row, _("N: no"), HIT_KEY + 'n');
            screen_flush();
            redraw = 0;
        }
        int key = key_get(), mods = keys_modifiers();
        if (key == K_SHOWN || key == K_REPAINT) {
            draw();
            redraw = 1;
            continue;
        }
        if (key == 0) continue;
        if (key == K_POINTER) {
            key = confirmation_click();
            if (!key) continue;
            mods = 0;
        }
        int act = key_action(key, mods), plain = !(mods & (KEYS_CTRL | KEYS_ALT | KEYS_META));
        if (act == ACT_QUIT) {
            quit_asked = 1;
            return 0;
        } else if (act == ACT_HELP) {
            help_screen();
            if (quit_asked) return 0;
            draw();
            redraw = 1;
        } else if (plain && (key == 'y' || key == 'Y')) {
            return 1;
        } else if (act == ACT_CANCEL || (plain && (key == 'n' || key == 'N' || key == '\n'))) {
            return 0;
        }
    }
}

/* One of n items, on a screen of their own: its index, -1 with Esc or q (or
 * Ctrl+Q, the window's close: quit_asked). */
static int choose(const char *title, char items[][320], int n)
{
    int at = 0;
    for (;;) {
        int height = screen_rows() - 6, first = at >= height ? at - height + 1 : 0;
        screen_fill(0, 0, screen_cols(), screen_rows(), BG);
        screen_bar(_("packages"), NULL);
        screen_text(1, 1, title, ACCENT_TEXT, BG);
        for (int i = first; i < n && i < first + height; i++) {
            screen_fill(0, 3 + i - first, screen_cols(), 1, i == at ? ACCENT : BG);
            screen_text(2, 3 + i - first, items[i], i == at ? ON_ACCENT : FG, i == at ? ACCENT : BG);
        }
        /* TRANSLATORS: Up/Down, Enter and Esc are key names; keep them. */
        screen_text(1, screen_rows() - 2, _("Up/Down or the wheel   Enter or a double click: choose   Esc: back"),
                    FG, BG);
        ui_hits_clear();
        ui_button(1, screen_rows() - 1, _("Esc: back"), HIT_KEY + 27);
        screen_flush();
        int key = key_get(), act = key_list_action(key, keys_modifiers());
        if (key == K_POINTER) {
            const struct pointer_event *e = pointer_last();
            if (e->cancelled) continue;
            if (e->button == BTN_LEFT && e->pressed && ui_hit_at(e->col, e->row) == HIT_KEY + 27) return -1;
            if (e->wheel) {
                at -= e->wheel;
                at = at < 0 ? 0 : at >= n ? n - 1 : at;
            } else if (e->button == BTN_LEFT && e->pressed && e->row >= 3 && e->row - 3 < height &&
                       first + e->row - 3 < n) {
                at = first + e->row - 3;
                if (e->clicks == 2) return at;
            }
            continue;
        }
        if (act == ACT_QUIT) {
            quit_asked = 1;
            return -1;
        } else if (act == ACT_HELP) {
            help_screen();
            if (quit_asked) return -1;
        } else if (act == ACT_CANCEL) {
            return -1;
        } else if (key == K_UP && at > 0) {
            at--;
        } else if (key == K_DOWN && at < n - 1) {
            at++;
        } else if (key == K_PGUP) {
            at = at > height ? at - height : 0;
        } else if (key == K_PGDN && n > 0) {
            at = at + height < n ? at + height : n - 1;
        } else if (key == K_BOL) {
            at = 0;
        } else if (key == K_EOL && n > 0) {
            at = n - 1;
        } else if (key == '\n' && n > 0) {
            return at;
        }
    }
}

/* A preset: its name and its file (DIR/NAME.conf). */
struct preset {
    char name[64], path[400];
};

static int by_preset(const void *a, const void *b)
{
    return strcmp(((const struct preset *)a)->name, ((const struct preset *)b)->name);
}

/* The presets of dir after the n in p, sorted, a name once (those before
 * it are kept): how many in all. The catalog was validated when installed;
 * a recipe may ask for real system access, granted only when saved. */
static int presets_of(const char *dir, struct preset *p, int n, int max)
{
    int first = n;
    DIR *d = opendir(dir);
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL && n < max) {
        size_t len = strlen(e->d_name);
        int known = 0;
        if (len <= 5 || len - 5 >= sizeof p[0].name || strcmp(e->d_name + len - 5, ".conf") != 0) {
            continue;
        }
        snprintf(p[n].name, sizeof p[n].name, "%.*s", (int)(len - 5), e->d_name);
        snprintf(p[n].path, sizeof p[n].path, "%s/%s", dir, e->d_name);
        for (int i = 0; i < first && !known; i++) {
            known = strcmp(p[i].name, p[n].name) == 0;
        }
        if (!known) {
            n++;
        }
    }
    if (d) {
        closedir(d);
    }
    qsort(p + first, (size_t)(n - first), sizeof p[0], by_preset);
    return n;
}

/* The presets: the system's (its host programs) first, then the app
 * presets' catalog's: how many. */
static int preset_list(struct preset *p, int max)
{
    return presets_of(APPS_CATALOG, p, presets_of(SYSTEM_PRESETS, p, 0, max), max);
}

/* The name of the preset at path (DIR/NAME.conf). */
static const char *preset_name(const char *path)
{
    static char name[64];
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    size_t len = strlen(base);
    snprintf(name, sizeof name, "%.*s", (int)(len > 5 ? len - 5 : len), base);
    return name;
}

/* ---- A container's form: what it is made of, a line each ---- */

#define MAX_PKGS 32
#define MAX_DIRS 16
#define CONF_SNAPSHOT_MAX 16384 /* a configuration's bytes, as a preset's at most */
#define FORM_LINES 64
#define FORM_TOP 3    /* the screen row of its first line */
#define FORM_VALUE 16 /* the column of the values */
#define FORM_INFO 58  /* the column of what is known of them */

struct pkg_info { /* a line of locachy-pkg info */
    char name[128], kind[12], repo[40], version[80], description[200], host[80];
};

struct form {
    int is_new, built, network, camera, changed, host;
    int tor, own_tor; /* only through full-system Tor; its own Tor too (a grant, with tor) */
    char tor_port[8]; /* own_tor_port as its configuration has it (own_tor_port: "" is the default) */
    char preset[400]; /* the preset it was filled from ("": none) */
    char name[64], package[128], extras[VALUE_MAX + 1], command[256], arguments[256];
    char dirs[MAX_DIRS][256];
    int ndirs;
    struct pkg_info info[MAX_PKGS];
    int ninfo;
    int sel, first, button; /* the selected line, the first shown, the button */
    int pending_hit, pending_clicks; /* click that committed an inline edit */
    /* The configuration as the form was filled from it: Save writes only
     * over these bytes. snapshot_state: 1 these, 0 none there, -1 unread. */
    char snapshot[CONF_SNAPSHOT_MAX];
    size_t snapshot_len;
    int snapshot_state, snapshot_host, snapshot_own_tor;
};

enum field { F_PRESET, F_NAME, F_PACKAGE, F_EXTRAS, F_COMMAND, F_ARGUMENTS, F_NETWORK, F_TOR, F_TOR_PORT, F_CAMERA,
             F_DIRS, F_ACCESS, F_ALWAYS, F_BUTTONS };
static const char *const field_names[] = {
    N_("Preset"), N_("Name"), N_("Package"), N_("Extras"), N_("Command"), N_("Arguments"), N_("Network"), N_("Tor"),
    N_("Tor port"), N_("Camera"), N_("Directories"), N_("Access"), N_("Always"), "",
};
enum { B_SAVE, B_BUILD, B_CANCEL, BUTTONS };
static const char *const button_names[BUTTONS] = { N_("Save"), N_("Save and build"), N_("Cancel") };

/* A line of the form: an extra and a directory have one each. */
struct form_line {
    enum field field;
    int index;
};

/* The i-th word of s (separated by spaces) into out; 0 if it has fewer. */
static int nth_word(const char *s, int i, char *out, size_t size)
{
    for (;;) {
        s += strspn(s, " ");
        size_t len = strcspn(s, " ");
        if (len == 0) {
            return 0;
        }
        if (i-- == 0) {
            snprintf(out, size, "%.*s", (int)len, s);
            return 1;
        }
        s += len;
    }
}

/* Package names separated by spaces, max of them at most: letters, digits,
 * @ . _ + - (not first: no option), which makes them safe in a command line. */
static int valid_packages(const char *s, int max)
{
    int words = 0;
    for (const char *p = s; *p; p++) {
        int starts = *p != ' ' && (p == s || p[-1] == ' ');
        if (*p != ' ' && !isalnum((unsigned char)*p) && !strchr("@._+-", *p)) {
            return 0;
        }
        if (starts && (*p == '-' || *p == '.')) {
            return 0;
        }
        words += starts;
    }
    return words <= max;
}

static void form_value(const char *name, const char *value, void *arg)
{
    struct form *f = arg;
    if (strcmp(name, "package") == 0) {
        snprintf(f->package, sizeof f->package, "%s", value);
    } else if (strcmp(name, "extras") == 0) {
        snprintf(f->extras, sizeof f->extras, "%s", value);
    } else if (strcmp(name, "command") == 0) {
        snprintf(f->command, sizeof f->command, "%s", value);
    } else if (strcmp(name, "arguments") == 0) {
        snprintf(f->arguments, sizeof f->arguments, "%s", value);
    } else if (strcmp(name, "network") == 0) {
        f->network = strcmp(value, "1") == 0;
    } else if (strcmp(name, "camera") == 0) {
        f->camera = strcmp(value, "1") == 0;
    } else if (strcmp(name, "host") == 0) {
        f->host = strcmp(value, "1") == 0;
    } else if (strcmp(name, "tor") == 0) {
        f->tor = strcmp(value, "1") == 0;
    } else if (strcmp(name, "own_tor") == 0) {
        f->own_tor = strcmp(value, "1") == 0;
    } else if (strcmp(name, "own_tor_port") == 0) { /* longer is no port either way */
        snprintf(f->tor_port, sizeof f->tor_port, "%.7s", value);
    } else if (strcmp(name, "directories") == 0) {
        f->ndirs = 0;
        for (const char *s = value; *s && f->ndirs < MAX_DIRS;) {
            size_t len = strcspn(s, ":");
            if (len > 0 && len < sizeof f->dirs[0]) {
                snprintf(f->dirs[f->ndirs++], sizeof f->dirs[0], "%.*s", (int)len, s);
            }
            s += len + (s[len] == ':');
        }
    }
}

static void add_line(struct form_line *l, int *n, enum field field, int index)
{
    if (*n < FORM_LINES) {
        l[*n].field = field;
        l[*n].index = index;
        (*n)++;
    }
}

static int form_lines(const struct form *f, struct form_line *l)
{
    char word[128];
    int n = 0, extras = 0;
    while (nth_word(f->extras, extras, word, sizeof word)) {
        extras++;
    }
    if (f->is_new) {
        add_line(l, &n, F_PRESET, 0);
    }
    add_line(l, &n, F_NAME, 0);
    add_line(l, &n, F_PACKAGE, 0);
    for (int i = 0; i < (extras ? extras : 1); i++) {
        add_line(l, &n, F_EXTRAS, i);
    }
    add_line(l, &n, F_COMMAND, 0);
    add_line(l, &n, F_ARGUMENTS, 0);
    add_line(l, &n, F_NETWORK, 0);
    if (f->network) { /* Tor is a way onto the network: offered only with it */
        add_line(l, &n, F_TOR, 0);
        if (f->tor && f->own_tor) { /* its own Tor's port, only with its own Tor */
            add_line(l, &n, F_TOR_PORT, 0);
        }
    }
    if (!f->host) {
        add_line(l, &n, F_CAMERA, 0);
        for (int i = 0; i <= f->ndirs; i++) { /* the last: to add one */
            add_line(l, &n, F_DIRS, i);
        }
    }
    add_line(l, &n, F_ACCESS, 0);
    add_line(l, &n, F_ALWAYS, 0);
    add_line(l, &n, F_BUTTONS, 0);
    return n;
}

/* What is known of package name (locachy-pkg info) into out: its colour. */
static uint32_t package_text(const struct form *f, const char *name, char *out, size_t size)
{
    const struct pkg_info *p = NULL;
    for (int i = 0; i < f->ninfo && !p; i++) {
        p = strcmp(f->info[i].name, name) == 0 ? &f->info[i] : NULL;
    }
    char host[120] = "";
    if (p && p->host[0]) {
        snprintf(host, sizeof host, _(", the host has %.80s"), p->host);
    }
    if (!p) {
        snprintf(out, size, "%s", _("not looked up"));
        return DIM;
    } else if (strcmp(p->kind, "repo") == 0) {
        snprintf(out, size, "%s %s%s  %s", p->repo, p->version, host, p->description);
        return FG;
    } else if (strcmp(p->kind, "aur") == 0) {
        snprintf(out, size, "AUR %s%s  %s", p->version, host, p->description);
        return FG;
    } else if (strcmp(p->kind, "local") == 0) {
        snprintf(out, size, "LOCachy %s%s  %s", p->version, host, p->description);
        return FG;
    } else if (strcmp(p->kind, "unknown") == 0) {
        snprintf(out, size, "%s", _("not in the repositories; the AUR did not answer (no network?)"));
        return DIM;
    }
    snprintf(out, size, "%s", _("neither the repositories nor the AUR have it"));
    return ERROR;
}

/* Where its command is (in its build, the host's) into out: its colour. */
static uint32_t command_text(const struct form *f, char *out, size_t size)
{
    char path[600];
    struct stat st;
    if (!f->command[0]) {
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(out, size, "%s", f->built ? _("not set: Enter lists what its packages run")
                                           : _("not set: once it is built, Enter lists what its packages run"));
        return f->built ? ERROR : DIM;
    }
    snprintf(path, sizeof path, "%s/%s/upper%s", STATE, f->name, f->command);
    if (!f->host && f->built && lstat(path, &st) == 0) {
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(out, size, "%s", _("in its build   Enter: what its packages run"));
        return FG;
    }
    if (lstat(f->command, &st) == 0) {
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(out, size, "%s", f->built ? _("the host's   Enter: what its packages run") : _("the host's"));
        return FG;
    }
    snprintf(out, size, "%s", f->host ? _("not installed on the host") :
             f->built ? _("neither in its build nor on the host") : _("not on the host: from its build?"));
    return f->built ? ERROR : DIM;
}

/* A line's value and what is known of it: the latter's colour. */
static uint32_t form_row(const struct form *f, const struct form_line *l, char *value, size_t vsize, char *info,
                         size_t isize)
{
    char home_[256], dirs_[256], word[128];
    value[0] = info[0] = '\0';
    switch (l->field) {
    case F_PRESET:
        snprintf(value, vsize, "%s", f->preset[0] ? preset_name(f->preset) : _("(none)"));
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(info, isize, "%s", _("Enter: choose one; it fills the lines below"));
        return DIM;
    case F_NAME:
        snprintf(value, vsize, "%s", f->name[0] ? f->name : _("(none)"));
        snprintf(info, isize, "%s", f->is_new ? _("letters, digits, . _ - (from a letter or digit)") : _("fixed once made"));
        return DIM;
    case F_PACKAGE:
        snprintf(value, vsize, "%s", f->package[0] ? f->package : _("(none)"));
        if (!f->package[0]) {
            snprintf(info, isize, "%s", _("its program's: from the repositories or the AUR"));
            return DIM;
        }
        return package_text(f, f->package, info, isize);
    case F_EXTRAS:
        if (!nth_word(f->extras, l->index, word, sizeof word)) {
            snprintf(value, vsize, "%s", _("(none)"));
            snprintf(info, isize, "%s", _("more packages, separated by spaces"));
            return DIM;
        }
        snprintf(value, vsize, "%s", word);
        return package_text(f, word, info, isize);
    case F_COMMAND:
        snprintf(value, vsize, "%s", f->command[0] ? f->command : _("(none)"));
        return command_text(f, info, isize);
    case F_ARGUMENTS:
        snprintf(value, vsize, "%s", f->arguments[0] ? f->arguments : _("(none)"));
        snprintf(info, isize, "%s", _("separated by spaces; a file or URL it opens goes after them"));
        return DIM;
    case F_NETWORK:
        snprintf(value, vsize, "%s", f->network ? _("yes (locachy-net)") : _("no"));
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(info, isize, "%s", _("Enter: switch"));
        return DIM;
    case F_TOR: /* own_tor only with tor, as locachy-app takes it */
        snprintf(value, vsize, "%s", !f->tor ? _("no") : !f->own_tor ? _("full-system Tor only") :
                 _("full-system Tor, or its own Tor"));
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(info, isize, "%s", !f->tor ? _("Enter: switch; with Tor, it reaches the network only through Tor") :
                 !f->own_tor ? _("Enter: switch; it does not start while full-system Tor is off") :
                 _("Enter: switch; full-system Tor off: its own Tor, without the host Tor firewall"));
        return f->tor && f->own_tor ? WARN : DIM;
    case F_TOR_PORT: {
        int port = own_tor_port(f->tor_port);
        if (port) {
            snprintf(value, vsize, "%d", port);
        } else {
            snprintf(value, vsize, _("%s (not a port)"), f->tor_port);
        }
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(info, isize, "%s", _("Enter: edit; its own Tor's SOCKS port: 1-65535, not 9050"));
        return port ? DIM : ERROR;
    }
    case F_CAMERA:
        snprintf(value, vsize, "%s", f->camera ? _("yes") : _("no"));
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(info, isize, "%s", _("Enter: switch; the cameras (video calls), as they come and go; sound it has always"));
        return DIM;
    case F_DIRS:
        if (l->index == f->ndirs) {
            snprintf(value, vsize, "%s", _("(add one)"));
            /* TRANSLATORS: Enter is the Enter key; keep it. */
            snprintf(info, isize, "%s", _("Enter: a folder of your home, chosen in files"));
            return DIM;
        }
        snprintf(value, vsize, "%s", f->dirs[l->index]);
        snprintf(info, isize, "%s", _("at the same path in it"));
        return DIM;
    case F_ACCESS:
        snprintf(value, vsize, "%s", f->host ? _("real system and full home") : _("isolated filesystem"));
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(info, isize, "%s", f->host ? _("Enter: switch; packages on the host, commands as you") :
                 _("Enter: switch; private app data and shared folders"));
        return f->host ? WARN : DIM;
    case F_ALWAYS:
        snprintf(value, vsize, "%s", _("display, sound, GPU, fonts, its own bus"));
        if (f->host) {
            snprintf(info, isize, "%s", _("devices by your permissions; home starts, freezes and stops it"));
        } else {
            open_user_dirs(home_, sizeof home_, dirs_, sizeof dirs_);
            snprintf(info, isize, _("and of your home: %s"), dirs_);
        }
        return DIM;
    default:
        return FG;
    }
}

static void form_draw(struct form *f, const struct form_line *l, int n)
{
    char line[600], value[600], info[600];
    int cols = screen_cols(), rows_n = screen_rows(), height = rows_n - FORM_TOP - 3;
    if (f->sel < f->first) {
        f->first = f->sel;
    } else if (f->sel >= f->first + height) {
        f->first = f->sel - height + 1;
    }
    screen_fill(0, 0, cols, rows_n, BG);
    ui_hits_clear();
    screen_bar(_("packages"), NULL);
    snprintf(line, sizeof line, f->is_new ? _("A new container: %s   %s/%s.conf") : _("Container %s   %s/%s.conf"),
             f->name[0] ? f->name : _("(no name yet)"), CONF_DIR, f->name[0] ? f->name : "NAME");
    screen_text(1, 1, line, ACCENT_TEXT, BG);
    for (int i = f->first; i < n && i < f->first + height; i++) {
        int r = FORM_TOP + i - f->first, on = i == f->sel;
        if (l[i].field == F_BUTTONS) {
            int x = FORM_VALUE;
            for (int b = 0; b < BUTTONS; b++) {
                int lit = on && b == f->button;
                snprintf(line, sizeof line, "[ %s ]", f->host && b == B_BUILD ? _("Save and install") : _(button_names[b]));
                int w = ui_cells(line);
                screen_text(x, r, line, lit ? ON_ACCENT : FG, lit ? ACCENT : BG);
                ui_hit(x, r, w, 1, HIT_BUTTON + b);
                x += w + 3;
            }
            continue;
        }
        uint32_t color = form_row(f, &l[i], value, sizeof value, info, sizeof info);
        int removable = l[i].field == F_DIRS && l[i].index < f->ndirs;
        const char *remove = _("Delete: remove");
        int remove_col = cols - ui_cells(remove) - 3;
        if (remove_col > FORM_INFO) remove_col = FORM_INFO;
        char cut[sizeof value];
        ui_fit(cut, sizeof cut, value, (removable && remove_col > FORM_VALUE + 2 ? remove_col : FORM_INFO) - FORM_VALUE - 2,
               0);
        const char *label = i > 0 && l[i - 1].field == l[i].field ? "" : _(field_names[l[i].field]);
        screen_fill(0, r, cols, 1, on ? ACCENT : BG);
        screen_text(2, r, label, on ? ON_ACCENT : ACCENT_TEXT, on ? ACCENT : BG);
        screen_text(FORM_VALUE, r, cut, on ? ON_ACCENT : FG, on ? ACCENT : BG);
        ui_hit(0, r, cols, 1, HIT_ROW + i);
        int info_col = FORM_INFO;
        if (removable && remove_col > FORM_VALUE + 2) {
            info_col = ui_button(remove_col, r, remove, HIT_REMOVE + i);
        }
        screen_text(info_col, r, info, on ? ON_ACCENT : color, on ? ACCENT : BG);
    }
    /* TRANSLATORS: Up/Down, Enter, Delete, Left/Right and Esc are key names; keep them. */
    screen_text(1, rows_n - 2, _("Up/Down: line   Enter: edit, choose or switch   Delete: remove a directory   "
                                 "Left/Right: button   Esc: back, not saved"), FG, BG);
    screen_text(1, rows_n - 1, notice, notice_error ? ERROR : ACCENT_TEXT, BG);
    screen_flush();
}

static void form_show(struct form *f)
{
    struct form_line l[FORM_LINES];
    form_draw(f, l, form_lines(f, l));
}

/* Enter or a click on another field or button commits the draft. A click
 * is dispatched by the form after it has validated the new value. Esc
 * discards the draft (Ctrl+Q and window close also set quit_asked). */
static int form_edit(struct form *f, char *text, size_t size)
{
    char copy[VALUE_MAX + 1], line[VALUE_MAX + 8];
    snprintf(copy, sizeof copy, "%s", text);
    size_t pos = strlen(copy), limit = size < sizeof copy ? size : sizeof copy;
    int all = 0;
    form_show(f);
    for (;;) {
        int row = FORM_TOP + f->sel - f->first, width = screen_cols() - FORM_VALUE - 2;
        size_t len = strlen(copy);
        if (pos > len) pos = len;
        int start = width > 1 && (int)pos >= width ? (int)pos - width + 1 : 0;
        int before = (int)pos - start;
        int after = (int)len - (int)pos;
        if (width > 1 && before + 1 + after > width) {
            after = width - before - 1;
        }
        snprintf(line, sizeof line, "%.*s_%.*s", before, copy + start, after > 0 ? after : 0, copy + pos);
        screen_fill(FORM_VALUE, row, screen_cols() - FORM_VALUE, 1, BG);
        if (all) { /* Ctrl+A: all of it selected */
            snprintf(line, sizeof line, "%.*s", width > 1 ? width - 1 : 0, copy);
            screen_text(FORM_VALUE, row, line, ON_ACCENT, ACCENT);
        } else {
            screen_text(FORM_VALUE, row, line, ACCENT_TEXT, BG);
        }
        screen_flush();
        int key = key_get(), mods = keys_modifiers();
        if (key == K_POINTER) {
            const struct pointer_event *e = pointer_last();
            if (e->cancelled) continue;
            if (e->button == BTN_LEFT && e->pressed && e->row != row) {
                int id = ui_hit_at(e->col, e->row);
                if (id >= 0) {
                    f->pending_hit = id;
                    f->pending_clicks = e->clicks;
                    key = '\n';
                    mods = 0;
                }
            }
        }
        int act = key_action(key, mods);
        if (act == ACT_QUIT) {
            quit_asked = 1;
            return 0;
        } else if (act == ACT_CANCEL) {
            return 0;
        } else if (key == '\n' && act == ACT_NONE) {
            snprintf(text, size, "%s", copy);
            return 1;
        } else if (act == ACT_HELP) {
            help_screen();
            if (quit_asked) return 0;
            form_show(f);
        } else if (key == K_SHOWN || key == K_REPAINT) {
            form_show(f);
        } else {
            ui_line_edit_key(key, mods, copy, limit, &pos, &all, UI_LINE_NO_QUOTE, copy_line);
        }
    }
}

/* Where its package and extras are, as they are now (locachy-pkg info: the
 * AUR is asked on the network, which may take a while). */
static void form_lookup(struct form *f)
{
    char pkg_copy[128], extras_copy[VALUE_MAX + 1], *argv[MAX_PKGS + 4], *w[6], *out = NULL, *save = NULL;
    f->ninfo = 0;
    if (!f->package[0] && !f->extras[0]) {
        return;
    }
    if (!valid_packages(f->package, 1) || !valid_packages(f->extras, MAX_PKGS - 1)) {
        say_notice(1, "%s", _("Its packages are not package names: not looked up."));
        return;
    }
    say_notice(0, _("Looking up %s %s in the repositories and the AUR..."), f->package, f->extras);
    form_show(f);
    int argc = 0;
    argv[argc++] = (char *)PKG;
    argv[argc++] = "info";
    snprintf(pkg_copy, sizeof pkg_copy, "%s", f->package);
    for (char *tok = strtok_r(pkg_copy, " ", &save); tok && argc < MAX_PKGS + 2; tok = strtok_r(NULL, " ", &save)) {
        argv[argc++] = tok;
    }
    save = NULL;
    snprintf(extras_copy, sizeof extras_copy, "%s", f->extras);
    for (char *tok = strtok_r(extras_copy, " ", &save); tok && argc < MAX_PKGS + 2; tok = strtok_r(NULL, " ", &save)) {
        argv[argc++] = tok;
    }
    argv[argc] = NULL;
    if (argc == 2) {
        say_notice(0, "%s", "");
        return;
    }
    int rc = run_capture_env(argv, NULL, NULL, &out);
    if (rc != 0) {
        free(out);
        say_notice(1, "%s", _("Package lookup failed (locachy-pkg info failed)."));
        return;
    }
    for (char *s = out, *nl = NULL; s && *s && f->ninfo < MAX_PKGS; s = nl ? nl + 1 : NULL) {
        nl = strchr(s, '\n');
        if (nl) *nl = '\0';
        int k = base_split_tsv(s, w, 6);
        if (k < 2) {
            continue;
        }
        struct pkg_info *p = &f->info[f->ninfo++];
        snprintf(p->name, sizeof p->name, "%.127s", w[0]);
        snprintf(p->kind, sizeof p->kind, "%.11s", w[1]);
        snprintf(p->repo, sizeof p->repo, "%.39s", k > 2 ? w[2] : "");
        snprintf(p->version, sizeof p->version, "%.79s", k > 3 ? w[3] : "");
        snprintf(p->description, sizeof p->description, "%.199s", k > 4 ? w[4] : "");
        snprintf(p->host, sizeof p->host, "%.79s", k > 5 ? w[5] : "");
    }
    free(out);
    say_notice(0, "%s", "");
    for (int i = 0; i < f->ninfo; i++) {
        if (strcmp(f->info[i].kind, "none") == 0) {
            say_notice(1, _("Neither the repositories nor the AUR have %s."), f->info[i].name);
        }
    }
}

/* Its lines filled from a preset (or emptied, blank); the name too, unless
 * one was typed. */
static void form_preset(struct form *f)
{
    static char items[64][320];
    static struct preset presets[63];
    char old[64], typed[64];
    int n = preset_list(presets, 63);
    for (int i = 0; i < n; i++) {
        struct container c = { 0 };
        conf_read(presets[i].path, container_value, &c);
        snprintf(items[i], sizeof items[i], "%-16.63s %.100s %.150s", presets[i].name, c.package, c.extras);
    }
    snprintf(items[n], sizeof items[n], "%s", _("(blank)"));
    int at = choose(_("A new container: from a preset (its lines filled in; then it is yours), or blank"), items, n + 1);
    if (at < 0) {
        return;
    }
    snprintf(old, sizeof old, "%s", f->preset[0] ? preset_name(f->preset) : "");
    snprintf(typed, sizeof typed, "%s", f->name[0] && strcmp(f->name, old) != 0 ? f->name : "");
    f->preset[0] = f->package[0] = f->extras[0] = f->command[0] = f->arguments[0] = f->tor_port[0] = '\0';
    f->network = f->camera = f->host = f->tor = f->own_tor = f->ndirs = f->ninfo = 0;
    if (at < n) {
        snprintf(f->preset, sizeof f->preset, "%s", presets[at].path);
        conf_read(f->preset, form_value, f);
    }
    snprintf(f->name, sizeof f->name, "%.63s", typed[0] ? typed : at < n ? presets[at].name : "");
    f->changed = 1;
    form_lookup(f);
}

static void edit_command(struct form *f)
{
    char text[256];
    snprintf(text, sizeof text, "%s", f->command);
    if (!form_edit(f, text, sizeof text) || strcmp(text, f->command) == 0) {
        return;
    }
    if (strchr(text, ' ')) {
        f->pending_hit = -1;
        say_notice(1, "%s", _("The command is one program; its arguments go on the next line."));
        return;
    }
    snprintf(f->command, sizeof f->command, "%s", text);
    f->changed = 1;
}

/* Built: what its packages run (locachy-pkg commands: their desktop entries,
 * then their programs), to choose from, or one typed. Not built: typed. */
static void choose_command(struct form *f)
{
    static char items[64][320], programs[64][256], arguments[64][256];
    char title[200], *w[3], *out = NULL;
    int n = 0;
    if (!f->built) {
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        say_notice(0, "%s", _("Once it is built, Enter here lists what its packages run."));
        edit_command(f);
        return;
    }
    char *argv[] = { (char *)PKG, "commands", f->name, NULL };
    int rc = run_capture_env(argv, NULL, NULL, &out);
    if (rc != 0) {
        say_notice(1, "%s", _("Could not list container commands (locachy-pkg commands failed)."));
    } else {
        for (char *s = out, *nl = NULL; s && *s && n < 63; s = nl ? nl + 1 : NULL) {
            nl = strchr(s, '\n');
            if (nl) *nl = '\0';
            int k = base_split_tsv(s, w, 3);
            if (!w[0][0]) {
                continue;
            }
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
    if (at == n - 1) {
        edit_command(f);
    } else if (at >= 0) {
        snprintf(f->command, sizeof f->command, "%s", programs[at]);
        snprintf(f->arguments, sizeof f->arguments, "%s", arguments[at]);
        f->changed = 1;
    }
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

static void add_directory(struct form *f)
{
    char home_[256], dirs_[256], path[PATH_MAX], why[400], what[160];
    if (f->ndirs == MAX_DIRS) {
        say_notice(1, P_("%d directory at most.", "%d directories at most.", MAX_DIRS), MAX_DIRS);
        return;
    }
    open_user_dirs(home_, sizeof home_, dirs_, sizeof dirs_);
    /* TRANSLATORS: o is the o key; keep it. */
    snprintf(what, sizeof what, _("A folder of your home for %.60s: o on it."),
             f->name[0] ? f->name : _("the container"));
    if (!files_pick(home_, NULL, "inode/directory", what, path, sizeof path)) {
        if (files_close_asked()) {
            quit_asked = 1; /* the window's close, read by the file chooser */
        }
        return;
    }
    if (directory_refused(path, why, sizeof why)) {
        say_notice(1, "%s", why);
        return;
    }
    if (strlen(path) >= sizeof f->dirs[0]) {
        say_notice(1, _("%.200s: its path is too long."), path);
        return;
    }
    for (int i = 0; i < f->ndirs; i++) {
        if (strcmp(f->dirs[i], path) == 0) {
            say_notice(1, _("%.200s is there already."), path);
            return;
        }
    }
    snprintf(f->dirs[f->ndirs++], sizeof f->dirs[0], "%.255s", path);
    f->changed = 1;
    say_notice(0, _("%.200s: at the same path in it, from its next start."), path);
}

/* Wrap a disclosure by display cells, including translations without spaces. */
static int access_text(int row, const char *text)
{
    int width = screen_cols() - 4;
    while (*text && row < screen_rows() - 4) {
        char line[512];
        size_t n = 0, last_space = 0;
        int cells = 0;
        while (text[n] && n + 5 < sizeof line) {
            size_t next = n + 1;
            while (((unsigned char)text[next] & 0xC0) == 0x80) next++;
            char cp[8] = "";
            memcpy(cp, text + n, next - n);
            int cw = ui_cells(cp);
            if (cells + cw > width) break;
            if (text[n] == ' ') last_space = n;
            cells += cw;
            n = next;
        }
        if (text[n] && last_space) n = last_space;
        if (!n) break;
        memcpy(line, text, n);
        line[n] = '\0';
        screen_text(2, row++, line, FG, BG);
        text += n;
        text += strspn(text, " ");
    }
    return row + 1;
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

/* A new grant (real system access, its own Tor) is a person's choice, never a
 * side effect of selecting a recipe: the question (title) and what it allows
 * (details, NULL-terminated), on a screen of their own. 1 when allowed. */
static int grant(const char *title, const char *const details[])
{
    for (;;) {
        screen_fill(0, 0, screen_cols(), screen_rows(), BG);
        ui_hits_clear();
        screen_bar(_("packages"), NULL);
        screen_text(1, 1, title, WARN, BG);
        int row = 4;
        for (size_t i = 0; details[i]; i++) {
            row = access_text(row, _(details[i]));
        }
        /* TRANSLATORS: Y, N, Esc and Enter are key names; keep them. */
        screen_text(1, screen_rows() - 3, _("Y: allow and save   N, Esc or Enter: cancel without saving"), WARN, BG);
        /* TRANSLATORS: Y is the Y key; keep "Y: ". */
        int x = ui_button(1, screen_rows() - 2, _("Y: yes"), HIT_KEY + 'y');
        /* TRANSLATORS: N is the N key; keep "N: ". */
        ui_button(x, screen_rows() - 2, _("N: no"), HIT_KEY + 'n');
        screen_flush();
        int key = key_get(), mods = keys_modifiers();
        if (key == 0 || key == K_SHOWN || key == K_REPAINT) continue;
        if (key == K_POINTER) {
            key = confirmation_click();
            if (!key) continue;
            mods = 0;
        }
        /* y allows; n, Esc and Enter do not; any other key (home's, Alt+y) is
         * no answer: the question stays. */
        int act = key_action(key, mods), plain = !(mods & (KEYS_CTRL | KEYS_ALT | KEYS_META));
        if (act == ACT_QUIT) {
            quit_asked = 1;
            return 0;
        } else if (act == ACT_HELP) {
            help_screen();
            if (quit_asked) return 0;
        } else if (plain && (key == 'y' || key == 'Y')) {
            return 1;
        } else if (act == ACT_CANCEL || (plain && (key == 'n' || key == 'N' || key == '\n'))) {
            return 0;
        }
    }
}

/* The bytes of a configuration (a regular file, not a link) into buf: 0, or
 * -1 (errno ENOENT: not there; EFBIG: more than size). */
static int read_conf_bytes(const char *path, char *buf, size_t size, size_t *len)
{
    struct stat st;
    ssize_t n = 1;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    *len = 0;
    if (fd < 0) {
        return -1;
    }
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        errno = EINVAL;
        return -1;
    }
    while (*len < size && (n = read(fd, buf + *len, size - *len)) != 0) {
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) break;
        *len += (size_t)n;
    }
    int saved = n < 0 ? errno : *len == size ? EFBIG : 0;
    close(fd);
    errno = saved;
    return saved ? -1 : 0;
}

/* What the form was filled from (edit_container_with), for Save. */
static void form_snapshot(struct form *f, const char *path)
{
    f->snapshot_host = f->host;
    f->snapshot_own_tor = f->tor && f->own_tor;
    if (read_conf_bytes(path, f->snapshot, sizeof f->snapshot, &f->snapshot_len) == 0) {
        f->snapshot_state = 1;
    } else {
        f->snapshot_state = errno == ENOENT ? 0 : -1;
    }
}

/* locachy-app's lock of the container (APP_RUNTIME/NAME/control.lock),
 * only for Save's commit: a start, build or catalog merge of it in progress
 * is reported (EWOULDBLOCK), never waited for here. The descriptor, or -1. */
static int app_control_lock(const char *name)
{
    char path[320];
    snprintf(path, sizeof path, "%s/%s", APP_RUNTIME, name);
    if ((mkdir(APP_RUNTIME, 0700) != 0 && errno != EEXIST) || (mkdir(path, 0700) != 0 && errno != EEXIST)) {
        return -1;
    }
    snprintf(path, sizeof path, "%s/%s/control.lock", APP_RUNTIME, name);
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

/* Its configuration written (CONF_DIR/NAME.conf; a new one from its preset,
 * whose comment it keeps): 0, or -1 with the notice saying why not. */
static int form_save(struct form *f)
{
    char path[320], dirs_[VALUE_MAX + 1] = "", title[200], port_[sizeof f->tor_port];
    size_t len = 0;
    struct stat st;
    int own_tor = f->tor && f->own_tor, port = own_tor_port(f->tor_port); /* its own Tor only with tor */
    if (!base_valid_app_name(f->name, 0)) {
        say_notice(1, "%s", _("A name is letters, digits, . _ - (from a letter or digit)."));
        return -1;
    }
    snprintf(path, sizeof path, "%s/%s.conf", CONF_DIR, f->name);
    if (f->is_new && stat(path, &st) == 0) {
        say_notice(1, _("There is a container %s already."), f->name);
        return -1;
    }
    if (!f->package[0]) {
        say_notice(1, "%s", _("Its package is not set."));
        return -1;
    }
    for (int i = 0; i < f->ndirs; i++) {
        if (len + strlen(f->dirs[i]) + 1 > VALUE_MAX) {
            say_notice(1, P_("Its directories are more than a configuration line holds (%d character).",
                             "Its directories are more than a configuration line holds (%d characters).", VALUE_MAX),
                       VALUE_MAX);
            return -1;
        }
        len += (size_t)snprintf(dirs_ + len, sizeof dirs_ - len, "%s%s", i ? ":" : "", f->dirs[i]);
    }
    if (f->snapshot_state < 0) {
        say_notice(1, _("Cannot read %s as the form found it: nothing saved."), path);
        return -1;
    }
    if (own_tor && !port) {
        say_notice(1, _("Its own Tor's port %s is not a port: 1-65535, never full-system Tor's 9050."), f->tor_port);
        return -1;
    }
    /* The port as a number (its default written out); one that is no port
     * stays as it was, unused while its own Tor is not granted. */
    if (port) {
        snprintf(port_, sizeof port_, "%d", port);
    } else {
        snprintf(port_, sizeof port_, "%s", f->tor_port);
    }
    /* A grant is the configuration's as the form found it: Save below writes
     * only if it is still so. Nothing is locked while asking. */
    snprintf(title, sizeof title, _("Allow %s to access your real system?"), f->name);
    if (f->host && !f->snapshot_host && !grant(title, host_details)) {
        say_notice(0, _("%s: access not granted; nothing saved or installed."), f->name);
        return -1;
    }
    snprintf(title, sizeof title, _("Allow %s to run its own Tor?"), f->name);
    if (own_tor && !f->snapshot_own_tor && !grant(title, own_tor_details)) {
        say_notice(0, _("%s: its own Tor not granted; nothing saved or installed."), f->name);
        return -1;
    }
    /* The whole form in one commit, over the bytes it was filled from (a new
     * one: over its preset, the file not there yet); packages, the key from
     * before package and extras, goes. */
    const struct conf_change values[] = {
        { "package", f->package }, { "extras", f->extras }, { "command", f->command },
        { "arguments", f->arguments }, { "network", f->network ? "1" : "0" }, { "camera", f->camera ? "1" : "0" },
        { "directories", dirs_ }, { "host", f->host ? "1" : "0" }, { "tor", f->tor ? "1" : "0" },
        { "own_tor", own_tor ? "1" : "0" }, { "own_tor_port", port_ }, { "packages", NULL },
    };
    size_t nvalues = sizeof values / sizeof values[0];
    int lock = app_control_lock(f->name), r = -1, why;
    if (lock < 0) {
        why = errno;
    } else if (f->is_new) {
        char base[CONF_SNAPSHOT_MAX], *text = NULL;
        size_t blen = 0, tlen = 0;
        int applied = -1;
        if (!f->preset[0] || read_conf_bytes(f->preset, base, sizeof base, &blen) == 0) {
            applied = conf_changes_apply(base, blen, 0, values, nvalues, &text, &tlen);
        }
        r = applied == 0 ? conf_compare_exchange(path, NULL, 0, text, tlen) : -1;
        why = errno;
        free(text);
    } else {
        r = conf_compare_update(path, f->snapshot_state ? f->snapshot : NULL, f->snapshot_len, values, nvalues);
        why = errno;
    }
    if (lock >= 0) {
        close(lock);
    }
    if (r < 0) {
        if (why == EWOULDBLOCK) {
            say_notice(1, _("%s is being started or built: nothing saved; save it again in a moment."), f->name);
        } else if (why == ESTALE && f->is_new) {
            say_notice(1, _("There is a container %s already."), f->name);
        } else if (why == ESTALE) {
            say_notice(1, _("%s changed since this form was opened: nothing saved (leave it and open it again)."),
                       f->name);
        } else {
            say_notice(1, _("Cannot write %s."), path);
        }
        return -1;
    }
    say_notice(0, _("%s saved (%s): it is so from its next start, its packages from its next build."), f->name, path);
    f->is_new = f->changed = 0;
    return 0;
}

/* Enter on line l: 1 when the form is done. */
static int form_enter(struct form *f, const struct form_line *l)
{
    char text[VALUE_MAX + 1];
    if (l->field == F_PRESET) {
        form_preset(f);
    } else if (l->field == F_NAME && !f->is_new) {
        say_notice(0, "%s", _("The name of a container is fixed once it is made."));
    } else if (l->field == F_NAME) {
        snprintf(text, sizeof text, "%s", f->name);
        if (!form_edit(f, text, sizeof f->name)) {
            return 0;
        } else if (text[0] && !base_valid_app_name(text, 0)) {
            f->pending_hit = -1;
            say_notice(1, "%s", _("A name is letters, digits, . _ - (from a letter or digit)."));
        } else {
            snprintf(f->name, sizeof f->name, "%.63s", text);
            f->changed = 1;
        }
    } else if (l->field == F_PACKAGE || l->field == F_EXTRAS) {
        int one = l->field == F_PACKAGE;
        char *to = one ? f->package : f->extras;
        size_t size = one ? sizeof f->package : sizeof f->extras;
        snprintf(text, sizeof text, "%s", to);
        if (!form_edit(f, text, size) || strcmp(text, to) == 0) {
            return 0;
        } else if (!valid_packages(text, one ? 1 : MAX_PKGS - 1)) {
            f->pending_hit = -1;
            if (one) {
                say_notice(1, "%s", _("One package: letters, digits and @ . _ + -."));
            } else {
                say_notice(1, P_("Packages separated by spaces, %d at most: letters, digits and @ . _ + -.",
                                 "Packages separated by spaces, %d at most: letters, digits and @ . _ + -.", MAX_PKGS - 1),
                           MAX_PKGS - 1);
            }
        } else {
            snprintf(to, size, "%s", text);
            f->changed = 1;
            form_lookup(f);
        }
    } else if (l->field == F_COMMAND) {
        choose_command(f);
    } else if (l->field == F_ARGUMENTS) {
        snprintf(text, sizeof text, "%s", f->arguments);
        if (form_edit(f, text, sizeof f->arguments) && strcmp(text, f->arguments) != 0) {
            snprintf(f->arguments, sizeof f->arguments, "%.255s", text);
            f->changed = 1;
        }
    } else if (l->field == F_ACCESS) {
        f->host = !f->host;
        f->changed = 1;
        /* The number of rows changes when camera/directories are hidden. */
        struct form_line lines[FORM_LINES];
        int n = form_lines(f, lines);
        for (int i = 0; i < n; i++) if (lines[i].field == F_ACCESS) f->sel = i;
    } else if (l->field == F_NETWORK) {
        f->network = !f->network;
        f->changed = 1;
    } else if (l->field == F_TOR) { /* no, full-system Tor only, its own Tor too: never own_tor without tor */
        if (!f->tor) {
            f->tor = 1;
            f->own_tor = 0;
        } else if (!f->own_tor) {
            f->own_tor = 1;
        } else {
            f->tor = f->own_tor = 0;
        }
        f->changed = 1;
    } else if (l->field == F_TOR_PORT) {
        int port = own_tor_port(f->tor_port);
        if (port) {
            snprintf(text, sizeof text, "%d", port);
        } else {
            snprintf(text, sizeof text, "%s", f->tor_port);
        }
        if (!form_edit(f, text, sizeof f->tor_port)) {
            return 0;
        } else if (!own_tor_port(text)) {
            f->pending_hit = -1;
            say_notice(1, _("%s is not a port for its own Tor: 1-65535, never full-system Tor's 9050."), text);
        } else if (own_tor_port(text) != port) {
            snprintf(f->tor_port, sizeof f->tor_port, "%.7s", text);
            f->changed = 1;
        }
    } else if (l->field == F_CAMERA) {
        f->camera = !f->camera;
        f->changed = 1;
    } else if (l->field == F_DIRS) {
        add_directory(f);
    } else if (l->field == F_BUTTONS && f->button == B_CANCEL) {
        if (f->changed) {
            say_notice(0, _("%s: not saved."), f->name[0] ? f->name : _("The new container"));
        }
        return 1;
    } else if (l->field == F_BUTTONS) {
        if (form_save(f) < 0) {
            return 0;
        }
        if (f->button == B_BUILD) {
            char state[16], label[160];
            char *argv[] = { APP, "build", f->name, NULL };
            read_state(f->name, state, sizeof state);
            if (strcmp(state, "closed") != 0) {
                /* TRANSLATORS: b is the b key; keep it. */
                say_notice(1, _("%s saved; it is %s: stop it (home), then b builds it."), f->name, base_app_state_label(state));
            } else {
                snprintf(label, sizeof label, f->host ? _("install %s on the host") : _("build %s"), f->name);
                start_job(label, argv);
            }
        }
        return 1;
    }
    return 0;
}

/* The form of the container name (NULL: a new one, or pre-filled from seed),
 * until it is left. */
static void edit_container_with(const char *name, const struct form *seed)
{
    static struct form f;
    struct form_line l[FORM_LINES];
    char path[320];
    struct stat st;
    memset(&f, 0, sizeof f);
    f.is_new = name == NULL;
    if (seed) {
        f = *seed;
        form_lookup(&f);
        int n0 = form_lines(&f, l);
        for (int i = 0; i < n0; i++) {
            if (l[i].field == F_BUTTONS) f.sel = i;
        }
    } else if (name) {
        snprintf(f.name, sizeof f.name, "%s", name);
        snprintf(path, sizeof path, "%s/%s.conf", CONF_DIR, name);
        conf_read(path, form_value, &f);
        form_snapshot(&f, path);
        snprintf(path, sizeof path, "%s/%s/built", STATE, name);
        f.built = stat(path, &st) == 0;
        form_lookup(&f);
    }
    int quiet = 0; /* a motion: nothing to draw */
    f.pending_hit = -1;
    for (;;) {
        int n = form_lines(&f, l);
        if (f.sel >= n) {
            f.sel = n - 1;
        }
        if (!quiet) form_draw(&f, l, n);
        quiet = 0;
        int pending = f.pending_hit, clicks = f.pending_clicks;
        f.pending_hit = -1;
        int key = pending >= 0 ? K_POINTER : key_poll_timeout(-1, job ? 500 : 2000), mods = keys_modifiers();
        int job_changed = 0;
        if (key == 0 || key == K_SHOWN || (pkg_now() - last_job_check) >= 0.5) {
            job_changed = check_job();
        }
        if (key == 0) {
            if (!job_changed) quiet = 1;
            continue;
        }
        if (key == K_POINTER) { /* a click picks a line (a double click: Enter), or a button */
            mods = 0;
            int id = pending;
            key = 0;
            if (pending < 0) {
                const struct pointer_event *e = pointer_last();
                if (e->cancelled) {
                    quiet = 1;
                    continue;
                }
                id = e->button == BTN_LEFT && e->pressed ? ui_hit_at(e->col, e->row) : -1;
                clicks = e->clicks;
                key = e->wheel > 0 ? K_UP : e->wheel < 0 ? K_DOWN : 0;
            }
            if (id >= HIT_REMOVE && id - HIT_REMOVE < n) {
                f.sel = id - HIT_REMOVE;
                key = K_DEL;
            } else if (id >= HIT_BUTTON && id - HIT_BUTTON < BUTTONS) {
                for (int i = 0; i < n; i++) if (l[i].field == F_BUTTONS) f.sel = i;
                f.button = id - HIT_BUTTON;
                key = '\n';
            } else if (id >= HIT_ROW && id < n && l[id].field != F_ALWAYS && l[id].field != F_BUTTONS) {
                f.sel = id;
                key = clicks == 2 ? '\n' : 0;
            } else if (!key) {
                quiet = 1;
                continue;
            }
        }
        int act = key_list_action(key, mods);
        if (act == ACT_QUIT) {
            quit_asked = 1;
            break;
        } else if (act == ACT_HELP) {
            help_screen();
            if (quit_asked) break;
        } else if (act == ACT_CANCEL) {
            if (f.changed) {
                say_notice(0, _("%s: not saved."), f.name[0] ? f.name : _("The new container"));
            }
            break;
        } else if (key == K_UP || key == K_DOWN) {
            int step = key == K_UP ? -1 : 1, to = f.sel + step;
            if (to >= 0 && to < n && l[to].field == F_ALWAYS) {
                to += step;
            }
            if (to >= 0 && to < n) {
                f.sel = to;
            }
        } else if ((key == K_LEFT || key == K_RIGHT) && l[f.sel].field == F_BUTTONS) {
            f.button = (f.button + (key == K_LEFT ? BUTTONS - 1 : 1)) % BUTTONS;
        } else if (key == K_DEL && l[f.sel].field == F_DIRS && l[f.sel].index < f.ndirs) {
            int i = l[f.sel].index;
            memmove(f.dirs[i], f.dirs[i + 1], sizeof f.dirs[0] * (size_t)(f.ndirs - i - 1));
            f.ndirs--;
            f.changed = 1;
        } else if (key == '\n' && act == ACT_NONE) {
            if (form_enter(&f, &l[f.sel])) break;
            /* Editing Extras can move the clicked field. Keep its identity,
             * not its old screen coordinates or row number. */
            int base = f.pending_hit >= HIT_REMOVE ? HIT_REMOVE : HIT_ROW;
            int at = f.pending_hit - base;
            if (at >= 0 && at < n) {
                struct form_line clicked = l[at];
                int count = form_lines(&f, l);
                f.pending_hit = -1;
                for (int i = 0; i < count; i++) {
                    if (l[i].field == clicked.field && l[i].index == clicked.index) {
                        f.pending_hit = base + i;
                        break;
                    }
                }
            }
        }
        if (quit_asked) {
            break; /* Ctrl+Q or the window's close in one of its questions */
        }
    }
    load_containers();
    for (int i = 0; i < nconts; i++) {
        if (strcmp(conts[i].name, f.name) == 0) {
            sel[CONTAINERS] = i;
        }
    }
}

static void edit_container(const char *name)
{
    edit_container_with(name, NULL);
}

struct search_hit {
    char name[64], kind[16], package[128], extras[256], command[256], arguments[256];
    int network;
};

static int run_search(const char *prompt_label, struct search_hit *hits, char items[][320], int max, char *query,
                      size_t qsize)
{
    query[0] = '\0';
    if (!prompt(prompt_label, query, qsize) || !query[0]) {
        return -1;
    }
    if (!valid_packages(query, 8)) {
        say_notice(1, "%s", _("Search terms: letters, digits and @ . _ + -."));
        return -1;
    }
    say_notice(0, _("Searching recipes, repositories and the AUR for %s..."), query);
    draw();
    char qcopy[512], *argv[12], *w[8], *out = NULL, *save = NULL;
    int argc = 0;
    argv[argc++] = (char *)PKG;
    argv[argc++] = "search";
    snprintf(qcopy, sizeof qcopy, "%s", query);
    for (char *tok = strtok_r(qcopy, " ", &save); tok && argc < 10; tok = strtok_r(NULL, " ", &save)) {
        argv[argc++] = tok;
    }
    argv[argc] = NULL;
    int rc = run_capture_env(argv, "LOCACHY_APPS_CATALOG", APPS_CATALOG, &out);
    if (rc != 0) {
        free(out);
        say_notice(1, "%s", _("Search failed (could not query package catalog)."));
        return -1;
    }
    int n = 0;
    for (char *s = out, *nl = NULL; s && *s && n < max; s = nl ? nl + 1 : NULL) {
        nl = strchr(s, '\n');
        if (nl) *nl = '\0';
        int k = base_split_tsv(s, w, 8);
        if (k < 3 || !w[0][0]) continue;
        struct search_hit *h = &hits[n];
        memset(h, 0, sizeof *h);
        snprintf(h->name, sizeof h->name, "%.63s", w[0]);
        snprintf(h->kind, sizeof h->kind, "%.15s", w[1]);
        snprintf(h->package, sizeof h->package, "%.127s", w[2]);
        snprintf(h->extras, sizeof h->extras, "%.255s", k > 3 ? w[3] : "");
        snprintf(h->command, sizeof h->command, "%.255s", k > 4 ? w[4] : "");
        snprintf(h->arguments, sizeof h->arguments, "%.255s", k > 5 ? w[5] : "");
        h->network = k <= 6 || strcmp(w[6], "0") != 0;
        snprintf(items[n], 320, "[%-6.6s] %-22.22s %.260s", h->kind, h->name, k > 7 ? w[7] : h->package);
        n++;
    }
    free(out);
    if (n == 0) {
        say_notice(1, _("Nothing matched %s."), query);
        return -1;
    }
    say_notice(0, "%s", "");
    char title[240];
    /* TRANSLATORS: Enter is the Enter key; keep it. */
    snprintf(title, sizeof title, _("Search results for \"%s\" (Enter: choose)"), query);
    return choose(title, items, n);
}

static void search_container(void)
{
    static struct search_hit hits[64];
    static char items[64][320];
    char query[128];
    int at = run_search(_("Search container recipes, repositories and the AUR:"), hits, items, 64, query, sizeof query);
    if (at < 0) return;
    struct form seed = { 0 };
    seed.is_new = 1;
    seed.changed = 1;
    seed.button = B_BUILD;
    snprintf(seed.name, sizeof seed.name, "%s", hits[at].name);
    for (char *c = seed.name; *c; c++) {
        if (!isalnum((unsigned char)*c) && *c != '_' && *c != '-' && *c != '.') *c = '-';
    }
    if (strcmp(hits[at].kind, "recipe") == 0) { /* its whole configuration, including access and shared directories */
        snprintf(seed.preset, sizeof seed.preset, "%s/%.63s.conf", APPS_CATALOG, hits[at].name);
        if (conf_read(seed.preset, form_value, &seed) < 0) {
            say_notice(1, _("Cannot read %s; nothing saved or installed."), seed.preset);
            return;
        }
    } else {
        snprintf(seed.package, sizeof seed.package, "%s", hits[at].package);
        snprintf(seed.extras, sizeof seed.extras, "%s", hits[at].extras);
        snprintf(seed.command, sizeof seed.command, "%s", hits[at].command);
        snprintf(seed.arguments, sizeof seed.arguments, "%s", hits[at].arguments);
        seed.network = hits[at].network;
    }
    edit_container_with(NULL, &seed);
}

static void container_key(int key)
{
    if (key == '/') {
        search_container();
        return;
    } else if (key == 'n') {
        edit_container(NULL);
        return;
    } else if (key == 'l') {
        show_log = !show_log;
        return;
    }
    if (sel[CONTAINERS] >= nconts) {
        return;
    }
    struct container *c = &conts[sel[CONTAINERS]];
    char text[400], label[160];
    if (key == '\n') {
        char name[64];
        snprintf(name, sizeof name, "%s", c->name); /* conts is loaded anew meanwhile */
        edit_container(name);
    } else if (key == 'b' || key == 'r') {
        char *argv[] = { APP, key == 'b' ? "build" : "rollback", c->name, NULL };
        snprintf(label, sizeof label, key == 'b' ? c->host ? _("install %s on the host") : _("build %s") :
                 _("roll back %s"), c->name);
        if (key == 'r' && c->host) {
            say_notice(1, "%s", _("Its packages are on the host; there is no private build to roll back."));
        } else if (strcmp(c->state, "closed") != 0) {
            say_notice(1, _("%s is %s: stop it (home) first."), c->name, base_app_state_label(c->state));
        } else if (key == 'b' || yes(_("Roll back to its previous build?"))) {
            start_job(label, argv);
        }
    } else if (key == K_DEL) {
        snprintf(text, sizeof text, c->host ? _("Remove %s from home? Host packages and your files will be kept.") :
                 _("Remove %s (its configuration and builds)?"), c->name);
        if (strcmp(c->state, "closed") != 0) {
            say_notice(1, _("%s is %s: stop it (home) first."), c->name, base_app_state_label(c->state));
        } else if (yes(text)) {
            int data = 0;
            if (!c->host) {
                snprintf(text, sizeof text, _("Its home too (%s/%s/data: its settings, its files)?"), STATE, c->name);
                data = yes(text);
            }
            char *argv[] = { APP, "remove", c->name, data ? "--data" : NULL, NULL };
            snprintf(label, sizeof label, data ? _("remove %s and its home") : _("remove %s"), c->name);
            start_job(label, argv);
        }
    }
}

static void host_key(int key)
{
    char text[512] = "", label[160];
    if (key == '/') {
        static struct search_hit hits[64];
        static char items[64][320];
        int at = run_search(_("Search repositories and the AUR:"), hits, items, 64, text, sizeof text);
        if (at >= 0 && hits[at].package[0]) {
            char *argv[] = { PKG, "install", hits[at].package, NULL };
            snprintf(label, sizeof label, _("add %s to the host"), hits[at].package);
            start_job(label, argv);
        }
    } else if (key == 'i') {
        /* One or more names, separated by spaces: each its own argument. */
        if (prompt(_("Packages to add, separated by spaces (repositories or the AUR):"), text, sizeof text) &&
            text[0]) {
            char *argv[32 + 3], *save = NULL;
            int n = 0;
            if (!valid_packages(text, 32)) {
                say_notice(1, "%s", _("Package names: letters, digits and @ . _ + -, at most 32."));
                return;
            }
            snprintf(label, sizeof label, _("add %s to the host"), text);
            argv[n++] = PKG;
            argv[n++] = "install";
            for (char *w = strtok_r(text, " ", &save); w; w = strtok_r(NULL, " ", &save)) {
                argv[n++] = w;
            }
            argv[n] = NULL;
            if (n > 2) {
                start_job(label, argv);
            }
        }
    } else if (key == K_DEL && sel[HOST] < nleaves) {
        char *name = leaves[sel[HOST]];
        snprintf(text, sizeof text, _("Remove %s from the host (and what only it needs)?"), name);
        if (yes(text)) {
            char *argv[] = { PKG, "remove", name, NULL };
            snprintf(label, sizeof label, _("remove %s from the host"), name);
            start_job(label, argv);
        }
    } else if (key == 's' && yes(_("Install what the manifest names and remove what it does not?"))) {
        char *argv[] = { PKG, "sync", NULL };
        start_job(_("bring the host to its manifest"), argv);
    }
}

static void updates_key(int key)
{
    if (key == 'c') {
        char *argv[] = { PKG, "plan", NULL };
        start_job(_("check for updates"), argv);
    } else if (key == ' ' && sel[UPDATES] < ntargets) {
        targets[sel[UPDATES]].marked = !targets[sel[UPDATES]].marked;
    } else if (key == '\n' && sel[UPDATES] < ntargets) {
        show_log = 0; /* its details, not the output */
    } else if (key == 'a') {
        char *argv[MAX_TARGETS + 3], question[512];
        snprintf(question, sizeof question, "%s", _("Apply:"));
        int n = 0;
        argv[n++] = PKG;
        argv[n++] = "apply";
        for (int i = 0; i < ntargets; i++) {
            if (targets[i].marked) {
                argv[n++] = targets[i].name;
                strncat(question, " ", sizeof question - strlen(question) - 1);
                strncat(question, targets[i].name, sizeof question - strlen(question) - 1);
            }
        }
        argv[n] = NULL;
        if (n == 2) {
            /* TRANSLATORS: Space is the Space key; keep it. */
            say_notice(1, "%s", _("Nothing is marked (Space marks)."));
        } else if (yes(question)) {
            start_job(question, argv);
        }
    } else if (key == 'u' && yes(_("Update LOCachy source and updater now (without host packages)?"))) {
        char *argv[] = { PKG, "source-update", NULL };
        start_job(_("update LOCachy source"), argv);
    } else if (key == 'R') {
        if (!base_power_ready()) {
            /* TRANSLATORS: Home and SSH reach process 1; a window of this program cannot. */
            say_notice(1, "%s", _("Restart from home or over SSH: this window cannot reach the system."));
        } else if (yes(_("Reboot the machine now? (If a system job is running, init waits for it to finish.)"))) {
            base_reboot();
        }
    }
}

/* What a pointer event does on a page, as a key (a button's, with its
 * modifiers in *mods): -1 to redraw, 0 nothing. */
static int pointer_key(int n, int *mods)
{
    const struct pointer_event *e = pointer_last();
    *mods = 0;
    if (e->cancelled) return textsel_pointer(e, 0) != TEXTSEL_NONE ? -1 : 0;
    int id = ui_hit_at(e->col, e->row);
    if (e->wheel) {
        if (id == HIT_LOWER && page == CONTAINERS && !job && !show_log) {
            details_from -= 3 * e->wheel; /* draw_lower keeps it in range */
        } else if (id == HIT_LOWER) {
            if (!log_visible_rows || !log_max_scroll) return 0;
            scroll_log(3 * e->wheel);
        } else {
            sel[page] -= e->wheel;
            sel[page] = sel[page] < 0 ? 0 : sel[page] >= n ? (n > 0 ? n - 1 : 0) : sel[page];
        }
        return -1;
    }
    /* The lower pane's text and the notice: selected as in term, offered as
     * the primary selection once made. */
    int got = textsel_pointer(e, id == HIT_LOWER || e->row == screen_rows() - 1);
    if (got == TEXTSEL_MADE) {
        char *text = textsel_get();
        if (text && text[0]) {
            copy_text(1, text);
        }
        free(text);
    }
    if (got != TEXTSEL_NONE) return -1;
    if (e->button != BTN_LEFT || !e->pressed) return 0;
    if (id >= HIT_KEY) {
        *mods = (id - HIT_KEY) >> 16;
        return (id - HIT_KEY) & 0xFFFF;
    }
    textsel_clear(); /* a row or a page: the pane shows another's */
    if (id >= HIT_TAB && id < HIT_LOWER) {
        page = id - HIT_TAB;
        return -1;
    }
    if (id >= HIT_ROW && id < n) {
        sel[page] = id;
        return e->clicks == 2 ? '\n' : -1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    tty_backend_maybe_sudo(argc, argv);
    screen_open(BASE_FONT);
    keys_open();
    load_all();
    find_job(); /* after the containers: a build's label says whether it installs on the host */
    if (!notice[0]) {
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
    draw();
    for (;;) {
        if (quit_asked) {
            return 0; /* Ctrl+Q or the window's close, read in a question, a list or a form */
        }
        int key = key_poll_timeout(-1, job ? 500 : 2000), mods = keys_modifiers();
        int job_changed = 0;
        if (key == 0 || key == K_SHOWN || (pkg_now() - last_job_check) >= 0.5) {
            job_changed = check_job();
        }
        if (key == K_REPAINT) {
            draw();
            continue;
        }
        int n = list_len();
        if (key == K_POINTER) {
            key = pointer_key(n, &mods);
            if (key == 0) {
                if (job_changed) draw();
                continue;
            }
        }
        if (key == 0) {
            if (job_changed || ((job || show_log) && log_file_changed())) {
                draw();
            }
            continue;
        }
        if (key == K_ACT_HOME) {
            if (job_changed) draw();
            continue; /* process 1's: a selection stays */
        }
        int act = key_list_action(key, mods);
        if (act == ACT_QUIT) {
            return 0; /* its jobs go on (locachy-jobs) */
        } else if (act == ACT_HELP) {
            help_screen();
            if (quit_asked) return 0;
            draw();
            continue;
        } else if (act == ACT_CANCEL) {
            int had_sel = textsel_active();
            textsel_clear(); /* Esc, q: the selection goes; nothing else at the top */
            if (had_sel || job_changed) draw();
            continue;
        }
        if (act == ACT_COPY) {
            key = K_ACT_COPY; /* Ctrl+C: the selection, or the whole pane after Ctrl+A */
        } else if (act == ACT_SELECT_ALL) {
            key = K_ACT_SELECT_ALL; /* Ctrl+A on the pane: all of it, for Ctrl+C */
        } else if (act == ACT_FIND) {
            key = '/'; /* Ctrl+F searches as / does */
        } else if (act == ACT_DELETE || act == ACT_DELETE_PERMANENT) {
            key = K_DEL;
        } else if (act != ACT_NEXT_FIELD && act != ACT_PREV_FIELD && act != ACT_NONE) {
            key = 0; /* the table's other actions are nothing here */
        } else if (key >= ' ' && key < 0x7F && (mods & (KEYS_ALT | KEYS_META))) {
            key = 0; /* a letter's command is the letter alone: Alt+y is not y */
        }
        int cleared_sel = 0;
        if (key > 0 && key != K_ACT_COPY && key != K_ACT_SELECT_ALL) {
            cleared_sel = textsel_active() || pane_all;
            textsel_clear(); /* what the pane shows may change */
            pane_all = 0;
        }
        int dirty = job_changed || cleared_sel || key == -1;
        if (key == K_ACT_COPY) {
            if (pane_all) {
                copy_pane();
            } else {
                copy_key();
            }
            pane_all = 0;
            dirty = 1;
        } else if (key == K_ACT_SELECT_ALL) {
            textsel_clear();
            pane_all = 1;
            show_notice(0, _("The whole pane is selected: Ctrl+C copies it."));
            dirty = 1;
        } else if (key == 'g' && !job && nwanted) {
            continue_job();
            dirty = 1;
        } else if (act == ACT_NEXT_FIELD || act == ACT_PREV_FIELD) {
            page = (page + (act == ACT_PREV_FIELD ? PAGES - 1 : 1)) % PAGES;
            dirty = 1;
        } else if (key == K_UP) {
            if (sel[page] > 0) {
                sel[page]--;
                dirty = 1;
            }
        } else if (key == K_DOWN) {
            if (sel[page] < n - 1) {
                sel[page]++;
                dirty = 1;
            }
        } else if ((key == K_PGUP || key == K_PGDN) && (job || show_log)) { /* the output pane scrolls */
            if (log_visible_rows > 0) {
                int prev_from = log_from;
                int step = log_visible_rows > 2 ? log_visible_rows - 2 : 1;
                scroll_log(key == K_PGUP ? step : -step);
                if (log_from != prev_from) dirty = 1;
            }
        } else if ((key == K_PGUP || key == K_PGDN) && page == CONTAINERS && n > 0 &&
                   details_total > details_rows) { /* its details, more than they fit, scroll */
            int prev_from = details_from;
            int step = details_rows > 1 ? details_rows - 1 : 1;
            details_from += key == K_PGUP ? -step : step; /* draw_lower keeps it in range */
            if (details_from != prev_from) dirty = 1;
        } else if ((key == K_PGUP || key == K_PGDN) && n > 0) {
            int prev_sel = sel[page];
            int step = (screen_rows() - 6) / 2;
            step = step > 0 ? step : 1;
            sel[page] += key == K_PGUP ? -step : step;
            sel[page] = sel[page] < 0 ? 0 : sel[page] >= n ? n - 1 : sel[page];
            if (sel[page] != prev_sel) dirty = 1;
        } else if (key == K_BOL) {
            if (sel[page] != 0) {
                sel[page] = 0;
                dirty = 1;
            }
        } else if (key == K_EOL && n > 0) {
            if (sel[page] != n - 1) {
                sel[page] = n - 1;
                dirty = 1;
            }
        } else if (key == 'l') {
            show_log = !show_log;
            dirty = 1;
        } else if (key == K_SHOWN) {
            load_all();
            if (nwanted) {
                for (int i = 0; i < nwanted; i++) {
                    key_source(wanted[i].name, wanted[i].origin, sizeof wanted[i].origin);
                }
                wanted_keys_refresh();
            }
            dirty = 1;
        } else if (key > 0 && page == UPDATES) {
            if (key == 'c' || key == ' ' || key == '\n' || key == 'a' || key == 'u' || key == 'R') {
                updates_key(key);
                dirty = 1;
            }
        } else if (key > 0 && page == CONTAINERS) {
            if (key == '/' || key == 'n' || key == 'l' || key == '\n' || key == 'b' || key == 'r' || key == K_DEL) {
                container_key(key);
                dirty = 1;
            }
        } else if (key > 0 && page == HOST) {
            if (key == '/' || key == 'i' || key == K_DEL || key == 's') {
                host_key(key);
                dirty = 1;
            }
        }
        if (dirty) {
            draw();
        }
    }
}
