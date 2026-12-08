/* Settings must preserve every service and unrelated line when saving its
 * own keys: previously its fixed array silently truncated a long rc.conf.
 * test-settings-save FILE: a new scratch file, built in as RC_CONF (with
 * base/rc.c), so reads and transactions never reach the host rc.conf. */
#include <signal.h>
#include <stddef.h>

static int settings_kill(pid_t pid, int sig);
#define kill settings_kill
#define rc_set settings_rc_set
#include "config.h"
static int settings_transaction(const char *path, conf_transform transform, void *arg);
static int settings_profile_fields(const char *path, struct conf_field *fields, size_t count);
#define conf_read_fields settings_profile_fields
#define conf_transaction settings_transaction
#define main settings_main
/* The services' lines as link/modules.json gives them (settings reads that file). */
#define TAILSCALE_SERVICE "/usr/local/lib/locachy/tailscale-client"
#define BLUETOOTH_SERVICE "/usr/local/lib/locachy/bluetooth-client"
static char modules_json[1024];
#define MODULES_JSON_PATH modules_json
/* fontconfig is not asked: the library's font_lang_present would. */
int settings_font_lang_present(const char *lang);
#define font_lang_present settings_font_lang_present
static void settings_signal_programs(const char *comm_name, int sig) { (void)comm_name; (void)sig; }
#define base_signal_programs settings_signal_programs
#include "../progs/settings.c"
#undef base_signal_programs
#include "i18n-stub.h"
#include "jobs-double.h"
#undef main
#undef rc_set
#undef conf_transaction
#undef conf_read_fields
#undef kill
#undef font_lang_present
#include <assert.h>

static const char *path;
static char fixture_profile[1024];

static int settings_profile_fields(const char *file, struct conf_field *fields, size_t count)
{
    assert(!strcmp(file, MACHINES_DIR "/save-fixture.conf"));
    return conf_read_fields(fixture_profile, fields, count);
}
static int reloads, writes_left = -1;

int settings_font_lang_present(const char *lang)
{
    (void)lang;
    return -1;
}

/* A write that fails once writes_left reaches 0, as a full disk would. */
static int write_allowed(void)
{
    if (writes_left == 0) {
        errno = ENOSPC;
        return 0;
    }
    if (writes_left > 0) {
        writes_left--;
    }
    return 1;
}

int settings_rc_set(const char *name, const char *value)
{
    return write_allowed() ? conf_set(path, name, value) : -1;
}

int conf_transaction(const char *path, conf_transform transform, void *arg);
static int settings_transaction(const char *file, conf_transform transform, void *arg)
{
    assert(!strcmp(file, path));
    return write_allowed() ? conf_transaction(file, transform, arg) : -1;
}

static int settings_kill(pid_t pid, int sig)
{
    assert(pid == 1 && sig == SIGHUP);
    reloads++;
    return 0;
}

static int service_count, tail_seen, tailscale_seen, sens_seen, bluetooth_seen;

static void value(const char *name, const char *text, void *arg)
{
    (void)arg;
    if (strncmp(name, "service_test_", 13) == 0) {
        service_count++;
    } else if (strcmp(name, "last_setting") == 0) {
        tail_seen = strcmp(text, "kept") == 0;
    } else if (strcmp(name, "service_tailscale") == 0) {
        assert(strcmp(text, TAILSCALE_SERVICE) == 0);
        tailscale_seen++;
    } else if (strcmp(name, "service_bluetooth") == 0) {
        assert(strcmp(text, BLUETOOTH_SERVICE) == 0);
        bluetooth_seen++;
    } else if (strcmp(name, "bluetooth_enabled") == 0) {
        abort(); /* only the service line represents Bluetooth being on */
    } else if (strcmp(name, "trackpoint_sensitivity") == 0) {
        assert(atoi(text) == tp_sens);
        sens_seen++;
    }
}

static void check_saved(int tailscale, int bluetooth)
{
    service_count = tail_seen = tailscale_seen = sens_seen = bluetooth_seen = 0;
    assert(conf_read(path, value, NULL) == 0);
    assert(service_count == 160 && tail_seen && tailscale_seen == tailscale);
    assert(sens_seen == 1 && bluetooth_seen == bluetooth);
}

