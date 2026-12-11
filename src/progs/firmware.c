/*
 * firmware: system firmware, device updates, BIOS settings, SPI flash and
 * machine firmware. Four pages (Devices / BIOS Settings / SPI Flash / Machine
 * Firmware), backed by ui_app_run(), ui_pane, ui_prompt_line(),
 * ui_ask_buttons_run() and jobs_watch_step(). Long operations run as system
 * jobs (locachy-jobs, tools/JOBS.md) and continue if this program closes or is
 * frozen; reopened, firmware reattaches to its active job.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base.h"
#include "exec.h"
#include "files.h"
#include "jobs.h"
#include "textsel.h"
#include "tty-backend.h"
#include "ui-app.h"

#define FG          theme_rgb(THEME_FG, 0xD0D0D0)
#define BG          theme_rgb(THEME_BG, 0x101820)
#define ACCENT      theme_rgb(THEME_ACCENT, 0x80C0FF)
#define ACCENT_TEXT theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF)
#define ON_ACCENT   theme_rgb(THEME_ON_ACCENT, 0x101820)
#define DIM         theme_rgb(THEME_DIM, 0x808890)
#define ERROR       theme_rgb(THEME_ERROR, 0xFF9090)
#define BAR_BG      theme_rgb(THEME_SURFACE, 0x1C2836)

#ifndef FW_HELPER
#define FW_HELPER     "/usr/local/bin/locachy-firmware"
#define PKG_HELPER    "/usr/local/bin/locachy-pkg"
#define FWUPD_PATH    "/usr/bin/fwupdmgr"
#define FLASHROM_PATH "/usr/bin/flashrom"
#endif

#define MAX_DEVICES        128
#define MAX_RELEASES       64
#define MAX_BIOS_ATTR      256
#define MAX_PROGS          64
#define MAX_REGION_OPTIONS 16
#define HIT_SPI            UI_APP_HIT_USER /* + 2*row, +1 for Right */
#define HIT_MDEV           (HIT_SPI + 2 * NSPI_ROWS) /* + 2*row, +1 for Right */

enum { PAGE_FWUPD, PAGE_BIOS, PAGE_SPI, PAGE_MACHINE, NPAGES, LIST_RELEASES = NPAGES };
enum { SPI_ROW_PROG, SPI_ROW_CHIP, SPI_ROW_REGIONS, SPI_ROW_DETECTED, SPI_ROW_BACKUP_DIR, NSPI_ROWS };
enum { DEV_ID, DEV_NAME, DEV_VENDOR, DEV_VERSION, DEV_UPDATE, DEV_FLAGS };
enum { REL_VERSION, REL_KIND, REL_REMOTE, REL_URI, REL_NOTES };
enum { BIOS_NAME, BIOS_CURRENT, BIOS_POSSIBLE, BIOS_TYPE };
enum { MDEV_PKG, MDEV_DESC, MDEV_REC, MDEV_VARS, MDEV_STATE, MDEV_NOTE };
#define NFIELDS 6
typedef char fw_row[NFIELDS][256];

struct column { const char *title; int field, width, bracket; };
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
static const struct column mdev_cols[] = {
    { N_("Device"), MDEV_DESC, 34, 0 }, { N_("Recommended"), MDEV_REC, 14, 0 },
    { N_("Variant"), MDEV_VARS, 16, 0 }, { N_("Status"), MDEV_STATE, 0, 0 }, { NULL, 0, -1, 0 },
};

struct fw_table { fw_row *rows; int max, min, n; const struct column *columns; char error[256]; };
static fw_row dev_rows[MAX_DEVICES], rel_rows[MAX_RELEASES], bios_rows[MAX_BIOS_ATTR], mdev_rows[MAX_DEVICES];
static struct fw_table devs = { dev_rows, MAX_DEVICES, 6, 0, dev_cols, "" };
static struct fw_table rels = { rel_rows, MAX_RELEASES, 3, 0, rel_cols, "" };
static struct fw_table battrs = { bios_rows, MAX_BIOS_ATTR, 4, 0, bios_cols, "" };
static struct fw_table mdevs = { mdev_rows, MAX_DEVICES, 6, 0, mdev_cols, "" };
static char mdev_var[MAX_DEVICES][64];
static int fwupd_missing, in_releases, rel_dev_idx, flashrom_missing, spi_probe_err;

struct spi_prog { char spec[96], label[96]; int detected; };
static struct spi_prog progs[MAX_PROGS];
static int nprogs, cur_prog;
static char spi_chip[96], custom_region[64], detected_chip[128], detected_ifd[64], backup_dir[PATH_MAX];
static long long detected_bytes;
static const char probe_failed[] = N_("Failed to probe SPI programmers.");

struct spi_region_opt { char spec[64], label[96]; };
static struct spi_region_opt region_opts[MAX_REGION_OPTIONS];
static int nregion_opts, cur_region_opt;

static int page, sel[NPAGES + 1], top_row[NPAGES + 1], show_log = 1, quit_asked, notice_err;
static struct jobs_watch job_watch;
static char job_label[128], job_kind[24], job_log[512], pane_hdr[256], notice[320];
static struct ui_log output_log;
static struct ui_pane log_pane = { .hit = -1, .put = textsel_put };
static struct ui_app fw_app;

static const struct ui_help_line firmware_keys[] = {
    { "Ctrl+Tab, Ctrl+Shift+Tab", N_("Next or previous page: Devices, BIOS Settings, SPI Flash, Machine Firmware") },
    { "Tab, Shift+Tab", N_("Switch focus between list and output pane") },
    { "Up, Down, PgUp, PgDn", N_("Choose a line or scroll output") },
    { "Enter", N_("A device's releases; install the release; change the setting") },
    { "Esc, q", N_("From the releases back to the devices") },
    { "r", N_("Refresh LVFS metadata; BIOS Settings / Machine Firmware: reload") },
    { "u, i, v, k", N_("Update all; install .cab; verify; unlock device") },
    { "P", N_("Install fwupd or flashrom") },
    { "Left, Right", N_("Change the setting, option or variant") },
    { "p, b, v, w, c", N_("SPI Flash: probe; 3x backup; verify; write; custom -p") },
    { "i, c, Enter, w", N_("Machine Firmware: i: import stock .bin; c: check device; Left/Right: variant; Enter/w: flash") },
    { "l", N_("Show or hide the output pane") },
    { "y, n", N_("A question: y yes; n, Esc or Enter no") },
    { NULL, NULL },
};

/* Each list's table by its list_index(); the SPI page's rows are fixed. */
static struct fw_table *const list_tables[NPAGES + 1] = {
    [PAGE_FWUPD] = &devs, [PAGE_BIOS] = &battrs, [PAGE_SPI] = NULL,
    [PAGE_MACHINE] = &mdevs, [LIST_RELEASES] = &rels,
};

