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
    settings_capture(out, sizeof out, (char *const[]){ LOCACHY_WINISO, "languages", "--tsv", NULL });
    while (nwiniso_langs < MAX_WINISO_LANGS && base_tsv_next(&cur, f, 2) > 0)
        if (vm_valid_tag(f[0])) base_copy_z(winiso_langs[nwiniso_langs++], sizeof winiso_langs[0], f[0]);
}

static void on_vm_conf_kv(const char *k, const char *v, void *arg)
{
    char *base = arg;
    for (int i = 0; i < NVM_KEYS; i++) if (!strcmp(k, vm_keys[i].name)) {
        const struct vm_key_spec *s = &vm_keys[i];
        if (s->type == VT_STR) base_copy_z(base + s->off, s->size, v);
        else *(int *)(base + s->off) = s->type == VT_POSINT ? atoi(v) : s->type == VT_TRI && !*v ? -1 : !strcmp(v, "1");
        break;
    }
}

/* NULL loads the maintenance preset; an empty path initializes a new draft. */
static void vm_load_conf(struct vm_app_cfg *c, const char *name, const char *path)
{
    char conf_path[600];
    int maintenance = !path;
    *c = (struct vm_app_cfg){ .vm_uefi = -1, .vm_tpm = -1, .network = -1 };
    if (maintenance) { snprintf(conf_path, sizeof conf_path, "%.320s/%s.conf", VM_CONF_DIR, name); path = conf_path; }
    c->from_file = path[0] && conf_read(path, on_vm_conf_kv, c) == 0;
    if (!c->from_file && (maintenance || !*path)) c->is_vm = c->network = 1;
    /* Fill display defaults only; the form tracks which fields changed. */
    if (maintenance || !c->vm_kind[0]) base_copy_z(c->vm_kind, sizeof c->vm_kind, maintenance ? "winmaint" : "custom");
    if (!c->vm_os[0]) base_copy_z(c->vm_os, sizeof c->vm_os, !*path || !strcmp(c->vm_kind, "winmaint") ? "windows" : "linux");
    if (!c->vm_display[0]) base_copy_z(c->vm_display, sizeof c->vm_display, "gtk");
    if (!c->vm_freeze[0]) base_copy_z(c->vm_freeze, sizeof c->vm_freeze, "qmp");
    if (c->vm_memory <= 0) c->vm_memory = 4096;
    if (c->vm_cpus <= 0) c->vm_cpus = 4;
    base_copy_z(c->name, sizeof c->name, name);
}

static int load_vm_preset(const char *name, const char *path, void *arg)
{
    (void)arg;
    struct vm_app_cfg c;
    if (strlen(name) >= sizeof c.name) return 0;
    vm_load_conf(&c, name, path);
    if (!c.from_file || !c.is_vm || !strcmp(c.vm_kind, "winmaint")) return 0;
    char ready[512];
    snprintf(ready, sizeof ready, "%.320s/%.63s.ready", VM_APPS_RUN_DIR, c.name);
    c.running = access(ready, F_OK) == 0;
    vm_apps[nvm_apps++] = c;
    return nvm_apps == MAX_VM_APPS;
}

static void load_vm_apps(void)
{
    int prev = nvm_apps;
    nvm_apps = 0;
    if (base_presets_each(VM_CONF_DIR, load_vm_preset, NULL) < 0)
        noticef(_("Could not list VM configurations: %.100s"), strerror(errno));
    if (prev != nvm_apps) entries_dirty = 1;
}

