/*
 * firmware: system firmware, device updates, BIOS settings and SPI flash.
 * Three pages, Tab between them:
 *   Devices (fwupd)   LVFS / local .cab updates, release history (upgrade,
 *                     downgrade, reinstall), checksum verification and device
 *                     unlock via fwupdmgr --json (D-Bus activated on demand).
 *   BIOS Settings     Firmware setup attributes (the kernel's
 *                     /sys/class/firmware-attributes, or fwupdmgr's BIOS
 *                     settings), changed directly without entering POST Setup.
 *   SPI Flash         flashrom TUI for the internal programmer and the USB
 *                     programmers flashrom -L lists (others by c, custom -p):
 *                     probe chip & IFD regions, mandatory 3-read SHA-256
 *                     verified backup, verify, and confirmed write.
 * Long operations are system jobs (locachy-jobs, tools/JOBS.md): queued with
 * the others, one at a time, in a cgroup of their own; they go on when this
 * program closes or is frozen, and home lists them. Their output is shown in
 * the lower pane; reopened, this program shows its job that has not ended.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <limits.h>
#include <linux/input-event-codes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "base.h"
#include "exec.h"
#include "files.h"
#include "jobs.h"
#include "tty-backend.h"

#define FG           theme_rgb(THEME_FG, 0xD0D0D0)
#define BG           theme_rgb(THEME_BG, 0x101820)
#define ACCENT       theme_rgb(THEME_ACCENT, 0x80C0FF)
#define ACCENT_TEXT  theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF)
#define ON_ACCENT    theme_rgb(THEME_ON_ACCENT, 0x101820)
#define DIM          theme_rgb(THEME_DIM, 0x808890)
#define ERROR        theme_rgb(THEME_ERROR, 0xFF9090)
#define BAR_BG       theme_rgb(THEME_SURFACE, 0x1C2836)

#ifndef FW_HELPER
#define FW_HELPER     "/usr/local/bin/locachy-firmware"
#define PKG_HELPER    "/usr/local/bin/locachy-pkg"
#define FWUPD_PATH    "/usr/bin/fwupdmgr"
#define FLASHROM_PATH "/usr/bin/flashrom"
#endif

#define MAX_DEVICES   128
#define MAX_RELEASES   64
#define MAX_BIOS_ATTR 256
#define MAX_PROGS      64

#define HIT_ROW    0
#define HIT_LOG    1000
#define HIT_SPI    2000 /* + twice the SPI row, +1 for Right */
#define HIT_TAB    100000
#define HIT_KEY    0x1000000 /* + the key a button stands for, with MODS(its modifiers) */
#define MODS(m)    ((m) << 16)

enum { PAGE_FWUPD, PAGE_BIOS, PAGE_SPI, NPAGES, LIST_RELEASES = NPAGES };
enum { SPI_ROW_PROG, SPI_ROW_CHIP, SPI_ROW_REGIONS, SPI_ROW_DETECTED, SPI_ROW_BACKUP_DIR, NSPI_ROWS };
enum {
    CONF_NONE, CONF_UPDATE_ALL, CONF_INSTALL_REL, CONF_LOCAL_CAB,
    CONF_UNLOCK_DEV, CONF_SPI_WRITE
};
/* The helper's lists (locachy-firmware fwupd-devices, fwupd-releases,
 * bios-list): a row of tab-separated fields each. */
enum { DEV_ID, DEV_NAME, DEV_VENDOR, DEV_VERSION, DEV_UPDATE, DEV_FLAGS };
enum { REL_VERSION, REL_KIND, REL_REMOTE, REL_URI, REL_NOTES };
enum { BIOS_NAME, BIOS_CURRENT, BIOS_POSSIBLE, BIOS_TYPE };
#define NFIELDS 6
typedef char fw_row[NFIELDS][256];

/* A list's columns as shown: a title (NULL: none), the field, its width in
 * cells (0: the last, not padded; -1 ends the list), bracket: < value >, a
 * value Left and Right change. */
struct column {
    const char *title;
    int field, width, bracket;
};
static const struct column dev_cols[] = {
    { N_("Device"), DEV_NAME, 30, 0 }, { N_("Vendor"), DEV_VENDOR, 16, 0 },
    { N_("Version"), DEV_VERSION, 14, 0 }, { N_("Status"), DEV_FLAGS, 0, 0 }, { NULL, 0, -1, 0 },
};
static const struct column rel_cols[] = {
    { NULL, REL_VERSION, 16, 0 }, { NULL, REL_KIND, 12, 0 }, { NULL, REL_REMOTE, 10, 0 },
    { NULL, REL_NOTES, 0, 0 }, { NULL, 0, -1, 0 },
};
static const struct column bios_cols[] = {
    { N_("BIOS Setting"), BIOS_NAME, 34, 0 }, { N_("Current Value"), BIOS_CURRENT, 22, 1 },
    { N_("Allowed Values"), BIOS_POSSIBLE, 0, 0 }, { NULL, 0, -1, 0 },
};

/* A list read from the helper: its rows (each with at least min fields), its
 * columns, and why it could not be read ("" when it was). */
struct fw_table {
    fw_row *rows;
    int max, min, n;
    const struct column *columns;
    char error[256];
};
static fw_row dev_rows[MAX_DEVICES], rel_rows[MAX_RELEASES], bios_rows[MAX_BIOS_ATTR];
static struct fw_table devs = { dev_rows, MAX_DEVICES, 6, 0, dev_cols, "" };
static struct fw_table rels = { rel_rows, MAX_RELEASES, 3, 0, rel_cols, "" };
static struct fw_table battrs = { bios_rows, MAX_BIOS_ATTR, 4, 0, bios_cols, "" };
static int fwupd_missing, in_releases, rel_dev_idx;

struct spi_prog {
    char spec[96], label[96];
    int detected;
};
static struct spi_prog progs[MAX_PROGS];
static int nprogs, cur_prog;
static int spi_probe_err;
static char spi_chip[96];
static const char probe_failed[] = N_("Failed to probe SPI programmers.");
#define MAX_REGION_OPTIONS 16
struct spi_region_opt {
    char spec[64];
    char label[96];
};
static struct spi_region_opt region_opts[MAX_REGION_OPTIONS];
static int nregion_opts, cur_region_opt;
static char custom_region[64];

static char detected_chip[128];
static long long detected_bytes;
static char detected_ifd[64];
static char backup_dir[PATH_MAX];
static int flashrom_missing;

static void trim_ws(char *s)
{
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    size_t len = strlen(p);
    while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) p[--len] = '\0';
    if (p != s) memmove(s, p, len + 1);
}

static void add_region_opt(const char *spec, const char *label)
{
    for (int i = 0; i < nregion_opts; i++) {
        if (strcmp(region_opts[i].spec, spec) == 0) return;
    }
    if (nregion_opts >= MAX_REGION_OPTIONS) return;
    snprintf(region_opts[nregion_opts].spec, sizeof region_opts[0].spec, "%s", spec);
    snprintf(region_opts[nregion_opts++].label, sizeof region_opts[0].label, "%s", label);
}

/* The target regions offered: the full chip, the probed IFD regions (all of
 * them, and each alone), and the one typed. */
