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
#include "clipboard.h"
#include "exec.h"
#include "file-io.h"
#include "files.h"
#include "jobs.h"
#include "own-tor.h"
#include "textsel.h"
#include "tty-backend.h"
#include "ui-app.h"
#include "ui-form.h"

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
#ifndef AUR_PROVIDERS_FILE
#define AUR_PROVIDERS_FILE AUR_PROVIDERS
#endif
#define TRUST_TOOL "sudo locachy-build --trust-key"
#define MANIFEST "/etc/locachy/packages"
/* As locachy-pkg takes them when rc.conf does not say. */
#define DEFAULT_UPDATE_REPO "https://github.com/niuyuanzhao/locachy.git"
#define DEFAULT_APPS_REPO   "https://github.com/niuyuanzhao/locachy-apps.git"

#define MAX_ROWS 1024
#define MAX_TARGETS 64
#define MAX_LEAVES 512
#define MAX_CPKGS 2048 /* the packages of all the containers' builds */
#define VALUE_MAX 480 /* a value of a configuration: its line stays under conf_read's 512 */
#define HIT_KEY (UI_APP_HIT_USER + 1000) /* + the key a button stands for, with MODS(its modifiers) */
#define MODS(m) ((m) << 16)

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
static int job;
static int job_result = -1;
static char job_label[160], job_log[512], job_state[16];
static struct jobs_watch job_watch = { .interval = 0.5 };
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
/* The AUR dependency providers the last job stopped to choose, in its output's
 * order; chosen: a candidate recorded in AUR_PROVIDERS_FILE. */
#define MAX_PROVIDERS 16
#define MAX_PROV_OPTS 32
struct prov_opt {
    char name[64], version[64], desc[160];
    int votes, out_of_date;
};
struct prov_need {
    char cap[64], spec[128], previous[64], chosen[64];
    struct prov_opt opts[MAX_PROV_OPTS];
    int nopts;
};
static struct prov_need pending_prov[MAX_PROVIDERS];
static int npending_prov;
static struct ui_log job_output;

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
    for (int i = 0; i < ntargets; i++) if (!strcmp(targets[i].name, name)) return &targets[i];
    if (ntargets == MAX_TARGETS) return NULL;
    struct target *t = &targets[ntargets++];
    memset(t, 0, sizeof *t);
    base_copy_z(t->name, sizeof t->name, name);
    return t;
}

/* A repository and its branch as an update follows them, or off. */
static void follows(char *out, size_t size, const char *repo, const char *branch)
{
    if (!repo[0] || !strcmp(repo, "0") || !strcmp(repo, "off")) base_copy_z(out, size, _("off"));
    else snprintf(out, size, "%.250s (%.120s)", repo, branch[0] ? branch : "main");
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
    int rc = base_child_run(&(struct base_child_spec){
        .argv = argv, .flags = BASE_CHILD_GROUP | BASE_CHILD_DEFAULT_NULL,
        .out = { .buf = buf, .cap = CAPTURE_MAX },
    });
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

/* Its app cgroup's state: closed (nothing in it, cgroup_populated), else
 * frozen or running. */
static void read_state(const char *name, char *out, size_t size)
{
    char path[160];
    snprintf(path, sizeof path, "/sys/fs/cgroup/app_%s/cgroup.events", name);
    snprintf(out, size, "%s", !cgroup_populated(path) ? "closed" : cgroup_frozen(path) ? "frozen" : "running");
}

static int cmp_first_str(const void *a, const void *b)
{
    return strcmp((const char *)a, (const char *)b);
}

static int add_container(const char *name, const char *preset, void *arg)
{
    (void)arg;
    struct container *c = &conts[nconts];
    char path[512], desc[1024], *line = NULL;
    size_t cap = 0;
    struct stat st;
    memset(c, 0, sizeof *c);
    snprintf(c->name, sizeof c->name, "%s", name);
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
        snprintf(source_line, sizeof source_line, _("LOCachy source: %.7s installed, %.7s not finished; updates: %s"),
                 commit, pending, from);
    else if (pending[0])
        snprintf(source_line, sizeof source_line,
                 _("LOCachy source: its commit is not recorded, %.7s not finished; updates: %s"), pending, from);
    else if (commit[0])
        snprintf(source_line, sizeof source_line, _("LOCachy source: %.7s installed; updates: %s"), commit, from);
    else
        snprintf(source_line, sizeof source_line, _("LOCachy source: its commit is not recorded; updates: %s"), from);
    snprintf(path, sizeof path, "%s/CATALOG", APPS_CATALOG);
    struct conf_field catf[] = { { "origin", catalog[0], sizeof catalog[0], 0 },
                                 { "commit", catalog[1], sizeof catalog[1], 0 } };
    apps_missing = conf_read_fields(path, catf, 2) < 0;
    const char *csha = catalog[1][0] ? catalog[1] : "?";
    if (apps_missing) base_copy_z(inst, sizeof inst, _("none installed"));
    else if (!strcmp(catalog[0], "bootstrap"))
        base_copy_z(inst, sizeof inst, _("from the system, not yet from the apps repository"));
    else
        snprintf(inst, sizeof inst,
                 !strcmp(catalog[0], "medium") ? _("%.7s from the installation medium")
                                               : _("%.7s from the apps repository"), csha);
    follows(from, sizeof from, rc[2], rc[3]);
    apps_on = !(!rc[2][0] || !strcmp(rc[2], "0") || !strcmp(rc[2], "off"));
    snprintf(apps_line, sizeof apps_line, _("App presets: %s; updates: %s"), inst, from);

    /* Load cached update plan. */
    char *f[5], *out = NULL;
    nrows = ntargets = 0;
    checked[0] = '\0';
    plan_failed = 0;
    target("host");
    target("locachy");
    if (apps_on) target("apps");
    if (run_capture_env((char *[]){ (char *)PKG, "plan", "--cached", "--machine", NULL }, NULL, NULL, &out) != 0) {
        plan_failed = 1;
    } else {
        for (char *cur = out; cur && *cur;) {
            int n = base_tsv_next(&cur, f, 5);
            if (n >= 2 && strcmp(f[0], "checked") == 0) {
                snprintf(checked, sizeof checked, "%s", f[1]);
                continue;
            }
            if (n < 3 || nrows == MAX_ROWS) continue;
            struct row *r = &rows[nrows++];
            snprintf(r->target, sizeof r->target, "%s", f[0]);
            snprintf(r->kind, sizeof r->kind, "%s", f[1]);
            snprintf(r->what, sizeof r->what, "%s", f[2]);
            snprintf(r->old, sizeof r->old, "%s", n > 3 ? f[3] : "");
            snprintf(r->new_, sizeof r->new_, "%s", n > 4 ? f[4] : "");
            struct target *t = target(r->target);
            if (!t) continue;
            if (!strcmp(r->kind, "repo")) t->repo++;
            else if (!strcmp(r->kind, "aur")) t->aur++;
            else if (!strcmp(r->kind, "missing")) t->missing++;
            else if (!strcmp(r->kind, "rebuild") || !strcmp(r->kind, "local")) {
                if (!t->rebuild++)
                    snprintf(t->why, sizeof t->why, !strcmp(r->kind, "local") ? _("local package %.180s") : "%.180s", r->what);
            } else if (!strcmp(r->kind, "merge")) t->merge++;
            else if (!strcmp(r->kind, "state")) snprintf(t->state, sizeof t->state, "%s", r->what);
            else if (!strcmp(r->kind, "note")) {
                size_t len = strlen(t->note);
                snprintf(t->note + len, sizeof t->note - len, "%s%s", len ? "; " : "", r->what);
            }
        }
        for (int i = 0; i < ntargets; i++) {
            struct target *t = &targets[i];
            t->marked = (t->repo || t->aur || t->rebuild || t->missing) &&
                        (!t->state[0] || strcmp(t->state, "closed") == 0);
        }
    }
    free(out);
    out = NULL;

    load_containers();

    /* Load host manifest and package counts. */
    nleaves = nothers = nmissing = ndrift = 0;
    closure[0] = '\0';
    installed = -1;
    foreign = installed_bytes = 0;
    status_failed = 0;
    if (run_capture_env((char *[]){ (char *)PKG, "status", "--machine", NULL }, NULL, NULL, &out) != 0) {
        status_failed = 1;
    } else {
        for (char *cur = out; cur && *cur;) {
            int n = base_tsv_next(&cur, f, 4);
            if (n < 2) continue;
            if (!strcmp(f[0], "leaf") && nleaves < MAX_LEAVES) {
                snprintf(leaves[nleaves], sizeof leaves[0], "%s", f[1]);
                snprintf(leaf_versions[nleaves], sizeof leaf_versions[0], "%s", n > 2 ? f[2] : "");
                leaf_bytes[nleaves++] = n > 3 ? atoll(f[3]) : 0;
            } else if (!strcmp(f[0], "closure")) snprintf(closure, sizeof closure, "%s", f[1]);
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
    job = job_watch.id = id;
    job_result = -1;
    snprintf(job_state, sizeof job_state, "%s", position ? "queued" : "running");
    log_from = 0;
    show_log = 1;
    nwanted = 0;
    npending_prov = 0;
    snprintf(job_label, sizeof job_label, "%s", label);
    jobs_log_path(id, job_log, sizeof job_log);
    ui_log_reset(&job_output);
    job_watch.next = 0; /* a job just started or stopped: the next loop checks it */
    keep_args(kind, args);
    if (continued) {
        say_notice(0, _("%s: continuing; it goes on if you leave."), label);
    } else if (position) {
        say_notice(0, _("%s: queued (%d before it); it goes on if you leave."), label, position);
    } else {
        say_notice(0, _("%s: running; it goes on if you leave."), label);
    }
}

/* The job argv (PKG's or APP's command; its own arguments from argv[2]).
 * A host program's build is a host package transaction: app-host-build. */
static void start_job(const char *label, char *const argv[])
{
    static const struct { const char *cmd, *kind; int is_app; } kinds[] = {
        { "install", "pkg-install", 0 }, { "remove", "pkg-remove", 0 }, { "sync", "pkg-sync", 0 },
        { "plan", "pkg-plan", 0 }, { "apply", "pkg-apply", 0 }, { "source-update", "locachy-source", 0 },
        { "build", "app-build", 1 }, { "rollback", "app-rollback", 1 }, { "remove", "app-remove", 1 },
    };
    int of_pkg = strcmp(argv[0], PKG) == 0, of_app = !of_pkg && strcmp(argv[0], APP) == 0;
    const char *kind = NULL;
    for (size_t i = 0; argv[1] && (of_pkg || of_app) && i < sizeof kinds / sizeof kinds[0]; i++) {
        if (kinds[i].is_app == of_app && !strcmp(argv[1], kinds[i].cmd)) {
            kind = kinds[i].kind;
            if (!strcmp(kind, "app-build") && argv[2] && argv[2][0] && !strchr(argv[2], '/')) {
                char path[512];
                int host = 0;
                snprintf(path, sizeof path, "%s/%s.conf", CONF_DIR, argv[2]);
                struct conf_field host_field = { "host", &host, CONF_FIELD_BOOL, 0 };
                conf_read_fields(path, &host_field, 1);
                if (host) kind = "app-host-build";
            }
            break;
        }
    }
    if (!kind) { say_notice(1, _("Cannot start %s."), label); return; }
    submit_job(label, kind, argv + 2, 0);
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
        size_t flen;
        if (strncmp(line, "Source key to trust: ", 21) != 0 || sscanf(line + 21, "%63s %71s %c", name, fpr, &more) != 2 ||
            ((flen = strspn(fpr, "0123456789ABCDEF")) != 40 && flen != 64) || fpr[flen] || !valid_packages(name, 1)) {
            continue;
        }
        int known = 0;
        for (int i = 0; i < nwanted && !known; i++)
            known = !strcmp(wanted[i].name, name) && !strcmp(wanted[i].fpr, fpr);
        if (!known && nwanted < MAX_KEYS) {
            base_copy_z(wanted[nwanted].name, sizeof wanted[nwanted].name, name);
            base_copy_z(wanted[nwanted].fpr, sizeof wanted[nwanted].fpr, fpr);
            key_source(name, wanted[nwanted].origin, sizeof wanted[nwanted].origin);
            wanted[nwanted++].trusted = 0;
        }
    }
    free(line);
    if (f) fclose(f);
    return nwanted;
}

/* Which of them a person has trusted since: locachy-build --trust-key takes
 * each one it trusts out of UNTRUSTED_KEYS. Without that file none is taken
 * as trusted. Read every line dynamically so fingerprints past 8 KiB are never
 * truncated into false "trusted now" status. */
static int wanted_keys_refresh(void)
{
    int prev[MAX_KEYS], changed = 0;
    for (int i = 0; i < nwanted; i++) prev[i] = wanted[i].trusted;
    FILE *f = fopen(UNTRUSTED_KEYS, "re");
    if (!f) {
        for (int i = 0; i < nwanted; i++) { wanted[i].trusted = 0; changed |= prev[i] != 0; }
        return changed;
    }
    int still_untrusted[MAX_KEYS] = { 0 };
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, f) > 0) {
        line[strcspn(line, "\r\n")] = '\0';
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\t')) line[--len] = '\0';
        char *fpr = line + len;
        while (fpr > line && fpr[-1] != ' ' && fpr[-1] != '\t') fpr--;
        for (int i = 0; i < nwanted; i++)
            if (!strcmp(fpr, wanted[i].fpr)) still_untrusted[i] = 1;
    }
    int err = ferror(f) || !feof(f);
    free(line);
    fclose(f);
    for (int i = 0; i < nwanted; i++) {
        wanted[i].trusted = !err && !still_untrusted[i];
        changed |= prev[i] != wanted[i].trusted;
    }
    return changed;
}

