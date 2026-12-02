/* Virtual Machine Apps, Maintenance Windows VM Settings, and Windows Installation Media
 * helpers for settings.c (inline sections under Settings > Compute & VMs — zero extra tabs).
 * Included by settings.c after settings-compute.inc. */

#ifndef LOCACHY_WINISO
#define LOCACHY_WINISO "/usr/local/bin/locachy-winiso"
#endif
#ifndef VM_CONF_DIR
#define VM_CONF_DIR CONTAINERS_CONF
#endif
#ifndef VM_DISKS_DIR
#define VM_DISKS_DIR "/var/lib/locachy/vm-disks"
#endif
#ifndef VM_APPS_RUN_DIR
#define VM_APPS_RUN_DIR "/run/locachy/apps"
#endif

#define MAX_VM_APPS 48
#define MAX_WINISO_LANGS 64

struct vm_app_cfg {
    char name[64];
    int is_vm;
    char vm_kind[16];     /* custom | compute | winmaint */
    char vm_name[64];     /* compute only */
    char vm_os[16];       /* linux | windows (custom only) */
    char vm_base[256];    /* read-only base disk (custom only) */
    char vm_disk[256];    /* writable disk (custom only) */
    char vm_iso[256];     /* install ISO (custom / winmaint) */
    char vm_virtio[256];  /* virtio-win ISO (custom / winmaint) */
    char vm_display[16];  /* gtk | sdl | none */
    char vm_freeze[16];   /* qmp | none */
    /* "" or -1: unset, shown as auto: locachy-app (or locachy-winmaint) decides
     * at start, and settings writes the key only once the user picks a value. */
    char vm_disk_bus[16]; /* "" | virtio | nvme | sata */
    char vm_nic[16];      /* "" | virtio | e1000e */
    char vm_gpu[16];      /* "" | 2d | gl */
    int vm_memory, vm_cpus;
    int vm_uefi, vm_tpm;  /* -1 = auto, 0, 1 */
    int vm_share_home, vm_audio;
    int network;          /* -1 = not in the file, 0, 1 */
    int from_file, running;
};

static struct vm_app_cfg vm_apps[MAX_VM_APPS];
static int vm_apps_remove_asked = -1;

struct winiso_state {
    char win_path[256], win_lang[24], virtio_path[256];
    unsigned long long win_size, virtio_size;
};

static struct winiso_state winiso_st;
static int winiso_job, vm_remove_job;
static char winiso_job_lang[24], vm_remove_name[64];
static char winiso_langs[MAX_WINISO_LANGS][24];
static int nwiniso_langs, winiso_langs_loaded;
static char winiso_lang_sel[24] = "en-US";

static const int vm_disk_sizes_gib[] = { 20, 32, 48, 64, 96, 128, 256 };
#define NVM_DISK_SIZES ((int)(sizeof vm_disk_sizes_gib / sizeof vm_disk_sizes_gib[0]))

/* Single descriptor table for NAME.conf keys (matches locachy-app's vm_check_keys). */
enum { VK_CUSTOM = 1, VK_WINMAINT = 2, VK_COMPUTE = 4, VK_ALL = 7 };
enum { VT_STR, VT_BOOL, VT_BOOL_1, VT_TRI, VT_TRI_NET, VT_POSINT };

static const struct vm_key_spec {
    const char *name;
    unsigned kinds, type;
    size_t off, size;
} vm_keys[] = {
    { "vm",            VK_ALL,                 VT_BOOL_1,  offsetof(struct vm_app_cfg, is_vm),         0 },
    { "vm_kind",       VK_ALL,                 VT_STR,     offsetof(struct vm_app_cfg, vm_kind),       sizeof vm_apps[0].vm_kind },
    { "vm_name",       VK_COMPUTE,             VT_STR,     offsetof(struct vm_app_cfg, vm_name),       sizeof vm_apps[0].vm_name },
    { "vm_os",         VK_CUSTOM,              VT_STR,     offsetof(struct vm_app_cfg, vm_os),         sizeof vm_apps[0].vm_os },
    { "vm_base",       VK_CUSTOM,              VT_STR,     offsetof(struct vm_app_cfg, vm_base),       sizeof vm_apps[0].vm_base },
    { "vm_disk",       VK_CUSTOM,              VT_STR,     offsetof(struct vm_app_cfg, vm_disk),       sizeof vm_apps[0].vm_disk },
    { "vm_iso",        VK_CUSTOM|VK_WINMAINT,  VT_STR,     offsetof(struct vm_app_cfg, vm_iso),        sizeof vm_apps[0].vm_iso },
    { "vm_virtio_iso", VK_CUSTOM|VK_WINMAINT,  VT_STR,     offsetof(struct vm_app_cfg, vm_virtio),     sizeof vm_apps[0].vm_virtio },
    { "vm_display",    VK_ALL,                 VT_STR,     offsetof(struct vm_app_cfg, vm_display),    sizeof vm_apps[0].vm_display },
    { "vm_freeze",     VK_ALL,                 VT_STR,     offsetof(struct vm_app_cfg, vm_freeze),     sizeof vm_apps[0].vm_freeze },
    { "network",       VK_ALL,                 VT_TRI_NET, offsetof(struct vm_app_cfg, network),       0 },
    { "vm_memory",     VK_CUSTOM|VK_WINMAINT,  VT_POSINT,  offsetof(struct vm_app_cfg, vm_memory),     0 },
    { "vm_cpus",       VK_CUSTOM|VK_WINMAINT,  VT_POSINT,  offsetof(struct vm_app_cfg, vm_cpus),       0 },
    { "vm_disk_bus",   VK_CUSTOM|VK_WINMAINT,  VT_STR,     offsetof(struct vm_app_cfg, vm_disk_bus),   sizeof vm_apps[0].vm_disk_bus },
    { "vm_nic",        VK_CUSTOM|VK_WINMAINT,  VT_STR,     offsetof(struct vm_app_cfg, vm_nic),        sizeof vm_apps[0].vm_nic },
    { "vm_gpu",        VK_CUSTOM,              VT_STR,     offsetof(struct vm_app_cfg, vm_gpu),        sizeof vm_apps[0].vm_gpu },
    { "vm_uefi",       VK_CUSTOM,              VT_TRI,     offsetof(struct vm_app_cfg, vm_uefi),       0 },
    { "vm_tpm",        VK_CUSTOM,              VT_TRI,     offsetof(struct vm_app_cfg, vm_tpm),        0 },
    { "vm_share_home", VK_CUSTOM,              VT_BOOL,    offsetof(struct vm_app_cfg, vm_share_home), 0 },
    { "vm_audio",      VK_CUSTOM,              VT_BOOL,    offsetof(struct vm_app_cfg, vm_audio),      0 },
};
#define NVM_KEYS ((int)(sizeof vm_keys / sizeof *vm_keys))

