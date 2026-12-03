/* Interactive Compute Node Manager, Image Downloader, Container Settings Form,
 * and Client SSH Config viewer for settings.c.
 * Included directly by settings.c after storage, SSH, and clipboard helpers. */

#ifndef LOCACHY_COMPUTE
#define LOCACHY_COMPUTE "/usr/local/bin/locachy-compute"
#endif

#define MAX_COMPUTE_ITEMS 64
#define MAX_ENV_MOUNTS 12
#define MAX_CATALOG_ITEMS 256
#define MAX_DYN_PRESETS 16
#define COMPUTE_ENV_INIT_ROW 8
#define COMPUTE_ENV_VOL_ROW (COMPUTE_ENV_INIT_ROW + 1)

struct compute_img_row {
    char name[64], imported_at[32], source[160], verification[24], sha256_short[20], catalog_product[96];
    char guest_init[PATH_MAX]; /* the rootfs's own init found at import; empty: none found */
};
enum compute_env_state { COMPUTE_ENV_UNKNOWN = -1, COMPUTE_ENV_STOPPED, COMPUTE_ENV_RUNNING };
struct compute_env_row {
    char name[64], image[64], net[24], since[32];
    char volumes[240], mounts[240], devices[240], memory_max[32], cpu_max[32], workdir[120];
    char error[240]; /* instance status error or last start-at-boot failure */
    char init[PATH_MAX]; /* explicit guest init for a rootfs archive */
    enum compute_env_state running;
    int gpu, pid, connections, autostart; /* connections: -1 when not reported */
};
struct compute_job_row {
    char job_id[64], env[64], state[24], exit_code[16], cmd[128];
};
struct compute_vm_row {
    char name[64], ssh_user[64];
    int running, memory_mb, cpus, ssh_port;
};
struct compute_catalog_entry {
    char id[96], label[96], alias[64], version[32], sha256_prefix[20], host[80];
    char os[48], release_title[64]; /* the catalog's own names; os groups the picker */
    char release_version[32];        /* from the release or a numeric alias; empty: none */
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
    struct compute_job_row jobs[MAX_COMPUTE_ITEMS];
    int njobs, njobs_running;
    struct compute_vm_row vms[MAX_COMPUTE_ITEMS];
    int nvms, nvms_running;
};

static struct compute_snapshot compute_snap;
static struct compute_catalog_entry compute_catalog[MAX_CATALOG_ITEMS];
static int ncompute_catalog, compute_catalog_loaded;
static char compute_catalog_err[256];

static void compute_copy_field(char *dst, size_t size, const char *src)
{
    if (!size) return;
    snprintf(dst, size, "%.*s", (int)(size - 1), src ? src : "");
}

static int compute_cycle_int(int cur, const int *vals, int n, int dir)
{
    if (n <= 0) return cur;
    int i = 0;
    for (int k = 0; k < n; k++) {
        if (vals[k] == cur) { i = k; break; }
    }
    return vals[(i + (dir < 0 ? n - 1 : 1)) % n];
}

static int compute_cycle_str(const char *cur, const char *vals, size_t stride, int n, int dir)
{
    if (n <= 0) return 0;
    int i = 0;
    for (int k = 0; k < n; k++) {
        if (strcmp(cur, vals + (size_t)k * stride) == 0) { i = k; break; }
    }
    return (i + (dir < 0 ? n - 1 : 1)) % n;
}

static void compute_parse_status_tsv(const char *tsv)
{
    static const struct { const char *key; size_t off, size; } meta_strs[] = {
        { "storage_volume",  offsetof(struct compute_snapshot, storage_volume),  sizeof compute_snap.storage_volume },
        { "storage_base",    offsetof(struct compute_snapshot, storage_base),    sizeof compute_snap.storage_base },
        { "storage_error",   offsetof(struct compute_snapshot, storage_error),   sizeof compute_snap.storage_error },
        { "inventory_error", offsetof(struct compute_snapshot, inventory_error), sizeof compute_snap.inventory_error },
        { "gpu_kinds",       offsetof(struct compute_snapshot, gpu_kinds),       sizeof compute_snap.gpu_kinds },
        { "gpu_error",       offsetof(struct compute_snapshot, gpu_error),       sizeof compute_snap.gpu_error },
        { "ssh_prefix",      offsetof(struct compute_snapshot, ssh_prefix),      sizeof compute_snap.ssh_prefix },
    };
    memset(&compute_snap, 0, sizeof compute_snap);
    compute_snap.gpu_enabled = 1;
    compute_snap.paired_peers = -1;
    compute_snap.ssh_port = 22;
    if (!tsv || !tsv[0]) return;

    char *copy = strdup(tsv);
    if (!copy) return;
    int saw_storage_mounted = 0;
    for (char *line = copy; line && *line; ) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        char *cols[20] = { 0 }; /* past ncol: NULL, which compute_copy_field reads as "" */
        int ncol = base_split_tsv(line, cols, 20);

        if (ncol >= 3 && strcmp(cols[0], "meta") == 0) {
            compute_snap.loaded = 1;
            const char *k = cols[1], *v = cols[2];
            int matched = 0;
            for (size_t i = 0; i < sizeof meta_strs / sizeof *meta_strs; i++) {
                if (strcmp(k, meta_strs[i].key) == 0) {
                    compute_copy_field((char *)&compute_snap + meta_strs[i].off, meta_strs[i].size, v);
                    matched = 1;
                    break;
                }
            }
            if (matched) {}
            else if (strcmp(k, "daemon_running") == 0) compute_snap.daemon_running = atoi(v) != 0;
            else if (strcmp(k, "port") == 0 && atoi(v) > 0) compute_snap.port = atoi(v);
            else if (strcmp(k, "gpu_enabled") == 0) compute_snap.gpu_enabled = atoi(v) != 0;
            else if (strcmp(k, "host_mem_bytes") == 0) compute_snap.host_mem_bytes = strtoull(v, NULL, 10);
            else if (strcmp(k, "host_cpus") == 0 && atoi(v) > 0) compute_snap.host_cpus = atoi(v);
            else if (strcmp(k, "storage_mounted") == 0) { compute_snap.storage_mounted = atoi(v) != 0; saw_storage_mounted = 1; }
            else if (strcmp(k, "storage_nosuid") == 0) compute_snap.storage_nosuid = atoi(v) != 0;
            else if (strcmp(k, "storage_free") == 0) compute_snap.storage_free = strtoull(v, NULL, 10);
            else if (strcmp(k, "storage_total") == 0) compute_snap.storage_total = strtoull(v, NULL, 10);
            else if (strcmp(k, "gpu_devices") == 0) compute_snap.gpu_devices = atoi(v);
            else if (strcmp(k, "paired_peers") == 0) compute_snap.paired_peers = atoi(v);
            else if (strcmp(k, "ssh_port") == 0 && atoi(v) > 0) compute_snap.ssh_port = atoi(v);
        } else if (ncol >= 4 && strcmp(cols[0], "image") == 0 && compute_snap.nimages < MAX_COMPUTE_ITEMS) {
            struct compute_img_row *r = &compute_snap.images[compute_snap.nimages++];
            compute_copy_field(r->name, sizeof r->name, cols[1]);
            compute_copy_field(r->imported_at, sizeof r->imported_at, cols[2]);
            compute_copy_field(r->source, sizeof r->source, cols[3]);
            compute_copy_field(r->verification, sizeof r->verification, cols[4]);
            compute_copy_field(r->sha256_short, sizeof r->sha256_short, cols[5]);
            compute_copy_field(r->guest_init, sizeof r->guest_init, ncol > 6 ? cols[6] : ""); /* older rows: none */
            compute_copy_field(r->catalog_product, sizeof r->catalog_product, ncol > 7 ? cols[7] : "");
        } else if (ncol >= 5 && strcmp(cols[0], "env") == 0 && compute_snap.nenvs < MAX_COMPUTE_ITEMS) {
            /* name image gpu net volumes mounts memory cpu workdir, then its
             * instance: running pid since connections, then devices, autostart,
             * status or autostart error and guest init. Older rows omit these fields. */
            struct compute_env_row *r = &compute_snap.envs[compute_snap.nenvs++];
            compute_copy_field(r->name, sizeof r->name, cols[1]);
            compute_copy_field(r->image, sizeof r->image, cols[2]);
            r->gpu = atoi(cols[3]) != 0;
            compute_copy_field(r->net, sizeof r->net, cols[4]);
            compute_copy_field(r->volumes, sizeof r->volumes, cols[5]);
            compute_copy_field(r->mounts, sizeof r->mounts, cols[6]);
            compute_copy_field(r->memory_max, sizeof r->memory_max, cols[7]);
            compute_copy_field(r->cpu_max, sizeof r->cpu_max, cols[8]);
            compute_copy_field(r->workdir, sizeof r->workdir, (cols[9] && cols[9][0]) ? cols[9] : "/");
            const char *state = ncol > 10 ? cols[10] : NULL;
            if (!state) r->running = COMPUTE_ENV_STOPPED; /* legacy rows predate runtime state */
            else if (state[0] == '1' && !state[1]) r->running = COMPUTE_ENV_RUNNING;
            else if (state[0] == '0' && !state[1]) r->running = COMPUTE_ENV_STOPPED;
            else r->running = COMPUTE_ENV_UNKNOWN;
            r->pid = ncol > 11 && cols[11][0] ? atoi(cols[11]) : 0;
            compute_copy_field(r->since, sizeof r->since, ncol > 12 ? cols[12] : "");
            char *end = NULL;
            long count = ncol > 13 && cols[13][0] ? strtol(cols[13], &end, 10) : -1;
            r->connections = end && end != (ncol > 13 ? cols[13] : NULL) && !*end && count >= 0 && count <= INT_MAX ? (int)count : -1;
            compute_copy_field(r->devices, sizeof r->devices, ncol > 14 ? cols[14] : "");
            r->autostart = ncol > 15 && cols[15][0] && atoi(cols[15]) != 0;
            compute_copy_field(r->error, sizeof r->error, ncol > 16 ? cols[16] : "");
            compute_copy_field(r->init, sizeof r->init, ncol > 17 ? cols[17] : "");
            compute_snap.nenvs_running += r->running == COMPUTE_ENV_RUNNING;
            compute_snap.nenvs_unknown += r->running == COMPUTE_ENV_UNKNOWN;
        } else if (ncol >= 6 && strcmp(cols[0], "job") == 0 && compute_snap.njobs < MAX_COMPUTE_ITEMS) {
            struct compute_job_row *r = &compute_snap.jobs[compute_snap.njobs++];
            compute_copy_field(r->job_id, sizeof r->job_id, cols[1]);
            compute_copy_field(r->env, sizeof r->env, cols[2]);
            compute_copy_field(r->state, sizeof r->state, cols[3]);
            compute_copy_field(r->exit_code, sizeof r->exit_code, cols[4]);
            compute_copy_field(r->cmd, sizeof r->cmd, cols[5]);
            if (strcmp(r->state, "running") == 0) compute_snap.njobs_running++;
        } else if (ncol >= 7 && strcmp(cols[0], "vm") == 0 && compute_snap.nvms < MAX_COMPUTE_ITEMS) {
            struct compute_vm_row *r = &compute_snap.vms[compute_snap.nvms++];
            compute_copy_field(r->name, sizeof r->name, cols[1]);
            r->running = atoi(cols[2]) != 0;
            r->memory_mb = atoi(cols[3]);
            r->cpus = atoi(cols[4]);
            r->ssh_port = atoi(cols[5]);
            compute_copy_field(r->ssh_user, sizeof r->ssh_user, cols[6]);
            if (r->running) compute_snap.nvms_running++;
        }
        line = nl ? nl + 1 : NULL;
    }
    if (compute_snap.loaded && !saw_storage_mounted) compute_snap.storage_mounted = 1;
    if (compute_snap.loaded && !compute_snap.storage_mounted && !compute_snap.inventory_error[0]) {
        compute_copy_field(compute_snap.inventory_error, sizeof compute_snap.inventory_error,
                           compute_snap.storage_error[0] ? compute_snap.storage_error : _("Compute storage is not mounted."));
    }
    free(copy);
}

static void load_compute_status(void)
{
    static char buf[32768];
    buf[0] = '\0';
    if (access(LOCACHY_COMPUTE, X_OK) != 0) {
        compute_parse_status_tsv("");
        return;
    }
    char *const argv[] = { LOCACHY_COMPUTE, "status", "--tsv", NULL };
    command_output(argv, buf, sizeof buf);
    compute_parse_status_tsv(buf);
}

/* Direct execution helpers for non-interactive locachy-compute commands.
 * compute_exec_split() keeps stdout and stderr strictly separated via
 * base_run_capture so errors never corrupt structured stdout.
 * Tests may override via SETTINGS_COMPUTE_RUN and/or SETTINGS_COMPUTE_SPLIT. */
static int compute_exec(char *const argv[], char *out, size_t out_size);
static int compute_exec_split(char *const argv[], char *out, size_t out_size, char *err, size_t err_size);
#ifndef SETTINGS_COMPUTE_RUN
#define SETTINGS_COMPUTE_RUN
static int compute_exec_split(char *const argv[], char *out, size_t out_size, char *err, size_t err_size)
{
    int rc = base_run_capture(argv, out, out_size, err, err_size, 30000);
    for (int k = 0; k < 2; k++) { /* trailing CR/LF of stdout and stderr, as the old splitter cut them */
        char *s = k ? err : out;
        size_t n = s ? strlen(s) : 0;
        while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = '\0';
    }
    return (rc >= 0 && rc < 128) ? rc : -1;
}

static int compute_exec(char *const argv[], char *out, size_t out_size)
{
    char errbuf[256] = "";
    int rc = compute_exec_split(argv, out, out_size, errbuf, sizeof errbuf);
    if (rc != 0 && out && out_size > 0 && !out[0] && errbuf[0]) {
        compute_copy_field(out, out_size, errbuf);
    }
    return rc;
}
#else
#ifndef SETTINGS_COMPUTE_SPLIT
static int compute_exec_split(char *const argv[], char *out, size_t out_size, char *err, size_t err_size)
{
    if (out && out_size > 0) out[0] = '\0';
    if (err && err_size > 0) err[0] = '\0';
    int rc = compute_exec(argv, out, out_size);
    if (rc != 0 && err && err_size > 0 && out && out[0]) {
        compute_copy_field(err, err_size, out);
        out[0] = '\0';
    }
    return rc;
}
#endif
#endif

/* Scrollable full-screen text viewer, selectable and copyable (client SSH
 * config, job logs, a refusal's message). */