static void on_provider_kv(const char *key, const char *value, void *arg)
{
    (void)arg;
    if (!key[0] || !value[0]) return;
    for (int i = 0; i < npending_prov; i++) {
        if (strcmp(pending_prov[i].cap, key) != 0) continue;
        for (int k = 0; k < pending_prov[i].nopts; k++) {
            if (strcmp(pending_prov[i].opts[k].name, value) == 0) {
                base_copy_z(pending_prov[i].chosen, sizeof pending_prov[i].chosen, value);
                break;
            }
        }
    }
}

/* Re-read AUR_PROVIDERS_FILE and mark each pending provider resolved only when
 * the recorded package matches one of its valid candidate options. */
static int pending_providers_refresh(void)
{
    char prev[MAX_PROVIDERS][64];
    for (int i = 0; i < npending_prov; i++) {
        base_copy_z(prev[i], sizeof prev[i], pending_prov[i].chosen);
        pending_prov[i].chosen[0] = '\0';
    }
    if (npending_prov > 0) conf_kv_read(AUR_PROVIDERS_FILE, on_provider_kv, NULL);
    int changed = 0;
    for (int i = 0; i < npending_prov; i++) changed |= strcmp(prev[i], pending_prov[i].chosen) != 0;
    return changed;
}

static int pending_providers_unresolved(void)
{
    int n = 0;
    for (int i = 0; i < npending_prov; i++) n += !pending_prov[i].chosen[0];
    return n;
}

static struct prov_need *find_or_add_prov(const char *cap, const char *spec, const char *previous)
{
    if (!cap || !cap[0] || !valid_packages(cap, 1)) return NULL;
    for (int i = 0; i < npending_prov; i++) {
        if (strcmp(pending_prov[i].cap, cap) != 0) continue;
        if (spec && spec[0]) base_copy_z(pending_prov[i].spec, sizeof pending_prov[i].spec, spec);
        if (previous && previous[0]) base_copy_z(pending_prov[i].previous, sizeof pending_prov[i].previous, previous);
        return &pending_prov[i];
    }
    if (npending_prov >= MAX_PROVIDERS) return NULL;
    struct prov_need *p = &pending_prov[npending_prov++];
    memset(p, 0, sizeof *p);
    base_copy_z(p->cap, sizeof p->cap, cap);
    base_copy_z(p->spec, sizeof p->spec, spec && spec[0] ? spec : cap);
    if (previous && previous[0]) base_copy_z(p->previous, sizeof p->previous, previous);
    return p;
}

/* The AUR dependency providers the last job stopped to choose: structured
 * "AUR provider to choose:" and "AUR provider option:" lines in its log. */
static int parse_providers(void)
{
    char *line = NULL;
    size_t cap = 0;
    FILE *f = job_log[0] ? fopen(job_log, "re") : NULL;
    npending_prov = 0;
    while (f && getline(&line, &cap, f) > 0) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strncmp(line, "AUR provider to choose: ", 24) == 0) {
            char need_cap[64], spec[128], prev[64], more;
            int got = sscanf(line + 24, "%63s %127s %63s %c", need_cap, spec, prev, &more);
            if (got == 2 || got == 3)
                find_or_add_prov(need_cap, spec, got == 3 && valid_packages(prev, 1) ? prev : NULL);
        } else if (strncmp(line, "AUR provider option: ", 21) == 0) {
            char *fields[6];
            int nf = base_split_tsv(line + 21, fields, 6);
            if (nf < 5 || !fields[1][0] || !valid_packages(fields[1], 1)) continue;
            struct prov_need *p = find_or_add_prov(fields[0], NULL, NULL);
            if (!p || p->nopts >= MAX_PROV_OPTS) continue;
            int dup = 0;
            for (int k = 0; k < p->nopts && !dup; k++) dup = strcmp(p->opts[k].name, fields[1]) == 0;
            if (dup) continue;
            struct prov_opt *o = &p->opts[p->nopts++];
            memset(o, 0, sizeof *o);
            base_copy_z(o->name, sizeof o->name, fields[1]);
            base_copy_z(o->version, sizeof o->version, fields[2]);
            o->votes = atoi(fields[3]);
            o->out_of_date = atoi(fields[4]) != 0;
            if (nf >= 6) base_copy_z(o->desc, sizeof o->desc, fields[5]);
        }
    }
    free(line);
    if (f) fclose(f);
    int kept = 0;
    for (int i = 0; i < npending_prov; i++) {
        if (pending_prov[i].nopts > 0) {
            if (kept != i) pending_prov[kept] = pending_prov[i];
            kept++;
        }
    }
    npending_prov = kept;
    if (npending_prov > 0) pending_providers_refresh();
    return npending_prov;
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
        for (int k = 0; k < n && !known; k++) known = !strcmp(fprs[k], wanted[i].fpr);
        if (!known) fprs[n++] = wanted[i].fpr;
    }
    qsort(fprs, (size_t)n, sizeof fprs[0], by_text);
    size_t len = (size_t)snprintf(out, size, "%s", n ? TRUST_TOOL : "");
    for (int i = 0; i < n && len < size; i++) len += (size_t)snprintf(out + len, size - len, " %s", fprs[i]);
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
    int changed = !startup && !job && nwanted ? wanted_keys_refresh() : 0;
    if (!startup && !job && npending_prov) changed |= pending_providers_refresh();
    struct jobs_watch_event ev;
    job_watch.id = job;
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
        jobs_log_path(r->id, job_log, sizeof job_log);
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
        ui_log_reset(&job_output);
        if (!jobs_ended(r)) {
            job = r->id;
            job_result = -1;
            nwanted = 0;
            npending_prov = 0;
            snprintf(job_state, sizeof job_state, "%s", r->state);
            say_notice(0, _("%s: %s; it goes on if you leave."), job_label, jobs_state_label(r->state));
            return 1;
        }
        if (startup && (jobs_state_flags(r->state) & JOBS_STATE_KEYS) && parse_keys()) {
            wanted_keys_refresh();
            job_result = 1;
            show_log = 1;
            say_notice(1, _("%s: stopped for source signing keys to trust (below); none is trusted by itself."),
                       job_label);
            return 1;
        }
        if (startup && (jobs_state_flags(r->state) & JOBS_STATE_CHOICES) && parse_providers()) {
            job_result = 1;
            show_log = 1;
            /* TRANSLATORS: p and g are key names; keep them. */
            say_notice(1, _("%s: stopped to choose AUR dependency providers (below); p chooses, then g continues."),
                       job_label);
            return 1;
        }
        return changed;
    }
    if (ev.kind == JOBS_WATCH_ACTIVE) {
        changed |= strcmp(job_state, r->state) != 0;
        snprintf(job_state, sizeof job_state, "%s", r->state);
        return changed;
    }
    if (ev.kind != JOBS_WATCH_END) return changed;
    unsigned fl = jobs_state_flags(r->state);
    int ok = (fl & JOBS_STATE_DONE) != 0;
    job_result = ok ? 0 : (fl & JOBS_STATE_CANCELLED) ? 2 : 1;
    job = 0;
    ui_log_reset(&job_output);
    if (!ok && parse_providers()) {
        nwanted = 0;
        /* TRANSLATORS: p and g are key names; keep them. */
        say_notice(1, _("%s: stopped to choose AUR dependency providers (below); p chooses, then g continues."),
                   job_label);
    } else if (!ok && parse_keys()) {
        npending_prov = 0;
        wanted_keys_refresh();
        say_notice(1, _("%s: stopped for source signing keys to trust (below); none is trusted by itself."), job_label);
    } else if (job_result == 2) {
        /* TRANSLATORS: home is the program's name; keep it. */
        say_notice(1, _("%s: stopped from home; its output is below."), job_label);
    } else if (ok) {
        if (strcmp(r->kind, "locachy-source") == 0) {
            /* TRANSLATORS: c is the c key; keep it. */
            say_notice(0, _("%s: done; c checks updates."), job_label);
        } else {
            say_notice(0, _("%s: done."), job_label);
        }
    } else if (strcmp(r->kind, "pkg-plan") == 0) {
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
        if (strcmp(conts[i].name, job_label + blen) == 0 && !conts[i].conf.command[0]) {
            /* TRANSLATORS: Enter is the Enter key; keep it. */
            say_notice(0, _("%s built; its command is not set: Enter, then Command, lists what its packages run."),
                       conts[i].name);
        }
    }
    return 1;
}

