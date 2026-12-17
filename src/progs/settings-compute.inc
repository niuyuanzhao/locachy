/* Interactive Compute Node Manager, Image Downloader, Container Settings Form,
 * and Client SSH Config viewer for settings.c.
 * Included directly by settings.c after storage, SSH, and clipboard helpers. */

#include "ui-app.h"

#ifndef LOCACHY_COMPUTE
#define LOCACHY_COMPUTE "/usr/local/bin/locachy-compute"
#endif

#define MAX_COMPUTE_ITEMS 64
#define MAX_ENV_MOUNTS 12
#define MAX_VOL_CHOICES (MAX_STORAGE_VOLS + MAX_ENV_MOUNTS)
#define MAX_CATALOG_ITEMS 256
#define MAX_DYN_PRESETS 16
#define COMPUTE_ENV_INIT_ROW 8
#define COMPUTE_ENV_VOL_ROW (COMPUTE_ENV_INIT_ROW + 1)

struct compute_img_row {
    char name[64], imported_at[32], source[160], verification[24], sha256_short[20], catalog_product[96];
    char guest_init[PATH_MAX];
};
enum compute_env_state { COMPUTE_ENV_UNKNOWN = -1, COMPUTE_ENV_STOPPED, COMPUTE_ENV_RUNNING };
struct compute_env_row {
    char name[64], image[64], net[24], since[32];
    char volumes[240], mounts[240], devices[240], memory_max[32], cpu_max[32], workdir[120];
    char error[240], init[PATH_MAX];
    enum compute_env_state running;
    int gpu, pid, autostart;
};
struct compute_vm_row { char name[64]; int running, memory_mb, cpus, ssh_port; };
struct compute_catalog_entry {
    char id[96], label[96], alias[64], version[32], host[80], os[48], release_title[64], release_version[32];
    unsigned long long size_bytes;
};
struct compute_snapshot {
    int loaded, daemon_running, port, gpu_enabled, host_cpus;
    unsigned long long host_mem_bytes, storage_free, storage_total;
    char storage_volume[40], storage_base[160], storage_error[160], inventory_error[160];
    int storage_mounted, storage_nosuid, gpu_devices, paired_peers, ssh_port;
    char gpu_kinds[96], gpu_error[160], ssh_prefix[64];
    struct compute_img_row images[MAX_COMPUTE_ITEMS];
    int nimages;
    struct compute_env_row envs[MAX_COMPUTE_ITEMS];
    int nenvs, nenvs_running, nenvs_unknown;
    struct compute_vm_row vms[MAX_COMPUTE_ITEMS];
    int nvms, nvms_running;
};

static struct compute_snapshot compute_snap;
static struct compute_catalog_entry compute_catalog[MAX_CATALOG_ITEMS];
static int ncompute_catalog, compute_catalog_loaded;
static char compute_catalog_err[256];

/* A zero stride selects a string pointer table. Lookups and stepping use the
 * same fallback (index zero before stepping) when the current value is absent. */
static int cycle_step(const char *cur, const void *vals, size_t stride, int n, int dir)
{
    if (n <= 0) return 0;
    int i = 0;
    for (int k = 0; k < n; k++) {
        const char *item = stride ? (const char *)vals + (size_t)k * stride : ((const char *const *)vals)[k];
        if (!strcmp(cur, item)) { i = k; break; }
    }
    return (i + n + (dir > 0) - (dir < 0)) % n;
}

static void compute_parse_status_tsv(const char *tsv)
{
    enum { MK_STR, MK_BOOL, MK_INT, MK_POS, MK_ULL };
    static const struct { const char *key; int kind; void *dst; size_t size; } meta_tbl[] = {
        { "storage_volume", MK_STR, compute_snap.storage_volume, sizeof compute_snap.storage_volume },
        { "storage_base", MK_STR, compute_snap.storage_base, sizeof compute_snap.storage_base },
        { "storage_error", MK_STR, compute_snap.storage_error, sizeof compute_snap.storage_error },
        { "inventory_error", MK_STR, compute_snap.inventory_error, sizeof compute_snap.inventory_error },
        { "gpu_kinds", MK_STR, compute_snap.gpu_kinds, sizeof compute_snap.gpu_kinds },
        { "gpu_error", MK_STR, compute_snap.gpu_error, sizeof compute_snap.gpu_error },
        { "ssh_prefix", MK_STR, compute_snap.ssh_prefix, sizeof compute_snap.ssh_prefix },
        { "daemon_running", MK_BOOL, &compute_snap.daemon_running, 0 }, { "port", MK_POS, &compute_snap.port, 0 },
        { "gpu_enabled", MK_BOOL, &compute_snap.gpu_enabled, 0 }, { "host_cpus", MK_POS, &compute_snap.host_cpus, 0 },
        { "host_mem_bytes", MK_ULL, &compute_snap.host_mem_bytes, 0 }, { "storage_free", MK_ULL, &compute_snap.storage_free, 0 },
        { "storage_total", MK_ULL, &compute_snap.storage_total, 0 }, { "storage_mounted", MK_BOOL, &compute_snap.storage_mounted, 0 },
        { "storage_nosuid", MK_BOOL, &compute_snap.storage_nosuid, 0 }, { "gpu_devices", MK_INT, &compute_snap.gpu_devices, 0 },
        { "paired_peers", MK_INT, &compute_snap.paired_peers, 0 }, { "ssh_port", MK_POS, &compute_snap.ssh_port, 0 },
    };
    memset(&compute_snap, 0, sizeof compute_snap);
    compute_snap.gpu_enabled = 1;
    compute_snap.paired_peers = -1;
    compute_snap.ssh_port = 22;
    if (!tsv || !tsv[0]) return;
    char *copy = strdup(tsv);
    if (!copy) return;
    int saw_mounted = 0, ncol;
    char *cur = copy, *cols[20];
    while ((ncol = base_tsv_next(&cur, cols, 20)) > 0) {
        for (int k = ncol; k < 20; k++) cols[k] = NULL;
        if (ncol >= 3 && !strcmp(cols[0], "meta")) {
            compute_snap.loaded = 1;
            if (!strcmp(cols[1], "storage_mounted")) saw_mounted = 1;
            for (size_t i = 0; i < sizeof meta_tbl / sizeof *meta_tbl; i++) {
                if (strcmp(cols[1], meta_tbl[i].key)) continue;
                void *dst = meta_tbl[i].dst;
                if (meta_tbl[i].kind == MK_STR) base_copy_z(dst, meta_tbl[i].size, cols[2]);
                else if (meta_tbl[i].kind == MK_ULL) *(unsigned long long *)dst = strtoull(cols[2], NULL, 10);
                else if (meta_tbl[i].kind == MK_BOOL) *(int *)dst = atoi(cols[2]) != 0;
                else if (meta_tbl[i].kind == MK_POS) { if (atoi(cols[2]) > 0) *(int *)dst = atoi(cols[2]); }
                else *(int *)dst = atoi(cols[2]);
                break;
            }
        } else if (ncol >= 4 && !strcmp(cols[0], "image") && compute_snap.nimages < MAX_COMPUTE_ITEMS) {
            struct compute_img_row *r = &compute_snap.images[compute_snap.nimages++];
            base_copy_z(r->name, sizeof r->name, cols[1]); base_copy_z(r->imported_at, sizeof r->imported_at, cols[2]);
            base_copy_z(r->source, sizeof r->source, cols[3]); base_copy_z(r->verification, sizeof r->verification, cols[4]);
            base_copy_z(r->sha256_short, sizeof r->sha256_short, cols[5]);
            base_copy_z(r->guest_init, sizeof r->guest_init, cols[6]);
            base_copy_z(r->catalog_product, sizeof r->catalog_product, cols[7]);
        } else if (ncol >= 5 && !strcmp(cols[0], "env") && compute_snap.nenvs < MAX_COMPUTE_ITEMS) {
            struct compute_env_row *r = &compute_snap.envs[compute_snap.nenvs++];
            base_copy_z(r->name, sizeof r->name, cols[1]); base_copy_z(r->image, sizeof r->image, cols[2]);
            r->gpu = atoi(cols[3]) != 0; base_copy_z(r->net, sizeof r->net, cols[4]);
            base_copy_z(r->volumes, sizeof r->volumes, cols[5]); base_copy_z(r->mounts, sizeof r->mounts, cols[6]);
            base_copy_z(r->memory_max, sizeof r->memory_max, cols[7]); base_copy_z(r->cpu_max, sizeof r->cpu_max, cols[8]);
            base_copy_z(r->workdir, sizeof r->workdir, (cols[9] && cols[9][0]) ? cols[9] : "/");
            r->running = !cols[10] || (cols[10][0] == '0' && !cols[10][1]) ? COMPUTE_ENV_STOPPED :
                         (cols[10][0] == '1' && !cols[10][1]) ? COMPUTE_ENV_RUNNING : COMPUTE_ENV_UNKNOWN;
            r->pid = cols[11] && cols[11][0] ? atoi(cols[11]) : 0;
            base_copy_z(r->since, sizeof r->since, cols[12]);
            /* Column 13 is reserved for TSV compatibility. */
            base_copy_z(r->devices, sizeof r->devices, cols[14]);
            r->autostart = cols[15] && cols[15][0] && atoi(cols[15]) != 0;
            base_copy_z(r->error, sizeof r->error, cols[16]); base_copy_z(r->init, sizeof r->init, cols[17]);
            compute_snap.nenvs_running += r->running == COMPUTE_ENV_RUNNING;
            compute_snap.nenvs_unknown += r->running == COMPUTE_ENV_UNKNOWN;
        } else if (ncol >= 6 && !strcmp(cols[0], "vm") && compute_snap.nvms < MAX_COMPUTE_ITEMS) {
            struct compute_vm_row *r = &compute_snap.vms[compute_snap.nvms++];
            base_copy_z(r->name, sizeof r->name, cols[1]);
            r->running = atoi(cols[2]) != 0; r->memory_mb = atoi(cols[3]);
            r->cpus = atoi(cols[4]); r->ssh_port = atoi(cols[5]);
            compute_snap.nvms_running += r->running;
        }
    }
    if (compute_snap.loaded && !saw_mounted) compute_snap.storage_mounted = 1;
    if (compute_snap.loaded && !compute_snap.storage_mounted && !compute_snap.inventory_error[0])
        base_copy_z(compute_snap.inventory_error, sizeof compute_snap.inventory_error,
                    compute_snap.storage_error[0] ? compute_snap.storage_error : _("Compute storage is not mounted."));
    free(copy);
}

static void load_compute_status(void)
{
    static char buf[32768];
    buf[0] = '\0';
    if (access(LOCACHY_COMPUTE, X_OK) != 0) { compute_parse_status_tsv(""); return; }
    char *const argv[] = { LOCACHY_COMPUTE, "status", "--tsv", NULL };
    command_output(argv, buf, sizeof buf);
    compute_parse_status_tsv(buf);
}

static int compute_exec(char *const argv[], char *out, size_t out_size);
static int compute_exec_split(char *const argv[], char *out, size_t out_size, char *err, size_t err_size);
#ifndef SETTINGS_COMPUTE_RUN
#define SETTINGS_COMPUTE_RUN
static int compute_exec_split(char *const argv[], char *out, size_t out_size, char *err, size_t err_size)
{
    return settings_capture(argv, NULL, out, out_size, err, err_size, 30000, 1);
}
static int compute_exec(char *const argv[], char *out, size_t out_size)
{
    char errbuf[256] = "";
    int rc = compute_exec_split(argv, out, out_size, errbuf, sizeof errbuf);
    if (rc != 0 && out && out_size > 0 && !out[0] && errbuf[0]) base_copy_z(out, out_size, errbuf);
    return rc;
}
#else
#ifndef SETTINGS_COMPUTE_SPLIT
static int compute_exec_split(char *const argv[], char *out, size_t out_size, char *err, size_t err_size)
{
    if (out && out_size > 0) out[0] = '\0';
    if (err && err_size > 0) err[0] = '\0';
    int rc = compute_exec(argv, out, out_size);
    if (rc != 0 && err && err_size > 0 && out && out[0]) { base_copy_z(err, err_size, out); out[0] = '\0'; }
    return rc;
}
#endif
#endif