/* The list on the screen: a page's, or the releases' of a device; its slot in
 * sel[], top_row[] and list_tables[]. */
static int list_index(void) { return page == PAGE_FWUPD && in_releases ? LIST_RELEASES : page; }

static const char *row_note(char *title, size_t tsize)
{
    if (job_watch.id) return NULL;
    int li = list_index();
    if (li == LIST_RELEASES && rels.n > 0 && sel[LIST_RELEASES] < rels.n &&
        rels.rows[sel[LIST_RELEASES]][REL_NOTES][0]) {
        if (title) snprintf(title, tsize, _("Release %s notes"), rels.rows[sel[LIST_RELEASES]][REL_VERSION]);
        return rels.rows[sel[LIST_RELEASES]][REL_NOTES];
    }
    if (li == PAGE_MACHINE && mdevs.n > 0 && sel[PAGE_MACHINE] < mdevs.n &&
        mdevs.rows[sel[PAGE_MACHINE]][MDEV_NOTE][0]) {
        if (title) snprintf(title, tsize, _("Notes: %.200s"), mdevs.rows[sel[PAGE_MACHINE]][MDEV_PKG]);
        return mdevs.rows[sel[PAGE_MACHINE]][MDEV_NOTE];
    }
    return NULL;
}

__attribute__((format(printf, 2, 3)))
static void say_notice(int err, const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); vsnprintf(notice, sizeof notice, fmt, ap); va_end(ap);
    notice_err = err;
}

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
    for (int i = 0; i < nregion_opts; i++) if (strcmp(region_opts[i].spec, spec) == 0) return;
    if (nregion_opts >= MAX_REGION_OPTIONS) return;
    snprintf(region_opts[nregion_opts].spec, sizeof region_opts[0].spec, "%s", spec);
    snprintf(region_opts[nregion_opts++].label, sizeof region_opts[0].label, "%s", label);
}

/* The target regions offered: the full chip, the probed IFD regions (all of
 * them, and each alone), and the one typed. */
static void rebuild_region_opts(int reset_chip)
{
    if (reset_chip) { detected_chip[0] = detected_ifd[0] = '\0'; detected_bytes = 0; }
    static const char *const ifd_names[][2] = {
        { "bios", N_("IFD: bios region only") }, { "fd", N_("IFD: flash descriptor (fd) only") },
        { "gbe", N_("IFD: Ethernet NVM (gbe) only") }, { "me", N_("IFD: Management Engine (me) only") },
    };
    char prev[64] = "", copy[64], *toks[MAX_REGION_OPTIONS], *save = NULL, lbl[96];
    int ntoks = 0;
    if (cur_region_opt >= 0 && cur_region_opt < nregion_opts)
        snprintf(prev, sizeof prev, "%s", region_opts[cur_region_opt].spec);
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
        for (size_t k = 0; k < sizeof ifd_names / sizeof ifd_names[0]; k++)
            if (strcmp(toks[i], ifd_names[k][0]) == 0) snprintf(lbl, sizeof lbl, "%s", _(ifd_names[k][1]));
        add_region_opt(toks[i], lbl);
    }
    if (custom_region[0]) { snprintf(lbl, sizeof lbl, _("custom: %.63s"), custom_region); add_region_opt(custom_region, lbl); }
    for (int i = 0; i < nregion_opts; i++) if (strcmp(region_opts[i].spec, prev) == 0) cur_region_opt = i;
}

static const struct spi_region_opt *cur_region(void)
{
    if (nregion_opts == 0) rebuild_region_opts(0);
    return &region_opts[cur_region_opt > 0 && cur_region_opt < nregion_opts ? cur_region_opt : 0];
}

