/*
 * About This System summary and interactive Hardware Information browser
 * (included by settings.c).
 *
 * Reads standard Linux kernel interfaces (/proc, /sys, SMBIOS/DMI binary
 * tables, DRM EDID blocks, hwmon/thermal/RAPL sensors, the NVMe SMART/Health
 * log, and /usr/share/hwdata/{pci.ids,usb.ids,pnp.ids}) without GTK/Qt; ATA
 * SMART comes from smartctl (smartmontools) and the x86-64 ISA level from
 * glibc's loader, the tools that own those answers.
 */

#include <math.h>
#include <stdarg.h>
#include <sys/utsname.h>
#ifdef __linux__
#include <sched.h>
#include <sys/mount.h>
#include <linux/nvme_ioctl.h>
#endif

#ifndef HW_PROC_ROOT
#define HW_PROC_ROOT "/proc"
#endif
#ifndef HW_SYS_ROOT
#define HW_SYS_ROOT "/sys"
#endif
#ifndef HW_HWDATA_DIR
#define HW_HWDATA_DIR "/usr/share/hwdata"
#endif
#ifndef HW_OS_RELEASE
#define HW_OS_RELEASE "/etc/os-release"
#endif
#ifndef HW_SOURCE_COMMIT
#define HW_SOURCE_COMMIT "/usr/local/lib/locachy/source-commit" /* locachy-pkg's: the source applied */
#endif
#ifndef HW_NETNS_LOCACHY
#define HW_NETNS_LOCACHY "/run/netns/locachy-net"
#endif
#ifndef HW_LD_SO
#define HW_LD_SO "/usr/lib/ld-linux-x86-64.so.2"
#endif
#define HW_SMARTCTL "/usr/bin/smartctl"

enum {
    HWCAT_SUMMARY, HWCAT_CPU, HWCAT_MEMORY, HWCAT_STORAGE, HWCAT_GRAPHICS,
    HWCAT_SENSORS, HWCAT_PCI, HWCAT_USB, HWCAT_NETWORK, HWCAT_FIRMWARE,
    NHWCATS
};

static const char *const hwcat_names[NHWCATS] = {
    N_("Summary"), N_("Processor"), N_("Memory & Slots"), N_("Storage & SMART"),
    N_("Graphics & Displays"), N_("Sensors (Live)"), N_("PCI & PCIe Bus"),
    N_("USB Devices"), N_("Network Adapters"), N_("Firmware & DMI"),
};

#define HW_MAX_ROWS    384
#define HW_MAX_SENSORS 192
#define HW_SPARK_LEN   120
enum { HWROW_SECTION = 1, HWROW_KV = 2, HWROW_NOTE = 3, HWROW_BAR = 4, HWROW_SENSOR = 5 };

struct hw_row {
    int kind, bar_pct, sensor_idx;
    char key[72], val[160];
    enum theme_role value_role;
};

struct hw_sensor {
    char chip[48], label[64], kind; /* 'T' temp C, 'F' fan RPM, 'P' power W, 'V' voltage V */
    double val, min_v, max_v, crit_v;
    int has_crit;
};

struct hw_cat_cache {
    struct hw_row rows[HW_MAX_ROWS];
    int nrows, valid;
};

static struct hw_cat_cache hw_cache[NHWCATS];
static struct hw_row *hw_rows = hw_cache[0].rows; /* the rows shown: the category's own */
static int nhw_rows, nhw_sensors, hw_spark_n, hw_full_redraw = 1;
static struct hw_sensor hw_sensors[HW_MAX_SENSORS];
static double hw_spark[HW_SPARK_LEN];
static char hw_spark_key[120];
static unsigned long long hw_rapl_prev_uj;
static double hw_rapl_prev_time, hw_rapl_watts = -1.0;

/* Cached one-line strings for the main CAT_SYSTEM "About This System" notes */
static int about_summary_loaded;
static char about_hw_model[128], about_cpu_brand[128], about_mem_total[64];
static char about_kernel_ver[96], about_os_ver[96];

static inline size_t hw_scpy(char *dst, size_t size, const char *src)
{
    if (!size) return 0;
    size_t i = 0;
    if (src) while (i + 1 < size && src[i]) dst[i] = src[i], i++;
    dst[i] = '\0';
    return i;
}

/* Test seam: the settings translation unit reads its files with stdio (the
 * unit tests map these paths to a fixture); base_read_* in the library would
 * read the host's /sys and /proc instead. */
static int hw_read_line(const char *path, char *out, size_t size)
{
    out[0] = '\0';
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    if (!fgets(out, (int)size, f)) { fclose(f); out[0] = '\0'; return -1; }
    fclose(f);
    out[strcspn(out, "\r\n")] = '\0';
    size_t len = strlen(out);
    while (len > 0 && (out[len - 1] == ' ' || out[len - 1] == '\t')) out[--len] = '\0';
    char *s = out;
    while (*s == ' ' || *s == '\t') s++;
    if (s != out) memmove(out, s, strlen(s) + 1);
    return 0;
}