static int vm_valid_tag(const char *s)
{
    size_t n = strlen(s);
    const char *dash = (n >= 5 && n <= 10) ? strchr(s, '-') : NULL;
    if (!dash) return 0;
    size_t a = (size_t)(dash - s), b = strlen(dash + 1);
    if (a < 2 || a > 3 || b < 2 || b > 4) return 0;
    for (size_t i = 0; i < a; i++) if (s[i] < 'a' || s[i] > 'z') return 0;
    for (size_t i = 0; i < b; i++) if (!isalnum((unsigned char)dash[1 + i])) return 0;
    return 1;
}

static void load_winiso_langs(void)
{
    if (winiso_langs_loaded) return;
    winiso_langs_loaded = 1;
    nwiniso_langs = 0;
    if (access(LOCACHY_WINISO, X_OK) != 0) return;
    char out[4096] = "", *save = NULL;
    char *const argv[] = { LOCACHY_WINISO, "languages", "--tsv", NULL };
    command_output(argv, out, sizeof out);
    for (char *line = strtok_r(out, "\r\n", &save); line && nwiniso_langs < MAX_WINISO_LANGS;
         line = strtok_r(NULL, "\r\n", &save)) {
        char *tab = strchr(line, '\t');
        if (tab) *tab = '\0';
        if (vm_valid_tag(line)) compute_copy_field(winiso_langs[nwiniso_langs++], sizeof winiso_langs[0], line);
    }
}

static int vm_path_safe(const char *p)
{
    if (!p || p[0] != '/' || strpbrk(p, "\"'\n\r`$") != NULL) return 0;
    if (strstr(p, "/../") != NULL || strcmp(p, "/..") == 0) return 0;
    size_t n = strlen(p);
    return !(n >= 3 && strcmp(p + n - 3, "/..") == 0);
}

static void vm_cfg_unset(struct vm_app_cfg *c)
{
    memset(c, 0, sizeof *c);
    c->vm_uefi = c->vm_tpm = c->network = -1;
}

static void vm_cfg_fill_shown(struct vm_app_cfg *c)
{
    if (!c->vm_kind[0]) compute_copy_field(c->vm_kind, sizeof c->vm_kind, "custom");
    if (!c->vm_os[0]) compute_copy_field(c->vm_os, sizeof c->vm_os,
                                         strcmp(c->vm_kind, "winmaint") == 0 ? "windows" : "linux");
    if (!c->vm_display[0]) compute_copy_field(c->vm_display, sizeof c->vm_display, "gtk");
    if (!c->vm_freeze[0]) compute_copy_field(c->vm_freeze, sizeof c->vm_freeze, "qmp");
    if (c->vm_memory <= 0) c->vm_memory = 4096;
    if (c->vm_cpus <= 0) c->vm_cpus = 4;
}

static void vm_cfg_defaults(struct vm_app_cfg *c, const char *kind, const char *os_name)
{
    vm_cfg_unset(c);
    c->is_vm = 1;
    compute_copy_field(c->vm_kind, sizeof c->vm_kind, (kind && kind[0]) ? kind : "custom");
    compute_copy_field(c->vm_os, sizeof c->vm_os, (os_name && os_name[0]) ? os_name : "windows");
    c->network = 1;
    if (strcmp(c->vm_kind, "winmaint") == 0) {
        compute_copy_field(c->name, sizeof c->name, WINMAINT_APP);
        compute_copy_field(c->vm_os, sizeof c->vm_os, "windows");
    }
    vm_cfg_fill_shown(c);
}

static void vm_cfg_orig(const struct vm_app_cfg *loaded, struct vm_app_cfg *orig)
{
    *orig = *loaded;
    if (loaded->from_file) return;
    orig->is_vm = 0;
    orig->vm_kind[0] = orig->vm_os[0] = orig->vm_display[0] = orig->vm_freeze[0] = '\0';
    orig->vm_name[0] = orig->vm_base[0] = orig->vm_disk[0] = '\0';
    orig->network = -1;
}

static const char *vm_auto(const char *v) { return v && v[0] ? v : _("auto"); }

static void on_vm_conf_kv(const char *k, const char *v, void *arg)
{
    char *base = arg;
    for (int i = 0; i < NVM_KEYS; i++) {
        const struct vm_key_spec *s = &vm_keys[i];
        if (strcmp(k, s->name) != 0) continue;
        if (s->type == VT_STR) compute_copy_field(base + s->off, s->size, v);
        else if (s->type == VT_POSINT) *(int *)(base + s->off) = atoi(v);
        else if (s->type == VT_TRI) *(int *)(base + s->off) = v[0] ? strcmp(v, "1") == 0 : -1;
        else *(int *)(base + s->off) = strcmp(v, "1") == 0;
        return;
    }
}

static const char *vm_key_value(const struct vm_app_cfg *c, const struct vm_key_spec *s, char *buf, size_t size)
{
    const char *base = (const char *)c;
    if (s->type == VT_STR) return base[s->off] ? base + s->off : NULL;
    int v = *(const int *)(base + s->off);
    if (s->type == VT_BOOL_1) return v ? "1" : NULL;
    if (s->type == VT_TRI || s->type == VT_TRI_NET) {
        if (v < 0) return NULL;
        return v ? "1" : "0";
    }
    if (s->type == VT_BOOL) return v ? "1" : "0";
    if (v <= 0) return NULL;
    snprintf(buf, size, "%d", v);
    return buf;
}

static int vm_cmp_name(const void *a, const void *b)
{
    return strcmp(((const struct vm_app_cfg *)a)->name, ((const struct vm_app_cfg *)b)->name);
}