static void load_winiso_status(void)
{
    memset(&winiso_st, 0, sizeof winiso_st);
    load_winiso_langs();
    if (access(LOCACHY_WINISO, X_OK) != 0) return;
    const struct { const char *kind; char (*path)[sizeof winiso_st.win_path]; unsigned long long *size; } probes[] = {
        { "windows", &winiso_st.win_path, &winiso_st.win_size }, { "virtio-win", &winiso_st.virtio_path, &winiso_st.virtio_size },
    };
    for (size_t i = 0; i < sizeof probes / sizeof *probes; i++) {
        char out[512] = "";
        settings_capture(out, sizeof out, (char *const[]){ LOCACHY_WINISO, "path", (char *)probes[i].kind, NULL });
        out[strcspn(out, "\r\n")] = '\0';
        if (out[0] != '/') continue;
        base_copy_z(*probes[i].path, sizeof *probes[i].path, out);
        struct stat st;
        if (stat(out, &st) == 0) *probes[i].size = (unsigned long long)st.st_size;
    }
    if (winiso_st.win_path[0]) {
        const char *base = base_path_name(winiso_st.win_path);
        if (strncmp(base, "windows-11-", 11) == 0) {
            const char *dot = strstr(base + 11, ".iso");
            if (dot && dot > base + 11 && (size_t)(dot - (base + 11)) < sizeof winiso_st.win_lang)
                snprintf(winiso_st.win_lang, sizeof winiso_st.win_lang, "%.*s", (int)(dot - (base + 11)), base + 11);
        }
    }
}

/* Single interactive form for custom, winmaint, and compute VM apps on ui_form_run. */
static const char *const vm_bus_vals[]    = { "", "virtio", "nvme", "sata" };
static const char *const vm_nic_vals[]    = { "", "virtio", "e1000e" };
static const char *const vm_gpu_vals[]    = { "", "2d", "gl" };
static const char *const vm_disp_vals[]   = { "gtk", "sdl" };
static const char *const vm_freeze_vals[] = { "qmp", "none" };
static const char *const vm_os_vals[]     = { "windows", "linux" };
static const int vm_tri_vals[]            = { -1, 1, 0 };

enum {
    VF_NAME = VMR_MICRO_CPU + 1, VF_OS, VF_STOR, VF_BLANK, VF_BASE, VF_DISK, VF_ISO, VF_VIRTIO,
    VF_UEFI, VF_TPM, VF_BUS, VF_NET, VF_NIC, VF_HOME,
    VF_GPU_AUDIO, VF_DISP_FREEZE, VF_DISP, VF_FREEZE, VF_COMPUTE, VF_SUBMIT,
};

enum vm_choice { VC_OS, VC_BUS, VC_NIC, VC_GPU, VC_DISPLAY, VC_FREEZE, VC_COUNT };
struct vm_form_ctx {
    struct vm_app_cfg cfg, orig;
    int editing;
    unsigned mode;
    int choice[VC_COUNT], stor_i, blank_gib, uefi_i, tpm_i, net_on;
    char blank_mode_lbl[64], disk_unit[128], compute_lbl[144];
    const struct ui_field_spec *fields;
};

/* A choice binding owns both the config wire format and the form fields. */
static const struct {
    size_t wire, capacity;
    const char *const *values;
    int count, ids[2];
} vm_choices[VC_COUNT] = {
    [VC_OS] = { offsetof(struct vm_app_cfg, vm_os), sizeof vm_apps[0].vm_os, vm_os_vals, 2, { VF_OS } },
    [VC_BUS] = { offsetof(struct vm_app_cfg, vm_disk_bus), sizeof vm_apps[0].vm_disk_bus, vm_bus_vals, 4, { VF_BUS } },
    [VC_NIC] = { offsetof(struct vm_app_cfg, vm_nic), sizeof vm_apps[0].vm_nic, vm_nic_vals, 3, { VF_NIC } },
    [VC_GPU] = { offsetof(struct vm_app_cfg, vm_gpu), sizeof vm_apps[0].vm_gpu, vm_gpu_vals, 3, { VF_GPU_AUDIO } },
    [VC_DISPLAY] = { offsetof(struct vm_app_cfg, vm_display), sizeof vm_apps[0].vm_display, vm_disp_vals, 2, { VF_DISP, VF_DISP_FREEZE } },
    [VC_FREEZE] = { offsetof(struct vm_app_cfg, vm_freeze), sizeof vm_apps[0].vm_freeze, vm_freeze_vals, 2, { VF_FREEZE } },
};