static void compute_view_text_screen(const char *title, const char *text)
{
    const char *body = (text && text[0]) ? text : _("(empty)");
    if (ui_text_view(title, NULL, body, body, pick_wrap_help, NULL) == UI_FORM_QUIT) {
        closing = 1;
    }
}

static const char *compute_env_state_label(enum compute_env_state state)
{
    if (state == COMPUTE_ENV_RUNNING) return _("RUNNING");
    if (state == COMPUTE_ENV_STOPPED) return _("stopped");
    return _("status unavailable");
}

static int compute_env_state_known(const struct compute_env_row *e)
{
    if (e->running != COMPUTE_ENV_UNKNOWN) return 1;
    snprintf(notice, sizeof notice, _("Container '%.40s' status unavailable; press r to refresh."), e->name);
    return 0;
}

static void compute_env_count(char *buf, size_t size, int compact)
{
    if (compute_snap.nenvs_unknown) {
        snprintf(buf, size, _("%d envs (running count unavailable)"), compute_snap.nenvs);
    } else {
        snprintf(buf, size, compact ? _("envs:%d/%d") : _("%d/%d envs"),
                 compute_snap.nenvs_running, compute_snap.nenvs);
    }
}

/* Run a locachy-compute change and report it in notice: ok_fmt with label, or
 * err_fmt with the tool's message; its exit status. retry (an env change,
 * label the env's name): when the change fails while the env's instance runs
 * (reset, remove and instance settings are refused then), the message is
 * shown, selectable and copyable, with the offer to stop the instance and
 * run the change again (the button labelled retry). */
static int compute_run_notice(char *const argv[], const char *ok_fmt, const char *err_fmt, const char *label,
                              const char *retry)
{
    char out[512], msg[512], bar[96], body[640];
    char *const stop[] = { LOCACHY_COMPUTE, "env", "stop", (char *)label, NULL };
    char *const *cmd = argv;
    int rc, choice = -1, running;
    for (;;) {
        out[0] = msg[0] = '\0';
        rc = compute_exec_split(cmd, out, sizeof out, msg, sizeof msg);
        load_compute_status();
        if (rc != 0 && !msg[0] && out[0]) compute_copy_field(msg, sizeof msg, out);
        if (rc != 0 && !msg[0]) snprintf(msg, sizeof msg, _("locachy-compute failed (exit %d) and gave no reason."), rc);
        if (cmd == stop) {
            if (rc != 0) break;
            cmd = argv; /* stopped: the change again */
            continue;
        }
        running = 0;
        for (int i = 0; rc != 0 && retry && choice < 0 && i < compute_snap.nenvs; i++) {
            if (strcmp(compute_snap.envs[i].name, label) == 0)
                running = compute_snap.envs[i].running == COMPUTE_ENV_RUNNING;
        }
        if (!running) break;
        const char *btns[3] = { retry, _("View / copy message"), _("Cancel") };
        snprintf(bar, sizeof bar, _("Container '%.40s' is running"), label);
        snprintf(body, sizeof body, "%s\n\n%s", msg, _("Stopping it ends all guest sessions and processes."));
        while ((choice = ui_ask_buttons(bar, _("locachy-compute refused this while the container runs:"), body,
                                        btns, 3, 2, 2, pick_wrap_help, NULL)) == 1) {
            compute_view_text_screen(bar, msg);
            if (closing) break;
        }
        if (choice == UI_FORM_QUIT) closing = 1;
        if (choice != 0) break;
        cmd = stop;
    }
    snprintf(notice, sizeof notice, rc == 0 ? ok_fmt : err_fmt, rc == 0 ? label : msg);
    return rc;
}

/* The storage command treats these target names as the root disk. */
static int compute_root_storage(const char *name)
{
    return !name[0] || strcmp(name, "none") == 0 || strcmp(name, "off") == 0;
}

static const char *compute_storage_name(void)
{
    const char *name = compute_storage_cfg[0] ? compute_storage_cfg : compute_snap.storage_volume;
    return compute_root_storage(name) ? "" : name;
}

static int compute_volume_eligible(const struct storage_vol *v)
{
    return strcmp(v->role, "shared") == 0 || strcmp(v->role, "compute") == 0;
}

static const char compute_root_store[] = "/var/lib/locachy/compute";

static int compute_storage_vol_index(void)
{
    const char *want = compute_storage_name();
    if (!want[0]) return -1;
    for (int i = 0; i < nstorage_vols; i++) {
        if (strcmp(storage_vols[i].name, want) == 0) return i;
    }
    return -1;
}

static void compute_mount_storage_action(void)
{
    load_storage_status();
    int vi = compute_storage_vol_index();
    if (vi < 0) {
        snprintf(notice, sizeof notice,
                 _("No secondary compute storage volume selected (using root disk %s)."), compute_root_store);
        return;
    }
    storage_toggle_mount(vi);
}

static void compute_storage_path(char *out, size_t size, const char *name, const struct storage_vol *v)
{
    if (!name[0]) compute_copy_field(out, size, compute_root_store);
    else if (v && v->mountpoint[0]) snprintf(out, size, "%s/locachy-compute", v->mountpoint);
    else snprintf(out, size, "/srv/storage/%.32s/locachy-compute", name);
}

struct compute_storage_ctx {
    const struct storage_vol *vols[MAX_STORAGE_VOLS + 1]; /* NULL: root disk */
    const char *labels[MAX_STORAGE_VOLS + 1];
    int nchoices, current, target, stop_envs;
};

static int compute_storage_cancel(int idx, int key, int dir, void *arg)
{
    (void)idx; (void)dir; (void)arg;
    return key == '\n' ? -1 : 0;
}

static int compute_storage_rebuild(struct ui_field *fields, int max, void *arg)
{
    struct compute_storage_ctx *c = arg;
    if (max < 4) return 0;
    fields[0] = (struct ui_field){ .kind = UI_FIELD_CHOICE, .label = _("Target storage:"),
        .ival = &c->target, .choices = c->labels, .nchoices = c->nchoices };
    fields[1] = (struct ui_field){
        .kind = compute_snap.nenvs_running && c->target != c->current ? UI_FIELD_TOGGLE : UI_FIELD_STATIC,
        .label = _("Stop containers to move:"), .ival = &c->stop_envs, .on_label = _("Yes"), .off_label = _("No"),
        .empty_hint = compute_snap.nenvs_running ? _("(choose a different target)") :
            compute_snap.nenvs_unknown || compute_snap.inventory_error[0] ? _("(container status unavailable)") :
            _("(no containers running)"),
    };
    fields[2] = (struct ui_field){ .kind = UI_FIELD_SUBMIT, .label = _("Migrate & Save") };
    fields[3] = (struct ui_field){ .kind = UI_FIELD_SUBMIT, .label = _("Cancel"), .on_act = compute_storage_cancel };
    return 4;
}

static int compute_storage_submit(void *arg)
{
    const struct compute_storage_ctx *c = arg;
    const struct storage_vol *v = c->vols[c->target];
    const char *label = v ? v->name : _("root disk");
    if (c->target == c->current) {
        snprintf(notice, sizeof notice, _("Compute storage is already set to %s."), label);
        return 1;
    }
    if (v && !v->mounted) {
        snprintf(notice, sizeof notice, _("Volume '%.32s' is not mounted; mount it first in Storage settings."), v->name);
        return 0;
    }
    if (compute_snap.nvms_running) {
        snprintf(notice, sizeof notice, "%s", _("Running compute VMs must be shut down before migrating storage."));
        return 0;
    }
    const char *args[] = { v ? v->name : "none", c->stop_envs ? "--stop-envs" : NULL, NULL };
    if (!storage_free() || storage_submit("storage-set-compute", args, "set-compute",
                                          _("Could not migrate compute storage: %s"), NULL) < 0) return 0;
    snprintf(notice, sizeof notice, _("Migrating compute storage to %s (previous store kept as rollback)..."), label);
    return 1;
}

static void compute_storage_form(void)
{
    storage_remove_asked = -1;
    if (!storage_free()) return;
    load_storage_status();
    entries_dirty = 1;
    load_compute_status();
    if (!compute_snap.loaded) {
        snprintf(notice, sizeof notice, "%s", _("Compute status is unavailable; cannot migrate storage."));
        return;
    }
    const char *name = compute_storage_name();
    struct compute_storage_ctx c = { .nchoices = 1, .current = name[0] ? -1 : 0,
                                     .stop_envs = compute_snap.nenvs_running > 0 };
    char labels[MAX_STORAGE_VOLS + 1][256], path[160], info[320], podman_info[160], move_info[256];
    c.labels[0] = labels[0];
    snprintf(labels[0], sizeof labels[0], _("root disk (%s)"), compute_root_store);
    for (int i = 0; i < nstorage_vols; i++) {
        const struct storage_vol *v = &storage_vols[i];
        if (!compute_volume_eligible(v) || compute_root_storage(v->name)) continue;
        int k = c.nchoices++;
        c.vols[k] = v;
        c.labels[k] = labels[k];
        if (strcmp(name, v->name) == 0) c.current = c.target = k;
        compute_storage_path(path, sizeof path, v->name, v);
        char bytes[24], free_s[40];
        if (v->mounted && v->avail_known) {
            text_human_size((long long)v->avail_bytes, bytes, sizeof bytes);
            snprintf(free_s, sizeof free_s, _("%s free"), bytes);
        } else compute_copy_field(free_s, sizeof free_s, _("free space unknown"));
        snprintf(labels[k], sizeof labels[k], _("%.32s [%s] (%s, %s)"), v->name,
                 v->mounted ? _("MOUNTED") : _("UNMOUNTED"), path, free_s);
    }
    int vi = compute_storage_vol_index();
    compute_storage_path(path, sizeof path, name, vi >= 0 ? &storage_vols[vi] : NULL);
    if (compute_snap.storage_base[0] && strcmp(name, compute_snap.storage_volume) == 0)
        compute_copy_field(path, sizeof path, compute_snap.storage_base);
    snprintf(info, sizeof info, _("Current storage: %s%s (%s)"), name[0] ? name : _("root disk"),
             !compute_snap.storage_mounted ? _(" [UNMOUNTED]") : name[0] ? _(" [MOUNTED]") : "",
             path);
    snprintf(podman_info, sizeof podman_info, "%s",
             !compute_snap.loaded ? _("Podman store: status unavailable") :
             !compute_snap.storage_mounted ? _("Podman store: unmounted") :
             compute_snap.storage_error[0] ? _("Podman store: status unavailable") :
             compute_snap.storage_nosuid ? _("Podman store: nosuid (nested containers unavailable)") :
             _("Podman store: ready"));
    snprintf(move_info, sizeof move_info, "%s",
             _("Optional move (space/disk); nested containers work in place; old store kept."));
    notice[0] = '\0';
    struct ui_form f = {
        .bar_title = _("Compute Storage Migration (Optional)"),
        .info = { info, podman_info, move_info },
        .footer = _("Up/Down: move   Left/Right: change   Enter: activate   Esc: cancel"),
        .label_width = 24, .notice = notice, .notice_size = sizeof notice,
        .rebuild = compute_storage_rebuild, .on_submit = compute_storage_submit,
        .on_help = pick_wrap_help, .arg = &c,
    };
    int r = ui_form_run(&f);
    if (r == UI_FORM_QUIT) closing = 1;
    else if (!r && !notice[0]) snprintf(notice, sizeof notice, "%s", _("Compute storage migration canceled."));
    full_redraw = 1;
}

static void compute_view_ssh_config(void)
{
    static char cfg_buf[16384], err_buf[512];
    cfg_buf[0] = err_buf[0] = '\0';
    if (access(LOCACHY_COMPUTE, X_OK) != 0) {
        snprintf(notice, sizeof notice, _("%s is not installed."), "locachy-compute");
        return;
    }
    char *const argv[] = { LOCACHY_COMPUTE, "ssh-config", NULL };
    int rc = compute_exec_split(argv, cfg_buf, sizeof cfg_buf, err_buf, sizeof err_buf);
    if (rc != 0 || !cfg_buf[0]) {
        if (err_buf[0]) snprintf(notice, sizeof notice, _("SSH config failed: %.200s"), err_buf);
        else if (rc != 0) snprintf(notice, sizeof notice, _("locachy-compute ssh-config failed (exit %d)."), rc);
        else snprintf(notice, sizeof notice, "%s", _("locachy-compute ssh-config returned no output."));
        return;
    }
    notice[0] = '\0';
    compute_view_text_screen(_("Host and VM SSH Config"), cfg_buf);
    if (!notice[0]) snprintf(notice, sizeof notice, "%s", _("Closed client SSH config."));
}

/* Local administration only; remote logins go to the guest's own sshd. */
static void compute_open_env_shell(const char *ename)
{
    char *const cmd[] = {
        "/bin/sh", "-c",
        LOCACHY_COMPUTE " shell --kind env \"$1\"; s=$?; "
        "printf '\\nShell exited (%d). Enter: back. ' \"$s\"; read -r _; exit $s",
        "sh", (char *)ename, NULL
    };
    in_term(cmd);
    load_compute_status();
}

/* Vendor-neutral GPU test: locachy-compute gpu-test checks every CDI device node and mount. */
static void compute_test_env_gpu(const char *ename)
{
    char *const cmd[] = {
        "/bin/sh", "-c",
        "printf '==> Checking the CDI GPU devices inside compute container %s ...\\n\\n' \"$1\"; "
        "/usr/bin/sudo " LOCACHY_COMPUTE " gpu-test \"$1\"; s=$?; "
        "printf '\\nExit %d. Enter: back to Compute Manager. ' \"$s\"; read -r _; exit $s",
        "sh", (char *)ename, NULL
    };
    int st = in_term(cmd);
    load_compute_status();
    if (st == 0) {
        snprintf(notice, sizeof notice, _("GPU test succeeded in '%.40s': every CDI device node and mount is there."), ename);
    } else {
        snprintf(notice, sizeof notice,
                 _("GPU test failed in '%.40s' (exit %d): see its output; check the CDI spec and the driver."), ename, st);
    }
}

