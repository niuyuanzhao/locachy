/* About This System summary & Hardware Information browser (included by settings.c).
 * Uses smartctl -j, dmidecode, lspci, lsusb, sensors -j, ld.so --help + /proc & /sys. */

#include <stdarg.h>
#include <sys/utsname.h>
#ifdef __linux__
#include <sched.h>
#include <sys/mount.h>
#endif
#include "ui-app.h"

#ifndef HW_PROC_ROOT
#define HW_PROC_ROOT "/proc"
#endif
#ifndef HW_SYS_ROOT
#define HW_SYS_ROOT "/sys"
#endif
#ifndef HW_OS_RELEASE
#define HW_OS_RELEASE "/etc/os-release"
#endif
#ifndef HW_SOURCE_COMMIT
#define HW_SOURCE_COMMIT "/usr/local/lib/locachy/source-commit"
#endif
#ifndef HW_NETNS_LOCACHY
#define HW_NETNS_LOCACHY "/run/netns/locachy-net"
#endif
#ifndef HW_LD_SO
#if defined(__aarch64__)
#define HW_LD_SO "/usr/lib/ld-linux-aarch64.so.1"
#else
#define HW_LD_SO "/usr/lib/ld-linux-x86-64.so.2"
#endif
#endif
#define HW_DEVICETREE "firmware/devicetree/base" /* in HW_SYS_ROOT: a board described by a device tree, not DMI */
#define HW_SMARTCTL  "/usr/bin/smartctl"
#define HW_DMIDECODE "/usr/bin/dmidecode"
#define HW_LSPCI     "/usr/bin/lspci"
#define HW_LSUSB     "/usr/bin/lsusb"
#define HW_SENSORS   "/usr/bin/sensors"

enum {
    HWCAT_SUMMARY, HWCAT_CPU, HWCAT_MEMORY, HWCAT_STORAGE, HWCAT_GRAPHICS,
    HWCAT_SENSORS, HWCAT_PCI, HWCAT_USB, HWCAT_NETWORK, HWCAT_FIRMWARE, NHWCATS
};
#define HW_MAX_ROWS    384
#define HW_MAX_SENSORS 192
#define HW_SPARK_LEN   120
enum { HWROW_SECTION = 1, HWROW_KV = 2, HWROW_NOTE = 3, HWROW_BAR = 4, HWROW_SENSOR = 5 };
enum { HW_BTN_BACK = 1, HW_BTN_COPY = 2, HW_BTN_REFRESH = 3 };

struct hw_row { int kind, bar_pct, sensor_idx; char key[72], val[160]; enum theme_role value_role; };
enum hw_sensor_kind { HW_TEMP, HW_FAN, HW_POWER, HW_VOLTAGE };
static const struct { const char *prefix, *unit, *format; enum theme_role role; } hw_sensor_types[] = {
    [HW_TEMP] = { "temp", "°C", "%.1f °C", THEME_FG },
    [HW_FAN] = { "fan", "RPM", "%.0f RPM", THEME_FG },
    [HW_POWER] = { "power", "W", "%.2f W", THEME_SUCCESS },
    [HW_VOLTAGE] = { "in", "V", "%.3f V", THEME_FG },
};
struct hw_sensor { char chip[48], label[64]; enum hw_sensor_kind kind; double val, crit_v; int has_crit; };
struct hw_cat_cache { struct hw_row rows[HW_MAX_ROWS]; int nrows, valid; };

static struct hw_cat_cache hw_cache[NHWCATS];
static struct hw_row *hw_rows = hw_cache[0].rows;
static int nhw_rows, nhw_sensors, hw_spark_n, hw_pending;
static struct hw_sensor hw_sensors[HW_MAX_SENSORS];
static double hw_spark[HW_SPARK_LEN];
static char hw_spark_key[120];
static char about_hw_model[128], about_cpu_brand[128], about_mem_total[64], about_kernel_ver[96], about_os_ver[96];
static struct ui_app hw_ui;

/* --- Hardware report rows and upstream readers --- */

__attribute__((format(printf, 4, 5)))
static struct hw_row *hw_push(int kind, const char *key, enum theme_role role, const char *fmt, ...)
{
    if (nhw_rows >= HW_MAX_ROWS) return NULL;
    struct hw_row *r = &hw_rows[nhw_rows];
    *r = (struct hw_row){ .kind = kind, .value_role = role, .sensor_idx = -1 };
    if (fmt) {
        va_list ap; va_start(ap, fmt); vsnprintf(r->val, sizeof r->val, fmt, ap); va_end(ap);
    }
    if (!r->val[0] && (kind == HWROW_KV || kind == HWROW_NOTE)) return NULL;
    base_copy_z(r->key, sizeof r->key, key);
    nhw_rows++;
    return r;
}

static void hw_read_link_basename(const char *root, const char *node, const char *attr, char *out, size_t size)
{
    char path[1024], buf[512];
    snprintf(path, sizeof path, "%s/%.255s/%s", root, node, attr);
    out[0] = '\0';
    ssize_t n = readlink(path, buf, sizeof buf - 1);
    if (n <= 0) return;
    buf[n] = '\0';
    base_copy_z(out, size, base_path_name(buf));
}

/* The caller owns the captured output. SMART also uses nonzero exit bits;
 * collectors that require a clean exit pass NULL for exit_status. */
static char *hw_tool_capture(char *const argv[], size_t cap, const char **missing, int *exit_status)
{
    if (exit_status) *exit_status = -1;
    if (access(argv[0], X_OK) != 0) return NULL;
    *missing = NULL;
    char *buf = malloc(cap);
    if (!buf) return NULL;
    int rc = settings_run(argv, NULL, buf, cap, NULL, 0, exit_status ? 5000 : 3000, RUN_MERGED);
    if (exit_status) *exit_status = rc;
    if (!rc || (exit_status && rc > 0)) return buf;
    free(buf);
    return NULL;
}

struct hw_kv_field { const char *key; char *dst; size_t sz; };
struct hw_cpuinfo {
    char vendor[64], model[128], fam[32], mod_id[32], step[32], ucode[32], flags[4096];
    int logical, phys_cores;
};

static void hw_scan_kv(const char *path, const struct hw_kv_field *map, size_t nmap,
                       const char *count_key, int *count_out, const char *int_key, int *int_out)
{
    FILE *f = fopen(path, "r");
    char line[4096];
    while (f && fgets(line, sizeof line, f)) {
        char *c = strchr(line, ':');
        if (!c) continue;
        *c++ = '\0'; c += strspn(c, " \t"); c[strcspn(c, "\r\n")] = '\0';
        size_t kl = strlen(line);
        while (kl > 0 && (line[kl - 1] == ' ' || line[kl - 1] == '\t')) line[--kl] = '\0';
        if (count_key && !strcmp(line, count_key)) (*count_out)++;
        else if (int_key && int_out && !*int_out && !strcmp(line, int_key)) *int_out = atoi(c);
        else for (size_t i = 0; i < nmap; i++)
            if (!map[i].dst[0] && !strcmp(line, map[i].key)) { base_copy_z(map[i].dst, map[i].sz, c); break; }
    }
    if (f) fclose(f);
}

static void hw_read_cpuinfo(struct hw_cpuinfo *out)
{
    memset(out, 0, sizeof *out);
    char path[256]; snprintf(path, sizeof path, "%s/cpuinfo", HW_PROC_ROOT);
    struct hw_kv_field cmap[] = {
        { "vendor_id", out->vendor, sizeof out->vendor }, { "model name", out->model, sizeof out->model },
        { "cpu family", out->fam, sizeof out->fam }, { "model", out->mod_id, sizeof out->mod_id },
        { "stepping", out->step, sizeof out->step }, { "microcode", out->ucode, sizeof out->ucode },
        { "flags", out->flags, sizeof out->flags },
        /* ARM64 has none of the above, and these in their place. */
        { "CPU implementer", out->vendor, sizeof out->vendor }, { "CPU variant", out->fam, sizeof out->fam },
        { "CPU part", out->mod_id, sizeof out->mod_id }, { "CPU revision", out->step, sizeof out->step },
        { "Features", out->flags, sizeof out->flags },
    };
    hw_scan_kv(path, cmap, sizeof cmap / sizeof cmap[0], "processor", &out->logical, "cpu cores", &out->phys_cores);
    struct utsname u;
    if (!out->model[0] && !strncmp(out->vendor, "0x", 2) && /* ARM64: a number, and no name of the CPU */
        base_read_attr(HW_SYS_ROOT, HW_DEVICETREE, "model", out->model, sizeof out->model) != 0 && uname(&u) == 0)
        base_copy_z(out->model, sizeof out->model, u.machine);
    if (!out->model[0]) return;
    static const char *const drop[] = { "(R)", "(TM)", "(tm)", " CPU" };
    for (size_t i = 0; i < sizeof drop / sizeof drop[0]; i++)
        for (char *p; (p = strstr(out->model, drop[i])) != NULL;)
            memmove(p, p + strlen(drop[i]), strlen(p + strlen(drop[i])) + 1);
    char *w = out->model;
    for (const char *r = out->model, *prev = NULL; *r; r++) {
        int sp = (*r == ' ' || *r == '\t');
        if (!sp || (prev && *prev != ' ' && *prev != '\t')) *w++ = sp ? ' ' : *r;
        prev = r;
    }
    if (w > out->model && w[-1] == ' ') w--;
    *w = '\0';
}

