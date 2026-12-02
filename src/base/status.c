/* System status: NetworkManager's active connection, battery, volume and
 * clock, as one line (base_status); as fields for a bar with two rows, with
 * also the microphone, memory and CPU (base_status_fields). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifdef CONFIG_NETWORKMANAGER
#include <NetworkManager.h>
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "base.h"
#include "power-supply.h"

static char cached_network[128] = N_("Network: --");
static char cached_bt[64];
static char cached_bat[64] = N_("Bat: --");
static char cached_audio[48] = N_("Vol: --");
static struct status_fields fields = {
    .volume = N_("Vol --"), .network = N_("Network"), .address = "--", .battery = N_("Bat --"),
    .memory = N_("RAM --"), .cpu = N_("CPU --"),
};
static int want_fields; /* the microphone, memory and CPU are read only for fields */
static double last_poll = -10.0;
static double last_bat_poll = -10.0;
static double last_audio_poll = -10.0;
static double last_bt_poll = -10.0;
static int audio_dirty = 1;
static char last_lang[32];

/* Sysfs attributes are read with the base's attribute readers,
 * power_supply_read_line and power_supply_read_ll (base/power-supply.c). */

static void update_network(void)
{
#ifdef CONFIG_NETWORKMANAGER
    static NMClient *client;
    if (client == NULL) {
        client = nm_client_new(NULL, NULL);
    }
    while (g_main_context_pending(NULL)) {
        g_main_context_iteration(NULL, FALSE);
    }
    NMActiveConnection *active = client ? nm_client_get_primary_connection(client) : NULL;
    if (active == NULL) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(cached_network, sizeof cached_network, "%s", _("Network: disconnected"));
        snprintf(fields.network, sizeof fields.network, "%s", _("Network"));
        snprintf(fields.address, sizeof fields.address, "%s", _("disconnected"));
        return;
    }
    const char *type = nm_active_connection_get_connection_type(active);
    /* TRANSLATORS: status bar: keep short. */
    const char *label = type && strcmp(type, NM_SETTING_WIRED_SETTING_NAME) == 0 ? _("Ethernet") :
                        type && strcmp(type, NM_SETTING_WIRELESS_SETTING_NAME) == 0 ? _("Wi-Fi") : _("Network");
    NMIPConfig *config = nm_active_connection_get_ip4_config(active);
    const GPtrArray *addresses = config ? nm_ip_config_get_addresses(config) : NULL;
    if (addresses == NULL || addresses->len == 0) {
        config = nm_active_connection_get_ip6_config(active);
        addresses = config ? nm_ip_config_get_addresses(config) : NULL;
    }
    const char *address = addresses && addresses->len ?
        nm_ip_address_get_address(g_ptr_array_index(addresses, 0)) : NULL;
    const char *id = nm_active_connection_get_id(active);
    if (address != NULL) {
        snprintf(cached_network, sizeof cached_network, "%s: %.48s (%.45s)", label, id, address);
    } else {
        snprintf(cached_network, sizeof cached_network, "%s: %.48s", label, id);
    }
    snprintf(fields.network, sizeof fields.network, "%s %.48s", label, id);
    /* TRANSLATORS: status bar: keep short. */
    snprintf(fields.address, sizeof fields.address, "%.48s", address ? address : _("no address"));
#else
    /* TRANSLATORS: status bar: keep short. */
    snprintf(cached_network, sizeof cached_network, "%s", _("Network: --"));
    snprintf(fields.network, sizeof fields.network, "%s", _("Network"));
    snprintf(fields.address, sizeof fields.address, "%s", "--");
#endif
}

#ifndef POWER_SUPPLY_DIR
#define POWER_SUPPLY_DIR power_supply_root()
#endif

/* power_supply_read_ll as a double. Negative means unavailable, not zero:
 * missing energy must not imply empty. */
static double battery_value(const char *root, const char *name, const char *attribute)
{
    int ok = 0;
    long long n = power_supply_read_ll(root, name, attribute, &ok);
    return ok && n >= 0 ? (double)n : -1;
}

/* AC comes from the canonical reader (base/power-supply.c). The battery
 * aggregation below moves there once power-supply.c gains a battery reader. */
