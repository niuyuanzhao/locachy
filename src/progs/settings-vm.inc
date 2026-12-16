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
enum { VT_STR, VT_BOOL, VT_BOOL_1, VT_TRI, VT_POSINT };

static const struct vm_key_spec {
    const char *name;
    unsigned kinds, type;
    size_t off, size;
} vm_keys[] = {
    { "vm",            VK_ALL,                 VT_BOOL_1, offsetof(struct vm_app_cfg, is_vm),         0 },
    { "vm_kind",       VK_ALL,                 VT_STR,    offsetof(struct vm_app_cfg, vm_kind),       sizeof vm_apps[0].vm_kind },
    { "vm_name",       VK_COMPUTE,             VT_STR,    offsetof(struct vm_app_cfg, vm_name),       sizeof vm_apps[0].vm_name },
    { "vm_os",         VK_CUSTOM,              VT_STR,    offsetof(struct vm_app_cfg, vm_os),         sizeof vm_apps[0].vm_os },
    { "vm_base",       VK_CUSTOM,              VT_STR,    offsetof(struct vm_app_cfg, vm_base),       sizeof vm_apps[0].vm_base },
    { "vm_disk",       VK_CUSTOM,              VT_STR,    offsetof(struct vm_app_cfg, vm_disk),       sizeof vm_apps[0].vm_disk },
    { "vm_iso",        VK_CUSTOM|VK_WINMAINT,  VT_STR,    offsetof(struct vm_app_cfg, vm_iso),        sizeof vm_apps[0].vm_iso },
    { "vm_virtio_iso", VK_CUSTOM|VK_WINMAINT,  VT_STR,    offsetof(struct vm_app_cfg, vm_virtio),     sizeof vm_apps[0].vm_virtio },
    { "vm_display",    VK_ALL,                 VT_STR,    offsetof(struct vm_app_cfg, vm_display),    sizeof vm_apps[0].vm_display },
    { "vm_freeze",     VK_ALL,                 VT_STR,    offsetof(struct vm_app_cfg, vm_freeze),     sizeof vm_apps[0].vm_freeze },
    { "network",       VK_ALL,                 VT_TRI,    offsetof(struct vm_app_cfg, network),       0 },
    { "vm_memory",     VK_CUSTOM|VK_WINMAINT,  VT_POSINT, offsetof(struct vm_app_cfg, vm_memory),     0 },
    { "vm_cpus",       VK_CUSTOM|VK_WINMAINT,  VT_POSINT, offsetof(struct vm_app_cfg, vm_cpus),       0 },
    { "vm_disk_bus",   VK_CUSTOM|VK_WINMAINT,  VT_STR,    offsetof(struct vm_app_cfg, vm_disk_bus),   sizeof vm_apps[0].vm_disk_bus },
    { "vm_nic",        VK_CUSTOM|VK_WINMAINT,  VT_STR,    offsetof(struct vm_app_cfg, vm_nic),        sizeof vm_apps[0].vm_nic },
    { "vm_gpu",        VK_CUSTOM,              VT_STR,    offsetof(struct vm_app_cfg, vm_gpu),        sizeof vm_apps[0].vm_gpu },
    { "vm_uefi",       VK_CUSTOM,              VT_TRI,    offsetof(struct vm_app_cfg, vm_uefi),       0 },
    { "vm_tpm",        VK_CUSTOM,              VT_TRI,    offsetof(struct vm_app_cfg, vm_tpm),        0 },
    { "vm_share_home", VK_CUSTOM,              VT_BOOL,   offsetof(struct vm_app_cfg, vm_share_home), 0 },
    { "vm_audio",      VK_CUSTOM,              VT_BOOL,   offsetof(struct vm_app_cfg, vm_audio),      0 },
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
    char out[4096] = "", *cur = out, *f[2];
    char *const argv[] = { LOCACHY_WINISO, "languages", "--tsv", NULL };
    command_output(argv, out, sizeof out);
    while (nwiniso_langs < MAX_WINISO_LANGS && base_tsv_next(&cur, f, 2) > 0)
        if (vm_valid_tag(f[0])) base_copy_z(winiso_langs[nwiniso_langs++], sizeof winiso_langs[0], f[0]);
}

static int vm_path_safe(const char *p)
{
    if (!p || p[0] != '/' || strpbrk(p, "\"'\n\r`$") != NULL) return 0;
    if (strstr(p, "/../") != NULL || strcmp(p, "/..") == 0) return 0;
    size_t n = strlen(p);
    return !(n >= 3 && strcmp(p + n - 3, "/..") == 0);
}

static void vm_cfg_init(struct vm_app_cfg *c, const char *kind, const char *os_name)
{
    memset(c, 0, sizeof *c);
    c->vm_uefi = c->vm_tpm = c->network = -1;
    if (!kind) return;
    c->is_vm = 1;
    base_copy_z(c->vm_kind, sizeof c->vm_kind, kind[0] ? kind : "custom");
    base_copy_z(c->vm_os, sizeof c->vm_os, (os_name && os_name[0]) ? os_name : "windows");
    c->network = 1;
    if (strcmp(c->vm_kind, "winmaint") == 0) {
        base_copy_z(c->name, sizeof c->name, WINMAINT_APP);
        base_copy_z(c->vm_os, sizeof c->vm_os, "windows");
    }
}

static void vm_cfg_fill_shown(struct vm_app_cfg *c)
{
    if (!c->vm_kind[0]) base_copy_z(c->vm_kind, sizeof c->vm_kind, "custom");
    if (!c->vm_os[0]) base_copy_z(c->vm_os, sizeof c->vm_os,
                                  strcmp(c->vm_kind, "winmaint") == 0 ? "windows" : "linux");
    if (!c->vm_display[0]) base_copy_z(c->vm_display, sizeof c->vm_display, "gtk");
    if (!c->vm_freeze[0]) base_copy_z(c->vm_freeze, sizeof c->vm_freeze, "qmp");
    if (c->vm_memory <= 0) c->vm_memory = 4096;
    if (c->vm_cpus <= 0) c->vm_cpus = 4;
}