/* Format a path and read its first line (trimmed) or a base-0 integer. */
static int hw_read_fmt(char *out, size_t size, const char *fmt, ...)
{
    char path[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(path, sizeof path, fmt, ap);
    va_end(ap);
    return hw_read_line(path, out, size);
}

static long long hw_read_ll(const char *path, int *ok)
{
    char buf[64], *end = NULL;
    if (ok) *ok = 0;
    if (hw_read_line(path, buf, sizeof buf) != 0 || !buf[0]) return 0;
    errno = 0;
    long long v = strtoll(buf, &end, 0);
    if (errno || end == buf) return 0;
    if (ok) *ok = 1;
    return v;
}

static long long hw_read_ll_fmt(int *ok, const char *fmt, ...)
{
    char path[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(path, sizeof path, fmt, ap);
    va_end(ap);
    return hw_read_ll(path, ok);
}

static size_t hw_read_bytes(const char *path, uint8_t *buf, size_t max)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(buf, 1, max, f);
    fclose(f);
    return n;
}

static int hw_meaningful_dmi(const char *s)
{
    if (!s || !s[0]) return 0;
    static const char *const junk[] = {
        "To be filled by O.E.M.", "To Be Filled By O.E.M.", "Default string",
        "System Product Name", "System Version", "Not Applicable", "None",
        "Unspecified", "Not Specified", "INVALID", "0123456789"
    };
    for (size_t i = 0; i < sizeof junk / sizeof junk[0]; i++)
        if (strcasecmp(s, junk[i]) == 0) return 0;
    return 1;
}

static void hw_clean_cpu_name(char *s)
{
    static const char *const drop[] = { "(R)", "(TM)", "(tm)", " CPU" };
    for (size_t i = 0; i < sizeof drop / sizeof drop[0]; i++) {
        char *p;
        size_t dlen = strlen(drop[i]);
        while ((p = strstr(s, drop[i])) != NULL) memmove(p, p + dlen, strlen(p + dlen) + 1);
    }
    char *w = s;
    int prev_sp = 1;
    for (const char *r = s; *r; r++) {
        int sp = (*r == ' ' || *r == '\t');
        if (sp && prev_sp) continue;
        *w++ = sp ? ' ' : *r;
        prev_sp = sp;
    }
    if (w > s && w[-1] == ' ') w--;
    *w = '\0';
}

/* Strip ISA/microarch suffix tokens so the main settings summary never names one. */
static void hw_strip_arch_tok(char *s)
{
    char *p;
    if ((p = strstr(s, "x86-64")) != NULL) *p = '\0';
    if ((p = strstr(s, "znver")) != NULL) *p = '\0';
}

static int hw_dmi_type_code(const char *s)
{
    return s[strcspn(s, " \t")] == '\0' && s[strcspn(s, "0123456789")] != '\0';
}

/* A byte count: text_human_size's value, and the decimal figure drive labels
 * use beside it, from 1 GiB up. */
static void hw_size_text(unsigned long long bytes, char *out, size_t size)
{
    text_human_size((long long)bytes, out, size);
    size_t n = strlen(out);
    if (bytes >= (1ULL << 40)) snprintf(out + n, size - n, " (%.2f TB)", (double)bytes / 1e12);
    else if (bytes >= (1ULL << 30)) snprintf(out + n, size - n, " (%.1f GB)", (double)bytes / 1e9);
}

static void load_about_summary(void)
{
    char vendor[64], prod[64], ver[64], family[64], bios[64], path[256], line[256];
    hw_read_fmt(vendor, sizeof vendor, "%s/class/dmi/id/sys_vendor", HW_SYS_ROOT);
    hw_read_fmt(prod, sizeof prod, "%s/class/dmi/id/product_name", HW_SYS_ROOT);
    hw_read_fmt(ver, sizeof ver, "%s/class/dmi/id/product_version", HW_SYS_ROOT);
    hw_read_fmt(family, sizeof family, "%s/class/dmi/id/product_family", HW_SYS_ROOT);
    hw_read_fmt(bios, sizeof bios, "%s/class/dmi/id/bios_version", HW_SYS_ROOT);

    const char *name = NULL, *maker = hw_meaningful_dmi(vendor) ? vendor : "";
    if (hw_meaningful_dmi(prod) && hw_dmi_type_code(prod)) {
        if (hw_meaningful_dmi(ver) && !hw_dmi_type_code(ver)) name = ver;
        else if (hw_meaningful_dmi(family) && !hw_dmi_type_code(family)) name = family;
    }
    about_hw_model[0] = '\0';
    if (name) snprintf(about_hw_model, sizeof about_hw_model, "%.28s%s%.48s (%.24s)",
                       maker, maker[0] ? " " : "", name, prod);
    else if (hw_meaningful_dmi(prod))
        snprintf(about_hw_model, sizeof about_hw_model, "%.32s%s%.56s", maker, maker[0] ? " " : "", prod);
    if (hw_meaningful_dmi(bios) && strlen(about_hw_model) + strlen(bios) + 10 < sizeof about_hw_model) {
        size_t n = strlen(about_hw_model);
        snprintf(about_hw_model + n, sizeof about_hw_model - n, "%sBIOS %s", n ? ", " : "", bios);
    }

    if (hw_read_fmt(about_kernel_ver, sizeof about_kernel_ver, "%s/sys/kernel/osrelease", HW_PROC_ROOT) != 0) {
        struct utsname u;
        if (uname(&u) == 0) hw_scpy(about_kernel_ver, sizeof about_kernel_ver, u.release);
    }
    hw_strip_arch_tok(about_kernel_ver);

    about_cpu_brand[0] = '\0';
    snprintf(path, sizeof path, "%s/cpuinfo", HW_PROC_ROOT);
    FILE *fc = fopen(path, "r");
    int logical_cpus = 0;
    while (fc && fgets(line, sizeof line, fc)) {
        if (strncmp(line, "processor", 9) == 0 && (line[9] == '\t' || line[9] == ' ' || line[9] == ':')) {
            logical_cpus++;
        } else if (!about_cpu_brand[0] && strncmp(line, "model name", 10) == 0) {
            char *colon = strchr(line, ':');
            if (colon) {
                colon++;
                while (*colon == ' ' || *colon == '\t') colon++;
                colon[strcspn(colon, "\r\n")] = '\0';
                hw_scpy(about_cpu_brand, sizeof about_cpu_brand, colon);
                hw_clean_cpu_name(about_cpu_brand);
                hw_strip_arch_tok(about_cpu_brand);
            }
        }
    }
    if (fc) fclose(fc);
    if (about_cpu_brand[0] && logical_cpus > 0 && strlen(about_cpu_brand) + 16 < sizeof about_cpu_brand) {
        size_t n = strlen(about_cpu_brand);
        snprintf(about_cpu_brand + n, sizeof about_cpu_brand - n, " (%d threads)", logical_cpus);
    }

    about_mem_total[0] = '\0';
    snprintf(path, sizeof path, "%s/meminfo", HW_PROC_ROOT);
    FILE *fm = fopen(path, "r");
    while (fm && fgets(line, sizeof line, fm)) {
        unsigned long long kb = 0;
        if (sscanf(line, "MemTotal: %llu kB", &kb) == 1 && kb > 0) {
            snprintf(about_mem_total, sizeof about_mem_total, "%.1f GiB", (double)kb / (1024.0 * 1024.0));
            break;
        }
    }
    if (fm) fclose(fm);

    char pretty[64] = "LOCachy", commit[64];
    FILE *fo = fopen(HW_OS_RELEASE, "r");
    while (fo && fgets(line, sizeof line, fo)) {
        if (strncmp(line, "PRETTY_NAME=", 12) == 0) {
            char *v = line + 12;
            v[strcspn(v, "\r\n")] = '\0';
            if (*v == '"') { v++; char *q = strchr(v, '"'); if (q) *q = '\0'; }
            if (*v) hw_scpy(pretty, sizeof pretty, v);
            break;
        }
    }
    if (fo) fclose(fo);
    if (hw_read_line(HW_SOURCE_COMMIT, commit, sizeof commit) == 0 && strlen(commit) >= 7) {
        commit[7] = '\0';
        snprintf(about_os_ver, sizeof about_os_ver, "%s (%s)", pretty, commit);
    } else {
        hw_scpy(about_os_ver, sizeof about_os_ver, pretty);
    }
    about_summary_loaded = 1;
}

static void add_about_system_notes(void)
{
    if (!about_summary_loaded) load_about_summary();
    char line[128];
    if (about_os_ver[0] || about_kernel_ver[0]) {
        if (about_os_ver[0] && about_kernel_ver[0])
            snprintf(line, sizeof line, _("System: %.52s, Linux %.44s"), about_os_ver, about_kernel_ver);
        else snprintf(line, sizeof line, _("System: %.96s"), about_os_ver[0] ? about_os_ver : about_kernel_ver);
        add_entry(E_NOTE, line);
    }
    if (about_hw_model[0]) { snprintf(line, sizeof line, _("Model: %.104s"), about_hw_model); add_entry(E_NOTE, line); }
    if (about_cpu_brand[0] || about_mem_total[0]) {
        if (about_cpu_brand[0] && about_mem_total[0])
            snprintf(line, sizeof line, _("Hardware: %.76s, %.24s RAM"), about_cpu_brand, about_mem_total);
        else snprintf(line, sizeof line, _("Hardware: %.96s"), about_cpu_brand[0] ? about_cpu_brand : about_mem_total);
        add_entry(E_NOTE, line);
    }
}

/* --- Row builders for Hardware Information browser --- */

static void hw_clear_rows(void) { nhw_rows = 0; }

static struct hw_row *hw_push(int kind, const char *key, const char *val, enum theme_role role)
{
    if (nhw_rows >= HW_MAX_ROWS) return NULL;
    struct hw_row *r = &hw_rows[nhw_rows++];
    memset(r, 0, sizeof *r);
    r->kind = kind;
    hw_scpy(r->key, sizeof r->key, key);
    hw_scpy(r->val, sizeof r->val, val);
    r->value_role = role;
    r->sensor_idx = -1;
    return r;
}

static void hw_add_section(const char *title) { hw_push(HWROW_SECTION, title, "", 0); }
static void hw_add_kv_role(const char *key, const char *val, enum theme_role role)
{
    if (val && val[0]) hw_push(HWROW_KV, key, val, role);
}
static void hw_add_kv(const char *key, const char *val) { hw_add_kv_role(key, val, THEME_FG); }
static void hw_add_note(const char *text) { if (text && text[0]) hw_push(HWROW_NOTE, "", text, 0); }
static void hw_add_bar(const char *key, int pct, const char *val)
{
    struct hw_row *r = hw_push(HWROW_BAR, key, val, 0);
    if (r) r->bar_pct = pct < 0 ? 0 : (pct > 100 ? 100 : pct);
}

/* --- 1. Processor collector --- */

static int hw_flag_has(const char *flags, const char *want)
{
    size_t wlen = strlen(want);
    for (const char *p = flags; (p = strstr(p, want)) != NULL; p += wlen) {
        int left_ok = (p == flags || p[-1] == ' ' || p[-1] == '\t');
        int right_ok = (p[wlen] == '\0' || p[wlen] == ' ' || p[wlen] == '\t');
        if (left_ok && right_ok) return 1;
    }
    return 0;
}

/* The x86-64 ISA level this CPU runs, as glibc's loader decides it for its
 * glibc-hwcaps directories ("x86-64-v3 (supported, searched)"). Asked once. */
static char hw_isa_level[32];
static int hw_isa_level_asked;

static const char *hw_x86_isa_level(void)
{
    if (hw_isa_level_asked) return hw_isa_level;
    hw_isa_level_asked = 1;
    hw_isa_level[0] = '\0';
    if (access(HW_LD_SO, X_OK) != 0) return hw_isa_level;
    char *const argv[] = { HW_LD_SO, "--help", NULL };
    char buf[8192];
    command_output(argv, buf, sizeof buf);
    const char *s = strstr(buf, "glibc-hwcaps directories");
    if (!s) return hw_isa_level;
    snprintf(hw_isa_level, sizeof hw_isa_level, "x86-64 (baseline)");
    for (s = strchr(s, '\n'); s && s[1] == ' '; s = strchr(s + 1, '\n')) {
        const char *name = s + 1 + strspn(s + 1, " ");
        size_t len = strcspn(name, " \n");
        if (strncmp(name + len, " (supported", 11) == 0 && len < sizeof hw_isa_level) {
            snprintf(hw_isa_level, sizeof hw_isa_level, "%.*s", (int)len, name);
            break;
        }
    }
    return hw_isa_level;
}

static void hw_collect_cpu(void)
{
    char path[256], line[4096], vendor[64] = "", model[128] = "", fam[32] = "";
    char mod_id[32] = "", step[32] = "", ucode[32] = "", flags[4096] = "";
    int logical = 0, phys_cores = 0;

    snprintf(path, sizeof path, "%s/cpuinfo", HW_PROC_ROOT);
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f)) {
        char *c = strchr(line, ':');
        if (!c) continue;
        *c++ = '\0';
        while (*c == ' ' || *c == '\t') c++;
        c[strcspn(c, "\r\n")] = '\0';
        size_t kl = strlen(line);
        while (kl > 0 && (line[kl - 1] == ' ' || line[kl - 1] == '\t')) line[--kl] = '\0';

        if (strcmp(line, "processor") == 0) logical++;
        else if (!vendor[0] && strcmp(line, "vendor_id") == 0) hw_scpy(vendor, sizeof vendor, c);
        else if (!model[0] && strcmp(line, "model name") == 0) hw_scpy(model, sizeof model, c);
        else if (!fam[0] && strcmp(line, "cpu family") == 0) hw_scpy(fam, sizeof fam, c);
        else if (!mod_id[0] && strcmp(line, "model") == 0) hw_scpy(mod_id, sizeof mod_id, c);
        else if (!step[0] && strcmp(line, "stepping") == 0) hw_scpy(step, sizeof step, c);
        else if (!ucode[0] && strcmp(line, "microcode") == 0) hw_scpy(ucode, sizeof ucode, c);
        else if (!flags[0] && strcmp(line, "flags") == 0) hw_scpy(flags, sizeof flags, c);
        else if (phys_cores == 0 && strcmp(line, "cpu cores") == 0) phys_cores = atoi(c);
    }
    if (f) fclose(f);

    hw_add_section(_("Processor Identification"));
    if (model[0]) hw_clean_cpu_name(model);
    hw_add_kv(_("Model"), model[0] ? model : _("Unknown"));
    hw_add_kv(_("Vendor"), vendor);
    if (fam[0] || mod_id[0]) {
        char fms[96];
        snprintf(fms, sizeof fms, _("Family %s, Model %s, Stepping %s"),
                 fam[0] ? fam : "?", mod_id[0] ? mod_id : "?", step[0] ? step : "?");
        hw_add_kv(_("Signature"), fms);
    }
    hw_add_kv(_("Microcode"), ucode);

    char topo[96] = "";
    if (phys_cores > 0) snprintf(topo, sizeof topo, _("%d physical cores, %d hardware threads"), phys_cores, logical);
    else if (logical > 0) snprintf(topo, sizeof topo, _("%d hardware threads"), logical);
    hw_add_kv(_("Topology"), topo);

    if (flags[0]) {
        hw_add_kv_role(_("x86-64 ISA level"), hw_x86_isa_level(), THEME_SUCCESS);
        static const char *const notable[] = {
            "aes", "vaes", "pclmulqdq", "sha_ni", "avx", "avx2", "fma",
            "avx512f", "avx_vnni", "bmi1", "bmi2", "popcnt", "rdrand", "rdseed",
            "vmx", "svm", "smap", "smep", "ibt", "shstk"
        };
        char feat[160] = "";
        size_t fp = 0;
        for (size_t i = 0; i < sizeof notable / sizeof notable[0]; i++)
            if (hw_flag_has(flags, notable[i]) && fp + strlen(notable[i]) + 3 < sizeof feat)
                fp += (size_t)snprintf(feat + fp, sizeof feat - fp, "%s%s", fp ? " " : "", notable[i]);
        hw_add_kv(_("Key extensions"), feat);
    }

    int any_cache = 0;
    for (int idx = 0; idx < 6; idx++) {
        char lvl[16], ctype[32], csize[32], ways[16], shared[64], k[64], v[128];
        if (hw_read_fmt(lvl, sizeof lvl, "%s/devices/system/cpu/cpu0/cache/index%d/level", HW_SYS_ROOT, idx) != 0)
            break;
        hw_read_fmt(ctype, sizeof ctype, "%s/devices/system/cpu/cpu0/cache/index%d/type", HW_SYS_ROOT, idx);
        hw_read_fmt(csize, sizeof csize, "%s/devices/system/cpu/cpu0/cache/index%d/size", HW_SYS_ROOT, idx);
        hw_read_fmt(ways, sizeof ways, "%s/devices/system/cpu/cpu0/cache/index%d/ways_of_associativity", HW_SYS_ROOT, idx);
        hw_read_fmt(shared, sizeof shared, "%s/devices/system/cpu/cpu0/cache/index%d/shared_cpu_list", HW_SYS_ROOT, idx);
        if (!any_cache) { hw_add_section(_("Cache Hierarchy")); any_cache = 1; }
        snprintf(k, sizeof k, "L%s %s", lvl, ctype);
        if (ways[0] && shared[0]) snprintf(v, sizeof v, _("%s (%s-way, CPUs %s)"), csize, ways, shared);
        else hw_scpy(v, sizeof v, csize);
        hw_add_kv(k, v);
    }

    char drv[64], gov[64], epp[64];
    hw_read_fmt(drv, sizeof drv, "%s/devices/system/cpu/cpu0/cpufreq/scaling_driver", HW_SYS_ROOT);
    hw_read_fmt(gov, sizeof gov, "%s/devices/system/cpu/cpu0/cpufreq/scaling_governor", HW_SYS_ROOT);
    hw_read_fmt(epp, sizeof epp, "%s/devices/system/cpu/cpu0/cpufreq/energy_performance_preference", HW_SYS_ROOT);
    if (drv[0] || gov[0]) {
        hw_add_section(_("Frequency & Power Scaling"));
        if (drv[0] && gov[0]) {
            char s[224];
            if (epp[0]) snprintf(s, sizeof s, _("%s (governor: %s, EPP: %s)"), drv, gov, epp);
            else snprintf(s, sizeof s, _("%s (governor: %s)"), drv, gov);
            hw_add_kv(_("Scaling driver"), s);
        }
        int shown = 0;
        for (int c = 0; c < logical && c < 32 && shown < 16; c++) {
            int ok_cur = 0, ok_min = 0, ok_max = 0;
            long long cur = hw_read_ll_fmt(&ok_cur, "%s/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", HW_SYS_ROOT, c);
            long long mn = hw_read_ll_fmt(&ok_min, "%s/devices/system/cpu/cpu%d/cpufreq/cpuinfo_min_freq", HW_SYS_ROOT, c);
            long long mx = hw_read_ll_fmt(&ok_max, "%s/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", HW_SYS_ROOT, c);
            if (!ok_cur) continue;
            char k[32], v[96];
            snprintf(k, sizeof k, "CPU %d", c);
            if (ok_min && ok_max && mx > 0)
                snprintf(v, sizeof v, _("%.0f MHz  (range %.0f – %.0f MHz)"), cur / 1000.0, mn / 1000.0, mx / 1000.0);
            else snprintf(v, sizeof v, "%.0f MHz", cur / 1000.0);
            hw_add_kv(k, v);
            shown++;
        }
    }

    snprintf(path, sizeof path, "%s/devices/system/cpu/vulnerabilities", HW_SYS_ROOT);
    DIR *vd = opendir(path);
    if (vd) {
        int sec_added = 0;
        struct dirent *e;
        while ((e = readdir(vd)) != NULL) {
            char status[160];
            if (e->d_name[0] == '.' || hw_read_fmt(status, sizeof status, "%s/%s", path, e->d_name) != 0) continue;
            if (!sec_added) { hw_add_section(_("CPU Security Mitigations")); sec_added = 1; }
            enum theme_role role = strncasecmp(status, "Vulnerable", 10) == 0 ? THEME_ERROR :
                                   (strncasecmp(status, "Not affected", 12) == 0 ? THEME_SUCCESS : THEME_FG);
            hw_add_kv_role(e->d_name, status, role);
        }
        closedir(vd);
    }
}

/* --- 2. Memory & SMBIOS Type 16/17 DIMM parser --- */

static inline uint16_t hw_le16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static inline uint32_t hw_le32(const uint8_t *p) { return (uint32_t)hw_le16(p) | ((uint32_t)hw_le16(p + 2) << 16); }
static inline uint64_t hw_le64(const uint8_t *p) { return (uint64_t)hw_le32(p) | ((uint64_t)hw_le32(p + 4) << 32); }

static const char *smbios_str(const uint8_t *s_start, size_t max_len, uint8_t idx, size_t *end_off)
{
    const uint8_t *p = s_start, *lim = s_start + max_len;
    uint8_t cur = 1;
    const char *found = "";
    if (p + 1 < lim && p[0] == 0 && p[1] == 0) { if (end_off) *end_off = 2; return ""; }
    while (p < lim) {
        const char *str = (const char *)p;
        while (p < lim && *p != 0) p++;
        if (p >= lim) break;
        if (idx > 0 && cur == idx) found = str;
        p++;
        cur++;
        if (p < lim && *p == 0) { p++; break; }
    }
    if (end_off) *end_off = (size_t)(p - s_start);
    while (*found == ' ') found++;
    return found;
}

static const char *smbios_mem_type(uint8_t code)
{
    switch (code) {
    case 0x12: return "DDR";    case 0x13: return "DDR2";   case 0x18: return "DDR3";
    case 0x1A: return "DDR4";   case 0x1B: return "LPDDR";  case 0x1C: return "LPDDR2";
    case 0x1D: return "LPDDR3"; case 0x1E: return "LPDDR4"; case 0x22: return "DDR5";
    case 0x23: return "LPDDR5"; default:   return "DRAM";
    }
}

static const char *smbios_form_factor(uint8_t code)
{
    return code == 0x09 ? "DIMM" : code == 0x0B ? "Soldered" : code == 0x0D ? "SODIMM" : "";
}