static void rebuild_region_opts(void)
{
    static const char *const ifd_names[][2] = {
        { "bios", N_("IFD: bios region only") },
        { "fd",   N_("IFD: flash descriptor (fd) only") },
        { "gbe",  N_("IFD: Ethernet NVM (gbe) only") },
        { "me",   N_("IFD: Management Engine (me) only") },
    };
    char prev_spec[64] = "", copy[64], *toks[MAX_REGION_OPTIONS], *save = NULL, lbl[96];
    int ntoks = 0;
    if (cur_region_opt >= 0 && cur_region_opt < nregion_opts) {
        snprintf(prev_spec, sizeof prev_spec, "%s", region_opts[cur_region_opt].spec);
    }
    nregion_opts = cur_region_opt = 0;
    add_region_opt("", _("Full chip"));
    snprintf(copy, sizeof copy, "%s", detected_ifd);
    for (char *t = strtok_r(copy, ",", &save); t && ntoks < MAX_REGION_OPTIONS; t = strtok_r(NULL, ",", &save)) {
        trim_ws(t);
        if (*t) toks[ntoks++] = t;
    }
    if (ntoks > 1) {
        char all_spec[64] = "", joined[64] = "";
        size_t slen = 0, jlen = 0;
        for (int i = 0; i < ntoks; i++) {
            slen += (size_t)snprintf(all_spec + slen, sizeof all_spec - slen, "%s%s", i ? "," : "", toks[i]);
            jlen += (size_t)snprintf(joined + jlen, sizeof joined - jlen, "%s%s", i ? " + " : "", toks[i]);
            if (slen >= sizeof all_spec) slen = sizeof all_spec - 1;
            if (jlen >= sizeof joined) jlen = sizeof joined - 1;
        }
        snprintf(lbl, sizeof lbl, _("IFD: %.60s (all readable)"), joined);
        add_region_opt(all_spec, lbl);
    }
    for (int i = 0; i < ntoks; i++) {
        snprintf(lbl, sizeof lbl, _("IFD: %.48s region only"), toks[i]);
        for (size_t k = 0; k < sizeof ifd_names / sizeof ifd_names[0]; k++) {
            if (strcmp(toks[i], ifd_names[k][0]) == 0) snprintf(lbl, sizeof lbl, "%s", _(ifd_names[k][1]));
        }
        add_region_opt(toks[i], lbl);
    }
    if (custom_region[0]) {
        snprintf(lbl, sizeof lbl, _("custom: %.63s"), custom_region);
        add_region_opt(custom_region, lbl);
    }
    for (int i = 0; i < nregion_opts; i++) {
        if (strcmp(region_opts[i].spec, prev_spec) == 0) cur_region_opt = i;
    }
}

/* The target region chosen (the first, the full chip, unless another is). */
static const struct spi_region_opt *cur_region(void)
{
    if (nregion_opts == 0) rebuild_region_opts();
    return &region_opts[cur_region_opt > 0 && cur_region_opt < nregion_opts ? cur_region_opt : 0];
}

static int page;
static int sel[NPAGES + 1], top_row[NPAGES + 1]; /* each page's list, and the releases' */
static int show_log = 1, log_scroll, log_max_scroll;
static int job_id;              /* the job asked for (the queue's id), until it has ended; 0: none */
static char job_label[128], job_kind[24];
static char job_log[512];       /* its output: the job shown last */
static time_t last_job_check;
static int log_cache_valid;
static char log_cache_path[512];
static struct stat log_cache_st;
static char log_cache_lines[256][256];
static int log_cache_nlines;
static int confirming;
static char pending_path[PATH_MAX];
static char notice[320];
static int notice_err;
static int quit_asked; /* Ctrl+Q or the window's close, read in a question or the file chooser */

/* F1's own keys (ui_help; every program's follow them). */
static const struct ui_help_line firmware_keys[] = {
    { "Tab, Shift+Tab", N_("Next or previous page: Devices, BIOS Settings, SPI Flash") },
    { "Up, Down, PgUp, PgDn", N_("Choose a line") },
    { "Enter", N_("A device's releases; install the release; change the setting") },
    { "Esc, q", N_("From the releases back to the devices") },
    { "r", N_("Refresh the LVFS metadata; BIOS Settings: read them again") },
    { "u, i", N_("Update all devices; install a .cab firmware archive") },
    { "v, k", N_("Verify the device; unlock it for updates") },
    { "P", N_("Install fwupd or flashrom") },
    { "Left, Right", N_("Change the setting or the option") },
    { "p, b", N_("SPI Flash: probe the chip; 3x verified backup") },
    { "v, w, c", N_("SPI Flash: verify or write an image; a custom programmer") },
    { "l", N_("Show or hide the output") },
    { "y, n", N_("Answer a question (Esc or Enter: no)") },
    { NULL, NULL },
};

__attribute__((format(printf, 2, 3)))
static void say_notice(int err, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(notice, sizeof notice, fmt, ap);
    va_end(ap);
    notice_err = err;
}

/* The list on the screen: a page's, or the releases' of a device. */
static int list_index(void)
{
    return page == PAGE_FWUPD && in_releases ? LIST_RELEASES : page;
}

static struct fw_table *list_table(void)
{
    return page == PAGE_SPI ? NULL : page == PAGE_BIOS ? &battrs : in_releases ? &rels : &devs;
}

/* The selected line of the list on the screen, kept on the list. */
static int *cur_sel(void)
{
    int *cur = &sel[list_index()], n = list_table() ? list_table()->n : NSPI_ROWS;
    if (*cur >= n) *cur = n - 1;
    if (*cur < 0) *cur = 0;
    return cur;
}

/* The next non-empty line of a helper's output, cut out in place; NULL at the
 * end. Its fields: base_split_tsv. */
static char *next_row(char **cursor)
{
    while (**cursor) {
        char *line = *cursor, *nl = strchr(line, '\n');
        if (nl) {
            *nl = '\0';
            *cursor = nl + 1;
        } else {
            *cursor = line + strlen(line);
        }
        if (*line) return line;
    }
    return NULL;
}

/* argv's exit status (-1: it did not run or was killed) with its output in buf
 * and the last line it wrote to stderr in err (its reason when it fails): the
 * last 64 KiB of stderr are kept. */
static int run_capture(char *const argv[], char *buf, size_t size, char *err, size_t errsize)
{
    static char errors[64 * 1024];
    int rc = base_run_io(argv, NULL, 0, buf, size, errsize ? errors : NULL, errsize ? sizeof errors : 0, 0,
                         BASE_RUN_ERR_TAIL);
    if (errsize) {
        size_t t = strlen(errors);
        while (t > 0 && (errors[t - 1] == '\n' || errors[t - 1] == '\r')) errors[--t] = '\0';
        const char *last = strrchr(errors, '\n');
        snprintf(err, errsize, "%s", last ? last + 1 : errors);
        if (!err[0] && rc < 0) snprintf(err, errsize, "%s did not finish", argv[0]);
        else if (!err[0] && rc > 0) snprintf(err, errsize, "exit status %d", rc);
    }
    return rc >= 128 ? -1 : rc;
}