static void compute_view_text(const char *title, const char *text)
{
    const char *body = (text && text[0]) ? text : _("(empty)");
    if (ui_text_view(title, NULL, body, body, pick_wrap_help, NULL) == UI_FORM_QUIT) closing = 1;
}

static int compute_env_known(const struct compute_env_row *e)
{
    if (e->running != COMPUTE_ENV_UNKNOWN) return 1;
    noticef(_("Container '%.40s' status unavailable; press r to refresh."), e->name);
    return 0;
}

static int compute_run_notice(char *const argv[], const char *ok_fmt, const char *err_fmt, const char *label, const char *retry)
{
    char out[512], msg[512], bar[96], body[640];
    char *const stop[] = { LOCACHY_COMPUTE, "env", "stop", (char *)label, NULL };
    char *const *cmd = argv;
    int rc, choice = -1, running;
    for (;;) {
        out[0] = msg[0] = '\0';
        rc = compute_exec_split(cmd, out, sizeof out, msg, sizeof msg);
        load_compute_status();
        if (rc != 0 && !msg[0] && out[0]) base_copy_z(msg, sizeof msg, out);
        if (rc != 0 && !msg[0]) snprintf(msg, sizeof msg, _("locachy-compute failed (exit %d) and gave no reason."), rc);
        if (cmd == stop) { if (rc != 0) break; cmd = argv; continue; }
        running = 0;
        for (int i = 0; rc != 0 && retry && choice < 0 && i < compute_snap.nenvs; i++)
            if (!strcmp(compute_snap.envs[i].name, label)) running = compute_snap.envs[i].running == COMPUTE_ENV_RUNNING;
        if (!running) break;
        const char *btns[3] = { retry, _("View / copy message"), _("Cancel") };
        snprintf(bar, sizeof bar, _("Container '%.40s' is running"), label);
        snprintf(body, sizeof body, "%s\n\n%s", msg, _("Stopping it ends all guest sessions and processes."));
        while ((choice = ui_ask_buttons_run(&(struct ui_buttons){
            .bar_title = bar, .title = _("locachy-compute refused this while the container runs:"),
            .text = body, .buttons = btns, .n = 3, .def = 2, .cancel = 2, .on_help = pick_wrap_help,
        })) == 1) {
            compute_view_text(bar, msg);
            if (closing) break;
        }
        if (choice == UI_FORM_QUIT) closing = 1;
        if (choice != 0) break;
        cmd = stop;
    }
    noticef(rc == 0 ? ok_fmt : err_fmt, rc == 0 ? label : msg);
    return rc;
}

/* Compute storage: root disk when unset/none/off; eligible volumes have role shared or compute. */
static const char *compute_storage_name(void)
{
    const char *name = compute_storage_cfg[0] ? compute_storage_cfg : compute_snap.storage_volume;
    return (!name[0] || !strcmp(name, "none") || !strcmp(name, "off")) ? "" : name;
}

static void compute_mount_storage_action(void)
{
    load_storage_status();
    const char *want = compute_storage_name();
    for (int i = 0; want[0] && i < nstorage_vols; i++)
        if (!strcmp(storage_vols[i].name, want)) { storage_volume_action(i, 'm'); return; }
    noticef(_("No secondary compute storage volume selected (using root disk %s)."), "/var/lib/locachy/compute");
}

static void compute_view_ssh_config(void)
{
    static char cfg_buf[16384], err_buf[512];
    cfg_buf[0] = err_buf[0] = '\0';
    if (access(LOCACHY_COMPUTE, X_OK) != 0) { noticef(_("%s is not installed."), "locachy-compute"); return; }
    char *const argv[] = { LOCACHY_COMPUTE, "ssh-config", NULL };
    int rc = compute_exec_split(argv, cfg_buf, sizeof cfg_buf, err_buf, sizeof err_buf);
    if (rc != 0 || !cfg_buf[0]) {
        if (err_buf[0]) noticef(_("SSH config failed: %.200s"), err_buf);
        else if (rc != 0) noticef(_("locachy-compute ssh-config failed (exit %d)."), rc);
        else set_notice(_("locachy-compute ssh-config returned no output."));
        return;
    }
    notice[0] = '\0';
    compute_view_text(_("Host and VM SSH Config"), cfg_buf);
    if (!notice[0]) set_notice(_("Closed client SSH config."));
}

static int compute_load_catalog(int refresh)
{
    static char cat_buf[65536], err_buf[256];
    cat_buf[0] = err_buf[0] = compute_catalog_err[0] = '\0';
    ncompute_catalog = 0;
    compute_catalog_loaded = 1;
    if (access(LOCACHY_COMPUTE, X_OK) != 0) { snprintf(compute_catalog_err, sizeof compute_catalog_err, _("%s is not installed."), "locachy-compute"); return -1; }
    char *argv[6] = { LOCACHY_COMPUTE, "image", "catalog", "--tsv", refresh ? "--refresh" : NULL, NULL };
    if (compute_exec_split(argv, cat_buf, sizeof cat_buf, err_buf, sizeof err_buf) != 0) {
        base_copy_z(compute_catalog_err, sizeof compute_catalog_err,
                    err_buf[0] ? err_buf : _("Failed to fetch Simplestreams catalog (check network or retry with F5)."));
        return -1;
    }
    char *cur = cat_buf, *cols[11];
    int ncol;
    while (ncompute_catalog < MAX_CATALOG_ITEMS && (ncol = base_tsv_next(&cur, cols, 11)) > 0) {
        if (ncol < 7 || !cols[0][0]) continue;
        struct compute_catalog_entry *e = &compute_catalog[ncompute_catalog++];
        memset(e, 0, sizeof *e);
        base_copy_z(e->id, sizeof e->id, cols[0]); base_copy_z(e->label, sizeof e->label, cols[1]);
        base_copy_z(e->alias, sizeof e->alias, cols[2]); e->size_bytes = strtoull(cols[3], NULL, 10);
        base_copy_z(e->version, sizeof e->version, cols[4]); base_copy_z(e->host, sizeof e->host, cols[6]);
        base_copy_z(e->release_title, sizeof e->release_title, ncol > 8 ? cols[8] : "");
        base_copy_z(e->release_version, sizeof e->release_version, ncol > 9 ? cols[9] : "");
        if (ncol > 7 && cols[7][0]) base_copy_z(e->os, sizeof e->os, cols[7]);
        else { base_copy_z(e->os, sizeof e->os, e->id); e->os[strcspn(e->os, ":")] = '\0'; }
    }
    if (!ncompute_catalog) base_copy_z(compute_catalog_err, sizeof compute_catalog_err,
                                       _("Catalog returned no matching rootfs images for this architecture."));
    return ncompute_catalog;
}

/* Two-level Simplestreams catalog downloader (level 1: OS groups + actions; level 2: versions or all). */
enum { CAT_SEARCH, CAT_REFRESH, CAT_URL, CAT_LOCAL, CAT_NACTIONS };
struct compute_cat_ctx {
    char subtitle[280], msg[256], open_os[48];
    int level, search, nos, nrows;
    int os_first[MAX_CATALOG_ITEMS], os_count[MAX_CATALOG_ITEMS], rows[MAX_CATALOG_ITEMS];
};

static void compute_cat_rows(struct compute_cat_ctx *ctx)
{
    ctx->nos = ctx->nrows = 0;
    for (int i = 0; i < ncompute_catalog; i++) {
        int g = 0;
        while (g < ctx->nos && strcmp(compute_catalog[ctx->os_first[g]].os, compute_catalog[i].os)) g++;
        if (g == ctx->nos) { ctx->os_first[g] = i; ctx->os_count[g] = 0; ctx->nos++; }
        ctx->os_count[g]++;
        if (ctx->search || !strcmp(compute_catalog[i].os, ctx->open_os)) ctx->rows[ctx->nrows++] = i;
    }
    const char *svol = compute_storage_name();
    if (ctx->msg[0]) base_copy_z(ctx->subtitle, sizeof ctx->subtitle, ctx->msg);
    else if (compute_catalog_err[0]) snprintf(ctx->subtitle, sizeof ctx->subtitle, _("Catalog error: %.180s  (F5 or Refresh to retry)"), compute_catalog_err);
    else if (compute_snap.loaded && !compute_snap.storage_mounted && svol[0])
        base_copy_z(ctx->subtitle, sizeof ctx->subtitle, _("Warning: compute storage volume is UNMOUNTED — mount it before downloading."));
    else if (!compute_snap.loaded || compute_snap.inventory_error[0])
        snprintf(ctx->subtitle, sizeof ctx->subtitle, _("Imported image count unavailable; catalog: %d"), ncompute_catalog);
    else snprintf(ctx->subtitle, sizeof ctx->subtitle, _("Target storage: %s   (imported: %d, catalog: %d)"),
                  svol[0] ? svol : _("root disk (/var/lib/locachy/compute)"), compute_snap.nimages, ncompute_catalog);
}

static int compute_cat_count(void *arg) { const struct compute_cat_ctx *c = arg; return c->level == 1 ? c->nos + CAT_NACTIONS : c->nrows; }

static const char *compute_cat_label(int i, char *buf, size_t size, void *arg)
{
    const struct compute_cat_ctx *ctx = arg;
    if (ctx->level == 1 && i >= ctx->nos) {
        static const char *const actions[CAT_NACTIONS] = {
            N_("[ Search all images... ]"), N_("[ Refresh catalog from upstream ]"),
            N_("[ Download from custom HTTPS URL... ]"), N_("[ Import from local image archive... ]"),
        };
        return _(actions[i - ctx->nos]);
    }
    const struct compute_catalog_entry *e = &compute_catalog[ctx->level == 1 ? ctx->os_first[i] : ctx->rows[i]];
    char rel[136], sz[48];
    const char *t = e->release_title[0] ? e->release_title : e->label;
    size_t vl = strlen(e->release_version);
    if (vl && !(!strncmp(t, e->release_version, vl) && !isalnum((unsigned char)t[vl]))) snprintf(rel, sizeof rel, "%s (%s)", e->release_version, t);
    else base_copy_z(rel, sizeof rel, t);
    if (ctx->level == 1) {
        snprintf(sz, sizeof sz, P_("%d version", "%d versions", ctx->os_count[i]), ctx->os_count[i]);
        if (e->release_version[0]) snprintf(buf, size, _("%-24.24s  %-12s  newest: %.40s"), e->os, sz, rel);
        else snprintf(buf, size, "%-24.24s  %s", e->os, sz);
        return buf;
    }
    text_human_size((long long)e->size_bytes, sz, sizeof sz);
    if (ctx->search) snprintf(buf, size, "%-26.26s  %-22.22s  %9s  %.40s", e->label, e->alias, sz, e->host);
    else snprintf(buf, size, "%-24.24s  %-22.22s  %9s  %.32s", rel, e->alias, sz, e->version);
    for (int k = 0; k < compute_snap.nimages; k++)
        if (!strcmp(compute_snap.images[k].catalog_product, e->id)) { size_t len = strlen(buf); snprintf(buf + len, size - len, "%s", _("  (imported)")); break; }
    return buf;
}

static int compute_cat_match(int i, const char *filter, void *arg)
{
    const struct compute_cat_ctx *ctx = arg;
    if (ctx->level == 1) return i >= ctx->nos || str_find_ci(compute_catalog[ctx->os_first[i]].os, filter);
    const struct compute_catalog_entry *e = &compute_catalog[ctx->rows[i]];
    return str_find_ci(e->id, filter) || str_find_ci(e->label, filter) || str_find_ci(e->alias, filter) ||
           str_find_ci(e->host, filter) || str_find_ci(e->os, filter) || str_find_ci(e->release_title, filter);
}

static int compute_cat_key(int key, int mods, int sel_item, void *arg)
{
    if (sel_item >= -1 && key_action(key, mods) != ACT_RELOAD) return 0;
    struct compute_cat_ctx *ctx = arg;
    int got = compute_load_catalog(1);
    if (got >= 0) noticef(_("Refreshed catalog (%d images)."), got);
    else noticef(_("Catalog refresh failed: %.160s"), compute_catalog_err);
    base_copy_z(ctx->msg, sizeof ctx->msg, notice);
    compute_cat_rows(ctx);
    return 2;
}