static int hw_parse_smbios_memory(const uint8_t *buf, size_t len)
{
    size_t off = 0;
    int slots_found = 0, populated = 0;
    while (off + 4 <= len) {
        uint8_t type = buf[off], slen = buf[off + 1];
        if (slen < 4 || off + slen > len) break;
        size_t tail = 0;
        (void)smbios_str(buf + off + slen, len - (off + slen), 0, &tail);
        size_t next = off + slen + tail;
        if (type == 127) break;

        if (type == 16 && slen >= 0x0F) {
            uint32_t max_kb = hw_le32(buf + off + 7);
            uint16_t ndev = hw_le16(buf + off + 13);
            uint8_t ecc = buf[off + 6];
            unsigned long long cap_b = (max_kb == 0x80000000u && slen >= 0x17)
                                       ? hw_le64(buf + off + 15) : (unsigned long long)max_kb * 1024ULL;
            hw_add_section(_("Physical Memory Array (SMBIOS)"));
            char v[128];
            if (cap_b > 0)
                snprintf(v, sizeof v, _("%u slots, max supported %.0f GiB (%s)"),
                         ndev, (double)cap_b / (double)(1ULL << 30),
                         ecc == 5 || ecc == 6 ? _("ECC") : _("Non-ECC"));
            else snprintf(v, sizeof v, _("%u memory slots"), ndev);
            hw_add_kv(_("Controller array"), v);
        } else if (type == 17 && slen >= 0x15) {
            slots_found++;
            const uint8_t *s_area = buf + off + slen;
            size_t s_max = len - (off + slen);
            const char *loc = smbios_str(s_area, s_max, buf[off + 0x10], NULL);
            const char *bank = smbios_str(s_area, s_max, buf[off + 0x11], NULL);
            uint16_t raw_sz = hw_le16(buf + off + 0x0C);
            unsigned long long mb = 0;
            if (raw_sz == 0x7FFFu && slen >= 0x20) mb = hw_le32(buf + off + 0x1C) & 0x7FFFFFFFu;
            else if (raw_sz != 0 && raw_sz != 0xFFFFu)
                mb = (raw_sz & 0x8000u) ? ((raw_sz & 0x7FFFu) / 1024ULL) : raw_sz;

            char slot_name[72];
            if (loc[0] && bank[0] && hw_meaningful_dmi(bank))
                snprintf(slot_name, sizeof slot_name, "%.32s (%.28s)", loc, bank);
            else if (loc[0]) snprintf(slot_name, sizeof slot_name, "%.64s", loc);
            else snprintf(slot_name, sizeof slot_name, _("Slot %d"), slots_found);

            if (mb == 0) {
                hw_add_kv_role(slot_name, _("Empty"), THEME_DIM);
            } else {
                populated++;
                const char *mtype = smbios_mem_type(buf[off + 0x12]);
                const char *ff = smbios_form_factor(buf[off + 0x0E]);
                uint16_t spd = hw_le16(buf + off + 0x15);
                uint16_t cfg_spd = slen >= 0x22 ? hw_le16(buf + off + 0x20) : 0;
                uint16_t use_spd = (cfg_spd > 0 && cfg_spd != 0xFFFFu) ? cfg_spd : spd;
                const char *mfg = slen > 0x17 ? smbios_str(s_area, s_max, buf[off + 0x17], NULL) : "";
                const char *part = slen > 0x1A ? smbios_str(s_area, s_max, buf[off + 0x1A], NULL) : "";
                uint8_t ranks = slen > 0x1B ? (buf[off + 0x1B] & 0x0F) : 0;
                uint16_t mv = slen >= 0x28 ? hw_le16(buf + off + 0x26) : 0;

                char desc[160];
                size_t dp = (mb >= 1024 && mb % 1024 == 0)
                            ? (size_t)snprintf(desc, sizeof desc, "%llu GiB %s", mb / 1024ULL, mtype)
                            : (size_t)snprintf(desc, sizeof desc, "%llu MiB %s", mb, mtype);
                if (use_spd > 0 && use_spd != 0xFFFFu)
                    dp += (size_t)snprintf(desc + dp, sizeof desc - dp, "-%u", use_spd);
                if (hw_meaningful_dmi(mfg))
                    dp += (size_t)snprintf(desc + dp, sizeof desc - dp, " [%.20s%s%.24s]", mfg,
                                           hw_meaningful_dmi(part) ? " " : "", hw_meaningful_dmi(part) ? part : "");
                else if (hw_meaningful_dmi(part))
                    dp += (size_t)snprintf(desc + dp, sizeof desc - dp, " [%.28s]", part);
                if (ff[0]) dp += (size_t)snprintf(desc + dp, sizeof desc - dp, " %s", ff);
                if (ranks > 0) dp += (size_t)snprintf(desc + dp, sizeof desc - dp, ", %uR", ranks);
                if (mv > 0 && mv < 5000) dp += (size_t)snprintf(desc + dp, sizeof desc - dp, ", %.2fV", mv / 1000.0);
                hw_add_kv(slot_name, desc);
            }
        }
        off = next;
    }
    return populated > 0 || slots_found > 0;
}

static void hw_collect_memory(void)
{
    char path[256], line[256];
    unsigned long long mem_total = 0, mem_avail = 0, buffers = 0, cached = 0;
    unsigned long long sreclaim = 0, shmem = 0, swap_total = 0, swap_free = 0, zswap = 0, dirty = 0;
    struct { const char *name; unsigned long long *dst; } map[] = {
        { "MemTotal", &mem_total }, { "MemAvailable", &mem_avail }, { "Buffers", &buffers },
        { "Cached", &cached }, { "SReclaimable", &sreclaim }, { "Shmem", &shmem },
        { "SwapTotal", &swap_total }, { "SwapFree", &swap_free }, { "Zswap", &zswap }, { "Dirty", &dirty },
    };

    snprintf(path, sizeof path, "%s/meminfo", HW_PROC_ROOT);
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f)) {
        unsigned long long v = 0;
        char k[64];
        if (sscanf(line, "%63[^:]: %llu", k, &v) != 2) continue;
        for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
            if (strcmp(k, map[i].name) == 0) { *map[i].dst = v * 1024ULL; break; }
    }
    if (f) fclose(f);

    hw_add_section(_("System Memory Usage"));
    if (mem_total > 0) {
        unsigned long long used = mem_total > mem_avail ? mem_total - mem_avail : 0;
        int pct = (int)((double)used * 100.0 / (double)mem_total + 0.5);
        char v[128];
        snprintf(v, sizeof v, _("%.2f / %.2f GiB (%d%%)"),
                 (double)used / (double)(1ULL << 30), (double)mem_total / (double)(1ULL << 30), pct);
        hw_add_bar(_("Physical RAM"), pct, v);
        snprintf(v, sizeof v, _("%.2f GiB available, %.2f GiB page cache, %.1f MiB shared"),
                 (double)mem_avail / (double)(1ULL << 30),
                 (double)(buffers + cached + sreclaim) / (double)(1ULL << 30),
                 (double)shmem / (double)(1ULL << 20));
        hw_add_kv(_("Breakdown"), v);
        if (dirty > (1ULL << 20)) {
            snprintf(v, sizeof v, "%.1f MiB", (double)dirty / (double)(1ULL << 20));
            hw_add_kv(_("Dirty pages"), v);
        }
    }
    if (swap_total > 0) {
        unsigned long long sused = swap_total > swap_free ? swap_total - swap_free : 0;
        int spct = (int)((double)sused * 100.0 / (double)swap_total + 0.5);
        char v[128];
        snprintf(v, sizeof v, _("%.2f / %.2f GiB (%d%%)"),
                 (double)sused / (double)(1ULL << 30), (double)swap_total / (double)(1ULL << 30), spct);
        hw_add_bar(_("Swap"), spct, v);
        if (zswap > 0) {
            snprintf(v, sizeof v, "%.1f MiB", (double)zswap / (double)(1ULL << 20));
            hw_add_kv(_("Zswap compressed"), v);
        }
    } else {
        hw_add_kv_role(_("Swap"), _("Not configured"), THEME_DIM);
    }

    uint8_t dmi[65536];
    snprintf(path, sizeof path, "%s/firmware/dmi/tables/DMI", HW_SYS_ROOT);
    size_t n = hw_read_bytes(path, dmi, sizeof dmi);
    if (n == 0 || !hw_parse_smbios_memory(dmi, n)) {
        hw_add_section(_("Physical Memory Modules"));
        hw_add_note(_("SMBIOS Type 17 table is not exposed on this machine (e.g. virtual machine)."));
    }
}

/* --- 3. Storage & NVMe / ATA SMART health --- */

struct hw_nvme_smart {
    uint8_t critical_warning, avail_spare, spare_thresh, pct_used;
    int temp_c;
    unsigned long long units_read, units_written, power_cycles, power_on_hours, unsafe_shutdowns, media_errors;
};

static int hw_parse_nvme_smart_log(const uint8_t log[512], struct hw_nvme_smart *out)
{
    uint16_t kelvin = hw_le16(log + 1);
    if (kelvin == 0 && log[3] == 0 && hw_le64(log + 112) == 0 && hw_le64(log + 128) == 0)
        return -1;
    out->critical_warning = log[0];
    out->temp_c = kelvin >= 200 && kelvin <= 450 ? (int)kelvin - 273 : -1000;
    out->avail_spare = log[3];
    out->spare_thresh = log[4];
    out->pct_used = log[5];
    out->units_read = hw_le64(log + 32);
    out->units_written = hw_le64(log + 48);
    out->power_cycles = hw_le64(log + 112);
    out->power_on_hours = hw_le64(log + 128);
    out->unsafe_shutdowns = hw_le64(log + 144);
    out->media_errors = hw_le64(log + 160);
    return 0;
}