static int compute_parse_catalog_tsv(const char *tsv)
{
    ncompute_catalog = 0;
    if (!tsv || !tsv[0]) return 0;
    char *copy = strdup(tsv);
    if (!copy) return 0;
    for (char *line = copy; line && *line && ncompute_catalog < MAX_CATALOG_ITEMS; ) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        char *cols[11] = { 0 }; /* 7 columns; 9 with os and release_title; 10 with release_version */
        int ncol = base_split_tsv(line, cols, 11);
        if (ncol >= 7 && cols[0][0]) {
            struct compute_catalog_entry *e = &compute_catalog[ncompute_catalog++];
            memset(e, 0, sizeof *e);
            compute_copy_field(e->id, sizeof e->id, cols[0]);
            compute_copy_field(e->label, sizeof e->label, cols[1]);
            compute_copy_field(e->alias, sizeof e->alias, cols[2]);
            e->size_bytes = strtoull(cols[3], NULL, 10);
            compute_copy_field(e->version, sizeof e->version, cols[4]);
            compute_copy_field(e->sha256_prefix, sizeof e->sha256_prefix, cols[5]);
            compute_copy_field(e->host, sizeof e->host, cols[6]);
            compute_copy_field(e->release_title, sizeof e->release_title, ncol > 8 ? cols[8] : "");
            compute_copy_field(e->release_version, sizeof e->release_version, ncol > 9 ? cols[9] : "");
            if (ncol > 7 && cols[7][0]) compute_copy_field(e->os, sizeof e->os, cols[7]);
            else { /* no os: the product id's first segment */
                compute_copy_field(e->os, sizeof e->os, e->id);
                e->os[strcspn(e->os, ":")] = '\0';
            }
        }
        line = nl ? nl + 1 : NULL;
    }
    free(copy);
    return ncompute_catalog;
}

static int compute_load_catalog(int refresh)
{
    static char cat_buf[65536], err_buf[256];
    cat_buf[0] = err_buf[0] = '\0';
    ncompute_catalog = 0;
    compute_catalog_err[0] = '\0';
    compute_catalog_loaded = 1;
    if (access(LOCACHY_COMPUTE, X_OK) != 0) {
        snprintf(compute_catalog_err, sizeof compute_catalog_err, _("%s is not installed."), "locachy-compute");
        return -1;
    }
    char *argv[6] = { LOCACHY_COMPUTE, "image", "catalog", "--tsv", refresh ? "--refresh" : NULL, NULL };
    if (compute_exec_split(argv, cat_buf, sizeof cat_buf, err_buf, sizeof err_buf) != 0) {
        snprintf(compute_catalog_err, sizeof compute_catalog_err, "%s",
                 err_buf[0] ? err_buf : _("Failed to fetch Simplestreams catalog (check network or retry with F5)."));
        return -1;
    }
    compute_parse_catalog_tsv(cat_buf);
    if (ncompute_catalog == 0) {
        snprintf(compute_catalog_err, sizeof compute_catalog_err, "%s",
                 _("Catalog returned no matching rootfs images for this architecture."));
    }
    return ncompute_catalog;
}

static void compute_default_name_from_alias(const char *alias, const char *fallback_id, char *out, size_t size)
{
    const char *src = (alias && alias[0]) ? alias : (fallback_id ? fallback_id : "image");
    size_t n = 0;
    for (size_t i = 0; src[i] && n + 1 < size; i++) {
        unsigned char c = (unsigned char)src[i];
        if (isalnum(c) || c == '.' || c == '_' || c == '-') out[n++] = (char)c;
        else if ((c == '/' || c == ':') && n > 0 && out[n - 1] != '-') out[n++] = '-';
    }
    while (n > 0 && (out[n - 1] == '-' || out[n - 1] == '.')) n--;
    out[n] = '\0';
    if (!out[0] || !isalnum((unsigned char)out[0])) {
        snprintf(out, size, "img-%.56s", src);
        for (size_t i = 0; out[i]; i++) {
            unsigned char c = (unsigned char)out[i];
            if (!(isalnum(c) || c == '.' || c == '_' || c == '-')) out[i] = '-';
        }
    }
}

/* The downloader's lists. Level 1: one row per catalog os, in the catalog's order
 * (newest release first within each), then the actions. Level 2: rows[] holds the
 * catalog entries of one os (open_os), or of every os (search). */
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
        while (g < ctx->nos && strcmp(compute_catalog[ctx->os_first[g]].os, compute_catalog[i].os) != 0) g++;
        if (g == ctx->nos) {
            ctx->os_first[g] = i;
            ctx->os_count[g] = 0;
            ctx->nos++;
        }
        ctx->os_count[g]++;
        if (ctx->search || strcmp(compute_catalog[i].os, ctx->open_os) == 0) ctx->rows[ctx->nrows++] = i;
    }
}

/* An entry's release as the catalog names it, led by its version where one is known
 * and the title does not already start with it: "13 (codename)", "26.04 LTS", "3.24",
 * or the title alone when no version is known. */
static void compute_cat_release(const struct compute_catalog_entry *e, char *buf, size_t size)
{
    const char *title = e->release_title[0] ? e->release_title : e->label;
    size_t vl = strlen(e->release_version);
    if (vl && !(strncmp(title, e->release_version, vl) == 0 && !isalnum((unsigned char)title[vl])))
        snprintf(buf, size, "%s (%s)", e->release_version, title);
    else
        snprintf(buf, size, "%s", title);
}

static int compute_cat_imported(const struct compute_catalog_entry *e)
{
    for (int k = 0; k < compute_snap.nimages; k++) {
        if (strcmp(compute_snap.images[k].catalog_product, e->id) == 0) return 1;
    }
    return 0;
}

static void compute_cat_update_sub(struct compute_cat_ctx *ctx)
{
    const char *svol = compute_storage_name();
    if (ctx->msg[0]) {
        compute_copy_field(ctx->subtitle, sizeof ctx->subtitle, ctx->msg);
    } else if (compute_catalog_err[0]) {
        snprintf(ctx->subtitle, sizeof ctx->subtitle, _("Catalog error: %.180s  (F5 or Refresh to retry)"), compute_catalog_err);
    } else if (compute_snap.loaded && !compute_snap.storage_mounted && svol[0]) {
        snprintf(ctx->subtitle, sizeof ctx->subtitle,
                 _("Warning: compute storage volume is UNMOUNTED — mount it before downloading."));
    } else if (!compute_snap.loaded || compute_snap.inventory_error[0]) {
        snprintf(ctx->subtitle, sizeof ctx->subtitle, _("Imported image count unavailable; catalog: %d"), ncompute_catalog);
    } else {
        snprintf(ctx->subtitle, sizeof ctx->subtitle, _("Target storage: %s   (imported: %d, catalog: %d)"),
                 svol[0] ? svol : _("root disk (/var/lib/locachy/compute)"), compute_snap.nimages, ncompute_catalog);
    }
}

static int compute_cat_count(void *arg)
{
    const struct compute_cat_ctx *ctx = arg;
    return ctx->level == 1 ? ctx->nos + CAT_NACTIONS : ctx->nrows;
}

static const char *compute_cat_label(int i, char *buf, size_t size, void *arg)
{
    const struct compute_cat_ctx *ctx = arg;
    if (ctx->level == 1 && i < ctx->nos) {
        /* The catalog order puts a versioned release first, newest first: only then is
         * the first one the newest; releases without a version claim no age. */
        const struct compute_catalog_entry *e = &compute_catalog[ctx->os_first[i]];
        char count[48], rel[136]; /* version (32) + " (" + label (96) + ")" */
        snprintf(count, sizeof count, P_("%d version", "%d versions", ctx->os_count[i]), ctx->os_count[i]);
        compute_cat_release(e, rel, sizeof rel);
        if (e->release_version[0]) snprintf(buf, size, _("%-24.24s  %-12s  newest: %.40s"), e->os, count, rel);
        else snprintf(buf, size, "%-24.24s  %s", e->os, count);
        return buf;
    }
    if (ctx->level == 1) {
        static const char *const actions[CAT_NACTIONS] = {
            N_("[ Search all images... ]"), N_("[ Refresh catalog from upstream ]"),
            N_("[ Download from custom HTTPS URL... ]"), N_("[ Import from local image archive... ]"),
        };
        return _(actions[i - ctx->nos]);
    }
    const struct compute_catalog_entry *e = &compute_catalog[ctx->rows[i]];
    char sz[24], rel[136];
    text_human_size((long long)e->size_bytes, sz, sizeof sz);
    compute_cat_release(e, rel, sizeof rel);
    if (ctx->search) snprintf(buf, size, "%-26.26s  %-22.22s  %9s  %.40s", e->label, e->alias, sz, e->host);
    else snprintf(buf, size, "%-24.24s  %-22.22s  %9s  %.32s", rel, e->alias, sz, e->version);
    if (compute_cat_imported(e)) {
        size_t len = strlen(buf);
        snprintf(buf + len, size - len, "%s", _("  (imported)"));
    }
    return buf;
}

/* Level 1 filters the os rows by name (the actions stay); level 2 every entry field. */
static int compute_cat_match(int i, const char *filter, void *arg)
{
    const struct compute_cat_ctx *ctx = arg;
    if (ctx->level == 1) return i >= ctx->nos || str_find_ci(compute_catalog[ctx->os_first[i]].os, filter);
    const struct compute_catalog_entry *e = &compute_catalog[ctx->rows[i]];
    return str_find_ci(e->id, filter) || str_find_ci(e->label, filter) || str_find_ci(e->alias, filter) ||
           str_find_ci(e->host, filter) || str_find_ci(e->os, filter) || str_find_ci(e->release_title, filter);
}

/* Reload the catalog (F5 or the Refresh row) and rebuild the rows at the level shown. */
static void compute_cat_refresh(struct compute_cat_ctx *ctx)
{
    int got = compute_load_catalog(1);
    if (got >= 0) snprintf(notice, sizeof notice, _("Refreshed catalog (%d images)."), got);
    else snprintf(notice, sizeof notice, _("Catalog refresh failed: %.160s"), compute_catalog_err);
    compute_cat_rows(ctx);
    compute_copy_field(ctx->msg, sizeof ctx->msg, notice);
    compute_cat_update_sub(ctx);
}

static int compute_cat_key(int key, int mods, int sel_item, void *arg)
{
    (void)sel_item;
    if (key_action(key, mods) != ACT_RELOAD) return 0;
    compute_cat_refresh(arg);
    return 2;
}

/* Download catalog entry i under the name the user gives: 1 when downloaded,
 * else 0 with the reason in notice (none when the program is closing). */
static int compute_cat_download(int i, char *out_name, size_t out_size)
{
    const struct compute_catalog_entry *ce = &compute_catalog[i];
    char name[68];
    compute_default_name_from_alias(ce->alias, ce->id, name, sizeof name);
    if (!prompt(_("Save image as (Enter for default): "), name, sizeof name) || !name[0]) {
        if (!close_due()) snprintf(notice, sizeof notice, "%s", _("Download cancelled."));
        return 0;
    }
    if (!base_valid_app_name(name, 0)) {
        snprintf(notice, sizeof notice, "%s", _("Invalid image name: letters, digits, . _ - only."));
        return 0;
    }
    char *const cmd[] = {
        "/bin/sh", "-c",
        "/usr/bin/sudo " LOCACHY_COMPUTE " image fetch \"$1\" --name \"$2\"; s=$?; "
        "printf '\\nExit %d. Enter: back to Compute Manager. ' \"$s\"; read -r _; exit $s",
        "sh", (char *)ce->id, name, NULL
    };
    int st = in_term(cmd);
    load_compute_status();
    if (st == 0) {
        if (out_name && out_size) compute_copy_field(out_name, out_size, name);
        snprintf(notice, sizeof notice, _("Downloaded image '%.40s' (catalog SHA-256 checked)."), name);
        return 1;
    }
    snprintf(notice, sizeof notice, _("Image download failed for '%.40s'."), name);
    return 0;
}

static int compute_import_custom(int is_url, char *out_name, size_t out_size)
{
    char name[68] = "", src[256] = "", sha[72] = "";
    if (!prompt(_("Image name (letters, digits, . _ -): "), name, sizeof name) || !name[0]) {
        snprintf(notice, sizeof notice, "%s", is_url ? _("Download cancelled.") : _("Import cancelled."));
        return 0;
    }
    if (!base_valid_app_name(name, 0)) {
        snprintf(notice, sizeof notice, "%s", _("Invalid image name: letters, digits, . _ - only."));
        return 0;
    }
    if (!prompt(is_url ? _("HTTPS rootfs tarball URL (https://...): ") :
                         _("Local image archive path: "),
                src, sizeof src) || !src[0]) {
        snprintf(notice, sizeof notice, "%s", is_url ? _("Download cancelled.") : _("Import cancelled."));
        return 0;
    }
    if (is_url && strncmp(src, "https://", 8) != 0) {
        snprintf(notice, sizeof notice, "%s", _("URL must start with https://."));
        return 0;
    }
    if (!is_url && src[0] != '/') {
        snprintf(notice, sizeof notice, "%s", _("Source path must be an absolute path."));
        return 0;
    }
    prompt(is_url ? _("Expected SHA-256 (required): ") :
                    _("Expected SHA-256 for image archive (required): "), sha, sizeof sha);
    if (close_due()) return 0;
    if (!sha[0]) {
        snprintf(notice, sizeof notice, "%s", _("A trusted SHA-256 is required for a custom image."));
        return 0;
    }
    const char *script = is_url ?
        "/usr/bin/sudo " LOCACHY_COMPUTE " image fetch --url \"$1\" --name \"$2\" --sha256 \"$3\"; "
        "s=$?; printf '\\nExit %d. Enter: back. ' \"$s\"; read -r _; exit $s" :
        "/usr/bin/sudo " LOCACHY_COMPUTE " image import \"$1\" \"$2\" --sha256 \"$3\"; "
        "s=$?; printf '\\nExit %d. Enter: back to Compute Manager. ' \"$s\"; read -r _; exit $s";
    char *const cmd[] = { "/bin/sh", "-c", (char *)script, "sh", is_url ? src : name, is_url ? name : src, sha, NULL };
    int st = in_term(cmd);
    load_compute_status();
    if (st == 0) {
        if (out_name && out_size) compute_copy_field(out_name, out_size, name);
        snprintf(notice, sizeof notice, is_url ? _("Downloaded image '%.40s' (user SHA-256 checked).") :
                                                 _("Imported image '%.40s' (user SHA-256 checked)."), name);
        return 1;
    }
    snprintf(notice, sizeof notice, is_url ? _("Image download failed for '%.40s'.") : _("Image import failed for '%.40s'."), name);
    return 0;
}

/* Interactive Base Rootfs Image Downloader & Importer backed by Simplestreams v1.
 * Returns 1 when an image was downloaded or imported, 0 if cancelled. */