static void load_about_summary(void)
{
    char dmi[5][64], pretty[64] = "", commit[64];
    static const char *const df[5] = { "sys_vendor", "product_name", "product_version", "product_family", "bios_version" };
    for (size_t i = 0; i < sizeof df / sizeof *df; i++) {
        base_read_attr(HW_SYS_ROOT, "class/dmi/id", df[i], dmi[i], sizeof dmi[i]);
        if (!base_dmi_meaningful(dmi[i])) dmi[i][0] = '\0';
    }
    const char *maker = dmi[0], *name = NULL;
    if (!strpbrk(dmi[1], " \t") && dmi[1][strcspn(dmi[1], "0123456789")])
        for (int i = 2; i < 4 && !name; i++) if (strpbrk(dmi[i], " \t")) name = dmi[i];
    about_hw_model[0] = '\0';
    if (name) snprintf(about_hw_model, sizeof about_hw_model, "%.28s%s%.48s (%.24s)", maker, maker[0] ? " " : "", name, dmi[1]);
    else if (dmi[1][0]) snprintf(about_hw_model, sizeof about_hw_model, "%.32s%s%.56s", maker, maker[0] ? " " : "", dmi[1]);
    if (!about_hw_model[0]) base_read_attr(HW_SYS_ROOT, HW_DEVICETREE, "model", about_hw_model, sizeof about_hw_model);
    if (dmi[4][0] && strlen(about_hw_model) + strlen(dmi[4]) + 10 < sizeof about_hw_model)
        base_append(about_hw_model, sizeof about_hw_model, ", ", "BIOS %s", dmi[4]);

    if (base_read_attr(HW_PROC_ROOT, NULL, "sys/kernel/osrelease", about_kernel_ver, sizeof about_kernel_ver) != 0) {
        struct utsname u; if (uname(&u) == 0) base_copy_z(about_kernel_ver, sizeof about_kernel_ver, u.release);
    }
    struct hw_cpuinfo ci; hw_read_cpuinfo(&ci);
    base_copy_z(about_cpu_brand, sizeof about_cpu_brand, ci.model);
    char *strip[2] = { about_kernel_ver, about_cpu_brand }, *p;
    for (int i = 0; i < 2; i++) {
        if ((p = strstr(strip[i], "x86-64")) != NULL) *p = '\0';
        if ((p = strstr(strip[i], "znver")) != NULL) *p = '\0';
    }
    if (about_cpu_brand[0] && ci.logical > 0 && strlen(about_cpu_brand) + 16 < sizeof about_cpu_brand)
        base_append(about_cpu_brand, sizeof about_cpu_brand, "", " (%d threads)", ci.logical);

    char mpath[256], mraw[32] = "";
    snprintf(mpath, sizeof mpath, "%s/meminfo", HW_PROC_ROOT);
    struct hw_kv_field mf = { "MemTotal", mraw, sizeof mraw };
    hw_scan_kv(mpath, &mf, 1, NULL, NULL, NULL, NULL);
    unsigned long long mtotal = strtoull(mraw, NULL, 10) * 1024ULL;
    about_mem_total[0] = '\0';
    if (mtotal > 0) snprintf(about_mem_total, sizeof about_mem_total, "%.1f GiB", (double)mtotal / (double)(1ULL << 30));

    struct conf_field os = { "PRETTY_NAME", pretty, sizeof pretty, 0 };
    conf_read_fields(HW_OS_RELEASE, &os, 1);
    const char *pv = pretty[0] ? pretty : "LOCachy";
    if (base_read_attr("", NULL, HW_SOURCE_COMMIT, commit, sizeof commit) == 0 && strlen(commit) >= 7)
        snprintf(about_os_ver, sizeof about_os_ver, "%.64s (%.7s)", pv, commit);
    else base_copy_z(about_os_ver, sizeof about_os_ver, pv);
}




/* --- 4. PCI, Graphics & USB via lspci / lsusb --- */

static void hw_scan_lspci(int gpus_only)
{
    const char *missing = _("lspci (pciutils) is not installed.");
    char *buf = hw_tool_capture((char *const[]){ HW_LSPCI, "-Dmm", NULL }, 65536, &missing, NULL);
    int count = 0;
    for (char *rest = buf, *p; rest && *rest && (p = strsep(&rest, "\n"));) {
        size_t bl = strcspn(p, " \t");
        char bdf[24], fld[3][96] = { "", "", "" };
        if (bl > 0 && bl < sizeof bdf) {
            memcpy(bdf, p, bl); bdf[bl] = '\0';
            const char *q = p + bl; int ok = 1;
            for (int f = 0; f < 3; f++) {
                if (!(q = strchr(q, '"'))) { ok = f > 0; break; }
                q++; size_t o = 0;
                while (*q && *q != '"') { if (*q == '\\' && q[1]) q++; if (o + 1 < sizeof fld[0]) fld[f][o++] = *q; q++; }
                fld[f][o] = '\0'; if (*q == '"') q++;
            }
            if (ok && (!gpus_only || strstr(fld[0], "VGA") || strstr(fld[0], "3D") || strstr(fld[0], "Display"))) {
                static const char *const tails[] = {
                    " Semiconductor Co., Ltd.", " Electronics Co., Ltd.", " Technology Co., Ltd.",
                    " Co., Ltd.", " Co., Ltd", ", Inc.", " Inc.", " Corporation", " Corp.", " Ltd.",
                };
                for (size_t ti = 0; ti < sizeof tails / sizeof tails[0]; ti++) {
                    char *tp = strstr(fld[1], tails[ti]);
                    if (tp) *tp = '\0';
                }
                char k[72], v[160], drv[48], sp[32], wd[16], sub[64];
                snprintf(sub, sizeof sub, "bus/pci/devices/%s", bdf);
                hw_read_link_basename(HW_SYS_ROOT, sub, "driver", drv, sizeof drv);
                if (gpus_only) {
                    snprintf(k, sizeof k, "GPU %d (%.23s)", count++, bdf);
                    snprintf(v, sizeof v, "%.48s %.64s%s%.24s%s", fld[1], fld[2][0] ? fld[2] : _("Display controller"),
                             drv[0] ? "  [driver: " : "", drv, drv[0] ? "]" : "");
                } else {
                    if (count++ == 0) hw_push(HWROW_SECTION, _("PCI & PCIe Devices"), 0, NULL);
                    const char *sbdf = !strncmp(bdf, "0000:", 5) ? bdf + 5 : bdf;
                    base_read_attr(HW_SYS_ROOT, sub, "current_link_speed", sp, sizeof sp);
                    base_read_attr(HW_SYS_ROOT, sub, "current_link_width", wd, sizeof wd);
                    snprintf(k, sizeof k, "%.23s  %.22s", sbdf, fld[0][0] ? fld[0] : "PCI device");
                    snprintf(v, sizeof v, "%.36s%s%.56s", fld[1], (fld[1][0] && fld[2][0]) ? " " : "", fld[2]);
                    if (drv[0]) base_append(v, sizeof v, "", " [%.18s]", drv);
                    if (sp[0] && !strstr(sp, "Unknown") && wd[0] && atoi(wd) > 0) {
                        char *pcie = strstr(sp, " PCIe"); if (pcie) *pcie = '\0';
                        base_append(v, sizeof v, "", " (%.12s x%.4s)", sp, wd);
                    }
                }
                hw_push(HWROW_KV, k, THEME_FG, "%s", v);
            }
        }
    }
    free(buf);
    if (!count && gpus_only) {
        /* Display controllers outside PCI, such as a SoC's own. */
        char dir[128]; snprintf(dir, sizeof dir, "%s/class/drm", HW_SYS_ROOT);
        DIR *d = opendir(dir);
        for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
            if (strncmp(e->d_name, "card", 4) != 0 || !isdigit((unsigned char)e->d_name[4]) || strchr(e->d_name, '-')) continue;
            char drv[48], type[80];
            hw_read_link_basename(dir, e->d_name, "device/driver", drv, sizeof drv);
            base_read_attr(dir, e->d_name, "device/of_node/compatible", type, sizeof type); /* its first string */
            count += (drv[0] && type[0] ? hw_push(HWROW_KV, e->d_name, THEME_FG, "%s (%s)", drv, type) :
                                          hw_push(HWROW_KV, e->d_name, THEME_FG, "%s", drv[0] ? drv : type)) != NULL;
        }
        if (d) closedir(d);
    }
    if (!count) {
        if (!gpus_only) hw_push(HWROW_SECTION, _("PCI Devices"), 0, NULL);
        hw_push(HWROW_NOTE, "", 0, "%s", missing ? missing : gpus_only ?
                _("No display controller reported.") : _("No PCI devices reported by lspci."));
    }
}



/* --- 6. Network Adapters (both locachy-net and host netns) --- */

static void hw_walk_net_sysfs(const char *dir, const char *ns, FILE *out)
{
    DIR *d = opendir(dir);
    for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
        const char *ifn = e->d_name;
        if (ifn[0] == '.' || !strcmp(ifn, "lo")) continue;
        char st[32], mac[48], drv[48];
        base_read_attr(dir, ifn, "operstate", st, sizeof st);
        base_read_attr(dir, ifn, "address", mac, sizeof mac);
        long long mbps = 0, rx = 0, tx = 0;
        base_read_attr_ll(dir, ifn, "speed", &mbps);
        base_read_attr_ll(dir, ifn, "statistics/rx_bytes", &rx);
        base_read_attr_ll(dir, ifn, "statistics/tx_bytes", &tx);
        hw_read_link_basename(dir, ifn, "device/driver", drv, sizeof drv);
        fprintf(out, "%s\t%s\t%s\t%s\t%lld\t%s\t%lld\t%lld\n", ifn, ns, st[0] ? st : "unknown",
                mac[0] ? mac : "-", mbps > 0 ? mbps : -1LL, drv[0] ? drv : "-", rx, tx);
    }
    if (d) closedir(d);
}