/* The helper's rows (argv) into t, each with at least t->min fields: its exit
 * status. t->error is why it failed, "" when it did not; a line it wrote while
 * listing (part missing) is the notice. */
static int load_table(struct fw_table *t, char *const argv[])
{
    static char buf[65536];
    char *cur = buf, *s, *f[NFIELDS];
    int rc = run_capture(argv, buf, sizeof buf, t->error, sizeof t->error);
    for (t->n = 0; rc == 0 && t->n < t->max && (s = next_row(&cur)) != NULL;) {
        int nf = base_split_tsv(s, f, NFIELDS);
        for (int i = 0; nf >= t->min && i < NFIELDS; i++) {
            snprintf(t->rows[t->n][i], sizeof t->rows[0][0], "%s", i < nf ? f[i] : "");
        }
        t->n += nf >= t->min;
    }
    if (rc == 0 && t->error[0]) say_notice(1, "%s", t->error);
    if (rc == 0) t->error[0] = '\0';
    return rc;
}

static void load_fwupd(void)
{
    char *const argv[] = { FW_HELPER, "fwupd-devices", NULL };
    devs.n = 0;
    fwupd_missing = access(FWUPD_PATH, X_OK) != 0 || load_table(&devs, argv) == 10;
    if (fwupd_missing) devs.error[0] = '\0';
}

static void load_releases(int idx)
{
    sel[LIST_RELEASES] = top_row[LIST_RELEASES] = rels.n = 0;
    rels.error[0] = '\0';
    if (idx < 0 || idx >= devs.n) return;
    char *const argv[] = {
        FW_HELPER, "fwupd-releases", devs.rows[idx][DEV_ID], "--current-version", devs.rows[idx][DEV_VERSION], NULL
    };
    load_table(&rels, argv);
}

static void load_bios(void)
{
    char *const argv[] = { FW_HELPER, "bios-list", NULL };
    load_table(&battrs, argv);
}

static void load_spi(void)
{
    struct spi_prog custom = { "", "", 0 };
    if (cur_prog >= 0 && cur_prog < nprogs && strcmp(progs[cur_prog].label, "custom") == 0) custom = progs[cur_prog];
    nprogs = spi_probe_err = 0;
    flashrom_missing = access(FLASHROM_PATH, X_OK) != 0;
    static char buf[16384];
    char err[256], *cur = buf, *s, *f[3];
    char *const argv[] = { FW_HELPER, "spi-programmers", NULL };
    int rc = run_capture(argv, buf, sizeof buf, err, sizeof err);
    /* What it listed is offered even when part failed (internal comes first). */
    while (nprogs < MAX_PROGS - 1 && (s = next_row(&cur)) != NULL) {
        if (base_split_tsv(s, f, 3) < 3) continue;
        struct spi_prog *p = &progs[nprogs++];
        snprintf(p->spec, sizeof p->spec, "%s", f[0]);
        p->detected = atoi(f[1]) != 0;
        snprintf(p->label, sizeof p->label, "%s", f[2]);
    }
    if (rc != 0 && err[0]) say_notice(1, "%s", err);
    if (custom.spec[0]) { /* the custom programmer stays chosen */
        for (cur_prog = 0; cur_prog < nprogs && strcmp(progs[cur_prog].spec, custom.spec) != 0; cur_prog++) {
        }
        if (cur_prog == nprogs) progs[nprogs++] = custom;
    }
    spi_probe_err = rc != 0 || nprogs == 0;
    if (nprogs == 0) {
        cur_prog = 0;
        say_notice(1, "%s", _(probe_failed));
    } else if (rc == 0 && notice_err && strcmp(notice, _(probe_failed)) == 0) {
        notice[0] = '\0';
        notice_err = 0;
    }
    if (cur_prog >= nprogs) cur_prog = 0;
    rebuild_region_opts();
    if (!backup_dir[0]) {
        char hm[256] = "", drs[256] = "";
        open_user_dirs(hm, sizeof hm, drs, sizeof drs);
        snprintf(backup_dir, sizeof backup_dir, "%.240s/Firmware", hm[0] ? hm : "/root");
    }
}

static void load_all(void)
{
    load_fwupd();
    load_bios();
    load_spi();
}

/* A system job (locachy-jobs) of kind with args: this program shows one of its own. */
static void start_job(const char *label, const char *kind, const char *const args[])
{
    int id = 0, position = 0;
    char why[256] = "";
    if (job_id > 0) {
        say_notice(1, _("Wait: %s is still running."), job_label);
        return;
    }
    if (jobs_submit(kind, args, &id, &position, why, sizeof why) < 0) {
        say_notice(1, _("Cannot start %s: %s"), label, why);
        return;
    }
    job_id = id;
    snprintf(job_kind, sizeof job_kind, "%s", kind);
    snprintf(job_label, sizeof job_label, "%s", label);
    jobs_log_path(id, job_log, sizeof job_log);
    log_cache_valid = log_scroll = 0;
    last_job_check = time(NULL);
    show_log = 1;
    /* TRANSLATORS: home is the program's name; keep it. */
    say_notice(0, position ? _("%s: queued (%d before it); it goes on if firmware closes; home lists it.") :
               _("%s: running; it goes on if firmware closes; home lists it."), label, position);
}

/* An fwupd action as a job (kind fw-ACTION) with up to two arguments. */
static void start_fwupd_job(const char *label, const char *action, const char *a1, const char *a2)
{
    char kind[32];
    const char *const args[] = { a1, a2, NULL };
    snprintf(kind, sizeof kind, "fw-%s", action);
    start_job(label, kind, args);
}

/* Reopened: this program's job that has not ended, shown again. */
static void find_job(void)
{
    static struct jobs_row rows[JOBS_ROWS_MAX];
    for (int i = jobs_mine(rows, JOBS_ROWS_MAX) - 1; i >= 0; i--) {
        if (jobs_ended(&rows[i])) continue;
        job_id = rows[i].id;
        snprintf(job_kind, sizeof job_kind, "%s", rows[i].kind);
        snprintf(job_label, sizeof job_label, "%.23s %.100s", rows[i].kind, rows[i].args);
        jobs_log_path(job_id, job_log, sizeof job_log);
        say_notice(0, _("%s: %s; its output is below."), job_label, jobs_state_label(rows[i].state));
        return;
    }
}

/* The probe's CHIP lines (name, bytes, readable IFD regions): the first chip. */
static void parse_probe_log(void)
{
    FILE *f = fopen(job_log, "re");
    if (!f) return;
    char line[512], first_chip[96] = "", *cols[4];
    int chip_count = 0;
    detected_chip[0] = detected_ifd[0] = '\0';
    detected_bytes = 0;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "CHIP\t", 5) != 0 || base_split_tsv(line, cols, 4) < 4 || chip_count++) continue;
        snprintf(first_chip, sizeof first_chip, "%s", cols[1]);
        detected_bytes = atoll(cols[2]);
        snprintf(detected_ifd, sizeof detected_ifd, "%s", cols[3]);
    }
    fclose(f);
    if (chip_count == 1) {
        snprintf(detected_chip, sizeof detected_chip, "%s (%lld KiB)", first_chip, detected_bytes / 1024);
    } else if (chip_count > 1) {
        snprintf(detected_chip, sizeof detected_chip, _("%s (+%d more: set Chip model -c)"),
                 first_chip, chip_count - 1);
        if (!spi_chip[0]) snprintf(spi_chip, sizeof spi_chip, "%s", first_chip);
    }
    rebuild_region_opts();
}