static int compute_fetch_image_screen(char *out_name, size_t out_size)
{
    if (out_name && out_size) out_name[0] = '\0';
    if (!compute_catalog_loaded) compute_load_catalog(0);
    struct compute_cat_ctx ctx = { .level = 1 };
    char bar[128];
    struct ui_pick p = {
        .bar_title = bar,
        .title = _("Downloads over HTTPS; catalog images checked against index SHA-256 (custom images require a SHA-256)"),
        .subtitle = ctx.subtitle, .count_fn = compute_cat_count, .filterable = 1, .show_back = 1,
        .label = compute_cat_label, .match = compute_cat_match, .on_key = compute_cat_key,
        .on_help = pick_wrap_help, .arg = &ctx,
    };
    for (int level1_sel = -1;;) {
        compute_cat_rows(&ctx);
        if (ctx.level == 1) {
            base_copy_z(bar, sizeof bar, _("Download / Import Base Rootfs Image: Choose a Distribution"));
            p.footer = _("Type to filter   Up/Down: choose   Enter: open / download / import   F5: refresh   Esc: back");
        } else {
            if (ctx.search) base_copy_z(bar, sizeof bar, _("Download Base Rootfs Image: All Images"));
            else snprintf(bar, sizeof bar, _("Download Base Rootfs Image: %.48s Versions"), ctx.open_os);
            p.footer = _("Type to filter   Up/Down: choose   Enter: download   F5: refresh   Esc: back to distributions");
        }
        p.initial = ctx.level == 1 ? level1_sel : -1;
        int chosen = -1, r = ui_pick_run(&p, &chosen);
        if (r == UI_FORM_QUIT) { closing = 1; return 0; }
        if (r != 1) { if (ctx.level == 2) { ctx.level = 1; continue; } return 0; }
        ctx.msg[0] = '\0';
        int mode;
        if (ctx.level == 2) {
            mode = chosen >= 0 && chosen < ctx.nrows ? ctx.rows[chosen] : -3;
        } else {
            level1_sel = chosen;
            int action = chosen - ctx.nos;
            if (action <= CAT_SEARCH) {
                ctx.search = chosen >= ctx.nos;
                base_copy_z(ctx.open_os, sizeof ctx.open_os, ctx.search ? "" : compute_catalog[ctx.os_first[chosen]].os);
                ctx.level = 2;
                continue;
            }
            if (action == CAT_REFRESH) { compute_cat_key(0, 0, -2, &ctx); continue; }
            mode = action == CAT_URL ? -1 : -2;
        }
        if (mode >= -2) {
            char name[68] = "", src[256] = "", sha[72] = "";
            int catalog = mode >= 0, url = mode == -1, ok = 1;
            const char *cancel = url || catalog ? _("Download cancelled.") : _("Import cancelled.");
            if (catalog) {
                const struct compute_catalog_entry *ce = &compute_catalog[mode];
                base_copy_z(src, sizeof src, ce->id);
                const char *raw = ce->alias[0] ? ce->alias : ce->id;
                size_t n = 0;
                for (size_t i = 0; raw[i] && n + 1 < sizeof name; i++) {
                    unsigned char c = (unsigned char)raw[i];
                    if (isalnum(c) || c == '.' || c == '_' || c == '-') name[n++] = (char)c;
                    else if ((c == '/' || c == ':') && n > 0 && name[n - 1] != '-') name[n++] = '-';
                }
                while (n > 0 && (name[n - 1] == '-' || name[n - 1] == '.')) n--;
                name[n] = '\0';
                if (!name[0] || !isalnum((unsigned char)name[0])) {
                    snprintf(name, sizeof name, "img-%.56s", raw);
                    for (size_t i = 0; name[i]; i++) if (!(isalnum((unsigned char)name[i]) || name[i] == '.' || name[i] == '_' || name[i] == '-')) name[i] = '-';
                }
            }
            if (!prompt(catalog ? _("Save image as (Enter for default): ") : _("Image name (letters, digits, . _ -): "), name, sizeof name) || !name[0]) {
                if (!catalog || !close_due()) set_notice(cancel);
                ok = 0;
            } else if (!base_valid_app_name(name, 0)) { set_notice(_("Invalid image name: letters, digits, . _ - only.")); ok = 0; }
            else if (!catalog) {
                if (!prompt(url ? _("HTTPS rootfs tarball URL (https://...): ") : _("Local image archive path: "), src, sizeof src) || !src[0]) {
                    set_notice(cancel); ok = 0;
                } else if (url ? strncmp(src, "https://", 8) != 0 : src[0] != '/') {
                    set_notice(url ? _("URL must start with https://.") : _("Source path must be an absolute path.")); ok = 0;
                } else {
                    prompt(url ? _("Expected SHA-256 (required): ") : _("Expected SHA-256 for image archive (required): "), sha, sizeof sha);
                    if (close_due()) return 0;
                    if (!sha[0]) { set_notice(_("A trusted SHA-256 is required for a custom image.")); ok = 0; }
                }
            }
            if (ok) {
                static const char *const scripts[] = {
                    "/usr/bin/sudo " LOCACHY_COMPUTE " image fetch \"$1\" --name \"$2\"",
                    "/usr/bin/sudo " LOCACHY_COMPUTE " image fetch --url \"$1\" --name \"$2\" --sha256 \"$3\"",
                    "/usr/bin/sudo " LOCACHY_COMPUTE " image import \"$1\" \"$2\" --sha256 \"$3\"",
                };
                char *const args[] = { catalog || url ? src : name, catalog || url ? name : src, catalog ? NULL : sha, NULL };
                int st = run_in_term_tool(args, scripts[catalog ? 0 : url ? 1 : 2], NULL,
                                          url ? "Enter: back. " : "Enter: back to Compute Manager. ", "Exit %d. ");
                load_compute_status();
                if (st == 0) {
                    if (out_name && out_size) base_copy_z(out_name, out_size, name);
                    noticef(catalog ? _("Downloaded image '%.40s' (catalog SHA-256 checked).") :
                            url ? _("Downloaded image '%.40s' (user SHA-256 checked).") : _("Imported image '%.40s' (user SHA-256 checked)."), name);
                    return 1;
                }
                noticef((catalog || url) ? _("Image download failed for '%.40s'.") : _("Image import failed for '%.40s'."), name);
            }
        }
        if (close_due()) return 0;
        base_copy_z(ctx.msg, sizeof ctx.msg, notice);
    }
}

static int compute_split_csv(const char *csv, size_t width, char out[][width], int max_items)
{
    int n = 0;
    for (const char *p = csv ? csv : ""; *p && n < max_items; ) {
        size_t len = strcspn(p, ",");
        if (len > 0) { size_t c = len < width ? len : width - 1; memcpy(out[n], p, c); out[n++][c] = '\0'; }
        p += len + (p[len] == ',');
    }
    return n;
}

/* ID-addressed spec list (host mounts, devices, VM virtiofs shares) for ui_form_run. */
struct compute_specs { char item[MAX_ENV_MOUNTS][160]; int n, id_base, colon; const char *flag, *fmt, *add, *ask, *bad; };

struct compute_vol_choice { char name[64], role[16], target[120], mode[4]; int on, mounted, storage_idx; };

static int compute_vol_choices(const char *csv, struct compute_vol_choice *out, int max)
{
    int n = 0;
    for (int i = 0; i < nstorage_vols && n < max; i++) {
        if (strcmp(storage_vols[i].role, "shared") && strcmp(storage_vols[i].role, "compute")) continue;
        struct compute_vol_choice *c = &out[n++];
        memset(c, 0, sizeof *c);
        base_copy_z(c->name, sizeof c->name, storage_vols[i].name);
        base_copy_z(c->role, sizeof c->role, storage_vols[i].role);
        snprintf(c->target, sizeof c->target, "/volumes/%.100s", c->name);
        base_copy_z(c->mode, sizeof c->mode, "rw");
        c->mounted = storage_vols[i].mounted;
        c->storage_idx = i;
    }
    char items[MAX_VOL_CHOICES][160];
    int nitems = compute_split_csv(csv, sizeof items[0], items, MAX_VOL_CHOICES);
    for (int k = 0; k < nitems; k++) {
        char *target = strchr(items[k], ':'), *mode = target ? strchr(target + 1, ':') : NULL;
        if (!target || !mode) continue;
        *target++ = '\0'; *mode++ = '\0';
        int j = 0;
        while (j < n && strcmp(out[j].name, items[k])) j++;
        if (j == n) {
            if (n >= max) continue;
            memset(&out[n], 0, sizeof out[n]);
            base_copy_z(out[n].name, sizeof out[n].name, items[k]);
            base_copy_z(out[n].role, sizeof out[n].role, "?");
            out[n++].storage_idx = -1;
        }
        out[j].on = 1;
        base_copy_z(out[j].target, sizeof out[j].target, target);
        base_copy_z(out[j].mode, sizeof out[j].mode, !strcmp(mode, "ro") ? "ro" : "rw");
    }
    return n;
}

static int compute_build_int_presets(const int *cands, size_t ncands, int cap, int min_val, int add_cap, int *out, int max)
{
    int n = 0;
    if (max <= 0) return 0;
    if (cap < min_val) cap = min_val;
    for (size_t i = 0; i < ncands && n < max; i++) if (cands[i] <= cap) out[n++] = cands[i];
    if (!n) out[n++] = min_val;
    else if (add_cap && out[n - 1] < cap && n < max) out[n++] = cap;
    return n;
}

static unsigned long long compute_host_mem_bytes(void)
{
    if (compute_snap.loaded && compute_snap.host_mem_bytes > 0) return compute_snap.host_mem_bytes;
    long p = sysconf(_SC_PHYS_PAGES), sz = sysconf(_SC_PAGESIZE);
    return (p > 0 && sz > 0) ? (unsigned long long)p * (unsigned long long)sz : 0;
}

static int compute_build_mem_presets(char out[][16], int max)
{
    static const int cands[] = { 1, 2, 4, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768, 1024 };
    if (max <= 0) return 0;
    int vals[MAX_DYN_PRESETS], g = (int)(compute_host_mem_bytes() / (1024ULL * 1024ULL * 1024ULL));
    int nv = compute_build_int_presets(cands, sizeof cands / sizeof *cands, g < 1 ? 1 : g > 1024 ? 1024 : g,
                                       1, 0, vals, max - 1 < MAX_DYN_PRESETS ? max - 1 : MAX_DYN_PRESETS);
    out[0][0] = '\0';
    for (int i = 0; i < nv; i++) snprintf(out[i + 1], 16, "%dG", vals[i]);
    return nv + 1;
}

static int compute_build_vm_cpu_presets(int *out, int max)
{
    static const int cands[] = { 1, 2, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256 };
    long onln = compute_snap.loaded && compute_snap.host_cpus > 0 ? compute_snap.host_cpus : sysconf(_SC_NPROCESSORS_ONLN);
    int hc = onln > 0 && onln <= 4096 ? (int)onln : 1;
    return compute_build_int_presets(cands, sizeof cands / sizeof *cands, hc > 256 ? 256 : hc, 1, 1, out, max);
}

static int compute_build_vm_mem_presets(int *out, int max)
{
    static const int cands[] = { 512, 1024, 2048, 4096, 8192, 12288, 16384, 24576, 32768, 49152, 65536, 131072, 262144, 524288, 1048576 };
    unsigned long long cap = compute_host_mem_bytes() / (1024ULL * 1024ULL);
    return compute_build_int_presets(cands, sizeof cands / sizeof *cands, cap > 1048576ULL ? 1048576 : (int)cap, 512, 0, out, max);
}

enum { VMR_MEM = 1, VMR_CPU, VMR_MICRO_MEM, VMR_MICRO_CPU };

/* Native number fields have irregular host presets; typed values must be
 * rejected, not clamped by the form's built-in integer editor. */