static void on_vm_conf_kv(const char *k, const char *v, void *arg)
{
    char *base = arg;
    for (int i = 0; i < NVM_KEYS; i++) {
        const struct vm_key_spec *s = &vm_keys[i];
        if (strcmp(k, s->name) != 0) continue;
        if (s->type == VT_STR) base_copy_z(base + s->off, s->size, v);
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
    if (s->type == VT_TRI) return v < 0 ? NULL : v ? "1" : "0";
    if (s->type == VT_BOOL) return v ? "1" : "0";
    if (v <= 0) return NULL;
    snprintf(buf, size, "%d", v);
    return buf;
}

static void load_vm_apps(void)
{
    int prev = nvm_apps;
    nvm_apps = 0;
    DIR *d = opendir(VM_CONF_DIR);
    if (!d) { if (prev != nvm_apps) row_maps_dirty = entries_dirty = 1; return; }
    struct dirent *e;
    while ((e = readdir(d)) != NULL && nvm_apps < MAX_VM_APPS) {
        size_t len = strlen(e->d_name);
        if (len <= 5 || len - 5 >= sizeof vm_apps[0].name || strcmp(e->d_name + len - 5, ".conf") != 0) continue;
        struct vm_app_cfg c;
        vm_cfg_init(&c, NULL, NULL);
        snprintf(c.name, sizeof c.name, "%.*s", (int)(len - 5), e->d_name);
        char path[600], rpath[512];
        snprintf(path, sizeof path, "%.320s/%s", VM_CONF_DIR, e->d_name);
        c.from_file = conf_read(path, on_vm_conf_kv, &c) == 0;
        if (!c.is_vm) continue;
        if (!c.vm_kind[0]) base_copy_z(c.vm_kind, sizeof c.vm_kind, "custom");
        if (strcmp(c.vm_kind, "winmaint") == 0) continue;
        vm_cfg_fill_shown(&c);
        snprintf(rpath, sizeof rpath, "%.320s/%.63s.ready", VM_APPS_RUN_DIR, c.name);
        struct stat st;
        c.running = (stat(rpath, &st) == 0);
        vm_apps[nvm_apps++] = c;
    }
    closedir(d);
    if (nvm_apps > 1) qsort(vm_apps, (size_t)nvm_apps, sizeof vm_apps[0], by_name);
    if (prev != nvm_apps) row_maps_dirty = entries_dirty = 1;
}

static void load_winiso_status(void)
{
    memset(&winiso_st, 0, sizeof winiso_st);
    load_winiso_langs();
    if (access(LOCACHY_WINISO, X_OK) != 0) return;
    struct { const char *kind; char *path; size_t psize; unsigned long long *sz; } probes[2] = {
        { "windows", winiso_st.win_path, sizeof winiso_st.win_path, &winiso_st.win_size },
        { "virtio-win", winiso_st.virtio_path, sizeof winiso_st.virtio_path, &winiso_st.virtio_size },
    };
    for (int i = 0; i < 2; i++) {
        char out[512] = "";
        char *const argv[] = { LOCACHY_WINISO, "path", (char *)probes[i].kind, NULL };
        command_output(argv, out, sizeof out);
        out[strcspn(out, "\r\n")] = '\0';
        if (out[0] != '/') continue;
        base_copy_z(probes[i].path, probes[i].psize, out);
        struct stat st;
        if (stat(out, &st) == 0) *probes[i].sz = (unsigned long long)st.st_size;
    }
    if (winiso_st.win_path[0]) {
        const char *base = strrchr(winiso_st.win_path, '/');
        base = base ? base + 1 : winiso_st.win_path;
        if (strncmp(base, "windows-11-", 11) == 0) {
            const char *dot = strstr(base + 11, ".iso");
            if (dot && dot > base + 11 && (size_t)(dot - (base + 11)) < sizeof winiso_st.win_lang)
                snprintf(winiso_st.win_lang, sizeof winiso_st.win_lang, "%.*s", (int)(dot - (base + 11)), base + 11);
        }
    }
}

static void winiso_done(const struct jobs_row *r, const char *log, int st)
{
    (void)r; (void)log;
    if (st > 0) noticef(_("Windows 11 ISO (%s) downloaded and verified."), winiso_job_lang[0] ? winiso_job_lang : "en-US");
    winiso_job_lang[0] = '\0';
}

static inline void winiso_check(void) { poll_settings_jobs(&winiso_job); }

/* Single interactive form for custom, winmaint, and compute VM apps on ui_form_run. */
static const char *const vm_bus_vals[]    = { "", "virtio", "nvme", "sata" };
static const char *const vm_nic_vals[]    = { "", "virtio", "e1000e" };
static const char *const vm_gpu_vals[]    = { "", "2d", "gl" };
static const char *const vm_disp_vals[]   = { "gtk", "sdl" };
static const char *const vm_freeze_vals[] = { "qmp", "none" };
static const int vm_tri_vals[]            = { -1, 1, 0 };

enum {
    VF_NAME = VMR_MICRO_CPU + 1, VF_OS, VF_STOR, VF_BLANK, VF_BASE, VF_DISK, VF_ISO, VF_VIRTIO,
    VF_UEFI, VF_TPM, VF_BUS, VF_NET, VF_NIC, VF_HOME,
    VF_GPU_AUDIO, VF_DISP_FREEZE, VF_DISP, VF_FREEZE, VF_COMPUTE, VF_SUBMIT,
};

struct vm_form_ctx {
    struct vm_app_cfg cfg, orig;
    int editing, is_custom, is_winmaint;
    int os_i, stor_i, blank_gib, uefi_i, tpm_i, bus_i, nic_i, gpu_i, disp_i, freeze_i, net_on, net_init;
    char blank_mode_lbl[64], disk_unit[128], compute_lbl[144];
    const struct ui_field_spec *fields;
};

static int vm_fmt_combo(const struct ui_field *field, char *buf, size_t size, void *arg)
{
    const struct vm_form_ctx *c = arg;
    if (field->id == VF_GPU_AUDIO) {
        snprintf(buf, size, _("Graphics / Audio:   < %s > / audio %s  (Enter: toggle audio)"),
                 c->gpu_i == 0 ? _("auto") : c->gpu_i == 2 ? _("OpenGL (virgl)") : _("2D (virtio-vga)"),
                 c->cfg.vm_audio ? _("ON") : _("OFF"));
    } else {
        snprintf(buf, size, _("Display / Freeze:   < %s > / freeze %s  (Enter: toggle freeze)"),
                 vm_disp_vals[c->disp_i], vm_freeze_vals[c->freeze_i]);
    }
    return 0;
}

/* These choices reserve Enter (for the paired toggle, where present).
 * Disk size has a nonuniform set of presets and is not typed. */
static int vm_choice_step(struct ui_field *field, enum ui_field_event event, const struct ui_input *in, void *arg)
{
    (void)in;
    struct vm_form_ctx *c = arg;
    if (event == UI_FIELD_ENTER) {
        if (field->id == VF_GPU_AUDIO) c->cfg.vm_audio = !c->cfg.vm_audio;
        else if (field->id == VF_DISP_FREEZE) c->freeze_i = !c->freeze_i;
        return 1;
    }
    int dir = (event == UI_FIELD_ADJUST_RIGHT) - (event == UI_FIELD_ADJUST_LEFT);
    if (!dir) return 0;
    if (field->id == VF_BLANK) c->blank_gib = cycle_numeric_choice(c->blank_gib, vm_disk_sizes_gib, NVM_DISK_SIZES, dir, 1);
    else if (field->id == VF_GPU_AUDIO && c->os_i == 0)
        set_notice(_("OpenGL (virgl) is Linux guests only; press Enter to toggle audio."));
    else return 0;
    return 1;
}

static int vm_iso_action(int id, int key, int mods, int dir, void *arg)
{
    (void)mods; (void)dir;
    if (id != VF_ISO && id != VF_VIRTIO) return 0;
    struct vm_form_ctx *c = arg;
    char *dst = id == VF_ISO ? c->cfg.vm_iso : c->cfg.vm_virtio;
    if (key == K_DEL || key == '\b' || key == 127) {
        dst[0] = '\0';
        set_notice(id == VF_ISO ? _("Install ISO cleared (auto/none).") : _("virtio-win ISO cleared (auto/none)."));
        return 1;
    }
    char path[512];
    int chosen;
    if (key == 'e' || key == 'E') {
        const char *label = id == VF_ISO ?
            (c->is_winmaint ? _("Custom Windows ISO path (empty = auto): ") : _("Install ISO path (empty = auto/none): ")) :
            (c->is_winmaint ? _("Custom virtio-win ISO path (empty = auto): ") : _("virtio-win ISO path (empty = auto/none): "));
        base_copy_z(path, sizeof path, dst);
        chosen = prompt(label, path, sizeof c->cfg.vm_iso);
    } else if (key == '\n' || key == ' ' || key == K_POINTER) {
        const char *label = id == VF_ISO ? _("Install ISO: Enter on an .iso file.") : _("virtio-win ISO: Enter on an .iso file.");
        chosen = pick_user_file(dst, "Downloads", "/var/lib/locachy/isos", "", label, path, sizeof path);
    } else return 0;
    if (chosen) {
        if (!path[0] || vm_path_safe(path)) base_copy_z(dst, sizeof c->cfg.vm_iso, path);
        else set_notice(_("Path must be absolute without '..' or quotes."));
    }
    return close_due() ? UI_FORM_QUIT : 1;
}

static int vm_form_rebuild(struct ui_field *out, int max, void *arg)
{
    struct vm_form_ctx *c = arg;
    struct vm_app_cfg *g = &c->cfg;
    if (c->os_i == 0 && c->gpu_i == 2) c->gpu_i = 0;
    static const int custom[] = { VF_NAME, VF_OS, VF_STOR, 0, VF_ISO, VF_VIRTIO, VMR_MEM, VMR_CPU,
        VF_UEFI, VF_TPM, VF_BUS, VF_NET, VF_NIC, VF_HOME, VF_GPU_AUDIO, VF_DISP_FREEZE, VF_SUBMIT };
    static const int winmaint[] = { VMR_MEM, VMR_CPU, VF_BUS, VF_NIC, VF_NET, VF_FREEZE, VF_DISP, VF_ISO, VF_VIRTIO, VF_SUBMIT };
    static const int compute[] = { VF_COMPUTE, VF_DISP, VF_FREEZE, VF_NET, VF_SUBMIT };
    int stor_mode = c->stor_i + c->editing;
    const int *order = c->is_custom ? custom : c->is_winmaint ? winmaint : compute;
    const char *iso_hint = c->is_winmaint || c->os_i == 0 ? _("(auto from locachy-winiso / Enter: pick, e: type, Del: clear)") :
        _("(none / Enter: pick .iso, e: type, Del: clear)");
    snprintf(c->blank_mode_lbl, sizeof c->blank_mode_lbl, _("Create blank qcow2 (%d GiB)"), c->blank_gib);
    snprintf(c->disk_unit, sizeof c->disk_unit, _(" GiB  (%.64s/%.32s.qcow2)"), VM_DISKS_DIR, g->name);
    int n = 0;
    for (; n < max; n++) {
        int id = order[n];
        if (!id) id = stor_mode == 0 ? VF_BLANK : stor_mode == 1 ? VF_BASE : VF_DISK;
        ui_form_emit_fields(&out[n], 1, &c->fields[id], 1, c, 0, c);
        switch (id) {
        case VF_BLANK: out[n].unit = c->disk_unit; break;
        case VMR_MEM: out[n].unit = " MiB"; break;
        case VF_ISO: case VF_VIRTIO: out[n].empty_hint = iso_hint; break;
        case VF_NET: out[n].on_label = _("ON (locachy-net)"); out[n].off_label = _("OFF (isolated)"); break;
        case VF_HOME: out[n].on_label = _("ON (tag: home)"); break;
        }
        if (id == VF_SUBMIT) return n + 1;
    }
    return n;
}

static int vm_form_submit(void *arg)
{
    struct vm_form_ctx *c = arg;
    struct vm_app_cfg *g = &c->cfg;
    int stor_mode = c->stor_i + c->editing;
    if (c->is_custom) {
        if (!base_valid_app_name(g->name, 0)) { set_notice(_("Invalid VM name.")); return 0; }
        if (stor_mode == 1 && !vm_path_safe(g->vm_base)) { set_notice(_("Set a valid absolute base disk path first.")); return 0; }
        if (stor_mode == 2 && !vm_path_safe(g->vm_disk)) { set_notice(_("Set a valid absolute writable disk path first.")); return 0; }
    }
    char why[160] = "";
    base_copy_z(g->vm_os, sizeof g->vm_os, c->os_i == 0 ? "windows" : "linux");
    base_copy_z(g->vm_disk_bus, sizeof g->vm_disk_bus, vm_bus_vals[c->bus_i]);
    base_copy_z(g->vm_nic, sizeof g->vm_nic, vm_nic_vals[c->nic_i]);
    base_copy_z(g->vm_gpu, sizeof g->vm_gpu, vm_gpu_vals[c->gpu_i]);
    base_copy_z(g->vm_display, sizeof g->vm_display, vm_disp_vals[c->disp_i]);
    base_copy_z(g->vm_freeze, sizeof g->vm_freeze, vm_freeze_vals[c->freeze_i]);
    g->vm_uefi = vm_tri_vals[c->uefi_i];
    g->vm_tpm = vm_tri_vals[c->tpm_i];
    if (!c->editing || c->net_on != c->net_init) g->network = c->net_on;
    if (c->is_custom) {
        if (stor_mode == 0) {
            char new_disk[256] = "", sz[24], run_out[256] = "";
            mkdir(VM_DISKS_DIR, 0755);
            struct stat st;
            int pn = snprintf(new_disk, sizeof new_disk, "%.180s/%.63s.qcow2", VM_DISKS_DIR, g->name);
            if (pn < 0 || (size_t)pn >= sizeof new_disk) base_copy_z(why, sizeof why, _("disk path is too long"));
            else if (stat(new_disk, &st) == 0) snprintf(why, sizeof why, _("disk already exists: %.100s"), new_disk);
            else {
                snprintf(sz, sizeof sz, "%dG", c->blank_gib);
                char *const argv[] = { "/usr/bin/qemu-img", "create", "-f", "qcow2", new_disk, sz, NULL };
                if (compute_exec(argv, run_out, sizeof run_out) != 0)
                    base_copy_z(why, sizeof why, run_out[0] ? run_out : _("qemu-img create failed"));
                else if (geteuid() == 0) { if (chown(new_disk, 1000, 1000) != 0) {} chmod(new_disk, 0644); }
            }
            if (why[0]) { noticef(_("Could not create disk: %.120s"), why); return 0; }
            base_copy_z(g->vm_disk, sizeof g->vm_disk, new_disk);
            g->vm_base[0] = '\0';
        } else if (stor_mode == 1) g->vm_disk[0] = '\0';
        else g->vm_base[0] = '\0';
    }
    if (!base_valid_app_name(g->name, 0)) base_copy_z(why, sizeof why, _("invalid VM name"));
    else {
        char path[512];
        snprintf(path, sizeof path, "%.320s/%.63s.conf", VM_CONF_DIR, g->name);
        if (mkdir(VM_CONF_DIR, 0755) != 0 && errno != EEXIST)
            snprintf(why, sizeof why, "%.60s: %.80s", VM_CONF_DIR, strerror(errno));
        else {
            const char *kind = g->vm_kind[0] ? g->vm_kind : "custom";
            unsigned kbit = !strcmp(kind, "compute") ? VK_COMPUTE : !strcmp(kind, "winmaint") ? VK_WINMAINT : VK_CUSTOM;
            struct conf_change changes[NVM_KEYS + 2];
            char now[NVM_KEYS][32], was[32];
            size_t n = 0;
            for (int k = 0; k < NVM_KEYS; k++) {
                if (!(vm_keys[k].kinds & kbit)) continue;
                const char *v = vm_key_value(g, &vm_keys[k], now[k], sizeof now[k]);
                const char *o = vm_key_value(&c->orig, &vm_keys[k], was, sizeof was);
                if ((v == NULL) == (o == NULL) && (!v || strcmp(v, o) == 0)) continue;
                changes[n++] = (struct conf_change){ vm_keys[k].name, v };
            }
            if (c->is_winmaint) {
                char attach[128] = "", detach[128] = "";
                struct conf_field hooks[] = {
                    { "vm_attach", attach, sizeof attach, 0 },
                    { "vm_detach", detach, sizeof detach, 0 },
                };
                conf_read_fields(path, hooks, 2);
                if (!hooks[0].found || !attach[0])
                    changes[n++] = (struct conf_change){ "vm_attach", "/usr/local/bin/locachy-winmaint vm-attach" };
                if (!hooks[1].found || !detach[0])
                    changes[n++] = (struct conf_change){ "vm_detach", "/usr/local/bin/locachy-winmaint vm-detach" };
            }
            if (n && conf_update(path, changes, n) != 0) snprintf(why, sizeof why, "%.80s: %.70s", path, strerror(errno));
        }
    }
    if (why[0]) {
        noticef(c->is_winmaint ? _("Save winmaint.conf failed: %.120s") :
                c->is_custom ? _("Save VM config failed: %.120s") : _("Save failed: %.120s"), why);
        return 0;
    }
    load_vm_apps();
    if (c->is_winmaint) set_notice(_("Saved Maintenance Windows VM settings."));
    else noticef(c->is_custom && !c->editing ? _("Created VM app '%.40s' (now visible in Home).") : _("Saved VM app '%.40s'."), g->name);
    return 1;
}

static int vm_path_accept(const struct ui_field *field, const char *value, void *arg)
{
    (void)field; (void)arg;
    if (!value[0] || vm_path_safe(value)) return 1;
    set_notice(_("Path must be absolute without '..' or quotes."));
    return 0;
}

static const struct ui_field_ops vm_path_ops = { .accept = vm_path_accept };

static int vm_app_form(const struct vm_app_cfg *existing)
{
    struct vm_form_ctx ctx = { .editing = existing != NULL, .blank_gib = 64 };
    if (ctx.editing) ctx.cfg = *existing;
    else { vm_cfg_init(&ctx.cfg, "custom", "windows"); vm_cfg_fill_shown(&ctx.cfg); base_copy_z(ctx.cfg.name, sizeof ctx.cfg.name, "win11"); }
    ctx.orig = ctx.cfg;
    if (!ctx.cfg.from_file) {
        ctx.orig.is_vm = 0; ctx.orig.network = -1;
        ctx.orig.vm_kind[0] = ctx.orig.vm_os[0] = ctx.orig.vm_display[0] = ctx.orig.vm_freeze[0] = '\0';
        ctx.orig.vm_name[0] = ctx.orig.vm_base[0] = ctx.orig.vm_disk[0] = '\0';
    }
    ctx.is_custom = strcmp(ctx.cfg.vm_kind, "custom") == 0;
    ctx.is_winmaint = strcmp(ctx.cfg.vm_kind, "winmaint") == 0;
    ctx.os_i = strcmp(ctx.cfg.vm_os, "windows") != 0;
    ctx.stor_i = (ctx.editing && ctx.is_custom) ? !ctx.cfg.vm_base[0] : 0;
    ctx.uefi_i = ctx.cfg.vm_uefi < 0 ? 0 : ctx.cfg.vm_uefi ? 1 : 2;
    ctx.tpm_i = ctx.cfg.vm_tpm < 0 ? 0 : ctx.cfg.vm_tpm ? 1 : 2;
    ctx.bus_i = cycle_step(ctx.cfg.vm_disk_bus, vm_bus_vals, 0, ctx.is_winmaint ? 3 : 4, 0);
    ctx.nic_i = cycle_step(ctx.cfg.vm_nic, vm_nic_vals, 0, 3, 0);
    ctx.gpu_i = cycle_step(ctx.cfg.vm_gpu, vm_gpu_vals, 0, 3, 0);
    ctx.disp_i = cycle_step(ctx.cfg.vm_display, vm_disp_vals, 0, 2, 0);
    ctx.freeze_i = cycle_step(ctx.cfg.vm_freeze, vm_freeze_vals, 0, 2, 0);
    ctx.net_on = ctx.net_init = ctx.cfg.network > 0;

    char bar[128], iso_note[256];
    if (ctx.is_winmaint) base_copy_z(bar, sizeof bar, _("Maintenance Windows VM Settings"));
    else if (ctx.editing) snprintf(bar, sizeof bar, _("VM App Settings: %.40s (%s)"), ctx.cfg.name, ctx.cfg.vm_kind);
    else base_copy_z(bar, sizeof bar, _("New Virtual Machine App"));

    const char *info0, *info1;
    if (ctx.is_winmaint || ctx.is_custom) {
        info0 = ctx.is_winmaint ? _("Configures /etc/locachy/containers/winmaint.conf for the in-OS Maintenance Windows VM.")
                                : _("Managed KVM virtual machine app registered in Home (runs as uid 1000 in its own cgroup).");
        if (ctx.is_custom && winiso_st.win_path[0] && winiso_st.virtio_path[0])
            snprintf(iso_note, sizeof iso_note, _("Windows ISOs ready (Win11 %s + virtio-win); blank ISO fields use them automatically."),
                     winiso_st.win_lang[0] ? winiso_st.win_lang : "default");
        else
            snprintf(iso_note, sizeof iso_note, ctx.is_winmaint
                     ? _("Auto ISOs: Windows 11 %s, virtio-win %s (leave ISO fields blank to use automatically).")
                     : _("Auto ISOs: Windows 11 %s, virtio-win %s (download under Windows Installation Media or set paths below)."),
                     winiso_st.win_path[0] ? _("installed") : _("missing"),
                     winiso_st.virtio_path[0] ? _("installed") : _("missing"));
        info1 = iso_note;
    } else {
        info0 = _("Desktop launcher settings for a compute micro-VM exported to Home.");
        info1 = _("Hardware limits (memory/vCPU/disk) belong to Compute Node Manager > Micro-VMs.");
    }

    static const struct ui_field_ops arrows = { .step = vm_choice_step };
    static const struct ui_field_ops combo = { .step = vm_choice_step, .format = vm_fmt_combo };
    const char *const os[] = { _("Windows (UEFI + TPM + Hyper-V)"), _("Linux (virtio)") };
    const char *const stor[] = { ctx.blank_mode_lbl, _("CoW overlay on read-only base (vm_base)"), _("Direct writable disk image (vm_disk)") };
    const char *const uefi[] = { _("auto"), _("ON (OVMF)"), _("OFF (SeaBIOS)") };
    const char *const tpm[] = { _("auto"), _("ON"), _("OFF") };
    const char *const bus[] = { _("auto"), vm_bus_vals[1], vm_bus_vals[2], vm_bus_vals[3] };
    const char *const nic[] = { _("auto"), vm_nic_vals[1], vm_nic_vals[2] };
    snprintf(ctx.compute_lbl, sizeof ctx.compute_lbl, "%.64s -> %.64s", ctx.cfg.name, ctx.cfg.vm_name[0] ? ctx.cfg.vm_name : ctx.cfg.name);
    const struct ui_field_spec fields[] = {
        [VF_NAME] = { .id = VF_NAME, .kind = UI_FIELD_TEXT, .label = _("VM app name:"), .flags = ctx.editing ? UI_FIELD_READONLY : 0, .ops = &compute_name_ops,
            .offset = offsetof(struct vm_form_ctx, cfg.name), .size = sizeof ctx.cfg.name },
        [VF_OS] = { .id = VF_OS, .kind = UI_FIELD_CHOICE, .label = _("Guest OS profile:"), .ops = &arrows,
            .offset = offsetof(struct vm_form_ctx, os_i), .size = sizeof ctx.os_i, .options = os, .noptions = 2 },
        [VF_STOR] = { .id = VF_STOR, .kind = UI_FIELD_CHOICE, .label = _("Disk mode:"), .ops = &arrows,
            .offset = offsetof(struct vm_form_ctx, stor_i), .size = sizeof ctx.stor_i, .options = stor + ctx.editing, .noptions = 3 - ctx.editing },
        [VF_BLANK] = { .id = VF_BLANK, .kind = UI_FIELD_INT, .label = _("New disk size:"), .ops = &arrows,
            .offset = offsetof(struct vm_form_ctx, blank_gib), .size = sizeof ctx.blank_gib },
        [VF_BASE] = { .id = VF_BASE, .kind = UI_FIELD_TEXT, .label = _("Base disk path:"), .ops = &vm_path_ops,
            .offset = offsetof(struct vm_form_ctx, cfg.vm_base), .size = sizeof ctx.cfg.vm_base, .hint = _("(Enter: path to read-only qcow2/raw)"),
            .prompt = _("Base disk path (read-only qcow2/raw): ") },
        [VF_DISK] = { .id = VF_DISK, .kind = UI_FIELD_TEXT, .label = _("Writable disk path:"), .ops = &vm_path_ops,
            .offset = offsetof(struct vm_form_ctx, cfg.vm_disk), .size = sizeof ctx.cfg.vm_disk, .hint = _("(Enter: path to qcow2/raw disk)"),
            .prompt = _("Writable disk path (qcow2/raw): ") },
        [VF_ISO] = { .id = VF_ISO, .kind = UI_FIELD_TEXT, .label = _("Install ISO:"),
            .offset = offsetof(struct vm_form_ctx, cfg.vm_iso), .size = sizeof ctx.cfg.vm_iso },
        [VF_VIRTIO] = { .id = VF_VIRTIO, .kind = UI_FIELD_TEXT, .label = _("virtio-win ISO:"),
            .offset = offsetof(struct vm_form_ctx, cfg.vm_virtio), .size = sizeof ctx.cfg.vm_virtio },
        [VMR_MEM] = { .id = VMR_MEM, .kind = UI_FIELD_INT, .label = _("Memory:"), .ops = &compute_resource_ops,
            .offset = offsetof(struct vm_form_ctx, cfg.vm_memory), .size = sizeof ctx.cfg.vm_memory, .min = ctx.is_winmaint ? 1024 : 512, .max = 262144,
            .prompt = ctx.is_winmaint ? _("Memory in MiB (1024..262144): ") : _("Memory in MiB (512..262144): "),
            .hint = ctx.is_winmaint ? NULL : _("Memory must be between 512 and 262144 MiB.") },
        [VMR_CPU] = { .id = VMR_CPU, .kind = UI_FIELD_INT, .label = _("vCPUs:"), .ops = &compute_resource_ops,
            .offset = offsetof(struct vm_form_ctx, cfg.vm_cpus), .size = sizeof ctx.cfg.vm_cpus, .min = 1, .max = 128,
            .prompt = _("vCPU count (1..128): "), .hint = ctx.is_winmaint ? NULL : _("vCPUs must be between 1 and 128.") },
        [VF_UEFI] = { .id = VF_UEFI, .kind = UI_FIELD_CHOICE, .label = _("UEFI firmware:"),
            .offset = offsetof(struct vm_form_ctx, uefi_i), .size = sizeof ctx.uefi_i, .options = uefi, .noptions = 3 },
        [VF_TPM] = { .id = VF_TPM, .kind = UI_FIELD_CHOICE, .label = _("TPM 2.0 (swtpm):"),
            .offset = offsetof(struct vm_form_ctx, tpm_i), .size = sizeof ctx.tpm_i, .options = tpm, .noptions = 3 },
        [VF_BUS] = { .id = VF_BUS, .kind = UI_FIELD_CHOICE, .label = _("Disk bus:"), .ops = &arrows,
            .offset = offsetof(struct vm_form_ctx, bus_i), .size = sizeof ctx.bus_i, .options = bus, .noptions = ctx.is_winmaint ? 3 : 4 },
        [VF_NET] = { .id = VF_NET, .kind = UI_FIELD_TOGGLE, .label = _("Network:"),
            .offset = offsetof(struct vm_form_ctx, net_on), .size = sizeof ctx.net_on },
        [VF_NIC] = { .id = VF_NIC, .kind = UI_FIELD_CHOICE, .label = _("NIC model:"), .ops = &arrows,
            .offset = offsetof(struct vm_form_ctx, nic_i), .size = sizeof ctx.nic_i, .options = nic, .noptions = 3 },
        [VF_HOME] = { .id = VF_HOME, .kind = UI_FIELD_TOGGLE, .label = _("Share Home (virtiofs):"),
            .offset = offsetof(struct vm_form_ctx, cfg.vm_share_home), .size = sizeof ctx.cfg.vm_share_home },
        [VF_GPU_AUDIO] = { .id = VF_GPU_AUDIO, .kind = UI_FIELD_CHOICE, .ops = &combo,
            .offset = offsetof(struct vm_form_ctx, gpu_i), .size = sizeof ctx.gpu_i, .options = vm_gpu_vals, .noptions = 3 },
        [VF_DISP_FREEZE] = { .id = VF_DISP_FREEZE, .kind = UI_FIELD_CHOICE, .ops = &combo,
            .offset = offsetof(struct vm_form_ctx, disp_i), .size = sizeof ctx.disp_i, .options = vm_disp_vals, .noptions = 2 },
        [VF_DISP] = { .id = VF_DISP, .kind = UI_FIELD_CHOICE, .label = _("Display backend:"), .ops = &arrows,
            .offset = offsetof(struct vm_form_ctx, disp_i), .size = sizeof ctx.disp_i, .options = vm_disp_vals, .noptions = 2 },
        [VF_FREEZE] = { .id = VF_FREEZE, .kind = UI_FIELD_CHOICE, .label = _("Freeze on switch:"), .ops = ctx.is_winmaint ? NULL : &arrows,
            .offset = offsetof(struct vm_form_ctx, freeze_i), .size = sizeof ctx.freeze_i, .options = vm_freeze_vals, .noptions = 2 },
        [VF_COMPUTE] = { .id = VF_COMPUTE, .kind = UI_FIELD_TEXT, .label = _("Compute VM app:"), .flags = UI_FIELD_READONLY,
            .offset = offsetof(struct vm_form_ctx, compute_lbl), .size = sizeof ctx.compute_lbl },
        [VF_SUBMIT] = { .id = VF_SUBMIT, .kind = UI_FIELD_SUBMIT, .label = ctx.is_custom ?
            (ctx.editing ? _("Save VM App Settings") : _("Save & Register VM App in Home")) :
            ctx.is_winmaint ? _("Save Maintenance Windows VM Settings") : _("Save Compute VM App Settings") },
    };
    ctx.fields = fields;
    notice[0] = '\0';
    struct ui_form f = {
        .bar_title = bar,
        .info = { info0, info1, _("Tip: Left/Right toggles options, Enter edits or saves, Esc cancels.") },
        .footer = _("Up/Down: move   Left/Right: change   Enter: edit/save   Esc: cancel"),
        .label_width = 23, .initial_sel = ctx.editing ? 1 : 0, .show_back = 1, .tab_nav = 1,
        .notice = notice, .notice_size = sizeof notice,
        .rebuild = vm_form_rebuild, .on_action = vm_iso_action,
        .on_submit = vm_form_submit,
        .on_help = pick_wrap_help, .arg = &ctx,
    };
    int result = ui_form_run(&f);
    if (result == UI_FORM_QUIT) closing = 1;
    return result == 1;
}

#ifndef LOCACHY_SEAT
#define LOCACHY_SEAT "/usr/local/bin/locachy-seat"
#endif

static int settings_app_action(const char *action, const char *name, char *why, size_t size)
{
    if (why && size > 0) why[0] = '\0';
    if (wl_backend_requested() > 0 && control_fd() < 0) {
        const char *flag = strcmp(action, "open") == 0 ? "--open" :
                           strcmp(action, "stop") == 0 ? "--stop" : NULL;
        if (!flag) {
            if (why && size > 0) snprintf(why, size, "unsupported app action: %.40s", action);
            return -1;
        }
        char out[256] = "";
        char *const argv[] = { LOCACHY_SEAT, (char *)flag, (char *)name, NULL };
        if (compute_exec(argv, out, sizeof out) == 0) return 0;
        if (why && size > 0) base_copy_z(why, size, out[0] ? out : "locachy-seat failed");
        return -1;
    }
    return base_app_action(action, name, why, size);
}

static void vm_app_action_row(int idx, const char *action, const char *ok_fmt, const char *err_fmt)
{
    if (idx < 0 || idx >= nvm_apps) return;
    char name[64], why[160] = "";
    base_copy_z(name, sizeof name, vm_apps[idx].name);
    repeat_reset();
    if (settings_app_action(action, name, why, sizeof why) == 0) noticef(ok_fmt, name);
    else noticef(err_fmt, name, why[0] ? why : _("desktop session unavailable"));
    load_vm_apps();
}

static void vm_app_start_row(int idx)
{
    vm_app_action_row(idx, "open", _("Opening VM app '%.40s' on desktop."), _("Cannot open VM app '%.40s': %.100s"));
}

static void vm_app_stop_row(int idx)
{
    vm_app_action_row(idx, "stop", _("Requested graceful shutdown for VM '%.40s'."), _("Cannot stop VM '%.40s': %.100s"));
}

static void vm_app_remove_row(int idx)
{
    if (idx < 0 || idx >= nvm_apps || job_waiting(&vm_remove_job)) return;
    if (vm_apps[idx].running) { noticef(_("Stop VM '%.40s' (press s) before removing it."), vm_apps[idx].name); return; }
    char ask[160], name[64];
    base_copy_z(name, sizeof name, vm_apps[idx].name);
    snprintf(ask, sizeof ask, _("Press Delete again to remove VM app '%.40s' (user base/disk files are kept)."), name);
    if (!repeat_confirm(REP_VM_REMOVE, name, NULL, ask)) return;
    const char *args[] = { name, NULL };
    if (submit_job("app-remove", args, &vm_remove_job, _("Could not remove VM app '%.40s': %.100s"), name) < 0) return;
    base_copy_z(vm_remove_name, sizeof vm_remove_name, name);
    noticef(_("Removing VM app '%.40s'..."), name);
}

static void vm_new_app_row(void) { repeat_reset(); vm_app_form(NULL); entries_dirty = full_redraw = 1; }

static void vm_load_winmaint_conf(struct vm_app_cfg *wcfg)
{
    char path[512];
    snprintf(path, sizeof path, "%.320s/%s.conf", VM_CONF_DIR, WINMAINT_APP);
    vm_cfg_init(wcfg, NULL, NULL);
    wcfg->from_file = conf_read(path, on_vm_conf_kv, wcfg) == 0;
    if (!wcfg->from_file) vm_cfg_init(wcfg, "winmaint", "windows");
    else base_copy_z(wcfg->vm_kind, sizeof wcfg->vm_kind, "winmaint");
    vm_cfg_fill_shown(wcfg);
    base_copy_z(wcfg->name, sizeof wcfg->name, WINMAINT_APP);
}

static int winmaint_has_iso(void)
{
    if (winiso_st.win_path[0]) return 1;
    struct vm_app_cfg wcfg;
    vm_load_winmaint_conf(&wcfg);
    return wcfg.from_file && wcfg.vm_iso[0] != '\0';
}

static void winmaint_vm_row(void)
{
    char why[160] = "";
    repeat_reset();
    if (job_waiting(&winmaint_job)) return;
    if (access(LOCACHY_WINMAINT, X_OK) != 0) { noticef(_("%s is not installed."), "locachy-winmaint"); return; }
    winmaint_load_targets();
    load_winiso_status();
    if (!winmaint_created) { set_notice(_("Maintenance Windows is not created yet.")); return; }
    if (!winmaint_tools_ready) { set_notice(_("Install Maintenance Windows packages above first.")); return; }
    if (winmaint_win_installed == 0 && !winmaint_has_iso()) {
        set_notice(_("Download the Windows 11 ISO below or choose an ISO in Maintenance VM settings first."));
        return;
    }
    if (settings_app_action("open", WINMAINT_APP, why, sizeof why) == 0)
        set_notice(_("Opening Maintenance Windows on the desktop (also available from Home)."));
    else noticef(_("Cannot open Maintenance Windows on the desktop: %.100s"), why[0] ? why : _("desktop session unavailable"));
}

static void winmaint_conf_row(void)
{
    winmaint_load_targets();
    if (!winmaint_created) { set_notice(_("Create the Maintenance Windows partition first.")); return; }
    struct vm_app_cfg wcfg;
    vm_load_winmaint_conf(&wcfg);
    vm_app_form(&wcfg);
    entries_dirty = full_redraw = 1;
}

static void winmaint_stop_vm_row(void)
{
    char why[160] = "";
    if (settings_app_action("stop", WINMAINT_APP, why, sizeof why) == 0)
        set_notice(_("Requested graceful QMP shutdown for Maintenance Windows VM."));
    else noticef(_("Cannot stop Maintenance Windows VM: %.100s"), why[0] ? why : _("desktop session unavailable"));
    winmaint_load_targets();
    load_vm_apps();
}

static void winiso_cycle_lang(int dir)
{
    load_winiso_langs();
    if (nwiniso_langs <= 0) {
        set_notice(access(LOCACHY_WINISO, X_OK) != 0 ?
                   _("locachy-winiso is not installed: it lists the languages Microsoft offers.") :
                   _("locachy-winiso listed no languages."));
        return;
    }
    int li = cycle_step(winiso_lang_sel, winiso_langs, sizeof winiso_langs[0], nwiniso_langs, dir);
    base_copy_z(winiso_lang_sel, sizeof winiso_lang_sel, winiso_langs[li]);
    noticef(_("Windows 11 ISO download language set to %s."), winiso_lang_sel);
}

static void winiso_prompt_lang(void)
{
    char buf[24];
    base_copy_z(buf, sizeof buf, winiso_lang_sel);
    if (!prompt_validated(_("Language tag (e.g. en-US, zh-CN): "), buf, sizeof buf, 0, NULL, NULL,
                          vm_valid_tag, _("Invalid tag: expected e.g. en-US or zh-CN."))) return;
    base_copy_z(winiso_lang_sel, sizeof winiso_lang_sel, buf);
    noticef(_("Windows 11 ISO download language set to %s."), winiso_lang_sel);
}

static void winiso_fetch_row(void)
{
    if (access(LOCACHY_WINISO, X_OK) != 0) { noticef(_("%s is not installed."), "locachy-winiso"); return; }
    if (winiso_job) { noticef(_("Windows 11 ISO download is already running (job #%d)."), winiso_job); return; }
    const char *args[] = { "--lang", winiso_lang_sel, NULL };
    if (submit_job("winiso-fetch", args, &winiso_job, _("Could not start Windows ISO download: %.120s"), NULL) < 0) return;
    base_copy_z(winiso_job_lang, sizeof winiso_job_lang, winiso_lang_sel);
    noticef(_("Started Windows 11 ISO download (%s, job #%d). Closing Settings keeps it running."), winiso_lang_sel, winiso_job);
}

static void winiso_check_service_row(void)
{
    if (access(LOCACHY_WINISO, X_OK) != 0) { noticef(_("%s is not installed."), "locachy-winiso"); return; }
    int st = run_in_term_tool((char *const[]){ winiso_lang_sel, NULL },
                             LOCACHY_WINISO " check --lang \"$1\"", NULL, "Enter: back. ", "Exit %d. ");
    load_winiso_status();
    noticef(st == 0 ? _("Microsoft download check succeeded for %s.") : _("Microsoft download check failed for %s (exit %d)."),
            winiso_lang_sel, st);
}