static void load_vm_apps(void)
{
    int prev = nvm_apps;
    nvm_apps = nvm_apps_running = 0;
    DIR *d = opendir(VM_CONF_DIR);
    if (!d) { if (prev != nvm_apps) row_maps_dirty = entries_dirty = 1; return; }
    struct dirent *e;
    while ((e = readdir(d)) != NULL && nvm_apps < MAX_VM_APPS) {
        size_t len = strlen(e->d_name);
        if (len <= 5 || len - 5 >= sizeof vm_apps[0].name || strcmp(e->d_name + len - 5, ".conf") != 0) continue;
        struct vm_app_cfg c;
        vm_cfg_unset(&c);
        snprintf(c.name, sizeof c.name, "%.*s", (int)(len - 5), e->d_name);
        char path[600], rpath[512];
        snprintf(path, sizeof path, "%.320s/%s", VM_CONF_DIR, e->d_name);
        c.from_file = conf_read(path, on_vm_conf_kv, &c) == 0;
        if (!c.is_vm) continue;
        if (!c.vm_kind[0]) compute_copy_field(c.vm_kind, sizeof c.vm_kind, "custom");
        if (strcmp(c.vm_kind, "winmaint") == 0) continue;
        vm_cfg_fill_shown(&c);
        snprintf(rpath, sizeof rpath, "%.320s/%.63s.ready", VM_APPS_RUN_DIR, c.name);
        struct stat st;
        c.running = (stat(rpath, &st) == 0);
        if (c.running) nvm_apps_running++;
        vm_apps[nvm_apps++] = c;
    }
    closedir(d);
    if (nvm_apps > 1) qsort(vm_apps, (size_t)nvm_apps, sizeof vm_apps[0], vm_cmp_name);
    if (prev != nvm_apps) row_maps_dirty = entries_dirty = 1;
}

static void winiso_probe(const char *kind, char *path, size_t psize, unsigned long long *sz)
{
    char out[512] = "";
    char *const argv[] = { LOCACHY_WINISO, "path", (char *)kind, NULL };
    command_output(argv, out, sizeof out);
    char *nl = strpbrk(out, "\r\n");
    if (nl) *nl = '\0';
    if (out[0] != '/') return;
    compute_copy_field(path, psize, out);
    struct stat st;
    if (stat(out, &st) == 0) *sz = (unsigned long long)st.st_size;
}

static void load_winiso_status(void)
{
    memset(&winiso_st, 0, sizeof winiso_st);
    load_winiso_langs();
    if (access(LOCACHY_WINISO, X_OK) != 0) return;
    winiso_probe("windows", winiso_st.win_path, sizeof winiso_st.win_path, &winiso_st.win_size);
    if (winiso_st.win_path[0]) {
        const char *base = strrchr(winiso_st.win_path, '/');
        base = base ? base + 1 : winiso_st.win_path;
        if (strncmp(base, "windows-11-", 11) == 0) {
            const char *dot = strstr(base + 11, ".iso");
            if (dot && dot > base + 11 && (size_t)(dot - (base + 11)) < sizeof winiso_st.win_lang) {
                snprintf(winiso_st.win_lang, sizeof winiso_st.win_lang, "%.*s", (int)(dot - (base + 11)), base + 11);
            }
        }
    }
    winiso_probe("virtio-win", winiso_st.virtio_path, sizeof winiso_st.virtio_path, &winiso_st.virtio_size);
}

static void winiso_check(void)
{
    struct jobs_row r;
    char log[96];
    if (winiso_job && job_ended(winiso_job, &r, log, sizeof log)) {
        winiso_job = 0;
        load_winiso_status();
        entries_dirty = full_redraw = 1;
        if (strcmp(r.state, "done") == 0) {
            snprintf(notice, sizeof notice, _("Windows 11 ISO (%s) downloaded and verified."),
                     winiso_job_lang[0] ? winiso_job_lang : "en-US");
        } else {
            snprintf(notice, sizeof notice, _("Windows ISO download failed: %.120s"), r.last[0] ? r.last : log);
        }
        winiso_job_lang[0] = '\0';
    }
    if (vm_remove_job && job_ended(vm_remove_job, &r, log, sizeof log)) {
        vm_remove_job = 0;
        load_vm_apps();
        entries_dirty = full_redraw = 1;
        if (strcmp(r.state, "done") == 0) snprintf(notice, sizeof notice, _("Removed VM app '%.40s'."), vm_remove_name);
        else snprintf(notice, sizeof notice, _("Remove VM app failed: %.120s"), r.last[0] ? r.last : log);
        vm_remove_name[0] = '\0';
    }
}

static int vm_write_conf(const struct vm_app_cfg *c, const struct vm_app_cfg *orig, char *why, size_t wsize)
{
    if (!base_valid_app_name(c->name, 0)) { snprintf(why, wsize, "%s", _("invalid VM name")); return -1; }
    char path[512];
    snprintf(path, sizeof path, "%.320s/%.63s.conf", VM_CONF_DIR, c->name);
    if (mkdir(VM_CONF_DIR, 0755) != 0 && errno != EEXIST) {
        snprintf(why, wsize, "%.60s: %.80s", VM_CONF_DIR, strerror(errno));
        return -1;
    }
    const char *kind = c->vm_kind[0] ? c->vm_kind : "custom";
    unsigned kbit = strcmp(kind, "compute") == 0 ? VK_COMPUTE : strcmp(kind, "winmaint") == 0 ? VK_WINMAINT : VK_CUSTOM;
    struct conf_change changes[NVM_KEYS];
    char now[NVM_KEYS][32], was[32];
    size_t n = 0;
    for (int k = 0; k < NVM_KEYS; k++) {
        if (!(vm_keys[k].kinds & kbit)) continue;
        const char *v = vm_key_value(c, &vm_keys[k], now[k], sizeof now[k]);
        const char *o = vm_key_value(orig, &vm_keys[k], was, sizeof was);
        if ((v == NULL) == (o == NULL) && (v == NULL || strcmp(v, o) == 0)) continue;
        changes[n++] = (struct conf_change){ vm_keys[k].name, v };
    }
    if (n == 0) return 0;
    if (conf_update(path, changes, n) != 0) {
        snprintf(why, wsize, "%.80s: %.70s", path, strerror(errno));
        return -1;
    }
    return 0;
}

static int vm_create_blank_qcow2(const char *name, int size_gib, char *out_path, size_t out_size,
                                 char *why, size_t wsize)
{
    char sz[24], run_out[256] = "";
    mkdir(VM_DISKS_DIR, 0755);
    int pn = snprintf(out_path, out_size, "%.180s/%.63s.qcow2", VM_DISKS_DIR, name);
    if (pn < 0 || (size_t)pn >= out_size) { snprintf(why, wsize, "%s", _("disk path is too long")); return -1; }
    struct stat st;
    if (stat(out_path, &st) == 0) { snprintf(why, wsize, _("disk already exists: %.100s"), out_path); return -1; }
    snprintf(sz, sizeof sz, "%dG", size_gib);
    char *const argv[] = { "/usr/bin/qemu-img", "create", "-f", "qcow2", out_path, sz, NULL };
    if (compute_exec(argv, run_out, sizeof run_out) != 0) {
        snprintf(why, wsize, "%s", run_out[0] ? run_out : _("qemu-img create failed"));
        return -1;
    }
    if (geteuid() == 0) { if (chown(out_path, 1000, 1000) != 0) {} chmod(out_path, 0644); }
    return 0;
}