static int compute_resource_step(struct ui_field *field, enum ui_field_event event, const struct ui_input *in, void *arg)
{
    (void)in; (void)arg;
    int mem = field->id == VMR_MEM || field->id == VMR_MICRO_MEM;
    int dir = (event == UI_FIELD_ADJUST_RIGHT) - (event == UI_FIELD_ADJUST_LEFT);
    if (dir) {
        int presets[MAX_DYN_PRESETS];
        int n = mem ? compute_build_vm_mem_presets(presets, MAX_DYN_PRESETS) : compute_build_vm_cpu_presets(presets, MAX_DYN_PRESETS);
        *field->ival = cycle_numeric_choice(*field->ival, presets, n, dir, 1);
    } else if (event == UI_FIELD_ENTER) {
        char buf[24], *end;
        snprintf(buf, sizeof buf, "%d", *field->ival);
        if (!prompt(field->spec->prompt, buf, sizeof buf) || !buf[0]) return close_due() ? UI_FORM_QUIT : 1;
        long value = strtol(buf, &end, 10);
        if (end == buf || *end || value < field->min || value > field->max) {
            if (field->spec->hint) set_notice(field->spec->hint);
        } else {
            *field->ival = (int)value;
            if (field->id == VMR_MICRO_MEM) {
                unsigned long long host = compute_host_mem_bytes() / (1024ULL * 1024ULL);
                if (host && (unsigned long long)value > host) noticef(_("Warning: %ld MiB exceeds host RAM (%llu MiB)."), value, host);
            } else if (field->id == VMR_MICRO_CPU) {
                long onln = compute_snap.loaded && compute_snap.host_cpus > 0 ? compute_snap.host_cpus : sysconf(_SC_NPROCESSORS_ONLN);
                int host = onln > 0 && onln <= 4096 ? (int)onln : 1;
                if (value > host) noticef(_("Warning: %ld vCPUs exceeds host CPUs (%d)."), value, host);
            }
        }
    } else return 0;
    return 1;
}

static const struct ui_field_ops compute_resource_ops = { .step = compute_resource_step };

enum {
    CEF_NAME = 1, CEF_IMG, CEF_GPU, CEF_NET, CEF_MEM, CEF_CPU, CEF_WORKDIR, CEF_AUTOSTART, CEF_INIT, CEF_SUBMIT,
    CEF_VOL_BASE = 100, CEF_MNT_BASE = 200, CEF_DEV_BASE = 300,
    CVF_NAME = VMR_MICRO_CPU + 1, CVF_DISK, CVF_NET, CVF_SSH, CVF_SUBMIT, CVF_VOL_BASE = 100, CVF_SHARE_BASE = 200,
};

/* Unified field value validation for compute/VM forms via field->spec->group:
 * 0 = app/env/VM name, 1 = required absolute workdir, 2 = optional absolute base disk, 3 = VM safe path. */
static int compute_field_accept(const struct ui_field *field, const char *value, void *arg)
{
    (void)arg;
    int kind = field->spec ? field->spec->group : 0;
    if (kind == 1 || kind == 2) {
        if (!value[0]) return kind == 2;
        if (value[0] == '/') return 1;
        set_notice(kind == 1 ? _("Working directory must start with '/'.")
                             : _("Base disk path must be an absolute path starting with '/'."));
        return 0;
    }
    if (kind == 3) {
        if (!value[0] || (value[0] == '/' && !strpbrk(value, "\"'\n\r`$") && !strstr(value, "/../") &&
                          strcmp(value, "/..") && (strlen(value) < 3 || strcmp(value + strlen(value) - 3, "/..")))) return 1;
        set_notice(_("Path must be absolute without '..' or quotes."));
        return 0;
    }
    if (!value[0]) return 0;
    if (!base_valid_app_name(value, 0)) { set_notice(_("Invalid name: letters, digits, . _ - only.")); return 0; }
    return 1;
}
static const struct ui_field_ops compute_text_ops = { .accept = compute_field_accept };

enum compute_volume_kind { VOLUME_VIRTIOFS, VOLUME_BIND, VOLUME_BIND_RUNNING };
struct compute_form_rows {
    const struct ui_field_spec *fixed;
    size_t count;
    unsigned mode;
    struct compute_specs *specs;
    struct compute_vol_choice *vols;
    enum compute_volume_kind volume_kind;
    int vol_base, nvols, nspecs, submit;
    const char *save;
};

static int compute_form_extra(const struct ui_field *field, char *buf, size_t size, void *arg)
{
    const struct compute_form_rows *r = arg;
    int i = field->id - r->vol_base;
    buf[0] = '\0';
    if (i >= 0 && i < r->nvols) {
        const struct compute_vol_choice *v = &r->vols[i];
        const char *status = v->storage_idx < 0 ? _("not listed by storage") :
            v->mounted ? _("MOUNTED") : _("UNMOUNTED - m: mount");
        if (r->volume_kind != VOLUME_VIRTIOFS)
            snprintf(buf, size, _("Storage volume:     [%c] %-18.18s -> %-24.24s %s (%s, %s)"),
                     v->on ? 'x' : ' ', v->name, v->target, !strcmp(v->mode, "ro") ? _("read-only") : _("read-write"), v->role, status);
        else snprintf(buf, size, _("Storage volume:     [%c] %-18.18s (virtiofs tag: %-18.18s, %s)"),
                      v->on ? 'x' : ' ', v->name, v->name, status);
    } else for (int k = 0; k < r->nspecs; k++) {
        const struct compute_specs *s = &r->specs[k];
        int off = field->id - s->id_base;
        if (off >= 0 && off < s->n) { snprintf(buf, size, _(s->fmt), s->item[off]); break; }
        if (off == MAX_ENV_MOUNTS) { base_copy_z(buf, size, _(s->add)); break; }
    }
    if (r->volume_kind == VOLUME_BIND_RUNNING) {
        size_t len = strlen(buf);
        snprintf(buf + len, size - len, "  %s", _("[after a stop]"));
    }
    return 0;
}

static int compute_form_picker(int id, int key, int mods, int dir, void *arg)
{
    struct compute_form_rows *r = arg;
    int i = id - r->vol_base;
    int enter = key == '\n' || key == ' ' || key == K_POINTER;
    if (i < 0 || i >= r->nvols) {
        int action = key_list_action(key, mods), remove = action == ACT_DELETE || action == ACT_DELETE_PERMANENT;
        if (!enter && !remove) return 0;
        for (int k = 0; k < r->nspecs; k++) {
            struct compute_specs *s = &r->specs[k];
            int off = id - s->id_base;
            if (remove && off >= 0 && off < s->n) {
                noticef(_("Removed %.140s from this form."), s->item[off]);
                s->n--;
                memmove(s->item[off], s->item + off + 1, (size_t)(s->n - off) * sizeof s->item[0]);
                return 1;
            }
            if (enter && off == MAX_ENV_MOUNTS) {
                char text[160] = "";
                if (s->n >= MAX_ENV_MOUNTS) noticef(_("This list is full (%d entries)."), MAX_ENV_MOUNTS);
                else if (prompt(_(s->ask), text, sizeof text) && text[0]) {
                    if (text[0] == '/' && (!s->colon || strchr(text, ':'))) base_copy_z(s->item[s->n++], sizeof s->item[0], text);
                    else set_notice(_(s->bad));
                }
                return close_due() ? UI_FORM_QUIT : 1;
            }
        }
        return 0;
    }
    struct compute_vol_choice *v = &r->vols[i];
    if (key == 'm' || key == 'M') {
        if (v->storage_idx >= 0) storage_volume_action(v->storage_idx, 'm');
        load_storage_status();
        if (r->volume_kind != VOLUME_VIRTIOFS) load_compute_status();
        for (int j = 0; j < r->nvols; j++) {
            struct compute_vol_choice *vol = &r->vols[j];
            vol->storage_idx = -1; vol->mounted = 0;
            for (int k = 0; k < nstorage_vols; k++) if (!strcmp(storage_vols[k].name, vol->name)) {
                vol->storage_idx = k; vol->mounted = storage_vols[k].mounted; break;
            }
        }
    } else if (r->volume_kind != VOLUME_VIRTIOFS && (key == 'r' || key == 'R')) {
        base_copy_z(v->mode, sizeof v->mode, !strcmp(v->mode, "ro") ? "rw" : "ro");
        noticef(_("Volume '%.32s' becomes %s at %.60s (press Save to apply)."),
                v->name, !strcmp(v->mode, "ro") ? _("read-only") : _("read-write"), v->target);
    } else if (dir || enter) {
        v->on = !v->on;
        if (r->volume_kind != VOLUME_VIRTIOFS && v->on && v->storage_idx >= 0 && !v->mounted)
            noticef(_("Volume '%.32s' is not mounted yet — press m to mount it before saving."), v->name);
    } else return 0;
    return 1;
}

/* --- Container Settings form (ui_form_run: field.id, validate, on_action, tab_nav) --- */
struct compute_env_ctx {
    struct compute_form_rows rows;
    const struct compute_env_row *orig;
    int img_idx, want_gpu, want_net, autostart;
    char ename[68], img[68], mem_max[32], cpu_max[32], workdir[120], init[PATH_MAX];
    struct compute_vol_choice vols[MAX_VOL_CHOICES];
    struct compute_specs specs[2];
};

static void compute_env_set_image(struct compute_env_ctx *c, int k, const char *fetched)
{
    if (fetched) {
        for (int i = 0; i < compute_snap.nimages; i++)
            if (!strcmp(compute_snap.images[i].name, fetched)) { k = i; break; }
        if (k < 0) { base_copy_z(c->img, sizeof c->img, fetched); return; }
    }
    c->img_idx = k;
    base_copy_z(c->img, sizeof c->img, compute_snap.images[k].name);
    base_copy_z(c->init, sizeof c->init, compute_snap.images[k].guest_init);
}

static int compute_env_extra(const struct ui_field *field, char *buf, size_t size, void *arg)
{
    const struct compute_env_ctx *c = arg;
    int id = field->id;
    if (id == CEF_IMG) snprintf(buf, size, _("Base rootfs image:  < %.48s >  (%d available, d: download)"), c->img, compute_snap.nimages);
    else if (id == CEF_CPU) {
        unsigned long long q, p;
        char value[64];
        if (sscanf(field->text, "%llu %llu", &q, &p) == 2 && p > 0 && q > 0 && !(q % p))
            snprintf(value, sizeof value, P_("%llu core (%s)", "%llu cores (%s)", q / p), q / p, field->text);
        else base_copy_z(value, sizeof value, field->text[0] ? field->text : field->empty_hint);
        snprintf(buf, size, "%s  %s", field->label, value);
    }
    return 0;
}

static int compute_limit_step(struct ui_field *field, enum ui_field_event event, const struct ui_input *in, void *arg)
{
    (void)in; (void)arg;
    int dir = (event == UI_FIELD_ADJUST_RIGHT) - (event == UI_FIELD_ADJUST_LEFT);
    if (!dir) return 0;
    union { char mem[MAX_DYN_PRESETS][16], cpu[MAX_DYN_PRESETS][24]; } presets;
    int mem = field->id == CEF_MEM, n;
    if (mem) n = compute_build_mem_presets(presets.mem, MAX_DYN_PRESETS);
    else {
        int cores[MAX_DYN_PRESETS], nc = compute_build_vm_cpu_presets(cores, MAX_DYN_PRESETS - 1);
        presets.cpu[0][0] = '\0';
        for (int k = 0; k < nc; k++) snprintf(presets.cpu[k + 1], 24, "%d 100000", cores[k] * 100000);
        n = nc + 1;
    }
    const char *start = mem ? (const char *)presets.mem : (const char *)presets.cpu;
    size_t stride = mem ? sizeof presets.mem[0] : sizeof presets.cpu[0];
    int i = cycle_step(field->text, start, stride, n, dir);
    base_copy_z(field->text, field->text_size, mem ? presets.mem[i] : presets.cpu[i]);
    return 1;
}

static int compute_env_picker(int id, int key, int mods, int dir, void *arg)
{
    struct compute_env_ctx *c = arg;
    int act = key == '\n' || key == ' ' || key == K_POINTER;
    int image = id == CEF_IMG && !c->orig && (act || dir), next = -1, n = compute_snap.nimages;
    for (int s = 1; image && n > 0 && s <= n; s++) {
        int k = ((c->img_idx + (dir < 0 ? -s : s)) % n + n) % n;
        const char *v = compute_snap.images[k].verification;
        if (!strcmp(v, "catalog-sha256") || !strcmp(v, "user-sha256")) { next = k; break; }
    }
    if (key == 'd' || key == 'D' || (image && act && (next < 0 || next == c->img_idx))) {
        char fetched[68] = "";
        if (compute_fetch_image_screen(fetched, sizeof fetched) && !c->orig && fetched[0]) compute_env_set_image(c, -1, fetched);
        return close_due() ? UI_FORM_QUIT : 1;
    }
    if (!image) return compute_form_picker(id, key, mods, dir, arg);
    if (next >= 0 && next != c->img_idx) compute_env_set_image(c, next, NULL);
    return 1;
}