static void check_job(void)
{
    struct jobs_row r;
    char why[256];
    last_job_check = time(NULL);
    if (job_id <= 0) {
        find_job();
        return;
    }
    if (jobs_status(job_id, &r, why, sizeof why) < 0 || !jobs_ended(&r)) return;
    job_id = log_cache_valid = 0;
    if (strcmp(job_kind, "spi-probe") == 0) parse_probe_log();
    load_all();
    if (in_releases) load_releases(rel_dev_idx);
    if (strcmp(r.state, "done") == 0) {
        say_notice(0, _("%s completed."), job_label);
    } else if (strcmp(r.state, "cancelled") == 0) {
        say_notice(1, _("%s was stopped from home; check the output pane below."), job_label);
    } else {
        say_notice(1, _("%s failed (status %d); check the output pane below."), job_label, r.status);
    }
}

/* A line typed after question, with the keys of every typed line
 * (ui_line_edit_key: Ctrl+A selects it all; what is typed then replaces it):
 * 1 with Enter, 0 with Esc (or Ctrl+Q, the window's close: quit_asked). */
static int prompt_text(const char *question, char *buf, size_t size)
{
    int all = 0;
    size_t pos = strlen(buf);
    for (;;) {
        int row = screen_rows() - 3, cols = screen_cols();
        char line[512];
        snprintf(line, sizeof line, "%s ", question);
        screen_fill(0, row, cols, 1, BG);
        screen_text(1, row, line, ACCENT_TEXT, BG);
        int at = 1 + ui_cells(line);
        if (all) { /* Ctrl+A: all of it selected */
            snprintf(line, sizeof line, "%.300s", buf);
            screen_text(at, row, line, ON_ACCENT, ACCENT);
            screen_text(at + ui_cells(line), row, "_", ACCENT_TEXT, BG);
        } else {
            snprintf(line, sizeof line, "%.*s_%.300s", (int)pos, buf, buf + pos);
            screen_text(at, row, line, ACCENT_TEXT, BG);
        }
        screen_flush();
        int key = key_poll_timeout(-1, -1), mods = keys_modifiers(), act = key_action(key, mods);
        if (key == K_REPAINT) continue;
        if (act == ACT_QUIT) quit_asked = 1;
        if (act == ACT_QUIT || act == ACT_CANCEL) return 0;
        if (key == '\n') return 1;
        ui_line_edit_key(key, mods, buf, size, &pos, &all, 0, NULL);
    }
}

/* The job's output: the last 256 lines of its last 64 KiB, read again when
 * the file changed. */
static void refresh_log_cache(void)
{
    struct stat st;
    if (!job_log[0] || stat(job_log, &st) < 0) {
        log_cache_valid = log_cache_nlines = 0;
        return;
    }
    if (log_cache_valid && strcmp(log_cache_path, job_log) == 0 && log_cache_st.st_ino == st.st_ino &&
        log_cache_st.st_size == st.st_size && log_cache_st.st_mtim.tv_sec == st.st_mtim.tv_sec &&
        log_cache_st.st_mtim.tv_nsec == st.st_mtim.tv_nsec) {
        return;
    }
    int nlines = 0;
    FILE *f = fopen(job_log, "re");
    if (f) {
        if (st.st_size > 65536 && fseeko(f, st.st_size - 65536, SEEK_SET) == 0) {
            int ch;
            while ((ch = fgetc(f)) != EOF && ch != '\n') {
                /* Skip the partial line at the seek boundary. */
            }
        }
        for (char *ln; fgets(ln = log_cache_lines[nlines % 256], sizeof log_cache_lines[0], f); nlines++) {
            ln[strcspn(ln, "\r\n")] = '\0';
        }
        fclose(f);
    }
    snprintf(log_cache_path, sizeof log_cache_path, "%s", job_log);
    log_cache_st = st;
    log_cache_nlines = nlines;
    log_cache_valid = 1;
}

static void draw_log_pane(int top_r, int h)
{
    int cols = screen_cols();
    char hdr[256], cut[512];
    const char *notes = !in_releases || !rels.n ? "" : rels.rows[*cur_sel()][REL_NOTES];
    screen_fill(0, top_r, cols, 1, BAR_BG);
    if (job_id > 0) {
        snprintf(hdr, sizeof hdr, _(" Output: %.120s (running...) "), job_label);
    } else if (page == PAGE_FWUPD && notes[0]) {
        snprintf(hdr, sizeof hdr, _(" Release %s notes "), rels.rows[*cur_sel()][REL_VERSION]);
    } else {
        snprintf(hdr, sizeof hdr, _(" Output (%.200s) "), job_log[0] ? job_log : _("no job yet"));
    }
    screen_text(1, top_r, hdr, ACCENT_TEXT, BAR_BG);
    ui_hit(0, top_r, cols, h, HIT_LOG);
    if (h <= 1) return;
    if (!job_id && page == PAGE_FWUPD && notes[0]) {
        ui_fit(cut, sizeof cut, notes, cols - 2, 0);
        screen_text(1, top_r + 1, cut, FG, BG);
        return;
    }
    refresh_log_cache();
    int nlines = log_cache_nlines, total = nlines < 256 ? nlines : 256, base = nlines < 256 ? 0 : nlines % 256;
    int body = h - 1;
    log_max_scroll = total > body ? total - body : 0;
    if (log_scroll > log_max_scroll) log_scroll = log_max_scroll;
    for (int i = 0, start = log_max_scroll - log_scroll; i < body && start + i < total; i++) {
        ui_fit(cut, sizeof cut, log_cache_lines[(base + start + i) % 256], cols - 2, 0);
        screen_text(1, top_r + 1 + i, cut, DIM, BG);
    }
}

static int pick_file(const char *start_dir, const char *type, const char *what, char *out, size_t size)
{
    out[0] = '\0';
    if (files_pick(start_dir, NULL, type, what, out, size)) return 1;
    if (files_close_asked()) quit_asked = 1;
    return 0;
}

/* Row r of the list (from row 3), the selected one in the accent; its text as
 * it fits into fit. */
static void draw_list_row(int r, int i, int on, const char *line, int cols, char *fit, size_t fsize)
{
    ui_fit(fit, fsize, line, cols, 0);
    screen_fill(0, 3 + r, cols, 1, on ? ACCENT : BG);
    screen_text(0, 3 + r, fit, on ? ON_ACCENT : FG, on ? ACCENT : BG);
    ui_hit(0, 3 + r, cols, 1, HIT_ROW + i);
}

/* One line of columns, each from column 1 padded to its width: a row's
 * fields, or (row NULL) the titles. */