static int compute_fetch_image_screen(char *out_name, size_t out_size)
{
    if (out_name && out_size) out_name[0] = '\0';
    if (!compute_catalog_loaded) compute_load_catalog(0);
    struct compute_cat_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.level = 1;
    compute_cat_rows(&ctx);
    char bar[128];
    struct ui_pick p = {
        .bar_title = bar,
        .title = _("Downloads over HTTPS; catalog images checked against index SHA-256 (custom images require a SHA-256)"),
        .subtitle = ctx.subtitle,
        .count_fn = compute_cat_count, .filterable = 1, .show_back = 1,
        .label = compute_cat_label, .match = compute_cat_match, .on_key = compute_cat_key,
        .on_help = pick_wrap_help, .arg = &ctx,
    };
    int level1_sel = -1; /* the level-1 row to come back to */
    for (;;) {
        compute_cat_update_sub(&ctx);
        if (ctx.level == 1) {
            snprintf(bar, sizeof bar, "%s", _("Download / Import Base Rootfs Image: Choose a Distribution"));
            p.footer = _("Type to filter   Up/Down: choose   Enter: open / download / import   F5: refresh   Esc: back");
        } else {
            if (ctx.search) snprintf(bar, sizeof bar, "%s", _("Download Base Rootfs Image: All Images"));
            else snprintf(bar, sizeof bar, _("Download Base Rootfs Image: %.48s Versions"), ctx.open_os);
            p.footer = _("Type to filter   Up/Down: choose   Enter: download   F5: refresh   Esc: back to distributions");
        }
        p.initial = ctx.level == 1 ? level1_sel : -1;
        int chosen = -1, r = ui_pick_run(&p, &chosen);
        if (r == UI_FORM_QUIT) { closing = 1; return 0; }
        if (r != 1 && ctx.level == 2) {
            ctx.level = 1;
            continue;
        }
        if (r != 1) return 0;
        ctx.msg[0] = '\0';
        if (ctx.level == 2) {
            if (chosen >= 0 && chosen < ctx.nrows && compute_cat_download(ctx.rows[chosen], out_name, out_size)) return 1;
            if (close_due()) return 0;
            compute_copy_field(ctx.msg, sizeof ctx.msg, notice);
            continue;
        }
        level1_sel = chosen;
        if (chosen < ctx.nos || chosen - ctx.nos == CAT_SEARCH) {
            ctx.search = chosen >= ctx.nos;
            compute_copy_field(ctx.open_os, sizeof ctx.open_os, ctx.search ? "" : compute_catalog[ctx.os_first[chosen]].os);
            ctx.level = 2;
            compute_cat_rows(&ctx);
        } else if (chosen - ctx.nos == CAT_REFRESH) {
            compute_cat_refresh(&ctx);
        } else {
            if (compute_import_custom(chosen - ctx.nos == CAT_URL, out_name, out_size)) return 1;
            if (close_due()) return 0;
            compute_copy_field(ctx.msg, sizeof ctx.msg, notice);
        }
    }
}

static int compute_split_csv(const char *csv, char out[][160], int max_items)
{
    int n = 0;
    if (!csv || !csv[0]) return 0;
    for (const char *p = csv; *p && n < max_items; ) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len > 0) {
            if (len >= 160) len = 159;
            memcpy(out[n], p, len);
            out[n++][len] = '\0';
        }
        p = comma ? comma + 1 : p + len;
    }
    return n;
}

/* Whether csv (entries separated by ',') and items[0..n-1] (stride bytes
 * apart) hold the same entries, in any order. */
static int compute_same_set(const char *csv, const char *items, size_t stride, int n)
{
    for (const char *p = csv; *p; p += *p == ',') {
        size_t len = strcspn(p, ",");
        int i = 0;
        while (i < n && (strlen(items + (size_t)i * stride) != len || strncmp(items + (size_t)i * stride, p, len) != 0)) i++;
        if (i == n) return 0;
        p += len;
    }
    for (int i = 0; i < n; i++) {
        const char *it = items + (size_t)i * stride, *p = csv;
        size_t len = strlen(it);
        while (*p && (strcspn(p, ",") != len || strncmp(p, it, len) != 0)) {
            p += strcspn(p, ",");
            p += *p == ',';
        }
        if (!*p) return 0;
    }
    return 1;
}

/* A form's list of specs (an env's host mounts and devices, a micro-VM's
 * shares): a row each, Delete removing it, then a row asking for one more.
 * row: the form row of its first entry (the form's rebuild sets it); flag:
 * the locachy-compute option each spec goes with; fmt, add, ask, bad: gettext
 * msgids of an entry's row, the add row, its prompt and its format error. */
struct compute_specs {
    char item[MAX_ENV_MOUNTS][160];
    int n, row, colon; /* colon: a spec is SOURCE:TARGET */
    const char *flag, *fmt, *add, *ask, *bad;
};

/* Which of lists[0..nlists-1] (placed in row order) form row idx is in, with
 * its index there in *i (n: the add row); -1 for none. */
static int compute_specs_at(const struct compute_specs *lists, int nlists, int idx, int *i)
{
    for (int k = nlists - 1; k >= 0; k--) {
        if (idx < lists[k].row) continue;
        *i = idx - lists[k].row;
        return *i <= lists[k].n ? k : -1;
    }
    return -1;
}

static void compute_specs_format(const struct compute_specs *lists, int nlists, int idx, char *buf, size_t size)
{
    int i = 0, k = compute_specs_at(lists, nlists, idx, &i);
    if (k < 0) buf[0] = '\0';
    else if (i < lists[k].n) snprintf(buf, size, _(lists[k].fmt), lists[k].item[i]);
    else snprintf(buf, size, "%s", _(lists[k].add));
}

/* Enter (key) on an add row asks for one more spec; Delete (act) on an entry
 * removes it. 0: not a list's row or key; else 1 or UI_FORM_QUIT. */
static int compute_specs_edit(struct compute_specs *lists, int nlists, int idx, int key, int act)
{
    int i = 0, k = compute_specs_at(lists, nlists, idx, &i);
    if (k < 0) return 0;
    struct compute_specs *s = &lists[k];
    if (i < s->n && (act == ACT_DELETE || act == ACT_DELETE_PERMANENT)) {
        snprintf(notice, sizeof notice, _("Removed %.140s from this form."), s->item[i]);
        s->n--;
        memmove(s->item[i], s->item[i + 1], (size_t)(s->n - i) * sizeof s->item[0]);
        return 1;
    }
    if (i < s->n || key != '\n') return 0;
    char spec[160] = "";
    if (s->n >= MAX_ENV_MOUNTS) snprintf(notice, sizeof notice, _("This list is full (%d entries)."), MAX_ENV_MOUNTS);
    else if (prompt(_(s->ask), spec, sizeof spec) && spec[0]) {
        if (spec[0] == '/' && (!s->colon || strchr(spec, ':'))) compute_copy_field(s->item[s->n++], sizeof s->item[0], spec);
        else snprintf(notice, sizeof notice, "%s", _(s->bad));
    }
    return close_due() ? UI_FORM_QUIT : 1;
}

/* One storage volume of a container's form: its binding as status reports it
 * (name:target:mode), kept as it is unless the user changes it here. */
struct compute_vol_choice {
    char name[64], role[16], target[120], mode[4];
    int on, mounted, storage_idx; /* storage_vols index, or -1 if unlisted */
};
#define MAX_VOL_CHOICES (MAX_STORAGE_VOLS + MAX_ENV_MOUNTS)

/* The shared/compute volumes storage lists, then every volume the env binds
 * (csv "name:target:mode,...") with its target and mode; volumes bound but not
 * listed now stay, so a save never drops them. */
static int compute_vol_choices(const char *csv, struct compute_vol_choice *out, int max)
{
    int n = 0;
    for (int i = 0; i < nstorage_vols && n < max; i++) {
        if (!compute_volume_eligible(&storage_vols[i])) continue;
        struct compute_vol_choice *c = &out[n++];
        memset(c, 0, sizeof *c);
        compute_copy_field(c->name, sizeof c->name, storage_vols[i].name);
        compute_copy_field(c->role, sizeof c->role, storage_vols[i].role);
        snprintf(c->target, sizeof c->target, "/volumes/%.100s", c->name);
        compute_copy_field(c->mode, sizeof c->mode, "rw");
        c->mounted = storage_vols[i].mounted;
        c->storage_idx = i;
    }
    char items[MAX_VOL_CHOICES][160];
    int nitems = compute_split_csv(csv, items, MAX_VOL_CHOICES);
    for (int k = 0; k < nitems; k++) {
        char *target = strchr(items[k], ':');
        char *mode = target ? strchr(target + 1, ':') : NULL;
        if (!target || !mode) continue;
        *target++ = '\0';
        *mode++ = '\0';
        int j = 0;
        while (j < n && strcmp(out[j].name, items[k]) != 0) j++;
        if (j == n) {
            if (n >= max) continue;
            memset(&out[n], 0, sizeof out[n]);
            compute_copy_field(out[n].name, sizeof out[n].name, items[k]);
            compute_copy_field(out[n].role, sizeof out[n].role, "?");
            out[n].storage_idx = -1;
            n++;
        }
        out[j].on = 1;
        compute_copy_field(out[j].target, sizeof out[j].target, target);
        compute_copy_field(out[j].mode, sizeof out[j].mode, strcmp(mode, "ro") == 0 ? "ro" : "rw");
    }
    return n;
}

/* Dynamic host-derived resource presets (computed from sysconf / live status). */
static unsigned long long compute_host_mem_bytes(void)
{
    if (compute_snap.loaded && compute_snap.host_mem_bytes > 0) return compute_snap.host_mem_bytes;
    long pages = sysconf(_SC_PHYS_PAGES), pgsz = sysconf(_SC_PAGESIZE);
    return (pages > 0 && pgsz > 0) ? (unsigned long long)pages * (unsigned long long)pgsz : 0;
}

static int compute_host_cpus(void)
{
    if (compute_snap.loaded && compute_snap.host_cpus > 0) return compute_snap.host_cpus;
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return (n > 0 && n <= 4096) ? (int)n : 1;
}

static int compute_build_mem_presets(char out[][16], int max)
{
    static const unsigned long long cands[] = { 1, 2, 4, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256, 384, 512, 768, 1024 };
    if (max <= 0) return 0;
    int n = 0;
    out[n++][0] = '\0';
    unsigned long long total_gib = compute_host_mem_bytes() / (1024ULL * 1024ULL * 1024ULL);
    if (total_gib < 1) total_gib = 1;
    for (size_t i = 0; i < sizeof cands / sizeof *cands && n < max; i++) {
        if (cands[i] <= total_gib) snprintf(out[n++], 16, "%lluG", cands[i]);
    }
    if (n == 1 && n < max) snprintf(out[n++], 16, "%lluG", total_gib);
    return n;
}

static int compute_build_vm_cpu_presets(int *out, int max)
{
    static const int cands[] = { 1, 2, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 192, 256 };
    if (max <= 0) return 0;
    int n = 0, host_cpus = compute_host_cpus();
    if (host_cpus < 1) host_cpus = 1;
    if (host_cpus > 256) host_cpus = 256;
    for (size_t i = 0; i < sizeof cands / sizeof *cands && n < max; i++) {
        if (cands[i] <= host_cpus) out[n++] = cands[i];
    }
    if (n == 0) out[n++] = 1;
    else if (out[n - 1] < host_cpus && n < max) out[n++] = host_cpus;
    return n;
}

static int compute_build_cpu_presets(char out[][24], int max)
{
    if (max <= 0) return 0;
    int cores[MAX_DYN_PRESETS], nc = compute_build_vm_cpu_presets(cores, max - 1 < MAX_DYN_PRESETS ? max - 1 : MAX_DYN_PRESETS);
    int n = 0;
    out[n++][0] = '\0';
    for (int i = 0; i < nc && n < max; i++) snprintf(out[n++], 24, "%d 100000", cores[i] * 100000);
    return n;
}

static int compute_build_vm_mem_presets(int *out, int max)
{
    static const int cands[] = {
        512, 1024, 2048, 4096, 8192, 12288, 16384, 24576, 32768, 49152, 65536, 131072, 262144, 524288, 1048576
    };
    if (max <= 0) return 0;
    int n = 0;
    unsigned long long cap_mb = compute_host_mem_bytes() / (1024ULL * 1024ULL);
    if (cap_mb < 512) cap_mb = 512;
    if (cap_mb > 1048576ULL) cap_mb = 1048576ULL;
    for (size_t i = 0; i < sizeof cands / sizeof *cands && n < max; i++) {
        if ((unsigned long long)cands[i] <= cap_mb) out[n++] = cands[i];
    }
    if (n == 0) out[n++] = 512;
    return n;
}

static void compute_format_cpu(const char *val, char *buf, size_t size)
{
    if (!val || !val[0]) { snprintf(buf, size, "%s", _("unlimited")); return; }
    unsigned long long quota = 0, period = 0;
    if (sscanf(val, "%llu %llu", &quota, &period) == 2 && period > 0 && quota > 0 && (quota % period) == 0) {
        unsigned long long cores = quota / period;
        snprintf(buf, size, P_("%llu core (%s)", "%llu cores (%s)", cores), cores, val);
        return;
    }
    snprintf(buf, size, "%s", val);
}

/* Interactive form for creating or editing a compute container (ui_form_run). */
struct compute_env_ctx {
    const struct compute_env_row *orig; /* the env as status shows it; NULL: a new one */
    int img_idx, want_gpu, want_net, autostart, nelig;
    char ename[68], img[68], mem_max[32], cpu_max[32], workdir[120], init[PATH_MAX];
    struct compute_vol_choice vols[MAX_VOL_CHOICES];
    struct compute_specs specs[2]; /* host mounts, then devices: rows after the volumes */
};

/* Make image k of the status's list a new container's base, pre-filling the guest
 * init with the init found in that image at import (the field stays editable). */
static void compute_env_set_image(struct compute_env_ctx *c, int k)
{
    c->img_idx = k;
    compute_copy_field(c->img, sizeof c->img, compute_snap.images[k].name);
    compute_copy_field(c->init, sizeof c->init, compute_snap.images[k].guest_init);
}

/* The next image from img_idx in direction dir (0: img_idx itself first) that a
 * container can use, a verified import; -1 when there is none. */
static int compute_env_next_image(const struct compute_env_ctx *c, int dir)
{
    int n = compute_snap.nimages;
    for (int s = dir ? 1 : 0; n > 0 && s <= n; s++) {
        int k = ((c->img_idx + (dir < 0 ? -s : s)) % n + n) % n;
        const char *v = compute_snap.images[k].verification;
        if (strcmp(v, "catalog-sha256") == 0 || strcmp(v, "user-sha256") == 0) return k;
    }
    return -1;
}