static void update_battery(void)
{
    const char *root = POWER_SUPPLY_DIR;
    DIR *dir = opendir(root);
    struct dirent *entry;
    struct power_supply_ac adapters;
    int ac = 0, charging = 0, full = 0;
    int batteries = 0, capacities = 0, energies = 0, weighted = 0, powers = 0;
    double capacity = 0, energy = 0, energy_full = 0, power = 0;
    char type[32], scope[32], state[32] = "";

    (void)power_supply_scan_ac(root, &adapters, 0);
    while (dir && (entry = readdir(dir)) != NULL) {
        const char *name = entry->d_name;
        if (!power_supply_safe_name(name) ||
            power_supply_read_line(root, name, "type", type, sizeof type) != 0 ||
            strcmp(type, "Battery") != 0) continue;
        /* A peripheral's battery (scope Device: a mouse, a headset) is not the system's. */
        if (power_supply_read_line(root, name, "scope", scope, sizeof scope) == 0 &&
            strcmp(scope, "Device") == 0) continue;
        if (battery_value(root, name, "present") == 0) continue;
        batteries++;
        if (power_supply_read_line(root, name, "status", state, sizeof state) == 0) {
            charging += strcmp(state, "Charging") == 0;
            full += strcmp(state, "Full") == 0;
        }
        double now = battery_value(root, name, "energy_now");
        double total = battery_value(root, name, "energy_full");
        double volts = battery_value(root, name, "voltage_now");
        /* Charge-only drivers need a common voltage to compare battery energy. */
        if (now < 0 || total <= 0) {
            double charge = battery_value(root, name, "charge_now");
            double charge_full = battery_value(root, name, "charge_full");
            double reference = battery_value(root, name, "voltage_min_design");
            if (reference <= 0) reference = volts;
            if (charge >= 0 && charge_full > 0 && reference > 0) {
                now = charge * reference / 1e6;
                total = charge_full * reference / 1e6;
            }
        }
        double cap = battery_value(root, name, "capacity");
        if (cap < 0 && now >= 0 && total > 0) cap = now * 100.0 / total;
        if (cap >= 0 && cap <= 100) {
            capacity += cap;
            capacities++;
        }
        if (now >= 0) {
            energy += now;
            energies++;
            if (total > 0) {
                energy_full += total;
                weighted++;
            }
        }
        double rate = battery_value(root, name, "power_now");
        if (rate < 0) {
            double current = battery_value(root, name, "current_now");
            if (current >= 0 && volts > 0) rate = current * volts / 1e6;
        }
        if (rate >= 0) {
            power += rate;
            powers++;
        }
    }
    if (dir) closedir(dir);
    if (adapters.system == POWER_AC_ONLINE) {
        ac = 1;
    } else if (adapters.system == POWER_AC_OFFLINE) {
        ac = 0;
    } else {
        /* No system input reported a usable online value: infer from the batteries. */
        ac = charging || (batteries > 0 && full == batteries);
    }
    snprintf(state, sizeof state, "%s", charging ? "Charging" :
             batteries > 0 && full == batteries ? "Full" : "");
    int cap = weighted == batteries && batteries > 0 && energy_full > 0 ?
        (int)(energy * 100.0 / energy_full + 0.5) :
        capacities > 0 ? (int)(capacity / capacities + 0.5) : -1;
    if (cap > 100) cap = 100;
    double w = powers == batteries ? power / 1e6 : 0;
    long mins = !ac && w > 0.1 && energies == batteries ? (long)(energy * 60.0 / power + 0.5) : 0;
    if (cap < 0) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(cached_bat, sizeof cached_bat, "%s", ac ? _("AC: on") : _("AC: off"));
        snprintf(fields.battery, sizeof fields.battery, "%s", ac ? _("AC on") : _("AC off"));
        fields.power[0] = '\0';
        return;
    }
    /* TRANSLATORS: status bar: keep short. */
    snprintf(fields.battery, sizeof fields.battery, _("Bat %d%%"), cap);
    if (ac) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(cached_bat, sizeof cached_bat, _("Bat: %d%% (AC)"), cap);
        if (strcmp(state, "Charging") == 0) {
            /* TRANSLATORS: status bar: keep short. */
            snprintf(fields.power, sizeof fields.power, w > 0.1 ? _("charging, %.1f W") : _("charging"), w);
        } else {
            /* TRANSLATORS: status bar: keep short. */
            snprintf(fields.power, sizeof fields.power, "%s",
                     strcmp(state, "Full") == 0 ? _("AC, full") : _("AC"));
        }
    } else if (w > 0.1 && mins > 0) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(cached_bat, sizeof cached_bat, _("Bat: %d%% (%.1fW, %ldh%02ldm)"),
                 cap, w, mins / 60, mins % 60);
        snprintf(fields.power, sizeof fields.power, _("%.1f W, %ldh%02ldm"), w, mins / 60, mins % 60);
    } else if (w > 0.1) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(cached_bat, sizeof cached_bat, _("Bat: %d%% (%.1fW)"), cap, w);
        snprintf(fields.power, sizeof fields.power, "%.1f W", w);
    } else {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(cached_bat, sizeof cached_bat, _("Bat: %d%%"), cap);
        fields.power[0] = '\0';
    }
}

static pid_t wp_pid = -1;
static int wp_fd = -1;
static int wp_which; /* 0: sink, 1: source */
static char wp_buf[64];
static size_t wp_len;

static int wpctl_parse_line(const char *out, int *pct, int *muted)
{
    double v = 0;
    if (sscanf(out, "Volume: %lf", &v) == 1) {
        *pct = (int)(v * 100.0 + 0.5);
        *muted = strstr(out, "[MUTED]") != NULL;
        return 0;
    }
    return -1;
}

static void wpctl_reset(int which)
{
    if (which == 0) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(cached_audio, sizeof cached_audio, "%s", _("Vol: --"));
        snprintf(fields.volume, sizeof fields.volume, "%s", _("Vol --"));
    } else {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(fields.mic, sizeof fields.mic, "%s", _("Mic --"));
    }
}