static void columns(char *line, size_t size, const struct column *c, fw_row *row)
{
    size_t len = 0;
    line[0] = '\0';
    for (; c->width >= 0 && len < size; c++) {
        char val[300], pad[300];
        snprintf(val, sizeof val, row && c->bracket ? "< %s >" : "%s", row ? (*row)[c->field] : _(c->title));
        len += (size_t)snprintf(line + len, size - len, " %s", c->width ? ui_pad(pad, sizeof pad, val, c->width) : val);
    }
}

/* Why a list shows no rows: missing (a tool not installed), the reason it
 * failed (in failed, ERROR), that it is empty; NULL when it has rows. */
static const char *list_why(const struct fw_table *t, const char *missing, const char *failed, const char *empty,
                            char *msg, size_t size, uint32_t *color)
{
    *color = DIM;
    if (missing) return missing;
    if (!t->error[0]) return t->n ? NULL : empty;
    *color = ERROR;
    snprintf(msg, size, failed, t->error);
    return msg;
}

struct fw_btn {
    const char *label;
    int key;
};

static void draw_btn_list(int col, int row, const struct fw_btn *btns)
{
    for (int i = 0; btns[i].label; i++) col = ui_button(col, row, _(btns[i].label), HIT_KEY + btns[i].key);
}

/* An SPI row's value: < value > when Left and Right change it. */
static void spi_value(int i, char *val, size_t size)
{
    const struct spi_prog *p = &progs[cur_prog];
    if (i == SPI_ROW_PROG && nprogs > 0) {
        snprintf(val, size, "< %s — %s%s >", p->spec, p->label,
                 p->detected && strcmp(p->spec, "internal") != 0 ? _(" [USB connected]") : "");
    } else if (i == SPI_ROW_PROG) {
        snprintf(val, size, "%s", spi_probe_err ? _("Failed to probe SPI programmers (press c for custom -p)") :
                 _("none detected (press c for custom -p)"));
    } else if (i == SPI_ROW_CHIP) {
        snprintf(val, size, "%s", spi_chip[0] ? spi_chip : _("auto-detect (Enter to specify)"));
    } else if (i == SPI_ROW_REGIONS) {
        const char *label = cur_region()->label;
        snprintf(val, size, nregion_opts > 1 ? "< %s >" : "%s", label);
    } else if (i == SPI_ROW_DETECTED && detected_chip[0]) {
        snprintf(val, size, "%s%s%s", detected_chip, detected_ifd[0] ? _("   IFD readable: ") : "", detected_ifd);
    } else if (i == SPI_ROW_DETECTED) {
        /* TRANSLATORS: p is the key; keep it. */
        snprintf(val, size, "%s", _("not probed yet (press p to probe)"));
    } else {
        snprintf(val, size, "%.200s", backup_dir);
    }
}

static void draw(void)
{
    int cols = screen_cols(), rows = screen_rows();
    screen_fill(0, 0, cols, rows, BG);
    ui_hits_clear();
    screen_bar(_("firmware"), NULL);

    /* Row 1: Tabs */
    static const char *const tab_names[NPAGES] = {
        N_("Devices (fwupd)"), N_("BIOS Settings"), N_("SPI Flash (flashrom)")
    };
    screen_fill(0, 1, cols, 1, BAR_BG);
    for (int i = 0, tc = 1; i < NPAGES; i++) {
        char tbuf[96];
        snprintf(tbuf, sizeof tbuf, " %s ", _(tab_names[i]));
        int w = ui_cells(tbuf), on = page == i;
        screen_fill(tc, 1, w, 1, on ? ACCENT : BAR_BG);
        screen_text(tc, 1, tbuf, on ? ON_ACCENT : FG, on ? ACCENT : BAR_BG);
        ui_hit(tc, 1, w, 1, HIT_TAB + i);
        tc += w + 1;
    }

    int avail = rows - 5; /* rows 2 .. rows-4 */
    if (avail < 4) avail = 4;
    int log_h = show_log ? avail / 3 + 1 : 0;
    if (log_h > 12) log_h = 12;
    int list_h = avail - log_h - 1; /* 1 row for column header */
    if (list_h < 2) list_h = 2;

    struct fw_table *t = list_table();
    int *cur = cur_sel(), *top = &top_row[list_index()];
    ui_scroll_to_entry(*cur, t ? t->n : NSPI_ROWS, list_h, top, NULL);

    char line[1024], fit[1024], msg[320];
    const char *why = NULL;
    uint32_t why_color = DIM;
    if (t == &devs) {
        columns(line, sizeof line, dev_cols, NULL);
        /* TRANSLATORS: %s is fwupd's or the helper's reason; P and r are keys, keep them. */
        why = list_why(t, fwupd_missing ? _("fwupd is not installed. Press P to install fwupd with locachy-pkg.") : NULL,
                       _("fwupd failed: %s"), _("No updatable devices reported yet (press r to refresh LVFS metadata)."),
                       msg, sizeof msg, &why_color);
    } else if (t == &rels) {
        snprintf(line, sizeof line, _(" Releases for %.50s (current %s) — Esc: back "),
                 devs.rows[rel_dev_idx][DEV_NAME], devs.rows[rel_dev_idx][DEV_VERSION]);
        /* TRANSLATORS: %s is fwupd's reason; r is the key, keep it. */
        why = list_why(t, NULL, _("Releases not read: %s (refresh metadata with r)"),
                       _("No LVFS releases listed for this device (refresh metadata with r first)."),
                       msg, sizeof msg, &why_color);
    } else if (t == &battrs) {
        columns(line, sizeof line, bios_cols, NULL);
        /* TRANSLATORS: %s is the reason. */
        why = list_why(t, NULL, _("BIOS settings not read: %s"), _("No kernel firmware-attributes exposed on this machine."),
                       msg, sizeof msg, &why_color);
    } else {
        snprintf(line, sizeof line, "%s",
                 _(" SPI Flash Programmer (flashrom) — always take a 3x verified backup before writing "));
    }
    screen_fill(0, 2, cols, 1, BAR_BG);
    screen_text(t ? 0 : 1, 2, line, ACCENT_TEXT, BAR_BG);
    if (why) { /* a reason too long for the row is cut with an ellipsis */
        ui_fit(fit, sizeof fit, why, cols - 4, 0);
        screen_text(2, 4, fit, why_color, BG);
    }
    for (int r = 0; t && !why && r < list_h && *top + r < t->n; r++) {
        columns(line, sizeof line, t->columns, &t->rows[*top + r]);
        draw_list_row(r, *top + r, *top + r == *cur, line, cols, fit, sizeof fit);
    }
    if (!t && flashrom_missing) {
        /* TRANSLATORS: P is the key; keep it. */
        screen_text(2, 3 + NSPI_ROWS + 1, _("flashrom is not installed. Press P to install flashrom with locachy-pkg."),
                    ERROR, BG);
    }
    static const char *const spi_lbls[NSPI_ROWS] = {
        N_("Programmer (-p)"), N_("Chip model (-c)"), N_("Target region"),
        N_("Last probed chip"), N_("Backup directory"),
    };
    for (int r = 0; !t && r < list_h && *top + r < NSPI_ROWS; r++) {
        int i = *top + r;
        char val[256], c1[128];
        spi_value(i, val, sizeof val);
        snprintf(line, sizeof line, " %s %.240s", ui_pad(c1, sizeof c1, _(spi_lbls[i]), 24), val);
        draw_list_row(r, i, i == *cur, line, cols, fit, sizeof fit);
        if (val[0] == '<') {
            int x = 2 + ui_cells(c1), width = ui_cells(val), left = width / 2;
            int visible = ui_cells(fit) - x - (strcmp(fit, line) != 0); /* the ellipsis is not a control */
            if (width > visible) width = visible;
            ui_hit(x, 3 + r, left < width ? left : width, 1, HIT_SPI + 2 * i);
            ui_hit(x + left, 3 + r, width - left, 1, HIT_SPI + 2 * i + 1);
        }
    }

    log_max_scroll = 0;
    int log_top = 3 + list_h;
    if (log_h > rows - 3 - log_top) log_h = rows - 3 - log_top;
    if (log_h > 0) draw_log_pane(log_top, log_h);

    /* Notice / confirmation row (rows - 3) and buttons (rows - 2, rows - 1) */
    screen_fill(0, rows - 3, cols, 3, BG);
    screen_text(1, rows - 3, notice, confirming || notice_err ? ERROR : ACCENT_TEXT, BG);

    /* TRANSLATORS: Y and N are the confirmation keys; keep them. */
    static const struct fw_btn
        b_conf[]   = { { N_("Y: confirm"), 'y' }, { N_("N: cancel"), 'n' }, { NULL, 0 } },
        b_rels[]   = { { N_("Enter: install release"), '\n' }, { N_("l: output"), 'l' }, { N_("Esc: back to devices"), 27 }, { NULL, 0 } },
        b_fwupd[]  = { { N_("Enter: releases"), '\n' }, { N_("r: refresh LVFS"), 'r' }, { N_("u: update all"), 'u' },
                       { N_("i: install .cab"), 'i' }, { N_("v: verify"), 'v' }, { N_("k: unlock"), 'k' }, { N_("l: output"), 'l' }, { NULL, 0 } },
        b_fwmiss[] = { { N_("P: install fwupd"), 'P' }, { N_("l: output"), 'l' }, { NULL, 0 } },
        b_bios[]   = { { N_("Enter: choose value"), '\n' }, { N_("r: reload"), 'r' }, { N_("l: output"), 'l' }, { NULL, 0 } },
        b_spi[]    = { { N_("p: probe chip"), 'p' }, { N_("b: 3x backup"), 'b' }, { N_("v: verify file"), 'v' },
                       { N_("w: write image"), 'w' }, { N_("c: custom -p"), 'c' }, { N_("l: output"), 'l' }, { NULL, 0 } },
        b_spimiss[]= { { N_("P: install flashrom"), 'P' }, { N_("l: output"), 'l' }, { NULL, 0 } };
    const char *hint = NULL;
    if (confirming != CONF_NONE) {
        draw_btn_list(1, rows - 2, b_conf);
        /* TRANSLATORS: N, Esc and Enter are key names; keep them. */
        screen_text(1, rows - 1, _("Flashing firmware is irreversible; N, Esc or Enter cancels."), FG, BG);
    } else if (t == &rels) {
        draw_btn_list(1, rows - 2, b_rels);
        hint = _("Tab: switch page   Up/Down: select release");
    } else if (t == &devs) {
        draw_btn_list(1, rows - 2, fwupd_missing ? b_fwmiss : b_fwupd);
        hint = _("Tab: BIOS Settings / SPI Flash");
    } else if (t == &battrs) {
        draw_btn_list(1, rows - 2, b_bios);
        hint = _("Left/Right: cycle option   Tab: switch page");
    } else {
        draw_btn_list(1, rows - 2, flashrom_missing ? b_spimiss : b_spi);
        hint = _("Left/Right/Enter: configure programmer & region   Tab: switch page");
    }
    if (hint) { /* The last row: quit and help, then what the page's other keys do. */
        /* TRANSLATORS: Ctrl+Q and F1 are key names; keep them. */
        int c = ui_button(1, rows - 1, _("Ctrl+Q: quit"), HIT_KEY + MODS(KEYS_CTRL) + ('q' & 0x1F));
        c = ui_button(c, rows - 1, _("F1: help"), HIT_KEY + K_F1);
        screen_text(c, rows - 1, hint, DIM, BG);
    }
    screen_flush();
}