static int vm_find_str(const char *s, const char *const *vals, int n)
{
    for (int i = 0; i < n; i++) if (strcmp(s, vals[i]) == 0) return i;
    return 0;
}

/* Single interactive form for custom, winmaint, and compute VM apps on ui_form_run. */
static const char *const vm_bus_vals[]    = { "", "virtio", "nvme", "sata" };
static const char *const vm_nic_vals[]    = { "", "virtio", "e1000e" };
static const char *const vm_gpu_vals[]    = { "", "2d", "gl" };
static const char *const vm_disp_vals[]   = { "gtk", "sdl" };
static const char *const vm_freeze_vals[] = { "qmp", "none" };
static const int vm_tri_vals[]            = { -1, 1, 0 };

struct vm_form_ctx {
    struct vm_app_cfg cfg, orig;
    int editing, is_custom, is_winmaint;
    int os_i, stor_i, blank_gib, uefi_i, tpm_i, bus_i, nic_i, gpu_i, disp_i, freeze_i, net_on, net_init;
    char blank_mode_lbl[64], disk_unit[128], compute_lbl[144];
    const char *stor_choices[3], *os_choices[2], *uefi_choices[3], *tpm_choices[3], *bus_choices[4], *nic_choices[3];
#define VM_FORM_ROWS 20
    char *pbuf[VM_FORM_ROWS];          /* per row: the text a name/path row edits, its size and prompt */
    size_t psize[VM_FORM_ROWS];
    const char *plabel[VM_FORM_ROWS];
};

/* The original typed-number prompt: out-of-range input keeps the value and says why (err, when given). */
static int vm_prompt_int(const char *label, int *val, int lo, int hi, const char *err)
{
    char buf[24];
    snprintf(buf, sizeof buf, "%d", *val);
    if (prompt(label, buf, sizeof buf) && buf[0]) {
        int v = atoi(buf);
        if (v >= lo && v <= hi) *val = v;
        else if (err) snprintf(notice, sizeof notice, "%s", err);
    }
    return close_due() ? UI_FORM_QUIT : 1;
}

static int vm_act_hw(int idx, int key, int dir, void *arg)
{
    struct vm_form_ctx *c = arg;
    (void)key;
    int is_mem = (c->is_custom && idx == 6) || (c->is_winmaint && idx == 0);
    if (dir != 0) {
        int p[MAX_DYN_PRESETS];
        if (is_mem) c->cfg.vm_memory = compute_cycle_int(c->cfg.vm_memory, p, compute_build_vm_mem_presets(p, MAX_DYN_PRESETS), dir);
        else c->cfg.vm_cpus = compute_cycle_int(c->cfg.vm_cpus, p, compute_build_vm_cpu_presets(p, MAX_DYN_PRESETS), dir);
        return 1;
    }
    /* Enter: the original prompt and its range check (ui_form's own INT prompt clamps silently). */
    if (is_mem) {
        if (c->is_winmaint) return vm_prompt_int(_("Memory in MiB (1024..262144): "), &c->cfg.vm_memory, 1024, 262144, NULL);
        return vm_prompt_int(_("Memory in MiB (512..262144): "), &c->cfg.vm_memory, 512, 262144,
                             _("Memory must be between 512 and 262144 MiB."));
    }
    if (c->is_winmaint) return vm_prompt_int(_("vCPU count (1..128): "), &c->cfg.vm_cpus, 1, 128, NULL);
    return vm_prompt_int(_("vCPU count (1..128): "), &c->cfg.vm_cpus, 1, 128, _("vCPUs must be between 1 and 128."));
}

static int vm_act_blank_size(int idx, int key, int dir, void *arg)
{
    struct vm_form_ctx *c = arg;
    (void)idx; (void)key;
    if (dir == 0) return 1;
    c->blank_gib = compute_cycle_int(c->blank_gib, vm_disk_sizes_gib, NVM_DISK_SIZES, dir);
    return 1;
}

static int vm_fmt_combo(int idx, char *buf, size_t size, void *arg)
{
    const struct vm_form_ctx *c = arg;
    if (idx == 14) {
        snprintf(buf, size, _("Graphics / Audio:   < %s > / audio %s  (Enter: toggle audio)"),
                 c->gpu_i == 0 ? _("auto") : c->gpu_i == 2 ? _("OpenGL (virgl)") : _("2D (virtio-vga)"),
                 c->cfg.vm_audio ? _("ON") : _("OFF"));
    } else {
        snprintf(buf, size, _("Display / Freeze:   < %s > / freeze %s  (Enter: toggle freeze)"),
                 vm_disp_vals[c->disp_i], vm_freeze_vals[c->freeze_i]);
    }
    return 0;
}

static int vm_act_combo(int idx, int key, int dir, void *arg)
{
    struct vm_form_ctx *c = arg;
    (void)key;
    if (idx == 14) {
        if (dir != 0) {
            if (c->os_i == 1) c->gpu_i = (c->gpu_i + (dir < 0 ? 2 : 1)) % 3;
            else snprintf(notice, sizeof notice, "%s", _("OpenGL (virgl) is Linux guests only; press Enter to toggle audio."));
        } else c->cfg.vm_audio = !c->cfg.vm_audio;
    } else {
        if (dir != 0) c->disp_i = !c->disp_i;
        else c->freeze_i = !c->freeze_i;
    }
    return 1;
}

static int vm_act_no_enter(int idx, int key, int dir, void *arg)
{
    (void)idx; (void)key; (void)arg;
    return dir == 0; /* Enter did nothing on these rows; Left/Right cycle them */
}

/* Name and path rows: the original prompt, checked as typed (a valid name; a safe absolute path, or empty). */
static int vm_act_text(int idx, int key, int dir, void *arg)
{
    struct vm_form_ctx *c = arg;
    (void)key;
    if (dir != 0 || idx < 0 || idx >= VM_FORM_ROWS || !c->pbuf[idx]) return 1;
    int is_name = c->pbuf[idx] == c->cfg.name;
    if (is_name && c->editing) return 0; /* the fixed name */
    char buf[256];
    compute_copy_field(buf, sizeof buf, c->pbuf[idx]);
    if (prompt(c->plabel[idx], buf, c->psize[idx] < sizeof buf ? c->psize[idx] : sizeof buf) && (buf[0] || !is_name)) {
        if (is_name ? base_valid_app_name(buf, 0) : (!buf[0] || vm_path_safe(buf))) {
            compute_copy_field(c->pbuf[idx], c->psize[idx], buf);
        } else {
            snprintf(notice, sizeof notice, "%s", is_name ? _("Invalid name: letters, digits, . _ - only.") :
                                                            _("Path must be absolute without '..' or quotes."));
        }
    }
    return close_due() ? UI_FORM_QUIT : 1;
}