/* After a download or import: the new image becomes the base, as if chosen. */
static void compute_env_use_fetched(struct compute_env_ctx *c, const char *name)
{
    for (int k = 0; k < compute_snap.nimages; k++) {
        if (strcmp(compute_snap.images[k].name, name) == 0) {
            compute_env_set_image(c, k);
            return;
        }
    }
    compute_copy_field(c->img, sizeof c->img, name);
}

static int compute_env_format(int idx, char *buf, size_t size, void *arg)
{
    const struct compute_env_ctx *c = arg;
    char cpubuf[64];
    if (idx == 0) snprintf(buf, size, c->orig ? _("Name:               %.64s  (fixed)") : _("Name:               %.64s"), c->ename);
    else if (idx == 1) {
        if (c->orig) snprintf(buf, size, _("Base rootfs image:  %.64s  (fixed)"), c->img);
        else snprintf(buf, size, _("Base rootfs image:  < %.48s >  (%d available, d: download)"), c->img, compute_snap.nimages);
    } else if (idx == 2) snprintf(buf, size, _("GPU passthrough:    < %s >"), c->want_gpu ? _("ON (the CDI specs' GPU devices)") : _("OFF (CPU only)"));
    else if (idx == 3) snprintf(buf, size, _("Network access:     < %s >"), c->want_net ? _("locachy-net (Internet & Tailscale)") : _("none (offline / isolated)"));
    else if (idx == 4) snprintf(buf, size, _("Memory limit:       < %s >"), c->mem_max[0] ? c->mem_max : _("unlimited"));
    else if (idx == 5) { compute_format_cpu(c->cpu_max, cpubuf, sizeof cpubuf); snprintf(buf, size, _("CPU limit:          < %s >"), cpubuf); }
    else if (idx == 6) snprintf(buf, size, _("Local command working directory: %.100s"), c->workdir);
    else if (idx == 7) snprintf(buf, size, _("Start at boot:      < %s >"), c->autostart ? _("ON") : _("OFF"));
    else if (idx == COMPUTE_ENV_INIT_ROW) {
        char label[64];
        snprintf(buf, size, "%s %.250s", ui_pad(label, sizeof label, _("Guest init path:"), 19),
                 c->init[0] ? c->init : _("(none)"));
    } else if (idx < c->specs[0].row) {
        const struct compute_vol_choice *v = &c->vols[idx - COMPUTE_ENV_VOL_ROW];
        snprintf(buf, size, _("Storage volume:     [%c] %-18.18s -> %-24.24s %s (%s, %s)"),
                 v->on ? 'x' : ' ', v->name, v->target,
                 strcmp(v->mode, "ro") == 0 ? _("read-only") : _("read-write"), v->role,
                 v->storage_idx < 0 ? _("not listed by storage") : v->mounted ? _("MOUNTED") : _("UNMOUNTED - m: mount"));
    } else compute_specs_format(c->specs, 2, idx, buf, size);
    if (c->orig && c->orig->running == COMPUTE_ENV_RUNNING && idx >= 2 && idx != 6 && idx != 7) {
        size_t len = strlen(buf);
        snprintf(buf + len, size - len, "  %s", _("[after a stop]"));
    }
    return 0;
}

static int compute_env_act(int idx, int key, int dir, void *arg)
{
    struct compute_env_ctx *c = arg;
    if (idx == 0 && !c->orig && key == '\n') {
        char buf[68];
        compute_copy_field(buf, sizeof buf, c->ename);
        if (prompt(_("Container name: "), buf, sizeof buf) && buf[0]) {
            if (base_valid_app_name(buf, 0)) compute_copy_field(c->ename, sizeof c->ename, buf);
            else snprintf(notice, sizeof notice, "%s", _("Invalid name: letters, digits, . _ - only."));
        }
        return close_due() ? UI_FORM_QUIT : 1;
    }
    if (idx == 1 && !c->orig) {
        int next = compute_env_next_image(c, dir < 0 ? -1 : 1);
        if (key == '\n' && (next < 0 || next == c->img_idx)) { /* nothing else to choose: download one */
            char fetched[68] = "";
            if (compute_fetch_image_screen(fetched, sizeof fetched) && fetched[0]) compute_env_use_fetched(c, fetched);
            return close_due() ? UI_FORM_QUIT : 1;
        }
        if (next >= 0 && next != c->img_idx) compute_env_set_image(c, next);
        return 1;
    }
    if (idx == 4) {
        if (dir == 0) {
            char buf[32];
            compute_copy_field(buf, sizeof buf, c->mem_max);
            if (prompt(_("Memory limit (e.g. 16G, empty = unlimited): "), buf, sizeof buf)) compute_copy_field(c->mem_max, sizeof c->mem_max, buf);
            return close_due() ? UI_FORM_QUIT : 1;
        }
        char presets[MAX_DYN_PRESETS][16];
        int nmp = compute_build_mem_presets(presets, MAX_DYN_PRESETS);
        int mi = compute_cycle_str(c->mem_max, &presets[0][0], sizeof presets[0], nmp, dir);
        compute_copy_field(c->mem_max, sizeof c->mem_max, presets[mi]);
        return 1;
    }
    if (idx == 5) {
        if (dir == 0) {
            char buf[32];
            compute_copy_field(buf, sizeof buf, c->cpu_max);
            if (prompt(_("CPU quota (e.g. '800000 100000', empty = unlimited): "), buf, sizeof buf)) compute_copy_field(c->cpu_max, sizeof c->cpu_max, buf);
            return close_due() ? UI_FORM_QUIT : 1;
        }
        char presets[MAX_DYN_PRESETS][24];
        int ncp = compute_build_cpu_presets(presets, MAX_DYN_PRESETS);
        int ci = compute_cycle_str(c->cpu_max, &presets[0][0], sizeof presets[0], ncp, dir);
        compute_copy_field(c->cpu_max, sizeof c->cpu_max, presets[ci]);
        return 1;
    }
    if (idx == 6 && key == '\n') {
        char buf[120];
        compute_copy_field(buf, sizeof buf, c->workdir);
        if (prompt(_("Working directory for local commands (absolute guest path): "), buf, sizeof buf) && buf[0]) {
            if (buf[0] == '/') compute_copy_field(c->workdir, sizeof c->workdir, buf);
            else snprintf(notice, sizeof notice, "%s", _("Working directory must start with '/'."));
        }
        return close_due() ? UI_FORM_QUIT : 1;
    }
    if (idx >= COMPUTE_ENV_VOL_ROW && idx < c->specs[0].row) {
        struct compute_vol_choice *v = &c->vols[idx - COMPUTE_ENV_VOL_ROW];
        v->on = !v->on;
        if (v->on && v->storage_idx >= 0 && !v->mounted) {
            snprintf(notice, sizeof notice, _("Volume '%.32s' is not mounted yet — press m to mount it before saving."), v->name);
        }
        return 1;
    }
    return compute_specs_edit(c->specs, 2, idx, key, ACT_NONE);
}

static int compute_env_key(int key, int mods, int sel, void *arg)
{
    struct compute_env_ctx *c = arg;
    int vol_end = c->specs[0].row;
    if (key == 'd' || key == 'D') {
        char fetched[68] = "";
        if (compute_fetch_image_screen(fetched, sizeof fetched) && !c->orig && fetched[0]) compute_env_use_fetched(c, fetched);
        return close_due() ? UI_FORM_QUIT : 1;
    }
    if ((key == 'm' || key == 'M') && sel >= COMPUTE_ENV_VOL_ROW && sel < vol_end) {
        if (c->vols[sel - COMPUTE_ENV_VOL_ROW].storage_idx >= 0) storage_toggle_mount(c->vols[sel - COMPUTE_ENV_VOL_ROW].storage_idx);
        load_storage_status();
        load_compute_status();
        for (int i = 0; i < c->nelig; i++) {
            c->vols[i].storage_idx = -1;
            c->vols[i].mounted = 0;
            for (int k = 0; k < nstorage_vols; k++) {
                if (strcmp(storage_vols[k].name, c->vols[i].name) == 0) {
                    c->vols[i].storage_idx = k;
                    c->vols[i].mounted = storage_vols[k].mounted;
                }
            }
        }
        return 1;
    }
    if ((key == 'r' || key == 'R') && sel >= COMPUTE_ENV_VOL_ROW && sel < vol_end) {
        struct compute_vol_choice *v = &c->vols[sel - COMPUTE_ENV_VOL_ROW];
        compute_copy_field(v->mode, sizeof v->mode, strcmp(v->mode, "ro") == 0 ? "rw" : "ro");
        snprintf(notice, sizeof notice, _("Volume '%.32s' becomes %s at %.60s (press Save to apply)."),
                 v->name, strcmp(v->mode, "ro") == 0 ? _("read-only") : _("read-write"), v->target);
        return 1;
    }
    return compute_specs_edit(c->specs, 2, sel, key, key_list_action(key, mods));
}

static int compute_env_submit(void *arg)
{
    struct compute_env_ctx *c = arg;
    if (!base_valid_app_name(c->ename, 0)) {
        snprintf(notice, sizeof notice, "%s", _("Invalid container name."));
        return 0;
    }
    if (!c->orig && !base_valid_app_name(c->img, 0)) {
        snprintf(notice, sizeof notice, "%s", _("Select or download a base rootfs image first."));
        return 0;
    }
    if (c->init[0] && c->init[0] != '/') {
        snprintf(notice, sizeof notice, "%s", _("Guest init must be an absolute path inside the container."));
        return 0;
    }
    /* An edited env gets only changed options, a list (in any order: the
     * tool compares them as sets) after its --clear- option. */
    const struct compute_env_row *o = c->orig;
    char *argv[24 + 2 * (MAX_VOL_CHOICES + 2 * MAX_ENV_MOUNTS)], vols[MAX_VOL_CHOICES][200];
    int n = 0, nvols = 0;
    argv[n++] = LOCACHY_COMPUTE;
    argv[n++] = "env";
    argv[n++] = o ? "set" : "create";
    argv[n++] = c->ename;
    if (!o) { argv[n++] = "--image"; argv[n++] = c->img; }
    if (!o || o->gpu != c->want_gpu) argv[n++] = c->want_gpu ? "--gpu" : "--no-gpu";
    const char *const opts[][3] = { /* option, value, the env's value now */
        { "--net", c->want_net ? "locachy-net" : "none", o ? o->net : NULL },
        { "--memory", c->mem_max, o ? o->memory_max : NULL },
        { "--cpu", c->cpu_max, o ? o->cpu_max : NULL },
        { "--workdir", c->workdir, o ? o->workdir : NULL },
        { "--init", c->init, o ? o->init : "" },
    };
    for (size_t k = 0; k < sizeof opts / sizeof *opts; k++) {
        if (opts[k][2] && strcmp(opts[k][1], opts[k][2]) == 0) continue;
        argv[n++] = (char *)opts[k][0];
        argv[n++] = (char *)opts[k][1];
    }
    if (!o || o->autostart != c->autostart) argv[n++] = c->autostart ? "--autostart" : "--no-autostart";
    for (int i = 0; i < c->nelig; i++) {
        if (c->vols[i].on) snprintf(vols[nvols++], sizeof vols[0], "%.63s:%.119s:%.3s", c->vols[i].name, c->vols[i].target, c->vols[i].mode);
    }
    const struct { const char *clear, *flag, *now, *items; size_t stride; int n; } lists[] = {
        { "--clear-volumes", "--volume", o ? o->volumes : NULL, vols[0], sizeof vols[0], nvols },
        { "--clear-mounts", c->specs[0].flag, o ? o->mounts : NULL, c->specs[0].item[0], sizeof c->specs[0].item[0], c->specs[0].n },
        { "--clear-devices", c->specs[1].flag, o ? o->devices : NULL, c->specs[1].item[0], sizeof c->specs[1].item[0], c->specs[1].n },
    };
    for (size_t k = 0; k < sizeof lists / sizeof *lists; k++) {
        if (lists[k].now && compute_same_set(lists[k].now, lists[k].items, lists[k].stride, lists[k].n)) continue;
        if (lists[k].now) argv[n++] = (char *)lists[k].clear;
        for (int i = 0; i < lists[k].n; i++) {
            argv[n++] = (char *)lists[k].flag;
            argv[n++] = (char *)lists[k].items + (size_t)i * lists[k].stride;
        }
    }
    argv[n] = NULL;
    if (o && n == 4) {
        snprintf(notice, sizeof notice, _("Nothing changed in container '%.40s'."), c->ename);
        return 1;
    }
    int rc = compute_run_notice(argv, c->orig ? _("Saved settings for container '%.40s'.") :
                                                   _("Created compute container '%.40s'."),
                                _("Save failed: %.140s"), c->ename, _("Stop, then save"));
    return rc == 0 || close_due();
}

static int compute_env_rebuild(struct ui_field *out, int max, void *arg)
{
    struct compute_env_ctx *c = arg;
    int total = COMPUTE_ENV_VOL_ROW + c->nelig;
    for (int k = 0; k < 2; k++) {
        c->specs[k].row = total;
        total += c->specs[k].n + 1;
    }
    total++; /* Save */
    if (total > max) total = max;
    for (int i = 0; i < total - 1; i++) {
        out[i] = (struct ui_field){ .kind = UI_FIELD_ACTION, .format = compute_env_format, .on_act = compute_env_act };
    }
    if (total > 2) { out[2].kind = UI_FIELD_TOGGLE; out[2].ival = &c->want_gpu; out[2].on_act = NULL; }
    if (total > 3) { out[3].kind = UI_FIELD_TOGGLE; out[3].ival = &c->want_net; out[3].on_act = NULL; }
    if (total > 7) { out[7].kind = UI_FIELD_TOGGLE; out[7].ival = &c->autostart; out[7].on_act = NULL; }
    if (total > COMPUTE_ENV_INIT_ROW + 1) {
        out[COMPUTE_ENV_INIT_ROW] = (struct ui_field){
            .kind = UI_FIELD_TEXT, .format = compute_env_format,
            .label = _("Guest init path:"), .empty_hint = _("Blank for an image with its own startup command; a rootfs with no init found at import needs an absolute guest init path."),
            .text = c->init, .text_size = sizeof c->init,
        };
    }
    if (total > 0) {
        out[total - 1] = (struct ui_field){
            .kind = UI_FIELD_SUBMIT,
            .label = c->orig ? _("Save Container Settings") : _("Save & Create Container"),
        };
    }
    return total;
}