/* Left/Right (step) cycle a setting's allowed values, Enter chooses one in a
 * menu or types it; locachy-firmware bios-set changes it. */
static void change_bios_attr(int idx, int step)
{
    if (idx < 0 || idx >= battrs.n) return;
    char value[128] = "", copy[256], name[256], out[512], err[256], q[160], label[128];
    const char *opts[33];
    int n = 0, at = -1;
    snprintf(name, sizeof name, "%s", battrs.rows[idx][BIOS_NAME]); /* load_bios rewrites the rows */
    snprintf(copy, sizeof copy, "%s", battrs.rows[idx][BIOS_POSSIBLE]);
    for (char *tok = strchr(copy, ';') ? strtok(copy, ";") : NULL; tok && n < 32; tok = strtok(NULL, ";")) {
        if (strcmp(tok, battrs.rows[idx][BIOS_CURRENT]) == 0) at = n;
        opts[n++] = tok;
    }
    opts[n] = NULL;
    if (n && step) {
        snprintf(value, sizeof value, "%s", opts[at < 0 ? 0 : (at + (step > 0 ? 1 : n - 1)) % n]);
    } else if (n) {
        int ch = ui_menu(2 + ui_cells(ui_pad(label, sizeof label, name, 34)), 3 + idx - top_row[PAGE_BIOS], opts);
        if (ch < 0) return;
        snprintf(value, sizeof value, "%s", opts[ch]);
    } else if (!step) {
        const char *current = battrs.rows[idx][BIOS_CURRENT];
        snprintf(value, sizeof value, "%s", strcmp(current, "-") == 0 ? "" : current);
        snprintf(q, sizeof q, _("Set %.80s to:"), name);
        if (!prompt_text(q, value, sizeof value)) return;
    } else {
        return;
    }
    char *const argv[] = { FW_HELPER, "bios-set", name, value, NULL };
    int rc = run_capture(argv, out, sizeof out, err, sizeof err);
    out[strcspn(out, "\r\n")] = '\0';
    load_bios();
    if (rc == 0) {
        say_notice(0, "%s", out[0] ? out : _("BIOS setting updated."));
    } else {
        /* TRANSLATORS: the first %s is a firmware setting's name, the second the reason. */
        say_notice(1, _("Could not change %s: %s"), name, err);
    }
}

/* The answer key gives the question asked: 1 yes (y), 0 no (n, Esc, Enter),
 * -1 none (any other key, Alt+y, home's key): the question waits. */
static int confirm_answer(int key, int mods)
{
    int plain = !(mods & (KEYS_CTRL | KEYS_ALT | KEYS_META));
    if (plain && (key == 'y' || key == 'Y')) return 1;
    if (key_action(key, mods) == ACT_CANCEL || (plain && (key == 'n' || key == 'N' || key == '\n'))) return 0;
    return -1;
}