int main(int argc, char **argv)
{
    assert(argc == 2 && strcmp(argv[1], RC_CONF) == 0);
    path = argv[1];
    const char *slash = strrchr(__FILE__, '/');
    snprintf(modules_json, sizeof modules_json, "%.*s/../link/modules.json",
             slash ? (int)(slash - __FILE__) : 1, __FILE__);
    FILE *f = fopen(path, "wx");
    assert(f);
    fputs("service_bluetooth=\"" BLUETOOTH_SERVICE "\"\n", f);
    for (int i = 0; i < 160; i++) {
        fprintf(f, "service_test_%d=\"/bin/true %d\"\n", i, i);
    }
    fputs("last_setting=\"kept\"\n", f);
    assert(fclose(f) == 0);
    tp_present = tailscale_enabled = 1;
    assert(conf_read(path, on_rc, NULL) == 0 && bluetooth_on);
    /* save_rc writes only what differs from what is in effect (rc.conf, else
     * the default), in one transaction, and only then tells process 1: here
     * the Tailscale service line and a sensitivity off its default. */
    tp_sens = TP_SENS_DEFAULT - 20;
    save_rc();
    assert(reloads == 1);
    check_saved(1, 1);
    tailscale_enabled = 0;
    save_rc();
    assert(reloads == 2);
    check_saved(0, 1);
    /* General saves leave the current service line untouched, even if the
     * UI's cached Bluetooth state is stale. No duplicate enabled key. */
    bluetooth_on = 0;
    hib_after = HIB_AFTER_DEFAULT + 10;
    save_rc();
    assert(reloads == 3);
    check_saved(0, 1);
    /* Nothing of its own changed: nothing written, process 1 not told. */
    save_rc();
    assert(reloads == 3);
    check_saved(0, 1);
    assert(conf_set(path, "service_bluetooth", NULL) == 0);
    bluetooth_on = 1;
    hib_after = HIB_AFTER_DEFAULT;
    save_rc();
    assert(reloads == 4);
    check_saved(0, 0);
    /* A write that fails: said so; rc.conf and process 1 as they were. */
    tailscale_enabled = 1;
    writes_left = 0;
    notice[0] = '\0';
    save_rc();
    assert(reloads == 4 && strstr(notice, "Cannot write"));
    check_saved(0, 0);
    /* The locked snapshot chooses the profile; stale UI state must not. */
    writes_left = -1;
    snprintf(fixture_profile, sizeof fixture_profile, "%s.profile", path);
    FILE *profile = fopen(fixture_profile, "wx");
    assert(profile);
    fputs("service_tailnet_ssh=\"" TAILNET_SSH_SERVICE "\"\n" "hibernate_after=\"45\"\n", profile);
    assert(fclose(profile) == 0);
    assert(conf_set(path, "machine", "save-fixture") == 0);
    tailscale_enabled = ssh_service_on = 0;
    hib_after = 45;
    assert(save_rc() == 0 && reloads == 5);
    char value_buf[32];
    struct conf_field shadow = { "service_tailnet_ssh", value_buf, sizeof value_buf, 0 };
    assert(conf_read_fields(path, &shadow, 1) == 0 && shadow.found && !value_buf[0]);
    assert(conf_set(path, "hibernate_after", "60") == 0);
    assert(save_rc() == 0 && reloads == 6);
    struct conf_field inherited = { "hibernate_after", value_buf, sizeof value_buf, 0 };
    assert(conf_read_fields(path, &inherited, 1) == 0 && !inherited.found);
    assert(save_rc() == 0 && reloads == 6);
    assert(unlink(fixture_profile) == 0);
    int previous = rc_lid_holdoff;
    on_rc("lid_holdoff", "40", NULL); /* profile value */
    on_rc("lid_holdoff", "999", NULL); /* invalid overlay preserves it */
    assert(rc_lid_holdoff == 40);
    rc_lid_holdoff = previous;
    on_rc("lock_grace", "100", NULL);
    on_rc("lock_grace", "99999", NULL);
    assert(lock_grace == 5);
    on_rc("service_tailnet_ssh", "", NULL);
    on_rc("service_compute", "", NULL);
    assert(!ssh_service_on && !compute_on);
    assert(unlink(path) == 0);
    puts("PASS settings save: long rc.conf kept; only changed keys written, process 1 told only then; Bluetooth "
         "service line untouched; Tailscale switch; failed write reported.");
    return 0;
}