static void wpctl_apply(int which, const char *out)
{
    int pct = 0, muted = 0;
    if (wpctl_parse_line(out, &pct, &muted) != 0) {
        wpctl_reset(which);
        return;
    }
    if (which == 0) {
        if (muted) {
            /* TRANSLATORS: status bar: keep short. */
            snprintf(cached_audio, sizeof cached_audio, _("Vol: MUTE(%d%%)"), pct);
            snprintf(fields.volume, sizeof fields.volume, "%s", _("Vol muted"));
        } else {
            /* TRANSLATORS: status bar: keep short. */
            snprintf(cached_audio, sizeof cached_audio, _("Vol: %d%%"), pct);
            snprintf(fields.volume, sizeof fields.volume, _("Vol %d%%"), pct);
        }
    } else {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(fields.mic, sizeof fields.mic, muted ? _("Mic muted") : _("Mic %d%%"), pct);
    }
}

static int wpctl_async_start(int which)
{
    int p[2];
    if (pipe2(p, O_CLOEXEC | O_NONBLOCK) < 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        int flags = fcntl(p[1], F_GETFL);
        if (flags >= 0) (void)fcntl(p[1], F_SETFL, flags & ~O_NONBLOCK);
        dup2(p[1], STDOUT_FILENO);
        close(p[1]);
        const char *node = which == 0 ? "@DEFAULT_AUDIO_SINK@" : "@DEFAULT_AUDIO_SOURCE@";
        execl("/usr/bin/wpctl", "wpctl", "get-volume", node, (char *)NULL);
        _exit(127);
    }
    close(p[1]);
    if (pid < 0) {
        close(p[0]);
        return -1;
    }
    wp_pid = pid;
    wp_fd = p[0];
    wp_which = which;
    wp_len = 0;
    wp_buf[0] = '\0';
    return 0;
}

static void wpctl_async_step(double now)
{
    if (wp_pid > 0) {
        int eof = 0;
        if (wp_fd >= 0) for (;;) {
            if (wp_len + 1 >= sizeof wp_buf) {
                char discard[64];
                ssize_t d = read(wp_fd, discard, sizeof discard);
                if (d == 0) { eof = 1; break; }
                if (d < 0) {
                    if (errno == EINTR) continue;
                    if (errno != EAGAIN && errno != EWOULDBLOCK) eof = 1;
                    break;
                }
                continue;
            }
            ssize_t n = read(wp_fd, wp_buf + wp_len, sizeof wp_buf - 1 - wp_len);
            if (n > 0) {
                wp_len += (size_t)n;
                wp_buf[wp_len] = '\0';
            } else if (n == 0) {
                eof = 1;
                break;
            } else {
                if (errno == EINTR) continue;
                if (errno != EAGAIN && errno != EWOULDBLOCK) eof = 1;
                break;
            }
        }
        if (eof && wp_fd >= 0) {
            close(wp_fd);
            wp_fd = -1;
            if (wp_len > 0) wpctl_apply(wp_which, wp_buf);
            else wpctl_reset(wp_which);
            wp_len = 0;
            wp_buf[0] = '\0';
        }
        if (wp_fd < 0) {
            /* Output read: reap the child once it has exited, never wait for it. */
            int st = 0;
            pid_t reaped = waitpid(wp_pid, &st, WNOHANG);
            if (reaped == wp_pid || (reaped < 0 && errno == ECHILD)) {
                int finished_which = wp_which;
                pid_t finished_pid = wp_pid;
                wp_pid = -1;
                if (reaped == finished_pid && (!WIFEXITED(st) || WEXITSTATUS(st) != 0)) {
                    wpctl_reset(finished_which);
                }
                if (finished_which == 0 && want_fields &&
                    access("/run/user/0/pipewire-0", F_OK) == 0 &&
                    access("/usr/bin/wpctl", X_OK) == 0) {
                    if (wpctl_async_start(1) < 0) wpctl_reset(1);
                }
            }
        }
        return;
    }
    if (access("/run/user/0/pipewire-0", F_OK) != 0) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(cached_audio, sizeof cached_audio, "%s", _("Vol: --"));
        snprintf(fields.volume, sizeof fields.volume, "%s", _("Vol --"));
        fields.mic[0] = '\0';
        last_audio_poll = now;
        audio_dirty = 0;
        return;
    }
    if (!audio_dirty && now - last_audio_poll < 5.0) return;
    last_audio_poll = now;
    audio_dirty = 0;
    if (access("/usr/bin/wpctl", X_OK) == 0) {
        if (wpctl_async_start(0) < 0) wpctl_reset(0);
    } else {
        wpctl_reset(0);
        if (want_fields) wpctl_reset(1);
    }
}

/* Synchronous single-node query used only after an explicit volume key press
 * so the immediate toast reflects the new level without blocking regular draws. */