/* An SPI operation op as a job: the programmer, arg, the chip and the target
 * regions or (a full chip) the size the image must have. */
static void start_spi_job(const char *label, const char *op, const char *arg, int want_regions, long long exp_size)
{
    if (nprogs == 0) {
        say_notice(1, "%s", _(probe_failed));
        return;
    }
    const char *regs = want_regions ? cur_region()->spec : "", *args[10];
    char size[32];
    int n = 0;
    args[n++] = progs[cur_prog].spec;
    if (arg) args[n++] = arg;
    if (spi_chip[0]) { args[n++] = "--chip"; args[n++] = spi_chip; }
    if (regs[0])     { args[n++] = "--regions"; args[n++] = regs; }
    if (exp_size > 0 && !regs[0]) {
        snprintf(size, sizeof size, "%lld", exp_size);
        args[n++] = "--expected-size";
        args[n++] = size;
    }
    args[n] = NULL;
    start_job(label, op, args);
}

static void reset_probed_chip(void)
{
    detected_chip[0] = detected_ifd[0] = '\0';
    detected_bytes = 0;
    rebuild_region_opts();
}

static void confirm_action(int yes)
{
    int which = confirming, r = sel[LIST_RELEASES], d = sel[PAGE_FWUPD];
    confirming = CONF_NONE;
    if (!yes) {
        say_notice(0, _("Cancelled; nothing written."));
    } else if (which == CONF_UPDATE_ALL) {
        start_fwupd_job(_("fwupd update all"), "update", NULL, NULL);
    } else if (which == CONF_INSTALL_REL && rel_dev_idx < devs.n && r < rels.n) {
        char label[128];
        snprintf(label, sizeof label, "fwupd %s %s", rels.rows[r][REL_KIND], rels.rows[r][REL_VERSION]);
        start_fwupd_job(label, "install-release", devs.rows[rel_dev_idx][DEV_ID],
                        rels.rows[r][REL_URI][0] ? rels.rows[r][REL_URI] : rels.rows[r][REL_KIND]);
    } else if (which == CONF_LOCAL_CAB && pending_path[0]) {
        start_fwupd_job(_("fwupd local-install"), "local-install", pending_path, NULL);
    } else if (which == CONF_UNLOCK_DEV && d < devs.n) {
        start_fwupd_job(_("fwupd unlock"), "unlock", devs.rows[d][DEV_ID], NULL);
    } else if (which == CONF_SPI_WRITE && pending_path[0]) {
        start_spi_job(_("SPI write & verify"), "spi-write", pending_path, 1, detected_bytes);
    }
}

/* A pointer event as a key (a button's, with its modifiers in *mods), -1 to
 * redraw, 0 for nothing. */
static int pointer_to_key(int *mods)
{
    const struct pointer_event *e = pointer_last();
    *mods = 0;
    if (e->cancelled) return 0;
    int *cur = cur_sel(), cnt = list_table() ? list_table()->n : NSPI_ROWS, id = ui_hit_at(e->col, e->row);
    if (e->wheel && id == HIT_LOG) {
        int prev = log_scroll;
        log_scroll += 3 * e->wheel;
        if (log_scroll > log_max_scroll) log_scroll = log_max_scroll;
        if (log_scroll < 0) log_scroll = 0;
        return log_scroll != prev ? -1 : 0;
    }
    if (e->wheel && confirming == CONF_NONE) {
        *cur -= e->wheel;
        cur_sel();
        return -1;
    }
    if (!e->pressed || e->button != BTN_LEFT) return 0;
    if (id >= HIT_KEY) {
        *mods = (id - HIT_KEY) >> 16;
        return (id - HIT_KEY) & 0xFFFF;
    }
    if (confirming != CONF_NONE) return 0;
    if (id >= HIT_TAB && id - HIT_TAB < NPAGES) {
        page = id - HIT_TAB;
        in_releases = 0;
        return -1;
    }
    if (page == PAGE_SPI && id >= HIT_SPI && id - HIT_SPI < 2 * NSPI_ROWS) {
        *cur = (id - HIT_SPI) / 2;
        return (id - HIT_SPI) % 2 ? K_RIGHT : K_LEFT;
    }
    if (id >= HIT_ROW && id - HIT_ROW < cnt) {
        *cur = id - HIT_ROW;
        return e->clicks == 2 ? '\n' : -1;
    }
    return 0;
}

/* A key of the Devices page (or a device's releases): 1 if it was one. */
static int fwupd_key(int key, int cur)
{
    char hm[256] = "", drs[256] = "", chosen[PATH_MAX];
    if (key == 'P' && fwupd_missing) {
        start_job(_("Install fwupd"), "pkg-install", (const char *const[]){ "fwupd", NULL });
    } else if (fwupd_missing) {
        return 0;
    } else if (key == 'r') {
        start_fwupd_job(_("Refresh LVFS metadata"), "refresh", NULL, NULL);
    } else if (in_releases && key == '\n' && rels.n > 0) {
        confirming = CONF_INSTALL_REL;
        say_notice(1, _("Y/N: %s %.60s to version %s?"),
                   rels.rows[cur][REL_KIND], devs.rows[rel_dev_idx][DEV_NAME], rels.rows[cur][REL_VERSION]);
    } else if (in_releases) {
        return 0;
    } else if (key == 'u') {
        confirming = CONF_UPDATE_ALL;
        say_notice(1, "%s", _("Y/N: Apply all pending LVFS firmware updates?"));
    } else if (key == 'i') {
        open_user_dirs(hm, sizeof hm, drs, sizeof drs);
        if (pick_file(hm[0] ? hm : "/root", "", _("Choose a .cab firmware archive (Enter):"), chosen, sizeof chosen)) {
            snprintf(pending_path, sizeof pending_path, "%s", chosen);
            confirming = CONF_LOCAL_CAB;
            say_notice(1, _("Y/N: Install firmware archive %.180s?"), chosen);
        }
    } else if (devs.n == 0) {
        return 0;
    } else if (key == 'v') {
        start_fwupd_job(_("fwupd verify"), "verify", devs.rows[cur][DEV_ID], NULL);
    } else if (key == 'k') {
        confirming = CONF_UNLOCK_DEV;
        say_notice(1, _("Y/N: Unlock device %.80s for firmware updates?"), devs.rows[cur][DEV_NAME]);
    } else if (key == '\n') {
        load_releases(rel_dev_idx = cur);
        in_releases = 1;
    } else {
        return 0;
    }
    return 1;
}