#define VM_TEXT(lbl, buf, plbl, hint, ro) do { \
        c->pbuf[n] = (buf); c->psize[n] = sizeof(buf); c->plabel[n] = (plbl); \
        out[n++] = (struct ui_field){ .label = (lbl), .kind = UI_FIELD_TEXT, .text = (buf), .text_size = sizeof(buf), \
                                      .empty_hint = (hint), .readonly = (ro), .on_act = vm_act_text }; \
    } while (0)

static int vm_form_rebuild(struct ui_field *out, int max, void *arg)
{
    struct vm_form_ctx *c = arg;
    struct vm_app_cfg *g = &c->cfg;
    if (c->os_i == 0 && c->gpu_i == 2) c->gpu_i = 0;
    memset(c->pbuf, 0, sizeof c->pbuf);
    int n = 0;
    c->os_choices[0] = _("Windows (UEFI + TPM + Hyper-V)"); c->os_choices[1] = _("Linux (virtio)");
    c->uefi_choices[0] = _("auto"); c->uefi_choices[1] = _("ON (OVMF)"); c->uefi_choices[2] = _("OFF (SeaBIOS)");
    c->tpm_choices[0]  = _("auto"); c->tpm_choices[1]  = _("ON");        c->tpm_choices[2]  = _("OFF");
    c->bus_choices[0]  = _("auto"); c->bus_choices[1]  = "virtio"; c->bus_choices[2] = "nvme"; c->bus_choices[3] = "sata";
    c->nic_choices[0]  = _("auto"); c->nic_choices[1]  = "virtio"; c->nic_choices[2] = "e1000e";
    if (c->is_custom) {
        int stor_mode = c->editing ? c->stor_i + 1 : c->stor_i;
        int is_win = c->os_i == 0;
        snprintf(c->blank_mode_lbl, sizeof c->blank_mode_lbl, _("Create blank qcow2 (%d GiB)"), c->blank_gib);
        c->stor_choices[0] = c->blank_mode_lbl;
        c->stor_choices[1] = _("CoW overlay on read-only base (vm_base)");
        c->stor_choices[2] = _("Direct writable disk image (vm_disk)");
        snprintf(c->disk_unit, sizeof c->disk_unit, _(" GiB  (%.64s/%.32s.qcow2)"), VM_DISKS_DIR, g->name);
        VM_TEXT(_("VM app name:"), g->name, _("VM app name: "), NULL, c->editing);
        out[n++] = (struct ui_field){ .label = _("Guest OS profile:"), .kind = UI_FIELD_CHOICE, .ival = &c->os_i, .choices = c->os_choices,
                                      .nchoices = 2, .on_act = vm_act_no_enter };
        out[n++] = (struct ui_field){ .label = _("Disk mode:"), .kind = UI_FIELD_CHOICE, .ival = &c->stor_i, .on_act = vm_act_no_enter,
                                      .choices = c->editing ? c->stor_choices + 1 : c->stor_choices, .nchoices = c->editing ? 2 : 3 };
        if (stor_mode == 0) {
            out[n++] = (struct ui_field){ .label = _("New disk size:"), .kind = UI_FIELD_INT, .ival = &c->blank_gib,
                                          .unit = c->disk_unit, .on_act = vm_act_blank_size };
        } else if (stor_mode == 1) {
            VM_TEXT(_("Base disk path:"), g->vm_base, _("Base disk path (read-only qcow2/raw): "), _("(Enter: path to read-only qcow2/raw)"), 0);
        } else {
            VM_TEXT(_("Writable disk path:"), g->vm_disk, _("Writable disk path (qcow2/raw): "), _("(Enter: path to qcow2/raw disk)"), 0);
        }
        VM_TEXT(_("Install ISO:"), g->vm_iso, _("Install ISO path (empty = auto/none): "),
                is_win ? _("(auto from locachy-winiso / Enter: custom)") : _("(none / Enter: path to .iso)"), 0);
        VM_TEXT(_("virtio-win ISO:"), g->vm_virtio, _("virtio-win ISO path (empty = auto/none): "),
                is_win ? _("(auto from locachy-winiso / Enter: custom)") : _("(none)"), 0);
        out[n++] = (struct ui_field){ .label = _("Memory:"), .kind = UI_FIELD_INT, .ival = &g->vm_memory, .min = 512, .max = 262144, .unit = " MiB", .on_act = vm_act_hw };
        out[n++] = (struct ui_field){ .label = _("vCPUs:"), .kind = UI_FIELD_INT, .ival = &g->vm_cpus, .min = 1, .max = 128, .on_act = vm_act_hw };
        out[n++] = (struct ui_field){ .label = _("UEFI firmware:"), .kind = UI_FIELD_CHOICE, .ival = &c->uefi_i, .choices = c->uefi_choices, .nchoices = 3 };
        out[n++] = (struct ui_field){ .label = _("TPM 2.0 (swtpm):"), .kind = UI_FIELD_CHOICE, .ival = &c->tpm_i, .choices = c->tpm_choices, .nchoices = 3 };
        out[n++] = (struct ui_field){ .label = _("Disk bus:"), .kind = UI_FIELD_CHOICE, .ival = &c->bus_i, .choices = c->bus_choices, .nchoices = 4,
                                      .on_act = vm_act_no_enter };
        out[n++] = (struct ui_field){ .label = _("Network:"), .kind = UI_FIELD_TOGGLE, .ival = &c->net_on, .on_label = _("ON (locachy-net)"), .off_label = _("OFF (isolated)") };
        out[n++] = (struct ui_field){ .label = _("NIC model:"), .kind = UI_FIELD_CHOICE, .ival = &c->nic_i, .choices = c->nic_choices, .nchoices = 3,
                                      .on_act = vm_act_no_enter };
        out[n++] = (struct ui_field){ .label = _("Share Home (virtiofs):"), .kind = UI_FIELD_TOGGLE, .ival = &g->vm_share_home, .on_label = _("ON (tag: home)"), .off_label = _("OFF") };
        out[n++] = (struct ui_field){ .kind = UI_FIELD_ACTION, .format = vm_fmt_combo, .on_act = vm_act_combo };
        out[n++] = (struct ui_field){ .kind = UI_FIELD_ACTION, .format = vm_fmt_combo, .on_act = vm_act_combo };
        out[n++] = (struct ui_field){ .kind = UI_FIELD_SUBMIT, .label = c->editing ? _("Save VM App Settings") : _("Save & Register VM App in Home") };
    } else if (c->is_winmaint) {
        out[n++] = (struct ui_field){ .label = _("Memory:"), .kind = UI_FIELD_INT, .ival = &g->vm_memory, .min = 1024, .max = 262144, .unit = " MiB", .on_act = vm_act_hw };
        out[n++] = (struct ui_field){ .label = _("vCPUs:"), .kind = UI_FIELD_INT, .ival = &g->vm_cpus, .min = 1, .max = 128, .on_act = vm_act_hw };
        out[n++] = (struct ui_field){ .label = _("Disk bus:"), .kind = UI_FIELD_CHOICE, .ival = &c->bus_i, .choices = c->bus_choices, .nchoices = 3,
                                      .on_act = vm_act_no_enter };
        out[n++] = (struct ui_field){ .label = _("NIC model:"), .kind = UI_FIELD_CHOICE, .ival = &c->nic_i, .choices = c->nic_choices, .nchoices = 3,
                                      .on_act = vm_act_no_enter };
        out[n++] = (struct ui_field){ .label = _("Network:"), .kind = UI_FIELD_TOGGLE, .ival = &c->net_on, .on_label = _("ON (locachy-net)"), .off_label = _("OFF (isolated)") };
        out[n++] = (struct ui_field){ .label = _("Freeze on switch:"), .kind = UI_FIELD_CHOICE, .ival = &c->freeze_i, .choices = vm_freeze_vals, .nchoices = 2 };
        out[n++] = (struct ui_field){ .label = _("Display backend:"), .kind = UI_FIELD_CHOICE, .ival = &c->disp_i, .choices = vm_disp_vals, .nchoices = 2,
                                      .on_act = vm_act_no_enter };
        VM_TEXT(_("Install ISO:"), g->vm_iso, _("Custom Windows ISO path (empty = auto): "), _("(auto from locachy-winiso / Enter: custom)"), 0);
        VM_TEXT(_("virtio-win ISO:"), g->vm_virtio, _("Custom virtio-win ISO path (empty = auto): "),
                _("(auto from locachy-winiso / Enter: custom)"), 0);
        out[n++] = (struct ui_field){ .kind = UI_FIELD_SUBMIT, .label = _("Save Maintenance Windows VM Settings") };
    } else {
        snprintf(c->compute_lbl, sizeof c->compute_lbl, "%.64s -> %.64s", g->name, g->vm_name[0] ? g->vm_name : g->name);
        out[n++] = (struct ui_field){ .label = _("Compute VM app:"), .kind = UI_FIELD_TEXT, .text = c->compute_lbl, .readonly = 1 };
        out[n++] = (struct ui_field){ .label = _("Display backend:"), .kind = UI_FIELD_CHOICE, .ival = &c->disp_i, .choices = vm_disp_vals, .nchoices = 2,
                                      .on_act = vm_act_no_enter };
        out[n++] = (struct ui_field){ .label = _("Freeze on switch:"), .kind = UI_FIELD_CHOICE, .ival = &c->freeze_i, .choices = vm_freeze_vals, .nchoices = 2,
                                      .on_act = vm_act_no_enter };
        out[n++] = (struct ui_field){ .label = _("Network:"), .kind = UI_FIELD_TOGGLE, .ival = &c->net_on, .on_label = _("ON (locachy-net)"), .off_label = _("OFF (isolated)") };
        out[n++] = (struct ui_field){ .kind = UI_FIELD_SUBMIT, .label = _("Save Compute VM App Settings") };
    }
    return n < max ? n : max;
}