static void hw_collect_summary(int copy)
{
    if (copy == 2) {
        if (!about_os_ver[0]) load_about_summary();
        char line[128];
        if (about_os_ver[0] && about_kernel_ver[0])
            snprintf(line, sizeof line, _("System: %.52s, Linux %.44s"), about_os_ver, about_kernel_ver);
        else snprintf(line, sizeof line, _("System: %.96s"), about_os_ver[0] ? about_os_ver : about_kernel_ver);
        if (about_os_ver[0] || about_kernel_ver[0]) add_entry(E_NOTE, line);
        if (about_hw_model[0]) { snprintf(line, sizeof line, _("Model: %.104s"), about_hw_model); add_entry(E_NOTE, line); }
        if (about_cpu_brand[0] && about_mem_total[0])
            snprintf(line, sizeof line, _("Hardware: %.76s, %.24s RAM"), about_cpu_brand, about_mem_total);
        else snprintf(line, sizeof line, _("Hardware: %.96s"), about_cpu_brand[0] ? about_cpu_brand : about_mem_total);
        if (about_cpu_brand[0] || about_mem_total[0]) add_entry(E_NOTE, line);
        return;
    }
    load_about_summary(); power_refresh_devices();
    char rep[2048];
    size_t p = 0;
    if (copy) p = (size_t)snprintf(rep, sizeof rep, "System:    %.96s\nKernel:    %.96s\nModel:     %.120s\nProcessor: %.120s\nMemory:    %.64s\n",
        about_os_ver[0] ? about_os_ver : "LOCachy", about_kernel_ver[0] ? about_kernel_ver : "-",
        about_hw_model[0] ? about_hw_model : "-", about_cpu_brand[0] ? about_cpu_brand : "-", about_mem_total[0] ? about_mem_total : "-");
    else {
        hw_push(HWROW_SECTION, _("System Overview"), 0, NULL);
        hw_push(HWROW_KV, _("Operating system"), THEME_FG, "%s", about_os_ver[0] ? about_os_ver : "LOCachy");
        char hn[64] = "", kver[128], upbuf[64];
        base_read_attr("/etc", NULL, "hostname", hn, sizeof hn); hw_push(HWROW_KV, _("Hostname"), THEME_FG, "%s", hn);
        struct utsname u;
        if (base_read_attr(HW_PROC_ROOT, NULL, "sys/kernel/osrelease", kver, sizeof kver) < 0 && uname(&u) == 0)
            snprintf(kver, sizeof kver, "%.80s (%.32s)", u.release, u.machine);
        hw_push(HWROW_KV, _("Linux kernel"), THEME_FG, "%s", kver);
        if (base_read_attr(HW_PROC_ROOT, NULL, "uptime", upbuf, sizeof upbuf) == 0) {
            long s = (long)atof(upbuf);
            hw_push(HWROW_KV, _("Uptime"), THEME_FG, _("%ldd %02ldh %02ldm"), s / 86400, (s % 86400) / 3600, (s % 3600) / 60);
        }
        if (base_read_attr(HW_PROC_ROOT, NULL, "loadavg", upbuf, sizeof upbuf) == 0) hw_push(HWROW_KV, _("Load average"), THEME_FG, "%s", upbuf);

        hw_push(HWROW_SECTION, _("Hardware Summary"), 0, NULL);
        hw_push(HWROW_KV, _("Computer"), THEME_FG, "%s", about_hw_model[0] ? about_hw_model : _("Generic Linux system"));
        hw_push(HWROW_KV, _("Processor"), THEME_FG, "%s", about_cpu_brand); hw_push(HWROW_KV, _("Memory"), THEME_FG, "%s", about_mem_total);
    }
    for (int i = 0; i < npower_devs; i++) {
        const struct bat_device *b = &power_devs[i];
        if (b->is_peripheral) continue;
        if (copy) {
            if (p + 96 >= sizeof rep) break;
            p += (size_t)snprintf(rep + p, sizeof rep - p, "Battery:   %.32s %d.%d%% (%.16s), health %.1f%% (%.1f / %.1f Wh)\n",
                b->name, b->capacity_decipct / 10, b->capacity_decipct % 10, b->status,
                b->health_pct > 0 ? b->health_pct : 0.0, b->energy_full_wh > 0 ? b->energy_full_wh : 0.0,
                b->energy_design_wh > 0 ? b->energy_design_wh : 0.0);
            continue;
        }
        char k[64];
        snprintf(k, sizeof k, b->is_offline_pack ? _("Spare pack (%.36s)") : _("Battery %.36s"),
                 b->is_offline_pack ? (b->model[0] ? b->model : b->pack_id) : b->name);
        const char *state = power_state_label(b->status);
        if (b->health_pct > 0)
            hw_push(HWROW_KV, k, THEME_FG, _("%d.%d%% (%s), health %.1f%% (%.1f / %.1f Wh)"), b->capacity_decipct / 10, b->capacity_decipct % 10, state, b->health_pct, b->energy_full_wh, b->energy_design_wh);
        else hw_push(HWROW_KV, k, THEME_FG, "%d%% (%s)", b->capacity_pct, state);
    }
    if (copy) settings_copy_clipboard(rep, p, _("Copied system summary to clipboard."));
}

/* --- Category cache, clipboard & ui_app shell (base/ui-app.c) --- */


static const struct {
    const char *title;
    enum { HW_ON_OPEN, HW_LIVE, HW_CACHED } refresh;
} hw_categories[NHWCATS] = {
    [HWCAT_SUMMARY] = { N_("Summary"), HW_ON_OPEN },
    [HWCAT_CPU] = { N_("Processor"), HW_LIVE },
    [HWCAT_MEMORY] = { N_("Memory & Slots"), HW_LIVE },
    [HWCAT_STORAGE] = { N_("Storage & SMART"), HW_CACHED },
    [HWCAT_GRAPHICS] = { N_("Graphics & Displays"), HW_CACHED },
    [HWCAT_SENSORS] = { N_("Sensors (Live)"), HW_LIVE },
    [HWCAT_PCI] = { N_("PCI & PCIe Bus"), HW_CACHED },
    [HWCAT_USB] = { N_("USB Devices"), HW_CACHED },
    [HWCAT_NETWORK] = { N_("Network Adapters"), HW_CACHED },
    [HWCAT_FIRMWARE] = { N_("Firmware & DMI"), HW_CACHED },
};