static int wpctl_volume_sync(const char *node, int *pct, int *muted)
{
    char out[64] = "";
    int p[2], got = -1;
    if (pipe2(p, O_CLOEXEC) < 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        close(p[0]);
        dup2(p[1], STDOUT_FILENO);
        close(p[1]);
        execl("/usr/bin/wpctl", "wpctl", "get-volume", node, (char *)NULL);
        _exit(127);
    }
    close(p[1]);
    if (pid > 0) {
        ssize_t n = read(p[0], out, sizeof out - 1);
        if (n > 0) {
            out[n] = '\0';
            got = wpctl_parse_line(out, pct, muted);
        }
        waitpid(pid, NULL, 0);
    }
    close(p[0]);
    return got;
}

static void update_memory(void)
{
    FILE *in = fopen("/proc/meminfo", "re");
    char line[128];
    long long total = -1, avail = -1, swap = -1, swap_free = -1, v;
    while (in && fgets(line, sizeof line, in)) {
        if (sscanf(line, "MemTotal: %lld", &v) == 1) {
            total = v;
        } else if (sscanf(line, "MemAvailable: %lld", &v) == 1) {
            avail = v;
        } else if (sscanf(line, "SwapTotal: %lld", &v) == 1) {
            swap = v;
        } else if (sscanf(line, "SwapFree: %lld", &v) == 1) {
            swap_free = v;
        }
    }
    if (in) {
        fclose(in);
    }
    const double gib = 1024.0 * 1024.0; /* the file is in KiB */
    if (total > 0 && avail >= 0) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(fields.memory, sizeof fields.memory, _("RAM %.1f/%.1fG"), (total - avail) / gib, total / gib);
    } else {
        snprintf(fields.memory, sizeof fields.memory, "%s", _("RAM --"));
    }
    if (swap > 0 && swap_free >= 0) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(fields.swap, sizeof fields.swap, _("Swap %.1f/%.1fG"), (swap - swap_free) / gib, swap / gib);
    } else if (swap == 0) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(fields.swap, sizeof fields.swap, "%s", _("Swap none"));
    }
}

#ifndef HWMON_CLASS_DIR
#define HWMON_CLASS_DIR "/sys/class/hwmon"
#endif
#ifndef THERMAL_CLASS_DIR
#define THERMAL_CLASS_DIR "/sys/class/thermal"
#endif

static char cpu_temp_dir[512]; /* the chosen sensor's directory, or "" */
static char cpu_temp_attr[32]; /* and its millidegree attribute */
static int cpu_temp_probed;
static double cpu_temp_probed_at;

/* Millidegrees outside -300..1000 °C are not a reading. */
static int read_millidegrees(const char *dir, const char *attr, long long *out)
{
    int ok = 0;
    long long mdeg = power_supply_read_ll(dir, NULL, attr, &ok);
    if (!ok || mdeg <= -300000 || mdeg >= 1000000) return -1;
    *out = mdeg;
    return 0;
}

/* N of a sysfs entry named PREFIX<N>SUFFIX, or -1. */
static long sysfs_index(const char *name, const char *prefix, const char *suffix)
{
    size_t len = strlen(prefix);
    char *end = NULL;
    if (strncmp(name, prefix, len) != 0 || name[len] < '0' || name[len] > '9') return -1;
    errno = 0;
    long n = strtol(name + len, &end, 10);
    return errno || strcmp(end, suffix) != 0 ? -1 : n;
}

/* The CPU package temperature has no vendor-neutral marker in the kernel ABI:
 * coretemp's platform device and the x86_pkg_temp thermal zone carry only
 * names their drivers chose. The channel labels the hwmon drivers write are
 * the narrowest data there is, the same ones htop's linux/LibSensors.c maps
 * to the CPU package:
 *  - "Package id N": the package sensor of drivers/hwmon/coretemp.c (its
 *    other channels are "Core N"); the first package wins;
 *  - "Tdie": the real die temperature of drivers/hwmon/k10temp.c, preferred
 *    to "Tctl", a control value that may carry an offset
 *    (Documentation/hwmon/k10temp.rst).
 * Chip names are not matched. Without such a label, a thermal zone whose type
 * contains "cpu" (device-tree CPU zones: cpu-thermal, cpu0-thermal) is used.
 * hwmon devices, channels and zones go in numeric order. */
static int cpu_temp_label_rank(const char *label)
{
    if (strncmp(label, "Package id ", 11) == 0) return 3;
    if (strcmp(label, "Tdie") == 0) return 2;
    if (strcmp(label, "Tctl") == 0) return 1;
    return 0;
}