static int hw_read_nvme_smart(const char *disk, struct hw_nvme_smart *out)
{
    /* Allow deterministic binary fixture in unit tests */
    char fpath[1024];
    uint8_t log[512];
    snprintf(fpath, sizeof fpath, "%s/block/%.47s/smart_nvme.bin", HW_SYS_ROOT, disk);
    if (hw_read_bytes(fpath, log, sizeof log) == 512) return hw_parse_nvme_smart_log(log, out);
#if defined(__linux__) && !defined(HW_DISABLE_DEV_IOCTL)
    char ctrl[64], devpath[96];
    hw_scpy(ctrl, sizeof ctrl, disk);
    char *n = strstr(ctrl, "n");
    if (strncmp(ctrl, "nvme", 4) == 0 && n && n > ctrl + 4) *n = '\0';
    snprintf(devpath, sizeof devpath, "/dev/%.47s", ctrl);
    int fd = open(devpath, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -1;
    memset(log, 0, sizeof log);
    struct nvme_admin_cmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.opcode = 0x02; /* Get Log Page */
    cmd.nsid = 0xFFFFFFFFu;
    cmd.addr = (uint64_t)(uintptr_t)log;
    cmd.data_len = sizeof log;
    cmd.cdw10 = 0x02u | (127u << 16); /* LID 0x02 SMART/Health, 128 dwords - 1 */
    int rc = ioctl(fd, NVME_IOCTL_ADMIN_CMD, &cmd);
    close(fd);
    return rc == 0 ? hw_parse_nvme_smart_log(log, out) : -1;
#else
    return -1;
#endif
}

/* ATA and SATA drives, as smartctl (smartmontools) reads them (-j): its
 * drive database decides what each attribute means on this drive and in
 * what unit, which no fixed table of attribute IDs can. Endurance is the
 * drive's own Percentage Used Endurance Indicator (ACS Device Statistics,
 * Solid State Device Statistics page 7, offset 8) where it keeps one.
 * Fields stay -1 (temperature -1000, bytes 0) when not reported. */
struct hw_ata_smart {
    int temp_c, endurance_used;
    long long power_on_hours, power_cycles, realloc_sectors, pending_sectors;
    unsigned long long bytes_written;
};

static int hw_read_ata_smart(const char *disk, struct hw_ata_smart *out)
{
    *out = (struct hw_ata_smart){ .temp_c = -1000, .endurance_used = -1,
        .power_on_hours = -1, .power_cycles = -1, .realloc_sectors = -1, .pending_sectors = -1 };
    if (access(HW_SMARTCTL, X_OK) != 0) return -2;
    char devpath[96];
    snprintf(devpath, sizeof devpath, "/dev/%.47s", disk);
    char *const argv[] = { HW_SMARTCTL, "-a", "-l", "devstat", "-j", devpath, NULL };
    size_t size = 256 * 1024;
    char *buf = malloc(size);
    if (!buf) return -1;
    int rc = run_command_status(argv, buf, size, 5000);
    /* smartctl's exit status is a bit mask: bit 0 a command line error, bit 1
     * the device not opened; the others report the drive's own state. */
    struct json_object *root = rc >= 0 && (rc & 0x03) == 0 ? js_parse_object(buf) : NULL;
    free(buf);
    if (!root) return -1;

    int64_t v = jobj_int64(jobj_obj(root, "temperature"), "current", -1);
    if (v >= 0 && v < 150) out->temp_c = (int)v;
    v = jobj_int64(jobj_obj(root, "power_on_time"), "hours", -1);
    if (v >= 0) out->power_on_hours = (long long)v;
    v = jobj_int64(root, "power_cycle_count", -1);
    if (v >= 0) out->power_cycles = (long long)v;

    v = jobj_int64(jobj_obj(root, "endurance_used"), "current_percent", -1);
    if (v >= 0) {
        out->endurance_used = (int)v;
    } else {
        struct json_object *pages = jobj_arr(jobj_obj(root, "ata_device_statistics"), "pages");
        for (size_t p = 0; pages && p < json_object_array_length(pages) && out->endurance_used < 0; p++) {
            struct json_object *page = json_object_array_get_idx(pages, p);
            struct json_object *tbl = jobj_arr(page, "table");
            if (!tbl || jobj_int64(page, "number", -1) != 7) continue;
            for (size_t i = 0; i < json_object_array_length(tbl); i++) {
                struct json_object *e = json_object_array_get_idx(tbl, i);
                int64_t u = jobj_int64(e, "offset", -1) == 8 ? jobj_int64(e, "value", -1) : -1;
                if (u >= 0) { out->endurance_used = (int)u; break; }
            }
        }
    }

    int64_t lbs = jobj_int64(root, "logical_block_size", 512);
    unsigned long long lba = (lbs >= 512 && lbs <= 65536) ? (unsigned long long)lbs : 512ULL;
    struct json_object *tbl = jobj_arr(jobj_obj(root, "ata_smart_attributes"), "table");
    for (size_t i = 0; tbl && i < json_object_array_length(tbl); i++) {
        struct json_object *row = json_object_array_get_idx(tbl, i);
        const char *nm = jobj_str(row, "name", NULL);
        int64_t raw = jobj_int64(jobj_obj(row, "raw"), "value", -1);
        if (!nm || raw < 0) continue;
        if (strcmp(nm, "Reallocated_Sector_Ct") == 0) {
            out->realloc_sectors = (long long)raw;
        } else if (strcmp(nm, "Current_Pending_Sector") == 0 || strcmp(nm, "Offline_Uncorrectable") == 0) {
            out->pending_sectors = (out->pending_sectors > 0 ? out->pending_sectors : 0) + (long long)raw;
        } else if (out->bytes_written == 0 && raw > 0) {
            if (strcmp(nm, "Total_LBAs_Written") == 0) out->bytes_written = (unsigned long long)raw * lba;
            else if (strcmp(nm, "Host_Writes_32MiB") == 0) out->bytes_written = (unsigned long long)raw << 25;
            else if (strcmp(nm, "Host_Writes_GiB") == 0) out->bytes_written = (unsigned long long)raw << 30;
        }
    }
    json_object_put(root);
    return 0;
}

static int hw_cmp_name48(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

static void hw_collect_storage(void)
{
    char broot[128];
    snprintf(broot, sizeof broot, "%s/block", HW_SYS_ROOT);
    DIR *d = opendir(broot);
    if (!d) {
        hw_add_section(_("Block Devices"));
        hw_add_note(_("No block devices found in /sys/block."));
        return;
    }

    char names[32][48];
    int ndisks = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && ndisks < 32) {
        const char *nm = e->d_name;
        if (nm[0] == '.' || strncmp(nm, "loop", 4) == 0 || strncmp(nm, "ram", 3) == 0 ||
            strncmp(nm, "zram", 4) == 0 || strncmp(nm, "sr", 2) == 0) continue;
        hw_scpy(names[ndisks++], sizeof names[0], nm);
    }
    closedir(d);
    if (ndisks > 1) qsort(names, (size_t)ndisks, sizeof names[0], hw_cmp_name48);

    int shown = 0;
    for (int i = 0; i < ndisks; i++) {
        const char *nm = names[i];
        char model[96], vendor[64], rev[48], dm_name[64], sz[64];
        int ok = 0, rot_ok = 0;
        long long sectors = hw_read_ll_fmt(&ok, "%s/%.47s/size", broot, nm);
        if (!ok || sectors <= 0) continue;
        hw_size_text((unsigned long long)sectors * 512ULL, sz, sizeof sz);

        if (strncmp(nm, "dm-", 3) == 0) {
            hw_read_fmt(dm_name, sizeof dm_name, "%s/%.47s/dm/name", broot, nm);
            char title[120];
            snprintf(title, sizeof title, "/dev/mapper/%.48s (%.32s)", dm_name[0] ? dm_name : nm, nm);
            hw_add_kv(title, sz);
            continue;
        }

        shown++;
        hw_read_fmt(model, sizeof model, "%s/%.47s/device/model", broot, nm);
        hw_read_fmt(vendor, sizeof vendor, "%s/%.47s/device/vendor", broot, nm);
        if (hw_read_fmt(rev, sizeof rev, "%s/%.47s/device/firmware_rev", broot, nm) != 0)
            hw_read_fmt(rev, sizeof rev, "%s/%.47s/device/rev", broot, nm);
        long long rot = hw_read_ll_fmt(&rot_ok, "%s/%.47s/queue/rotational", broot, nm);

        char sec_title[140];
        if (vendor[0] && strcasecmp(vendor, "ATA") != 0 && model[0])
            snprintf(sec_title, sizeof sec_title, "/dev/%.32s — %.32s %.56s", nm, vendor, model);
        else if (model[0]) snprintf(sec_title, sizeof sec_title, "/dev/%.32s — %.80s", nm, model);
        else snprintf(sec_title, sizeof sec_title, "/dev/%.47s", nm);
        hw_add_section(sec_title);

        hw_add_kv(_("Capacity"), sz);
        const char *media = strncmp(nm, "nvme", 4) == 0 ? "NVMe SSD" :
                            strncmp(nm, "mmcblk", 6) == 0 ? "MMC / SD" :
                            (rot_ok && rot == 0 ? "Solid State Drive (SSD)" :
                             rot_ok && rot == 1 ? "Rotational HDD" : "Block device");
        hw_add_kv(_("Type"), media);
        hw_add_kv(_("Firmware"), rev);

        if (strncmp(nm, "nvme", 4) == 0) {
            struct hw_nvme_smart sm;
            if (hw_read_nvme_smart(nm, &sm) == 0) {
                int health = sm.pct_used >= 100 ? 0 : 100 - (int)sm.pct_used;
                char hv[128], wr[64], rd[64];
                snprintf(hv, sizeof hv, _("%d%% remaining (%u%% endurance used, spare %u%%)"),
                         health, sm.pct_used, sm.avail_spare);
                hw_add_kv_role(_("SMART health"), hv,
                               (sm.critical_warning || health < 20) ? THEME_ERROR :
                               (health < 60 ? THEME_WARNING : THEME_SUCCESS));
                if (sm.temp_c > -100) {
                    snprintf(hv, sizeof hv, "%d °C", sm.temp_c);
                    hw_add_kv(_("Temperature"), hv);
                }
                hw_size_text(sm.units_written * 512000ULL, wr, sizeof wr);
                hw_size_text(sm.units_read * 512000ULL, rd, sizeof rd);
                hw_add_kv(_("Total data written"), wr);
                hw_add_kv(_("Total data read"), rd);
                snprintf(hv, sizeof hv, _("%llu hours, %llu power cycles, %llu unsafe shutdowns"),
                         sm.power_on_hours, sm.power_cycles, sm.unsafe_shutdowns);
                hw_add_kv(_("Lifetime counters"), hv);
                snprintf(hv, sizeof hv, "%llu", sm.media_errors);
                hw_add_kv_role(_("Media / integrity errors"), hv, sm.media_errors ? THEME_ERROR : THEME_SUCCESS);
            }
        } else if (strncmp(nm, "sd", 2) == 0) {
            struct hw_ata_smart sm;
            int got = hw_read_ata_smart(nm, &sm);
            if (got == -2) {
                hw_add_kv_role(_("SMART"), _("not read: smartctl (smartmontools) is not installed"), THEME_DIM);
            } else if (got < 0) {
                hw_add_kv_role(_("SMART"), _("not available from this drive"), THEME_DIM);
            } else {
                char hv[128];
                if (sm.endurance_used >= 0) {
                    int left = sm.endurance_used >= 100 ? 0 : 100 - sm.endurance_used;
                    snprintf(hv, sizeof hv, _("%d%% remaining (%d%% endurance used)"), left, sm.endurance_used);
                    hw_add_kv_role(_("SMART SSD life"), hv,
                                   left < 20 ? THEME_ERROR : left < 60 ? THEME_WARNING : THEME_SUCCESS);
                } else if (rot_ok && rot == 0) {
                    hw_add_kv_role(_("SMART SSD life"), _("not reported by the drive"), THEME_DIM);
                }
                if (sm.temp_c > -100) {
                    snprintf(hv, sizeof hv, "%d °C", sm.temp_c);
                    hw_add_kv(_("Temperature"), hv);
                }
                if (sm.bytes_written > 0) {
                    hw_size_text(sm.bytes_written, hv, sizeof hv);
                    hw_add_kv(_("Total data written"), hv);
                }
                if (sm.power_on_hours >= 0) {
                    snprintf(hv, sizeof hv, _("%lld hours, %lld power cycles"),
                             sm.power_on_hours, sm.power_cycles >= 0 ? sm.power_cycles : 0LL);
                    hw_add_kv(_("Lifetime counters"), hv);
                }
                if (sm.realloc_sectors >= 0 || sm.pending_sectors >= 0) {
                    long long bad = (sm.realloc_sectors > 0 ? sm.realloc_sectors : 0) +
                                    (sm.pending_sectors > 0 ? sm.pending_sectors : 0);
                    snprintf(hv, sizeof hv, _("reallocated %lld, pending %lld"),
                             sm.realloc_sectors >= 0 ? sm.realloc_sectors : 0LL,
                             sm.pending_sectors >= 0 ? sm.pending_sectors : 0LL);
                    hw_add_kv_role(_("Sector health"), hv, bad > 0 ? THEME_ERROR : THEME_SUCCESS);
                }
            }
        }
    }
    if (!shown) {
        hw_add_section(_("Block Devices"));
        hw_add_note(_("No physical disks detected."));
    }
}

/* --- 4. hwdata ID resolvers (pci.ids, usb.ids, pnp.ids) --- */

struct hw_pci_entry {
    char bdf[24];
    unsigned int vendor, device, class_code;
    char driver[48];
    char cur_speed[32], cur_width[16], max_speed[32], max_width[16];
    char vendor_name[72], device_name[96], class_name[64];
};

static struct hw_pci_entry hw_pci_list[96];
static int nhw_pci;
static struct hw_pci_entry hw_gpu_list[8];
static int nhw_gpus;
static int hw_pci_cached;

static void hw_trim_vendor(char *s)
{
    static const char *const tails[] = {
        " Semiconductor Co., Ltd.", " Electronics Co., Ltd.", " Technology Co., Ltd.",
        " Co., Ltd.", " Co., Ltd", ", Inc.", " Inc.", " Corporation", " Corp.", " Ltd."
    };
    for (size_t i = 0; i < sizeof tails / sizeof tails[0]; i++) {
        char *p = strstr(s, tails[i]);
        if (p) *p = '\0';
    }
}

static int hw_parse_hex(const char *s, int digits, unsigned int *out, const char **rest)
{
    unsigned int v = 0;
    for (int i = 0; i < digits; i++) {
        int c = (unsigned char)s[i];
        int d = (c >= '0' && c <= '9') ? c - '0' :
                (c >= 'a' && c <= 'f') ? c - 'a' + 10 :
                (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
        if (d < 0) return 0;
        v = (v << 4) | (unsigned int)d;
    }
    if (s[digits] != ' ' && s[digits] != '\t' && s[digits] != '\0') return 0;
    *out = v;
    const char *p = s + digits;
    while (*p == ' ' || *p == '\t') p++;
    *rest = p;
    return 1;
}

/* One table-driven resolver for hwdata's ids files (pci.ids and usb.ids).
 * Each target names an entry array's vendor/device/class ids and output
 * strings, so PCI, GPUs and USB share one reader with zero per-bus callbacks. */
struct hw_id_target {
    unsigned int vendor, device, class_code;
    char *vendor_out, *device_out, *class_out;
    size_t vendor_sz, device_sz, class_sz;
    int overwrite, trim_vendor;
};

static void hw_resolve_ids(const char *file, const struct hw_id_target *targets, int ntargets)
{
    if (ntargets <= 0) return;
    char path[256], line[320];
    snprintf(path, sizeof path, "%s/%s", HW_HWDATA_DIR, file);
    FILE *f = fopen(path, "r");
    if (!f) return;
    int in_classes = 0, wanted = 0;
    unsigned int cur = 0;
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || line[0] == '\r' || line[0] == '\n') continue;
        line[strcspn(line, "\r\n")] = '\0';
        unsigned int id = 0;
        const char *nm = NULL;
        if (line[0] == 'C' && line[1] == ' ') {
            in_classes = 1;
            wanted = 0;
            if (hw_parse_hex(line + 2, 2, &id, &nm)) {
                cur = id;
                for (int i = 0; i < ntargets; i++) {
                    if (!targets[i].class_out || ((targets[i].class_code >> 16) & 0xFFu) != id) continue;
                    wanted = 1;
                    if (!targets[i].class_out[0]) hw_scpy(targets[i].class_out, targets[i].class_sz, nm);
                }
            }
        } else if (line[0] == '\t') {
            if (!wanted || line[1] == '\t' || !hw_parse_hex(line + 1, in_classes ? 2 : 4, &id, &nm)) continue;
            for (int i = 0; i < ntargets; i++) {
                if (in_classes) {
                    if (targets[i].class_out && ((targets[i].class_code >> 8) & 0xFFFFu) == ((cur << 8) | id))
                        hw_scpy(targets[i].class_out, targets[i].class_sz, nm);
                } else if (targets[i].vendor == cur && targets[i].device == id &&
                           (targets[i].overwrite || !targets[i].device_out[0])) {
                    hw_scpy(targets[i].device_out, targets[i].device_sz, nm);
                }
            }
        } else if (!in_classes && hw_parse_hex(line, 4, &id, &nm)) {
            wanted = 0;
            cur = id;
            for (int i = 0; i < ntargets; i++) {
                if (targets[i].vendor != id) continue;
                wanted = 1;
                if (targets[i].overwrite || !targets[i].vendor_out[0]) {
                    hw_scpy(targets[i].vendor_out, targets[i].vendor_sz, nm);
                    if (targets[i].trim_vendor) hw_trim_vendor(targets[i].vendor_out);
                }
            }
        } else {
            wanted = 0;
        }
    }
    fclose(f);
}

static void hw_read_link_basename(const char *path, char *out, size_t size)
{
    out[0] = '\0';
    char buf[512];
    ssize_t n = readlink(path, buf, sizeof buf - 1);
    if (n <= 0) return;
    buf[n] = '\0';
    const char *base = strrchr(buf, '/');
    hw_scpy(out, size, base ? base + 1 : buf);
}

static int hw_cmp_pci(const void *a, const void *b)
{
    return strcmp(((const struct hw_pci_entry *)a)->bdf, ((const struct hw_pci_entry *)b)->bdf);
}

/* Scan /sys/bus/pci/devices once and resolve pci.ids once for both Graphics
 * and PCI pages. GPU discovery is never capped at 96 PCI entries and keeps
 * directory discovery order. */