static int vm_fmt_combo(const struct ui_field *field, char *buf, size_t size, void *arg)
{
    const struct vm_form_ctx *c = arg;
    if (field->id == VF_GPU_AUDIO) {
        snprintf(buf, size, _("Graphics / Audio:   < %s > / audio %s  (Enter: toggle audio)"),
                 c->choice[VC_GPU] == 0 ? _("auto") : c->choice[VC_GPU] == 2 ? _("OpenGL (virgl)") : _("2D (virtio-vga)"),
                 c->cfg.vm_audio ? _("ON") : _("OFF"));
    } else {
        snprintf(buf, size, _("Display / Freeze:   < %s > / freeze %s  (Enter: toggle freeze)"),
                 vm_disp_vals[c->choice[VC_DISPLAY]], vm_freeze_vals[c->choice[VC_FREEZE]]);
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
        else if (field->id == VF_DISP_FREEZE) c->choice[VC_FREEZE] = !c->choice[VC_FREEZE];
        return 1;
    }
    int dir = (event == UI_FIELD_ADJUST_RIGHT) - (event == UI_FIELD_ADJUST_LEFT);
    if (!dir) return 0;
    if (field->id == VF_BLANK) c->blank_gib = cycle_numeric_choice(c->blank_gib, vm_disk_sizes_gib, NVM_DISK_SIZES, dir, 1);
    else if (field->id == VF_GPU_AUDIO && c->choice[VC_OS] == 0)
        set_notice(_("OpenGL (virgl) is Linux guests only; press Enter to toggle audio."));
    else return 0;
    return 1;
}

static int vm_iso_action(int id, int key, int mods, int dir, void *arg)
{
    (void)mods; (void)dir;
    static const struct { const char *clear, *custom, *regular, *picker; } media[] = {
        { N_("Install ISO cleared (auto/none)."),
          N_("Custom Windows ISO path (empty = auto): "), N_("Install ISO path (empty = auto/none): "), N_("Install ISO: Enter on an .iso file.") },
        { N_("virtio-win ISO cleared (auto/none)."),
          N_("Custom virtio-win ISO path (empty = auto): "), N_("virtio-win ISO path (empty = auto/none): "), N_("virtio-win ISO: Enter on an .iso file.") },
    };
    if (id != VF_ISO && id != VF_VIRTIO) return 0;
    struct vm_form_ctx *c = arg;
    const typeof(*media) *m = &media[id == VF_VIRTIO];
    const struct ui_field_spec *field = &c->fields[id];
    char *dst = (char *)c + field->offset;
    if (key == K_DEL || key == '\b' || key == 127) { dst[0] = '\0'; set_notice(_(m->clear)); return 1; }
    char path[512];
    int chosen;
    if (key == 'e' || key == 'E') {
        base_copy_z(path, sizeof path, dst);
        chosen = ui_prompt_ask(&settings_prompt, _(c->mode == VK_WINMAINT ? m->custom : m->regular), path, field->size, 0) == 1;
    } else if (key == '\n' || key == ' ' || key == K_POINTER)
        chosen = pick_user_file(dst, "Downloads", "/var/lib/locachy/isos", "", _(m->picker), path, sizeof path);
    else return 0;
    if (chosen) {
        if (!path[0] || vm_path_safe(path)) base_copy_z(dst, field->size, path);
        else set_notice(_("Path must be absolute without '..' or quotes."));
    }
    return closing ? UI_FORM_QUIT : 1;
}