static int run_capture(char *const argv[], char *buf, size_t size, char *err, size_t errsize)
{
    static char errors[64 * 1024];
    int rc = base_run_io(argv, NULL, 0, buf, size, errsize ? errors : NULL, errsize ? sizeof errors : 0, 0, BASE_RUN_ERR_TAIL);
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

static int load_table(struct fw_table *t, char *const argv[])
{
    static char buf[65536];
    char *cur = buf, *f[NFIELDS];
    int nf, rc = run_capture(argv, buf, sizeof buf, t->error, sizeof t->error);
    t->n = 0;
    while (rc == 0 && t->n < t->max && (nf = base_tsv_next(&cur, f, NFIELDS)) > 0) {
        if (nf < t->min || !f[0][0]) continue;
        for (int i = 0; i < NFIELDS; i++) snprintf(t->rows[t->n][i], sizeof t->rows[0][0], "%s", i < nf ? f[i] : "");
        t->n++;
    }
    if (rc == 0 && t->error[0]) say_notice(1, "%s", t->error);
    if (rc == 0) t->error[0] = '\0';
    return rc;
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

static int mdev_parse_vars(const char *vars_str, char copy[256], char *toks[32])
{
    int n = 0;
    char *save = NULL;
    snprintf(copy, 256, "%s", vars_str);
    for (char *t = strtok_r(copy, ";", &save); t && n < 32; t = strtok_r(NULL, ";", &save)) {
        trim_ws(t);
        if (*t) toks[n++] = t;
    }
    return n;
}

static void load_mdevs(void)
{
    char prev_pkg[MAX_DEVICES][256], prev_var[MAX_DEVICES][64];
    int prev_n = mdevs.n;
    for (int i = 0; i < prev_n; i++) {
        snprintf(prev_pkg[i], sizeof prev_pkg[0], "%s", mdevs.rows[i][MDEV_PKG]);
        snprintf(prev_var[i], sizeof prev_var[0], "%s", mdev_var[i]);
    }
    char *const argv[] = { FW_HELPER, "device-list", NULL };
    load_table(&mdevs, argv);
    for (int i = 0; i < mdevs.n; i++) {
        char copy[256], *toks[32], want[64] = "";
        int n = mdev_parse_vars(mdevs.rows[i][MDEV_VARS], copy, toks);
        for (int p = 0; p < prev_n; p++) {
            if (strcmp(prev_pkg[p], mdevs.rows[i][MDEV_PKG]) == 0) {
                snprintf(want, sizeof want, "%s", prev_var[p]);
                break;
            }
        }
        const char *chosen = NULL;
        for (int k = 0; want[0] && k < n; k++)
            if (strcmp(toks[k], want) == 0) chosen = toks[k];
        if (!chosen) {
            const char *rec = mdevs.rows[i][MDEV_REC];
            for (int k = 0; rec[0] && strcmp(rec, "-") != 0 && k < n; k++)
                if (strcmp(toks[k], rec) == 0) chosen = toks[k];
        }
        if (!chosen && n > 0) chosen = toks[0];
        snprintf(mdev_var[i], sizeof mdev_var[0], "%s", chosen ? chosen : "");
    }
}

static void load_all(void)
{
    char *const dev_argv[] = { FW_HELPER, "fwupd-devices", NULL };
    char *const bios_argv[] = { FW_HELPER, "bios-list", NULL };
    char *const spi_argv[] = { FW_HELPER, "spi-programmers", NULL };
    devs.n = 0;
    fwupd_missing = access(FWUPD_PATH, X_OK) != 0 || load_table(&devs, dev_argv) == 10;
    if (fwupd_missing) devs.error[0] = '\0';
    load_table(&battrs, bios_argv);
    load_mdevs();

    struct spi_prog custom = { "", "", 0 };
    if (cur_prog >= 0 && cur_prog < nprogs && strcmp(progs[cur_prog].label, "custom") == 0) custom = progs[cur_prog];
    nprogs = spi_probe_err = 0;
    flashrom_missing = access(FLASHROM_PATH, X_OK) != 0;
    static char buf[16384];
    char err[256], *cur = buf, *f[3];
    int rc = run_capture(spi_argv, buf, sizeof buf, err, sizeof err);
    while (nprogs < MAX_PROGS - 1 && base_tsv_next(&cur, f, 3) >= 3) {
        if (!f[0][0]) continue;
        struct spi_prog *p = &progs[nprogs++];
        snprintf(p->spec, sizeof p->spec, "%s", f[0]);
        p->detected = atoi(f[1]) != 0;
        snprintf(p->label, sizeof p->label, "%s", f[2]);
    }
    if (rc != 0 && err[0]) say_notice(1, "%s", err);
    if (custom.spec[0]) {
        for (cur_prog = 0; cur_prog < nprogs && strcmp(progs[cur_prog].spec, custom.spec) != 0; cur_prog++) {}
        if (cur_prog == nprogs) progs[nprogs++] = custom;
    }
    spi_probe_err = rc != 0 || nprogs == 0;
    if (nprogs == 0) { cur_prog = 0; say_notice(1, "%s", _(probe_failed)); }
    else if (rc == 0 && notice_err && strcmp(notice, _(probe_failed)) == 0) { notice[0] = '\0'; notice_err = 0; }
    if (cur_prog >= nprogs) cur_prog = 0;
    rebuild_region_opts(0);
    if (!backup_dir[0]) {
        char hm[256] = "", drs[256] = "";
        open_user_dirs(hm, sizeof hm, drs, sizeof drs);
        snprintf(backup_dir, sizeof backup_dir, "%.240s/Firmware", hm[0] ? hm : "/root");
    }
}

static void start_job(const char *label, const char *kind, const char *const args[])
{
    int id = 0, position = 0;
    char why[256] = "";
    if (job_watch.id > 0) { say_notice(1, _("Wait: %s is still running."), job_label); return; }
    if (jobs_submit(kind, args, &id, &position, why, sizeof why) < 0) { say_notice(1, _("Cannot start %s: %s"), label, why); return; }
    job_watch.id = id;
    job_watch.next = 0;
    snprintf(job_kind, sizeof job_kind, "%s", kind);
    snprintf(job_label, sizeof job_label, "%s", label);
    jobs_log_path(id, job_log, sizeof job_log);
    ui_log_reset(&output_log);
    log_pane.top = INT_MAX;
    show_log = 1;
    say_notice(0, position ? _("%s: queued (%d before it); it goes on if firmware closes; home lists it.") :
               _("%s: running; it goes on if firmware closes; home lists it."), label, position);
}

static void start_fwupd_job(const char *label, const char *action, const char *a1, const char *a2)
{
    char kind[32];
    const char *args[] = { a1, a2, NULL };
    snprintf(kind, sizeof kind, "fw-%s", action);
    start_job(label, kind, args);
}

static int check_job(double now)
{
    struct jobs_watch_event ev;
    job_watch.interval = job_watch.id > 0 ? 0.0 : 1.0;
    if (jobs_watch_step(&job_watch, now, JOBS_WATCH_NEWEST, &ev) <= 0) return 0;
    if (ev.kind == JOBS_WATCH_ATTACH) {
        snprintf(job_kind, sizeof job_kind, "%s", ev.row.kind);
        snprintf(job_label, sizeof job_label, "%.23s %.100s", ev.row.kind, ev.row.args);
        jobs_log_path(ev.row.id, job_log, sizeof job_log);
        say_notice(0, _("%s: %s; its output is below."), job_label, jobs_state_label(ev.row.state));
        return 1;
    }
    if (ev.kind == JOBS_WATCH_END) {
        if (strcmp(job_kind, "spi-probe") == 0) {
            FILE *f = fopen(job_log, "re");
            if (f) {
                char line[512], first[96] = "", *cols[4];
                int nchips = 0;
                detected_chip[0] = detected_ifd[0] = '\0';
                detected_bytes = 0;
                while (fgets(line, sizeof line, f)) {
                    if (strncmp(line, "CHIP\t", 5) != 0 || base_split_tsv(line, cols, 4) < 4 || nchips++) continue;
                    snprintf(first, sizeof first, "%s", cols[1]);
                    detected_bytes = atoll(cols[2]);
                    snprintf(detected_ifd, sizeof detected_ifd, "%s", cols[3]);
                }
                fclose(f);
                if (nchips == 1) snprintf(detected_chip, sizeof detected_chip, "%s (%lld KiB)", first, detected_bytes / 1024);
                else if (nchips > 1) {
                    snprintf(detected_chip, sizeof detected_chip, _("%s (+%d more: set Chip model -c)"), first, nchips - 1);
                    if (!spi_chip[0]) snprintf(spi_chip, sizeof spi_chip, "%s", first);
                }
                rebuild_region_opts(0);
            }
        }
        load_all();
        if (in_releases) load_releases(rel_dev_idx);
        unsigned fl = jobs_state_flags(ev.row.state);
        if (fl & JOBS_STATE_DONE) say_notice(0, _("%s completed."), job_label);
        else if (fl & JOBS_STATE_CANCELLED) say_notice(1, _("%s was stopped from home; check the output pane below."), job_label);
        else say_notice(1, _("%s failed (status %d); check the output pane below."), job_label, ev.row.status);
        return 1;
    }
    return ev.kind != JOBS_WATCH_IDLE;
}

static void help_cb(void *arg) { (void)arg; if (ui_help(_("Firmware keys"), firmware_keys) == ACT_QUIT) quit_asked = 1; }

static int prompt_text(const char *question, char *buf, size_t size)
{
    int r = ui_prompt_line(&(struct ui_prompt){ .title = question, .on_help = help_cb }, buf, size);
    if (r == UI_FORM_QUIT) quit_asked = 1;
    return r == 1;
}

static int confirm_yes(const char *question)
{
    int r = ui_ask_yes_run(&(struct ui_yes_spec){
        .title = _("Confirm firmware write"), .text = question,
        .yes_label = _("Y: confirm"), .no_label = _("N: cancel"),
        .footer = _("Flashing firmware is irreversible; press y to confirm, n or Esc to cancel."),
        .on_help = help_cb, .modal = { .tick_ms = job_watch.id > 0 ? 300 : 0 }, .quit_flag = &quit_asked,
    });
    if (r == 0) say_notice(0, "%s", _("Cancelled; nothing written."));
    return r == 1;
}

static struct ui_kv_row pane_line_cb(int index, char *buf, size_t size, void *arg)
{
    (void)buf; (void)size; (void)arg;
    const char *note = row_note(NULL, 0);
    return note
        ? (struct ui_kv_row){ .value = note, .indent = 1, .right_pad = 1 }
        : (struct ui_kv_row){ .value = ui_log_line(&output_log, (size_t)index, NULL), .indent = 1, .right_pad = 1, .kind = UI_KV_NOTE };
}

static int pick_file(const char *start_dir, const char *type, const char *what, char *out, size_t size)
{
    out[0] = '\0';
    if (files_pick(start_dir, NULL, type, what, out, size)) return 1;
    if (files_close_asked()) quit_asked = 1;
    return 0;
}

static void format_columns(char *line, size_t size, const struct column *c, fw_row *row)
{
    size_t len = 0;
    line[0] = '\0';
    for (; c->width >= 0 && len < size; c++) {
        char val[300], pad[300];
        snprintf(val, sizeof val, row && c->bracket ? "< %s >" : "%s", row ? (*row)[c->field] : _(c->title));
        len += (size_t)snprintf(line + len, size - len, " %s", c->width ? ui_pad(pad, sizeof pad, val, c->width) : val);
    }
}

static const char *tab_label_cb(int i, char *buf, size_t size, void *arg)
{
    (void)buf; (void)size; (void)arg;
    static const char *const names[NPAGES] = {
        N_("Devices (fwupd)"), N_("BIOS Settings"), N_("SPI Flash (flashrom)"), N_("Machine Firmware"),
    };
    return i >= 0 && i < NPAGES ? _(names[i]) : "";
}

static void draw_header_cb(struct ui_rect area, void *arg)
{
    (void)arg;
    char line[512], fit[512], msg[320];
    struct fw_table *t = list_tables[list_index()];
    const char *why = NULL;
    uint32_t why_color = DIM;
    if (t == &devs) {
        format_columns(line, sizeof line, dev_cols, NULL);
        if (fwupd_missing) why = _("fwupd is not installed. Press P to install fwupd with locachy-pkg.");
        else if (t->error[0]) { why_color = ERROR; snprintf(msg, sizeof msg, _("fwupd failed: %s"), t->error); why = msg; }
        else if (!t->n) why = _("No updatable devices reported yet (press r to refresh LVFS metadata).");
    } else if (t == &rels) {
        snprintf(line, sizeof line, _(" Releases for %.50s (current %s) — Esc: back "),
                 devs.rows[rel_dev_idx][DEV_NAME], devs.rows[rel_dev_idx][DEV_VERSION]);
        if (t->error[0]) { why_color = ERROR; snprintf(msg, sizeof msg, _("Releases not read: %s (refresh metadata with r)"), t->error); why = msg; }
        else if (!t->n) why = _("No LVFS releases listed for this device (refresh metadata with r first).");
    } else if (t == &battrs) {
        format_columns(line, sizeof line, bios_cols, NULL);
        if (t->error[0]) { why_color = ERROR; snprintf(msg, sizeof msg, _("BIOS settings not read: %s"), t->error); why = msg; }
        else if (!t->n) why = _("No kernel firmware-attributes exposed on this machine.");
    } else if (t == &mdevs) {
        format_columns(line, sizeof line, mdev_cols, NULL);
        if (t->error[0]) { why_color = ERROR; snprintf(msg, sizeof msg, _("Machine firmware not read: %s"), t->error); why = msg; }
        else if (!t->n) why = _("No peripheral device firmware is declared for this machine profile.");
    } else {
        snprintf(line, sizeof line, "%s", _(" SPI Flash Programmer (flashrom) — always take a 3x verified backup before writing "));
    }
    screen_fill(area.col, area.row, area.cols, 1, BAR_BG);
    ui_fit(fit, sizeof fit, line, area.cols, 0);
    screen_text(area.col + (t ? 0 : 1), area.row, fit, ACCENT_TEXT, BAR_BG);
    if (why && fw_app.layout.body.rows > 0) {
        ui_fit(fit, sizeof fit, why, area.cols > 4 ? area.cols - 4 : 1, 0);
        screen_text(area.col + 2, fw_app.layout.body.row + (fw_app.layout.body.rows > 1 ? 1 : 0), fit, why_color, BG);
    }
    if (!t && flashrom_missing && fw_app.layout.body.rows > NSPI_ROWS) {
        screen_text(area.col + 2, fw_app.layout.body.row + NSPI_ROWS + 1,
                    _("flashrom is not installed. Press P to install flashrom with locachy-pkg."), ERROR, BG);
    }
}

static void draw_row_cb(int i, struct ui_rect area, int selected, int focused, void *arg)
{
    (void)focused; (void)arg;
    char line[1024], fit[1024], val[256] = "", c1[128] = "";
    struct fw_table *t = list_tables[list_index()];
    int hit_x = -1, hit_w = 0, hit_base = 0;
    if (t == &mdevs) {
        char copy[256], *toks[32], p1[160], p2[64], p3[128];
        int nvars = mdev_parse_vars(mdevs.rows[i][MDEV_VARS], copy, toks);
        const char *desc = mdevs.rows[i][MDEV_DESC][0] ? mdevs.rows[i][MDEV_DESC] : mdevs.rows[i][MDEV_PKG];
        const char *v = mdev_var[i][0] ? mdev_var[i] : "-";
        snprintf(val, sizeof val, nvars > 1 ? "< %s >" : "%s", v);
        ui_pad(p1, sizeof p1, desc, 34);
        ui_pad(p2, sizeof p2, mdevs.rows[i][MDEV_REC], 14);
        ui_pad(p3, sizeof p3, val, 16);
        snprintf(line, sizeof line, " %s %s %s %s", p1, p2, p3, mdevs.rows[i][MDEV_STATE]);
        if (nvars > 1) {
            hit_x = area.col + 1 + ui_cells(p1) + 1 + ui_cells(p2) + 1;
            hit_w = ui_cells(p3);
            hit_base = HIT_MDEV + 2 * i;
        }
    } else if (t) {
        format_columns(line, sizeof line, t->columns, &t->rows[i]);
    } else {
        static const char *const spi_lbls[NSPI_ROWS] = {
            N_("Programmer (-p)"), N_("Chip model (-c)"), N_("Target region"),
            N_("Last probed chip"), N_("Backup directory"),
        };
        const struct spi_prog *p = &progs[cur_prog];
        if (i == SPI_ROW_PROG && nprogs > 0)
            snprintf(val, sizeof val, "< %s — %s%s >", p->spec, p->label,
                     p->detected && strcmp(p->spec, "internal") != 0 ? _(" [USB connected]") : "");
        else if (i == SPI_ROW_PROG)
            snprintf(val, sizeof val, "%s", spi_probe_err ? _("Failed to probe SPI programmers (press c for custom -p)") :
                     _("none detected (press c for custom -p)"));
        else if (i == SPI_ROW_CHIP) snprintf(val, sizeof val, "%s", spi_chip[0] ? spi_chip : _("auto-detect (Enter to specify)"));
        else if (i == SPI_ROW_REGIONS) snprintf(val, sizeof val, nregion_opts > 1 ? "< %s >" : "%s", cur_region()->label);
        else if (i == SPI_ROW_DETECTED && detected_chip[0])
            snprintf(val, sizeof val, "%s%s%s", detected_chip, detected_ifd[0] ? _("   IFD readable: ") : "", detected_ifd);
        else if (i == SPI_ROW_DETECTED) snprintf(val, sizeof val, "%s", _("not probed yet (press p to probe)"));
        else snprintf(val, sizeof val, "%.200s", backup_dir);
        snprintf(line, sizeof line, " %s %.240s", ui_pad(c1, sizeof c1, _(spi_lbls[i]), 24), val);
        if (val[0] == '<') {
            hit_x = area.col + 2 + ui_cells(c1);
            hit_w = ui_cells(val);
            hit_base = HIT_SPI + 2 * i;
        }
    }
    ui_fit(fit, sizeof fit, line, area.cols, 0);
    screen_fill(area.col, area.row, area.cols, 1, selected ? ACCENT : BG);
    screen_text(area.col, area.row, fit, selected ? ON_ACCENT : FG, selected ? ACCENT : BG);
    if (hit_x >= 0 && hit_w > 0) {
        int left = hit_w / 2;
        int visible = ui_cells(fit) - (hit_x - area.col) - (strcmp(fit, line) != 0);
        if (hit_w > visible) hit_w = visible;
        if (hit_w > 0) {
            ui_hit(hit_x, area.row, left < hit_w ? left : hit_w, 1, hit_base);
            if (hit_w > left) ui_hit(hit_x + left, area.row, hit_w - left, 1, hit_base + 1);
        }
    }
}

static void sync_app(struct ui_app *app)
{
    int li = list_index();
    struct fw_table *t = list_tables[li];
    int n = t ? (t == &devs && fwupd_missing ? 0 : t->n) : NSPI_ROWS;
    if (sel[li] >= n) sel[li] = n > 0 ? n - 1 : 0;
    if (sel[li] < 0) sel[li] = 0;
    app->tab_sel = page;
    app->list_count = n;
    app->list_sel = sel[li];
    app->list_top = top_row[li];
    app->pane_visible = show_log;
    app->notice = notice;
    app->notice_role = notice_err ? THEME_ERROR : THEME_ACCENT_TEXT;
    app->timeout_ms = job_watch.id > 0 ? 300 : -1;

    if (show_log) {
        char note_title[256] = "";
        const char *note = row_note(note_title, sizeof note_title);
        if (job_watch.id > 0) snprintf(pane_hdr, sizeof pane_hdr, _("Output: %.120s (running...)"), job_label);
        else if (note) snprintf(pane_hdr, sizeof pane_hdr, "%s", note_title);
        else snprintf(pane_hdr, sizeof pane_hdr, _("Output (%.200s)"), job_log[0] ? job_log : _("no job yet"));
        app->pane_title = pane_hdr;
        if (note) {
            log_pane.nlines = 1;
            log_pane.top = 0;
        } else {
            output_log.top = log_pane.top;
            output_log.view_rows = log_pane.area.rows > 0 ? (size_t)log_pane.area.rows : 1;
            int fd = job_log[0] ? open(job_log, O_RDONLY | O_CLOEXEC | O_NONBLOCK) : -1;
            if (fd >= 0) {
                if (ui_log_tail_fd(&output_log, fd) < 0 && errno != EAGAIN) ui_log_reset(&output_log);
                close(fd);
            } else ui_log_reset(&output_log);
            log_pane.nlines = (int)(output_log.count + !!output_log.used);
            log_pane.top = (int)output_log.top;
        }
    }

    static struct ui_app_button btns[10];
    static const struct { const char *label; int id; }
        b_rels[]   = { { N_("Enter: install"), '\n' }, { N_("l: output"), 'l' }, { N_("Esc: back"), 27 }, { NULL, 0 } },
        b_fwupd[]  = { { N_("Enter: releases"), '\n' }, { N_("r: refresh"), 'r' }, { N_("u: update"), 'u' },
                       { N_("i: .cab"), 'i' }, { N_("v: verify"), 'v' }, { NULL, 0 } },
        b_fwmiss[] = { { N_("P: install fwupd"), 'P' }, { N_("l: output"), 'l' }, { NULL, 0 } },
        b_bios[]   = { { N_("Enter: change"), '\n' }, { N_("r: reload"), 'r' }, { N_("l: output"), 'l' }, { NULL, 0 } },
        b_spi[]    = { { N_("p: probe"), 'p' }, { N_("b: backup"), 'b' }, { N_("v: verify"), 'v' },
                       { N_("w: write"), 'w' }, { N_("c: -p"), 'c' }, { NULL, 0 } },
        b_spimiss[]= { { N_("P: install flashrom"), 'P' }, { N_("l: output"), 'l' }, { NULL, 0 } },
        b_mdev[]   = { { N_("Enter/w: flash"), 'w' }, { N_("i: import"), 'i' }, { N_("c: check device"), 'c' },
                       { N_("r: reload"), 'r' }, { N_("l: output"), 'l' }, { NULL, 0 } };
    const typeof(b_rels[0]) *src = t == &rels ? b_rels : t == &devs ? (fwupd_missing ? b_fwmiss : b_fwupd) :
                                   t == &battrs ? b_bios : t == &mdevs ? b_mdev :
                                   (flashrom_missing ? b_spimiss : b_spi);
    int nb = 0;
    for (; src[nb].label && nb < 8; nb++) btns[nb] = (struct ui_app_button){ src[nb].id, _(src[nb].label), 1 };
    btns[nb++] = (struct ui_app_button){ K_F1, _("F1: help"), 1 };
    app->buttons = btns;
    app->nbuttons = nb;
    app->footer = _("Ctrl+Tab: page  Ctrl+Q: quit");
}

static void start_spi_job(const char *label, const char *op, const char *arg, int want_regions, long long exp_size)
{
    if (nprogs == 0) { say_notice(1, "%s", _(probe_failed)); return; }
    const char *regs = want_regions ? cur_region()->spec : "", *args[10];
    char size[32];
    int n = 0;
    args[n++] = progs[cur_prog].spec;
    if (arg) args[n++] = arg;
    if (spi_chip[0]) { args[n++] = "--chip"; args[n++] = spi_chip; }
    if (regs[0])     { args[n++] = "--regions"; args[n++] = regs; }
    if (exp_size > 0 && !regs[0]) { snprintf(size, sizeof size, "%lld", exp_size); args[n++] = "--expected-size"; args[n++] = size; }
    args[n] = NULL;
    start_job(label, op, args);
}

static int fwupd_key(int key, int cur)
{
    char hm[256] = "", drs[256] = "", chosen[PATH_MAX], q[320];
    if (key == 'P' && fwupd_missing) {
        start_job(_("Install fwupd"), "pkg-install", (const char *const[]){ "fwupd", NULL });
    } else if (fwupd_missing) {
        return 0;
    } else if (key == 'r') {
        start_fwupd_job(_("Refresh LVFS metadata"), "refresh", NULL, NULL);
    } else if (in_releases && key == '\n' && rels.n > 0) {
        char dev_id[256], kind[256], ver[256], uri[256], label[128];
        snprintf(dev_id, sizeof dev_id, "%s", devs.rows[rel_dev_idx][DEV_ID]);
        snprintf(kind, sizeof kind, "%s", rels.rows[cur][REL_KIND]);
        snprintf(ver, sizeof ver, "%s", rels.rows[cur][REL_VERSION]);
        snprintf(uri, sizeof uri, "%s", rels.rows[cur][REL_URI][0] ? rels.rows[cur][REL_URI] : kind);
        snprintf(q, sizeof q, _("Y/N: %s %.60s to version %s?"), kind, devs.rows[rel_dev_idx][DEV_NAME], ver);
        if (confirm_yes(q)) {
            snprintf(label, sizeof label, "fwupd %s %s", kind, ver);
            start_fwupd_job(label, "install-release", dev_id, uri);
        }
    } else if (in_releases) {
        return 0;
    } else if (key == 'u') {
        if (confirm_yes(_("Y/N: Apply all pending LVFS firmware updates?")))
            start_fwupd_job(_("fwupd update all"), "update", NULL, NULL);
    } else if (key == 'i') {
        open_user_dirs(hm, sizeof hm, drs, sizeof drs);
        if (pick_file(hm[0] ? hm : "/root", "", _("Choose a .cab firmware archive (Enter):"), chosen, sizeof chosen)) {
            snprintf(q, sizeof q, _("Y/N: Install firmware archive %.180s?"), chosen);
            if (confirm_yes(q)) start_fwupd_job(_("fwupd local-install"), "local-install", chosen, NULL);
        }
    } else if (devs.n == 0) {
        return 0;
    } else if (key == 'v') {
        start_fwupd_job(_("fwupd verify"), "verify", devs.rows[cur][DEV_ID], NULL);
    } else if (key == 'k') {
        char dev_id[256];
        snprintf(dev_id, sizeof dev_id, "%s", devs.rows[cur][DEV_ID]);
        snprintf(q, sizeof q, _("Y/N: Unlock device %.80s for firmware updates?"), devs.rows[cur][DEV_NAME]);
        if (confirm_yes(q)) start_fwupd_job(_("fwupd unlock"), "unlock", dev_id, NULL);
    } else if (key == '\n') {
        load_releases(rel_dev_idx = cur);
        in_releases = 1;
    } else {
        return 0;
    }
    return 1;
}

static int spi_key(int key, int cur)
{
    char chosen[PATH_MAX], reg[64], q[320];
    struct stat st;
    int lr = key == K_LEFT || key == K_RIGHT;
    if (key == 'P' && flashrom_missing) {
        start_job(_("Install flashrom"), "pkg-install", (const char *const[]){ "flashrom", NULL });
    } else if ((lr || key == '\n') && cur == SPI_ROW_PROG) {
        if (nprogs == 0) say_notice(1, "%s", _(probe_failed));
        int next = nprogs ? (cur_prog + (key == K_LEFT ? nprogs - 1 : 1)) % nprogs : cur_prog;
        if (next != cur_prog) { cur_prog = next; rebuild_region_opts(1); }
    } else if (key == 'c') {
        char spec[96] = "";
        if (nprogs > 0) snprintf(spec, sizeof spec, "%s", progs[cur_prog].spec);
        if (prompt_text(_("Custom flashrom -p programmer:"), spec, sizeof spec) && spec[0]) {
            if (nprogs == 0) { cur_prog = 0; nprogs = 1; }
            progs[cur_prog] = (struct spi_prog){ "", "custom", 0 };
            snprintf(progs[cur_prog].spec, sizeof progs[cur_prog].spec, "%s", spec);
            rebuild_region_opts(1);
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
            rebuild_region_opts(0);
            for (int i = 0; i < nregion_opts; i++) if (strcmp(region_opts[i].spec, reg) == 0) cur_region_opt = i;
        }
    } else if (key == '\n' && cur == SPI_ROW_BACKUP_DIR) {
        if (pick_file(backup_dir, "inode/directory", _("Choose backup folder (o on folder):"), chosen, sizeof chosen))
            snprintf(backup_dir, sizeof backup_dir, "%s", chosen);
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
            long long expected = detected_bytes;
            snprintf(q, sizeof q, _("Y/N: Write %.100s (%lld KiB) to %s [%s]?"), chosen,
                     (long long)st.st_size / 1024, progs[cur_prog].spec, cur_region()->label);
            if (confirm_yes(q)) start_spi_job(_("SPI write & verify"), "spi-write", chosen, 1, expected);
        }
    } else {
        return key == 'v' || key == 'w';
    }
    return 1;
}

static int machine_fw_key(int key, int cur)
{
    char hm[256] = "", drs[256] = "", chosen[PATH_MAX], q[640];
    if (key == 'r') {
        load_mdevs();
        if (mdevs.error[0]) say_notice(1, _("Machine firmware not read: %s"), mdevs.error);
        else say_notice(0, "%s", _("Machine firmware list reloaded."));
        return 1;
    }
    if (mdevs.n == 0 || cur < 0 || cur >= mdevs.n) return 0;
    const char *pkg = mdevs.rows[cur][MDEV_PKG];
    if (key == K_LEFT || key == K_RIGHT) {
        char copy[256], *toks[32];
        int n = mdev_parse_vars(mdevs.rows[cur][MDEV_VARS], copy, toks), at = 0;
        if (n <= 1) return 0;
        for (int i = 0; i < n; i++)
            if (strcmp(toks[i], mdev_var[cur]) == 0) { at = i; break; }
        snprintf(mdev_var[cur], sizeof mdev_var[0], "%s", toks[(at + (key == K_LEFT ? n - 1 : 1)) % n]);
        return 1;
    }
    if (key == 'i') {
        open_user_dirs(hm, sizeof hm, drs, sizeof drs);
        if (pick_file(hm[0] ? hm : "/root", "", _("Choose stock firmware image to import (Enter):"), chosen, sizeof chosen)) {
            char label[128];
            snprintf(label, sizeof label, _("Import %.64s stock firmware"), pkg);
            start_job(label, "fw-device-import", (const char *const[]){ pkg, chosen, NULL });
        }
        return 1;
    }
    if (key == 'c') {
        char label[128];
        snprintf(label, sizeof label, _("Check %.64s"), pkg);
        start_job(label, "fw-device-check", (const char *const[]){ pkg, NULL });
        return 1;
    }
    if (key == '\n' || key == 'w') {
        const char *st = mdevs.rows[cur][MDEV_STATE];
        if (strcmp(st, "ready") != 0) {
            if (strcmp(st, "stock-missing") == 0)
                say_notice(1, "%s", _("Import the verified stock firmware first (press i)."));
            else if (strcmp(st, "stock-mismatch") == 0)
                say_notice(1, "%s", _("Cached stock firmware failed SHA-256 check; re-import it (press i)."));
            else
                say_notice(1, "%s", _("Cannot flash this firmware package."));
            return 1;
        }
        char out[1024], err[256], *f[8], *p = out;
        char *const info_argv[] = { FW_HELPER, "device-info", (char *)pkg, mdev_var[cur], NULL };
        int rc = run_capture(info_argv, out, sizeof out, err, sizeof err);
        int nf = rc == 0 ? base_tsv_next(&p, f, 8) : 0;
        if (rc != 0 || nf < 6 || strcmp(f[4], "ready") != 0 || !f[3][0] || strcmp(f[3], "-") == 0) {
            say_notice(1, _("Cannot prepare flash for %.64s: %s"), pkg,
                       err[0] ? err : nf >= 5 && f[4][0] ? f[4] : _("invalid device-info output"));
            return 1;
        }
        char pkg_c[128], var_c[64], lbl_c[160], sha_c[96], ac_c[16], rev_c[64] = "";
        snprintf(pkg_c, sizeof pkg_c, "%s", f[0]);
        snprintf(var_c, sizeof var_c, "%s", f[1]);
        snprintf(lbl_c, sizeof lbl_c, "%s", f[2]);
        snprintf(sha_c, sizeof sha_c, "%s", f[3]);
        snprintf(ac_c, sizeof ac_c, "%s", f[5]);
        if (nf >= 7 && f[6][0] && strcmp(f[6], "-") != 0) snprintf(rev_c, sizeof rev_c, "%s", f[6]);
        if (rev_c[0])
            snprintf(q, sizeof q,
                     _("Y/N: Flash %.64s variant %.32s (%.120s)?\nStock base: %.48s\nTarget SHA-256: %.64s%s"),
                     pkg_c, var_c, lbl_c, rev_c, sha_c,
                     strcmp(ac_c, "1") == 0 ? _("\nAC power required.") : "");
        else
            snprintf(q, sizeof q,
                     _("Y/N: Flash %.64s variant %.32s (%.120s)?\nTarget SHA-256: %.64s%s"),
                     pkg_c, var_c, lbl_c, sha_c,
                     strcmp(ac_c, "1") == 0 ? _("\nAC power required.") : "");
        if (confirm_yes(q)) {
            char label[128];
            snprintf(label, sizeof label, _("Flash %.64s (%.32s)"), pkg_c, var_c);
            start_job(label, "fw-device-flash", (const char *const[]){ pkg_c, var_c, NULL });
        }
        return 1;
    }
    return 0;
}

static int dispatch_key(struct ui_app *app, int key, int mods)
{
    int act = key_list_action(key, mods), li = list_index();
    sel[li] = app->list_sel;
    top_row[li] = app->list_top;
    if (act == ACT_HELP) { help_cb(NULL); return quit_asked ? UI_APP_QUIT : UI_APP_REDRAW; }
    if (act == ACT_NEXT_TAB || act == ACT_PREV_TAB) {
        in_releases = 0;
        page = (page + (act == ACT_PREV_TAB ? NPAGES - 1 : 1)) % NPAGES;
        app->focus = UI_FOCUS_LIST;
        sync_app(app);
        return UI_APP_REDRAW;
    }
    if (act == ACT_CANCEL || act == ACT_UP || act == ACT_BACK || key == '\b') {
        int was = in_releases;
        in_releases = 0;
        sync_app(app);
        return was ? UI_APP_REDRAW : UI_APP_CONT;
    }
    if (mods & (KEYS_ALT | KEYS_META)) return UI_APP_CONT;
    int changed = 0;
    if (key == 'l') { show_log = !show_log; changed = 1; }
    else if (page == PAGE_FWUPD) changed = fwupd_key(key, sel[li]);
    else if (page == PAGE_BIOS && key == 'r') {
        char *const bios_argv[] = { FW_HELPER, "bios-list", NULL };
        load_table(&battrs, bios_argv);
        if (battrs.error[0]) say_notice(1, _("BIOS settings not read: %s"), battrs.error);
        else say_notice(0, "%s", _("BIOS settings reloaded."));
        changed = 1;
    } else if (page == PAGE_BIOS && battrs.n > 0 && (key == '\n' || key == K_LEFT || key == K_RIGHT)) {
        int idx = sel[li], step = key == K_LEFT ? -1 : key == K_RIGHT ? 1 : 0, n = 0, at = -1;
        char value[128] = "", copy[256], name[256], out[512], err[256], q[160], label[128];
        const char *opts[33];
        snprintf(name, sizeof name, "%s", battrs.rows[idx][BIOS_NAME]);
        snprintf(copy, sizeof copy, "%s", battrs.rows[idx][BIOS_POSSIBLE]);
        for (char *tok = strchr(copy, ';') ? strtok(copy, ";") : NULL; tok && n < 32; tok = strtok(NULL, ";")) {
            if (strcmp(tok, battrs.rows[idx][BIOS_CURRENT]) == 0) at = n;
            opts[n++] = tok;
        }
        opts[n] = NULL;
        int ok = 0;
        if (n && step) { snprintf(value, sizeof value, "%s", opts[at < 0 ? 0 : (at + (step > 0 ? 1 : n - 1)) % n]); ok = 1; }
        else if (n) {
            int ch = ui_menu(2 + ui_cells(ui_pad(label, sizeof label, name, 34)), app->layout.body.row + idx - top_row[PAGE_BIOS], opts);
            if (ch == UI_MENU_QUIT) quit_asked = 1;
            else if (ch >= 0) { snprintf(value, sizeof value, "%s", opts[ch]); ok = 1; }
        } else if (!step) {
            const char *cur = battrs.rows[idx][BIOS_CURRENT];
            snprintf(value, sizeof value, "%s", strcmp(cur, "-") == 0 ? "" : cur);
            snprintf(q, sizeof q, _("Set %.80s to:"), name);
            ok = prompt_text(q, value, sizeof value);
        }
        if (ok) {
            char *const set_argv[] = { FW_HELPER, "bios-set", name, value, NULL };
            char *const list_argv[] = { FW_HELPER, "bios-list", NULL };
            int rc = run_capture(set_argv, out, sizeof out, err, sizeof err);
            out[strcspn(out, "\r\n")] = '\0';
            load_table(&battrs, list_argv);
            if (rc == 0) say_notice(0, "%s", out[0] ? out : _("BIOS setting updated."));
            else say_notice(1, _("Could not change %s: %s"), name, err);
        }
        changed = 1;
    } else if (page == PAGE_SPI) changed = spi_key(key, sel[li]);
    else if (page == PAGE_MACHINE) changed = machine_fw_key(key, sel[li]);
    if (quit_asked) return UI_APP_QUIT;
    sync_app(app);
    return changed ? UI_APP_REDRAW : UI_APP_CONT;
}

static int fw_input(struct ui_app *app, const struct ui_input *in, void *arg)
{
    (void)arg;
    const struct pointer_event *e = in->pointer.event;
    if (show_log && e && !e->wheel &&
        textsel_pointer_copy(e, in->pointer.hit == UI_APP_HIT_PANE && e->row >= log_pane.area.row,
                             NULL, NULL) != TEXTSEL_NONE) return UI_APP_REDRAW;
    if (show_log && in->action == ACT_COPY && textsel_active()) {
        char *text = textsel_get(), msg[256];
        int r = textsel_copy(0, text, msg, sizeof msg);
        free(text);
        if (msg[0]) say_notice(r == 1, "%s", msg);
        sync_app(app);
        return UI_APP_REDRAW;
    }
    return UI_APP_PASS;
}

static int fw_on_tick(struct ui_app *app, void *arg)
{
    (void)arg;
    if (quit_asked) return UI_APP_QUIT;
    int changed = check_job(base_monotonic());
    sync_app(app);
    if (changed || job_watch.id > 0 || app->dirty || app->layout.cols != screen_cols() || app->layout.rows != screen_rows()) {
        if (show_log) textsel_frame();
        else textsel_clear();
        ui_app_draw(app);
        if (textsel_active()) { textsel_draw(ON_ACCENT, ACCENT); screen_flush(); }
    }
    return UI_APP_CONT;
}

static int fw_on_event(struct ui_app *app, enum ui_app_event ev, int index, int key, int mods,
                       const struct ui_pointer *ptr, void *arg)
{
    (void)arg;
    int li = list_index();
    sel[li] = app->list_sel;
    top_row[li] = app->list_top;
    switch (ev) {
    case UI_APP_EV_SHOWN: load_all(); check_job(base_monotonic()); sync_app(app); return UI_APP_REDRAW;
    case UI_APP_EV_TAB: page = index; in_releases = 0; sync_app(app); return UI_APP_REDRAW;
    case UI_APP_EV_SELECT: sel[li] = index; sync_app(app); return UI_APP_REDRAW;
    case UI_APP_EV_ACTIVATE: sel[li] = index; return dispatch_key(app, '\n', 0);
    case UI_APP_EV_BUTTON: return dispatch_key(app, index, 0);
    case UI_APP_EV_CANCEL: if (!in_releases) return UI_APP_CONT; in_releases = 0; sync_app(app); return UI_APP_REDRAW;
    case UI_APP_EV_POINTER:
        if (ptr && ptr->event && ptr->event->pressed && ptr->event->button == BTN_LEFT) {
            if (page == PAGE_SPI && index >= HIT_SPI && index - HIT_SPI < 2 * NSPI_ROWS) {
                sel[PAGE_SPI] = app->list_sel = (index - HIT_SPI) / 2;
                return dispatch_key(app, (index - HIT_SPI) % 2 ? K_RIGHT : K_LEFT, 0);
            }
            if (page == PAGE_MACHINE && index >= HIT_MDEV && index - HIT_MDEV < 2 * mdevs.n) {
                sel[PAGE_MACHINE] = app->list_sel = (index - HIT_MDEV) / 2;
                return dispatch_key(app, (index - HIT_MDEV) % 2 ? K_RIGHT : K_LEFT, 0);
            }
        }
        return UI_APP_CONT;
    case UI_APP_EV_KEY: return dispatch_key(app, key, mods);
    default: return UI_APP_CONT;
    }
}

int main(int argc, char **argv)
{
    tty_backend_maybe_sudo(argc, argv);
    quit_asked = 0;
    if (ui_log_init(&output_log, &(struct ui_log_spec){
            .max_lines = 256, .max_line = 255, .flags = UI_LOG_CR_REPLACE | UI_LOG_FOLLOW_IF_AT_END,
        }, NULL) < 0) {
        fprintf(stderr, "firmware: output log: %s\n", strerror(errno));
        return 1;
    }
    load_all();
    screen_open(BASE_FONT);
    keys_open();
    if (!notice[0])
        say_notice(0, "%s", _("Ctrl+Tab switches between Devices, BIOS Settings, SPI Flash and Machine Firmware."));
    job_watch.next = 0;
    check_job(base_monotonic());
    log_pane.line = pane_line_cb;
    fw_app = (struct ui_app){
        .bar_title = _("firmware"),
        .tab_count = NPAGES, .tab_label = tab_label_cb,
        .header_rows = 1, .draw_header = draw_header_cb,
        .draw_row = draw_row_cb, .wheel_moves_sel = 1,
        .pane = &log_pane, .pane_min_rows = 4, .pane_pct = 35,
        .focus = UI_FOCUS_LIST, .timeout_ms = -1, .retain_frame = 1,
        .on_tick = fw_on_tick, .on_event = fw_on_event, .on_help = help_cb,
        .on_input = fw_input,
    };
    sync_app(&fw_app);
    ui_app_run(&fw_app);
    ui_log_dispose(&output_log);
    return 0;
}