static void hw_ensure_pci_list(void)
{
    if (hw_pci_cached) return;
    char pdir[128];
    snprintf(pdir, sizeof pdir, "%s/bus/pci/devices", HW_SYS_ROOT);
    DIR *d = opendir(pdir);
    nhw_pci = nhw_gpus = 0;
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        if (nhw_pci >= 96 && nhw_gpus >= 8) break;
        int ok = 0;
        long long cc = hw_read_ll_fmt(&ok, "%s/%s/class", pdir, e->d_name);
        int take_gpu = ok && ((cc >> 16) & 0xFF) == 0x03 && nhw_gpus < 8, take_pci = nhw_pci < 96;
        if (!take_gpu && !take_pci) continue;
        struct hw_pci_entry item = { .class_code = (unsigned int)cc };
        snprintf(item.bdf, sizeof item.bdf, "%.23s", e->d_name);
        item.vendor = (unsigned int)hw_read_ll_fmt(NULL, "%s/%s/vendor", pdir, e->d_name);
        item.device = (unsigned int)hw_read_ll_fmt(NULL, "%s/%s/device", pdir, e->d_name);
        char p[1024];
        snprintf(p, sizeof p, "%s/%s/driver", pdir, e->d_name);
        hw_read_link_basename(p, item.driver, sizeof item.driver);
        if (take_gpu) hw_gpu_list[nhw_gpus++] = item;
        if (take_pci) {
            hw_read_fmt(item.cur_speed, sizeof item.cur_speed, "%s/%s/current_link_speed", pdir, e->d_name);
            hw_read_fmt(item.cur_width, sizeof item.cur_width, "%s/%s/current_link_width", pdir, e->d_name);
            hw_read_fmt(item.max_speed, sizeof item.max_speed, "%s/%s/max_link_speed", pdir, e->d_name);
            hw_read_fmt(item.max_width, sizeof item.max_width, "%s/%s/max_link_width", pdir, e->d_name);
            hw_pci_list[nhw_pci++] = item;
        }
    }
    if (d) closedir(d);
    if (nhw_pci > 1) qsort(hw_pci_list, (size_t)nhw_pci, sizeof hw_pci_list[0], hw_cmp_pci);

    struct hw_id_target targets[104];
    int nt = 0;
    for (int l = 0; l < 2; l++) {
        struct hw_pci_entry *arr = l == 0 ? hw_pci_list : hw_gpu_list;
        int cnt = l == 0 ? nhw_pci : nhw_gpus;
        for (int i = 0; i < cnt; i++) {
            targets[nt++] = (struct hw_id_target){
                arr[i].vendor, arr[i].device, arr[i].class_code,
                arr[i].vendor_name, arr[i].device_name, arr[i].class_name,
                sizeof arr[i].vendor_name, sizeof arr[i].device_name, sizeof arr[i].class_name, 1, 1
            };
        }
    }
    if (nt > 0) hw_resolve_ids("pci.ids", targets, nt);
    hw_pci_cached = 1;
}

static void hw_resolve_pnp_id(const char code[4], char *out, size_t size)
{
    out[0] = '\0';
    char path[256], line[256];
    snprintf(path, sizeof path, "%s/pnp.ids", HW_HWDATA_DIR);
    FILE *f = fopen(path, "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, code, 3) == 0 && (line[3] == '\t' || line[3] == ' ')) {
            char *nm = line + 4;
            while (*nm == ' ' || *nm == '\t') nm++;
            nm[strcspn(nm, "\r\n")] = '\0';
            hw_scpy(out, size, nm);
            break;
        }
    }
    fclose(f);
}

/* --- 5. Graphics & EDID binary parser --- */

struct hw_edid_info {
    char mfg_code[4], mfg_name[64], name[48], panel_str[48], serial[48];
    uint16_t prod_code;
    int week, year, width_cm, height_cm, bpc, pref_w, pref_h;
    double diag_inch, pref_hz;
};