static int compute_env_form(const struct compute_env_row *existing)
{
    int editing = existing != NULL;
    if (!editing && compute_snap.nimages == 0) {
        char fetched[68] = "";
        if (!compute_fetch_image_screen(fetched, sizeof fetched) || compute_snap.nimages == 0) {
            if (!notice[0]) snprintf(notice, sizeof notice, "%s", _("Download or import a base image first."));
            return 0;
        }
    }
    load_storage_status();
    struct compute_env_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.orig = existing;
    ctx.want_gpu = compute_gpu ? 1 : 0;
    ctx.want_net = 1;
    compute_copy_field(ctx.workdir, sizeof ctx.workdir, "/root");
    ctx.nelig = compute_vol_choices(editing ? existing->volumes : "", ctx.vols, MAX_VOL_CHOICES);
    ctx.specs[0] = (struct compute_specs){
        .colon = 1, .flag = "--mount",
        .fmt = N_("Host mount:         %.140s  (Delete: remove)"),
        .add = N_("[ + Add extra host directory mount (host:container:rw)... ]"),
        .ask = N_("Mount spec (/host/path:/container/path[:ro|:rw], read-only unless :rw): "),
        .bad = N_("Expected /host/path:/container/path[:ro|:rw]."),
    };
    ctx.specs[1] = (struct compute_specs){
        .flag = "--device",
        .fmt = N_("Device:             %.140s  (Delete: remove)"),
        .add = N_("[ + Add host character device (/dev/host[:/dev/container])... ]"),
        .ask = N_("Character device (/dev/host[:/dev/container]; the same path if no container path): "),
        .bad = N_("Expected an absolute device path: /dev/host[:/dev/container]."),
    };

    if (editing) {
        compute_copy_field(ctx.ename, sizeof ctx.ename, existing->name);
        compute_copy_field(ctx.img, sizeof ctx.img, existing->image);
        ctx.want_gpu = existing->gpu ? 1 : 0;
        ctx.autostart = existing->autostart;
        ctx.want_net = strcmp(existing->net, "none") != 0;
        compute_copy_field(ctx.mem_max, sizeof ctx.mem_max, existing->memory_max);
        compute_copy_field(ctx.cpu_max, sizeof ctx.cpu_max, existing->cpu_max);
        compute_copy_field(ctx.workdir, sizeof ctx.workdir, existing->workdir[0] ? existing->workdir : "/");
        compute_copy_field(ctx.init, sizeof ctx.init, existing->init);
        ctx.specs[0].n = compute_split_csv(existing->mounts, ctx.specs[0].item, MAX_ENV_MOUNTS);
        ctx.specs[1].n = compute_split_csv(existing->devices, ctx.specs[1].item, MAX_ENV_MOUNTS);
    } else {
        if (compute_snap.nenvs == 0) compute_copy_field(ctx.ename, sizeof ctx.ename, "compute");
        else snprintf(ctx.ename, sizeof ctx.ename, "compute%d", compute_snap.nenvs + 1);
        int first = compute_env_next_image(&ctx, 0);
        if (first >= 0) compute_env_set_image(&ctx, first);
        const char *cvol = compute_storage_name();
        for (int i = 0; i < ctx.nelig; i++) {
            if (ctx.vols[i].mounted && ((cvol[0] && strcmp(ctx.vols[i].name, cvol) == 0) || strcmp(ctx.vols[i].role, "compute") == 0)) {
                ctx.vols[i].on = 1;
            }
        }
    }

    char bar[128], info0[256], info1[256];
    snprintf(bar, sizeof bar, editing ? _("Container Settings: %.40s") : _("New Compute Container"), ctx.ename);
    snprintf(info0, sizeof info0, _("Host GPU: %s   CDI GPU devices: %d (%.60s)"),
             compute_gpu ? _("enabled") : _("disabled"), compute_snap.gpu_devices,
             compute_snap.gpu_kinds[0] ? compute_snap.gpu_kinds :
             compute_snap.gpu_error[0] ? compute_snap.gpu_error : _("no CDI spec in /etc/cdi or /var/run/cdi"));
    if (editing && existing->running == COMPUTE_ENV_UNKNOWN) {
        compute_copy_field(info1, sizeof info1, _("status unavailable"));
    } else if (editing && existing->running == COMPUTE_ENV_RUNNING) {
        snprintf(info1, sizeof info1, "%s", _("Memory and CPU limits apply to the whole container. "
                                               "Stop it to change instance settings (Save offers it)."));
    } else {
        snprintf(info1, sizeof info1, "%s", editing ?
                 _("Editing container settings keeps all installed packages and files in its OS layer intact.") :
                 _("Configure one container below: pick image, GPU, network, and mounted storage volumes, then Save."));
    }
    struct ui_form f = {
        .bar_title = bar,
        .info = {
            info0,
            info1,
            _("Tip: Left/Right toggles options, Enter edits or runs action, d downloads another image."),
        },
        .footer = _("Up/Down: move   Left/Right: change   Enter: edit/save   r: volume read-only   d: download image   Esc: cancel"),
        .initial_sel = editing ? 2 : 0, .show_back = 1, .notice = notice, .notice_size = sizeof notice,
        .rebuild = compute_env_rebuild, .on_submit = compute_env_submit, .on_key = compute_env_key,
        .on_help = pick_wrap_help, .arg = &ctx,
    };
    int r = ui_form_run(&f);
    if (r == UI_FORM_QUIT) { closing = 1; return 0; }
    return r == 1;
}

static void compute_pair_client_interactive(void)
{
    if (access(LOCACHY_PAIR, X_OK) != 0) { snprintf(notice, sizeof notice, _("%s is not installed."), "locachy-pair"); return; }
    char name[68] = "";
    if (!prompt(_("Client peer name (e.g. macbook): "), name, sizeof name) || !name[0]) {
        snprintf(notice, sizeof notice, "%s", _("Pairing cancelled."));
        return;
    }
    if (!base_valid_app_name(name, 0)) {
        snprintf(notice, sizeof notice, "%s", _("Invalid peer name: letters, digits, . _ - only."));
        return;
    }
    char *const cmd[] = {
        "/bin/sh", "-c",
        "/usr/bin/sudo " LOCACHY_PAIR " add --scope compute --name \"$1\"; s=$?; "
        "printf '\\nCopy the token/bundle above onto your client. Enter: back. '; read -r _; exit $s",
        "sh", name, NULL
    };
    int st = in_term(cmd);
    load_paired_peers();
    load_compute_status();
    snprintf(notice, sizeof notice, st == 0 ? _("Paired compute client %.40s.") : _("Client pairing did not finish."), name);
}

static int compute_primary_env_index(void)
{
    if (compute_snap.nenvs <= 0) return -1;
    if (compute_default_env[0]) {
        for (int i = 0; i < compute_snap.nenvs; i++) {
            if (strcmp(compute_snap.envs[i].name, compute_default_env) == 0) return i;
        }
    }
    return 0;
}

static void compute_set_default_env(const char *ename)
{
    if (!ename || !ename[0]) return;
    if (rc_set("compute_default_env", ename) == 0) {
        compute_copy_field(compute_default_env, sizeof compute_default_env, ename);
        snprintf(notice, sizeof notice, _("Default working container set to '%.40s'."), ename);
    } else {
        snprintf(notice, sizeof notice, _("Cannot write %s."), RC_CONF);
    }
}

/* compute_port: HTTPS API port (also opened on Thunderbolt by tb-sync). */
static void compute_set_port(void)
{
    char buf[16], val[8];
    snprintf(buf, sizeof buf, "%d", compute_snap.port);
    if (!prompt(_("Compute HTTPS API port (1..65535): "), buf, sizeof buf) || !buf[0]) return;
    char *end = NULL;
    long v = strtol(buf, &end, 10);
    if (!end || *end || v < 1 || v > 65535) {
        snprintf(notice, sizeof notice, "%s", _("The port must be a number from 1 to 65535."));
        return;
    }
    snprintf(val, sizeof val, "%ld", v);
    if (rc_set("compute_port", val) < 0) { snprintf(notice, sizeof notice, _("Cannot write %s."), RC_CONF); return; }
    load_compute_status();
    if (submit_tb_sync()) {
        snprintf(notice, sizeof notice,
                 _("Compute HTTPS API port set to %ld (served from the API's next start); updating firewall..."), v);
    }
}

/* Interactive form for creating a compute micro-VM (ui_form_run). */
struct compute_vm_ctx {
    int mem_presets[MAX_DYN_PRESETS], cpu_presets[MAX_DYN_PRESETS];
    int nvm_mem, nvm_cpu, host_cpus, mem_mb, cpus, net_user, nvols;
    unsigned long long host_mb;
    char name[68], disk[256], ssh_user[64];
    int vol_idx[MAX_STORAGE_VOLS], vol_on[MAX_STORAGE_VOLS];
    struct compute_specs shares; /* rows after the volumes */
};

static int compute_vm_format(int idx, char *buf, size_t size, void *arg)
{
    const struct compute_vm_ctx *c = arg;
    if (idx == 0) snprintf(buf, size, _("VM name:            %.64s"), c->name);
    else if (idx == 1) snprintf(buf, size, _("Base qcow2 disk:    %.120s"), c->disk[0] ? c->disk : _("(Enter: path to read-only .qcow2)"));
    else if (idx == 2) snprintf(buf, size, _("Memory:             < %d MiB >"), c->mem_mb);
    else if (idx == 3) snprintf(buf, size, _("vCPUs:              < %d >"), c->cpus);
    else if (idx == 4) snprintf(buf, size, _("Network:            < %s >"), c->net_user ? _("user (loopback SSH forwarded)") : _("none (offline / isolated)"));
    else if (idx == 5) snprintf(buf, size, _("SSH user (opt.):    %.64s"), c->ssh_user[0] ? c->ssh_user : _("(auto)"));
    else if (idx < c->shares.row) {
        int vi = c->vol_idx[idx - 6];
        snprintf(buf, size, _("Storage volume:     [%c] %-18.18s (virtiofs tag: %-18.18s, %s)"),
                 c->vol_on[idx - 6] ? 'x' : ' ', storage_vols[vi].name, storage_vols[vi].name,
                 storage_vols[vi].mounted ? _("MOUNTED") : _("UNMOUNTED - m: mount"));
    } else compute_specs_format(&c->shares, 1, idx, buf, size);
    return 0;
}

static int compute_vm_act(int idx, int key, int dir, void *arg)
{
    struct compute_vm_ctx *c = arg;
    if (idx == 0 && key == '\n') {
        char buf[68];
        compute_copy_field(buf, sizeof buf, c->name);
        if (prompt(_("VM name: "), buf, sizeof buf) && buf[0]) {
            if (base_valid_app_name(buf, 0)) compute_copy_field(c->name, sizeof c->name, buf);
            else snprintf(notice, sizeof notice, "%s", _("Invalid name: letters, digits, . _ - only."));
        }
        return close_due() ? UI_FORM_QUIT : 1;
    }
    if (idx == 1 && key == '\n') {
        char buf[256];
        compute_copy_field(buf, sizeof buf, c->disk);
        if (prompt(_("Absolute path to base qcow2 image: "), buf, sizeof buf)) {
            if (!buf[0] || buf[0] == '/') compute_copy_field(c->disk, sizeof c->disk, buf);
            else snprintf(notice, sizeof notice, "%s", _("Base disk path must be an absolute path starting with '/'."));
        }
        return close_due() ? UI_FORM_QUIT : 1;
    }
    if (idx == 2) {
        if (dir != 0) { c->mem_mb = compute_cycle_int(c->mem_mb, c->mem_presets, c->nvm_mem, dir); return 1; }
        char buf[24];
        snprintf(buf, sizeof buf, "%d", c->mem_mb);
        if (prompt(_("Memory in MiB (256..1048576): "), buf, sizeof buf) && buf[0]) {
            int v = atoi(buf);
            if (v >= 256 && v <= 1048576) {
                c->mem_mb = v;
                if (c->host_mb > 0 && (unsigned long long)v > c->host_mb) {
                    snprintf(notice, sizeof notice, _("Warning: %d MiB exceeds host RAM (%llu MiB)."), v, c->host_mb);
                }
            } else snprintf(notice, sizeof notice, "%s", _("Memory must be between 256 and 1048576 MiB."));
        }
        return close_due() ? UI_FORM_QUIT : 1;
    }
    if (idx == 3) {
        if (dir != 0) { c->cpus = compute_cycle_int(c->cpus, c->cpu_presets, c->nvm_cpu, dir); return 1; }
        char buf[16];
        snprintf(buf, sizeof buf, "%d", c->cpus);
        if (prompt(_("vCPU count (1..256): "), buf, sizeof buf) && buf[0]) {
            int v = atoi(buf);
            if (v >= 1 && v <= 256) {
                c->cpus = v;
                if (c->host_cpus > 0 && v > c->host_cpus) {
                    snprintf(notice, sizeof notice, _("Warning: %d vCPUs exceeds host CPUs (%d)."), v, c->host_cpus);
                }
            } else snprintf(notice, sizeof notice, "%s", _("vCPUs must be between 1 and 256."));
        }
        return close_due() ? UI_FORM_QUIT : 1;
    }
    if (idx == 5 && key == '\n') {
        char buf[64];
        compute_copy_field(buf, sizeof buf, c->ssh_user);
        if (prompt(_("SSH login username (empty = auto): "), buf, sizeof buf)) compute_copy_field(c->ssh_user, sizeof c->ssh_user, buf);
        return close_due() ? UI_FORM_QUIT : 1;
    }
    if (idx >= 6 && idx < c->shares.row) { c->vol_on[idx - 6] = !c->vol_on[idx - 6]; return 1; }
    return compute_specs_edit(&c->shares, 1, idx, key, ACT_NONE);
}

static int compute_vm_key(int key, int mods, int sel, void *arg)
{
    struct compute_vm_ctx *c = arg;
    if ((key == 'm' || key == 'M') && sel >= 6 && sel < c->shares.row) {
        storage_toggle_mount(c->vol_idx[sel - 6]);
        load_storage_status();
        return 1;
    }
    return compute_specs_edit(&c->shares, 1, sel, key, key_list_action(key, mods));
}