static int vm_form_submit(void *arg)
{
    struct vm_form_ctx *c = arg;
    struct vm_app_cfg *g = &c->cfg;
    char why[160] = "";
    compute_copy_field(g->vm_os, sizeof g->vm_os, c->os_i == 0 ? "windows" : "linux");
    compute_copy_field(g->vm_disk_bus, sizeof g->vm_disk_bus, vm_bus_vals[c->bus_i]);
    compute_copy_field(g->vm_nic, sizeof g->vm_nic, vm_nic_vals[c->nic_i]);
    compute_copy_field(g->vm_gpu, sizeof g->vm_gpu, vm_gpu_vals[c->gpu_i]);
    compute_copy_field(g->vm_display, sizeof g->vm_display, vm_disp_vals[c->disp_i]);
    compute_copy_field(g->vm_freeze, sizeof g->vm_freeze, vm_freeze_vals[c->freeze_i]);
    g->vm_uefi = vm_tri_vals[c->uefi_i];
    g->vm_tpm = vm_tri_vals[c->tpm_i];
    if (!c->editing || c->net_on != c->net_init) g->network = c->net_on;
    if (c->is_custom) {
        if (!base_valid_app_name(g->name, 0)) { snprintf(notice, sizeof notice, "%s", _("Invalid VM name.")); return 0; }
        int stor_mode = c->editing ? c->stor_i + 1 : c->stor_i;
        if (stor_mode == 0) {
            char new_disk[256] = "";
            if (vm_create_blank_qcow2(g->name, c->blank_gib, new_disk, sizeof new_disk, why, sizeof why) < 0) {
                snprintf(notice, sizeof notice, _("Could not create disk: %.120s"), why);
                return 0;
            }
            compute_copy_field(g->vm_disk, sizeof g->vm_disk, new_disk);
            g->vm_base[0] = '\0';
        } else if (stor_mode == 1) {
            if (!vm_path_safe(g->vm_base)) { snprintf(notice, sizeof notice, "%s", _("Set a valid absolute base disk path first.")); return 0; }
            g->vm_disk[0] = '\0';
        } else {
            if (!vm_path_safe(g->vm_disk)) { snprintf(notice, sizeof notice, "%s", _("Set a valid absolute writable disk path first.")); return 0; }
            g->vm_base[0] = '\0';
        }
    }
    if (vm_write_conf(g, &c->orig, why, sizeof why) < 0) {
        snprintf(notice, sizeof notice, c->is_winmaint ? _("Save winmaint.conf failed: %.120s") :
                 c->is_custom ? _("Save VM config failed: %.120s") : _("Save failed: %.120s"), why);
        return 0;
    }
    load_vm_apps();
    if (c->is_winmaint) snprintf(notice, sizeof notice, "%s", _("Saved Maintenance Windows VM settings."));
    else if (c->is_custom && !c->editing) snprintf(notice, sizeof notice, _("Created VM app '%.40s' (now visible in Home)."), g->name);
    else snprintf(notice, sizeof notice, _("Saved VM app '%.40s'."), g->name);
    return 1;
}