static int hw_parse_edid(const uint8_t *b, size_t len, struct hw_edid_info *out)
{
    static const uint8_t magic[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    if (len < 128 || memcmp(b, magic, 8) != 0) return -1;
    memset(out, 0, sizeof *out);

    uint16_t mfg = ((uint16_t)b[8] << 8) | b[9];
    out->mfg_code[0] = (char)('@' + ((mfg >> 10) & 0x1F));
    out->mfg_code[1] = (char)('@' + ((mfg >> 5) & 0x1F));
    out->mfg_code[2] = (char)('@' + (mfg & 0x1F));
    hw_resolve_pnp_id(out->mfg_code, out->mfg_name, sizeof out->mfg_name);

    out->prod_code = hw_le16(b + 10);
    out->week = (b[16] >= 1 && b[16] <= 54) ? b[16] : 0;
    out->year = 1990 + b[17];
    if ((b[20] & 0x80) && b[18] == 1 && b[19] >= 4) {
        static const int depths[8] = { 0, 6, 8, 10, 12, 14, 16, 0 };
        out->bpc = depths[(b[20] >> 4) & 7];
    }
    out->width_cm = b[21];
    out->height_cm = b[22];
    if (out->width_cm > 0 && out->height_cm > 0)
        out->diag_inch = sqrt((double)out->width_cm * out->width_cm +
                              (double)out->height_cm * out->height_cm) / 2.54;

    for (int i = 0; i < 4; i++) {
        const uint8_t *d = b + 54 + i * 18;
        uint16_t pclk10k = hw_le16(d);
        if (pclk10k != 0) {
            if (out->pref_w == 0) {
                int ha = d[2] | ((d[4] & 0xF0) << 4), hb = d[3] | ((d[4] & 0x0F) << 8);
                int va = d[5] | ((d[7] & 0xF0) << 4), vb = d[6] | ((d[7] & 0x0F) << 8);
                if (ha > 0 && va > 0 && (ha + hb) > 0 && (va + vb) > 0) {
                    out->pref_w = ha;
                    out->pref_h = va;
                    out->pref_hz = ((double)pclk10k * 10000.0) / ((double)(ha + hb) * (va + vb));
                }
            }
        } else if (d[2] == 0 && (d[3] == 0xFC || d[3] == 0xFE || d[3] == 0xFF)) {
            char txt[16];
            int k = 0;
            for (int j = 5; j < 18 && k < 14; j++) {
                if (d[j] == '\n' || d[j] == '\r' || d[j] == 0) break;
                if (d[j] >= 32 && d[j] < 127) txt[k++] = (char)d[j];
            }
            while (k > 0 && txt[k - 1] == ' ') k--;
            txt[k] = '\0';
            if (!txt[0]) continue;
            if (d[3] == 0xFC && !out->name[0]) hw_scpy(out->name, sizeof out->name, txt);
            else if (d[3] == 0xFE && !out->panel_str[0]) hw_scpy(out->panel_str, sizeof out->panel_str, txt);
            else if (d[3] == 0xFF && !out->serial[0]) hw_scpy(out->serial, sizeof out->serial, txt);
        }
    }
    return 0;
}

static void hw_collect_graphics(void)
{
    hw_ensure_pci_list();
    hw_add_section(_("Graphics Adapters"));
    if (nhw_gpus == 0) {
        hw_add_note(_("No PCI display controller listed."));
    } else {
        for (int i = 0; i < nhw_gpus; i++) {
            const struct hw_pci_entry *g = &hw_gpu_list[i];
            char k[72], v[160];
            snprintf(k, sizeof k, "GPU %d (%.23s)", i, g->bdf);
            snprintf(v, sizeof v, "%.48s %.64s%s%.24s%s",
                     g->vendor_name[0] ? g->vendor_name : "",
                     g->device_name[0] ? g->device_name : _("Display controller"),
                     g->driver[0] ? "  [driver: " : "", g->driver, g->driver[0] ? "]" : "");
            hw_add_kv(k, v);
        }
    }

    char pdir[128];
    struct dirent *e;
    snprintf(pdir, sizeof pdir, "%s/class/drm", HW_SYS_ROOT);
    DIR *dd = opendir(pdir);
    int mon_shown = 0;
    while (dd && (e = readdir(dd)) != NULL) {
        if (strncmp(e->d_name, "card", 4) != 0 || strchr(e->d_name, '-') == NULL) continue;
        char mpath[1024], status[32], first_mode[64];
        if (hw_read_fmt(status, sizeof status, "%s/%s/status", pdir, e->d_name) != 0 ||
            strcmp(status, "connected") != 0) continue;

        mon_shown++;
        char sec[120];
        snprintf(sec, sizeof sec, _("Display — %.64s"), e->d_name);
        hw_add_section(sec);

        hw_read_fmt(first_mode, sizeof first_mode, "%s/%s/modes", pdir, e->d_name);
        uint8_t edid[512];
        snprintf(mpath, sizeof mpath, "%s/%s/edid", pdir, e->d_name);
        size_t elen = hw_read_bytes(mpath, edid, sizeof edid);
        struct hw_edid_info ei;
        if (elen >= 128 && hw_parse_edid(edid, elen, &ei) == 0) {
            char v[160];
            snprintf(v, sizeof v, "%.48s (%.3s, 0x%04X)%s%.36s%s%.36s",
                     ei.mfg_name[0] ? ei.mfg_name : ei.mfg_code, ei.mfg_code, ei.prod_code,
                     ei.name[0] ? " — " : "", ei.name,
                     (!ei.name[0] && ei.panel_str[0]) ? " — " : "",
                     (!ei.name[0] && ei.panel_str[0]) ? ei.panel_str : "");
            hw_add_kv(_("Panel / Monitor"), v);
            if (ei.pref_w > 0 && ei.pref_h > 0) {
                snprintf(v, sizeof v, "%dx%d @ %.2f Hz", ei.pref_w, ei.pref_h, ei.pref_hz);
                hw_add_kv(_("Native timing"), v);
            } else if (first_mode[0]) {
                hw_add_kv(_("Preferred mode"), first_mode);
            }
            if (ei.width_cm > 0 && ei.height_cm > 0) {
                snprintf(v, sizeof v, _("%.1f\" diagonal (%d × %d cm)"), ei.diag_inch, ei.width_cm, ei.height_cm);
                hw_add_kv(_("Physical size"), v);
            }
            if (ei.bpc > 0) {
                snprintf(v, sizeof v, _("%d-bit per channel"), ei.bpc);
                hw_add_kv(_("Color depth"), v);
            }
            if (ei.year >= 1995) {
                if (ei.week > 0) snprintf(v, sizeof v, _("Week %d, %d"), ei.week, ei.year);
                else snprintf(v, sizeof v, "%d", ei.year);
                hw_add_kv(_("Manufactured"), v);
            }
            hw_add_kv(_("Serial"), ei.serial);
        } else {
            hw_add_kv(_("Preferred mode"), first_mode[0] ? first_mode : _("connected"));
        }
    }
    if (dd) closedir(dd);
    if (!mon_shown) {
        hw_add_section(_("Connected Displays"));
        hw_add_note(_("No connected DRM output reported."));
    }
}

/* --- 6. Live Sensors (hwmon + thermal + RAPL package power) --- */

static int hw_parse_hwmon_chan(const char *name, const char *prefix, const char *suffix, int *out_idx)
{
    size_t plen = strlen(prefix), slen = strlen(suffix), nlen = strlen(name);
    if (nlen <= plen + slen || strncmp(name, prefix, plen) != 0 ||
        strcmp(name + nlen - slen, suffix) != 0) return 0;
    const char *p = name + plen, *end = name + nlen - slen;
    int val = 0;
    while (p < end) {
        if (!isdigit((unsigned char)*p) || val > 100000) return 0;
        val = val * 10 + (*p - '0');
        p++;
    }
    *out_idx = val;
    return 1;
}

static void hw_add_chan_unique(int *arr, int *n, int cap, int idx)
{
    for (int i = 0; i < *n; i++) if (arr[i] == idx) return;
    if (*n < cap) arr[(*n)++] = idx;
}

static int hw_cmp_int(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

/* One hwmon channel family (temp, fan, power, in): read sorted channels into
 * hw_sensors[]. */
struct hw_chan_spec {
    const char *prefix, *suffix1, *suffix2, *fallback_fmt;
    char kind;
    long long min_raw, max_raw;
    double scale;
};

static void hw_collect_hwmon_group(const char *hdir, const char *chip,
                                   const struct hw_chan_spec *sp, const int *chans, int nchans)
{
    for (int i = 0; i < nchans && nhw_sensors < HW_MAX_SENSORS; i++) {
        int k = chans[i], ok = 0;
        long long raw = hw_read_ll_fmt(&ok, "%s/%s%d%s", hdir, sp->prefix, k, sp->suffix1);
        if (!ok && sp->suffix2) raw = hw_read_ll_fmt(&ok, "%s/%s%d%s", hdir, sp->prefix, k, sp->suffix2);
        if (!ok || raw < sp->min_raw || raw > sp->max_raw) continue;
        struct hw_sensor *s = &hw_sensors[nhw_sensors++];
        memset(s, 0, sizeof *s);
        hw_scpy(s->chip, sizeof s->chip, chip);
        if (hw_read_fmt(s->label, sizeof s->label, "%s/%s%d_label", hdir, sp->prefix, k) != 0 || !s->label[0])
            snprintf(s->label, sizeof s->label, sp->fallback_fmt, k);
        s->kind = sp->kind;
        s->val = (double)raw / sp->scale;
        if (sp->kind == 'T') {
            long long cr = hw_read_ll_fmt(&ok, "%s/temp%d_crit", hdir, k);
            if (!ok || cr <= 0) cr = hw_read_ll_fmt(&ok, "%s/temp%d_max", hdir, k);
            if (ok && cr > 0 && cr < 200000) { s->has_crit = 1; s->crit_v = (double)cr / 1000.0; }
        }
    }
}

static void hw_collect_sensors(void)
{
    nhw_sensors = 0;

    /* 1. RAPL CPU Package Power delta */
    int rok = 0;
    long long e_uj = hw_read_ll_fmt(&rok, "%s/class/powercap/intel-rapl:0/energy_uj", HW_SYS_ROOT);
    if (!rok) e_uj = hw_read_ll_fmt(&rok, "%s/class/powercap/intel-rapl/intel-rapl:0/energy_uj", HW_SYS_ROOT);
    if (rok && e_uj >= 0) {
        double now_t = settings_mono_sec();
        unsigned long long cur_uj = (unsigned long long)e_uj;
        if (hw_rapl_prev_time > 0 && now_t > hw_rapl_prev_time + 0.15 && cur_uj >= hw_rapl_prev_uj) {
            double w = (double)(cur_uj - hw_rapl_prev_uj) / 1e6 / (now_t - hw_rapl_prev_time);
            if (w >= 0.0 && w < 500.0) hw_rapl_watts = w;
        }
        hw_rapl_prev_uj = cur_uj;
        hw_rapl_prev_time = now_t;
        if (hw_rapl_watts >= 0.0 && nhw_sensors < HW_MAX_SENSORS) {
            struct hw_sensor *s = &hw_sensors[nhw_sensors++];
            memset(s, 0, sizeof *s);
            snprintf(s->chip, sizeof s->chip, "RAPL");
            hw_scpy(s->label, sizeof s->label, _("CPU Package Power"));
            s->kind = 'P';
            s->val = hw_rapl_watts;
        }
    }

    /* 2. /sys/class/hwmon/hwmon* */
    static const struct hw_chan_spec specs[4] = {
        { "temp",  "_input",   NULL,     "Temp %d",  'T', -99999, 199999, 1000.0 },
        { "fan",   "_input",   NULL,     "Fan %d",   'F',      0,  30000,    1.0 },
        { "power", "_average", "_input", "Power %d", 'P',      0, LLONG_MAX, 1e6 },
        { "in",    "_input",   NULL,     "in%d",     'V',      1,  30000, 1000.0 },
    };
    char hroot[128];
    snprintf(hroot, sizeof hroot, "%s/class/hwmon", HW_SYS_ROOT);
    DIR *hd = opendir(hroot);
    struct dirent *e;
    while (hd && (e = readdir(hd)) != NULL && nhw_sensors < HW_MAX_SENSORS) {
        if (e->d_name[0] == '.') continue;
        char chip[48], hdir[400];
        snprintf(hdir, sizeof hdir, "%s/%s", hroot, e->d_name);
        if (hw_read_fmt(chip, sizeof chip, "%s/name", hdir) != 0) snprintf(chip, sizeof chip, "%.47s", e->d_name);

        int chans[4][128], nch[4] = { 0 };
        DIR *cd = opendir(hdir);
        struct dirent *ce;
        while (cd && (ce = readdir(cd)) != NULL) {
            int ch = 0;
            for (int g = 0; g < 4; g++) {
                if (hw_parse_hwmon_chan(ce->d_name, specs[g].prefix, specs[g].suffix1, &ch) ||
                    (specs[g].suffix2 && hw_parse_hwmon_chan(ce->d_name, specs[g].prefix, specs[g].suffix2, &ch))) {
                    hw_add_chan_unique(chans[g], &nch[g], 128, ch);
                    break;
                }
            }
        }
        if (cd) closedir(cd);
        for (int g = 0; g < 4; g++) {
            if (nch[g] > 1) qsort(chans[g], (size_t)nch[g], sizeof chans[g][0], hw_cmp_int);
            hw_collect_hwmon_group(hdir, chip, &specs[g], chans[g], nch[g]);
        }
    }
    if (hd) closedir(hd);

    /* Fallback to /sys/class/thermal if no hwmon sensors were present */
    if (nhw_sensors == 0) {
        snprintf(hroot, sizeof hroot, "%s/class/thermal", HW_SYS_ROOT);
        DIR *td = opendir(hroot);
        while (td && (e = readdir(td)) != NULL && nhw_sensors < HW_MAX_SENSORS) {
            if (strncmp(e->d_name, "thermal_zone", 12) != 0) continue;
            char tztype[48];
            int ok = 0;
            long long mc = hw_read_ll_fmt(&ok, "%s/%s/temp", hroot, e->d_name);
            if (!ok) continue;
            hw_read_fmt(tztype, sizeof tztype, "%s/%s/type", hroot, e->d_name);
            struct hw_sensor *s = &hw_sensors[nhw_sensors++];
            memset(s, 0, sizeof *s);
            snprintf(s->chip, sizeof s->chip, "thermal");
            snprintf(s->label, sizeof s->label, "%.63s", tztype[0] ? tztype : e->d_name);
            s->kind = 'T';
            s->val = (double)mc / 1000.0;
        }
        if (td) closedir(td);
    }

    if (nhw_sensors == 0) {
        hw_add_section(_("Hardware Sensors"));
        hw_add_note(_("No hwmon or thermal sensors reported on this system."));
        return;
    }

    char cur_chip[48] = "";
    for (int i = 0; i < nhw_sensors && nhw_rows < HW_MAX_ROWS; i++) {
        const struct hw_sensor *s = &hw_sensors[i];
        if (strcmp(cur_chip, s->chip) != 0) {
            hw_scpy(cur_chip, sizeof cur_chip, s->chip);
            hw_add_section(cur_chip);
        }
        char val[160];
        enum theme_role role = THEME_FG;
        if (s->kind == 'T') {
            if (s->has_crit) snprintf(val, sizeof val, _("%.1f °C   (crit %.0f °C)"), s->val, s->crit_v);
            else snprintf(val, sizeof val, "%.1f °C", s->val);
            role = (s->has_crit && s->val >= s->crit_v - 10.0) ? THEME_ERROR :
                   (s->val >= 80.0 ? THEME_WARNING : THEME_FG);
        } else if (s->kind == 'F') {
            snprintf(val, sizeof val, "%.0f RPM", s->val);
        } else if (s->kind == 'P') {
            snprintf(val, sizeof val, "%.2f W", s->val);
            role = THEME_SUCCESS;
        } else {
            snprintf(val, sizeof val, "%.3f V", s->val);
        }
        struct hw_row *r = hw_push(HWROW_SENSOR, s->label, val, role);
        if (r) r->sensor_idx = i;
    }
}

/* --- 7. PCI & PCIe Link Speeds --- */

static void hw_collect_pci(void)
{
    hw_ensure_pci_list();
    if (nhw_pci == 0) {
        hw_add_section(_("PCI Devices"));
        hw_add_note(_("No PCI devices reported in /sys/bus/pci/devices."));
        return;
    }

    char sec[96];
    snprintf(sec, sizeof sec, _("PCI & PCIe Devices (%d total)"), nhw_pci);
    hw_add_section(sec);

    for (int i = 0; i < nhw_pci; i++) {
        const struct hw_pci_entry *it = &hw_pci_list[i];
        const char *short_bdf = strncmp(it->bdf, "0000:", 5) == 0 ? it->bdf + 5 : it->bdf;
        char k[72], v[160];
        snprintf(k, sizeof k, "%.23s  %.22s", short_bdf, it->class_name[0] ? it->class_name : "PCI device");
        size_t vp = (it->vendor_name[0] || it->device_name[0])
                    ? (size_t)snprintf(v, sizeof v, "%.36s %.52s", it->vendor_name, it->device_name)
                    : (size_t)snprintf(v, sizeof v, "%04x:%04x", it->vendor, it->device);
        if (it->driver[0] && vp + 24 < sizeof v)
            vp += (size_t)snprintf(v + vp, sizeof v - vp, " [%s]", it->driver);
        if (it->cur_speed[0] && strstr(it->cur_speed, "Unknown") == NULL &&
            it->cur_width[0] && atoi(it->cur_width) > 0 && vp + 24 < sizeof v) {
            char sp[32];
            hw_scpy(sp, sizeof sp, it->cur_speed);
            char *pcie = strstr(sp, " PCIe");
            if (pcie) *pcie = '\0';
            vp += (size_t)snprintf(v + vp, sizeof v - vp, " (%s x%.8s)", sp, it->cur_width);
        }
        hw_add_kv(k, v);
    }
}

/* --- 8. USB Devices --- */

struct hw_usb_entry {
    char port[32], mfg[64], prod[64], speed[24], power[24];
    unsigned int vid, pid;
};

static void hw_collect_usb(void)
{
    char udir[128];
    snprintf(udir, sizeof udir, "%s/bus/usb/devices", HW_SYS_ROOT);
    DIR *d = opendir(udir);
    struct hw_usb_entry list[64];
    struct hw_id_target targets[64];
    int n = 0;
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL && n < 64) {
        if (e->d_name[0] == '.' || strchr(e->d_name, ':') != NULL) continue;
        char vs[16], ps[16];
        if (hw_read_fmt(vs, sizeof vs, "%s/%s/idVendor", udir, e->d_name) != 0 ||
            hw_read_fmt(ps, sizeof ps, "%s/%s/idProduct", udir, e->d_name) != 0) continue;
        struct hw_usb_entry *u = &list[n];
        memset(u, 0, sizeof *u);
        snprintf(u->port, sizeof u->port, "%.31s", e->d_name);
        u->vid = (unsigned int)strtoul(vs, NULL, 16);
        u->pid = (unsigned int)strtoul(ps, NULL, 16);
        hw_read_fmt(u->mfg, sizeof u->mfg, "%s/%s/manufacturer", udir, e->d_name);
        hw_read_fmt(u->prod, sizeof u->prod, "%s/%s/product", udir, e->d_name);
        hw_read_fmt(u->speed, sizeof u->speed, "%s/%s/speed", udir, e->d_name);
        hw_read_fmt(u->power, sizeof u->power, "%s/%s/bMaxPower", udir, e->d_name);
        targets[n++] = (struct hw_id_target){
            u->vid, u->pid, 0, u->mfg, u->prod, NULL, sizeof u->mfg, sizeof u->prod, 0, 0, 0
        };
    }
    if (d) closedir(d);

    if (n > 0) hw_resolve_ids("usb.ids", targets, n);
    char sec[96];
    snprintf(sec, sizeof sec, _("USB Bus & Devices (%d total)"), n);
    hw_add_section(sec);
    if (n == 0) {
        hw_add_note(_("No USB devices reported in /sys/bus/usb/devices."));
        return;
    }
    for (int i = 0; i < n; i++) {
        const struct hw_usb_entry *u = &list[i];
        char k[72], v[160];
        snprintf(k, sizeof k, "%-10.31s %04x:%04x", u->port, u->vid, u->pid);
        snprintf(v, sizeof v, "%.44s%s%.56s  (%.16s Mbps%s%.16s)",
                 u->mfg, (u->mfg[0] && u->prod[0]) ? " " : "", u->prod,
                 u->speed[0] ? u->speed : "?", u->power[0] ? ", " : "", u->power);
        hw_add_kv(k, v);
    }
}

/* --- 9. Network Adapters (both locachy-net and host netns) --- */

static void hw_add_net_rows(const char *ifn, const char *ns_tag, const char *state,
                            long long mbps, const char *drv, const char *mac,
                            long long rx, long long tx)
{
    char title[96], st_line[140];
    snprintf(title, sizeof title, "%.48s (%.24s)", ifn, ns_tag);
    hw_add_section(title);
    size_t sp = hw_scpy(st_line, sizeof st_line, state && state[0] ? state : "unknown");
    if (mbps > 0) sp += (size_t)snprintf(st_line + sp, sizeof st_line - sp, ", %lld Mbps", mbps);
    if (drv && drv[0] && strcmp(drv, "-") != 0)
        snprintf(st_line + sp, sizeof st_line - sp, "  [driver: %s]", drv);
    hw_add_kv_role(_("Link & driver"), st_line, state && strcmp(state, "up") == 0 ? THEME_SUCCESS : THEME_FG);
    if (mac && mac[0] && strcmp(mac, "-") != 0) hw_add_kv(_("MAC address"), mac);
    if (rx > 0 || tx > 0) {
        char rxs[48], txs[48], tr[120];
        hw_size_text((unsigned long long)rx, rxs, sizeof rxs);
        hw_size_text((unsigned long long)tx, txs, sizeof txs);
        snprintf(tr, sizeof tr, _("RX %s  /  TX %s"), rxs, txs);
        hw_add_kv(_("Traffic"), tr);
    }
}

/* Walk sys_net_dir once: if out != NULL, emit TSV lines (for the netns child);
 * otherwise add rows directly under ns_tag. */
static void hw_walk_net_sysfs(const char *sys_net_dir, const char *ns_tag, FILE *out)
{
    DIR *d = opendir(sys_net_dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        const char *ifn = e->d_name;
        if (ifn[0] == '.' || strcmp(ifn, "lo") == 0) continue;
        char p[1024], state[32], mac[48], drv[48];
        hw_read_fmt(state, sizeof state, "%s/%s/operstate", sys_net_dir, ifn);
        hw_read_fmt(mac, sizeof mac, "%s/%s/address", sys_net_dir, ifn);
        long long mbps = hw_read_ll_fmt(NULL, "%s/%s/speed", sys_net_dir, ifn);
        snprintf(p, sizeof p, "%s/%s/device/driver", sys_net_dir, ifn);
        hw_read_link_basename(p, drv, sizeof drv);
        long long rx = hw_read_ll_fmt(NULL, "%s/%s/statistics/rx_bytes", sys_net_dir, ifn);
        long long tx = hw_read_ll_fmt(NULL, "%s/%s/statistics/tx_bytes", sys_net_dir, ifn);
        if (out) {
            fprintf(out, "%s\t%s\t%s\t%lld\t%s\t%lld\t%lld\n",
                    ifn, state[0] ? state : "unknown", mac[0] ? mac : "-",
                    mbps > 0 ? mbps : -1LL, drv[0] ? drv : "-", rx, tx);
        } else {
            hw_add_net_rows(ifn, ns_tag, state, mbps, drv, mac, rx, tx);
        }
    }
    closedir(d);
}

static void hw_collect_network(void)
{
    int before = nhw_rows;
#if defined(__linux__) && !defined(HW_DISABLE_DEV_IOCTL)
    /* Physical NICs in LOCachy live in /run/netns/locachy-net: inspect them
     * via a short-lived child that enters locachy-net and mounts a private sysfs. */
    int nsfd = open(HW_NETNS_LOCACHY, O_RDONLY | O_CLOEXEC);
    if (nsfd >= 0) {
        int pfd[2];
        if (pipe2(pfd, O_CLOEXEC) == 0) {
            pid_t pid = fork();
            if (pid == 0) {
                close(pfd[0]);
                if (setns(nsfd, CLONE_NEWNET) == 0 && unshare(CLONE_NEWNS) == 0 &&
                    mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0 &&
                    mount("sysfs", "/sys", "sysfs", MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) == 0) {
                    FILE *out = fdopen(pfd[1], "w");
                    if (out) { hw_walk_net_sysfs("/sys/class/net", NULL, out); fclose(out); }
                }
                _exit(0);
            }
            close(pfd[1]);
            FILE *in = fdopen(pfd[0], "r");
            char line[320];
            while (in && fgets(line, sizeof line, in)) {
                char ifn[48], st[32], mac[48], drv[48];
                long long mbps = -1, rx = 0, tx = 0;
                if (sscanf(line, "%47[^\t]\t%31[^\t]\t%47[^\t]\t%lld\t%47[^\t]\t%lld\t%lld",
                           ifn, st, mac, &mbps, drv, &rx, &tx) == 7)
                    hw_add_net_rows(ifn, "locachy-net", st, mbps, drv, mac, rx, tx);
            }
            if (in) fclose(in);
            if (pid > 0) (void)waitpid(pid, NULL, 0);
        }
        close(nsfd);
    }
#endif
    char hnet[128];
    snprintf(hnet, sizeof hnet, "%s/class/net", HW_SYS_ROOT);
    hw_walk_net_sysfs(hnet, "host", NULL);
    if (nhw_rows == before) {
        hw_add_section(_("Network Interfaces"));
        hw_add_note(_("No active network adapters found."));
    }
}

/* --- 10. Firmware & DMI + Summary --- */

static void hw_collect_firmware(void)
{
    static const struct { const char *file, *label; } fields[] = {
        { "sys_vendor",          N_("System vendor") },
        { "product_name",        N_("Product name") },
        { "product_version",     N_("Product version") },
        { "product_sku",         N_("Product SKU") },
        { "product_family",      N_("Product family") },
        { "board_vendor",        N_("Board vendor") },
        { "board_name",          N_("Board model") },
        { "board_version",       N_("Board version") },
        { "bios_vendor",         N_("BIOS vendor") },
        { "bios_version",        N_("BIOS version") },
        { "bios_date",           N_("BIOS release date") },
        { "ec_firmware_release", N_("EC firmware release") },
    };

    hw_add_section(_("System & Firmware DMI"));
    int any = 0;
    for (size_t i = 0; i < sizeof fields / sizeof fields[0]; i++) {
        char val[160];
        hw_read_fmt(val, sizeof val, "%s/class/dmi/id/%s", HW_SYS_ROOT, fields[i].file);
        if (hw_meaningful_dmi(val)) { hw_add_kv(_(fields[i].label), val); any = 1; }
    }
    if (!any) hw_add_note(_("No DMI firmware strings reported."));

    hw_add_section(_("Boot & Platform Security"));
    char path[512], val[160];
    if (hw_read_fmt(val, sizeof val, "%s/firmware/efi/fw_platform_size", HW_SYS_ROOT) == 0 && val[0]) {
        char u[64];
        snprintf(u, sizeof u, _("UEFI (%.16s-bit)"), val);
        hw_add_kv(_("Boot mode"), u);
    } else {
        hw_add_kv(_("Boot mode"), _("Legacy BIOS / non-EFI"));
    }
    if (hw_read_fmt(val, sizeof val, "%s/class/tpm/tpm0/tpm_version_major", HW_SYS_ROOT) == 0 && val[0]) {
        char t[48];
        snprintf(t, sizeof t, "TPM %.16s.0", val);
        hw_add_kv(_("TPM hardware"), t);
    }
    if (hw_read_fmt(val, sizeof val, "%s/cmdline", HW_PROC_ROOT) == 0 && val[0])
        hw_add_kv(_("Kernel cmdline"), val);

    snprintf(path, sizeof path, "%s/modules", HW_PROC_ROOT);
    FILE *fm = fopen(path, "r");
    if (fm) {
        int nmods = 0;
        char ln[256];
        while (fgets(ln, sizeof ln, fm)) nmods++;
        fclose(fm);
        snprintf(val, sizeof val, _("%d loaded modules"), nmods);
        hw_add_kv(_("Kernel modules"), val);
    }
}

static void hw_collect_summary(void)
{
    load_about_summary();
    power_refresh_devices();

    hw_add_section(_("System Overview"));
    hw_add_kv(_("Operating system"), about_os_ver[0] ? about_os_ver : "LOCachy");
    char hn[64] = "";
    hw_read_line("/etc/hostname", hn, sizeof hn);
    hw_add_kv(_("Hostname"), hn);

    struct utsname u;
    char kver[128], upbuf[64];
    if (hw_read_fmt(kver, sizeof kver, "%s/sys/kernel/osrelease", HW_PROC_ROOT) != 0 && uname(&u) == 0)
        snprintf(kver, sizeof kver, "%.80s (%.32s)", u.release, u.machine);
    hw_add_kv(_("Linux kernel"), kver);

    if (hw_read_fmt(upbuf, sizeof upbuf, "%s/uptime", HW_PROC_ROOT) == 0) {
        long secs = (long)atof(upbuf);
        char utxt[96];
        snprintf(utxt, sizeof utxt, _("%ldd %02ldh %02ldm"), secs / 86400, (secs % 86400) / 3600, (secs % 3600) / 60);
        hw_add_kv(_("Uptime"), utxt);
    }
    if (hw_read_fmt(upbuf, sizeof upbuf, "%s/loadavg", HW_PROC_ROOT) == 0) hw_add_kv(_("Load average"), upbuf);

    hw_add_section(_("Hardware Summary"));
    hw_add_kv(_("Computer"), about_hw_model[0] ? about_hw_model : _("Generic x86_64 system"));
    hw_add_kv(_("Processor"), about_cpu_brand);
    hw_add_kv(_("Memory"), about_mem_total);

    for (int i = 0; i < npower_devs; i++) {
        const struct bat_device *b = &power_devs[i];
        if (b->is_peripheral) continue;
        char k[64], v[160];
        if (b->is_offline_pack) snprintf(k, sizeof k, _("Spare pack (%.36s)"), b->model[0] ? b->model : b->pack_id);
        else snprintf(k, sizeof k, _("Battery %.36s"), b->name);
        if (b->health_pct > 0)
            snprintf(v, sizeof v, _("%d.%d%% (%s), health %.1f%% (%.1f / %.1f Wh)"),
                     b->capacity_decipct / 10, b->capacity_decipct % 10,
                     power_state_label(b->status), b->health_pct, b->energy_full_wh, b->energy_design_wh);
        else snprintf(v, sizeof v, "%d%% (%s)", b->capacity_pct, power_state_label(b->status));
        hw_add_kv(k, v);
    }
}

/* Static categories are cached until 'r', a language change, or reopening the
 * page. Summary, Processor, Memory & Slots, and live Sensors stay uncached so
 * live MHz, RAM/swap bars, and sensors always refresh. */
static int hw_static_category(int cat)
{
    return cat != HWCAT_SUMMARY && cat != HWCAT_CPU && cat != HWCAT_MEMORY && cat != HWCAT_SENSORS;
}

static int hw_live_category(int cat)
{
    return cat == HWCAT_SENSORS || cat == HWCAT_CPU || cat == HWCAT_MEMORY;
}

static void hw_populate_category(int cat)
{
    static void (*const collectors[NHWCATS])(void) = {
        hw_collect_summary, hw_collect_cpu, hw_collect_memory, hw_collect_storage, hw_collect_graphics,
        hw_collect_sensors, hw_collect_pci, hw_collect_usb, hw_collect_network, hw_collect_firmware,
    };
    struct hw_cat_cache *c = &hw_cache[cat];
    hw_rows = c->rows;
    hw_full_redraw = 1;
    if (c->valid) { nhw_rows = c->nrows; return; }
    hw_clear_rows();
    if (cat >= 0 && cat < NHWCATS) collectors[cat]();
    c->nrows = nhw_rows;
    c->valid = hw_static_category(cat);
}

/* 'r', reopening the page, or changing language: drop cached readings. */
static void hw_forget_readings(void)
{
    for (int i = 0; i < NHWCATS; i++) hw_cache[i].valid = 0;
    hw_pci_cached = 0;
    hw_full_redraw = 1;
}

static void hw_build_summary_clipboard(char *buf, size_t size)
{
    load_about_summary();
    power_refresh_devices();
    size_t p = (size_t)snprintf(buf, size,
        "System:    %s\nKernel:    %s\nModel:     %s\nProcessor: %s\nMemory:    %s\n",
        about_os_ver[0] ? about_os_ver : "LOCachy",
        about_kernel_ver[0] ? about_kernel_ver : "-",
        about_hw_model[0] ? about_hw_model : "-",
        about_cpu_brand[0] ? about_cpu_brand : "-",
        about_mem_total[0] ? about_mem_total : "-");
    for (int i = 0; i < npower_devs && p + 96 < size; i++) {
        const struct bat_device *b = &power_devs[i];
        if (b->is_peripheral) continue;
        p += (size_t)snprintf(buf + p, size - p,
            "Battery:   %s %d.%d%% (%s), health %.1f%% (%.1f / %.1f Wh)\n",
            b->name, b->capacity_decipct / 10, b->capacity_decipct % 10,
            b->status, b->health_pct > 0 ? b->health_pct : 0.0,
            b->energy_full_wh > 0 ? b->energy_full_wh : 0.0,
            b->energy_design_wh > 0 ? b->energy_design_wh : 0.0);
    }
}

static void copy_system_summary_action(void)
{
    char rep[2048];
    hw_build_summary_clipboard(rep, sizeof rep);
    hw_scpy(notice, sizeof notice, clipboard_set(0, rep, strlen(rep)) == 0 ?
            _("Copied system summary to clipboard.") : _("Clipboard service is not running."));
}

/* --- Interactive Hardware Information Browser UI --- */

static int hw_cat, hw_in_pane, hw_scroll, hw_sel_row, hw_pending;

static int hw_active_sensor_idx(void)
{
    return (hw_sel_row >= 0 && hw_sel_row < nhw_rows && hw_rows[hw_sel_row].sensor_idx >= 0)
           ? hw_rows[hw_sel_row].sensor_idx : 0;
}

static void hw_update_sensor_spark(void)
{
    if (hw_cat != HWCAT_SENSORS || nhw_sensors <= 0) return;
    const struct hw_sensor *s = &hw_sensors[hw_active_sensor_idx()];
    char id[120];
    snprintf(id, sizeof id, "%.47s:%.63s", s->chip, s->label);
    if (strcmp(id, hw_spark_key) != 0) {
        hw_scpy(hw_spark_key, sizeof hw_spark_key, id);
        hw_spark_n = 0;
    }
    if (hw_spark_n == HW_SPARK_LEN) {
        memmove(hw_spark, hw_spark + 1, (HW_SPARK_LEN - 1) * sizeof hw_spark[0]);
        hw_spark_n = HW_SPARK_LEN - 1;
    }
    hw_spark[hw_spark_n++] = s->val;
}

static int hw_sidebar_w(int cols)
{
    if (cols < 64) return 0;
    int w = 22;
    for (int i = 0; i < NHWCATS; i++) {
        int c = ui_cells(_(hwcat_names[i])) + 3;
        if (c > w) w = c;
    }
    return w > cols / 3 ? cols / 3 : w;
}

static int hw_spark_visible(int pw, int rows)
{
    return hw_cat == HWCAT_SENSORS && nhw_sensors > 0 && rows >= 22 && pw >= 30;
}

static uint32_t hw_value_color(enum theme_role role)
{
    switch (role) {
    case THEME_DIM:     return DIM;
    case THEME_ERROR:   return theme_rgb(role, POWER_LOW_COL);
    case THEME_WARNING: return theme_rgb(role, POWER_WARN_COL);
    case THEME_SUCCESS: return theme_rgb(role, POWER_GOOD_COL);
    default:            return FG;
    }
}

static void hwinfo_draw_row(int px, int pw, int key_w, int y, int idx)
{
    const struct hw_row *row = &hw_rows[idx];
    int sel = hw_in_pane && idx == hw_sel_row;
    uint32_t rbg = sel ? ACCENT : BG;
    screen_fill(px, y, pw, 1, rbg);
    if (row->kind == HWROW_SECTION) {
        screen_text(px, y, row->key, sel ? ON_ACCENT : ACCENT_TEXT, rbg);
    } else if (row->kind == HWROW_NOTE) {
        screen_text(px + 2, y, row->val, sel ? ON_ACCENT : DIM, rbg);
    } else {
        char kpad[96];
        ui_pad(kpad, sizeof kpad, row->key, key_w);
        screen_text(px + 2, y, kpad, sel ? ON_ACCENT : DIM, rbg);
        if (row->kind == HWROW_BAR) {
            char bar[32];
            int bw = 16, filled = (row->bar_pct * bw + 50) / 100;
            bar[0] = '[';
            for (int b = 0; b < bw; b++) bar[1 + b] = b < filled ? '#' : '-';
            bar[1 + bw] = ']';
            bar[2 + bw] = ' ';
            bar[3 + bw] = '\0';
            screen_text(px + 2 + key_w + 1, y, bar, sel ? ON_ACCENT : theme_rgb(THEME_ACCENT_TEXT, POWER_DIS_COL), rbg);
            screen_text(px + 2 + key_w + 1 + bw + 3, y, row->val, sel ? ON_ACCENT : FG, rbg);
        } else {
            screen_text(px + 2 + key_w + 1, y, row->val, sel ? ON_ACCENT : hw_value_color(row->value_role), rbg);
        }
    }
}

static void hwinfo_draw_spark(int px, int pw, int top)
{
    const struct hw_sensor *s = &hw_sensors[hw_active_sensor_idx()];
    int ch_rows = 5;
    uint32_t curve = theme_rgb(THEME_SUCCESS, POWER_CHG_COL);
    screen_fill(px, top, pw, ch_rows, SURFACE);

    double mn = hw_spark_n ? hw_spark[0] : s->val, mx = mn;
    for (int i = 1; i < hw_spark_n; i++) {
        if (hw_spark[i] < mn) mn = hw_spark[i];
        if (hw_spark[i] > mx) mx = hw_spark[i];
    }
    const char *unit = s->kind == 'T' ? "°C" : s->kind == 'F' ? "RPM" : s->kind == 'P' ? "W" : "V";
    char shdr[160];
    snprintf(shdr, sizeof shdr, _("Live curve: %.28s / %.36s = %.1f %s  (min %.1f, max %.1f %s)"),
             s->chip, s->label, s->val, unit, mn, mx, unit);
    screen_text(px + 1, top, shdr, ACCENT_TEXT, SURFACE);

    double lo = mn - (mx - mn) * 0.15 - 1.0, hi = mx + (mx - mn) * 0.15 + 1.0;
    if (s->kind != 'T' && lo < 0) lo = 0;
    if (hi <= lo + 0.5) hi = lo + 2.0;

    int cw = 0, ch = 0, top_px = 0, plot_cols = pw - 4;
    screen_cells(&cw, &ch, &top_px);
    if (plot_cols > HW_SPARK_LEN) plot_cols = HW_SPARK_LEN;
    if (hw_spark_n <= 0 || plot_cols <= 4) return;
    if (cw > 0 && ch > 0) {
        int gx0 = (px + 2) * cw, gy0 = top_px + (top + 1) * ch + 2;
        int gw = plot_cols * cw, gh = (ch_rows - 1) * ch - 4;
        if (gh < 6) gh = 6;
        int gy1 = gy0 + gh - 1, prev_y = -1;
        screen_fill_px(gx0, gy0 + gh / 2, gw, 1, theme_rgb(THEME_BORDER, POWER_GRID_COL));
        for (int dx = 0; dx < gw; dx++) {
            int idx = (dx * hw_spark_n) / gw;
            if (idx >= hw_spark_n) idx = hw_spark_n - 1;
            int y = gy1 - (int)(((hw_spark[idx] - lo) / (hi - lo)) * (gh - 1) + 0.5);
            px_vline_clamped(gx0 + dx, prev_y >= 0 ? prev_y : y, y, gy0, gy1, curve);
            prev_y = y;
        }
    } else {
        for (int c = 0; c < plot_cols && c < hw_spark_n; c++) {
            int si = hw_spark_n - 1 - (plot_cols - 1 - c);
            double v = hw_spark[si >= 0 ? si : 0];
            int rr = top + 1 + (ch_rows - 2) - (int)(((v - lo) / (hi - lo)) * (ch_rows - 2) + 0.5);
            if (rr >= top + 1 && rr < top + ch_rows) screen_text(px + 2 + c, rr, "*", curve, SURFACE);
        }
    }
}

static void hwinfo_draw(void)
{
    static int last_cat = -1, last_in_pane = -1, last_scroll = -1, last_sel = -1;
    static int last_cols = -1, last_rows = -1, last_nrows = -1;
    static char last_notice[sizeof notice];
    int cols = screen_cols(), rows = screen_rows();
    int sw = hw_sidebar_w(cols), px = sw > 0 ? sw + 2 : 2, pw = cols - px - 1;
    int spark = hw_spark_visible(pw, rows);
    int top = PAGE_TOP + (spark ? 6 : 0), avail = rows - 3 - top, key_w = pw >= 100 ? 28 : 22;

    if (hw_sel_row >= nhw_rows) hw_sel_row = nhw_rows > 0 ? nhw_rows - 1 : 0;
    if (hw_sel_row < hw_scroll) hw_scroll = hw_sel_row;
    if (hw_sel_row >= hw_scroll + avail) hw_scroll = hw_sel_row - avail + 1;
    if (hw_scroll > nhw_rows - avail) hw_scroll = nhw_rows - avail;
    if (hw_scroll < 0) hw_scroll = 0;

    if (!hw_full_redraw && !hw_pending && hw_cat != HWCAT_SENSORS &&
        hw_in_pane && last_in_pane && hw_cat == last_cat && hw_scroll == last_scroll &&
        cols == last_cols && rows == last_rows && nhw_rows == last_nrows &&
        strcmp(notice, last_notice) == 0) {
        if (last_sel >= hw_scroll && last_sel < hw_scroll + avail && last_sel < nhw_rows)
            hwinfo_draw_row(px, pw, key_w, top + (last_sel - hw_scroll), last_sel);
        if (hw_sel_row >= hw_scroll && hw_sel_row < hw_scroll + avail && hw_sel_row < nhw_rows &&
            hw_sel_row != last_sel)
            hwinfo_draw_row(px, pw, key_w, top + (hw_sel_row - hw_scroll), hw_sel_row);
        last_sel = hw_sel_row;
        screen_flush();
        return;
    }

    screen_fill(0, 0, cols, rows, BG);
    screen_bar(_("settings — Hardware Information"), NULL);
    if (sw > 0) {
        for (int c = 0; c < NHWCATS && PAGE_TOP + c < rows - 3; c++) {
            int on = (c == hw_cat);
            uint32_t bg = on ? (hw_in_pane ? SELECTION : ACCENT) : BG;
            screen_fill(0, PAGE_TOP + c, sw, 1, bg);
            screen_text(1, PAGE_TOP + c, _(hwcat_names[c]), on && !hw_in_pane ? ON_ACCENT : FG, bg);
        }
        screen_fill(sw, PAGE_TOP, 1, rows - 3 - PAGE_TOP, BORDER);
    }

    if (spark) hwinfo_draw_spark(px, pw, PAGE_TOP);
    for (int r = 0; r < avail && hw_scroll + r < nhw_rows; r++)
        hwinfo_draw_row(px, pw, key_w, top + r, hw_scroll + r);

    /* TRANSLATORS: Tab, r, Ctrl+C and Esc are key names; keep them. */
    screen_text(2, rows - 3, cols < 70 ? _("Up/Down: move  Tab: pane  r: refresh  Ctrl+C: copy  Esc: back") :
                _("Up/Down: select   Tab / Left / Right: switch pane   r: refresh   Ctrl+C: copy page   Esc: back"),
                DIM, BG);
    screen_text(2, rows - 2, _(notice), ACCENT_TEXT, BG);
    ui_hits_clear();
    settings_back_button(rows - 1);
    hw_full_redraw = 0;
    last_cat = hw_cat; last_in_pane = hw_in_pane; last_scroll = hw_scroll; last_sel = hw_sel_row;
    last_cols = cols; last_rows = rows; last_nrows = nhw_rows;
    snprintf(last_notice, sizeof last_notice, "%s", notice);
    screen_flush();
}

static void hw_copy_current_page(void)
{
    char buf[16384];
    size_t pos = (size_t)snprintf(buf, sizeof buf, "=== %s ===\n", _(hwcat_names[hw_cat]));
    for (int i = 0; i < nhw_rows && pos + 200 < sizeof buf; i++) {
        const struct hw_row *r = &hw_rows[i];
        if (r->kind == HWROW_SECTION) pos += (size_t)snprintf(buf + pos, sizeof buf - pos, "\n[%s]\n", r->key);
        else if (r->kind == HWROW_NOTE) pos += (size_t)snprintf(buf + pos, sizeof buf - pos, "  %s\n", r->val);
        else pos += (size_t)snprintf(buf + pos, sizeof buf - pos, "  %-28s %s\n", r->key, r->val);
    }
    if (clipboard_set(0, buf, pos) == 0)
        snprintf(notice, sizeof notice, _("Copied %s to clipboard."), _(hwcat_names[hw_cat]));
    else hw_scpy(notice, sizeof notice, _("Clipboard service is not running."));
}

/* Unread static categories wait for keys to settle (the idle tick, pane entry,
 * or copy), so holding Up/Down skips over heavy probes until it stops. */
static void hw_settle(void)
{
    if (!hw_pending) return;
    hw_pending = 0;
    hw_populate_category(hw_cat);
    hw_update_sensor_spark();
}

static void hw_go_category(int cat)
{
    hw_cat = cat;
    hw_scroll = hw_sel_row = 0;
    hw_pending = hw_static_category(cat) && !hw_cache[cat].valid;
    if (hw_pending) {
        hw_rows = hw_cache[cat].rows;
        nhw_rows = 0;
        hw_full_redraw = 1;
    } else {
        hw_populate_category(cat);
        hw_update_sensor_spark();
    }
}

static int hw_clamp(int v, int hi) { return v < 0 ? 0 : (v > hi ? hi : v); }

static void hwinfo_page(void)
{
    hw_cat = HWCAT_SUMMARY;
    hw_in_pane = hw_scroll = hw_sel_row = hw_spark_n = hw_pending = 0;
    hw_spark_key[0] = notice[0] = '\0';
    hw_forget_readings();
    hw_populate_category(hw_cat);
    hwinfo_draw();

    for (;;) {
        int timeout_ms = hw_pending ? 150 : hw_live_category(hw_cat) ? 1000 : 5000;
        int key = key_poll_timeout(-1, timeout_ms);
        if (key == 0 || key == K_SHOWN || key == K_REPAINT) {
            if (key != K_REPAINT) {
                if (hw_pending) hw_settle();
                else if (hw_live_category(hw_cat)) { hw_populate_category(hw_cat); hw_update_sensor_spark(); }
            }
            hw_full_redraw = 1;
            hwinfo_draw();
            continue;
        }
        if (key == K_POINTER) {
            const struct pointer_event *ev = pointer_last();
            if (settings_back_clicked(ev)) { notice[0] = '\0'; return; }
            int cols = screen_cols(), rows = screen_rows(), sw = hw_sidebar_w(cols);
            int px = sw > 0 ? sw + 2 : 2;
            int top = PAGE_TOP + (hw_spark_visible(cols - px - 1, rows) ? 6 : 0);
            int on_side = sw > 0 && ev->col < sw;
            if (ev->row < PAGE_TOP || ev->row >= rows - 3 || (!on_side && ev->col < px)) continue;
            if (ev->wheel) {
                if (on_side) {
                    int nc = hw_clamp(hw_cat - ev->wheel, NHWCATS - 1);
                    if (nc != hw_cat) hw_go_category(nc);
                } else {
                    if (hw_pending) hw_settle();
                    if (ev->row < top || !nhw_rows) continue;
                    hw_in_pane = 1;
                    hw_sel_row = hw_clamp(hw_sel_row - ev->wheel * 2, nhw_rows - 1);
                    hw_update_sensor_spark();
                }
                hwinfo_draw();
            } else if (ev->button == BTN_LEFT && ev->pressed) {
                if (on_side) {
                    int c = ev->row - PAGE_TOP;
                    if (c >= 0 && c < NHWCATS) {
                        hw_go_category(c); hw_in_pane = 1; hw_settle(); hwinfo_draw();
                    }
                } else {
                    if (hw_pending) hw_settle();
                    int r = ev->row - top;
                    if (r >= 0 && hw_scroll + r < nhw_rows) {
                        hw_in_pane = 1; hw_sel_row = hw_scroll + r; hw_update_sensor_spark(); hwinfo_draw();
                    }
                }
            }
            continue;
        }
        int mods = keys_modifiers(), act = key_list_action(key, mods);
        if ((act == ACT_CANCEL && !hw_in_pane) || close_read(key)) {
            if (!closing) notice[0] = '\0';
            return;
        }
        if (act == ACT_CANCEL) { hw_in_pane = 0; hwinfo_draw(); continue; }
        if (act == ACT_HELP) {
            help_screen();
            if (closing) return;
            hw_full_redraw = 1;
            hwinfo_draw();
            continue;
        }
        if (act == ACT_COPY) { hw_settle(); hw_copy_current_page(); hwinfo_draw(); continue; }
        if (act == ACT_NEXT_FIELD || act == ACT_PREV_FIELD) key = '\t';
        else if (act != ACT_NONE || (key >= ' ' && key < 0x7F && (mods & (KEYS_ALT | KEYS_META)))) continue;

        if (key == '\t') { hw_in_pane = !hw_in_pane; if (hw_in_pane) hw_settle(); }
        else if (!hw_in_pane && (key == K_RIGHT || key == '\n')) { hw_in_pane = 1; hw_settle(); }
        else if (hw_in_pane && key == K_LEFT) hw_in_pane = 0;
        else if (!hw_in_pane && (key == K_UP || key == K_DOWN)) {
            int nc = hw_clamp(hw_cat + (key == K_UP ? -1 : 1), NHWCATS - 1);
            if (nc == hw_cat) continue;
            hw_go_category(nc);
        } else if (hw_in_pane && (key == K_UP || key == K_DOWN || key == K_PGUP || key == K_PGDN ||
                                  key == K_BOL || key == K_EOL)) {
            int step = screen_rows() - 8;
            if (step < 4) step = 4;
            int maxr = nhw_rows > 0 ? nhw_rows - 1 : 0;
            int next = key == K_BOL ? 0 : key == K_EOL ? maxr :
                       hw_clamp(hw_sel_row + (key == K_UP ? -1 : key == K_DOWN ? 1 :
                                              key == K_PGUP ? -step : step), maxr);
            if (next == hw_sel_row) continue;
            hw_sel_row = next;
            hw_update_sensor_spark();
        } else if (key == 'r' || key == 'R') {
            hw_forget_readings();
            hw_pending = 0;
            hw_populate_category(hw_cat);
            hw_update_sensor_spark();
            hw_scpy(notice, sizeof notice, _("Hardware readings refreshed."));
        } else {
            continue;
        }
        hwinfo_draw();
    }
}