static int compute_env_submit(void *arg)
{
    struct compute_env_ctx *c = arg;
    if (!base_valid_app_name(c->ename, 0)) { set_notice(_("Invalid container name.")); return 0; }
    if (!c->orig && !base_valid_app_name(c->img, 0)) { set_notice(_("Select or download a base rootfs image first.")); return 0; }
    const struct compute_env_row *o = c->orig;
    if (c->workdir[0] != '/' && (!o || strcmp(c->workdir, o->workdir))) {
        set_notice(_("Working directory must start with '/'.")); return 0;
    }
    if (c->init[0] && c->init[0] != '/') { set_notice(_("Guest init must be an absolute path inside the container.")); return 0; }
    char *argv[24 + 2 * (MAX_VOL_CHOICES + 2 * MAX_ENV_MOUNTS)], vols[MAX_VOL_CHOICES][200];
    int n = 0, nvols = 0;
    argv[n++] = LOCACHY_COMPUTE; argv[n++] = "env"; argv[n++] = o ? "set" : "create"; argv[n++] = c->ename;
    if (!o) { argv[n++] = "--image"; argv[n++] = c->img; }
    if (!o || o->gpu != c->want_gpu) argv[n++] = c->want_gpu ? "--gpu" : "--no-gpu";
    const char *const opts[][3] = {
        { "--net", c->want_net ? "locachy-net" : "none", o ? o->net : NULL },
        { "--memory", c->mem_max, o ? o->memory_max : NULL },
        { "--cpu", c->cpu_max, o ? o->cpu_max : NULL },
        { "--workdir", c->workdir, o ? o->workdir : NULL },
        { "--init", c->init, o ? o->init : "" },
    };
    for (size_t k = 0; k < sizeof opts / sizeof *opts; k++) {
        if (opts[k][2] && !strcmp(opts[k][1], opts[k][2])) continue;
        argv[n++] = (char *)opts[k][0]; argv[n++] = (char *)opts[k][1];
    }
    if (!o || o->autostart != c->autostart) argv[n++] = c->autostart ? "--autostart" : "--no-autostart";
    for (int i = 0; i < c->rows.nvols; i++)
        if (c->vols[i].on) snprintf(vols[nvols++], sizeof vols[0], "%.63s:%.119s:%.3s", c->vols[i].name, c->vols[i].target, c->vols[i].mode);
    const struct { const char *clear, *flag, *now, *items; size_t stride; int n; } lists[] = {
        { "--clear-volumes", "--volume", o ? o->volumes : NULL, vols[0], sizeof vols[0], nvols },
        { "--clear-mounts", c->specs[0].flag, o ? o->mounts : NULL, c->specs[0].item[0], sizeof c->specs[0].item[0], c->specs[0].n },
        { "--clear-devices", c->specs[1].flag, o ? o->devices : NULL, c->specs[1].item[0], sizeof c->specs[1].item[0], c->specs[1].n },
    };
    for (size_t k = 0; k < sizeof lists / sizeof *lists; k++) {
        if (lists[k].now) {
            char parsed[MAX_VOL_CHOICES + 1][240];
            int m = compute_split_csv(lists[k].now, sizeof parsed[0], parsed, MAX_VOL_CHOICES + 1), same = m <= MAX_VOL_CHOICES;
            for (int pass = 0; same && pass < 2; pass++)
                for (int i = 0; same && i < (pass ? m : lists[k].n); i++) {
                    const char *item = pass ? parsed[i] : lists[k].items + (size_t)i * lists[k].stride;
                    int j = 0, count = pass ? lists[k].n : m;
                    while (j < count && strcmp(item, pass ? lists[k].items + (size_t)j * lists[k].stride : parsed[j])) j++;
                    if (j == count) same = 0;
                }
            if (same) continue;
            argv[n++] = (char *)lists[k].clear;
        }
        for (int i = 0; i < lists[k].n; i++) { argv[n++] = (char *)lists[k].flag; argv[n++] = (char *)lists[k].items + (size_t)i * lists[k].stride; }
    }
    argv[n] = NULL;
    if (o && n == 4) { noticef(_("Nothing changed in container '%.40s'."), c->ename); return 1; }
    return compute_run_notice(argv, o ? _("Saved settings for container '%.40s'.") : _("Created compute container '%.40s'."),
                              _("Save failed: %.140s"), c->ename, _("Stop, then save")) == 0 || close_due();
}

static int compute_form_fields(struct ui_field *out, int max, void *draft)
{
    struct compute_form_rows *r = draft;
    if (max <= 0) return 0;
    int n = ui_form_emit_fields(out, max - 1, r->fixed, r->count, draft, r->mode, draft);
    for (int i = 0; i < n; i++) if (out[i].id == VMR_MICRO_MEM) out[i].unit = " MiB";
    static const struct ui_field_ops extra = { .format = compute_form_extra };
    static const struct ui_field_spec extra_spec = { .ops = &extra };
    struct ui_field action = { .kind = UI_FIELD_ACTION, .spec = &extra_spec, .spec_arg = draft };
    for (int i = 0; i < r->nvols && n < max - 1; i++) {
        action.id = r->vol_base + i;
        out[n++] = action;
    }
    for (int k = 0; k < r->nspecs; k++) {
        const struct compute_specs *spec = &r->specs[k];
        for (int i = 0; i <= spec->n && n < max - 1; i++) {
            action.id = spec->id_base + (i == spec->n ? MAX_ENV_MOUNTS : i);
            out[n++] = action;
        }
    }
    static const struct ui_field_spec submit = { .kind = UI_FIELD_SUBMIT };
    out[n++] = (struct ui_field){ .id = r->submit, .kind = UI_FIELD_SUBMIT, .label = r->save, .spec = &submit };
    return n;
}

static int compute_env_form(const struct compute_env_row *existing)
{
    int editing = existing != NULL;
    if (!editing && compute_snap.nimages == 0) {
        char fetched[68] = "";
        if (!compute_fetch_image_screen(fetched, sizeof fetched) || compute_snap.nimages == 0) {
            if (!notice[0]) set_notice(_("Download or import a base image first."));
            return 0;
        }
    }
    load_storage_status();
    struct compute_env_ctx ctx = { .orig = existing, .want_gpu = compute_gpu ? 1 : 0, .want_net = 1 };
    base_copy_z(ctx.workdir, sizeof ctx.workdir, "/root");
    ctx.rows.nvols = compute_vol_choices(editing ? existing->volumes : "", ctx.vols, MAX_VOL_CHOICES);
    ctx.specs[0] = (struct compute_specs){ .id_base = CEF_MNT_BASE, .colon = 1, .flag = "--mount",
        .fmt = N_("Host mount:         %.140s  (Delete: remove)"), .add = N_("[ + Add extra host directory mount (host:container:rw)... ]"),
        .ask = N_("Mount spec (/host/path:/container/path[:ro|:rw], read-only unless :rw): "), .bad = N_("Expected /host/path:/container/path[:ro|:rw].") };
    ctx.specs[1] = (struct compute_specs){ .id_base = CEF_DEV_BASE, .flag = "--device",
        .fmt = N_("Device:             %.140s  (Delete: remove)"), .add = N_("[ + Add host character device (/dev/host[:/dev/container])... ]"),
        .ask = N_("Character device (/dev/host[:/dev/container]; the same path if no container path): "), .bad = N_("Expected an absolute device path: /dev/host[:/dev/container].") };
    if (editing) {
        base_copy_z(ctx.ename, sizeof ctx.ename, existing->name); base_copy_z(ctx.img, sizeof ctx.img, existing->image);
        ctx.want_gpu = existing->gpu != 0; ctx.autostart = existing->autostart; ctx.want_net = strcmp(existing->net, "none") != 0;
        base_copy_z(ctx.mem_max, sizeof ctx.mem_max, existing->memory_max); base_copy_z(ctx.cpu_max, sizeof ctx.cpu_max, existing->cpu_max);
        base_copy_z(ctx.workdir, sizeof ctx.workdir, existing->workdir[0] ? existing->workdir : "/");
        base_copy_z(ctx.init, sizeof ctx.init, existing->init);
        ctx.specs[0].n = compute_split_csv(existing->mounts, sizeof ctx.specs[0].item[0], ctx.specs[0].item, MAX_ENV_MOUNTS);
        ctx.specs[1].n = compute_split_csv(existing->devices, sizeof ctx.specs[1].item[0], ctx.specs[1].item, MAX_ENV_MOUNTS);
    } else {
        if (!compute_snap.nenvs) base_copy_z(ctx.ename, sizeof ctx.ename, "compute");
        else snprintf(ctx.ename, sizeof ctx.ename, "compute%d", compute_snap.nenvs + 1);
        for (int k = 0; k < compute_snap.nimages; k++) {
            const char *v = compute_snap.images[k].verification;
            if (!strcmp(v, "catalog-sha256") || !strcmp(v, "user-sha256")) { compute_env_set_image(&ctx, k, NULL); break; }
        }
        const char *cvol = compute_storage_name();
        for (int i = 0; i < ctx.rows.nvols; i++)
            if (ctx.vols[i].mounted && ((cvol[0] && !strcmp(ctx.vols[i].name, cvol)) || !strcmp(ctx.vols[i].role, "compute")))
                ctx.vols[i].on = 1;
    }
    char bar[128], info0[256];
    int running = editing && existing->running == COMPUTE_ENV_RUNNING;
    snprintf(bar, sizeof bar, editing ? _("Container Settings: %.40s") : _("New Compute Container"), ctx.ename);
    snprintf(info0, sizeof info0, _("Host GPU: %s   CDI GPU devices: %d (%.60s)"),
             compute_gpu ? _("enabled") : _("disabled"), compute_snap.gpu_devices,
             compute_snap.gpu_kinds[0] ? compute_snap.gpu_kinds :
             compute_snap.gpu_error[0] ? compute_snap.gpu_error : _("no CDI spec in /etc/cdi or /var/run/cdi"));
    const char *info1 = editing && existing->running == COMPUTE_ENV_UNKNOWN ? _("status unavailable") :
        running ? _("Memory and CPU limits apply to the whole container. Stop it to change instance settings (Save offers it).") :
        editing ? _("Editing container settings keeps all installed packages and files in its OS layer intact.") :
            _("Configure one container below: pick image, GPU, network, and mounted storage volumes, then Save.");
    static const struct ui_field_ops extra_ops = { .format = compute_env_extra };
    static const struct ui_field_ops mem_ops = { .step = compute_limit_step };
    static const struct ui_field_ops cpu_ops = { .step = compute_limit_step, .format = compute_env_extra };
    const char *stop = running ? _("[after a stop]") : "";
    char gpu_label[2][160], net_label[2][160], mem_label[128], cpu_label[128], init_label[128];
    const char *const gpu[] = { gpu_label[0], gpu_label[1] }, *const net[] = { net_label[0], net_label[1] };
    const struct { char *buf; size_t size; const char *label; } stop_labels[] = {
        { gpu_label[0], sizeof gpu_label[0], _("OFF (CPU only)") },
        { gpu_label[1], sizeof gpu_label[1], _("ON (the CDI specs' GPU devices)") },
        { net_label[0], sizeof net_label[0], _("none (offline / isolated)") },
        { net_label[1], sizeof net_label[1], _("locachy-net (Internet & Tailscale)") },
        { mem_label, sizeof mem_label, _("Memory limit:") }, { cpu_label, sizeof cpu_label, _("CPU limit:") },
        { init_label, sizeof init_label, _("Guest init path:") },
    };
    for (size_t i = 0; i < sizeof stop_labels / sizeof *stop_labels; i++)
        snprintf(stop_labels[i].buf, stop_labels[i].size, "%s%s%s", stop_labels[i].label, running ? "  " : "", stop);
    const struct ui_field_spec fixed[] = {
        { .id = CEF_NAME, .kind = UI_FIELD_TEXT, .label = _("Name:"), .flags = editing ? UI_FIELD_READONLY : 0, .ops = &compute_text_ops,
            .offset = offsetof(struct compute_env_ctx, ename), .size = sizeof ctx.ename, .prompt = _("Container name: ") },
        { .id = CEF_IMG, .kind = UI_FIELD_ACTION, .modes = 1, .ops = &extra_ops },
        { .id = CEF_IMG, .kind = UI_FIELD_TEXT, .modes = 2, .flags = UI_FIELD_READONLY, .label = _("Base rootfs image:"),
            .offset = offsetof(struct compute_env_ctx, img), .size = sizeof ctx.img },
        { .id = CEF_GPU, .kind = UI_FIELD_CHOICE, .label = _("GPU passthrough:"), .options = gpu, .noptions = 2,
            .offset = offsetof(struct compute_env_ctx, want_gpu), .size = sizeof ctx.want_gpu },
        { .id = CEF_NET, .kind = UI_FIELD_CHOICE, .label = _("Network access:"), .options = net, .noptions = 2,
            .offset = offsetof(struct compute_env_ctx, want_net), .size = sizeof ctx.want_net },
        { .id = CEF_MEM, .kind = UI_FIELD_TEXT, .label = mem_label, .hint = _("unlimited"), .ops = &mem_ops,
            .offset = offsetof(struct compute_env_ctx, mem_max), .size = sizeof ctx.mem_max,
            .prompt = _("Memory limit (e.g. 16G, empty = unlimited): ") },
        { .id = CEF_CPU, .kind = UI_FIELD_TEXT, .label = cpu_label, .hint = _("unlimited"), .ops = &cpu_ops,
            .offset = offsetof(struct compute_env_ctx, cpu_max), .size = sizeof ctx.cpu_max,
            .prompt = _("CPU quota (e.g. '800000 100000', empty = unlimited): ") },
        { .id = CEF_WORKDIR, .group = 1, .kind = UI_FIELD_TEXT, .label = _("Local command working directory:"), .ops = &compute_text_ops,
            .offset = offsetof(struct compute_env_ctx, workdir), .size = sizeof ctx.workdir,
            .prompt = _("Working directory for local commands (absolute guest path): ") },
        { .id = CEF_AUTOSTART, .kind = UI_FIELD_TOGGLE, .label = _("Start at boot:"),
            .offset = offsetof(struct compute_env_ctx, autostart), .size = sizeof ctx.autostart },
        { .id = CEF_INIT, .kind = UI_FIELD_TEXT, .label = init_label, .prompt = _("Guest init path:"),
            .offset = offsetof(struct compute_env_ctx, init), .size = sizeof ctx.init,
            .hint = _("Blank if the image has its own startup command; otherwise use an absolute guest path.") },
    };
    ctx.rows = (struct compute_form_rows){ .fixed = fixed, .count = sizeof fixed / sizeof *fixed,
        .mode = editing ? 2 : 1, .specs = ctx.specs, .nspecs = 2, .vols = ctx.vols,
        .volume_kind = running ? VOLUME_BIND_RUNNING : VOLUME_BIND,
        .vol_base = CEF_VOL_BASE, .nvols = ctx.rows.nvols, .submit = CEF_SUBMIT,
        .save = editing ? _("Save Container Settings") : _("Save & Create Container") };
    struct ui_form f = {
        .bar_title = bar, .info = { info0, info1, _("Tip: Left/Right toggles options, Enter edits or runs action, d downloads another image.") },
        .footer = _("Up/Down: move   Left/Right: change   Enter: edit/save   r: volume read-only   d: download image   Esc: cancel"),
        .initial_sel = editing ? 2 : 0, .show_back = 1, .tab_nav = 1, .notice = notice, .notice_size = sizeof notice,
        .rebuild = compute_form_fields, .on_action = compute_env_picker,
        .on_submit = compute_env_submit, .on_help = pick_wrap_help, .arg = &ctx,
    };
    int result = ui_form_run(&f);
    if (result == UI_FORM_QUIT) closing = 1;
    return result == 1;
}