static int vm_app_form(const struct vm_app_cfg *existing)
{
    struct vm_form_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.editing = existing != NULL;
    if (ctx.editing) ctx.cfg = *existing;
    else { vm_cfg_defaults(&ctx.cfg, "custom", "windows"); compute_copy_field(ctx.cfg.name, sizeof ctx.cfg.name, "win11"); }
    vm_cfg_orig(&ctx.cfg, &ctx.orig);
    ctx.is_custom = strcmp(ctx.cfg.vm_kind, "custom") == 0;
    ctx.is_winmaint = strcmp(ctx.cfg.vm_kind, "winmaint") == 0;
    ctx.os_i = strcmp(ctx.cfg.vm_os, "windows") == 0 ? 0 : 1;
    ctx.stor_i = (ctx.editing && ctx.is_custom) ? (ctx.cfg.vm_base[0] ? 0 : 1) : 0;
    ctx.blank_gib = 64;
    ctx.uefi_i = ctx.cfg.vm_uefi < 0 ? 0 : ctx.cfg.vm_uefi ? 1 : 2;
    ctx.tpm_i = ctx.cfg.vm_tpm < 0 ? 0 : ctx.cfg.vm_tpm ? 1 : 2;
    ctx.bus_i = vm_find_str(ctx.cfg.vm_disk_bus, vm_bus_vals, ctx.is_winmaint ? 3 : 4);
    ctx.nic_i = vm_find_str(ctx.cfg.vm_nic, vm_nic_vals, 3);
    ctx.gpu_i = vm_find_str(ctx.cfg.vm_gpu, vm_gpu_vals, 3);
    ctx.disp_i = vm_find_str(ctx.cfg.vm_display, vm_disp_vals, 2);
    ctx.freeze_i = vm_find_str(ctx.cfg.vm_freeze, vm_freeze_vals, 2);
    ctx.net_on = ctx.net_init = ctx.cfg.network > 0;

    char bar[128], iso_note[256];
    if (ctx.is_winmaint) snprintf(bar, sizeof bar, "%s", _("Maintenance Windows VM Settings"));
    else if (ctx.editing) snprintf(bar, sizeof bar, _("VM App Settings: %.40s (%s)"), ctx.cfg.name, ctx.cfg.vm_kind);
    else snprintf(bar, sizeof bar, "%s", _("New Virtual Machine App"));

    const char *info0, *info1;
    if (ctx.is_winmaint) {
        info0 = _("Configures /etc/locachy/containers/winmaint.conf for the in-OS Maintenance Windows VM.");
        snprintf(iso_note, sizeof iso_note,
                 _("Auto ISOs: Windows 11 %s, virtio-win %s (leave ISO fields blank to use automatically)."),
                 winiso_st.win_path[0] ? _("installed") : _("missing"),
                 winiso_st.virtio_path[0] ? _("installed") : _("missing"));
        info1 = iso_note;
    } else if (ctx.is_custom) {
        info0 = _("Managed KVM virtual machine app registered in Home (runs as uid 1000 in its own cgroup).");
        if (winiso_st.win_path[0] && winiso_st.virtio_path[0]) {
            snprintf(iso_note, sizeof iso_note,
                     _("Windows ISOs ready (Win11 %s + virtio-win); blank ISO fields use them automatically."),
                     winiso_st.win_lang[0] ? winiso_st.win_lang : "default");
        } else {
            snprintf(iso_note, sizeof iso_note,
                     _("Auto ISOs: Windows 11 %s, virtio-win %s (download under Windows Installation Media or set paths below)."),
                     winiso_st.win_path[0] ? _("installed") : _("missing"),
                     winiso_st.virtio_path[0] ? _("installed") : _("missing"));
        }
        info1 = iso_note;
    } else {
        info0 = _("Desktop launcher settings for a compute micro-VM exported to Home.");
        info1 = _("Hardware limits (memory/vCPU/disk) belong to Compute Node Manager > Micro-VMs.");
    }

    notice[0] = '\0';
    struct ui_form f = {
        .bar_title = bar,
        .info = { info0, info1, _("Tip: Left/Right toggles options, Enter edits or saves, Esc cancels.") },
        .footer = _("Up/Down: move   Left/Right: change   Enter: edit/save   Esc: cancel"),
        .label_width = 23, .initial_sel = ctx.editing ? 1 : 0, .show_back = 1,
        .notice = notice, .notice_size = sizeof notice,
        .rebuild = vm_form_rebuild, .on_submit = vm_form_submit,
        .on_help = pick_wrap_help, .arg = &ctx,
    };
    int r = ui_form_run(&f);
    if (r == UI_FORM_QUIT) { closing = 1; return 0; }
    return r == 1;
}

static void vm_app_action_row(int idx, const char *action, const char *ok_fmt, const char *err_fmt)
{
    if (idx < 0 || idx >= nvm_apps) return;
    char name[64], why[160] = "";
    compute_copy_field(name, sizeof name, vm_apps[idx].name);
    vm_apps_remove_asked = -1;
    if (base_app_action(action, name, why, sizeof why) == 0) snprintf(notice, sizeof notice, ok_fmt, name);
    else snprintf(notice, sizeof notice, err_fmt, name, why[0] ? why : _("desktop session unavailable"));
    load_vm_apps();
}

static void vm_app_start_row(int idx)
{
    vm_app_action_row(idx, "start", _("Opening VM app '%.40s' on desktop."), _("Cannot start VM app '%.40s': %.100s"));
}

static void vm_app_edit_row(int idx)
{
    if (idx < 0 || idx >= nvm_apps) return;
    struct vm_app_cfg copy = vm_apps[idx];
    vm_apps_remove_asked = -1;
    vm_app_form(&copy);
    entries_dirty = full_redraw = 1;
}

static void vm_app_stop_row(int idx)
{
    vm_app_action_row(idx, "stop", _("Requested graceful shutdown for VM '%.40s'."), _("Cannot stop VM '%.40s': %.100s"));
}

