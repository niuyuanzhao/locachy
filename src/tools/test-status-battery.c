/* Battery status from temporary power_supply fixtures, or --live read-only;
 * the CPU temperature sensor choice from temporary hwmon and thermal fixtures;
 * the update taking effect (update-state.h) from fixture state files, as the
 * top bar's block and its compact line show it. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *fixture_supply_dir;
static const char *hwmon_dir = "/nonexistent";
static const char *thermal_dir = "/nonexistent";
#define HWMON_CLASS_DIR hwmon_dir
#define THERMAL_CLASS_DIR thermal_dir
/* No rc.conf: rc_has finds nothing, never the host's file. */
#define RC_CONF "/nonexistent/locachy-test-rc.conf"
static char update_fixture[1100] = "/nonexistent/update-state";
#define STATUS_UPDATE_STATE update_fixture
#include "../base/rc.c"
#include "../base/status.c"
#include "../base/update-state.c"
#include "../base/power-supply.c"
#include "i18n-stub.h"

static char fixture[1024];

static void scenario(const char *root, const char *name)
{
    int n = snprintf(fixture, sizeof fixture, "%s/%s", root, name);
    assert(n > 0 && (size_t)n < sizeof fixture);
    assert(mkdir(fixture, 0700) == 0);
    fixture_supply_dir = fixture;
    assert(setenv("LOCACHY_POWER_SUPPLY_DIR", fixture_supply_dir, 1) == 0);
}

static void put_at(const char *base, const char *name, const char *attribute, const char *value)
{
    char path[1400];
    int n = snprintf(path, sizeof path, "%s/%s", base, name);
    assert(n > 0 && (size_t)n < sizeof path);
    assert(mkdir(path, 0700) == 0 || errno == EEXIST);
    n = snprintf(path, sizeof path, "%s/%s/%s", base, name, attribute);
    assert(n > 0 && (size_t)n < sizeof path);
    FILE *f = fopen(path, "w");
    assert(f && fprintf(f, "%s\n", value) > 0 && fclose(f) == 0);
}

static void put(const char *name, const char *attribute, const char *value)
{
    put_at(fixture_supply_dir, name, attribute, value);
}

static char hwmon_fixture[1100], thermal_fixture[1100];

static void temp_scenario(const char *root, const char *name)
{
    scenario(root, name);
    int n = snprintf(hwmon_fixture, sizeof hwmon_fixture, "%s/hwmon", fixture);
    assert(n > 0 && (size_t)n < sizeof hwmon_fixture && mkdir(hwmon_fixture, 0700) == 0);
    n = snprintf(thermal_fixture, sizeof thermal_fixture, "%s/thermal", fixture);
    assert(n > 0 && (size_t)n < sizeof thermal_fixture && mkdir(thermal_fixture, 0700) == 0);
    hwmon_dir = hwmon_fixture;
    thermal_dir = thermal_fixture;
    cpu_temp_dir[0] = '\0'; /* a new machine: probe afresh */
    cpu_temp_probed_at = -60.0;
}

static void check_temp(double now, const char *expected)
{
    update_cpu(now);
    if (strcmp(fields.temp, expected))
        fprintf(stderr, "temperature: got '%s', expected '%s'\n", fields.temp, expected);
    assert(strcmp(fields.temp, expected) == 0);
}

static void check(const char *battery, const char *power)
{
    update_battery();
    if (strcmp(fields.battery, battery) || strcmp(fields.power, power))
        fprintf(stderr, "got %s | %s, expected %s | %s\n", fields.battery, fields.power, battery, power);
    assert(strcmp(fields.battery, battery) == 0);
    assert(strcmp(fields.power, power) == 0);
}

/* The update state file text (NULL: none) as read, and as the top bar's
 * block shows it: what base_update_state returns, its step, the title and
 * the detail. */