static int vm_form_rebuild(struct ui_field *out, int max, void *arg)
{
    struct vm_form_ctx *c = arg;
    struct vm_app_cfg *g = &c->cfg;
    if (c->choice[VC_OS] == 0 && c->choice[VC_GPU] == 2) c->choice[VC_GPU] = 0;
    static const int custom[] = { VF_NAME, VF_OS, VF_STOR, 0, VF_ISO, VF_VIRTIO, VMR_MEM, VMR_CPU,
        VF_UEFI, VF_TPM, VF_BUS, VF_NET, VF_NIC, VF_HOME, VF_GPU_AUDIO, VF_DISP_FREEZE, VF_SUBMIT };
    static const int winmaint[] = { VMR_MEM, VMR_CPU, VF_BUS, VF_NIC, VF_NET, VF_FREEZE, VF_DISP, VF_ISO, VF_VIRTIO, VF_SUBMIT };
    static const int compute[] = { VF_COMPUTE, VF_DISP, VF_FREEZE, VF_NET, VF_SUBMIT };
    int stor_mode = c->stor_i + c->editing;
    const int *order = c->mode == VK_CUSTOM ? custom : c->mode == VK_WINMAINT ? winmaint : compute;
    const char *iso_hint = (c->mode == VK_WINMAINT) || c->choice[VC_OS] == 0 ? _("(auto from locachy-winiso / Enter: pick, e: type, Del: clear)") :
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
    if (c->mode == VK_CUSTOM) {
        if (!base_valid_app_name(g->name, 0)) { set_notice(_("Invalid VM name.")); return 0; }
        if (stor_mode == 1 && !vm_path_safe(g->vm_base)) { set_notice(_("Set a valid absolute base disk path first.")); return 0; }
        if (stor_mode == 2 && !vm_path_safe(g->vm_disk)) { set_notice(_("Set a valid absolute writable disk path first.")); return 0; }
    }
    char why[160] = "";
    for (size_t i = 0; i < sizeof vm_choices / sizeof *vm_choices; i++) {
        const typeof(*vm_choices) *b = &vm_choices[i];
        base_copy_z((char *)g + b->wire, b->capacity, b->values[c->choice[i]]);
    }
    g->vm_uefi = vm_tri_vals[c->uefi_i];
    g->vm_tpm = vm_tri_vals[c->tpm_i];
    if (!c->editing || c->net_on != (g->network > 0)) g->network = c->net_on; /* not in the file stays so */
    if (c->mode == VK_CUSTOM) {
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
                if (settings_run(argv, NULL, run_out, sizeof run_out, NULL, 0, 30000, RUN_ERROR_FALLBACK) != 0)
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
            unsigned kbit = c->mode ? c->mode : VK_CUSTOM;
            struct conf_change changes[NVM_KEYS + 2];
            char now[NVM_KEYS][32];
            size_t n = 0;
            for (int k = 0; k < NVM_KEYS; k++) {
                const struct vm_key_spec *s = &vm_keys[k];
                if (!(s->kinds & kbit)) continue;
                const char *v = (char *)g + s->off, *o = (char *)&c->orig + s->off;
                const char *wire = NULL;
                if (s->type == VT_STR) {
                    if (!strcmp(v, o)) continue;
                    if (*v) wire = v;
                } else {
                    int val = *(const int *)v, old = *(const int *)o;
                    if (s->type == VT_POSINT) {
                        if (val == old || (val <= 0 && old <= 0)) continue;
                        if (val > 0) { snprintf(now[k], sizeof now[k], "%d", val); wire = now[k]; }
                    } else {
                        if (s->type == VT_TRI) {
                            val = val < 0 ? -1 : !!val; old = old < 0 ? -1 : !!old;
                        } else { val = !!val; old = !!old; }
                        if (val == old) continue;
                        if (val >= 0 && (val || s->type != VT_BOOL_1)) wire = val ? "1" : "0";
                    }
                }
                changes[n++] = (struct conf_change){ s->name, wire };
            }
            if (c->mode == VK_WINMAINT) {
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
        noticef(c->mode == VK_WINMAINT ? _("Save winmaint.conf failed: %.120s") :
                c->mode == VK_CUSTOM ? _("Save VM config failed: %.120s") : _("Save failed: %.120s"), why);
        return 0;
    }
    load_vm_apps();
    if (c->mode == VK_WINMAINT) set_notice(_("Saved Maintenance Windows VM settings."));
    else noticef((c->mode == VK_CUSTOM) && !c->editing ? _("Created VM app '%.40s' (now visible in Home).") : _("Saved VM app '%.40s'."), g->name);
    return 1;
}

#ifndef LOCACHY_SEAT
#define LOCACHY_SEAT "/usr/local/bin/locachy-seat"
#endif

/* Open or stop an app, through the seat from a window that process 1 did not start. */
enum { VM_APP_NEW = -2, VM_APP_MAINTENANCE = -1 };

/* -1 names the Maintenance Windows VM, not a catalog slot. */
static void vm_app_action_row(int idx, int key)
{
    if (idx < VM_APP_NEW || idx >= nvm_apps) return;
    int maintenance = idx == VM_APP_MAINTENANCE, stop = key == 's';
    if (key == 'e' || idx == VM_APP_NEW) {
        struct vm_app_cfg config, *draft = idx >= 0 ? &vm_apps[idx] : NULL;
        if (maintenance) {
            winmaint_load_targets();
            if (!winmaint_created) { set_notice(_("Create the Maintenance Windows partition first.")); return; }
            vm_load_conf(&config, WINMAINT_APP, NULL);
            draft = &config;
        } else ui_repeat_clear(&settings_repeat);
        const struct vm_app_cfg *existing = draft;
            struct vm_form_ctx ctx = { .editing = existing != NULL, .blank_gib = 64 };
            if (existing) ctx.cfg = *existing;
            else vm_load_conf(&ctx.cfg, "win11", "");
            ctx.orig = ctx.cfg;
            if (!ctx.cfg.from_file) {
                ctx.orig.is_vm = 0; ctx.orig.network = -1;
                ctx.orig.vm_kind[0] = ctx.orig.vm_os[0] = ctx.orig.vm_display[0] = ctx.orig.vm_freeze[0] = '\0';
                ctx.orig.vm_name[0] = ctx.orig.vm_base[0] = ctx.orig.vm_disk[0] = '\0';
            }
            ctx.mode = !strcmp(ctx.cfg.vm_kind, "custom") ? VK_CUSTOM : !strcmp(ctx.cfg.vm_kind, "winmaint") ? VK_WINMAINT :
                       !strcmp(ctx.cfg.vm_kind, "compute") ? VK_COMPUTE : 0;
            ctx.stor_i = (ctx.editing && (ctx.mode == VK_CUSTOM)) ? !ctx.cfg.vm_base[0] : 0;
            ctx.uefi_i = ctx.cfg.vm_uefi < 0 ? 0 : ctx.cfg.vm_uefi ? 1 : 2;
            ctx.tpm_i = ctx.cfg.vm_tpm < 0 ? 0 : ctx.cfg.vm_tpm ? 1 : 2;
            ctx.net_on = ctx.cfg.network > 0;

            char bar[128], iso_note[256];
            if (ctx.mode == VK_WINMAINT) base_copy_z(bar, sizeof bar, _("Maintenance Windows VM Settings"));
            else if (ctx.editing) snprintf(bar, sizeof bar, _("VM App Settings: %.40s (%s)"), ctx.cfg.name, ctx.cfg.vm_kind);
            else base_copy_z(bar, sizeof bar, _("New Virtual Machine App"));

            const char *info0, *info1;
            if ((ctx.mode == VK_WINMAINT) || (ctx.mode == VK_CUSTOM)) {
                info0 = ctx.mode == VK_WINMAINT ? _("Configures /etc/locachy/containers/winmaint.conf for the in-OS Maintenance Windows VM.")
                                        : _("Managed KVM virtual machine app registered in Home (runs as uid 1000 in its own cgroup).");
                if ((ctx.mode == VK_CUSTOM) && winiso_st.win_path[0] && winiso_st.virtio_path[0])
                    snprintf(iso_note, sizeof iso_note, _("Windows ISOs ready (Win11 %s + virtio-win); blank ISO fields use them automatically."),
                             winiso_st.win_lang[0] ? winiso_st.win_lang : "default");
                else
                    snprintf(iso_note, sizeof iso_note, (ctx.mode == VK_WINMAINT)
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
        #if defined(__aarch64__)
            const char *const uefi[] = { _("auto"), _("ON (UEFI)"), _("OFF") };
        #else
            const char *const uefi[] = { _("auto"), _("ON (OVMF)"), _("OFF (SeaBIOS)") };
        #endif
            const char *const tpm[] = { _("auto"), _("ON"), _("OFF") };
            const char *const bus[] = { _("auto"), vm_bus_vals[1], vm_bus_vals[2], vm_bus_vals[3] };
            const char *const nic[] = { _("auto"), vm_nic_vals[1], vm_nic_vals[2] };
            snprintf(ctx.compute_lbl, sizeof ctx.compute_lbl, "%.64s -> %.64s", ctx.cfg.name, ctx.cfg.vm_name[0] ? ctx.cfg.vm_name : ctx.cfg.name);
            struct ui_field_spec fields[] = {
                [VF_NAME] = { .id = VF_NAME, .kind = UI_FIELD_TEXT, .label = _("VM app name:"), .flags = ctx.editing ? UI_FIELD_READONLY : 0, .ops = &compute_text_ops,
                    .offset = offsetof(struct vm_form_ctx, cfg.name), .size = sizeof ctx.cfg.name },
                [VF_OS] = { .id = VF_OS, .kind = UI_FIELD_CHOICE, .label = _("Guest OS profile:"), .ops = &arrows },
                [VF_STOR] = { .id = VF_STOR, .kind = UI_FIELD_CHOICE, .label = _("Disk mode:"), .ops = &arrows,
                    .offset = offsetof(struct vm_form_ctx, stor_i), .size = sizeof ctx.stor_i, .options = stor + ctx.editing, .noptions = 3 - ctx.editing },
                [VF_BLANK] = { .id = VF_BLANK, .kind = UI_FIELD_INT, .label = _("New disk size:"), .ops = &arrows,
                    .offset = offsetof(struct vm_form_ctx, blank_gib), .size = sizeof ctx.blank_gib },
                [VF_BASE] = { .id = VF_BASE, .group = 3, .kind = UI_FIELD_TEXT, .label = _("Base disk path:"), .ops = &compute_text_ops,
                    .offset = offsetof(struct vm_form_ctx, cfg.vm_base), .size = sizeof ctx.cfg.vm_base, .hint = _("(Enter: path to read-only qcow2/raw)"),
                    .prompt = _("Base disk path (read-only qcow2/raw): ") },
                [VF_DISK] = { .id = VF_DISK, .group = 3, .kind = UI_FIELD_TEXT, .label = _("Writable disk path:"), .ops = &compute_text_ops,
                    .offset = offsetof(struct vm_form_ctx, cfg.vm_disk), .size = sizeof ctx.cfg.vm_disk, .hint = _("(Enter: path to qcow2/raw disk)"),
                    .prompt = _("Writable disk path (qcow2/raw): ") },
                [VF_ISO] = { .id = VF_ISO, .kind = UI_FIELD_TEXT, .label = _("Install ISO:"),
                    .offset = offsetof(struct vm_form_ctx, cfg.vm_iso), .size = sizeof ctx.cfg.vm_iso },
                [VF_VIRTIO] = { .id = VF_VIRTIO, .kind = UI_FIELD_TEXT, .label = _("virtio-win ISO:"),
                    .offset = offsetof(struct vm_form_ctx, cfg.vm_virtio), .size = sizeof ctx.cfg.vm_virtio },
                [VMR_MEM] = { .id = VMR_MEM, .kind = UI_FIELD_INT, .label = _("Memory:"), .ops = &compute_resource_ops,
                    .offset = offsetof(struct vm_form_ctx, cfg.vm_memory), .size = sizeof ctx.cfg.vm_memory, .min = ctx.mode == VK_WINMAINT ? 1024 : 512, .max = 262144,
                    .prompt = ctx.mode == VK_WINMAINT ? _("Memory in MiB (1024..262144): ") : _("Memory in MiB (512..262144): "),
                    .hint = ctx.mode == VK_WINMAINT ? NULL : _("Memory must be between 512 and 262144 MiB.") },
                [VMR_CPU] = { .id = VMR_CPU, .kind = UI_FIELD_INT, .label = _("vCPUs:"), .ops = &compute_resource_ops,
                    .offset = offsetof(struct vm_form_ctx, cfg.vm_cpus), .size = sizeof ctx.cfg.vm_cpus, .min = 1, .max = 128,
                    .prompt = _("vCPU count (1..128): "), .hint = ctx.mode == VK_WINMAINT ? NULL : _("vCPUs must be between 1 and 128.") },
                [VF_UEFI] = { .id = VF_UEFI, .kind = UI_FIELD_CHOICE, .label = _("UEFI firmware:"),
                    .offset = offsetof(struct vm_form_ctx, uefi_i), .size = sizeof ctx.uefi_i, .options = uefi, .noptions = 3 },
                [VF_TPM] = { .id = VF_TPM, .kind = UI_FIELD_CHOICE, .label = _("TPM 2.0 (swtpm):"),
                    .offset = offsetof(struct vm_form_ctx, tpm_i), .size = sizeof ctx.tpm_i, .options = tpm, .noptions = 3 },
                [VF_BUS] = { .id = VF_BUS, .kind = UI_FIELD_CHOICE, .label = _("Disk bus:"), .ops = &arrows },
                [VF_NET] = { .id = VF_NET, .kind = UI_FIELD_TOGGLE, .label = _("Network:"),
                    .offset = offsetof(struct vm_form_ctx, net_on), .size = sizeof ctx.net_on },
                [VF_NIC] = { .id = VF_NIC, .kind = UI_FIELD_CHOICE, .label = _("NIC model:"), .ops = &arrows },
                [VF_HOME] = { .id = VF_HOME, .kind = UI_FIELD_TOGGLE, .label = _("Share Home (virtiofs):"),
                    .offset = offsetof(struct vm_form_ctx, cfg.vm_share_home), .size = sizeof ctx.cfg.vm_share_home },
                [VF_GPU_AUDIO] = { .id = VF_GPU_AUDIO, .kind = UI_FIELD_CHOICE, .ops = &combo },
                [VF_DISP_FREEZE] = { .id = VF_DISP_FREEZE, .kind = UI_FIELD_CHOICE, .ops = &combo },
                [VF_DISP] = { .id = VF_DISP, .kind = UI_FIELD_CHOICE, .label = _("Display backend:"), .ops = &arrows },
                [VF_FREEZE] = { .id = VF_FREEZE, .kind = UI_FIELD_CHOICE, .label = _("Freeze on switch:"), .ops = ctx.mode == VK_WINMAINT ? NULL : &arrows },
                [VF_COMPUTE] = { .id = VF_COMPUTE, .kind = UI_FIELD_TEXT, .label = _("Compute VM app:"), .flags = UI_FIELD_READONLY,
                    .offset = offsetof(struct vm_form_ctx, compute_lbl), .size = sizeof ctx.compute_lbl },
                [VF_SUBMIT] = { .id = VF_SUBMIT, .kind = UI_FIELD_SUBMIT, .label = ctx.mode == VK_CUSTOM ?
                    (ctx.editing ? _("Save VM App Settings") : _("Save & Register VM App in Home")) :
                    ctx.mode == VK_WINMAINT ? _("Save Maintenance Windows VM Settings") : _("Save Compute VM App Settings") },
            };
            const char *const *const labels[VF_SUBMIT + 1] = { [VF_OS] = os, [VF_BUS] = bus, [VF_NIC] = nic };
            for (size_t i = 0; i < sizeof vm_choices / sizeof *vm_choices; i++) {
                const typeof(*vm_choices) *b = &vm_choices[i];
                int count = b->count - ((ctx.mode == VK_WINMAINT) && i == VC_BUS);
                int choice = base_text_index(b->values, 0, count, (const char *)&ctx.cfg + b->wire);
                ctx.choice[i] = choice >= 0 ? choice : i == VC_OS;
                for (size_t j = 0; j < sizeof b->ids / sizeof *b->ids && b->ids[j]; j++) {
                    int id = b->ids[j];
                    struct ui_field_spec *f = &fields[id];
                    f->offset = offsetof(struct vm_form_ctx, choice) + i * sizeof ctx.choice[0];
                    f->size = sizeof ctx.choice[0]; f->noptions = count;
                    f->options = labels[id] ? labels[id] : b->values;
                }
            }
            ctx.fields = fields;
            notice[0] = '\0';
            settings_form_run((struct ui_form){
                .bar_title = bar,
                .info = { info0, info1, _("Tip: Left/Right toggles options, Enter edits or saves, Esc cancels.") },
                .footer = _("Up/Down: move   Left/Right: change   Enter: edit/save   Esc: cancel"),
                .label_width = 23, .initial_sel = ctx.editing ? 1 : 0, .tab_nav = 1,
                .rebuild = vm_form_rebuild, .on_action = vm_iso_action,
                .on_submit = vm_form_submit,
                .arg = &ctx,
            });
        entries_dirty = full_redraw = 1;
        return;
    }
    if (key == K_DEL) {
        if (maintenance || job_waiting(&vm_remove_job)) return;
        if (vm_apps[idx].running) { noticef(_("Stop VM '%.40s' (press s) before removing it."), vm_apps[idx].name); return; }
        char ask[160], name[64];
        base_copy_z(name, sizeof name, vm_apps[idx].name);
        snprintf(ask, sizeof ask, _("Press Delete again to remove VM app '%.40s' (user base/disk files are kept)."), name);
        if (!repeat_confirm(REP_VM_REMOVE, name, NULL, ask)) return;
        const char *args[] = { name, NULL };
        if (submit_job("app-remove", args, &vm_remove_job, _("Could not remove VM app '%.40s': %.100s"), name, NULL) < 0) return;
        base_copy_z(vm_remove_name, sizeof vm_remove_name, name);
        noticef(_("Removing VM app '%.40s'..."), name);
        return;
    }
    if (!stop && key != '\n') return;
    if (!maintenance || !stop) ui_repeat_clear(&settings_repeat);
    if (maintenance && !stop) {
        if (job_waiting(&winmaint_job)) return;
        if (access(LOCACHY_WINMAINT, X_OK) != 0) { noticef(_("%s is not installed."), "locachy-winmaint"); return; }
        winmaint_load_targets();
        load_winiso_status();
        if (!winmaint_created) { set_notice(_("Maintenance Windows is not created yet.")); return; }
        if (!winmaint_tools_ready) { set_notice(_("Install Maintenance Windows packages above first.")); return; }
        if (winmaint_win_installed == 0 && !winiso_st.win_path[0]) {
            struct vm_app_cfg cfg;
            vm_load_conf(&cfg, WINMAINT_APP, NULL);
            if (!cfg.from_file || !cfg.vm_iso[0]) {
                set_notice(_("Download the Windows 11 ISO below or choose an ISO in Maintenance VM settings first."));
                return;
            }
        }
    }
    char name[64], why[160] = "";
    base_copy_z(name, sizeof name, maintenance ? WINMAINT_APP : vm_apps[idx].name);
    int action;
    if (wl_backend_requested() <= 0 || control_fd() >= 0)
        action = base_app_action(stop ? "stop" : "open", name, why, sizeof why);
    else {
        char *const argv[] = { LOCACHY_SEAT, stop ? "--stop" : "--open", (char *)name, NULL };
        action = settings_run(argv, NULL, why, sizeof why, NULL, 0, 30000, RUN_ERROR_FALLBACK);
        if (action && !why[0]) base_copy_z(why, sizeof why, "locachy-seat failed");
    }
    if (!action) {
        if (maintenance) set_notice(stop ? _("Requested graceful QMP shutdown for Maintenance Windows VM.") :
            _("Opening Maintenance Windows on the desktop (also available from Home)."));
        else noticef(stop ? _("Requested graceful shutdown for VM '%.40s'.") : _("Opening VM app '%.40s' on desktop."), name);
    } else {
        const char *error = why[0] ? why : _("desktop session unavailable");
        if (maintenance) noticef(stop ? _("Cannot stop Maintenance Windows VM: %.100s") : _("Cannot open Maintenance Windows on the desktop: %.100s"), error);
        else noticef(stop ? _("Cannot stop VM '%.40s': %.100s") : _("Cannot open VM app '%.40s': %.100s"), name, error);
    }
    if (maintenance && stop) winmaint_load_targets();
    if (!maintenance || stop) load_vm_apps();
}