static void vm_app_remove_row(int idx)
{
    if (idx < 0 || idx >= nvm_apps) return;
    if (vm_remove_job) { snprintf(notice, sizeof notice, "%s", _("Wait: a VM removal job is already running.")); return; }
    if (vm_apps[idx].running) { snprintf(notice, sizeof notice, _("Stop VM '%.40s' (press s) before removing it."), vm_apps[idx].name); return; }
    if (vm_apps_remove_asked != idx) {
        vm_apps_remove_asked = idx;
        snprintf(notice, sizeof notice,
                 _("Press Delete again to remove VM app '%.40s' (user base/disk files are kept)."), vm_apps[idx].name);
        return;
    }
    vm_apps_remove_asked = -1;
    char name[64], why[160] = "";
    compute_copy_field(name, sizeof name, vm_apps[idx].name);
    int id = 0, pos = 0;
    const char *args[] = { name, NULL };
    if (jobs_submit("app-remove", args, &id, &pos, why, sizeof why) < 0) {
        snprintf(notice, sizeof notice, _("Could not remove VM app '%.40s': %.100s"), name, why);
        return;
    }
    vm_remove_job = id;
    compute_copy_field(vm_remove_name, sizeof vm_remove_name, name);
    snprintf(notice, sizeof notice, _("Removing VM app '%.40s'..."), name);
}

static void vm_new_app_row(void)
{
    vm_apps_remove_asked = -1;
    vm_app_form(NULL);
    entries_dirty = full_redraw = 1;
}

static void vm_load_winmaint_conf(struct vm_app_cfg *wcfg)
{
    char path[512];
    snprintf(path, sizeof path, "%.320s/%s.conf", VM_CONF_DIR, WINMAINT_APP);
    vm_cfg_unset(wcfg);
    wcfg->from_file = conf_read(path, on_vm_conf_kv, wcfg) == 0;
    if (!wcfg->from_file) vm_cfg_defaults(wcfg, "winmaint", "windows");
    else { compute_copy_field(wcfg->vm_kind, sizeof wcfg->vm_kind, "winmaint"); vm_cfg_fill_shown(wcfg); }
    compute_copy_field(wcfg->name, sizeof wcfg->name, WINMAINT_APP);
}

static void winmaint_conf_summary(char *out, size_t size)
{
    struct vm_app_cfg wcfg;
    vm_load_winmaint_conf(&wcfg);
    snprintf(out, size, _("%d MiB, %d vCPU, disk %s, NIC %s, freeze:%s  (Enter)"),
             wcfg.vm_memory, wcfg.vm_cpus, vm_auto(wcfg.vm_disk_bus), vm_auto(wcfg.vm_nic), wcfg.vm_freeze);
}

static void winmaint_conf_row(void)
{
    struct vm_app_cfg wcfg;
    vm_load_winmaint_conf(&wcfg);
    vm_app_form(&wcfg);
    entries_dirty = full_redraw = 1;
}

static void winmaint_stop_vm_row(void)
{
    char why[160] = "";
    if (base_app_action("stop", WINMAINT_APP, why, sizeof why) == 0) {
        snprintf(notice, sizeof notice, "%s", _("Requested graceful QMP shutdown for Maintenance Windows VM."));
    } else {
        snprintf(notice, sizeof notice, _("Cannot stop Maintenance Windows VM: %.100s"),
                 why[0] ? why : _("desktop session unavailable"));
    }
    winmaint_load_targets();
    load_vm_apps();
}

static void winiso_cycle_lang(int dir)
{
    load_winiso_langs();
    if (nwiniso_langs <= 0) {
        snprintf(notice, sizeof notice, "%s", access(LOCACHY_WINISO, X_OK) != 0 ?
                 _("locachy-winiso is not installed: it lists the languages Microsoft offers.") :
                 _("locachy-winiso listed no languages."));
        return;
    }
    int li = compute_cycle_str(winiso_lang_sel, &winiso_langs[0][0], sizeof winiso_langs[0], nwiniso_langs, dir);
    compute_copy_field(winiso_lang_sel, sizeof winiso_lang_sel, winiso_langs[li]);
    snprintf(notice, sizeof notice, _("Windows 11 ISO download language set to %s."), winiso_lang_sel);
}

static void winiso_prompt_lang(void)
{
    char buf[24];
    compute_copy_field(buf, sizeof buf, winiso_lang_sel);
    if (prompt(_("Language tag (e.g. en-US, zh-CN): "), buf, sizeof buf) && buf[0]) {
        if (vm_valid_tag(buf)) {
            compute_copy_field(winiso_lang_sel, sizeof winiso_lang_sel, buf);
            snprintf(notice, sizeof notice, _("Windows 11 ISO download language set to %s."), winiso_lang_sel);
        } else snprintf(notice, sizeof notice, "%s", _("Invalid tag: expected e.g. en-US or zh-CN."));
    }
}

static void winiso_fetch_row(void)
{
    if (access(LOCACHY_WINISO, X_OK) != 0) { snprintf(notice, sizeof notice, _("%s is not installed."), "locachy-winiso"); return; }
    if (winiso_job) { snprintf(notice, sizeof notice, _("Windows 11 ISO download is already running (job #%d)."), winiso_job); return; }
    char why[160] = "";
    int id = 0, pos = 0;
    const char *args[] = { "--lang", winiso_lang_sel, NULL };
    if (jobs_submit("winiso-fetch", args, &id, &pos, why, sizeof why) < 0) {
        snprintf(notice, sizeof notice, _("Could not start Windows ISO download: %.120s"), why);
        return;
    }
    winiso_job = id;
    compute_copy_field(winiso_job_lang, sizeof winiso_job_lang, winiso_lang_sel);
    snprintf(notice, sizeof notice,
             _("Started Windows 11 ISO download (%s, job #%d). Closing Settings keeps it running."), winiso_lang_sel, id);
}

static void winiso_check_service_row(void)
{
    if (access(LOCACHY_WINISO, X_OK) != 0) { snprintf(notice, sizeof notice, _("%s is not installed."), "locachy-winiso"); return; }
    char *const cmd[] = {
        "/bin/sh", "-c",
        LOCACHY_WINISO " check --lang \"$1\"; s=$?; "
        "printf '\\nExit %d. Enter: back. ' \"$s\"; read -r _; exit $s",
        "sh", winiso_lang_sel, NULL
    };
    int st = in_term(cmd);
    load_winiso_status();
    snprintf(notice, sizeof notice, st == 0 ?
             _("Microsoft download check succeeded for %s.") :
             _("Microsoft download check failed for %s (exit %d)."), winiso_lang_sel, st);
}