static void cpu_temp_probe(void)
{
    long best_rank = 0, best_dev = -1, best_chan = -1, best_zone = -1;
    long long mdeg;
    char dir[sizeof cpu_temp_dir], attr[sizeof cpu_temp_attr], text[64];
    struct dirent *e, *f;
    cpu_temp_dir[0] = '\0';
    DIR *hwmon = opendir(HWMON_CLASS_DIR);
    while (hwmon && (e = readdir(hwmon)) != NULL) {
        long dev = sysfs_index(e->d_name, "hwmon", "");
        int n = snprintf(dir, sizeof dir, "%s/%s", HWMON_CLASS_DIR, e->d_name);
        if (dev < 0 || n <= 0 || (size_t)n >= sizeof dir) continue;
        DIR *chip = opendir(dir);
        while (chip && (f = readdir(chip)) != NULL) {
            long chan = sysfs_index(f->d_name, "temp", "_label");
            if (chan < 0 || power_supply_read_line(dir, NULL, f->d_name, text, sizeof text) != 0) continue;
            long rank = cpu_temp_label_rank(text);
            if (rank == 0 || rank < best_rank ||
                (rank == best_rank && (dev > best_dev || (dev == best_dev && chan > best_chan)))) continue;
            int m = snprintf(attr, sizeof attr, "temp%ld_input", chan);
            if (m <= 0 || (size_t)m >= sizeof attr || read_millidegrees(dir, attr, &mdeg) != 0) continue;
            best_rank = rank;
            best_dev = dev;
            best_chan = chan;
            memcpy(cpu_temp_dir, dir, (size_t)n + 1);
            memcpy(cpu_temp_attr, attr, (size_t)m + 1);
        }
        if (chip) closedir(chip);
    }
    if (hwmon) closedir(hwmon);
    if (cpu_temp_dir[0]) return;
    DIR *thermal = opendir(THERMAL_CLASS_DIR);
    while (thermal && (e = readdir(thermal)) != NULL) {
        long zone = sysfs_index(e->d_name, "thermal_zone", "");
        if (zone < 0 || (best_zone >= 0 && zone > best_zone)) continue;
        int n = snprintf(dir, sizeof dir, "%s/%s", THERMAL_CLASS_DIR, e->d_name);
        if (n <= 0 || (size_t)n >= sizeof dir ||
            power_supply_read_line(dir, NULL, "type", text, sizeof text) != 0 ||
            strstr(text, "cpu") == NULL || read_millidegrees(dir, "temp", &mdeg) != 0) continue;
        best_zone = zone;
        memcpy(cpu_temp_dir, dir, (size_t)n + 1);
        snprintf(cpu_temp_attr, sizeof cpu_temp_attr, "%s", "temp");
    }
    if (thermal) closedir(thermal);
}

/* CPU use since the last poll, and the package temperature. */
static void update_cpu(double now)
{
    static unsigned long long last_total, last_idle;
    unsigned long long v[8];
    FILE *in = fopen("/proc/stat", "re");
    if (in && fscanf(in, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                     &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) == 8) {
        unsigned long long idle = v[3] + v[4], total = 0;
        for (int i = 0; i < 8; i++) {
            total += v[i];
        }
        if (last_total && total > last_total) {
            double busy = 1.0 - (double)(idle - last_idle) / (double)(total - last_total);
            /* TRANSLATORS: status bar: keep short. */
            snprintf(fields.cpu, sizeof fields.cpu, _("CPU %d%%"), (int)(busy * 100 + 0.5));
        } else {
            snprintf(fields.cpu, sizeof fields.cpu, "%s", _("CPU --"));
        }
        last_total = total;
        last_idle = idle;
    }
    if (in) {
        fclose(in);
    }
    /* Found once; while nothing is found (a driver not loaded yet), probed
     * again at most every 60 s, not on every poll. */
    if (!cpu_temp_dir[0] && (!cpu_temp_probed || now - cpu_temp_probed_at >= 60.0)) {
        cpu_temp_probed = 1;
        cpu_temp_probed_at = now;
        cpu_temp_probe();
    }
    long long mdeg;
    if (cpu_temp_dir[0] && read_millidegrees(cpu_temp_dir, cpu_temp_attr, &mdeg) == 0) {
        snprintf(fields.temp, sizeof fields.temp, "%d°C", (int)(mdeg / 1000));
    } else {
        /* No reading: show nothing; a vanished sensor (driver unbound,
         * hwmon renumbered) is looked for again at the next probe. */
        cpu_temp_dir[0] = '\0';
        fields.temp[0] = '\0';
    }
}

#ifdef CONFIG_NETWORKMANAGER
static GDBusConnection *bt_bus;
static int bt_in_flight;
static int bt_wanted; /* Bluetooth is on: a reply that comes after it was turned off is dropped */