static int compute_vm_submit(void *arg)
{
    struct compute_vm_ctx *c = arg;
    if (!base_valid_app_name(c->name, 0)) { snprintf(notice, sizeof notice, "%s", _("Invalid VM name.")); return 0; }
    if (c->disk[0] != '/') { snprintf(notice, sizeof notice, "%s", _("Specify an absolute path to a base qcow2 disk first.")); return 0; }
    char mem_s[24], cpu_s[16];
    snprintf(mem_s, sizeof mem_s, "%d", c->mem_mb);
    snprintf(cpu_s, sizeof cpu_s, "%d", c->cpus);
    char *argv[16 + 2 * (MAX_STORAGE_VOLS + MAX_ENV_MOUNTS)];
    int ac = 0;
    argv[ac++] = LOCACHY_COMPUTE; argv[ac++] = "vm"; argv[ac++] = "create"; argv[ac++] = c->name;
    argv[ac++] = "--disk"; argv[ac++] = c->disk;
    argv[ac++] = "--memory-mb"; argv[ac++] = mem_s;
    argv[ac++] = "--cpus"; argv[ac++] = cpu_s;
    argv[ac++] = "--net"; argv[ac++] = c->net_user ? "user" : "none";
    if (c->ssh_user[0]) { argv[ac++] = "--ssh-user"; argv[ac++] = c->ssh_user; }
    for (int i = 0; i < c->nvols; i++) {
        if (c->vol_on[i]) { argv[ac++] = "--volume"; argv[ac++] = storage_vols[c->vol_idx[i]].name; }
    }
    for (int i = 0; i < c->shares.n; i++) { argv[ac++] = (char *)c->shares.flag; argv[ac++] = c->shares.item[i]; }
    argv[ac] = NULL;
    return compute_run_notice(argv, _("Created compute micro-VM '%.40s'."), _("Create VM failed: %.140s"), c->name,
                              NULL) == 0;
}

static int compute_vm_rebuild(struct ui_field *out, int max, void *arg)
{
    struct compute_vm_ctx *c = arg;
    c->shares.row = 6 + c->nvols;
    int total = c->shares.row + c->shares.n + 2;
    if (total > max) total = max;
    for (int i = 0; i < total - 1; i++) {
        out[i] = (struct ui_field){ .kind = UI_FIELD_ACTION, .format = compute_vm_format, .on_act = compute_vm_act };
    }
    if (total > 4) { out[4].kind = UI_FIELD_TOGGLE; out[4].ival = &c->net_user; out[4].on_act = NULL; }
    if (total > 0) out[total - 1] = (struct ui_field){ .kind = UI_FIELD_SUBMIT, .label = _("Create Compute Micro-VM") };
    return total;
}

static int compute_vm_create_form(void)
{
    struct compute_vm_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.nvm_mem = compute_build_vm_mem_presets(ctx.mem_presets, MAX_DYN_PRESETS);
    ctx.nvm_cpu = compute_build_vm_cpu_presets(ctx.cpu_presets, MAX_DYN_PRESETS);
    ctx.host_mb = compute_host_mem_bytes() / (1024ULL * 1024ULL);
    ctx.host_cpus = compute_host_cpus();
    compute_copy_field(ctx.name, sizeof ctx.name, "vm1");
    ctx.mem_mb = 4096;
    if (ctx.nvm_mem > 0 && ctx.mem_mb > ctx.mem_presets[ctx.nvm_mem - 1]) ctx.mem_mb = ctx.mem_presets[ctx.nvm_mem - 1];
    ctx.cpus = 4;
    if (ctx.nvm_cpu > 0 && ctx.cpus > ctx.cpu_presets[ctx.nvm_cpu - 1]) ctx.cpus = ctx.cpu_presets[ctx.nvm_cpu - 1];
    ctx.net_user = 1;
    load_storage_status();
    for (int i = 0; i < nstorage_vols && ctx.nvols < MAX_STORAGE_VOLS; i++) {
        if (compute_volume_eligible(&storage_vols[i])) {
            ctx.vol_idx[ctx.nvols++] = i;
        }
    }
    ctx.shares = (struct compute_specs){
        .colon = 1, .flag = "--share",
        .fmt = N_("Host share:         %.140s  (Delete: remove)"),
        .add = N_("[ + Add virtiofs directory share (/host/dir:tag[:ro|:rw])... ]"),
        .ask = N_("Share spec (/host/dir:tag[:ro|:rw], read-only unless :rw): "),
        .bad = N_("Expected /host/dir:tag[:ro|:rw]."),
    };
    notice[0] = '\0';
    struct ui_form f = {
        .bar_title = _("New Compute Micro-VM"),
        .info = {
            _("KVM micro-VM with CoW qcow2 overlay over a read-only base disk (virtio-blk + virtiofs)."),
            _("Supports loopback SSH forwarding (--net user) and optional export to Home desktop."),
            _("Tip: Left/Right changes values, Enter edits or toggles, Delete removes a share."),
        },
        .footer = _("Up/Down: move   Left/Right: change   Enter: edit/create   Esc: cancel"),
        .show_back = 1, .notice = notice, .notice_size = sizeof notice,
        .rebuild = compute_vm_rebuild, .on_submit = compute_vm_submit, .on_key = compute_vm_key,
        .on_help = pick_wrap_help, .arg = &ctx,
    };
    int r = ui_form_run(&f);
    if (r == UI_FORM_QUIT) { closing = 1; return 0; }
    return r == 1;
}

/* Compute Node Manager: single-page interactive manager on ui_form_run. */
enum compute_mgr_kind {
    CMR_DEFAULT, CMR_DEFAULT_SETUP, CMR_ENV, CMR_ENV_ERROR, CMR_NEW_ENV,
    CMR_IMAGE, CMR_NEW_IMAGE, CMR_VM, CMR_NEW_VM, CMR_JOB,
    CMR_STORAGE, CMR_SSH_CONFIG, CMR_PAIR, CMR_PORT
};

struct compute_mgr_row {
    int kind, arg;
};

struct compute_mgr_ctx {
    struct compute_mgr_row rows[UI_FORM_MAX_FIELDS];
    int nrows, penv, confirm_key, confirm_row;
    char info[3][280];
};

static void compute_mgr_update_info(struct compute_mgr_ctx *c)
{
    const char *svol = compute_storage_name();
    char sz1[24], sz2[24], env_count[64];
    compute_env_count(env_count, sizeof env_count, 0);
    if (!compute_snap.loaded) {
        snprintf(c->info[0], sizeof c->info[0], "%s", _("Status unavailable (locachy-compute status failed)"));
        snprintf(c->info[1], sizeof c->info[1], "%s", _("Storage: status unavailable   GPU: status unavailable"));
        snprintf(c->info[2], sizeof c->info[2], "%s", _("Inventory: status unavailable"));
        return;
    }
    char paired_s[40];
    if (compute_snap.paired_peers < 0) snprintf(paired_s, sizeof paired_s, "%s", _("unknown (root required)"));
    else snprintf(paired_s, sizeof paired_s, "%d", compute_snap.paired_peers);
    const char *api_s = !compute_on ? _("OFF") : compute_snap.daemon_running ? _("ON / running") : _("ON (daemon not running)");
    snprintf(c->info[0], sizeof c->info[0], _("API: %s (port %d, %s)   Paired: %s   Host SSH: ssh -p %d %.32s"),
             api_s, compute_snap.port, compute_bind_tb ? _("Tailscale+TB") : _("Tailscale"), paired_s,
             compute_snap.ssh_port, compute_snap.ssh_prefix[0] ? compute_snap.ssh_prefix : "locachy");

    if (!svol[0]) {
        if (compute_snap.storage_total > 0) {
            text_human_size((long long)compute_snap.storage_free, sz1, sizeof sz1);
            text_human_size((long long)compute_snap.storage_total, sz2, sizeof sz2);
            snprintf(c->info[1], sizeof c->info[1], _("Storage: root disk (%s free / %s)   base: %.80s"), sz1, sz2, compute_snap.storage_base);
        } else {
            snprintf(c->info[1], sizeof c->info[1], "%s", _("Storage: root disk (/var/lib/locachy/compute)"));
        }
    } else if (compute_snap.storage_mounted) {
        text_human_size((long long)compute_snap.storage_free, sz1, sizeof sz1);
        text_human_size((long long)compute_snap.storage_total, sz2, sizeof sz2);
        snprintf(c->info[1], sizeof c->info[1], _("Storage: %.32s [MOUNTED]  %s free / %s  (%.70s)"), svol, sz1, sz2, compute_snap.storage_base);
    } else {
        snprintf(c->info[1], sizeof c->info[1], _("Storage: %.32s [UNMOUNTED]  press m to mount   %.80s"), svol, compute_snap.storage_error);
    }

    char gpubuf[128];
    if (compute_snap.gpu_devices > 0) {
        snprintf(gpubuf, sizeof gpubuf, _("GPU:%s (%d CDI: %.40s)"), compute_gpu ? _("ON") : _("OFF"), compute_snap.gpu_devices, compute_snap.gpu_kinds);
    } else if (compute_snap.gpu_error[0]) {
        snprintf(gpubuf, sizeof gpubuf, _("GPU:%s (CDI err: %.50s)"), compute_gpu ? _("ON") : _("OFF"), compute_snap.gpu_error);
    } else {
        snprintf(gpubuf, sizeof gpubuf, _("GPU:%s (no CDI spec)"), compute_gpu ? _("ON") : _("OFF"));
    }
    if (compute_snap.inventory_error[0]) {
        snprintf(c->info[2], sizeof c->info[2], _("%s   Inventory unavailable: %.90s"), gpubuf, compute_snap.inventory_error);
    } else {
        snprintf(c->info[2], sizeof c->info[2], _("%s   Inventory: %d images, %s, %d/%d jobs, %d/%d VMs"),
                 gpubuf, compute_snap.nimages, env_count,
                 compute_snap.njobs_running, compute_snap.njobs, compute_snap.nvms_running, compute_snap.nvms);
    }
}

static int compute_mgr_format(int idx, char *buf, size_t size, void *arg)
{
    const struct compute_mgr_ctx *c = arg;
    const struct compute_mgr_row *mr = &c->rows[idx];
    const char *svol = compute_storage_name();
    /* An env's instance (status columns 10-13): its connections, pid and start. */
    const struct compute_env_row *e = mr->kind == CMR_DEFAULT || mr->kind == CMR_ENV || mr->kind == CMR_ENV_ERROR ? &compute_snap.envs[mr->arg] : NULL;
    char conns[48] = "", since[64] = "";
    if (e && e->running == COMPUTE_ENV_RUNNING) {
        if (e->connections >= 0) snprintf(conns, sizeof conns, P_("%d connection", "%d connections", e->connections), e->connections);
        else snprintf(conns, sizeof conns, "%s", _("connections unknown"));
        snprintf(since, sizeof since, _("pid %d since %.24s"), e->pid, e->since);
    }
    switch (mr->kind) {
    case CMR_DEFAULT:
        snprintf(buf, size, compute_snap.nenvs > 1 ?
                 _("Default   > %-18.18s  %-7s  %-19.19s  img=%-16.16s  GPU:%-3s  net=%-11.11s  (Left/Right: switch)") :
                 _("Default   > %-18.18s  %-7s  %-19.19s  img=%-16.16s  GPU:%-3s  net=%-11.11s"),
                 e->name, compute_env_state_label(e->running), conns, e->image, e->gpu ? _("ON") : _("OFF"), e->net);
        return THEME_ACCENT_TEXT;
    case CMR_DEFAULT_SETUP: snprintf(buf, size, "%s", _("+ Set up the default working container...")); return THEME_ACCENT_TEXT;
    case CMR_ENV:
        snprintf(buf, size, _("Env       %c %-18.18s  %-7s  %-19.19s  img=%-16.16s  GPU:%-3s  net=%-11.11s  mem=%-6.6s  %-38.38s  dev=%.80s"),
                 mr->arg == c->penv ? '*' : ' ', e->name, compute_env_state_label(e->running), conns, e->image,
                 e->gpu ? _("ON") : _("OFF"), e->net, e->memory_max[0] ? e->memory_max : "-",
                 since, e->devices[0] ? e->devices : "-");
        return 0;
    case CMR_ENV_ERROR: /* an instance status error or boot failure; Enter shows it */
        snprintf(buf, size, e->running == COMPUTE_ENV_UNKNOWN ?
                 _("          Container status unavailable: %.160s  (Enter: view and copy)") :
                 _("          Start at boot failed: %.160s  (Enter: view and copy)"), e->error);
        return THEME_ERROR;
    case CMR_NEW_ENV:   snprintf(buf, size, "%s", _("+ New container...")); return THEME_ACCENT_TEXT;
    case CMR_IMAGE: {
        const struct compute_img_row *im = &compute_snap.images[mr->arg];
        snprintf(buf, size, _("Image     %-20.20s  [%-14.14s]  %-19.19s  %.45s"),
                 im->name, im->verification[0] ? im->verification : "not recorded", im->imported_at, im->source);
        return 0;
    }
    case CMR_NEW_IMAGE: snprintf(buf, size, "%s", _("+ Download or import a rootfs image...")); return THEME_ACCENT_TEXT;
    case CMR_VM: {
        const struct compute_vm_row *v = &compute_snap.vms[mr->arg];
        if (v->ssh_port > 0) {
            snprintf(buf, size, _("Micro-VM  %-18.18s  %-7s  %5d MiB  %2d vCPU  ssh=127.0.0.1:%d"),
                     v->name, v->running ? _("RUNNING") : _("stopped"), v->memory_mb, v->cpus, v->ssh_port);
        } else {
            snprintf(buf, size, _("Micro-VM  %-18.18s  %-7s  %5d MiB  %2d vCPU"),
                     v->name, v->running ? _("RUNNING") : _("stopped"), v->memory_mb, v->cpus);
        }
        return 0;
    }
    case CMR_NEW_VM:    snprintf(buf, size, "%s", _("+ Create compute micro-VM...")); return THEME_ACCENT_TEXT;
    case CMR_JOB: {
        const struct compute_job_row *j = &compute_snap.jobs[mr->arg];
        snprintf(buf, size, _("Job       %-16.16s  %-14.14s  %-9.9s  exit=%-4.4s  %.45s"),
                 j->job_id, j->env, j->state, j->exit_code[0] ? j->exit_code : "-", j->cmd);
        return 0;
    }
    case CMR_STORAGE:
        if (!compute_snap.loaded) snprintf(buf, size, "%s", _("Storage: status unavailable"));
        else if (!svol[0]) snprintf(buf, size, "%s", _("Storage: root disk (configure under Storage > Storage Volumes)"));
        else snprintf(buf, size, compute_snap.storage_mounted ?
                      _("Storage volume '%.32s' [MOUNTED]  (Enter: unmount)") :
                      _("Storage volume '%.32s' [UNMOUNTED]  (Enter: mount)"), svol);
        return 0;
    case CMR_SSH_CONFIG: snprintf(buf, size, "%s", _("View / copy host and VM SSH config")); return 0;
    case CMR_PAIR:       snprintf(buf, size, "%s", _("Pair a compute client (locachy-pair)...")); return 0;
    case CMR_PORT:       snprintf(buf, size, _("HTTPS API port: %d  (rc.conf compute_port; Enter: change)"), compute_snap.port); return 0;
    }
    return 0;
}