static void update_case(const char *text, int want_ret, enum update_step want_step, const char *top, const char *detail)
{
    unlink(update_fixture);
    if (text) {
        FILE *f = fopen(update_fixture, "w");
        assert(f && fputs(text, f) >= 0 && fclose(f) == 0);
    }
    struct update_state s;
    char t[24], d[48];
    int ret = base_update_state(update_fixture, &s);
    base_update_badge(&s, t, sizeof t, d, sizeof d);
    if (ret != want_ret || s.step != want_step || strcmp(t, top) || strcmp(d, detail)) {
        printf("FAIL update state %s: got %d, step %d, \"%s\" / \"%s\"; expected %d, step %d, \"%s\" / \"%s\"\n",
               text ? text : "(no file)", ret, (int)s.step, t, d, want_ret, (int)want_step, top, detail);
        exit(1);
    }
}

static void update_cases(const char *root)
{
    int n = snprintf(update_fixture, sizeof update_fixture, "%s/update-state", root);
    assert(n > 0 && (size_t)n < sizeof update_fixture);
    update_case(NULL, 0, UPDATE_NONE, "", "");
    update_case("state=idle\r\nrestarted=\n", 1, UPDATE_IDLE, "", "");
    update_case("state=services\nrestarted=network\nstale_programs=foot,firefox\n", 1, UPDATE_SERVICES, "Update", "2 to reopen");
    update_case("state=services\nrestarted=network\nstale_programs=\n", 1, UPDATE_SERVICES, "Update", "services restarted");
    update_case("state=waiting_init\nblockers=job:pkg-apply\n", 1, UPDATE_WAITING_INIT, "Update", "waiting for 1");
    update_case("state=waiting_init\nblockers=\n", 1, UPDATE_WAITING_INIT, "Update", "pending");
    update_case("state=waiting_restart\nkernel=6.14.2 6.14.3\nrestart_why=kernel\nmethod=kexec\n"
                "blockers=program:foot,,ssh:nyz,compute:env-dev\n", 1, UPDATE_WAITING_RESTART, "Update", "waiting for 3");
    update_case("state=swapping\nmethod=reboot\n", 1, UPDATE_SWAPPING, "Update", "switching");
    update_case("state=failed\nerror=execve failed: Exec format error\n", 1, UPDATE_FAILED, "Update", "failed");
    update_case("state=later\n", -1, UPDATE_UNREADABLE, "Update", "state unknown");
    update_case("state=idle \n", -1, UPDATE_UNREADABLE, "Update", "state unknown");
    update_case("no state here\n\x01\x02\n=idle\n", -1, UPDATE_UNREADABLE, "Update", "state unknown");
    update_case("", -1, UPDATE_UNREADABLE, "Update", "state unknown");
    puts("PASS update state: none without a file, nothing when idle; services, waiting_init, waiting_restart, "
         "swapping and failed as the bar's block; an unknown state, an empty or a garbled file: state unknown");

    /* Every field as written: the rest of the line after the first '=';
     * unknown keys ignored; a list counted whole though cut to its buffer. */
    FILE *f = fopen(update_fixture, "w");
    assert(f);
    fputs("# process 1's\nfuture=ignored\nstate=waiting_restart\nkernel=6.14.2-1-cachyos 6.14.3-1-cachyos\n"
          "restart_why=service:system_bus\nmethod=reboot\nmethod_reason=kexec would not keep the TPM unlock (PCR 11)\n"
          "error=a=b\nblockers=", f);
    for (int i = 0; i < 300; i++) fprintf(f, "%sprogram:p%d", i ? "," : "", i);
    fputs("\n", f);
    assert(fclose(f) == 0);
    struct update_state s;
    assert(base_update_state(update_fixture, &s) == 1 && s.step == UPDATE_WAITING_RESTART && !s.manual);
    assert(!strcmp(s.kernel, "6.14.2-1-cachyos 6.14.3-1-cachyos") && !strcmp(s.restart_why, "service:system_bus"));
    assert(!strcmp(s.method, "reboot") && !strcmp(s.method_reason, "kexec would not keep the TPM unlock (PCR 11)"));
    assert(!strcmp(s.error, "a=b") && s.nblockers == 300 && !strncmp(s.blockers, "program:p0,program:p1,", 22));
    assert(s.written.tv_sec > 0);
    char t[24], d[48], line[2048];
    base_update_badge(&s, t, sizeof t, d, sizeof d);
    assert(!strcmp(d, "waiting for 300"));
    base_update_line(&s, line, sizeof line);
    static const char start[] = "Update: service system_bus changed (it does not restart while you work); a full restart "
                                "(kexec would not keep the TPM unlock (PCR 11)) once nothing of yours is open. Waiting for: "
                                "program p0, program p1, ";
    assert(!strncmp(line, start, sizeof start - 1));
    puts("PASS update state fields: values whole after the first '=', unknown keys ignored, 300 blockers counted");

    /* A directory where the file should be: cannot be read, said so. */
    unlink(update_fixture);
    assert(mkdir(update_fixture, 0700) == 0);
    assert(base_update_state(update_fixture, &s) == -1 && s.step == UPDATE_UNREADABLE);
    assert(rmdir(update_fixture) == 0);

    /* The compact line (a small bar) carries the block first; nothing when idle. */
    char out[512];
    f = fopen(update_fixture, "w");
    assert(f && fputs("state=waiting_restart\nblockers=program:foot,ssh:nyz\n", f) >= 0 && fclose(f) == 0);
    base_status(NULL, out, sizeof out);
    assert(!strncmp(out, "Update: waiting for 2  |  ", 26));
    struct status_fields fl;
    (void)base_status_fields(&fl);
    assert(!strcmp(fl.update, "Update") && !strcmp(fl.update_detail, "waiting for 2"));
    assert(strlen(fl.date) == 10 && fl.date[4] == '-' && fl.date[7] == '-');
    assert(strlen(fl.time) > 6 && fl.time[2] == ':' && fl.time[5] == ' ' && fl.time[6] != '\0');
    f = fopen(update_fixture, "w");
    assert(f && fputs("state=idle\n", f) >= 0 && fclose(f) == 0);
    base_status(NULL, out, sizeof out);
    assert(!strstr(out, "Update"));
    assert(base_status_fields(&fl) == 1 && !fl.update[0] && !fl.update_detail[0]);
    unlink(update_fixture);
    puts("PASS update in the status: the compact line and the bar's fields while not idle, nothing when idle");
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "--live")) {
        assert(unsetenv("LOCACHY_POWER_SUPPLY_DIR") == 0);
        update_battery();
        printf("%s\n%s | %s\n", cached_bat, fields.battery, fields.power);
        return 0;
    }
    const char *root = argv[1];
    assert(mkdir(root, 0700) == 0);
    scenario(root, "bat1-ac");
    put("BAT1", "type", "Battery");
    put("BAT1", "capacity", "99");
    put("BAT1", "status", "Not charging");
    put("AC", "type", "Mains");
    put("AC", "online", "1");
    check("Bat 99%", "AC");
    puts("PASS BAT1 works without BAT0");

    scenario(root, "usb-charging");
    put("CMB2", "type", "Battery");
    put("CMB2", "capacity", "42");
    put("CMB2", "status", "Charging");
    put("CMB2", "power_now", "12500000");
    put("ucsi-source-psy-USBC000:001", "type", "USB_PD");
    put("ucsi-source-psy-USBC000:001", "online", "1");
    check("Bat 42%", "charging, 12.5 W");
    puts("PASS USB-C power and arbitrary supply names");

    scenario(root, "discharging");
    put("BAT0", "type", "Battery");
    put("BAT0", "capacity", "50");
    put("BAT0", "status", "Discharging");
    put("BAT0", "energy_now", "20000000");
    put("BAT0", "energy_full", "40000000");
    put("BAT0", "power_now", "5000000");
    check("Bat 50%", "5.0 W, 4h00m");
    puts("PASS existing watt and runtime display preserved");

    scenario(root, "charge-units");
    put("BAT2", "type", "Battery");
    put("BAT2", "charge_now", "2000000");
    put("BAT2", "charge_full", "4000000");
    put("BAT2", "voltage_min_design", "10000000");
    put("BAT2", "voltage_now", "10000000");
    put("BAT2", "current_now", "500000");
    check("Bat 50%", "5.0 W, 4h00m");
    puts("PASS charge/current drivers converted to energy/power");

    /* sbs-battery: no power_now, and a current signed by its direction. */
    scenario(root, "signed-current");
    put("sbs-12-000b", "type", "Battery");
    put("sbs-12-000b", "status", "Discharging");
    put("sbs-12-000b", "energy_now", "20000000");
    put("sbs-12-000b", "energy_full", "40000000");
    put("sbs-12-000b", "voltage_now", "4000000");
    put("sbs-12-000b", "current_now", "-1250000");
    check("Bat 50%", "5.0 W, 4h00m");
    put("CROS_USBPD_CHARGER0", "type", "USB");
    put("CROS_USBPD_CHARGER0", "online", "1");
    put("sbs-12-000b", "status", "Charging");
    put("sbs-12-000b", "current_now", "2500000");
    check("Bat 50%", "charging, 10.0 W");
    put("sbs-12-000b", "power_now", "-7000000");
    check("Bat 50%", "charging, 7.0 W");
    puts("PASS a signed current or power is what flows; the status says which way");

    scenario(root, "two-batteries");
    put("BAT0", "type", "Battery");
    put("BAT0", "capacity", "50");
    put("BAT0", "energy_now", "20000000");
    put("BAT0", "energy_full", "40000000");
    put("BAT0", "power_now", "5000000");
    put("BAT1", "type", "Battery");
    put("BAT1", "capacity", "100");
    put("BAT1", "energy_now", "60000000");
    put("BAT1", "energy_full", "60000000");
    put("BAT1", "power_now", "5000000");
    check("Bat 80%", "10.0 W, 8h00m");
    puts("PASS multiple batteries weighted by energy, not first node");

    scenario(root, "peripheral");
    put("BAT1", "type", "Battery");
    put("BAT1", "capacity", "60");
    put("mouse-battery", "type", "Battery");
    put("mouse-battery", "scope", "Device");
    put("mouse-battery", "capacity", "5");
    put("BAT2", "type", "Battery");
    put("BAT2", "present", "0");
    put("BAT2", "capacity", "0");
    check("Bat 60%", "");
    puts("PASS absent and peripheral batteries excluded");

    scenario(root, "full-no-mains");
    put("pack", "type", "Battery");
    put("pack", "capacity", "100");
    put("pack", "status", "Full");
    check("Bat 100%", "AC, full");
    puts("PASS status fallback when no online attribute exists");

    scenario(root, "no-battery");
    put("ADP1", "type", "Mains");
    put("ADP1", "online", "1");
    check("AC on", "");
    put("ADP1", "online", "0");
    check("AC off", "");
    puts("PASS desktop AC-only state and unplug refresh");

    scenario(root, "malformed");
    put("BAT1", "type", "Battery");
    put("BAT1", "capacity", "garbage");
    put("BAT1", "power_now", "-1");
    check("AC off", "");
    put("BAT1", "capacity", "65");
    check("Bat 65%", "");
    puts("PASS invalid values do not become zero capacity; later reads recover");

    scenario(root, "peripheral-usb-online");
    put("BAT0", "type", "Battery");
    put("BAT0", "capacity", "70");
    put("BAT0", "status", "Discharging");
    put("BAT0", "energy_now", "28000000");
    put("BAT0", "energy_full", "40000000");
    put("BAT0", "power_now", "7000000");
    put("AC", "type", "Mains");
    put("AC", "online", "0");
    put("hid-dock-charger", "type", "USB");
    put("hid-dock-charger", "scope", "Device");
    put("hid-dock-charger", "online", "1");
    check("Bat 70%", "7.0 W, 4h00m");
    assert(strstr(cached_bat, "(AC)") == NULL);
    puts("PASS an online peripheral (scope Device) supply is not AC when the system Mains is offline");

    /* update_cpu also reads the real /proc/stat; only the temperature is checked. */
    temp_scenario(root, "temp-coretemp");
    put_at(hwmon_dir, "hwmon0", "temp1_label", "Composite");
    put_at(hwmon_dir, "hwmon0", "temp1_input", "38850");
    put_at(hwmon_dir, "hwmon1", "temp1_label", "Package id 0");
    put_at(hwmon_dir, "hwmon1", "temp1_input", "55000");
    put_at(hwmon_dir, "hwmon1", "temp2_label", "Core 0");
    put_at(hwmon_dir, "hwmon1", "temp2_input", "51000");
    put_at(hwmon_dir, "hwmon10", "temp1_label", "Package id 1");
    put_at(hwmon_dir, "hwmon10", "temp1_input", "70000");
    put_at(thermal_dir, "thermal_zone0", "type", "cpu-thermal");
    put_at(thermal_dir, "thermal_zone0", "temp", "99000");
    check_temp(0, "55°C");
    puts("PASS CPU temperature: the first 'Package id' channel, not a core, an NVMe sensor or a zone");

    temp_scenario(root, "temp-tdie");
    put_at(hwmon_dir, "hwmon0", "temp1_label", "Tctl");
    put_at(hwmon_dir, "hwmon0", "temp1_input", "75000");
    put_at(hwmon_dir, "hwmon0", "temp2_label", "Tdie");
    put_at(hwmon_dir, "hwmon0", "temp2_input", "48000");
    put_at(hwmon_dir, "hwmon0", "temp3_label", "Tccd1");
    put_at(hwmon_dir, "hwmon0", "temp3_input", "46000");
    check_temp(0, "48°C");
    puts("PASS CPU temperature: Tdie preferred to Tctl");

    temp_scenario(root, "temp-tctl");
    put_at(hwmon_dir, "hwmon2", "temp1_label", "Tctl");
    put_at(hwmon_dir, "hwmon2", "temp1_input", "62000");
    check_temp(0, "62°C");
    puts("PASS CPU temperature: Tctl when it is the only package channel");

    temp_scenario(root, "temp-thermal-zone");
    put_at(hwmon_dir, "hwmon0", "temp1_input", "60000"); /* a zone's own hwmon: no label */
    put_at(hwmon_dir, "hwmon0", "name", "cpu_thermal");
    put_at(thermal_dir, "thermal_zone0", "type", "gpu-thermal");
    put_at(thermal_dir, "thermal_zone0", "temp", "60000");
    put_at(thermal_dir, "thermal_zone1", "type", "cpu-thermal");
    put_at(thermal_dir, "thermal_zone1", "temp", "47000");
    put_at(thermal_dir, "thermal_zone12", "type", "cpu1-thermal");
    put_at(thermal_dir, "thermal_zone12", "temp", "52000");
    check_temp(0, "47°C");
    puts("PASS CPU temperature: a thermal zone whose type contains cpu when no hwmon label matches");

    temp_scenario(root, "temp-none");
    put_at(hwmon_dir, "hwmon0", "temp1_label", "Composite");
    put_at(hwmon_dir, "hwmon0", "temp1_input", "38850");
    put_at(thermal_dir, "thermal_zone0", "type", "acpitz");
    put_at(thermal_dir, "thermal_zone0", "temp", "40000");
    check_temp(0, "");
    put_at(hwmon_dir, "hwmon3", "temp1_label", "Package id 0");
    put_at(hwmon_dir, "hwmon3", "temp1_input", "44000");
    check_temp(30, "");
    check_temp(61, "44°C");
    puts("PASS CPU temperature: blank without a sensor; probed again after 60 s, not on every poll");

    update_cases(root);
    puts("ALL PASSED");
    return 0;
}