static void bt_objects_ready(GObject *source, GAsyncResult *res, gpointer user_data)
{
    (void)user_data;
    bt_in_flight = 0;
    GVariant *reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res, NULL);
    if (!bt_wanted) {
        if (reply) g_variant_unref(reply);
        return;
    }
    if (!reply) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(fields.bluetooth, sizeof fields.bluetooth, "%s", _("BT off"));
        snprintf(fields.bt_device, sizeof fields.bt_device, "%s", _("starting"));
        snprintf(cached_bt, sizeof cached_bt, "%s", _("BT: off"));
        return;
    }
    int has_adapter = 0, powered = 0, nconnected = 0, dev_pct = -1;
    char dev_name[48] = "";
    GVariantIter *objs = NULL;
    const gchar *obj_path;
    GVariant *ifaces;
    g_variant_get(reply, "(a{oa{sa{sv}}})", &objs);
    while (g_variant_iter_next(objs, "{&o@a{sa{sv}}}", &obj_path, &ifaces)) {
        GVariant *adapter = g_variant_lookup_value(ifaces, "org.bluez.Adapter1", G_VARIANT_TYPE_VARDICT);
        if (adapter) {
            gboolean p = FALSE;
            has_adapter = 1;
            if (g_variant_lookup(adapter, "Powered", "b", &p) && p) powered = 1;
            g_variant_unref(adapter);
        }
        GVariant *dev = g_variant_lookup_value(ifaces, "org.bluez.Device1", G_VARIANT_TYPE_VARDICT);
        if (dev) {
            gboolean conn = FALSE;
            if (g_variant_lookup(dev, "Connected", "b", &conn) && conn) {
                const gchar *alias = NULL;
                if (nconnected == 0 && (g_variant_lookup(dev, "Alias", "&s", &alias) ||
                                        g_variant_lookup(dev, "Name", "&s", &alias)) && alias) {
                    snprintf(dev_name, sizeof dev_name, "%s", alias);
                }
                GVariant *bat = g_variant_lookup_value(ifaces, "org.bluez.Battery1", G_VARIANT_TYPE_VARDICT);
                if (bat) {
                    guchar pct = 0;
                    if (nconnected == 0 && g_variant_lookup(bat, "Percentage", "y", &pct)) dev_pct = pct;
                    g_variant_unref(bat);
                }
                nconnected++;
            }
            g_variant_unref(dev);
        }
        g_variant_unref(ifaces);
    }
    g_variant_iter_free(objs);
    g_variant_unref(reply);
    if (!has_adapter || !powered) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(fields.bluetooth, sizeof fields.bluetooth, "%s", _("BT off"));
        snprintf(fields.bt_device, sizeof fields.bt_device, "%s",
                 has_adapter ? _("unpowered") : _("no adapter"));
        snprintf(cached_bt, sizeof cached_bt, "%s", _("BT: off"));
    } else if (nconnected == 0) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(fields.bluetooth, sizeof fields.bluetooth, "%s", _("BT on"));
        snprintf(fields.bt_device, sizeof fields.bt_device, "%s", _("idle"));
        snprintf(cached_bt, sizeof cached_bt, "%s", _("BT: on"));
    } else {
        if (dev_pct >= 0 && nconnected == 1) {
            /* TRANSLATORS: status bar: keep short. */
            snprintf(fields.bluetooth, sizeof fields.bluetooth, _("BT %d%%"), dev_pct);
        } else if (nconnected > 1) {
            /* TRANSLATORS: status bar: keep short. */
            snprintf(fields.bluetooth, sizeof fields.bluetooth, _("BT (%d)"), nconnected);
        } else {
            /* TRANSLATORS: status bar: keep short. */
            snprintf(fields.bluetooth, sizeof fields.bluetooth, "%s", _("BT on"));
        }
        /* TRANSLATORS: status bar: keep short. */
        snprintf(fields.bt_device, sizeof fields.bt_device, "%s",
                 dev_name[0] ? dev_name : _("connected"));
        snprintf(cached_bt, sizeof cached_bt, _("BT: %s"),
                 dev_name[0] ? dev_name : _("connected"));
    }
}
#else
/* Read actual adapter power state without D-Bus/libnm: enumerate /sys/class/bluetooth
 * hciN adapters and query each via HCI GETDEVINFO (or rfkill soft/hard block if HCI
 * socket is unavailable). Returns 1 powered, 0 off/no adapter, -1 indeterminate. */
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31 /* Linux's protocol family number (libc headers may lack it) */
#endif
#ifndef BTPROTO_HCI
#define BTPROTO_HCI 1
#endif

static int bt_sysfs_state(int *has_adapter_out)
{
    DIR *d = opendir("/sys/class/bluetooth");
    if (!d) {
        if (errno == ENOENT) {
            *has_adapter_out = 0;
            return 0;
        }
        return -1;
    }
    int has_adapter = 0, any_up = 0, known = 0;
    int hci_fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strncmp(e->d_name, "hci", 3) != 0) continue;
        char *end = NULL;
        errno = 0;
        unsigned long id = strtoul(e->d_name + 3, &end, 10);
        if (errno || end == e->d_name + 3 || *end != '\0' || id > 0xFFFFu) continue;
        has_adapter = 1;
        if (hci_fd >= 0) {
            /* The kernel's HCIGETDEVINFO ioctl (the BlueZ HCI socket): its struct
             * hci_dev_info is 92 bytes, dev_id, name, bdaddr, then flags (bit 0 =
             * HCI_UP). The buffer below is larger, so the kernel's copy fits. */
            struct {
                uint16_t dev_id;
                char name[8];
                uint8_t bdaddr[6];
                uint32_t flags;
                uint8_t pad[96];
            } di;
            memset(&di, 0, sizeof di);
            di.dev_id = (uint16_t)id;
            if (ioctl(hci_fd, _IOR('H', 211, int), &di) == 0) {
                known = 1;
                if (di.flags & 1u) any_up = 1;
                continue;
            }
        }
        /* Fallback when AF_BLUETOOTH is unavailable: check adapter rfkill state. */
        char rfdir[320];
        snprintf(rfdir, sizeof rfdir, "/sys/class/bluetooth/%.240s", e->d_name);
        DIR *ad = opendir(rfdir);
        struct dirent *ae;
        while (ad && (ae = readdir(ad)) != NULL) {
            if (strncmp(ae->d_name, "rfkill", 6) != 0) continue;
            char sbuf[16], hbuf[16];
            if (power_supply_read_line(rfdir, ae->d_name, "soft", sbuf, sizeof sbuf) == 0 &&
                power_supply_read_line(rfdir, ae->d_name, "hard", hbuf, sizeof hbuf) == 0 &&
                (strcmp(sbuf, "1") == 0 || strcmp(hbuf, "1") == 0)) {
                known = 1; /* definitely off when rfkill-blocked */
            }
        }
        if (ad) closedir(ad);
    }
    if (hci_fd >= 0) close(hci_fd);
    closedir(d);
    *has_adapter_out = has_adapter;
    if (!has_adapter) return 0;
    if (any_up) return 1;
    return known ? 0 : -1;
}
#endif