/* Refresh the bounded job tail, retaining the last form of CR progress lines. */
static int refresh_log(void)
{
    int fd = job_log[0] ? open(job_log, O_RDONLY | O_CLOEXEC | O_NONBLOCK) : -1;
    if (fd >= 0) {
        int changed = ui_log_tail_fd(&job_output, fd), error = errno;
        close(fd);
        if (changed >= 0) return changed;
        if (error == EAGAIN) return 0; /* The writer advanced during this snapshot. */
    }
    int changed = job_output.count || job_output.used;
    ui_log_reset(&job_output);
    return changed;
}

/* Scrolling bounds of the output pane as last drawn, after any key notices. */
static int log_max_scroll, log_visible_rows;

static void scroll_log(int delta) { log_from = base_clamp(log_from + delta, 0, log_max_scroll); }

static int list_len(void) { return page == UPDATES ? ntargets : page == CONTAINERS ? nconts : nleaves; }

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

/* The pane's title: a bar across, apart from the lists above; with copy when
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

/* The command that trusts the keys, from row r (or dry-run if bottom < 0: returns row count). */
static int draw_command(int r, int bottom, const char *command)
{
    char line[COMMAND_MAX + 8];
    int width = screen_cols() - 8, col = 4, count = 0;
    while (*command && (bottom < 0 || r < bottom)) {
        size_t len = strlen(command), cut = len;
        if ((int)len > width && width > 2) {
            for (cut = (size_t)width - 2; cut > 0 && command[cut] != ' '; cut--) {}
            cut = cut ? cut : strcspn(command, " ");
        }
        if (bottom >= 0) {
            snprintf(line, sizeof line, "%.*s%s", (int)cut, command, command[cut] ? " \\" : "");
            pane_put(&r, bottom, col, line, ACCENT_TEXT);
        }
        command += cut + (command[cut] == ' ');
        col = 6;
        count++;
    }
    return bottom < 0 ? count : r;
}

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

/* How many lines a container's details have: its configuration and build,
 * what its build installed in all, then those packages (under a header),
 * one a line. */
static int detail_lines(const struct container *c)
{
    return CONT_ITEMS + 1 + (c->pkg_listed ? 1 + c->pkg_listed : 0);
}

/* A details row has one source for display and whole-pane copy. Update
 * records are sparse, so use a cursor rather than indexing through matches. */