/* --- Micro-VM Creation form (ui_form_run: field.id, validate, on_action, tab_nav) --- */
struct compute_vm_ctx {
    struct compute_form_rows rows;
    int mem_mb, cpus, net_user;
    struct compute_vol_choice vols[MAX_STORAGE_VOLS];
    char name[68], disk[256], ssh_user[64];
    struct compute_specs shares;
};

static int compute_vm_submit(void *arg)
{
    struct compute_vm_ctx *c = arg;
    if (!base_valid_app_name(c->name, 0)) { set_notice(_("Invalid VM name.")); return 0; }
    if (c->disk[0] != '/') { set_notice(_("Specify an absolute path to a base qcow2 disk first.")); return 0; }
    char mem_s[24], cpu_s[16], *argv[16 + 2 * (MAX_STORAGE_VOLS + MAX_ENV_MOUNTS)];
    snprintf(mem_s, sizeof mem_s, "%d", c->mem_mb); snprintf(cpu_s, sizeof cpu_s, "%d", c->cpus);
    int ac = 0;
    argv[ac++] = LOCACHY_COMPUTE; argv[ac++] = "vm"; argv[ac++] = "create"; argv[ac++] = c->name;
    argv[ac++] = "--disk"; argv[ac++] = c->disk; argv[ac++] = "--memory-mb"; argv[ac++] = mem_s;
    argv[ac++] = "--cpus"; argv[ac++] = cpu_s; argv[ac++] = "--net"; argv[ac++] = c->net_user ? "user" : "none";
    if (c->ssh_user[0]) { argv[ac++] = "--ssh-user"; argv[ac++] = c->ssh_user; }
    for (int i = 0; i < c->rows.nvols; i++) if (c->vols[i].on) { argv[ac++] = "--volume"; argv[ac++] = c->vols[i].name; }
    for (int i = 0; i < c->shares.n; i++) { argv[ac++] = (char *)c->shares.flag; argv[ac++] = c->shares.item[i]; }
    argv[ac] = NULL;
    return compute_run_notice(argv, _("Created compute micro-VM '%.40s'."), _("Create VM failed: %.140s"), c->name, NULL) == 0;
}

/* --- Compute Node Manager (ui_app_run + ui_confirm_repeat) --- */
enum compute_mgr_kind {
    CMR_DEFAULT, CMR_DEFAULT_SETUP, CMR_ENV, CMR_ENV_ERROR, CMR_NEW_ENV,
    CMR_IMAGE, CMR_NEW_IMAGE, CMR_VM, CMR_NEW_VM, CMR_STORAGE, CMR_SSH_CONFIG, CMR_PAIR, CMR_PORT
};
enum { CMR_REP_RESET = 1, CMR_REP_DEL, CMR_REP_STOP };
struct compute_mgr_row { int kind, arg; };
struct compute_mgr_ctx { struct compute_mgr_row rows[UI_FORM_MAX_FIELDS]; int nrows, penv; struct ui_repeat repeat; char info[3][280]; };

static void compute_mgr_update_info(struct compute_mgr_ctx *c)
{
    const char *svol = compute_storage_name();
    char sz1[24], sz2[24], env_count[64], paired_s[40], gpubuf[128];
    if (compute_snap.nenvs_unknown) snprintf(env_count, sizeof env_count, _("%d envs (running count unavailable)"), compute_snap.nenvs);
    else snprintf(env_count, sizeof env_count, _("%d/%d envs"), compute_snap.nenvs_running, compute_snap.nenvs);
    if (!compute_snap.loaded) {
        base_copy_z(c->info[0], sizeof c->info[0], _("Status unavailable (locachy-compute status failed)"));
        base_copy_z(c->info[1], sizeof c->info[1], _("Storage: status unavailable   GPU: status unavailable"));
        base_copy_z(c->info[2], sizeof c->info[2], _("Inventory: status unavailable"));
        return;
    }
    if (compute_snap.paired_peers < 0) base_copy_z(paired_s, sizeof paired_s, _("unknown (root required)"));
    else snprintf(paired_s, sizeof paired_s, "%d", compute_snap.paired_peers);
    snprintf(c->info[0], sizeof c->info[0], _("API: %s (port %d, %s)   Paired: %s   Host SSH: ssh -p %d %.32s"),
             !compute_on ? _("OFF") : compute_snap.daemon_running ? _("ON / running") : _("ON (daemon not running)"),
             compute_snap.port, compute_bind_tb ? _("Tailscale+TB") : _("Tailscale"), paired_s,
             compute_snap.ssh_port, compute_snap.ssh_prefix[0] ? compute_snap.ssh_prefix : "locachy");
    char *st = c->info[1];
    size_t st_sz = sizeof c->info[1];
    if (compute_snap.storage_error[0] || compute_snap.storage_nosuid) {
        int w = snprintf(st, st_sz, "%s   ", compute_snap.storage_error[0] ? _("Podman store: status unavailable") : _("Podman store: nosuid"));
        if (w > 0 && (size_t)w < st_sz) { st += w; st_sz -= (size_t)w; }
    }
    if (svol[0] ? compute_snap.storage_mounted : compute_snap.storage_total > 0) {
        text_human_size((long long)compute_snap.storage_free, sz1, sizeof sz1);
        text_human_size((long long)compute_snap.storage_total, sz2, sizeof sz2);
        if (svol[0]) snprintf(st, st_sz, _("Storage: %.32s [MOUNTED]  %s free / %s  (%.70s)"), svol, sz1, sz2, compute_snap.storage_base);
        else snprintf(st, st_sz, _("Storage: root disk (%s free / %s)   base: %.80s"), sz1, sz2, compute_snap.storage_base);
    } else if (svol[0]) snprintf(st, st_sz, _("Storage: %.32s [UNMOUNTED]  press m to mount   %.80s"), svol, compute_snap.storage_error);
    else base_copy_z(st, st_sz, _("Storage: root disk (/var/lib/locachy/compute)"));
    if (compute_snap.gpu_devices > 0) snprintf(gpubuf, sizeof gpubuf, _("GPU:%s (%d CDI: %.40s)"), compute_gpu ? _("ON") : _("OFF"), compute_snap.gpu_devices, compute_snap.gpu_kinds);
    else if (compute_snap.gpu_error[0]) snprintf(gpubuf, sizeof gpubuf, _("GPU:%s (CDI err: %.50s)"), compute_gpu ? _("ON") : _("OFF"), compute_snap.gpu_error);
    else snprintf(gpubuf, sizeof gpubuf, _("GPU:%s (no CDI spec)"), compute_gpu ? _("ON") : _("OFF"));
    if (compute_snap.inventory_error[0]) snprintf(c->info[2], sizeof c->info[2], _("%s   Inventory unavailable: %.90s"), gpubuf, compute_snap.inventory_error);
    else snprintf(c->info[2], sizeof c->info[2], _("%s   Inventory: %d images, %s, %d/%d VMs"), gpubuf, compute_snap.nimages, env_count, compute_snap.nvms_running, compute_snap.nvms);
}