static int compute_mgr_act(int idx, int key, int dir, void *arg)
{
    struct compute_mgr_ctx *c = arg;
    if (idx < 0 || idx >= c->nrows) return 0;
    c->confirm_key = 0;
    c->confirm_row = -1;
    const struct compute_mgr_row *mr = &c->rows[idx];
    if (dir != 0) {
        if (mr->kind == CMR_DEFAULT && compute_snap.nenvs > 1) {
            int next = (c->penv + (dir > 0 ? 1 : compute_snap.nenvs - 1)) % compute_snap.nenvs;
            compute_set_default_env(compute_snap.envs[next].name);
            return 1;
        }
        return 0;
    }
    if (key != '\n') return 0;
    switch (mr->kind) {
    case CMR_DEFAULT:
    case CMR_ENV: {
        const struct compute_env_row *e = &compute_snap.envs[mr->arg];
        if (!compute_env_state_known(e)) return 1;
        char name[64];
        compute_copy_field(name, sizeof name, compute_snap.envs[mr->arg].name);
        compute_open_env_shell(name);
        break;
    }
    case CMR_ENV_ERROR: {
        const struct compute_env_row *env = &compute_snap.envs[mr->arg];
        char title[96];
        snprintf(title, sizeof title, env->running == COMPUTE_ENV_UNKNOWN ?
                 _("Container status unavailable: %.40s") : _("Start at boot failed: %.40s"), env->name);
        compute_view_text_screen(title, env->error);
        break;
    }
    case CMR_DEFAULT_SETUP:
    case CMR_NEW_ENV:   compute_env_form(NULL); break;
    case CMR_IMAGE: {
        const struct compute_img_row *im = &compute_snap.images[mr->arg];
        const char *badge = im->verification[0] ? im->verification : "not recorded";
        if (im->sha256_short[0]) {
            snprintf(notice, sizeof notice, _("Image '%.32s' [%s, sha256=%.16s] (imported %.20s, from %.50s)."),
                     im->name, badge, im->sha256_short, im->imported_at, im->source);
        } else {
            snprintf(notice, sizeof notice, _("Image '%.32s' [%s] (imported %.20s, from %.60s)."),
                     im->name, badge, im->imported_at, im->source);
        }
        break;
    }
    case CMR_NEW_IMAGE: compute_fetch_image_screen(NULL, 0); load_compute_status(); break;
    case CMR_VM: {
        struct compute_vm_row v = compute_snap.vms[mr->arg];
        if (!v.running) {
            char *const argv[] = { LOCACHY_COMPUTE, "vm", "start", v.name, NULL };
            compute_run_notice(argv, _("Started VM '%.32s'."), _("Start VM failed: %.120s"), v.name, NULL);
        } else {
            char *const shell[] = {
                "/bin/sh", "-c",
                "/usr/bin/sudo " LOCACHY_COMPUTE " shell --kind vm \"$1\"; s=$?; "
                "printf '\\nVM shell exited (%d). Enter: back. ' \"$s\"; read -r _; exit $s",
                "sh", v.name, NULL
            };
            in_term(shell);
            load_compute_status();
        }
        break;
    }
    case CMR_NEW_VM: compute_vm_create_form(); break;
    case CMR_JOB: {
        static char logbuf[32768];
        struct compute_job_row j = compute_snap.jobs[mr->arg];
        char title[96];
        logbuf[0] = '\0';
        char *const argv[] = { LOCACHY_COMPUTE, "job", "log", j.job_id, NULL };
        int rc = compute_exec(argv, logbuf, sizeof logbuf);
        snprintf(title, sizeof title, _("Compute Job Log: %.48s"), j.job_id);
        compute_view_text_screen(title, rc == 0 && logbuf[0] ? logbuf : _("(no log output)"));
        break;
    }
    case CMR_STORAGE:    compute_mount_storage_action(); load_compute_status(); break;
    case CMR_SSH_CONFIG: compute_view_ssh_config(); break;
    case CMR_PAIR:       compute_pair_client_interactive(); break;
    case CMR_PORT:       compute_set_port(); break;
    }
    return close_due() ? UI_FORM_QUIT : 1;
}

static int compute_mgr_key(int key, int mods, int sel, void *arg)
{
    struct compute_mgr_ctx *c = arg;
    int act = key_list_action(key, mods);
    if (act == ACT_DELETE || act == ACT_DELETE_PERMANENT) { key = K_DEL; act = ACT_NONE; }
    if (act != ACT_NONE || (key >= ' ' && key < 0x7F && (mods & (KEYS_ALT | KEYS_META)))) return 0;

    int ckey = (key >= 'A' && key <= 'Z') ? key + ('a' - 'A') : key;
    int confirming = c->confirm_key != 0 && ckey == c->confirm_key && sel == c->confirm_row;
    if (!confirming) { c->confirm_key = 0; c->confirm_row = -1; }
    const struct compute_mgr_row *cur = (sel >= 0 && sel < c->nrows) ? &c->rows[sel] : NULL;
    int kind = cur ? cur->kind : -1;

    if (ckey == 'r') {
        load_storage_status();
        load_compute_status();
        snprintf(notice, sizeof notice, "%s", compute_snap.loaded ? _("Refreshed Compute Node status.") : _("Compute Node status unavailable."));
    } else if (ckey == 'm') {
        compute_mount_storage_action();
        load_compute_status();
    } else if (ckey == 'c') {
        compute_view_ssh_config();
    } else if (ckey == 'e' && cur && (kind == CMR_DEFAULT || kind == CMR_ENV)) {
        struct compute_env_row env = compute_snap.envs[cur->arg];
        if (!compute_env_state_known(&env)) return 1;
        compute_env_form(&env);
    } else if (ckey == 'p' && cur && kind == CMR_ENV) {
        compute_set_default_env(compute_snap.envs[cur->arg].name);
    } else if (ckey == 't' && cur && (kind == CMR_DEFAULT || kind == CMR_ENV)) {
        if (!compute_env_state_known(&compute_snap.envs[cur->arg])) return 1;
        char name[64];
        compute_copy_field(name, sizeof name, compute_snap.envs[cur->arg].name);
        compute_test_env_gpu(name);
    } else if (ckey == 'x' && cur && (kind == CMR_DEFAULT || kind == CMR_ENV || kind == CMR_VM)) {
        if ((kind == CMR_DEFAULT || kind == CMR_ENV) && !compute_env_state_known(&compute_snap.envs[cur->arg])) return 1;
        int is_vm = kind == CMR_VM;
        char name[64];
        compute_copy_field(name, sizeof name, is_vm ? compute_snap.vms[cur->arg].name : compute_snap.envs[cur->arg].name);
        if (!confirming) {
            c->confirm_key = 'x';
            c->confirm_row = sel;
            snprintf(notice, sizeof notice,
                     _("Press x again to reset '%.32s' (discards its writable changes; base image and volumes stay)."), name);
        } else {
            c->confirm_key = 0; c->confirm_row = -1;
            char *const argv[] = { LOCACHY_COMPUTE, is_vm ? "vm" : "env", "reset", name, NULL };
            compute_run_notice(argv, _("Reset '%.32s'."), _("Reset failed: %.120s"), name, is_vm ? NULL : _("Stop, then reset"));
        }
    } else if (key == K_DEL && cur && (kind == CMR_ENV || kind == CMR_IMAGE || kind == CMR_VM)) {
        if (kind == CMR_ENV && !compute_env_state_known(&compute_snap.envs[cur->arg])) return 1;
        char name[64];
        const char *what = kind == CMR_ENV ? "env" : kind == CMR_IMAGE ? "image" : "vm";
        compute_copy_field(name, sizeof name, kind == CMR_ENV ? compute_snap.envs[cur->arg].name :
                           kind == CMR_IMAGE ? compute_snap.images[cur->arg].name : compute_snap.vms[cur->arg].name);
        if (kind == CMR_VM && compute_snap.vms[cur->arg].running) {
            snprintf(notice, sizeof notice, _("Stop VM '%.32s' (s) before removing it."), name);
        } else if (!confirming) {
            c->confirm_key = K_DEL;
            c->confirm_row = sel;
            snprintf(notice, sizeof notice, _("Press Delete again to remove '%.32s'."), name);
        } else {
            c->confirm_key = 0; c->confirm_row = -1;
            char *const argv[] = { LOCACHY_COMPUTE, (char *)what, "remove", name, NULL };
            compute_run_notice(argv, _("Removed '%.32s'."), _("Remove failed: %.120s"), name,
                               kind == CMR_ENV ? _("Stop, then remove") : NULL);
        }
    } else if (ckey == 's' && cur && (kind == CMR_DEFAULT || kind == CMR_ENV)) {
        /* A connection count cannot rule out guest logins or background work. */
        const struct compute_env_row *e = &compute_snap.envs[cur->arg];
        if (!compute_env_state_known(e)) return 1;
        char name[64];
        compute_copy_field(name, sizeof name, e->name);
        char *const argv[] = { LOCACHY_COMPUTE, "env", e->running == COMPUTE_ENV_RUNNING ? "stop" : "start", name, NULL };
        if (e->running == COMPUTE_ENV_RUNNING && !confirming) {
            c->confirm_key = 's';
            c->confirm_row = sel;
            snprintf(notice, sizeof notice, _("Press s again to stop '%.32s' and end all guest sessions and processes."), name);
        } else if (e->running == COMPUTE_ENV_RUNNING) {
            c->confirm_key = 0; c->confirm_row = -1;
            compute_run_notice(argv, _("Container '%.32s' is stopped."), _("Stop failed: %.120s"), name, NULL);
        } else {
            compute_run_notice(argv, _("Container '%.32s' is running."), _("Start failed: %.120s"), name, NULL);
        }
    } else if (ckey == 's' && cur && kind == CMR_VM) {
        char name[64];
        compute_copy_field(name, sizeof name, compute_snap.vms[cur->arg].name);
        char *const argv[] = { LOCACHY_COMPUTE, "vm", "stop", name, NULL };
        compute_run_notice(argv, _("Stopped VM '%.32s'."), _("Stop VM failed: %.120s"), name, NULL);
    } else if (ckey == 's' && cur && kind == CMR_JOB) {
        char jid[64];
        compute_copy_field(jid, sizeof jid, compute_snap.jobs[cur->arg].job_id);
        char *const argv[] = { LOCACHY_COMPUTE, "job", "stop", jid, NULL };
        compute_run_notice(argv, _("Compute job %.32s has already ended."), _("Stop failed: %.120s"), jid, NULL);
    } else if (ckey == 'a' && cur && kind == CMR_VM) {
        char name[64];
        compute_copy_field(name, sizeof name, compute_snap.vms[cur->arg].name);
        char *const argv[] = { LOCACHY_COMPUTE, "vm", "export-app", name,
                               "--display", "gtk", "--freeze", "qmp", "--network", "1", NULL };
        compute_run_notice(argv, _("Exported VM '%.32s' to Home (see Compute & VMs > Virtual Machines)."),
                           _("Export failed: %.120s"), name, NULL);
    } else {
        return 0;
    }
    return close_due() ? UI_FORM_QUIT : 1;
}

static int compute_mgr_rebuild(struct ui_field *out, int max, void *arg)
{
    struct compute_mgr_ctx *c = arg;
    c->penv = compute_primary_env_index();
    compute_mgr_update_info(c);
    int n = 0;
#define CMR_ADD(k, a) do { if (n < max) { c->rows[n].kind = (k); c->rows[n].arg = (a); n++; } } while (0)
    if (c->penv >= 0) CMR_ADD(CMR_DEFAULT, c->penv);
    else CMR_ADD(CMR_DEFAULT_SETUP, 0);
    for (int i = 0; i < compute_snap.nenvs; i++) {
        CMR_ADD(CMR_ENV, i);
        if (compute_snap.envs[i].error[0] || compute_snap.envs[i].running == COMPUTE_ENV_UNKNOWN) CMR_ADD(CMR_ENV_ERROR, i);
    }
    CMR_ADD(CMR_NEW_ENV, 0);
    for (int i = 0; i < compute_snap.nimages; i++) CMR_ADD(CMR_IMAGE, i);
    CMR_ADD(CMR_NEW_IMAGE, 0);
    for (int i = 0; i < compute_snap.nvms; i++) CMR_ADD(CMR_VM, i);
    CMR_ADD(CMR_NEW_VM, 0);
    for (int i = 0; i < compute_snap.njobs; i++) CMR_ADD(CMR_JOB, i);
    CMR_ADD(CMR_STORAGE, 0);
    CMR_ADD(CMR_SSH_CONFIG, 0);
    CMR_ADD(CMR_PAIR, 0);
    CMR_ADD(CMR_PORT, 0);
#undef CMR_ADD
    c->nrows = n;
    for (int i = 0; i < n; i++) {
        out[i] = (struct ui_field){ .kind = UI_FIELD_ACTION, .format = compute_mgr_format, .on_act = compute_mgr_act };
    }
    return n;
}

static void manage_compute_node(void)
{
    if (access(LOCACHY_COMPUTE, X_OK) != 0) { snprintf(notice, sizeof notice, _("%s is not installed."), "locachy-compute"); return; }
    load_storage_status();
    load_compute_status();
    struct compute_mgr_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.confirm_row = -1;
    notice[0] = '\0';
    struct ui_form f = {
        .bar_title = _("Compute Node Manager"),
        .info = { ctx.info[0], ctx.info[1], ctx.info[2] },
        .footer = _("Enter: open (local shell for containers)  e: edit  p: default  t: GPU  s: start/stop  a: Home  x: reset  Del: rm  r: refresh  Esc: back"),
        .show_back = 1, .notice = notice, .notice_size = sizeof notice,
        .rebuild = compute_mgr_rebuild, .on_key = compute_mgr_key, .on_help = pick_wrap_help, .arg = &ctx,
    };
    if (ui_form_run(&f) == UI_FORM_QUIT) { closing = 1; return; }
    if (!compute_snap.loaded) {
        snprintf(notice, sizeof notice, "%s", _("Compute Node status unavailable."));
    } else if (compute_snap.inventory_error[0]) {
        snprintf(notice, sizeof notice, _("Compute Node inventory unavailable: %.160s"), compute_snap.inventory_error);
    } else {
        snprintf(notice, sizeof notice, _("Compute Node: %d images, %d envs, %d jobs, %d VMs."),
                 compute_snap.nimages, compute_snap.nenvs, compute_snap.njobs, compute_snap.nvms);
    }
}