static void update_bluetooth(double now)
{
    int enabled = rc_has("service_bluetooth");
    if (!enabled || access("/usr/lib/bluetooth/bluetoothd", X_OK) != 0) {
#ifdef CONFIG_NETWORKMANAGER
        bt_wanted = 0;
#endif
        cached_bt[0] = fields.bluetooth[0] = fields.bt_device[0] = '\0';
        last_bt_poll = now;
        return;
    }
#ifdef CONFIG_NETWORKMANAGER
    while (g_main_context_pending(NULL)) {
        g_main_context_iteration(NULL, FALSE);
    }
    if (bt_in_flight || (last_bt_poll >= 0.0 && now - last_bt_poll < 5.0)) {
        return;
    }
    last_bt_poll = now;
    bt_wanted = 1;
    if (!bt_bus) {
        bt_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    }
    if (!bt_bus) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(fields.bluetooth, sizeof fields.bluetooth, "%s", _("BT off"));
        snprintf(fields.bt_device, sizeof fields.bt_device, "%s", _("starting"));
        snprintf(cached_bt, sizeof cached_bt, "%s", _("BT: off"));
        return;
    }
    bt_in_flight = 1;
    g_dbus_connection_call(bt_bus, "org.bluez", "/",
        "org.freedesktop.DBus.ObjectManager", "GetManagedObjects", NULL,
        G_VARIANT_TYPE("(a{oa{sa{sv}}})"), G_DBUS_CALL_FLAGS_NONE, 150, NULL,
        bt_objects_ready, NULL);
    while (g_main_context_pending(NULL)) {
        g_main_context_iteration(NULL, FALSE);
    }
#else
    if (last_bt_poll >= 0.0 && now - last_bt_poll < 5.0) {
        return;
    }
    last_bt_poll = now;
    int has_adapter = 0;
    int st = bt_sysfs_state(&has_adapter);
    if (st == 1) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(fields.bluetooth, sizeof fields.bluetooth, "%s", _("BT on"));
        snprintf(fields.bt_device, sizeof fields.bt_device, "%s", _("enabled")); /* no BlueZ: devices unknown */
        snprintf(cached_bt, sizeof cached_bt, "%s", _("BT: on"));
    } else if (st == 0) {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(fields.bluetooth, sizeof fields.bluetooth, "%s", _("BT off"));
        snprintf(fields.bt_device, sizeof fields.bt_device, "%s",
                 has_adapter ? _("unpowered") : _("no adapter"));
        snprintf(cached_bt, sizeof cached_bt, "%s", _("BT: off"));
    } else {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(fields.bluetooth, sizeof fields.bluetooth, "%s", _("BT --"));
        fields.bt_device[0] = '\0';
        snprintf(cached_bt, sizeof cached_bt, "%s", _("BT: --"));
    }
#endif
}

static void poll_status(void)
{
    double now = uptime();
    const char *lang = base_language();
    if (strcmp(lang, last_lang) != 0) {
        snprintf(last_lang, sizeof last_lang, "%s", lang);
        last_poll = -10.0;
        last_bat_poll = -10.0;
        last_audio_poll = -10.0;
        last_bt_poll = -10.0;
        audio_dirty = 1;
    }
    /* Always drain completed async wpctl/D-Bus replies without blocking. */
    wpctl_async_step(now);
#ifdef CONFIG_NETWORKMANAGER
    if (bt_in_flight) {
        while (g_main_context_pending(NULL)) {
            g_main_context_iteration(NULL, FALSE);
        }
    }
#endif
    if (now - last_poll >= 2.0) {
        last_poll = now;
        update_network();
        update_bluetooth(now);
        if (last_bat_poll < 0.0 || now - last_bat_poll >= 10.0) {
            last_bat_poll = now;
            update_battery();
        }
        if (want_fields) {
            update_memory();
            update_cpu(now);
        }
    }
}