static int compute_mgr_format(int idx, char *buf, size_t size, void *arg)
{
    const struct compute_mgr_ctx *c = arg;
    const struct compute_mgr_row *mr = &c->rows[idx];
    const char *svol = compute_storage_name();
    const struct compute_env_row *e = (mr->kind == CMR_DEFAULT || mr->kind == CMR_ENV || mr->kind == CMR_ENV_ERROR) ? &compute_snap.envs[mr->arg] : NULL;
    char since[64] = "";
    const char *estate = !e ? "" : e->running == COMPUTE_ENV_RUNNING ? _("RUNNING") : e->running == COMPUTE_ENV_STOPPED ? _("stopped") : _("status unavailable");
    if (e && e->running == COMPUTE_ENV_RUNNING)
        snprintf(since, sizeof since, _("pid %d since %.24s"), e->pid, e->since);
    switch (mr->kind) {
    case CMR_DEFAULT:
        snprintf(buf, size, compute_snap.nenvs > 1 ?
                 _("Default   > %-18.18s  %-7s  img=%-16.16s  GPU:%-3s  net=%-11.11s  (Left/Right: switch)") :
                 _("Default   > %-18.18s  %-7s  img=%-16.16s  GPU:%-3s  net=%-11.11s"),
                 e->name, estate, e->image, e->gpu ? _("ON") : _("OFF"), e->net);
        return THEME_ACCENT_TEXT;
    case CMR_DEFAULT_SETUP: base_copy_z(buf, size, _("+ Set up the default working container...")); return THEME_ACCENT_TEXT;
    case CMR_ENV:
        snprintf(buf, size, _("Env       %c %-18.18s  %-7s  img=%-16.16s  GPU:%-3s  net=%-11.11s  mem=%-6.6s  %-38.38s  dev=%.80s"),
                 mr->arg == c->penv ? '*' : ' ', e->name, estate, e->image,
                 e->gpu ? _("ON") : _("OFF"), e->net, e->memory_max[0] ? e->memory_max : "-", since, e->devices[0] ? e->devices : "-");
        return 0;
    case CMR_ENV_ERROR:
        snprintf(buf, size, e->running == COMPUTE_ENV_UNKNOWN ? _("          Container status unavailable: %.160s  (Enter: view and copy)")
                                                              : _("          Start at boot failed: %.160s  (Enter: view and copy)"), e->error);
        return THEME_ERROR;
    case CMR_NEW_ENV: base_copy_z(buf, size, _("+ New container...")); return THEME_ACCENT_TEXT;
    case CMR_IMAGE: {
        const struct compute_img_row *im = &compute_snap.images[mr->arg];
        snprintf(buf, size, _("Image     %-20.20s  [%-14.14s]  %-19.19s  %.45s"),
                 im->name, im->verification[0] ? im->verification : "not recorded", im->imported_at, im->source);
        return 0;
    }
    case CMR_NEW_IMAGE: base_copy_z(buf, size, _("+ Download or import a rootfs image...")); return THEME_ACCENT_TEXT;
    case CMR_VM: {
        const struct compute_vm_row *v = &compute_snap.vms[mr->arg];
        if (v->ssh_port > 0) snprintf(buf, size, _("Micro-VM  %-18.18s  %-7s  %5d MiB  %2d vCPU  ssh=127.0.0.1:%d"), v->name, v->running ? _("RUNNING") : _("stopped"), v->memory_mb, v->cpus, v->ssh_port);
        else snprintf(buf, size, _("Micro-VM  %-18.18s  %-7s  %5d MiB  %2d vCPU"), v->name, v->running ? _("RUNNING") : _("stopped"), v->memory_mb, v->cpus);
        return 0;
    }
    case CMR_NEW_VM: base_copy_z(buf, size, _("+ Create compute micro-VM...")); return THEME_ACCENT_TEXT;
    case CMR_STORAGE:
        if (!compute_snap.loaded) base_copy_z(buf, size, _("Storage: status unavailable"));
        else if (!svol[0]) base_copy_z(buf, size, _("Storage: root disk (configure under Storage > Storage Volumes)"));
        else snprintf(buf, size, compute_snap.storage_mounted ? _("Storage volume '%.32s' [MOUNTED]  (Enter: unmount)")
                                                              : _("Storage volume '%.32s' [UNMOUNTED]  (Enter: mount)"), svol);
        return 0;
    case CMR_SSH_CONFIG: base_copy_z(buf, size, _("View / copy host and VM SSH config")); return 0;
    case CMR_PAIR: base_copy_z(buf, size, _("Pair a compute client (locachy-pair)...")); return 0;
    case CMR_PORT: snprintf(buf, size, _("HTTPS API port: %d  (rc.conf compute_port; Enter: change)"), compute_snap.port); break;
    }
    return 0;
}

static void compute_set_default(const char *name)
{
    if (rc_save_notice("compute_default_env", name) < 0) return;
    base_copy_z(compute_default_env, sizeof compute_default_env, name);
    noticef(_("Default working container set to '%.40s'."), name);
}

static int compute_mgr_rebuild(struct compute_mgr_ctx *c)
{
    c->penv = compute_snap.nenvs > 0 ? 0 : -1;
    for (int i = 0; compute_default_env[0] && i < compute_snap.nenvs; i++)
        if (!strcmp(compute_snap.envs[i].name, compute_default_env)) { c->penv = i; break; }
    compute_mgr_update_info(c);
    int n = 0;
    const struct { int kind, count; } groups[] = {
        { c->penv >= 0 ? CMR_DEFAULT : CMR_DEFAULT_SETUP, 1 },
        { CMR_ENV, compute_snap.nenvs }, { CMR_NEW_ENV, 1 },
        { CMR_IMAGE, compute_snap.nimages }, { CMR_NEW_IMAGE, 1 }, { CMR_VM, compute_snap.nvms },
        { CMR_NEW_VM, 1 }, { CMR_STORAGE, 1 }, { CMR_SSH_CONFIG, 1 }, { CMR_PAIR, 1 }, { CMR_PORT, 1 },
    };
    for (size_t g = 0; g < sizeof groups / sizeof *groups; g++)
        for (int i = 0, kind = groups[g].kind; i < groups[g].count && n < UI_FORM_MAX_FIELDS; i++) {
            c->rows[n++] = (struct compute_mgr_row){ kind, kind == CMR_DEFAULT ? c->penv : i };
            if (kind == CMR_ENV && n < UI_FORM_MAX_FIELDS && (compute_snap.envs[i].error[0] || compute_snap.envs[i].running == COMPUTE_ENV_UNKNOWN))
                c->rows[n++] = (struct compute_mgr_row){ CMR_ENV_ERROR, i };
        }
    c->nrows = n;
    return n;
}

static void compute_mgr_draw_header(struct ui_rect area, void *arg)
{
    const struct compute_mgr_ctx *c = arg;
    screen_fill(area.col, area.row, area.cols, area.rows, SELECTION);
    for (int i = 0; i < 3 && i < area.rows; i++) {
        char fit[320]; ui_fit(fit, sizeof fit, c->info[i], area.cols > 4 ? area.cols - 4 : 1, 0);
        screen_text(area.col + 2, area.row + i, fit, i == 0 ? FG : DIM, SELECTION);
    }
}

static void compute_mgr_draw_row(int i, struct ui_rect area, int selected, int focused, void *arg)
{
    (void)focused;
    char line[384], fit[384];
    int role = compute_mgr_format(i, line, sizeof line, arg);
    ui_fit(fit, sizeof fit, line, area.cols > 5 ? area.cols - 5 : 1, 0);
    uint32_t bg = selected ? ACCENT : BG, fg = selected ? ON_ACCENT : (role > 0 && role < THEME_ROLE_COUNT ? theme_rgb((enum theme_role)role, FG) : FG);
    screen_fill(area.col, area.row, area.cols, 1, bg);
    screen_text(area.col + 3, area.row, fit, fg, bg);
}