static const char *detail_next(int *i, char *line, size_t size, uint32_t *color, int copy)
{
    if (page == UPDATES && sel[page] < ntargets) {
        const char *target_name = targets[sel[page]].name;
        while (*i < nrows) {
            const struct row *w = &rows[(*i)++];
            if (!strcmp(w->target, target_name) && strcmp(w->kind, "state")) {
                *color = FG;
                if (!strcmp(w->kind, "note")) { snprintf(line, size, "%s", w->what); *color = WARN; }
                else if (!strcmp(w->kind, "missing")) snprintf(line, size, _("install %-36.100s declared, not installed"), w->what);
                else if (!strcmp(w->kind, "local")) snprintf(line, size, _("local %-30.100s %.200s (installed %.80s)"), w->what, w->new_, w->old);
                else if (!strcmp(w->kind, "rebuild") && (w->old[0] || w->new_[0])) snprintf(line, size, _("rebuild: %s (%s -> %s)"), w->what, w->old, w->new_);
                else if (!strcmp(w->kind, "rebuild")) snprintf(line, size, _("rebuild: %s"), w->what);
                else if (!strcmp(w->kind, "catalog")) snprintf(line, size, "%.120s: %.40s -> %.7s", w->what, w->old, w->new_);
                else if (!strcmp(w->kind, "merge")) snprintf(line, size, _("%s follows its new preset: %s"), w->what, w->old);
                else snprintf(line, size, "%-5s %-36s %s -> %s", w->kind, w->what, w->old, w->new_);
                return line;
            }
        }
    } else if (page == CONTAINERS && sel[page] < nconts) {
        const struct container *c = &conts[sel[page]];
        if (*i < detail_lines(c)) {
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

static void show_notice(int error, const char *text)
{
    snprintf(notice, sizeof notice, "%s", text);
    notice_error = error;
}

static void copy_notice(int status, const char *msg, void *arg)
{
    (void)arg;
    if (msg[0]) show_notice(status != CLIPBOARD_TRUNCATED && status != CLIPBOARD_TERMINAL_ONLY, msg);
}

/* The notice says what was copied, or why not, without becoming the notice to copy. */
static void copy_text(int primary, const char *text)
{
    char msg[512];
    int failed = textsel_copy(primary, text, msg, sizeof msg) == 1; /* 2: partly copied, said in msg */
    if (msg[0]) {
        show_notice(failed, msg);
    }
}

/* Each page's actions: label, then the key they stand for; the buttons at the bottom. */
/* TRANSLATORS: The part before the colon (c, Space, a, l, /, n, Enter, b, r, Delete, i, s) is the key; keep it and ": ". */
/* Ordinary page keys were normalized by pkg_dispatch_key before matching. */
#define PAGE_KEY(k, label) { .id = (k), .name = (label), .action = (k) == K_DEL ? ACT_DELETE : 0, \
                            .chords = (const struct ui_chord[]){{ (k), 0 }}, .nchords = 1 }
static const struct ui_command update_commands[] = {
    PAGE_KEY('c', N_("c: check")), PAGE_KEY(' ', N_("Space: mark")), PAGE_KEY('\n', N_("Enter: details")),
    PAGE_KEY('a', N_("a: apply the marked")), PAGE_KEY('u', NULL), PAGE_KEY('R', NULL),
};
static const struct ui_command container_commands[] = {
    PAGE_KEY('/', N_("/: search & install")), PAGE_KEY('n', N_("n: new")), PAGE_KEY('\n', N_("Enter: edit")),
    PAGE_KEY('b', N_("b: build")), PAGE_KEY('r', N_("r: roll back")), PAGE_KEY(K_DEL, N_("Delete: remove")),
};
static const struct ui_command host_commands[] = {
    PAGE_KEY('/', N_("/: search")), PAGE_KEY('i', N_("i: add a package")), PAGE_KEY(K_DEL, N_("Delete: remove the selected one")),
    PAGE_KEY('s', N_("s: bring the system to the manifest")),
};
#undef PAGE_KEY
static const struct ui_command_set page_commands[PAGES] = {
    [UPDATES] = { .commands = update_commands, .count = sizeof update_commands / sizeof *update_commands },
    [CONTAINERS] = { .commands = container_commands, .count = sizeof container_commands / sizeof *container_commands },
    [HOST] = { .commands = host_commands, .count = sizeof host_commands / sizeof *host_commands },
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

static void draw(void);
static int pkg_app_event(struct ui_app *app, enum ui_app_event ev, int index, int key, int mods,
                         const struct ui_pointer *ptr, void *arg);

static const char *pkg_tab_label(int i, char *buf, size_t size, void *arg)
{
    (void)arg;
    int count = 0;
    if (i == UPDATES) {
        for (int k = 0; k < ntargets; k++)
            count += targets[k].repo || targets[k].aur || targets[k].rebuild;
    } else if (i == CONTAINERS) {
        count = nconts;
    } else {
        count = nleaves;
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
        if (plan_failed) {
            snprintf(line, sizeof line, "%s", _("plan unavailable (locachy-pkg failed)"));
            screen_text(x + 2, 1, line, ERROR, theme_rgb(THEME_PANEL, 0x1A2436));
        } else {
            /* TRANSLATORS: c is the c key; keep it. */
            snprintf(line, sizeof line, _("checked %s"), checked[0] ? checked : _("never (c checks)"));
            screen_text(x + 2, 1, line, DIM, theme_rgb(THEME_PANEL, 0x1A2436));
        }
    }
    if (status_failed) {
        snprintf(line, sizeof line, "%s", _("Installed: unknown (locachy-pkg status failed)"));
    } else if (installed < 0) {
        snprintf(line, sizeof line, "%s", _("Installed: unknown (locachy-pkg status gave nothing)"));
    } else {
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
    }
}

static struct ui_app main_app;

static void pkg_draw_body(struct ui_rect area, int focused, void *arg)
{
    (void)focused;
    (void)arg;
    char line[600];
    int cols = area.cols, n = list_len(), rows_n = screen_rows();
    int upper = (rows_n - 6) / 2 - (page == UPDATES ? 2 : page == HOST ? 1 : 0);
    if (upper < 1) upper = 1;
    if (upper > area.rows - 2) upper = area.rows > 2 ? area.rows - 2 : area.rows;
    struct ui_list list = { .area = { 0, area.row, cols, upper }, .count = n,
                            .selected = sel[page], .top = sel[page] >= upper ? sel[page] - upper + 1 : 0 };
    int first, last;
    ui_list_visible(&list, &first, &last);
    main_app.list_top = list.top;
    if (n == 0) {
        /* TRANSLATORS: n is the n key; keep it. */
        screen_text(2, area.row, page == CONTAINERS ? _("No container yet: n makes one.") : _("(nothing)"), DIM, BG);
    }
    for (int i = first; i >= 0 && i < last; i++) {
        int dim, on = i == list.selected;
        row_text(i, line, sizeof line, &dim);
        screen_fill(0, area.row + i - first, cols, 1, on ? ACCENT : BG);
        screen_text(2, area.row + i - first, line, on ? ON_ACCENT : dim ? DIM : FG, on ? ACCENT : BG);
        ui_hit(0, area.row + i - first, cols, 1, UI_APP_HIT_LIST + (i - first));
    }
    int lower_top = area.row + upper;
    int lower_h = area.row + area.rows - lower_top;
    if (lower_h <= 0) return;
    /* Draw lower pane: trust instructions + scrollable log, or details. */
    int r = lower_top + 1, bottom = lower_top + lower_h;
    screen_fill(0, lower_top, cols, lower_h, PANE);
    log_visible_rows = 0;
    if (job || show_log) {
        int stopped = !job && (nwanted || npending_prov);
        if (!job && nwanted) {
            char origin[600], command[COMMAND_MAX];
            trust_command(command, sizeof command);
            pane_put(&r, bottom, 2, _(keys_says[KEYS_WAITING]), WARN);
            int tail = command[0] ? draw_command(0, -1, command) + 2 : 1;
            int keys_bottom = bottom - tail > r ? bottom - tail : bottom;
            for (int i = 0; i < nwanted; i++) {
                int at = key_lines(i, line, sizeof line, origin, sizeof origin);
                pane_put(&r, keys_bottom, 4, line, wanted[i].trusted ? DIM : FG);
                int col = 4 + at, width = cols - col - 1 > 8 ? cols - col - 1 : 8;
                for (const char *t = origin; *t && r < keys_bottom;) {
                    size_t cut = ui_cut(t, width, sizeof line - 1);
                    if (!cut) break;
                    snprintf(line, sizeof line, "%.*s", (int)cut, t);
                    pane_put(&r, keys_bottom, col, line, DIM);
                    t += cut;
                }
            }
            if (!command[0]) {
                pane_put(&r, bottom, 2, _(keys_says[KEYS_ALL_TRUSTED]), ACCENT_TEXT);
            } else {
                pane_put(&r, bottom, 2, _(keys_says[KEYS_CHECK]), FG);
                r = draw_command(r, bottom, command);
                pane_put(&r, bottom, 2, _(keys_says[KEYS_THEN]), DIM);
            }
        } else if (!job && npending_prov) {
            snprintf(line, sizeof line,
                     _("Multiple AUR packages can satisfy a dependency. Choose one for each below (saved to %s):"),
                     AUR_PROVIDERS_FILE);
            pane_put(&r, bottom, 2, line, WARN);
            int prov_bottom = bottom - 1 > r ? bottom - 1 : bottom;
            for (int i = 0; i < npending_prov; i++) {
                const struct prov_need *p = &pending_prov[i];
                if (p->chosen[0]) {
                    snprintf(line, sizeof line, _("%s -> %s (saved)"), p->spec, p->chosen);
                    pane_put(&r, prov_bottom, 4, line, DIM);
                } else {
                    char opts_str[320] = "";
                    size_t olen = 0;
                    for (int k = 0; k < p->nopts && olen < sizeof opts_str - 4; k++)
                        olen += (size_t)snprintf(opts_str + olen, sizeof opts_str - olen, "%s%s", k ? ", " : "", p->opts[k].name);
                    if (p->previous[0]) {
                        snprintf(line, sizeof line, _("%s: recorded %s is no longer valid (%d options): %s"),
                                 p->spec, p->previous, p->nopts, opts_str);
                    } else {
                        snprintf(line, sizeof line, _("%s (%d options): %s"), p->spec, p->nopts, opts_str);
                    }
                    pane_put(&r, prov_bottom, 4, line, FG);
                }
            }
            if (pending_providers_unresolved() == 0) {
                /* TRANSLATORS: g is the g key; keep it. */
                pane_put(&r, bottom, 2, _("All providers chosen: g continues."), ACCENT_TEXT);
            } else {
                /* TRANSLATORS: p is the p key; keep it and the sudo command. */
                pane_put(&r, bottom, 2,
                         _("p: choose and save provider(s)   (or: sudo locachy-build --set-provider CAPABILITY PACKAGE)"),
                         DIM);
            }
        }
        refresh_log();
        int total = (int)(job_output.count + !!job_output.used);
        log_visible_rows = bottom > r ? bottom - r : 0;
        if (log_visible_rows > 64) log_visible_rows = 64;
        log_max_scroll = total > log_visible_rows ? total - log_visible_rows : 0;
        scroll_log(0);
        int log_last = total - log_from, log_first = log_last > log_visible_rows ? log_last - log_visible_rows : 0;
        const char *how = job ? jobs_state_label(job_state[0] ? job_state : "running") :
                          stopped ? _("stopped") : job_result == 0 ? _("done") :
                          job_result == 1 ? _("failed") : job_result == 2 ? _("ended") : "";
        char where[64] = "";
        if (log_first < log_last) snprintf(where, sizeof where, _("lines %d-%d of %d"), log_first + 1, log_last, total);
        /* TRANSLATORS: PgUp/PgDn and l are key names; keep them. */
        snprintf(line, sizeof line, _("Output: %s%s%s%s   %s   PgUp/PgDn: scroll   l: %s"),
                 job || job_result >= 0 ? job_label : total ? _("the last job") : _("no job yet"),
                 how[0] ? " (" : "", how, how[0] ? ")" : "", where, page == HOST ? _("the manifest") : _("details"));
        pane_title(lower_top, line, total > 0);
        for (int i = log_first; i < log_last; i++) {
            char text[256];
            snprintf(text, sizeof text, "%s", ui_log_line(&job_output, (size_t)i, NULL));
            uint32_t col = (!strncmp(text, "===>", 4) || !strncmp(text, "==>", 3) || !strncmp(text, "::", 2)) ? ACCENT_TEXT :
                           (strcasestr(text, "error") || strcasestr(text, "failed") || strcasestr(text, "fatal")) ? ERROR :
                           strcasestr(text, "warning") ? WARN : FG;
            pane_put(&r, bottom, 2, text, col);
        }
    } else {
        int cursor = 0, can_copy = 1;
        char text[512];
        if (page == HOST) {
            /* TRANSLATORS: l is the l key; keep it. */
            snprintf(line, sizeof line, P_("%s: %d declared, %s installed with what they need   l: output",
                                           "%s: %d declared, %s installed with what they need   l: output", nleaves),
                     MANIFEST, nleaves, closure[0] ? closure : "?");
        } else if (page == UPDATES && sel[page] < ntargets) {
            snprintf(line, sizeof line, _("Details: %s   l: output"), targets[sel[page]].name);
            uint32_t color;
            can_copy = detail_next(&cursor, text, sizeof text, &color, 0) != NULL;
            cursor = 0;
        } else if (page == CONTAINERS && sel[page] < nconts) {
            struct container *c = &conts[sel[page]];
            if (strcmp(details_name, c->name) != 0) {
                snprintf(details_name, sizeof details_name, "%s", c->name);
                details_from = 0;
            }
            details_total = detail_lines(c);
            details_rows = lower_h - 1;
            int most = details_total > details_rows ? details_total - details_rows : 0;
            cursor = details_from = base_clamp(details_from, 0, most);
            /* TRANSLATORS: l is the l key; keep it. */
            snprintf(line, sizeof line, _("Details: %s   l: output"), c->name);
            if (most > 0) {
                char where[64];
                size_t len = strlen(line);
                snprintf(where, sizeof where, _("lines %d-%d of %d"), details_from + 1, details_from + details_rows,
                         details_total);
                /* TRANSLATORS: PgUp/PgDn are key names; keep them. */
                snprintf(line + len, sizeof line - len, "   %s   %s", where, _("PgUp/PgDn: scroll"));
            }
        } else {
            snprintf(line, sizeof line, "%s", page == CONTAINERS ? _("Details") : _("Details: nothing selected"));
            can_copy = 0;
        }
        pane_title(lower_top, line, can_copy);
        uint32_t color;
        const char *value;
        while (r < bottom && (value = detail_next(&cursor, text, sizeof text, &color, 0)))
            pane_put(&r, bottom, 2, value, color);
    }
    ui_hit(0, lower_top, cols, lower_h, UI_APP_HIT_PANE);
}

static int pkg_tick(struct ui_app *, void *);
static int pkg_wake(struct ui_app *, enum ui_wake_reason, const struct pollfd *, size_t, void *);
static int pkg_input(struct ui_app *, const struct ui_input *, void *);

static struct ui_app main_app = {
    .tab_count = PAGES,
    .retain_frame = 1,
    .tab_label = pkg_tab_label,
    .draw_header = pkg_draw_header,
    .draw_body = pkg_draw_body,
    .focus = UI_FOCUS_LIST,
    .timeout_ms = 500,
    .on_event = pkg_app_event,
    .on_help = help_screen,
    .on_tick = pkg_tick,
    .on_wake = pkg_wake,
    .on_input = pkg_input,
};

static void sync_main_app(void)
{
    main_app.bar_title = _("packages");
    main_app.tab_sel = page;
    main_app.header_rows = page == UPDATES ? 3 : page == HOST ? 2 : 1;
    main_app.list_count = list_len();
    main_app.list_sel = sel[page];
    main_app.notice = " "; /* reserves rows_n-2 for action buttons; notice drawn on rows_n-1 */
    main_app.timeout_ms = job ? 500 : 2000;
}

static void draw(void)
{
    textsel_frame();
    sync_main_app();
    ui_app_draw(&main_app);
    int cols = screen_cols(), rows_n = screen_rows();
    if (rows_n >= 2) {
        screen_fill(0, rows_n - 2, cols, 2, BG);
        int x = 1;
        if (!job && npending_prov) x = ui_button(x, rows_n - 2, _("p: choose provider"), HIT_KEY + 'p');
        if (!job && (nwanted || npending_prov)) x = ui_button(x, rows_n - 2, _("g: continue"), HIT_KEY + 'g');
        const struct ui_command_set *set = &page_commands[page];
        for (size_t i = 0; i < set->count; i++)
            if (set->commands[i].name)
                x = ui_button(x, rows_n - 2, _(set->commands[i].name), HIT_KEY + set->commands[i].id);
        x = ui_button(x, rows_n - 2, _("l: output/details"), HIT_KEY + 'l');
        /* TRANSLATORS: Ctrl+C, Tab, Ctrl+Q and F1 are key names; keep them. */
        x = ui_button(x, rows_n - 2, _("Ctrl+C: copy"), HIT_KEY + K_ACT_COPY);
        x = ui_button(x, rows_n - 2, _("Tab: page"), HIT_KEY + '\t');
        x = ui_button(x, rows_n - 2, _("Ctrl+Q: quit"), HIT_KEY + MODS(KEYS_CTRL) + ('q' & 0x1F));
        ui_button(x, rows_n - 2, _("F1: help"), HIT_KEY + K_F1);
        textsel_put(1, rows_n - 1, notice, notice_error ? ERROR : ACCENT_TEXT, BG);
        textsel_draw(ON_ACCENT, ACCENT);
        screen_flush();
    }
}

/* Modal helpers using base/ui-form.c primitives. */
static struct form *active_form; /* the container form open, if any */
static void modal_underlay(void *arg);

/* A line typed at the bottom, starting as text, over the container form when
 * one is open, else over the main screen: 1 with Enter, 0 with Esc (or
 * Ctrl+Q, the window's close: quit_asked). */
static int prompt(const char *label, char *text, size_t size)
{
    return ui_prompt_line(&(struct ui_prompt){
        .title = label,
        .line_flags = UI_LINE_NO_QUOTE,
        .on_help = help_screen,
        .modal = { .underlay = modal_underlay },
        .quit_flag = &quit_asked,
    }, text, size) == 1;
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

struct choose_ctx { char (*items)[320]; };

static const char *choose_label(int i, char *buf, size_t size, void *arg)
{
    (void)buf;
    (void)size;
    return ((struct choose_ctx *)arg)->items[i];
}

/* One of n items, on a screen of their own: its index, -1 with Esc or q (or
 * Ctrl+Q, the window's close: quit_asked). */
static int choose(const char *title, char items[][320], int n)
{
    struct choose_ctx ctx = { items };
    int idx = -1;
    int r = ui_pick_run(&(struct ui_pick){
        .bar_title = _("packages"), .title = title,
        .footer = _("Up/Down or the wheel   Enter or a double click: choose   Esc: back"),
        .count = n, .show_back = 1, .label = choose_label, .on_help = help_screen, .arg = &ctx,
    }, &idx);
    if (r == UI_FORM_QUIT) { quit_asked = 1; return -1; }
    return r == 1 ? idx : -1;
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
enum field { F_PRESET = 1, F_NAME, F_PACKAGE, F_EXTRAS, F_COMMAND, F_ARGUMENTS, F_NETWORK, F_TOR, F_TOR_PORT,
             F_CAMERA, F_DIRS, F_ACCESS, F_ALWAYS, F_SAVE, F_BUILD, F_CANCEL };
#define FID(fld, idx) (((int)(fld) << 8) | ((idx) & 0xFF))
#define FID_FIELD(id) ((enum field)((id) >> 8))
#define FID_INDEX(id) ((id) & 0xFF)

static int pkg_form_fmt(const struct ui_field *, char *, size_t, void *);
static const struct ui_field_ops form_ops = { .format = pkg_form_fmt };
#define DRAFT(fld, kind_, label_, member) [fld] = { .id = FID(fld, 0), .kind = kind_, .label = label_, \
    .offset = offsetof(struct form, member), .size = sizeof ((struct form *)0)->member, .ops = &form_ops }
#define CUSTOM(fld, label_) [fld] = { .id = FID(fld, 0), .kind = UI_FIELD_ACTION, .label = label_, .ops = &form_ops }
static const struct ui_field_spec form_specs[] = {
    CUSTOM(F_PRESET, N_("Preset")), DRAFT(F_NAME, UI_FIELD_TEXT, N_("Name"), name),
    DRAFT(F_PACKAGE, UI_FIELD_TEXT, N_("Package"), package), DRAFT(F_EXTRAS, UI_FIELD_TEXT, N_("Extras"), extras),
    CUSTOM(F_COMMAND, N_("Command")), DRAFT(F_ARGUMENTS, UI_FIELD_TEXT, N_("Arguments"), arguments),
    DRAFT(F_NETWORK, UI_FIELD_TOGGLE, N_("Network"), network), CUSTOM(F_TOR, N_("Tor")), CUSTOM(F_TOR_PORT, N_("Tor port")),
    DRAFT(F_CAMERA, UI_FIELD_TOGGLE, N_("Camera"), camera), CUSTOM(F_DIRS, N_("Directories")),
    DRAFT(F_ACCESS, UI_FIELD_TOGGLE, N_("Access"), host),
    [F_ALWAYS] = { .id = FID(F_ALWAYS, 0), .kind = UI_FIELD_STATIC, .label = N_("Always"),
                   .flags = UI_FIELD_READONLY, .ops = &form_ops },
    [F_SAVE] = { .id = FID(F_SAVE, 0), .kind = UI_FIELD_SUBMIT, .label = N_("Save") },
    [F_BUILD] = { .id = FID(F_BUILD, 0), .kind = UI_FIELD_SUBMIT, .label = N_("Save and build") },
    [F_CANCEL] = { .id = FID(F_CANCEL, 0), .kind = UI_FIELD_SUBMIT, .label = N_("Cancel") },
};
#undef DRAFT
#undef CUSTOM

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
    struct base_container_conf cfg = {
        .network = f->network, .camera = f->camera, .host = f->host, .tor = f->tor, .own_tor = f->own_tor,
    };
    base_copy_z(cfg.package, sizeof cfg.package, f->package);
    base_copy_z(cfg.extras, sizeof cfg.extras, f->extras);
    base_copy_z(cfg.command, sizeof cfg.command, f->command);
    base_copy_z(cfg.arguments, sizeof cfg.arguments, f->arguments);
    base_copy_z(cfg.tor_port, sizeof cfg.tor_port, f->tor_port);
    if (base_container_conf_read(path, &cfg) < 0) return -1;
    base_copy_z(f->package, sizeof f->package, cfg.package);
    base_copy_z(f->extras, sizeof f->extras, cfg.extras);
    base_copy_z(f->command, sizeof f->command, cfg.command);
    base_copy_z(f->arguments, sizeof f->arguments, cfg.arguments);
    base_copy_z(f->tor_port, sizeof f->tor_port, cfg.tor_port);
    f->network = cfg.network; f->camera = cfg.camera; f->host = cfg.host;
    f->tor = cfg.tor; f->own_tor = cfg.own_tor;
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

/* What is known of package name (locachy-pkg info) into out: its theme_role. */
static int package_text(const struct form *f, const char *name, char *out, size_t size)
{
    const struct pkg_info *p = NULL;
    for (int i = 0; i < f->ninfo && !p; i++)
        if (!strcmp(f->info[i].name, name)) p = &f->info[i];
    if (!p) { base_copy_z(out, size, _("not looked up")); return THEME_DIM; }
    char host[120] = "";
    if (p->host[0]) snprintf(host, sizeof host, _(", the host has %.80s"), p->host);
    const char *src = !strcmp(p->kind, "repo") ? p->repo : !strcmp(p->kind, "aur") ? "AUR" :
                      !strcmp(p->kind, "local") ? "LOCachy" : NULL;
    if (src) { snprintf(out, size, "%s %s%s  %s", src, p->version, host, p->description); return THEME_FG; }
    int unknown = !strcmp(p->kind, "unknown");
    base_copy_z(out, size, unknown ? _("not in the repositories; the AUR did not answer (no network?)")
                                   : _("neither the repositories nor the AUR have it"));
    return unknown ? THEME_DIM : THEME_ERROR;
}

static void modal_underlay(void *arg)
{
    (void)arg;
    if (!active_form) { draw(); return; }
    screen_fill(0, 0, screen_cols(), screen_rows(), BG);
    screen_bar(_("packages"), NULL);
    screen_text(2, 2, active_form->header, FG, theme_rgb(THEME_SELECTION, 0x203448));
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
    for (char *cur = out; cur && *cur && f->ninfo < MAX_PKGS;) {
        int k = base_tsv_next(&cur, w, 6);
        if (k < 2) continue;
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

static void edit_command(struct form *f)
{
    char text[256];
    snprintf(text, sizeof text, "%s", f->command);
    if (!prompt(_("Command"), text, sizeof text) || strcmp(text, f->command) == 0) return;
    if (strchr(text, ' ')) {
        say_notice(1, "%s", _("The command is one program; its arguments go on the next line."));
        return;
    }
    snprintf(f->command, sizeof f->command, "%s", text);
    f->changed = 1;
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
    enum field fld = FID_FIELD(field->id);
    int fi = FID_INDEX(field->id), role = THEME_DIM;
    char value[600] = "", info[600] = "", lpad[64], vcut[256], vpad[256], home_[256], dirs_[256], word[128];
    switch (fld) {
    case F_PRESET:
        snprintf(value, sizeof value, "%s", f->preset[0] ? preset_name(f->preset) : _("(none)"));
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(info, sizeof info, "%s", _("Enter: choose one; it fills the lines below"));
        break;
    case F_NAME:
        snprintf(value, sizeof value, "%s", f->name[0] ? f->name : _("(none)"));
        snprintf(info, sizeof info, "%s", f->is_new ? _("letters, digits, . _ - (from a letter or digit)") : _("fixed once made"));
        break;
    case F_PACKAGE:
        snprintf(value, sizeof value, "%s", f->package[0] ? f->package : _("(none)"));
        if (!f->package[0]) snprintf(info, sizeof info, "%s", _("its program's: from the repositories or the AUR"));
        else role = package_text(f, f->package, info, sizeof info);
        break;
    case F_EXTRAS:
        if (!nth_word(f->extras, fi, word, sizeof word)) {
            snprintf(value, sizeof value, "%s", _("(none)"));
            snprintf(info, sizeof info, "%s", _("more packages, separated by spaces"));
        } else {
            snprintf(value, sizeof value, "%s", word);
            role = package_text(f, word, info, sizeof info);
        }
        break;
    case F_COMMAND: {
        char path[600];
        struct stat st;
        snprintf(value, sizeof value, "%s", f->command[0] ? f->command : _("(none)"));
        if (!f->command[0]) {
            /* TRANSLATORS: Enter is the Enter key; keep it. */
            snprintf(info, sizeof info, "%s", f->built ? _("not set: Enter lists what its packages run")
                                                       : _("not set: once it is built, Enter lists what its packages run"));
            role = f->built ? THEME_ERROR : THEME_DIM;
        } else if (!f->host && f->built &&
                   (snprintf(path, sizeof path, "%s/%s/upper%s", STATE, f->name, f->command), lstat(path, &st) == 0)) {
            /* TRANSLATORS: Enter is the Enter key; keep it. */
            snprintf(info, sizeof info, "%s", _("in its build   Enter: what its packages run"));
            role = THEME_FG;
        } else if (lstat(f->command, &st) == 0) {
            /* TRANSLATORS: Enter is the Enter key; keep it. */
            snprintf(info, sizeof info, "%s", f->built ? _("the host's   Enter: what its packages run") : _("the host's"));
            role = THEME_FG;
        } else {
            snprintf(info, sizeof info, "%s", f->host ? _("not installed on the host") :
                     f->built ? _("neither in its build nor on the host") : _("not on the host: from its build?"));
            role = f->built ? THEME_ERROR : THEME_DIM;
        }
        break;
    }
    case F_ARGUMENTS:
        snprintf(value, sizeof value, "%s", f->arguments[0] ? f->arguments : _("(none)"));
        snprintf(info, sizeof info, "%s", _("separated by spaces; a file or URL it opens goes after them"));
        break;
    case F_NETWORK:
        snprintf(value, sizeof value, "%s", f->network ? _("yes (locachy-net)") : _("no"));
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(info, sizeof info, "%s", _("Enter: switch"));
        break;
    case F_TOR:
        snprintf(value, sizeof value, "%s", !f->tor ? _("no") : !f->own_tor ? _("full-system Tor only") :
                 _("full-system Tor, or its own Tor"));
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(info, sizeof info, "%s", !f->tor ? _("Enter: switch; with Tor, it reaches the network only through Tor") :
                 !f->own_tor ? _("Enter: switch; it does not start while full-system Tor is off") :
                 _("Enter: switch; full-system Tor off: its own Tor, without the host Tor firewall"));
        role = f->tor && f->own_tor ? THEME_WARNING : THEME_DIM;
        break;
    case F_TOR_PORT: {
        int port = own_tor_port(f->tor_port);
        if (port) snprintf(value, sizeof value, "%d", port);
        else snprintf(value, sizeof value, _("%s (not a port)"), f->tor_port);
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(info, sizeof info, "%s", _("Enter: edit; its own Tor's SOCKS port: 1-65535, not 9050"));
        role = port ? THEME_DIM : THEME_ERROR;
        break;
    }
    case F_CAMERA:
        snprintf(value, sizeof value, "%s", f->camera ? _("yes") : _("no"));
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(info, sizeof info, "%s", _("Enter: switch; the cameras (video calls), as they come and go; sound it has always"));
        break;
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
        snprintf(value, sizeof value, "%s", f->host ? _("real system and full home") : _("isolated filesystem"));
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        snprintf(info, sizeof info, "%s", f->host ? _("Enter: switch; packages on the host, commands as you") :
                 _("Enter: switch; private app data and shared folders"));
        role = f->host ? THEME_WARNING : THEME_DIM;
        break;
    case F_ALWAYS:
        snprintf(value, sizeof value, "%s", _("display, sound, GPU, fonts, its own bus"));
        if (f->host) snprintf(info, sizeof info, "%s", _("devices by your permissions; home starts, freezes and stops it"));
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
    int n = 0, extras = 0;
    if (max > UI_FORM_MAX_FIELDS) max = UI_FORM_MAX_FIELDS;
    snprintf(f->header, sizeof f->header,
             f->is_new ? _("A new container: %s   %s/%s.conf") : _("Container %s   %s/%s.conf"),
             f->name[0] ? f->name : _("(no name yet)"), CONF_DIR, f->name[0] ? f->name : "NAME");
    while (nth_word(f->extras, extras, word, sizeof word)) extras++;
    for (enum field fld = F_PRESET; fld <= F_CANCEL && n < max; fld++) {
        if ((fld == F_PRESET && !f->is_new) || (fld == F_TOR && !f->network) ||
            (fld == F_TOR_PORT && !(f->network && f->tor && f->own_tor)) ||
            ((fld == F_CAMERA || fld == F_DIRS) && f->host)) continue;
        int count = fld == F_EXTRAS && extras ? extras : fld == F_DIRS ? f->ndirs + 1 : 1;
        for (int i = 0; i < count && n < max; i++) {
            specs[n] = form_specs[fld];
            specs[n].id = FID(fld, i);
            if (specs[n].kind == UI_FIELD_TEXT || specs[n].kind == UI_FIELD_TOGGLE)
                specs[n].kind = UI_FIELD_ACTION;
            if (fld == F_BUILD && f->host) specs[n].label = N_("Save and install");
            if (specs[n].kind == UI_FIELD_SUBMIT) specs[n].label = _(specs[n].label);
            n++;
        }
    }
    return (int)ui_form_emit_fields(out, (size_t)max, specs, (size_t)n, f, 0, f);
}

static int pkg_form_action(int id, int key, int mods, int dir, void *arg)
{
    (void)mods;
    (void)dir;
    struct form *f = arg;
    enum field fld = FID_FIELD(id);
    int fi = FID_INDEX(id);
    const struct ui_field_spec *spec = fld > 0 && fld <= F_CANCEL ? &form_specs[fld] : NULL;
    char text[VALUE_MAX + 1];
    if (key == K_DEL && fld == F_DIRS && fi < f->ndirs) {
        memmove(f->dirs[fi], f->dirs[fi + 1], sizeof f->dirs[0] * (size_t)(f->ndirs - fi - 1));
        f->ndirs--;
        f->changed = 1;
        return 1;
    }
    if (!spec || (key != '\n' && key != ' ' && key != K_POINTER)) return 0;
    if (fld == F_PRESET) {
        static char items[64][320];
        static struct preset presets[63];
        char old[64], typed[64];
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
            snprintf(old, sizeof old, "%s", f->preset[0] ? preset_name(f->preset) : "");
            snprintf(typed, sizeof typed, "%s", f->name[0] && strcmp(f->name, old) != 0 ? f->name : "");
            f->preset[0] = f->package[0] = f->extras[0] = f->command[0] = f->arguments[0] = f->tor_port[0] = '\0';
            f->network = f->camera = f->host = f->tor = f->own_tor = f->ndirs = f->ninfo = 0;
            if (at < n) {
                snprintf(f->preset, sizeof f->preset, "%s", presets[at].path);
                form_load_conf(f->preset, f);
            }
            snprintf(f->name, sizeof f->name, "%.63s", typed[0] ? typed : at < n ? presets[at].name : "");
            f->changed = 1;
            form_lookup(f);
        }
    } else if (fld == F_NAME && !f->is_new) {
        say_notice(0, "%s", _("The name of a container is fixed once it is made."));
    } else if (spec->kind == UI_FIELD_TEXT) {
        char *to = (char *)f + spec->offset;
        size_t size = spec->size;
        base_copy_z(text, sizeof text, to);
        int packages = fld == F_PACKAGE || fld == F_EXTRAS;
        if (prompt(_(spec->label), text, size) && (fld == F_NAME || strcmp(text, to))) {
            if (fld == F_NAME && text[0] && !base_valid_app_name(text, 0))
                say_notice(1, "%s", _("A name is letters, digits, . _ - (from a letter or digit)."));
            else if (packages && !valid_packages(text, fld == F_PACKAGE ? 1 : MAX_PKGS - 1)) {
                if (fld == F_PACKAGE) say_notice(1, "%s", _("One package: letters, digits and @ . _ + -."));
                else say_notice(1, P_("Packages separated by spaces, %d at most: letters, digits and @ . _ + -.",
                                      "Packages separated by spaces, %d at most: letters, digits and @ . _ + -.",
                                      MAX_PKGS - 1), MAX_PKGS - 1);
            } else {
                base_copy_z(to, size, text);
                f->changed = 1;
                if (packages) form_lookup(f);
            }
        }
    } else if (spec->kind == UI_FIELD_TOGGLE) {
        int *to = (int *)((char *)f + spec->offset);
        *to = !*to;
        f->changed = 1;
    } else if (fld == F_COMMAND) {
        if (!f->built) {
            /* TRANSLATORS: Enter is the Enter key; keep it. */
            say_notice(0, "%s", _("Once it is built, Enter here lists what its packages run."));
            edit_command(f);
        } else {
            static char items[64][320], programs[64][256], arguments[64][256];
            char title[200], *w[3], *out = NULL;
            int n = 0;
            if (run_capture_env((char *[]){ (char *)PKG, "commands", f->name, NULL }, NULL, NULL, &out) != 0) {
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
            if (at == n - 1) edit_command(f);
            else if (at >= 0) {
                snprintf(f->command, sizeof f->command, "%s", programs[at]);
                snprintf(f->arguments, sizeof f->arguments, "%s", arguments[at]);
                f->changed = 1;
            }
        }
    } else if (fld == F_TOR) {
        if (!f->tor) { f->tor = 1; f->own_tor = 0; }
        else if (!f->own_tor) f->own_tor = 1;
        else f->tor = f->own_tor = 0;
        f->changed = 1;
    } else if (fld == F_TOR_PORT) {
        int port = own_tor_port(f->tor_port);
        if (port) snprintf(text, sizeof text, "%d", port);
        else snprintf(text, sizeof text, "%s", f->tor_port);
        if (prompt(_("Tor port"), text, sizeof f->tor_port)) {
            if (!own_tor_port(text))
                say_notice(1, _("%s is not a port for its own Tor: 1-65535, never full-system Tor's 9050."), text);
            else if (own_tor_port(text) != port) {
                snprintf(f->tor_port, sizeof f->tor_port, "%.7s", text);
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
        char path[320], dirs_[VALUE_MAX + 1] = "", title[200], port_[sizeof f->tor_port];
        size_t len = 0;
        struct stat st;
        int own_tor = f->tor && f->own_tor, port = own_tor_port(f->tor_port), save_ok = 0;
        if (!base_valid_app_name(f->name, 0)) {
            say_notice(1, "%s", _("A name is letters, digits, . _ - (from a letter or digit)."));
        } else if ((snprintf(path, sizeof path, "%s/%s.conf", CONF_DIR, f->name), f->is_new && stat(path, &st) == 0)) {
            say_notice(1, _("There is a container %s already."), f->name);
        } else if (!f->package[0]) {
            say_notice(1, "%s", _("Its package is not set."));
        } else if (f->snapshot_state < 0) {
            say_notice(1, _("Cannot read %s as the form found it: nothing saved."), path);
        } else if (own_tor && !port) {
            say_notice(1, _("Its own Tor's port %s is not a port: 1-65535, never full-system Tor's 9050."), f->tor_port);
        } else {
            int dirs_ok = 1;
            for (int i = 0; i < f->ndirs; i++) {
                if (len + strlen(f->dirs[i]) + 1 > VALUE_MAX) {
                    say_notice(1, P_("Its directories are more than a configuration line holds (%d character).",
                                     "Its directories are more than a configuration line holds (%d characters).", VALUE_MAX),
                               VALUE_MAX);
                    dirs_ok = 0;
                    break;
                }
                len += (size_t)snprintf(dirs_ + len, sizeof dirs_ - len, "%s%s", i ? ":" : "", f->dirs[i]);
            }
            if (port) snprintf(port_, sizeof port_, "%d", port);
            else base_copy_z(port_, sizeof port_, f->tor_port);
            if (dirs_ok) {
                snprintf(title, sizeof title, _("Allow %s to access your real system?"), f->name);
                if (f->host && !f->snapshot_host && !grant(title, host_details)) {
                    say_notice(0, _("%s: access not granted; nothing saved or installed."), f->name);
                    dirs_ok = 0;
                }
            }
            if (dirs_ok) {
                snprintf(title, sizeof title, _("Allow %s to run its own Tor?"), f->name);
                if (own_tor && !f->snapshot_own_tor && !grant(title, own_tor_details)) {
                    say_notice(0, _("%s: its own Tor not granted; nothing saved or installed."), f->name);
                    dirs_ok = 0;
                }
            }
            if (dirs_ok) {
                const struct conf_change values[] = {
                    { "package", f->package }, { "extras", f->extras }, { "command", f->command },
                    { "arguments", f->arguments }, { "network", f->network ? "1" : "0" }, { "camera", f->camera ? "1" : "0" },
                    { "directories", dirs_ }, { "host", f->host ? "1" : "0" }, { "tor", f->tor ? "1" : "0" },
                    { "own_tor", own_tor ? "1" : "0" }, { "own_tor_port", port_ }, { "packages", NULL },
                };
                size_t nvalues = sizeof values / sizeof values[0];
                char lock_dir[320], lock_path[320];
                snprintf(lock_dir, sizeof lock_dir, "%s/%s", APP_RUNTIME, f->name);
                int lock = -1;
                if ((mkdir(APP_RUNTIME, 0700) == 0 || errno == EEXIST) &&
                    (mkdir(lock_dir, 0700) == 0 || errno == EEXIST)) {
                    snprintf(lock_path, sizeof lock_path, "%s/control.lock", lock_dir);
                    lock = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
                    if (lock >= 0 && flock(lock, LOCK_EX | LOCK_NB) != 0) {
                        int saved = errno;
                        close(lock);
                        errno = saved;
                        lock = -1;
                    }
                }
                int r = -1, why;
                if (lock < 0) {
                    why = errno;
                } else if (f->is_new) {
                    char base[CONF_SNAPSHOT_MAX], *out_text = NULL;
                    size_t blen = 0, tlen = 0;
                    int applied = -1;
                    if (!f->preset[0] || read_conf_bytes(f->preset, base, sizeof base, &blen) == 0)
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
                    if (why == EWOULDBLOCK)
                        say_notice(1, _("%s is being started or built: nothing saved; save it again in a moment."), f->name);
                    else if (why == ESTALE && f->is_new)
                        say_notice(1, _("There is a container %s already."), f->name);
                    else if (why == ESTALE)
                        say_notice(1, _("%s changed since this form was opened: nothing saved (leave it and open it again)."), f->name);
                    else
                        say_notice(1, _("Cannot write %s."), path);
                } else {
                    say_notice(0, _("%s saved (%s): it is so from its next start, its packages from its next build."), f->name, path);
                    f->is_new = f->changed = 0;
                    save_ok = 1;
                }
            }
        }
        if (!save_ok) return quit_asked ? UI_FORM_QUIT : 1;
        if (fld == F_BUILD) {
            char state[16], label[160];
            char *argv[] = { APP, "build", f->name, NULL };
            read_state(f->name, state, sizeof state);
            if (strcmp(state, "closed") != 0) {
                /* TRANSLATORS: b is the b key; keep it. */
                say_notice(1, _("%s saved; it is %s: stop it (home), then b builds it."),
                           f->name, base_app_state_label(state));
            } else {
                snprintf(label, sizeof label, f->host ? _("install %s on the host") : _("build %s"), f->name);
                start_job(label, argv);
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
    int key = key_poll_timeout(-1, job ? 500 : 2000);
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
        f.snapshot_host = f.host;
        f.snapshot_own_tor = f.tor && f.own_tor;
        f.snapshot_state = read_conf_bytes(path, f.snapshot, sizeof f.snapshot, &f.snapshot_len) == 0 ? 1
                         : errno == ENOENT ? 0 : -1;
        snprintf(path, sizeof path, "%s/%s/built", STATE, name);
        f.built = stat(path, &st) == 0;
        form_lookup(&f);
    }
    active_form = &f;
    int r = ui_form_run(&(struct ui_form){
        .bar_title = _("packages"),
        .info = { f.header },
        .footer = _("Up/Down: line   Enter: edit, choose or switch   Delete: remove a directory   Esc: back, not saved"),
        .initial_sel = init_sel,
        .notice = notice, .notice_size = sizeof notice,
        .rebuild = pkg_form_rebuild,
        .on_action = pkg_form_action,
        .on_help = help_screen,
        .modal = { .wait = pkg_form_wait },
        .tab_nav = 1,
        .arg = &f,
    });
    active_form = NULL;
    if (r == UI_FORM_QUIT) quit_asked = 1;
    else if (r == 0 && f.changed)
        say_notice(0, _("%s: not saved."), f.name[0] ? f.name : _("The new container"));
    load_containers();
    for (int i = 0; i < nconts; i++) {
        if (strcmp(conts[i].name, f.name) == 0) sel[CONTAINERS] = i;
    }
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
    char *cur = out;
    for (int k; n < max && (k = base_tsv_next(&cur, w, 8)) > 0;) {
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

static int pkg_dispatch_key(int key, int mods)
{
    int n = list_len();
    if (key == K_ACT_HOME) return UI_APP_CONT;
    int act = key_list_action(key, mods);
    if (act == ACT_QUIT) return UI_APP_QUIT;
    if (act == ACT_HELP) { help_screen(NULL); return quit_asked ? UI_APP_QUIT : UI_APP_REDRAW; }
    if (act == ACT_CANCEL) { int had = textsel_active(); textsel_clear(); return had ? UI_APP_REDRAW : UI_APP_CONT; }
    if (act == ACT_COPY) key = K_ACT_COPY;
    else if (act == ACT_SELECT_ALL) key = K_ACT_SELECT_ALL;
    else if (act == ACT_FIND) key = '/';
    else if (act == ACT_DELETE || act == ACT_DELETE_PERMANENT) key = K_DEL;
    else if (act != ACT_NEXT_FIELD && act != ACT_PREV_FIELD && act != ACT_NONE) key = 0;
    else if (key >= ' ' && key < 0x7F && (mods & (KEYS_ALT | KEYS_META))) key = 0;

    int dirty = 0;
    if (key > 0 && key != K_ACT_COPY && key != K_ACT_SELECT_ALL) {
        dirty = textsel_active() || pane_all;
        textsel_clear();
        pane_all = 0;
    }
    if (key == K_ACT_COPY) {
        if (pane_all) {
            char *text = NULL;
            size_t size = 0;
            FILE *out = open_memstream(&text, &size);
            if (out) {
                if (job || show_log) {
                    if (!job && nwanted) {
                        char line[600], origin[600], command[COMMAND_MAX];
                        wanted_keys_refresh();
                        trust_command(command, sizeof command);
                        fprintf(out, "%s\n", _(keys_says[KEYS_WAITING]));
                        for (int i = 0; i < nwanted; i++) {
                            int at = key_lines(i, line, sizeof line, origin, sizeof origin);
                            fprintf(out, "  %s\n  %*s%s\n", line, at, "", origin);
                        }
                        if (command[0]) fprintf(out, "%s\n  %s\n%s\n", _(keys_says[KEYS_CHECK]), command, _(keys_says[KEYS_THEN]));
                        else fprintf(out, "%s\n", _(keys_says[KEYS_ALL_TRUSTED]));
                    }
                    refresh_log();
                    const char *raw = ui_log_text(&job_output, 1);
                    size_t len = strlen(raw);
                    if (len && raw[len - 1] == '\n') len--;
                    fwrite(raw, 1, len, out);
                } else {
                    char line[512];
                    const char *value, *sep = "";
                    int cursor = 0;
                    uint32_t color;
                    while ((value = detail_next(&cursor, line, sizeof line, &color, 1))) {
                        fprintf(out, "%s%s", sep, value);
                        sep = "\n";
                    }
                }
                if (fclose(out) == 0 && text[0]) copy_text(0, text);
                else show_notice(0, _("Nothing to copy here."));
                free(text);
            }
        } else {
            char command[COMMAND_MAX] = "";
            char *text = textsel_get();
            if (!job && nwanted) {
                wanted_keys_refresh();
                trust_command(command, sizeof command);
            }
            if (text && text[0]) copy_text(0, text);
            else if (command[0]) copy_text(0, command);
            else if (said[0]) copy_text(0, said);
            else show_notice(0, _("Nothing selected: drag over text, or double-click a word, or triple-click a line."));
            free(text);
        }
        pane_all = 0;
        dirty = 1;
    } else if (key == K_ACT_SELECT_ALL) {
        textsel_clear();
        pane_all = 1;
        show_notice(0, _("The whole pane is selected: Ctrl+C copies it."));
        dirty = 1;
    } else if (key == 'p' && !job && npending_prov) {
        int unresolved = pending_providers_unresolved();
        int cancelled = 0, failed = 0;
        for (int i = 0; i < npending_prov; i++) {
            struct prov_need *p = &pending_prov[i];
            if (unresolved > 0 && p->chosen[0]) continue;
            static char items[MAX_PROV_OPTS][320];
            for (int k = 0; k < p->nopts; k++) {
                const struct prov_opt *o = &p->opts[k];
                snprintf(items[k], sizeof items[k], "%-28.28s %-18.18s %5d %s %.120s",
                         o->name, o->version, o->votes, o->out_of_date ? _("[out-of-date]") : "", o->desc);
            }
            char prompt_title[320];
            if (p->previous[0]) {
                snprintf(prompt_title, sizeof prompt_title,
                         _("Choose AUR package for %s (was %s; saved for future builds)"), p->spec, p->previous);
            } else {
                snprintf(prompt_title, sizeof prompt_title,
                         _("Choose AUR package for %s (saved for future builds)"), p->spec);
            }
            int at = choose(prompt_title, items, p->nopts);
            if (quit_asked) return UI_APP_QUIT;
            if (at < 0) {
                say_notice(0, "%s", _("Provider choice cancelled."));
                cancelled = 1;
                break;
            }
            if (conf_kv_set(AUR_PROVIDERS_FILE, p->cap, p->opts[at].name) < 0) {
                say_notice(1, _("Cannot write %s."), AUR_PROVIDERS_FILE);
                failed = 1;
                break;
            }
            base_copy_z(p->chosen, sizeof p->chosen, p->opts[at].name);
        }
        pending_providers_refresh();
        if (!cancelled && !failed && pending_providers_unresolved() == 0) {
            /* TRANSLATORS: g is the g key; keep it. */
            say_notice(0, _("Saved to %s; g continues."), AUR_PROVIDERS_FILE);
        }
        dirty = 1;
    } else if (key == 'g' && !job && (nwanted || npending_prov)) {
        if (npending_prov) {
            pending_providers_refresh();
            if (pending_providers_unresolved() > 0) {
                /* TRANSLATORS: p is the p key; keep it. */
                say_notice(1, "%s", _("Choose the remaining AUR provider(s) first (p)."));
                return UI_APP_REDRAW;
            }
        }
        char args[sizeof job_args], *argv[JOB_ARGV + 1], label[160], kind[sizeof job_kind];
        int argc = 0, done[JOB_ARGV] = { 0 };
        if (!job_kind[0]) {
            say_notice(1, _("%s cannot be continued: its arguments were not kept."), job_label);
        } else {
            memcpy(args, job_args, sizeof args);
            for (; job_argv[argc]; argc++) argv[argc] = args + (job_argv[argc] - job_args);
            argv[argc] = NULL;
            if (argc > 0 && strcmp(job_kind, "pkg-apply") == 0) {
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
    } else if (act == ACT_NEXT_FIELD || act == ACT_PREV_FIELD) {
        page = (page + (act == ACT_PREV_FIELD ? PAGES - 1 : 1)) % PAGES;
        dirty = 1;
    } else if (key == K_UP || key == K_DOWN || key == K_BOL || (key == K_EOL && n > 0)) {
        int prev = sel[page];
        sel[page] = key == K_BOL ? 0 : key == K_EOL ? n - 1 : base_clamp(prev + (key == K_DOWN ? 1 : -1), 0, n > 0 ? n - 1 : 0);
        if (sel[page] != prev) dirty = 1;
    } else if (key == K_PGUP || key == K_PGDN) {
        int up = key == K_PGUP;
        if (job || show_log) {
            if (log_visible_rows > 0) {
                int prev = log_from, step = log_visible_rows > 2 ? log_visible_rows - 2 : 1;
                scroll_log(up ? step : -step);
                if (log_from != prev) dirty = 1;
            }
        } else if (page == CONTAINERS && n > 0 && details_total > details_rows) {
            int prev = details_from, step = details_rows > 1 ? details_rows - 1 : 1;
            details_from += up ? -step : step;
            if (details_from != prev) dirty = 1;
        } else if (n > 0) {
            int prev = sel[page], step = (screen_rows() - 6) / 2;
            sel[page] = base_clamp(prev + (up ? -1 : 1) * (step > 0 ? step : 1), 0, n - 1);
            if (sel[page] != prev) dirty = 1;
        }
    } else if (key == 'l') {
        show_log = !show_log;
        dirty = 1;
    } else if (key > 0) {
        const struct ui_command *cmd = ui_command_match(&page_commands[page], key, 0, 0);
        if (cmd) {
            int cid = cmd->id;
            char text[512] = "", label[160];
            dirty = 1;
            if (page == UPDATES) {
                if (cid == 'c') {
                    start_job(_("check for updates"), (char *[]){ PKG, "plan", NULL });
                } else if (cid == ' ' && sel[UPDATES] < ntargets) {
                    targets[sel[UPDATES]].marked = !targets[sel[UPDATES]].marked;
                } else if (cid == '\n' && sel[UPDATES] < ntargets) {
                    show_log = 0; /* its details, not the output */
                } else if (cid == 'a') {
                    char *argv[MAX_TARGETS + 3] = { PKG, "apply" };
                    size_t qlen = (size_t)snprintf(text, sizeof text, "%s", _("Apply:"));
                    int argc = 2;
                    for (int i = 0; i < ntargets; i++) {
                        if (!targets[i].marked) continue;
                        argv[argc++] = targets[i].name;
                        if (qlen < sizeof text) qlen += (size_t)snprintf(text + qlen, sizeof text - qlen, " %s", targets[i].name);
                    }
                    argv[argc] = NULL;
                    if (argc == 2) say_notice(1, "%s", _("Nothing is marked (Space marks)."));
                    else if (yes(text)) start_job(text, argv);
                } else if (cid == 'u' && yes(_("Update LOCachy source and updater now (without host packages)?"))) {
                    start_job(_("update LOCachy source"), (char *[]){ PKG, "source-update", NULL });
                } else if (cid == 'R') {
                    if (!base_power_ready()) {
                        /* TRANSLATORS: Home and SSH reach process 1; a window of this program cannot. */
                        say_notice(1, "%s", _("Restart from home or over SSH: this window cannot reach the system."));
                    } else if (yes(_("Reboot the machine now? (If a system job is running, init waits for it to finish.)"))) {
                        base_reboot();
                    }
                }
            } else if (page == CONTAINERS) {
                if (cid == '/') {
                    static struct search_hit hits[64];
                    static char items[64][320];
                    char query[128];
                    int at = run_search(_("Search container recipes, repositories and the AUR:"), hits, items, 64, query, sizeof query);
                    if (at >= 0) {
                        struct form seed = { .is_new = 1, .changed = 1, .button = B_BUILD };
                        snprintf(seed.name, sizeof seed.name, "%s", hits[at].name);
                        for (char *ch = seed.name; *ch; ch++)
                            if (!isalnum((unsigned char)*ch) && *ch != '_' && *ch != '-' && *ch != '.') *ch = '-';
                        int ok = 1;
                        if (strcmp(hits[at].kind, "recipe") == 0) {
                            snprintf(seed.preset, sizeof seed.preset, "%s/%.63s.conf", APPS_CATALOG, hits[at].name);
                            if (form_load_conf(seed.preset, &seed) < 0) {
                                say_notice(1, _("Cannot read %s; nothing saved or installed."), seed.preset);
                                ok = 0;
                            }
                        } else {
                            snprintf(seed.package, sizeof seed.package, "%s", hits[at].package);
                            snprintf(seed.extras, sizeof seed.extras, "%s", hits[at].extras);
                            snprintf(seed.command, sizeof seed.command, "%s", hits[at].command);
                            snprintf(seed.arguments, sizeof seed.arguments, "%s", hits[at].arguments);
                            seed.network = hits[at].network;
                        }
                        if (ok) edit_container_with(NULL, &seed);
                    }
                } else if (cid == 'n') {
                    edit_container_with(NULL, NULL);
                } else if (sel[CONTAINERS] < nconts) {
                    struct container *c = &conts[sel[CONTAINERS]];
                    if (cid == '\n') {
                        char name[64];
                        base_copy_z(name, sizeof name, c->name);
                        edit_container_with(name, NULL);
                    } else if (cid == 'r' && c->conf.host) {
                        say_notice(1, "%s", _("Its packages are on the host; there is no private build to roll back."));
                    } else if (strcmp(c->state, "closed") != 0) {
                        say_notice(1, _("%s is %s: stop it (home) first."), c->name, base_app_state_label(c->state));
                    } else if (cid == 'b' || cid == 'r') {
                        if (cid == 'b' || yes(_("Roll back to its previous build?"))) {
                            char *argv[] = { APP, cid == 'b' ? "build" : "rollback", c->name, NULL };
                            snprintf(label, sizeof label, cid == 'b' ? c->conf.host ? _("install %s on the host") : _("build %s")
                                                                     : _("roll back %s"), c->name);
                            start_job(label, argv);
                        }
                    } else if (cid == K_DEL) {
                        snprintf(text, sizeof text, c->conf.host ? _("Remove %s from home? Host packages and your files will be kept.")
                                                                 : _("Remove %s (its configuration and builds)?"), c->name);
                        if (yes(text)) {
                            int data = 0;
                            if (!c->conf.host) {
                                snprintf(text, sizeof text, _("Its home too (%s/%s/data: its settings, its files)?"), STATE, c->name);
                                data = yes(text);
                            }
                            char *argv[] = { APP, "remove", c->name, data ? "--data" : NULL, NULL };
                            snprintf(label, sizeof label, data ? _("remove %s and its home") : _("remove %s"), c->name);
                            start_job(label, argv);
                        }
                    }
                }
            } else if (cid == '/') {
                static struct search_hit hits[64];
                static char items[64][320];
                int at = run_search(_("Search repositories and the AUR:"), hits, items, 64, text, sizeof text);
                if (at >= 0 && hits[at].package[0]) {
                    char *argv[] = { PKG, "install", hits[at].package, NULL };
                    snprintf(label, sizeof label, _("add %s to the host"), hits[at].package);
                    start_job(label, argv);
                }
            } else if (cid == 'i') {
                if (prompt(_("Packages to add, separated by spaces (repositories or the AUR):"), text, sizeof text) && text[0]) {
                    if (!valid_packages(text, 32)) {
                        say_notice(1, "%s", _("Package names: letters, digits and @ . _ + -, at most 32."));
                    } else {
                        char *argv[32 + 3] = { PKG, "install" }, *save = NULL;
                        int argc = 2;
                        snprintf(label, sizeof label, _("add %s to the host"), text);
                        for (char *w = strtok_r(text, " ", &save); w; w = strtok_r(NULL, " ", &save)) argv[argc++] = w;
                        argv[argc] = NULL;
                        if (argc > 2) start_job(label, argv);
                    }
                }
            } else if (cid == K_DEL && sel[HOST] < nleaves) {
                char *name = leaves[sel[HOST]];
                snprintf(text, sizeof text, _("Remove %s from the host (and what only it needs)?"), name);
                if (yes(text)) {
                    char *argv[] = { PKG, "remove", name, NULL };
                    snprintf(label, sizeof label, _("remove %s from the host"), name);
                    start_job(label, argv);
                }
            } else if (cid == 's' && yes(_("Install what the manifest names and remove what it does not?"))) {
                start_job(_("bring the host to its manifest"), (char *[]){ PKG, "sync", NULL });
            }
        }
    }
    return quit_asked ? UI_APP_QUIT : dirty ? UI_APP_REDRAW : UI_APP_CONT;
}

static int pkg_app_event(struct ui_app *app, enum ui_app_event ev, int index, int key, int mods,
                         const struct ui_pointer *ptr, void *arg)
{
    (void)app; (void)arg;
    switch (ev) {
    case UI_APP_EV_SHOWN:
        check_job(1, 0);
        load_all();
        if (nwanted) {
            for (int i = 0; i < nwanted; i++) key_source(wanted[i].name, wanted[i].origin, sizeof wanted[i].origin);
            wanted_keys_refresh();
        }
        sync_main_app();
        return UI_APP_REDRAW;
    case UI_APP_EV_TAB:
    case UI_APP_EV_SELECT:
        textsel_clear();
        if (ev == UI_APP_EV_TAB) page = index;
        else sel[page] = index;
        sync_main_app();
        return UI_APP_REDRAW;
    case UI_APP_EV_ACTIVATE:
        textsel_clear();
        sel[page] = index;
        return pkg_dispatch_key('\n', 0);
    case UI_APP_EV_CANCEL: {
        int had = textsel_active();
        textsel_clear();
        return had ? UI_APP_REDRAW : UI_APP_CONT;
    }
    case UI_APP_EV_POINTER: {
        if (!ptr || !ptr->event) return UI_APP_CONT;
        const struct pointer_event *e = ptr->event;
        int n = list_len();
        if (e->cancelled) return textsel_pointer(e, 0) != TEXTSEL_NONE ? UI_APP_REDRAW : UI_APP_CONT;
        if (e->wheel) {
            if (ptr->hit == UI_APP_HIT_PANE && page == CONTAINERS && !job && !show_log) {
                details_from -= 3 * e->wheel;
                return UI_APP_REDRAW;
            }
            if (ptr->hit == UI_APP_HIT_PANE) {
                if (!log_visible_rows || !log_max_scroll) return UI_APP_CONT;
                scroll_log(3 * e->wheel);
                return UI_APP_REDRAW;
            }
            sel[page] = base_clamp(sel[page] - e->wheel, 0, n > 0 ? n - 1 : 0);
            sync_main_app();
            return UI_APP_REDRAW;
        }
        if (textsel_pointer_copy(e, ptr->hit == UI_APP_HIT_PANE || e->row == screen_rows() - 1,
                                 copy_notice, NULL) != TEXTSEL_NONE) return UI_APP_REDRAW;
        if (e->button == BTN_LEFT && e->pressed && ptr->hit >= HIT_KEY) {
            int k = ptr->hit - HIT_KEY;
            return pkg_dispatch_key(k & 0xFFFF, k >> 16);
        }
        return UI_APP_CONT;
    }
    case UI_APP_EV_KEY:
        return pkg_dispatch_key(key, mods);
    default:
        return UI_APP_CONT;
    }
}

static int pkg_tick(struct ui_app *app, void *arg)
{
    (void)arg;
    if (quit_asked) return UI_APP_EXIT;
    if (app->dirty || app->layout.cols != screen_cols() || app->layout.rows != screen_rows()) draw();
    return UI_APP_CONT;
}

static int pkg_wake(struct ui_app *app, enum ui_wake_reason why, const struct pollfd *fds, size_t n, void *arg)
{
    (void)app; (void)why; (void)fds; (void)n; (void)arg;
    int changed = check_job(1, 0);
    if ((job || show_log) && refresh_log()) changed = 1;
    return changed ? UI_APP_REDRAW : UI_APP_CONT;
}

static int pkg_input(struct ui_app *app, const struct ui_input *in, void *arg)
{
    (void)arg;
    int changed = check_job(in->key == K_SHOWN, 0);
    const struct pointer_event *e = in->pointer.event;
    if (e && !e->wheel && (e->cancelled || in->pointer.hit == UI_APP_HIT_PANE ||
                           e->row == screen_rows() - 1 || textsel_active())) {
        int r = pkg_app_event(app, UI_APP_EV_POINTER, in->pointer.hit, in->key,
                              in->mods, &in->pointer, NULL);
        return r == UI_APP_CONT ? changed ? UI_APP_REDRAW : UI_APP_TAKEN : r;
    }
    if (in->action == ACT_NEXT_FIELD || in->action == ACT_PREV_FIELD) {
        int r = pkg_dispatch_key(in->key, in->mods);
        return r == UI_APP_CONT ? changed ? UI_APP_REDRAW : UI_APP_TAKEN : r;
    }
    if (changed || in->key == K_REPAINT) app->dirty = 1;
    return UI_APP_PASS;
}

int main(int argc, char **argv)
{
    tty_backend_maybe_sudo(argc, argv);
    if (!job_output.lines && ui_log_init(&job_output, &(struct ui_log_spec){
            .tail_bytes = 32767, .max_lines = 2048, .max_line = 1023,
            .flags = UI_LOG_CR_REPLACE | UI_LOG_SANITIZE | UI_LOG_KEEP_RAW_COPY,
        }, NULL) < 0) {
        fprintf(stderr, "packages: output log: %s\n", strerror(errno));
        return 1;
    }
    screen_open(BASE_FONT);
    keys_open();
    load_all();
    check_job(1, 1); /* after the containers: a build's label says whether it installs on the host */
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
    ui_app_run(&main_app);
    ui_log_dispose(&job_output);
    return 0;
}