/* A key of the SPI Flash page: 1 if it was one. */
static int spi_key(int key, int cur)
{
    char chosen[PATH_MAX], reg[64];
    struct stat st;
    int lr = key == K_LEFT || key == K_RIGHT;
    if (key == 'P' && flashrom_missing) {
        start_job(_("Install flashrom"), "pkg-install", (const char *const[]){ "flashrom", NULL });
    } else if ((lr || key == '\n') && cur == SPI_ROW_PROG) {
        if (nprogs == 0) say_notice(1, "%s", _(probe_failed));
        int next = nprogs ? (cur_prog + (key == K_LEFT ? nprogs - 1 : 1)) % nprogs : cur_prog;
        if (next != cur_prog) { cur_prog = next; reset_probed_chip(); }
    } else if (key == 'c') {
        char spec[96] = "";
        if (nprogs > 0) snprintf(spec, sizeof spec, "%s", progs[cur_prog].spec);
        if (prompt_text(_("Custom flashrom -p programmer:"), spec, sizeof spec) && spec[0]) {
            if (nprogs == 0) {
                cur_prog = 0;
                nprogs = 1;
            }
            progs[cur_prog] = (struct spi_prog){ "", "custom", 0 };
            snprintf(progs[cur_prog].spec, sizeof progs[cur_prog].spec, "%s", spec);
            reset_probed_chip();
        }
    } else if (key == '\n' && cur == SPI_ROW_CHIP) {
        prompt_text(_("Chip name (-c, empty for auto):"), spi_chip, sizeof spi_chip);
    } else if (lr && cur == SPI_ROW_REGIONS) {
        if (nregion_opts > 1) cur_region_opt = (cur_region_opt + (key == K_LEFT ? nregion_opts - 1 : 1)) % nregion_opts;
    } else if (key == '\n' && cur == SPI_ROW_REGIONS) {
        snprintf(reg, sizeof reg, "%s", cur_region()->spec);
        if (prompt_text(_("Target region(s) (comma-separated, empty for full chip):"), reg, sizeof reg)) {
            trim_ws(reg);
            snprintf(custom_region, sizeof custom_region, "%s", reg);
            rebuild_region_opts();
            for (int i = 0; i < nregion_opts; i++) {
                if (strcmp(region_opts[i].spec, reg) == 0) cur_region_opt = i;
            }
        }
    } else if (key == '\n' && cur == SPI_ROW_BACKUP_DIR) {
        if (pick_file(backup_dir, "inode/directory", _("Choose backup folder (o on folder):"), chosen, sizeof chosen)) {
            snprintf(backup_dir, sizeof backup_dir, "%s", chosen);
        }
    } else if (flashrom_missing) {
        return 0;
    } else if (key == 'p') {
        start_spi_job(_("SPI probe"), "spi-probe", NULL, 0, 0);
    } else if (key == 'b') {
        start_spi_job(_("SPI 3x verified backup"), "spi-backup", backup_dir, 1, 0);
    } else if ((key == 'v' || key == 'w') && nprogs == 0) {
        say_notice(1, "%s", _(probe_failed));
    } else if ((key == 'v' || key == 'w') &&
               pick_file(backup_dir, "", _("Choose ROM/BIN image (Enter):"), chosen, sizeof chosen)) {
        if (key == 'v') {
            start_spi_job(_("SPI verify"), "spi-verify", chosen, 1, 0);
        } else if (stat(chosen, &st) < 0 || st.st_size <= 0) {
            say_notice(1, _("Cannot read %s."), chosen);
        } else if (!cur_region()->spec[0] && detected_bytes > 0 && (long long)st.st_size != detected_bytes) {
            say_notice(1, _("Refused: image is %lld B, but probed chip is %lld B."), (long long)st.st_size, detected_bytes);
        } else {
            snprintf(pending_path, sizeof pending_path, "%s", chosen);
            confirming = CONF_SPI_WRITE;
            say_notice(1, _("Y/N: Write %.100s (%lld KiB) to %s [%s]?"), chosen, (long long)st.st_size / 1024,
                       progs[cur_prog].spec, cur_region()->label);
        }
    } else {
        return key == 'v' || key == 'w';
    }
    return 1;
}

int main(int argc, char **argv)
{
    tty_backend_maybe_sudo(argc, argv);
    load_all();
    screen_open(BASE_FONT);
    keys_open();
    if (!notice[0]) {
        say_notice(0, "%s", _("Tab switches between fwupd Devices, BIOS Settings and SPI Flash (flashrom)."));
    }
    find_job();
    last_job_check = time(NULL);
    draw();

    for (;;) {
        if (quit_asked) {
            return 0; /* Ctrl+Q or the window's close, read in a question or the file chooser */
        }
        int key = key_poll_timeout(-1, job_id > 0 ? 300 : -1), mods = keys_modifiers(), job_changed = 0;
        if (key == 0 || key == K_SHOWN || time(NULL) != last_job_check) {
            int had_job = job_id;
            check_job();
            job_changed = had_job != job_id;
        }
        if (key == K_SHOWN && confirming == CONF_NONE) {
            load_all(); /* a question stays, on what it was asked about */
        }
        if (key == K_POINTER) key = pointer_to_key(&mods);
        if (key == K_SHOWN || key == K_REPAINT || key < 0 || (key == 0 && (job_id > 0 || job_changed))) {
            draw();
            continue;
        }
        if (key == 0) continue;
        int act = key_list_action(key, mods), redraw = job_changed;
        if (act == ACT_QUIT) {
            return 0; /* its jobs go on (locachy-jobs); a question not answered writes nothing */
        }
        int *cur = cur_sel();
        if (act == ACT_HELP) {
            if (ui_help(_("Firmware keys"), firmware_keys) == ACT_QUIT) return 0;
            redraw = 1;
        } else if (confirming != CONF_NONE) {
            int yes = confirm_answer(key, mods);
            if (yes >= 0) confirm_action(yes);
            redraw |= yes >= 0;
        } else if (act == ACT_NEXT_FIELD || act == ACT_PREV_FIELD) {
            in_releases = 0;
            page = (page + (act == ACT_PREV_FIELD ? NPAGES - 1 : 1)) % NPAGES;
            redraw = 1;
        } else if (act == ACT_CANCEL || act == ACT_UP || act == ACT_BACK || key == '\b') {
            redraw |= in_releases; /* from the releases back to the devices; elsewhere nothing */
            in_releases = 0;
        } else if (mods & (KEYS_ALT | KEYS_META)) {
            /* a key's command is the key's alone, not with Alt or Super */
        } else if (key == 'l') {
            show_log = !show_log;
            redraw = 1;
        } else if (key == K_UP || key == K_DOWN || key == K_PGUP || key == K_PGDN || key == K_BOL || key == K_EOL) {
            int prev = *cur, step = key == K_PGUP || key == K_PGDN ? 8 : 1;
            *cur = key == K_BOL ? 0 : key == K_EOL ? INT_MAX - 8 : *cur + (key == K_UP || key == K_PGUP ? -step : step);
            redraw |= *cur_sel() != prev;
        } else if (page == PAGE_FWUPD) {
            redraw |= fwupd_key(key, *cur);
        } else if (page == PAGE_BIOS && key == 'r') {
            load_bios();
            if (battrs.error[0]) say_notice(1, _("BIOS settings not read: %s"), battrs.error);
            else say_notice(0, "%s", _("BIOS settings reloaded."));
            redraw = 1;
        } else if (page == PAGE_BIOS && battrs.n > 0 && (key == '\n' || key == K_LEFT || key == K_RIGHT)) {
            change_bios_attr(*cur, key == K_LEFT ? -1 : key == K_RIGHT ? 1 : 0);
            redraw = 1;
        } else if (page == PAGE_SPI) {
            redraw |= spi_key(key, *cur);
        }
        if (redraw) draw();
    }
}