static void hw_populate_category(int cat)
{
    if (cat < 0) { for (int i = 0; i < NHWCATS; i++) hw_cache[i].valid = 0; return; }
    struct hw_cat_cache *c = &hw_cache[cat]; hw_rows = c->rows;
    nhw_rows = c->valid ? c->nrows : 0;
    if (c->valid) return;
    switch (cat) {
    case HWCAT_SUMMARY: hw_collect_summary(0); break;
    case HWCAT_CPU: {
        struct hw_cpuinfo ci; hw_read_cpuinfo(&ci);
        hw_push(HWROW_SECTION, _("Processor Identification"), 0, NULL);
        hw_push(HWROW_KV, _("Model"), THEME_FG, "%s", ci.model[0] ? ci.model : _("Unknown")); hw_push(HWROW_KV, _("Vendor"), THEME_FG, "%s", ci.vendor);
        if (ci.fam[0] || ci.mod_id[0])
            hw_push(HWROW_KV, _("Signature"), THEME_FG, _("Family %s, Model %s, Stepping %s"), ci.fam[0] ? ci.fam : "?", ci.mod_id[0] ? ci.mod_id : "?", ci.step[0] ? ci.step : "?");
        hw_push(HWROW_KV, _("Microcode"), THEME_FG, "%s", ci.ucode);
        if (ci.phys_cores > 0) hw_push(HWROW_KV, _("Topology"), THEME_FG, _("%d physical cores, %d hardware threads"), ci.phys_cores, ci.logical);
        else if (ci.logical > 0) hw_push(HWROW_KV, _("Topology"), THEME_FG, _("%d hardware threads"), ci.logical);

        if (ci.flags[0]) {
    #if defined(__aarch64__)
            struct utsname u;
            hw_push(HWROW_KV, _("Architecture"), THEME_SUCCESS, "%s", uname(&u) == 0 ? u.machine : "aarch64");
            static const char *const notable[] = {
                "asimd", "aes", "pmull", "sha1", "sha2", "sha3", "sha512", "crc32", "atomics", "fphp",
                "asimdhp", "asimddp", "sve", "sve2", "paca", "bti", "rng", "mte"
            };
    #else
            static char isa[32]; static int isa_asked;
            if (!isa_asked && (isa_asked = 1) && access(HW_LD_SO, X_OK) == 0) {
                char buf[8192];
                settings_capture(buf, sizeof buf, (char *const[]){ HW_LD_SO, "--help", NULL });
                const char *s = strstr(buf, "glibc-hwcaps directories");
                if (s) {
                    base_copy_z(isa, sizeof isa, "x86-64 (baseline)");
                    for (s = strchr(s, '\n'); s && s[1] == ' '; s = strchr(s + 1, '\n')) {
                        const char *nm = s + 1 + strspn(s + 1, " "); size_t len = strcspn(nm, " \n");
                        if (!strncmp(nm + len, " (supported", 11) && len < sizeof isa) { snprintf(isa, sizeof isa, "%.*s", (int)len, nm); break; }
                    }
                }
            }
            hw_push(HWROW_KV, _("x86-64 ISA level"), THEME_SUCCESS, "%s", isa);
            static const char *const notable[] = {
                "aes", "vaes", "pclmulqdq", "sha_ni", "avx", "avx2", "fma", "avx512f",
                "avx_vnni", "bmi1", "bmi2", "popcnt", "rdrand", "rdseed", "vmx", "svm", "smap", "smep", "ibt", "shstk"
            };
    #endif
            char feat[160] = ""; size_t fp = 0;
            for (size_t i = 0; i < sizeof notable / sizeof notable[0]; i++) {
                size_t wl = strlen(notable[i]);
                for (const char *p = ci.flags; (p = strstr(p, notable[i])) != NULL; p += wl)
                    if ((p == ci.flags || p[-1] == ' ' || p[-1] == '\t') && (p[wl] == '\0' || p[wl] == ' ' || p[wl] == '\t')) {
                        if (fp + wl + 3 < sizeof feat) fp += (size_t)snprintf(feat + fp, sizeof feat - fp, "%s%s", fp ? " " : "", notable[i]);
                        break;
                    }
            }
            hw_push(HWROW_KV, _("Key extensions"), THEME_FG, "%s", feat);
        }

        for (int idx = 0; idx < 6; idx++) {
            char sub[64], lvl[16], ctype[32], csize[32], ways[16], shared[64], k[64];
            snprintf(sub, sizeof sub, "devices/system/cpu/cpu0/cache/index%d", idx);
            if (base_read_attr(HW_SYS_ROOT, sub, "level", lvl, sizeof lvl) != 0) break;
            base_read_attr(HW_SYS_ROOT, sub, "type", ctype, sizeof ctype);
            base_read_attr(HW_SYS_ROOT, sub, "size", csize, sizeof csize);
            base_read_attr(HW_SYS_ROOT, sub, "ways_of_associativity", ways, sizeof ways);
            base_read_attr(HW_SYS_ROOT, sub, "shared_cpu_list", shared, sizeof shared);
            if (!idx) hw_push(HWROW_SECTION, _("Cache Hierarchy"), 0, NULL);
            snprintf(k, sizeof k, "L%s %s", lvl, ctype);
            if (ways[0] && shared[0]) hw_push(HWROW_KV, k, THEME_FG, _("%s (%s-way, CPUs %s)"), csize, ways, shared);
            else hw_push(HWROW_KV, k, THEME_FG, "%s", csize);
        }

        char drv[64], gov[64], epp[64];
        const char *freq = "devices/system/cpu/cpu0/cpufreq";
        base_read_attr(HW_SYS_ROOT, freq, "scaling_driver", drv, sizeof drv);
        base_read_attr(HW_SYS_ROOT, freq, "scaling_governor", gov, sizeof gov);
        base_read_attr(HW_SYS_ROOT, freq, "energy_performance_preference", epp, sizeof epp);
        if (drv[0] || gov[0]) {
            hw_push(HWROW_SECTION, _("Frequency & Power Scaling"), 0, NULL);
            if (drv[0] && gov[0]) {
                if (epp[0]) hw_push(HWROW_KV, _("Scaling driver"), THEME_FG, _("%s (governor: %s, EPP: %s)"), drv, gov, epp);
                else hw_push(HWROW_KV, _("Scaling driver"), THEME_FG, _("%s (governor: %s)"), drv, gov);
            }
            for (int c = 0, shown = 0; c < ci.logical && c < 32 && shown < 16; c++) {
                char sub[64]; long long cur, mn, mx;
                snprintf(sub, sizeof sub, "devices/system/cpu/cpu%d/cpufreq", c);
                if (base_read_attr_ll(HW_SYS_ROOT, sub, "scaling_cur_freq", &cur) < 0) continue;
                int range = base_read_attr_ll(HW_SYS_ROOT, sub, "cpuinfo_min_freq", &mn) == 0 &&
                            base_read_attr_ll(HW_SYS_ROOT, sub, "cpuinfo_max_freq", &mx) == 0 && mx > 0;
                char k[32]; snprintf(k, sizeof k, "CPU %d", c);
                if (range) hw_push(HWROW_KV, k, THEME_FG, _("%.0f MHz  (range %.0f - %.0f MHz)"), cur / 1000.0, mn / 1000.0, mx / 1000.0);
                else hw_push(HWROW_KV, k, THEME_FG, "%.0f MHz", cur / 1000.0);
                shown++;
            }
        }

        char path[256]; snprintf(path, sizeof path, "%s/devices/system/cpu/vulnerabilities", HW_SYS_ROOT);
        DIR *vd = opendir(path);
        for (int first = 1; vd;) {
            const struct dirent *e = readdir(vd);
            if (!e) { closedir(vd); break; }
            char st[160];
            if (e->d_name[0] == '.' || base_read_attr(path, NULL, e->d_name, st, sizeof st) != 0) continue;
            if (first) { hw_push(HWROW_SECTION, _("CPU Security Mitigations"), 0, NULL); first = 0; }
            hw_push(HWROW_KV, e->d_name, !strncasecmp(st, "Vulnerable", 10) ? THEME_ERROR : !strncasecmp(st, "Not affected", 12) ? THEME_SUCCESS : THEME_FG, "%s", st);
        }
        break;
    }
    case HWCAT_MEMORY: {
        static const char *const mkeys[10] = {
            "MemTotal", "MemAvailable", "Buffers", "Cached", "SReclaimable",
            "Shmem", "SwapTotal", "SwapFree", "Zswap", "Dirty"
        };
        char mpath[256], mraw[10][32] = {{0}};
        struct hw_kv_field fmap[10];
        unsigned long long mem[10];
        for (int i = 0; i < 10; i++) fmap[i] = (struct hw_kv_field){ mkeys[i], mraw[i], sizeof mraw[0] };
        snprintf(mpath, sizeof mpath, "%s/meminfo", HW_PROC_ROOT);
        hw_scan_kv(mpath, fmap, 10, NULL, NULL, NULL, NULL);
        for (int i = 0; i < 10; i++) mem[i] = strtoull(mraw[i], NULL, 10) * 1024ULL;
        hw_push(HWROW_SECTION, _("System Memory Usage"), 0, NULL);
        const struct { const char *k; unsigned long long total, free_b; } bars[2] = {
            { _("Physical RAM"), mem[0], mem[1] }, { _("Swap"), mem[6], mem[7] },
        };
        for (int i = 0; i < 2; i++) {
            if (bars[i].total > 0) {
                unsigned long long used = bars[i].total > bars[i].free_b ? bars[i].total - bars[i].free_b : 0;
                int pct = (int)((double)used * 100.0 / (double)bars[i].total + 0.5);
                char v[128];
                snprintf(v, sizeof v, _("%.2f / %.2f GiB (%d%%)"), (double)used / (1ULL << 30), (double)bars[i].total / (1ULL << 30), pct);
                struct hw_row *r = hw_push(HWROW_BAR, bars[i].k, 0, "%s", v);
                if (r) r->bar_pct = base_clamp(pct, 0, 100);
                if (i == 0) {
                    hw_push(HWROW_KV, _("Breakdown"), THEME_FG, _("%.2f GiB available, %.2f GiB page cache, %.1f MiB shared"), (double)mem[1] / (1ULL << 30), (double)(mem[2] + mem[3] + mem[4]) / (1ULL << 30), (double)mem[5] / (1ULL << 20));
                    if (mem[9] > (1ULL << 20)) hw_push(HWROW_KV, _("Dirty pages"), THEME_FG, "%.1f MiB", (double)mem[9] / (1ULL << 20));
                } else if (mem[8] > 0) hw_push(HWROW_KV, _("Zswap compressed"), THEME_FG, "%.1f MiB", (double)mem[8] / (1ULL << 20));
            } else if (i == 1) hw_push(HWROW_KV, _("Swap"), THEME_DIM, "%s", _("Not configured"));
        }

        hw_push(HWROW_SECTION, _("Physical Memory Modules"), 0, NULL);
        const char *missing = _("dmidecode is not installed.");
        char *buf = hw_tool_capture((char *const[]){ HW_DMIDECODE, "-t", "memory", NULL }, 65536, &missing, NULL);
        int slots = 0, mode = 0;
        char flds[11][48] = {{0}};
        static const char *const dkeys[11] = {
            "Maximum Capacity", "Number Of Devices", "Error Correction Type", "Locator", "Bank Locator",
            "Size", "Type", "Configured Memory Speed", "Manufacturer", "Part Number", "Form Factor"
        };
        for (char *rest = buf, *p; (p = strsep(&rest, "\n"));) {
            char *s = p + strspn(p, " \t");
            int end_rec = !*s || !strncmp(p, "Handle ", 7) || !rest;
            if (mode && !end_rec) {
                char *col = strchr(s, ':');
                if (col) {
                    *col++ = '\0'; col += strspn(col, " \t");
                    for (int i = mode == 1 ? 0 : 3; i < (mode == 1 ? 3 : 11); i++)
                        if (!strcmp(s, dkeys[i])) base_copy_z(flds[i], sizeof flds[0], col);
                    if (mode == 2 && !strcmp(s, "Speed") && !flds[7][0]) base_copy_z(flds[7], sizeof flds[0], col);
                }
            }
            if (end_rec && mode == 1 && (flds[0][0] || flds[1][0])) {
                hw_push(HWROW_KV, _("Controller array"), THEME_FG, "%s%s%s%s%s%s", flds[1], flds[1][0] ? " slots, max " : "", flds[0][0] ? flds[0] : "?", flds[2][0] ? " (" : "", flds[2], flds[2][0] ? ")" : "");
            } else if (end_rec && mode == 2) {
                char sn[72], desc[160]; slots++;
                if (flds[3][0] && base_dmi_meaningful(flds[4])) snprintf(sn, sizeof sn, "%.32s (%.28s)", flds[3], flds[4]);
                else if (flds[3][0]) base_copy_z(sn, sizeof sn, flds[3]);
                else snprintf(sn, sizeof sn, _("Slot %d"), slots);
                if (!flds[5][0] || !strncasecmp(flds[5], "No Module", 9)) hw_push(HWROW_KV, sn, THEME_DIM, "%s", _("Empty"));
                else {
                    int part = base_dmi_meaningful(flds[9]);
                    snprintf(desc, sizeof desc, "%.24s%s%.16s", flds[5], flds[6][0] ? " " : "", flds[6]);
                    if (base_dmi_meaningful(flds[7])) base_append(desc, sizeof desc, " @ ", "%.20s", flds[7]);
                    if (base_dmi_meaningful(flds[8]))
                        base_append(desc, sizeof desc, " ", "[%.20s%s%.24s]", flds[8], part ? " " : "", part ? flds[9] : "");
                    else if (part) base_append(desc, sizeof desc, " ", "[%.28s]", flds[9]);
                    if (base_dmi_meaningful(flds[10])) base_append(desc, sizeof desc, " ", "%.16s", flds[10]);
                    hw_push(HWROW_KV, sn, THEME_FG, "%s", desc);
                }
            }
            if (end_rec) { mode = 0; memset(flds, 0, sizeof flds); }
            else if (!strcmp(s, "Physical Memory Array")) mode = 1;
            else if (!strcmp(s, "Memory Device")) mode = 2;
        }
        free(buf);
        if (!slots) hw_push(HWROW_NOTE, "", 0, "%s", missing ? missing : _("SMBIOS Type 17 memory slots are not exposed on this machine."));
        break;
    }
    case HWCAT_STORAGE: {
        char broot[128], names[32][48]; snprintf(broot, sizeof broot, "%s/block", HW_SYS_ROOT);
        DIR *d = opendir(broot);
        if (!d) { hw_push(HWROW_SECTION, _("Block Devices"), 0, NULL); hw_push(HWROW_NOTE, "", 0, "%s", _("No block devices found in /sys/block.")); break; }
        int ndisks = 0, shown = 0;
        for (struct dirent *e; (e = readdir(d)) != NULL && ndisks < 32;) {
            const char *nm = e->d_name;
            if (nm[0] == '.' || !strncmp(nm, "loop", 4) || !strncmp(nm, "ram", 3) || !strncmp(nm, "zram", 4) || !strncmp(nm, "sr", 2)) continue;
            base_copy_z(names[ndisks++], sizeof names[0], nm);
        }
        closedir(d);
        if (ndisks > 1) qsort(names, (size_t)ndisks, sizeof names[0], by_name);

        for (int i = 0; i < ndisks; i++) {
            const char *nm = names[i];
            char model[96], vendor[64], rev[48], dm_name[64], sz[64], sec[140];
            long long sectors, rot;
            if (base_read_attr_ll(broot, nm, "size", &sectors) < 0 || sectors <= 0) continue;
            text_human_size(sectors * 512LL, sz, sizeof sz);
            if (!strncmp(nm, "dm-", 3)) {
                base_read_attr(broot, nm, "dm/name", dm_name, sizeof dm_name);
                snprintf(sec, sizeof sec, "/dev/mapper/%.48s (%.32s)", dm_name[0] ? dm_name : nm, nm);
                hw_push(HWROW_KV, sec, THEME_FG, "%s", sz); continue;
            }
            shown++;
            base_read_attr(broot, nm, "device/model", model, sizeof model);
            base_read_attr(broot, nm, "device/vendor", vendor, sizeof vendor);
            if (base_read_attr(broot, nm, "device/firmware_rev", rev, sizeof rev) != 0)
                base_read_attr(broot, nm, "device/rev", rev, sizeof rev);
            int rot_ok = base_read_attr_ll(broot, nm, "queue/rotational", &rot) == 0;
            if (vendor[0] && strcasecmp(vendor, "ATA") != 0 && model[0]) snprintf(sec, sizeof sec, "/dev/%.32s — %.32s %.56s", nm, vendor, model);
            else if (model[0]) snprintf(sec, sizeof sec, "/dev/%.32s — %.80s", nm, model);
            else snprintf(sec, sizeof sec, "/dev/%.47s", nm);
            hw_push(HWROW_SECTION, sec, 0, NULL); hw_push(HWROW_KV, _("Capacity"), THEME_FG, "%s", sz);
            hw_push(HWROW_KV, _("Type"), THEME_FG, "%s", !strncmp(nm, "nvme", 4) ? "NVMe SSD" : !strncmp(nm, "mmcblk", 6) ? "MMC / SD" :
                      (rot_ok && rot == 0) ? "Solid State Drive (SSD)" : (rot_ok && rot == 1) ? "Rotational HDD" : "Block device");
            hw_push(HWROW_KV, _("Firmware"), THEME_FG, "%s", rev);
            if (strncmp(nm, "nvme", 4) && strncmp(nm, "sd", 2)) continue;

            char devpath[96]; snprintf(devpath, sizeof devpath, "/dev/%.47s", nm);
            const char *missing = _("not read: smartctl (smartmontools) is not installed");
            int rc;
            char *buf = hw_tool_capture((char *const[]){ HW_SMARTCTL, "-n", "standby", "-a", "-l", "devstat", "-j", devpath, NULL }, 256 * 1024, &missing, &rc);
            int standby = buf && (rc & 0x02) && strstr(buf, "STANDBY");
            struct json_object *root = (rc & 0x03) == 0 ? jobj_parse_object(buf) : NULL;
            free(buf);
            if (!root) {
                hw_push(HWROW_KV, _("SMART"), THEME_DIM, "%s", missing ? missing : standby ?
                        _("drive in standby (not woken)") : _("not available from this drive"));
                continue;
            }

            int temp_c = -1000, pct_used = -1, avail_spare = -1, crit = 0;
            long long poh = jobj_int64(jobj_obj(root, "power_on_time"), "hours", -1);
            long long pcyc = jobj_int64(root, "power_cycle_count", -1), unsafe = -1, media_err = -1, realloc_s = -1, pend_s = -1;
            unsigned long long b_wr = 0, b_rd = 0;
            int64_t v = jobj_int64(jobj_obj(root, "temperature"), "current", -1);
            if (v >= 0 && v < 150) temp_c = (int)v;
            struct json_object *nv = jobj_obj(root, "nvme_smart_health_information_log");
            int has_nvme = nv != NULL;
            if (has_nvme) {
                int64_t warning = 0, temperature = -1, spare = -1, used = -1, rd = -1, wr = -1;
                int64_t cycles = -1, hours = -1, shutdowns = -1, errors = -1;
                const struct json_field fields[] = {
                    { "critical_warning", JSON_F_I64, &warning, 0, 0 }, { "temperature", JSON_F_I64, &temperature, 0, 0 },
                    { "available_spare", JSON_F_I64, &spare, 0, 0 }, { "percentage_used", JSON_F_I64, &used, 0, 0 },
                    { "data_units_read", JSON_F_I64, &rd, 0, 0 }, { "data_units_written", JSON_F_I64, &wr, 0, 0 },
                    { "power_cycles", JSON_F_I64, &cycles, 0, 0 }, { "power_on_hours", JSON_F_I64, &hours, 0, 0 },
                    { "unsafe_shutdowns", JSON_F_I64, &shutdowns, 0, 0 }, { "media_errors", JSON_F_I64, &errors, 0, 0 },
                };
                jobj_decode_fields(nv, fields, sizeof fields / sizeof *fields);
                crit = (int)warning; avail_spare = (int)spare; pct_used = (int)used;
                if (temp_c < -100 && temperature >= 0 && temperature < 150) temp_c = (int)temperature;
                if (rd > 0) b_rd = (unsigned long long)rd * 512000ULL;
                if (wr > 0) b_wr = (unsigned long long)wr * 512000ULL;
                if (pcyc < 0) pcyc = cycles;
                if (poh < 0) poh = hours;
                unsafe = shutdowns; media_err = errors;
            } else {
                pct_used = (int)jobj_int64(jobj_obj(root, "endurance_used"), "current_percent", -1);
                struct json_object *pages = pct_used < 0 ? jobj_arr(jobj_obj(root, "ata_device_statistics"), "pages") : NULL;
                for (int p = 0, n = jobj_arr_len(pages); p < n && pct_used < 0; p++) {
                    struct json_object *pg = json_object_array_get_idx(pages, p), *tbl = jobj_arr(pg, "table");
                    if (!tbl || jobj_int64(pg, "number", -1) != 7) continue;
                    for (int j = 0, count = jobj_arr_len(tbl); j < count; j++) {
                        struct json_object *e = json_object_array_get_idx(tbl, j);
                        if (jobj_int64(e, "offset", -1) == 8 && (v = jobj_int64(e, "value", -1)) >= 0) { pct_used = (int)v; break; }
                    }
                }
                int64_t lbs = jobj_int64(root, "logical_block_size", 512);
                unsigned long long lba = (lbs >= 512 && lbs <= 65536) ? (unsigned long long)lbs : 512ULL;
                struct json_object *tbl = jobj_arr(jobj_obj(root, "ata_smart_attributes"), "table");
                for (int j = 0, n = jobj_arr_len(tbl); j < n; j++) {
                    struct json_object *row = json_object_array_get_idx(tbl, j);
                    const char *an = jobj_str(row, "name", NULL);
                    int64_t raw = jobj_int64(jobj_obj(row, "raw"), "value", -1);
                    if (!an || raw < 0) continue;
                    if (!strcmp(an, "Reallocated_Sector_Ct")) realloc_s = raw;
                    else if (!strcmp(an, "Current_Pending_Sector") || !strcmp(an, "Offline_Uncorrectable")) pend_s = (pend_s > 0 ? pend_s : 0) + raw;
                    else if (!b_wr && raw > 0) {
                        if (!strcmp(an, "Total_LBAs_Written")) b_wr = (unsigned long long)raw * lba;
                        else if (!strcmp(an, "Host_Writes_32MiB")) b_wr = (unsigned long long)raw << 25;
                        else if (!strcmp(an, "Host_Writes_GiB")) b_wr = (unsigned long long)raw << 30;
                    }
                }
            }
            json_object_put(root);

            char hv[64];
            if (pct_used >= 0) {
                int left = pct_used >= 100 ? 0 : 100 - pct_used;
                enum theme_role rl = (crit || left < 20) ? THEME_ERROR : left < 60 ? THEME_WARNING : THEME_SUCCESS;
                if (avail_spare >= 0) hw_push(HWROW_KV, _("SMART health"), rl, _("%d%% remaining (%d%% endurance used, spare %d%%)"), left, pct_used, avail_spare);
                else hw_push(HWROW_KV, has_nvme ? _("SMART health") : _("SMART SSD life"), rl, _("%d%% remaining (%d%% endurance used)"), left, pct_used);
            } else if (rot_ok && rot == 0) hw_push(HWROW_KV, _("SMART SSD life"), THEME_DIM, "%s", _("not reported by the drive"));
            if (temp_c > -100) hw_push(HWROW_KV, _("Temperature"), THEME_FG, "%d °C", temp_c);
            const unsigned long long traffic[] = { b_wr, b_rd };
            for (int j = 0; j < 2; j++) if (traffic[j] > 0) {
                text_human_size((long long)traffic[j], hv, sizeof hv);
                hw_push(HWROW_KV, j ? _("Total data read") : _("Total data written"), THEME_FG, "%s", hv);
            }
            if (poh >= 0) {
                if (unsafe >= 0) hw_push(HWROW_KV, _("Lifetime counters"), THEME_FG, _("%lld hours, %lld power cycles, %lld unsafe shutdowns"), poh, pcyc >= 0 ? pcyc : 0LL, unsafe);
                else hw_push(HWROW_KV, _("Lifetime counters"), THEME_FG, _("%lld hours, %lld power cycles"), poh, pcyc >= 0 ? pcyc : 0LL);
            }
            if (media_err >= 0) hw_push(HWROW_KV, _("Media / integrity errors"), media_err ? THEME_ERROR : THEME_SUCCESS, "%lld", media_err);
            else if (realloc_s >= 0 || pend_s >= 0)
                hw_push(HWROW_KV, _("Sector health"), ((realloc_s > 0 ? realloc_s : 0) + (pend_s > 0 ? pend_s : 0)) > 0 ? THEME_ERROR : THEME_SUCCESS, _("reallocated %lld, pending %lld"), realloc_s >= 0 ? realloc_s : 0LL, pend_s >= 0 ? pend_s : 0LL);
        }
        if (!shown) { hw_push(HWROW_SECTION, _("Block Devices"), 0, NULL); hw_push(HWROW_NOTE, "", 0, "%s", _("No physical disks detected.")); }
        break;
    }
    case HWCAT_SENSORS: {
        nhw_sensors = 0;
        long long e_uj;
        if ((base_read_attr_ll(HW_SYS_ROOT, "class/powercap/intel-rapl:0", "energy_uj", &e_uj) == 0 ||
             base_read_attr_ll(HW_SYS_ROOT, "class/powercap/intel-rapl/intel-rapl:0", "energy_uj", &e_uj) == 0) && e_uj >= 0) {
            static double prev_time, watts = -1.0;
            static long long prev_uj;
            double now = base_monotonic();
            if (prev_time > 0 && now > prev_time + 0.15 && e_uj >= prev_uj) {
                double w = (double)(e_uj - prev_uj) / 1e6 / (now - prev_time);
                if (w < 500.0) watts = w;
            }
            prev_uj = e_uj; prev_time = now;
            if (watts >= 0.0) {
                hw_sensors[nhw_sensors++] = (struct hw_sensor){ .chip = "RAPL", .kind = HW_POWER, .val = watts };
                base_copy_z(hw_sensors[0].label, sizeof hw_sensors[0].label, _("CPU Package Power"));
            }
        }

        const char *missing = _("sensors (lm_sensors) is not installed.");
        char *buf = hw_tool_capture((char *const[]){ HW_SENSORS, "-j", NULL }, 65536, &missing, NULL);
        struct json_object *root = jobj_parse_object(buf);
        free(buf);
        if (root) {
            json_object_object_foreach(root, chip_name, chip_obj) {
                if (!json_object_is_type(chip_obj, json_type_object)) continue;
                json_object_object_foreach(chip_obj, feat_name, feat_obj) {
                    if (nhw_sensors >= HW_MAX_SENSORS || !json_object_is_type(feat_obj, json_type_object)) continue;
                    int kind = -1, has_crit = 0;
                    double val = 0, crit = 0;
                    json_object_object_foreach(feat_obj, k, v) {
                        if (!v || (!json_object_is_type(v, json_type_double) && !json_object_is_type(v, json_type_int))) continue;
                        double dv = json_object_get_double(v);
                        if (strstr(k, "_input") || strstr(k, "_average")) {
                            size_t i = 0;
                            for (; i < sizeof hw_sensor_types / sizeof *hw_sensor_types; i++) {
                                const char *prefix = hw_sensor_types[i].prefix;
                                if (!strncmp(k, prefix, strlen(prefix))) { kind = (int)i; val = dv; break; }
                            }
                            if (i == sizeof hw_sensor_types / sizeof *hw_sensor_types && kind >= 0) kind = HW_VOLTAGE;
                        } else if (!strncmp(k, hw_sensor_types[HW_TEMP].prefix, strlen(hw_sensor_types[HW_TEMP].prefix)) && (strstr(k, "_crit") || (!has_crit && strstr(k, "_max"))) && dv > 0 && dv < 200) {
                            crit = dv; has_crit = 1;
                        }
                    }
                    if (kind < 0) continue;
                    struct hw_sensor *s = &hw_sensors[nhw_sensors++];
                    *s = (struct hw_sensor){ .kind = kind, .val = val, .crit_v = crit, .has_crit = has_crit };
                    base_copy_z(s->chip, sizeof s->chip, chip_name); base_copy_z(s->label, sizeof s->label, feat_name);
                }
            }
            json_object_put(root);
        }

        if (nhw_sensors == 0) {
            hw_push(HWROW_SECTION, _("Hardware Sensors"), 0, NULL);
            hw_push(HWROW_NOTE, "", 0, "%s", missing ? missing : _("No hardware sensors reported."));
            break;
        }
        char cur_chip[48] = "";
        for (int i = 0; i < nhw_sensors && nhw_rows < HW_MAX_ROWS; i++) {
            const struct hw_sensor *s = &hw_sensors[i];
            if (strcmp(cur_chip, s->chip) != 0) { base_copy_z(cur_chip, sizeof cur_chip, s->chip); hw_push(HWROW_SECTION, cur_chip, 0, NULL); }
            enum theme_role role = hw_sensor_types[s->kind].role;
            if (s->kind == HW_TEMP) role = s->has_crit && s->val >= s->crit_v - 10.0 ? THEME_ERROR : s->val >= 80.0 ? THEME_WARNING : role;
            struct hw_row *r = s->kind == HW_TEMP && s->has_crit ?
                hw_push(HWROW_SENSOR, s->label, role, _("%.1f °C   (crit %.0f °C)"), s->val, s->crit_v) :
                hw_push(HWROW_SENSOR, s->label, role, hw_sensor_types[s->kind].format, s->val);
            if (r) r->sensor_idx = i;
        }
        break;
    }
    case HWCAT_PCI: hw_scan_lspci(0); break;
    case HWCAT_GRAPHICS: {
        hw_push(HWROW_SECTION, _("Graphics Adapters"), 0, NULL);
        hw_scan_lspci(1);

        char pdir[128]; snprintf(pdir, sizeof pdir, "%s/class/drm", HW_SYS_ROOT);
        DIR *dd = opendir(pdir);
        int mon = 0;
        for (struct dirent *e; dd && (e = readdir(dd)) != NULL;) {
            if (strncmp(e->d_name, "card", 4) != 0 || !strchr(e->d_name, '-')) continue;
            char status[32], mode[64], sec[120], mpath[1024];
            if (base_read_attr(pdir, e->d_name, "status", status, sizeof status) != 0 || strcmp(status, "connected") != 0) continue;
            mon++;
            snprintf(sec, sizeof sec, _("Display — %.64s"), e->d_name); hw_push(HWROW_SECTION, sec, 0, NULL);
            base_read_attr(pdir, e->d_name, "modes", mode, sizeof mode);
            uint8_t b[128]; snprintf(mpath, sizeof mpath, "%s/%.255s/edid", pdir, e->d_name);
            FILE *ef = fopen(mpath, "rb"); size_t elen = ef ? fread(b, 1, sizeof b, ef) : 0; if (ef) fclose(ef);
            static const uint8_t magic[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
            if (elen == 128 && !memcmp(b, magic, 8)) {
                uint16_t mfg = ((uint16_t)b[8] << 8) | b[9];
                char mc[4] = { (char)('@' + ((mfg >> 10) & 0x1F)), (char)('@' + ((mfg >> 5) & 0x1F)), (char)('@' + (mfg & 0x1F)), 0 }, name[32] = "";
                for (int i = 0; i < 4 && !name[0]; i++) {
                    const uint8_t *d = b + 54 + i * 18;
                    if (!d[0] && !d[1] && !d[2] && (d[3] == 0xFC || d[3] == 0xFE)) {
                        int k = 0;
                        for (int j = 5; j < 18 && k < 14 && d[j] >= 32 && d[j] < 127; j++) name[k++] = (char)d[j];
                        while (k > 0 && name[k - 1] == ' ') k--;
                        name[k] = '\0';
                    }
                }
                hw_push(HWROW_KV, _("Panel / Monitor"), THEME_FG, "%s (0x%04X)%s%s", mc, (unsigned)(b[10] | (b[11] << 8)), name[0] ? " — " : "", name);
                if (b[21] > 0 && b[22] > 0) hw_push(HWROW_KV, _("Physical size"), THEME_FG, _("%d x %d cm"), b[21], b[22]);
            }
            hw_push(HWROW_KV, _("Preferred mode"), THEME_FG, "%s", mode[0] ? mode : _("connected"));
        }
        if (dd) closedir(dd);
        if (!mon) { hw_push(HWROW_SECTION, _("Connected Displays"), 0, NULL); hw_push(HWROW_NOTE, "", 0, "%s", _("No connected DRM output reported.")); }
        break;
    }
    case HWCAT_USB: {
        const char *missing = _("lsusb (usbutils) is not installed.");
        char *buf = hw_tool_capture((char *const[]){ HW_LSUSB, NULL }, 32768, &missing, NULL);
        int count = 0;
        hw_push(HWROW_SECTION, _("USB Bus & Devices"), 0, NULL);
        for (char *rest = buf, *line; rest && *rest && (line = strsep(&rest, "\n"));) {
            unsigned bus = 0, dev = 0, vid = 0, pid = 0; int off = 0;
            if (sscanf(line, "Bus %u Device %u: ID %x:%x%n", &bus, &dev, &vid, &pid, &off) == 4) {
                const char *desc = line + off + strspn(line + off, " \t");
                char k[72]; snprintf(k, sizeof k, "Bus %03u:%03u %04x:%04x", bus, dev, vid, pid);
                hw_push(HWROW_KV, k, THEME_FG, "%s", desc[0] ? desc : _("USB device")); count++;
            }
        }
        free(buf);
        if (!count) hw_push(HWROW_NOTE, "", 0, "%s", missing ? missing : _("No USB devices reported by lsusb."));
        break;
    }
    case HWCAT_NETWORK: {
        char *tsv = NULL;
        size_t tsv_len = 0;
        FILE *mem = open_memstream(&tsv, &tsv_len);
        int before = nhw_rows;
    #if defined(__linux__) && !defined(HW_DISABLE_DEV_IOCTL)
        int nsfd = open(HW_NETNS_LOCACHY, O_RDONLY | O_CLOEXEC), pfd[2];
        if (nsfd >= 0 && pipe2(pfd, O_CLOEXEC) == 0) {
            pid_t pid = fork();
            if (pid == 0) {
                close(pfd[0]);
                if (setns(nsfd, CLONE_NEWNET) == 0 && unshare(CLONE_NEWNS) == 0 &&
                    mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0 &&
                    mount("sysfs", "/sys", "sysfs", MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) == 0) {
                    FILE *out = fdopen(pfd[1], "w");
                    if (out) { hw_walk_net_sysfs("/sys/class/net", "locachy-net", out); fclose(out); }
                }
                _exit(0);
            }
            close(pfd[1]);
            char buf[1024];
            for (ssize_t n; (n = read(pfd[0], buf, sizeof buf)) > 0;) if (mem) fwrite(buf, 1, (size_t)n, mem);
            close(pfd[0]);
            if (pid > 0) (void)waitpid(pid, NULL, 0);
        }
        if (nsfd >= 0) close(nsfd);
    #endif
        char hnet[128]; snprintf(hnet, sizeof hnet, "%s/class/net", HW_SYS_ROOT);
        if (mem) { hw_walk_net_sysfs(hnet, "host", mem); fclose(mem); }
        for (char *cur = tsv, *f[8]; cur && base_tsv_next(&cur, f, 8) == 8;) {
            char title[96], desc[140];
            long long mbps = strtoll(f[4], NULL, 10), rx = strtoll(f[6], NULL, 10), tx = strtoll(f[7], NULL, 10);
            snprintf(title, sizeof title, "%.48s (%.24s)", f[0], f[1]);
            hw_push(HWROW_SECTION, title, 0, NULL);
            base_copy_z(desc, sizeof desc, f[2][0] ? f[2] : "unknown");
            if (mbps > 0) base_append(desc, sizeof desc, ", ", "%lld Mbps", mbps);
            if (f[5][0] && strcmp(f[5], "-") != 0) base_append(desc, sizeof desc, "  ", "[driver: %.32s]", f[5]);
            hw_push(HWROW_KV, _("Link & driver"), !strcmp(f[2], "up") ? THEME_SUCCESS : THEME_FG, "%s", desc);
            if (strcmp(f[3], "-") != 0) hw_push(HWROW_KV, _("MAC address"), THEME_FG, "%s", f[3]);
            if (rx > 0 || tx > 0) {
                char rxs[48], txs[48];
                text_human_size(rx, rxs, sizeof rxs); text_human_size(tx, txs, sizeof txs);
                hw_push(HWROW_KV, _("Traffic"), THEME_FG, _("RX %s  /  TX %s"), rxs, txs);
            }
        }
        free(tsv);
        if (nhw_rows == before) { hw_push(HWROW_SECTION, _("Network Interfaces"), 0, NULL); hw_push(HWROW_NOTE, "", 0, "%s", _("No active network adapters found.")); }
        break;
    }
    case HWCAT_FIRMWARE: {
        static const struct { const char *file, *label; } fields[] = {
            { "sys_vendor", N_("System vendor") }, { "product_name", N_("Product name") },
            { "product_version", N_("Product version") }, { "product_sku", N_("Product SKU") },
            { "product_family", N_("Product family") }, { "board_vendor", N_("Board vendor") },
            { "board_name", N_("Board model") }, { "board_version", N_("Board version") },
            { "bios_vendor", N_("BIOS vendor") }, { "bios_version", N_("BIOS version") },
            { "bios_date", N_("BIOS release date") }, { "ec_firmware_release", N_("EC firmware release") },
        };
        hw_push(HWROW_SECTION, _("System & Firmware DMI"), 0, NULL);
        int any = 0;
        for (size_t i = 0; i < sizeof fields / sizeof fields[0]; i++) {
            char val[160]; base_read_attr(HW_SYS_ROOT, "class/dmi/id", fields[i].file, val, sizeof val);
            if (base_dmi_meaningful(val)) { hw_push(HWROW_KV, _(fields[i].label), THEME_FG, "%s", val); any = 1; }
        }
        char path[256], val[160];
        if (!any) {
            char names[160], list[160] = ""; /* "compatible": strings each ended by a NUL, the most specific first */
            base_read_attr(HW_SYS_ROOT, HW_DEVICETREE, "model", val, sizeof val);
            any = hw_push(HWROW_KV, _("DeviceTree model"), THEME_FG, "%s", val) != NULL;
            snprintf(path, sizeof path, "%s/%s/compatible", HW_SYS_ROOT, HW_DEVICETREE);
            ssize_t len = base_read_text(path, names, sizeof names);
            for (ssize_t at = 0; at < len; at += (ssize_t)strlen(names + at) + 1)
                base_append(list, sizeof list, ", ", "%s", names + at);
            any |= hw_push(HWROW_KV, _("DeviceTree compatible"), THEME_FG, "%s", list) != NULL;
        }
        if (!any) hw_push(HWROW_NOTE, "", 0, "%s", _("No DMI firmware strings reported."));
        hw_push(HWROW_SECTION, _("Boot & Platform Security"), 0, NULL);
        base_read_attr(HW_SYS_ROOT, NULL, "firmware/efi/fw_platform_size", val, sizeof val);
        if (val[0]) hw_push(HWROW_KV, _("Boot mode"), THEME_FG, _("UEFI (%.16s-bit)"), val);
        else hw_push(HWROW_KV, _("Boot mode"), THEME_FG, "%s", _("Legacy BIOS / non-EFI"));
        if (base_read_attr(HW_SYS_ROOT, NULL, "class/tpm/tpm0/tpm_version_major", val, sizeof val) == 0 && val[0])
            hw_push(HWROW_KV, _("TPM hardware"), THEME_FG, "TPM %.16s.0", val);
        if (base_read_attr(HW_PROC_ROOT, NULL, "cmdline", val, sizeof val) == 0 && val[0]) hw_push(HWROW_KV, _("Kernel cmdline"), THEME_FG, "%s", val);
        snprintf(path, sizeof path, "%s/modules", HW_PROC_ROOT);
        FILE *fm = fopen(path, "r");
        if (fm) {
            int nmods = 0;
            for (char ln[256]; fgets(ln, sizeof ln, fm);) nmods++;
            fclose(fm); hw_push(HWROW_KV, _("Kernel modules"), THEME_FG, _("%d loaded modules"), nmods);
        }
        break;
    }
    }
    if ((c->valid = hw_categories[cat].refresh == HW_CACHED)) c->nrows = nhw_rows;
}

static const struct hw_sensor *hw_sensor_spark(int update)
{
    if (hw_ui.sidebar_sel != HWCAT_SENSORS || nhw_sensors <= 0) return NULL;
    int sel = hw_ui.list_sel;
    const struct hw_sensor *s = &hw_sensors[(sel >= 0 && sel < nhw_rows && hw_rows[sel].sensor_idx >= 0) ? hw_rows[sel].sensor_idx : 0];
    if (update) {
        char id[120]; snprintf(id, sizeof id, "%.47s:%.63s", s->chip, s->label);
        if (strcmp(id, hw_spark_key) != 0) { base_copy_z(hw_spark_key, sizeof hw_spark_key, id); hw_spark_n = 0; }
        if (hw_spark_n == HW_SPARK_LEN) { memmove(hw_spark, hw_spark + 1, (HW_SPARK_LEN - 1) * sizeof hw_spark[0]); hw_spark_n--; }
        hw_spark[hw_spark_n++] = s->val;
    }
    return s;
}

static const char *hw_ui_sidebar_label(int i, char *buf, size_t size, void *arg)
{ (void)buf; (void)size; (void)arg; return _(hw_categories[i].title); }

struct hw_plot_range { double lo, hi; uint32_t color; };
static int hw_plot_sample(int x, int width, int pixel, struct settings_plot_point *pt, const void *arg)
{
    const struct hw_plot_range *r = arg;
    int i = pixel ? x * hw_spark_n / width : hw_spark_n - width + x;
    *pt = (struct settings_plot_point){ .level = (hw_spark[i < 0 ? 0 : i] - r->lo) / (r->hi - r->lo), .line = r->color };
    return 1;
}

static void hw_ui_draw_spark(struct ui_rect area, void *arg)
{
    (void)arg;
    const struct hw_sensor *s = hw_sensor_spark(0);
    if (!s || area.rows < 2 || area.cols < 30) return;
    uint32_t curve = theme_rgb(THEME_SUCCESS, SETTINGS_CHART_CHARGE_RGB);
    screen_fill(area.col, area.row, area.cols, area.rows, SURFACE);
    double mn = hw_spark_n ? hw_spark[0] : s->val, mx = mn;
    for (int i = 1; i < hw_spark_n; i++) { if (hw_spark[i] < mn) mn = hw_spark[i]; if (hw_spark[i] > mx) mx = hw_spark[i]; }
    const char *unit = hw_sensor_types[s->kind].unit;
    char shdr[160];
    snprintf(shdr, sizeof shdr, _("Live curve: %.28s / %.36s = %.1f %s  (min %.1f, max %.1f %s)"), s->chip, s->label, s->val, unit, mn, mx, unit);
    screen_text(area.col + 1, area.row, shdr, ACCENT_TEXT, SURFACE);
    double lo = mn - (mx - mn) * 0.15 - 1.0, hi = mx + (mx - mn) * 0.15 + 1.0;
    if (s->kind != HW_TEMP && lo < 0) lo = 0;
    if (hi <= lo + 0.5) hi = lo + 2.0;
    if (!hw_spark_n) return;
    int cols = area.cols - 4 < HW_SPARK_LEN ? area.cols - 4 : HW_SPARK_LEN;
    const struct hw_plot_range range = { lo, hi, curve };
    settings_draw_plot((struct ui_rect){ area.col + 2, area.row + 1, cols, area.rows - 1 },
                       6, cols < hw_spark_n ? cols : hw_spark_n, -1, 0, 0,
                       theme_rgb(THEME_BORDER, SETTINGS_CHART_GRID_RGB), SURFACE, hw_plot_sample, &range);
}

static void hw_ui_draw_row(int i, struct ui_rect area, int selected, int focused, void *arg)
{
    (void)arg;
    const struct hw_row *row = &hw_rows[i];
    int sel = selected && focused; uint32_t rbg = sel ? ACCENT : BG;
    screen_fill(area.col, area.row, area.cols, 1, rbg);
    if (row->kind == HWROW_SECTION || row->kind == HWROW_NOTE) {
        struct ui_kv_row kv = { .value = row->kind == HWROW_SECTION ? row->key : row->val,
            .indent = row->kind == HWROW_NOTE ? 2 : 0, .kind = row->kind == HWROW_SECTION ? UI_KV_HEADING : UI_KV_NOTE };
        if (sel) screen_text(area.col + kv.indent, area.row, kv.value, ON_ACCENT, rbg);
        else ui_kv_draw(&kv, area, FG, rbg, NULL);
        return;
    }
    int key_w = area.cols >= 100 ? 28 : 22;
    ui_draw_fit(area.col + 2, area.row, row->key, key_w, 1, sel ? ON_ACCENT : DIM, rbg);
    int value_col = area.col + key_w + 3;
    if (row->kind == HWROW_BAR) {
        char bar[] = "[----------------] ";
        memset(bar + 1, '#', (row->bar_pct * 16 + 50) / 100);
        screen_text(value_col, area.row, bar, sel ? ON_ACCENT : theme_rgb(THEME_ACCENT_TEXT, SETTINGS_CHART_DISCHARGE_RGB), rbg);
        value_col += sizeof bar - 1;
    }
    screen_text(value_col, area.row, row->val, sel ? ON_ACCENT : row->value_role ? theme_rgb(row->value_role, settings_legacy_role[row->value_role]) : FG, rbg);
}

static void hw_ui_sync_app(struct ui_app *app, void *arg)
{
    (void)arg;
    int cat = app->sidebar_sel;
    app->list_count = nhw_rows;
    app->timeout_ms = hw_pending ? 150 : hw_categories[cat].refresh == HW_LIVE ? 1000 : 5000;
    app->header_rows = cat == HWCAT_SENSORS && nhw_sensors > 0 && screen_rows() >= 22 ? 5 : 0;
}

static int hw_ui_on_tick(struct ui_app *app, void *arg)
{
    (void)arg;
    int cat = app->sidebar_sel;
    if (!hw_pending && hw_categories[cat].refresh != HW_LIVE) return UI_APP_CONT;
    hw_pending = 0;
    hw_populate_category(cat);
    hw_sensor_spark(1);
    return UI_APP_REDRAW;
}

static int hw_ui_on_event(struct ui_app *app, enum ui_app_event ev, int index, int key, int mods,
                          const struct ui_pointer *ptr, void *arg)
{
    (void)ptr;
    if (ev == UI_APP_EV_SIDEBAR) {
        app->list_sel = app->list_top = 0;
        hw_pending = 1;
        if (hw_categories[index].refresh != HW_CACHED || hw_cache[index].valid) return hw_ui_on_tick(app, arg);
        hw_rows = hw_cache[index].rows; nhw_rows = 0;
        return UI_APP_REDRAW;
    }
    if (ev == UI_APP_EV_SELECT) { hw_sensor_spark(1); return UI_APP_REDRAW; }
    int action = ev == UI_APP_EV_KEY ? key_list_action(key, mods) : ev == UI_APP_EV_BUTTON && index == HW_BTN_COPY ? ACT_COPY : ACT_NONE;
    if (action == ACT_COPY) {
        if (hw_pending) hw_ui_on_tick(app, arg);
        char buf[16384]; size_t pos = (size_t)snprintf(buf, sizeof buf, "=== %s ===\n", _(hw_categories[app->sidebar_sel].title));
        for (int i = 0; i < nhw_rows && pos + 200 < sizeof buf; i++) {
            const struct hw_row *r = &hw_rows[i];
            pos += (size_t)(r->kind == HWROW_SECTION ? snprintf(buf + pos, sizeof buf - pos, "\n[%s]\n", r->key) :
                            r->kind == HWROW_NOTE ? snprintf(buf + pos, sizeof buf - pos, "  %s\n", r->val) :
                            snprintf(buf + pos, sizeof buf - pos, "  %-28s %s\n", r->key, r->val));
        }
        char msg[sizeof notice];
        snprintf(msg, sizeof msg, _("Copied %s to clipboard."), _(hw_categories[app->sidebar_sel].title));
        settings_copy_clipboard(buf, pos, msg);
        return UI_APP_REDRAW;
    }
    if (ev == UI_APP_EV_KEY && key == K_LEFT && app->focus == UI_FOCUS_LIST) { app->focus = UI_FOCUS_SIDEBAR; return UI_APP_REDRAW; }
    if ((ev == UI_APP_EV_BUTTON && index == HW_BTN_REFRESH) || (ev == UI_APP_EV_KEY && (key == 'r' || key == 'R'))) {
        hw_populate_category(-1);
        hw_pending = 1;
        set_notice(_("Hardware readings refreshed."));
        return hw_ui_on_tick(app, arg);
    }
    return UI_APP_CONT;
}

static const struct ui_app hw_template = {
    .sidebar_count = NHWCATS, .sidebar_label = hw_ui_sidebar_label, .draw_header = hw_ui_draw_spark,
    .wheel_moves_sel = 1, .draw_row = hw_ui_draw_row, .notice = notice, .esc_exits = 1,
    .focus = UI_FOCUS_SIDEBAR, .on_sync = hw_ui_sync_app, .on_tick = hw_ui_on_tick,
    .on_event = hw_ui_on_event, .button_back = HW_BTN_BACK,
};

static void hwinfo_page(void)
{
    struct ui_app_button btns[] = { { HW_BTN_BACK, _("Back"), 0 }, { HW_BTN_COPY, _("Copy Report"), 0 },
                                    { HW_BTN_REFRESH, _("Refresh"), 0 } };
    hw_spark_n = hw_pending = 0; hw_spark_key[0] = notice[0] = '\0';
    hw_ui = hw_template;
    hw_ui.sidebar_width = settings_label_width(hw_categories, sizeof hw_categories[0], NHWCATS, 22);
    hw_ui.bar_title = _("settings — Hardware Information");
    /* TRANSLATORS: Tab, r, Ctrl+C and Esc are key names; keep them. */
    hw_ui.footer = _("Up/Down: select   Tab: pane   r: refresh   Ctrl+C: copy   Esc: back");
    hw_ui.buttons = btns; hw_ui.nbuttons = sizeof btns / sizeof *btns;
    hw_populate_category(-1); hw_populate_category(hw_ui.sidebar_sel);
    if (settings_app_run(&hw_ui) != UI_APP_QUIT && !closing) notice[0] = '\0';
}