static int compute_mgr_event(struct ui_app *app, enum ui_app_event ev, int index, int key, int mods,
                             const struct ui_pointer *ptr, void *arg)
{
    (void)ptr;
    struct compute_mgr_ctx *c = arg;
    if (ev == UI_APP_EV_SELECT) { ui_repeat_clear(&c->repeat); return UI_APP_REDRAW; }
    const struct compute_mgr_row *cur = index >= 0 && index < c->nrows ? &c->rows[index] : NULL;
    int kind = cur ? cur->kind : -1;
    if (ev == UI_APP_EV_BUTTON && index == 1) return UI_APP_EXIT;
    if (ev == UI_APP_EV_ACTIVATE && cur) {
        ui_repeat_clear(&c->repeat);
        switch (cur->kind) {
        case CMR_DEFAULT:
        case CMR_ENV: {
            const struct compute_env_row *e = &compute_snap.envs[cur->arg];
            if (!compute_env_known(e)) break;
            char name[64]; base_copy_z(name, sizeof name, e->name);
            run_in_term_tool((char *const[]){ name, NULL }, LOCACHY_COMPUTE " shell --kind env \"$1\"", NULL, "Enter: back. ", "Shell exited (%d). ");
            load_compute_status();
            break;
        }
        case CMR_ENV_ERROR: {
            const struct compute_env_row *env = &compute_snap.envs[cur->arg];
            char title[96];
            snprintf(title, sizeof title, env->running == COMPUTE_ENV_UNKNOWN ? _("Container status unavailable: %.40s") : _("Start at boot failed: %.40s"), env->name);
            compute_view_text(title, env->error);
            break;
        }
        case CMR_DEFAULT_SETUP:
        case CMR_NEW_ENV: compute_env_form(NULL); break;
        case CMR_IMAGE: {
            const struct compute_img_row *im = &compute_snap.images[cur->arg];
            const char *badge = im->verification[0] ? im->verification : "not recorded";
            if (im->sha256_short[0]) noticef(_("Image '%.32s' [%s, sha256=%.16s] (imported %.20s, from %.50s)."), im->name, badge, im->sha256_short, im->imported_at, im->source);
            else noticef(_("Image '%.32s' [%s] (imported %.20s, from %.60s)."), im->name, badge, im->imported_at, im->source);
            break;
        }
        case CMR_NEW_IMAGE: compute_fetch_image_screen(NULL, 0); load_compute_status(); break;
        case CMR_VM: {
            struct compute_vm_row v = compute_snap.vms[cur->arg];
            if (!v.running) compute_run_notice((char *const[]){ LOCACHY_COMPUTE, "vm", "start", v.name, NULL }, _("Started VM '%.32s'."), _("Start VM failed: %.120s"), v.name, NULL);
            else { run_in_term_tool((char *const[]){ v.name, NULL }, "/usr/bin/sudo " LOCACHY_COMPUTE " shell --kind vm \"$1\"", NULL, "Enter: back. ", "VM shell exited (%d). "); load_compute_status(); }
            break;
        }
        case CMR_NEW_VM: {
            struct compute_vm_ctx vctx = { .mem_mb = 4096, .cpus = 4, .net_user = 1 };
            int presets[MAX_DYN_PRESETS], n = compute_build_vm_mem_presets(presets, MAX_DYN_PRESETS);
            if (n > 0 && vctx.mem_mb > presets[n - 1]) vctx.mem_mb = presets[n - 1];
            n = compute_build_vm_cpu_presets(presets, MAX_DYN_PRESETS);
            if (n > 0 && vctx.cpus > presets[n - 1]) vctx.cpus = presets[n - 1];
            base_copy_z(vctx.name, sizeof vctx.name, "vm1");
            load_storage_status();
            vctx.rows.nvols = compute_vol_choices("", vctx.vols, MAX_STORAGE_VOLS);
            vctx.shares = (struct compute_specs){ .id_base = CVF_SHARE_BASE, .colon = 1, .flag = "--share",
                .fmt = N_("Host share:         %.140s  (Delete: remove)"), .add = N_("[ + Add virtiofs directory share (/host/dir:tag[:ro|:rw])... ]"),
                .ask = N_("Share spec (/host/dir:tag[:ro|:rw], read-only unless :rw): "), .bad = N_("Expected /host/dir:tag[:ro|:rw].") };
            notice[0] = '\0';
            const char *const net[] = { _("none (offline / isolated)"), _("user (loopback SSH forwarded)") };
            const struct ui_field_spec fixed[] = {
                { .id = CVF_NAME, .kind = UI_FIELD_TEXT, .label = _("VM name:"), .ops = &compute_text_ops,
                    .offset = offsetof(struct compute_vm_ctx, name), .size = sizeof vctx.name },
                { .id = CVF_DISK, .group = 2, .kind = UI_FIELD_TEXT, .label = _("Base qcow2 disk:"), .hint = _("(Enter: path to read-only .qcow2)"), .ops = &compute_text_ops,
                    .offset = offsetof(struct compute_vm_ctx, disk), .size = sizeof vctx.disk, .prompt = _("Absolute path to base qcow2 image: ") },
                { .id = VMR_MICRO_MEM, .kind = UI_FIELD_INT, .label = _("Memory:"), .ops = &compute_resource_ops,
                    .offset = offsetof(struct compute_vm_ctx, mem_mb), .size = sizeof vctx.mem_mb, .min = 256, .max = 1048576,
                    .prompt = _("Memory in MiB (256..1048576): "), .hint = _("Memory must be between 256 and 1048576 MiB.") },
                { .id = VMR_MICRO_CPU, .kind = UI_FIELD_INT, .label = _("vCPUs:"), .ops = &compute_resource_ops,
                    .offset = offsetof(struct compute_vm_ctx, cpus), .size = sizeof vctx.cpus, .min = 1, .max = 256,
                    .prompt = _("vCPU count (1..256): "), .hint = _("vCPUs must be between 1 and 256.") },
                { .id = CVF_NET, .kind = UI_FIELD_CHOICE, .label = _("Network:"), .options = net, .noptions = 2,
                    .offset = offsetof(struct compute_vm_ctx, net_user), .size = sizeof vctx.net_user },
                { .id = CVF_SSH, .kind = UI_FIELD_TEXT, .label = _("SSH user (opt.):"), .hint = _("(auto)"),
                    .offset = offsetof(struct compute_vm_ctx, ssh_user), .size = sizeof vctx.ssh_user, .prompt = _("SSH login username (empty = auto): ") },
            };
            vctx.rows = (struct compute_form_rows){ .fixed = fixed, .count = sizeof fixed / sizeof *fixed,
                .specs = &vctx.shares, .nspecs = 1, .vols = vctx.vols, .vol_base = CVF_VOL_BASE, .nvols = vctx.rows.nvols,
                .submit = CVF_SUBMIT, .save = _("Create Compute Micro-VM") };
            struct ui_form f = {
                .bar_title = _("New Compute Micro-VM"),
                .info = {
                    _("KVM micro-VM with CoW qcow2 overlay over a read-only base disk (virtio-blk + virtiofs)."),
                    _("Supports loopback SSH forwarding (--net user) and optional export to Home desktop."),
                    _("Tip: Left/Right changes values, Enter edits or toggles, Delete removes a share."),
                },
                .footer = _("Up/Down: move   Left/Right: change   Enter: edit/create   Esc: cancel"),
                .show_back = 1, .tab_nav = 1, .notice = notice, .notice_size = sizeof notice,
                .rebuild = compute_form_fields, .on_action = compute_form_picker,
                .on_submit = compute_vm_submit, .on_help = pick_wrap_help, .arg = &vctx,
            };
            if (ui_form_run(&f) == UI_FORM_QUIT) closing = 1;
            break;
        }
        case CMR_STORAGE: compute_mount_storage_action(); load_compute_status(); break;
        case CMR_SSH_CONFIG: compute_view_ssh_config(); break;
        case CMR_PAIR: {
            if (access(LOCACHY_PAIR, X_OK) != 0) { noticef(_("%s is not installed."), "locachy-pair"); break; }
            char name[68] = "";
            if (!prompt(_("Client peer name (e.g. macbook): "), name, sizeof name) || !name[0]) set_notice(_("Pairing cancelled."));
            else if (!base_valid_app_name(name, 0)) set_notice(_("Invalid peer name: letters, digits, . _ - only."));
            else {
                int st = run_in_term_tool((char *const[]){ name, NULL }, "/usr/bin/sudo " LOCACHY_PAIR " add --scope compute --name \"$1\"", NULL, "Copy the token/bundle above onto your client. Enter: back. ", NULL);
                load_paired_peers(); load_compute_status();
                noticef(st == 0 ? _("Paired compute client %.40s.") : _("Client pairing did not finish."), name);
            }
            break;
        }
        case CMR_PORT: {
            char buf[16];
            snprintf(buf, sizeof buf, "%d", compute_snap.port);
            if (!prompt_validated(_("Compute HTTPS API port (1..65535): "), buf, sizeof buf, 0, NULL, NULL,
                                  valid_tcp_port, _("The port must be a number from 1 to 65535."))) break;
            long v = strtol(buf, NULL, 10);
            if (rc_save_int("compute_port", (int)v) < 0) break;
            load_compute_status();
            if (submit_tb_sync()) noticef(_("Compute HTTPS API port set to %ld (served from the API's next start); updating firewall..."), v);
            break;
        }
        }
    } else if (ev == UI_APP_EV_KEY) {
        int act = key_list_action(key, mods);
        if (key == K_LEFT || key == K_RIGHT) {
            ui_repeat_clear(&c->repeat);
            if (kind != CMR_DEFAULT || compute_snap.nenvs < 2) return UI_APP_CONT;
            int n = compute_snap.nenvs;
            compute_set_default(compute_snap.envs[(c->penv + (key == K_RIGHT ? 1 : n - 1)) % n].name);
        } else {
            if (act == ACT_DELETE || act == ACT_DELETE_PERMANENT) { key = K_DEL; act = ACT_NONE; }
            if (act != ACT_NONE || (key >= ' ' && key < 0x7F && (mods & (KEYS_ALT | KEYS_META)))) return UI_APP_CONT;
            int ckey = (key >= 'A' && key <= 'Z') ? key + ('a' - 'A') : key;
            enum { ROW_ENV = (1 << CMR_ENV) | (1 << CMR_DEFAULT), ROW_VM = 1 << CMR_VM };
            static const struct { int key; unsigned rows; int repeat; } keys[] = {
                { 'r', 0, 0 }, { 'm', 0, 0 }, { 'c', 0, 0 },
                { 'e', ROW_ENV, 0 }, { 'p', 1 << CMR_ENV, 0 }, { 't', ROW_ENV, 0 }, { 'a', ROW_VM, 0 },
                { 's', ROW_ENV | ROW_VM, 1 }, { 'x', ROW_ENV | ROW_VM, 1 },
                { K_DEL, (1 << CMR_ENV) | (1 << CMR_IMAGE) | ROW_VM, 1 },
            };
            size_t i = 0;
            while (i < sizeof keys / sizeof *keys && keys[i].key != ckey) i++;
            if (i == sizeof keys / sizeof *keys || (keys[i].rows && (!cur || !(keys[i].rows & (1u << kind)))))
                return UI_APP_CONT;
            if (!keys[i].repeat) ui_repeat_clear(&c->repeat);
            char name[64], rid[80];
            if (ckey == 'r') { load_storage_status(); load_compute_status(); set_notice(compute_snap.loaded ? _("Refreshed Compute Node status.") : _("Compute Node status unavailable.")); }
            else if (ckey == 'm') { compute_mount_storage_action(); load_compute_status(); }
            else if (ckey == 'c') { compute_view_ssh_config(); }
            else if (ckey == 'e') { struct compute_env_row env = compute_snap.envs[cur->arg]; if (compute_env_known(&env)) compute_env_form(&env); }
            else if (ckey == 'p') { compute_set_default(compute_snap.envs[cur->arg].name); }
            else if (ckey == 't') {
                if (compute_env_known(&compute_snap.envs[cur->arg])) {
                    base_copy_z(name, sizeof name, compute_snap.envs[cur->arg].name);
                    int st = run_in_term_tool((char *const[]){ name, NULL }, "printf '==> Checking the CDI GPU devices inside compute container %s ...\\n\\n' \"$1\"; /usr/bin/sudo " LOCACHY_COMPUTE " gpu-test \"$1\"", NULL, "Enter: back to Compute Manager. ", "Exit %d. ");
                    load_compute_status();
                    noticef(st == 0 ? _("GPU test succeeded in '%.40s': every CDI device node and mount is there.")
                                    : _("GPU test failed in '%.40s' (exit %d): see its output; check the CDI spec and the driver."), name, st);
                }
            } else if (ckey == 'a') { base_copy_z(name, sizeof name, compute_snap.vms[cur->arg].name);
                compute_run_notice((char *const[]){ LOCACHY_COMPUTE, "vm", "export-app", name, "--display", "gtk", "--freeze", "qmp", "--network", "1", NULL },
                                   _("Exported VM '%.32s' to Home (see Compute & VMs > Virtual Machines)."), _("Export failed: %.120s"), name, NULL);
            } else if (ckey == 's') {
                if (kind == CMR_VM) {
                    ui_repeat_clear(&c->repeat); base_copy_z(name, sizeof name, compute_snap.vms[cur->arg].name);
                    compute_run_notice((char *const[]){ LOCACHY_COMPUTE, "vm", "stop", name, NULL }, _("Stopped VM '%.32s'."), _("Stop VM failed: %.120s"), name, NULL);
                } else if (compute_env_known(&compute_snap.envs[cur->arg])) {
                    const struct compute_env_row *e = &compute_snap.envs[cur->arg];
                    base_copy_z(name, sizeof name, e->name);
                    if (e->running == COMPUTE_ENV_RUNNING) {
                        if (ui_confirm_repeat(&c->repeat, CMR_REP_STOP, name, NULL) != 1)
                            noticef(_("Press s again to stop '%.32s' and end all guest sessions and processes."), name);
                        else compute_run_notice((char *const[]){ LOCACHY_COMPUTE, "env", "stop", name, NULL }, _("Container '%.32s' is stopped."), _("Stop failed: %.120s"), name, NULL);
                    } else { ui_repeat_clear(&c->repeat); compute_run_notice((char *const[]){ LOCACHY_COMPUTE, "env", "start", name, NULL }, _("Container '%.32s' is running."), _("Start failed: %.120s"), name, NULL); }
                }
            } else {
                if ((kind != CMR_DEFAULT && kind != CMR_ENV) || compute_env_known(&compute_snap.envs[cur->arg])) {
                    int is_reset = ckey == 'x';
                    const char *what = kind == CMR_VM ? "vm" : kind == CMR_IMAGE ? "image" : "env";
                    base_copy_z(name, sizeof name, kind == CMR_VM ? compute_snap.vms[cur->arg].name : kind == CMR_IMAGE ? compute_snap.images[cur->arg].name : compute_snap.envs[cur->arg].name);
                    snprintf(rid, sizeof rid, "%s:%s", what, name);
                    if (!is_reset && kind == CMR_VM && compute_snap.vms[cur->arg].running) { ui_repeat_clear(&c->repeat); noticef(_("Stop VM '%.32s' (s) before removing it."), name); }
                    else if (ui_confirm_repeat(&c->repeat, is_reset ? CMR_REP_RESET : CMR_REP_DEL, rid, NULL) != 1)
                        noticef(is_reset ? _("Press x again to reset '%.32s' (discards its writable changes; base image and volumes stay).")
                                         : _("Press Delete again to remove '%.32s'."), name);
                    else compute_run_notice((char *const[]){ LOCACHY_COMPUTE, (char *)what, is_reset ? "reset" : "remove", name, NULL },
                                            is_reset ? _("Reset '%.32s'.") : _("Removed '%.32s'."), is_reset ? _("Reset failed: %.120s") : _("Remove failed: %.120s"),
                                            name, !strcmp(what, "env") ? (is_reset ? _("Stop, then reset") : _("Stop, then remove")) : NULL);
                }
            }
        }
    } else return UI_APP_CONT;
    if (close_due()) return UI_APP_QUIT;
    app->list_count = compute_mgr_rebuild(c);
    app->list_sel = base_clamp(app->list_sel, 0, c->nrows > 0 ? c->nrows - 1 : 0);
    return UI_APP_REDRAW;
}

static void manage_compute_node(void)
{
    if (access(LOCACHY_COMPUTE, X_OK) != 0) { noticef(_("%s is not installed."), "locachy-compute"); return; }
    load_storage_status(); load_compute_status();
    struct compute_mgr_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    compute_mgr_rebuild(&ctx);
    notice[0] = '\0';
    struct ui_app_button btns[1] = { { 1, _("Back"), 0 } };
    struct ui_app app = {
        .bar_title = _("Compute Node Manager"), .header_rows = 3, .draw_header = compute_mgr_draw_header,
        .list_count = ctx.nrows, .draw_row = compute_mgr_draw_row, .notice = notice, .buttons = btns, .nbuttons = 1,
        .footer = _("Enter: open (local shell for containers)  m: mount/unmount  e: edit  p: default  t: GPU  s: start/stop  a: Home  x: reset  Del: rm  r: refresh  Esc: back"),
        .focus = UI_FOCUS_LIST, .esc_exits = 1, .timeout_ms = -1,
        .on_event = compute_mgr_event, .on_help = pick_wrap_help, .arg = &ctx,
    };
    int r = ui_app_run(&app);
    ui_repeat_clear(&ctx.repeat);
    if (r == UI_FORM_QUIT) { closing = 1; return; }
    if (!compute_snap.loaded) set_notice(_("Compute Node status unavailable."));
    else if (compute_snap.inventory_error[0]) noticef(_("Compute Node inventory unavailable: %.160s"), compute_snap.inventory_error);
    else noticef(_("Compute Node: %d images, %d envs, %d VMs."), compute_snap.nimages, compute_snap.nenvs, compute_snap.nvms);
}