int base_audio_key(int action_key, char *toast, size_t size)
{
    if (access("/run/user/0/pipewire-0", F_OK) != 0) {
        return -1;
    }
    const char *args[5] = { "wpctl", NULL, "@DEFAULT_AUDIO_SINK@", NULL, NULL };
    if (action_key == K_VOL_UP) {
        pid_t upid = fork();
        if (upid == 0) {
            execl("/usr/bin/wpctl", "wpctl", "set-mute", "@DEFAULT_AUDIO_SINK@", "0", (char *)NULL);
            _exit(127);
        }
        if (upid > 0) waitpid(upid, NULL, 0);
        args[1] = "set-volume";
        args[2] = "-l";
        args[3] = "1.0";
        args[4] = "@DEFAULT_AUDIO_SINK@";
    } else if (action_key == K_VOL_DOWN) {
        args[1] = "set-volume";
        args[3] = "5%-";
    } else if (action_key == K_VOL_MUTE) {
        args[1] = "set-mute";
        args[3] = "toggle";
    } else if (action_key == K_MIC_MUTE) {
        args[1] = "set-mute";
        args[2] = "@DEFAULT_AUDIO_SOURCE@";
        args[3] = "toggle";
    } else {
        return -1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        if (action_key == K_VOL_UP) {
            execl("/usr/bin/wpctl", "wpctl", "set-volume", "-l", "1.0",
                  "@DEFAULT_AUDIO_SINK@", "5%+", (char *)NULL);
        } else {
            execl("/usr/bin/wpctl", args[0], args[1], args[2], args[3], (char *)NULL);
        }
        _exit(127);
    }
    if (pid > 0) {
        waitpid(pid, NULL, 0);
        int pct = 0, muted = 0;
        const char *node = action_key == K_MIC_MUTE ? "@DEFAULT_AUDIO_SOURCE@" : "@DEFAULT_AUDIO_SINK@";
        if (wpctl_volume_sync(node, &pct, &muted) == 0) {
            char line[64];
            snprintf(line, sizeof line, "Volume: %.2f%s", pct / 100.0, muted ? " [MUTED]" : "");
            wpctl_apply(action_key == K_MIC_MUTE ? 1 : 0, line);
        } else {
            wpctl_reset(action_key == K_MIC_MUTE ? 1 : 0);
        }
        audio_dirty = 1;
        last_audio_poll = uptime();
    }
    if (toast && size) {
        snprintf(toast, size, " [%s] ",
                 action_key == K_MIC_MUTE && fields.mic[0] ? fields.mic : cached_audio);
    }
    return pid > 0 ? 0 : -1;
}

/* The local time, in the time zone of /etc/localtime as it is now: tzset
 * reads it again when /etc/localtime changes (settings or automatic time zone),
 * checked at most every 2 s rather than on every frame. */
static struct tm *local_now(struct tm *buf)
{
    static int tz_init;
    static double tz_checked = -10.0;
    static dev_t tz_dev;
    static ino_t tz_ino;
    static struct timespec tz_mtim;
    double now = uptime();
    if (!tz_init || now - tz_checked >= 2.0) {
        tz_checked = now;
        struct stat st;
        if (stat("/etc/localtime", &st) == 0) {
            if (!tz_init || st.st_dev != tz_dev || st.st_ino != tz_ino ||
                st.st_mtim.tv_sec != tz_mtim.tv_sec || st.st_mtim.tv_nsec != tz_mtim.tv_nsec) {
                tz_dev = st.st_dev;
                tz_ino = st.st_ino;
                tz_mtim = st.st_mtim;
                tz_init = 1;
                tzset();
            }
        } else if (!tz_init) {
            tz_init = 1;
            tzset();
        }
    }
    time_t t = time(NULL);
    return localtime_r(&t, buf);
}

void base_status(const char *ime_tag, char *out, size_t size)
{
    poll_status();
    struct tm tm_buf;
    struct tm *tm = local_now(&tm_buf);
    char clk[32] = "--:--";
    if (tm != NULL) {
        strftime(clk, sizeof clk, "%Y-%m-%d %H:%M", tm);
    }

    char bt_part[80] = "";
    if (cached_bt[0] != '\0') {
        snprintf(bt_part, sizeof bt_part, "  |  %s", cached_bt);
    }
    if (ime_tag != NULL && ime_tag[0] != '\0') {
        /* TRANSLATORS: status bar: keep short. */
        snprintf(out, size, "%s: [%s]  |  %s%s  |  %s  |  %s  |  %s",
                 _("IME"), ime_tag, cached_audio, bt_part, cached_network, cached_bat, clk);
    } else {
        snprintf(out, size, "%s%s  |  %s  |  %s  |  %s",
                 cached_audio, bt_part, cached_network, cached_bat, clk);
    }
}

void base_status_fields(struct status_fields *out)
{
    if (!want_fields) {
        want_fields = 1;
        last_poll = -10.0; /* read the microphone, memory and CPU now */
        audio_dirty = 1;
    }
    poll_status();
    struct tm tm_buf;
    struct tm *tm = local_now(&tm_buf);
    if (tm != NULL) {
        strftime(fields.time, sizeof fields.time, "%H:%M", tm);
        strftime(fields.date, sizeof fields.date, "%a %Y-%m-%d", tm);
    }
    *out = fields;
}
