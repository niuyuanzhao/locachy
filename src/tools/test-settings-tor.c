/* Settings' Tor rows (test-settings-tor.sh builds and runs this): installed
 * and enabled stay apart, Tor's choice is a front that is there, a front Tor
 * uses is never switched off or removed under it, every change of the network
 * is one transition of locachy_network.py (asked, not done here: its firewall,
 * rc.conf and rules change together there), and bridge lines are checked as
 * Tor takes them. The network helper is a double here: it keeps the rc.conf
 * lines a real transition would commit and reports its status. rc.conf,
 * process 1, the packages and locachy-pkg are the test's own: nothing else is
 * touched. Build with -ffunction-sections -fdata-sections -Wl,--gc-sections. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef TOR_TEST_DIR
#error "TOR_TEST_DIR: the test's directory"
#endif
#define TOR_SERVICE TOR_TEST_DIR "/tor-client"
#define TOR_STATE TOR_TEST_DIR "/state"
#define SETTINGS_NETWORK_SET /* the double below stands in for locachy_network.py */
/* What is installed: a pacman local database of the test's own; the modules:
 * the source's link/modules.json. */
#define PACMAN_LOCAL TOR_TEST_DIR "/pacman-local"
static char modules_json[1024];
#define MODULES_JSON_PATH modules_json

static int fixture_access(const char *, int);
static pid_t fixture_fork(void);
static pid_t fixture_waitpid(pid_t, int *, int);
static int fixture_kill(pid_t, int);
#define access fixture_access
#define fork fixture_fork
#define waitpid fixture_waitpid
#define kill fixture_kill
#define main settings_main
#include "config.h"
static int fixture_rc_fields(struct conf_field *fields, size_t count);
#define rc_read_fields fixture_rc_fields
static void settings_signal_programs(const char *comm_name, int sig) { (void)comm_name; (void)sig; }
#define base_signal_programs settings_signal_programs
#include "../progs/settings.c"
#undef base_signal_programs
#undef rc_read_fields
#include "settings-modules-double.h"
#include "../base/fontmatch.c" /* without FreeType: fontconfig is not asked */
#include "i18n-stub.h"
#include "jobs-double.h"

/* Exercise the commit stage directly when testing a backend transition. */
static void fixture_commit(int dir)
{
    const struct setting_row *r = setting_row_at(selected);
    const struct row_ref *ref = setting_ref(selected);
    assert(r);
    setting_commit(r, ref ? ref->slot : 0, dir);
}
/* The base library's conf_read, conf_update and base_valid_app_name; rc.conf
 * itself is this test's (rc_read, rc_set, rc_update below). */
#define rc_read fixture_unused_rc_read
#define rc_set fixture_unused_rc_set
#define rc_update fixture_unused_rc_update
#define conf_write_atomic fixture_unused_conf_write_atomic
#include "../base/rc.c"
#undef conf_write_atomic
#undef rc_update
#undef rc_set
#undef rc_read
#include "../base/text.c"
#include "../base/ui.c" /* the line editor, the scroll, the hit areas */
/* Linked with the base library: what settings names of keys.c, monitors.c,
 * open.c, theme.c, screen.c and tty-backend.c is this test's, so none of
 * those (and what they bring) comes in beside the doubles above; none of
 * these runs here. */
int keys_keyboards(struct keys_keyboard *out, int max) { (void)out; (void)max; return 0; }
int keys_last_name(char *out, size_t size) { if (size) out[0] = '\0'; return -1; }
void keys_name_any(int on) { (void)on; }
int keys_open(void) { return 0; }
void keys_reload(void) {}
int keys_set_keyboard(const char *id, const char *keymap) { (void)id; (void)keymap; return -1; }
const char *keys_layout_name(const char *field) { (void)field; return "us"; }
int monitor_conf(const char *name, struct monitor_conf *out) { (void)name; (void)out; return 0; }
int monitor_modes(const char *connector, struct monitor_mode *out, int max) { (void)connector; (void)out; (void)max; return -1; }
int monitor_panel_transform(const char *connector) { (void)connector; return -1; }
int monitor_transform(const char *connector) { (void)connector; return 0; }
void monitor_identity_sysfs(const char *connector, struct monitor_identity *out) { (void)connector; memset(out, 0, sizeof *out); }
int monitor_profiles_select(const struct monitor_identity *connected, int n) { (void)connected; (void)n; return -1; }
int open_rules(char types[][OPEN_TYPE], char values[][OPEN_NAME], int max) { (void)types; (void)values; (void)max; return 0; }
void open_user_dirs(char *home, size_t hsize, char *dirs, size_t dsize) { if (hsize) home[0] = '\0'; if (dsize) dirs[0] = '\0'; }
int open_host(const char *name) { (void)name; return 0; }
void open_label(const char *name, const char *type, char *label, size_t size) { (void)type; snprintf(label, size, "%s", name ? name : ""); }
int screen_open(const char *font_path) { (void)font_path; return -1; }
int theme_apply_desktop(void) { return 0; }
int theme_parse_accent(const char *value, uint32_t *rgb) { (void)value; (void)rgb; return -1; }
int theme_publish_appearance(void) { return 0; }
void theme_resolve(const struct theme_config *config, struct theme_palette *palette) { (void)config; memset(palette, 0, sizeof *palette); }
void tty_backend_maybe_sudo(int argc, char **argv) { (void)argc; (void)argv; }
uint32_t keys_table_sym(const char *name) { (void)name; return 0; }
const char *clipboard_error(int status) { (void)status; return "unavailable"; }
int keys_modifiers(void) { return 0; }
const char *keys_text(void) { return NULL; } /* absent: K_TEXT types nothing */
int key_poll_many(struct pollfd *extra, size_t count, int timeout_ms) { (void)poll(extra, (nfds_t)count, timeout_ms); return 0; }
const struct pointer_event *pointer_last(void) { static const struct pointer_event none; return &none; }
void screen_cursor(int shape) { (void)shape; }
int screen_is_extended(void) { return 0; }
int screen_output_current(void) { return 0; }
void screen_cells(int *w, int *h, int *top) { if (w) *w = 0; if (h) *h = 0; if (top) *top = 0; }
void screen_fill_px(int x, int y, int w, int h, uint32_t rgb) { (void)x; (void)y; (void)w; (void)h; (void)rgb; }
int screen_list_cards(struct screen_card_info *out, int max) { (void)out; (void)max; return 0; }
int clipboard_get(int primary, int *fd, size_t *size) { (void)primary; (void)fd; (void)size; return -1; }
int clipboard_set(int primary, const void *text, size_t size) { (void)primary; (void)text; (void)size; return -1; }
int base_app_action(const char *action, const char *name, char *why, size_t size) { (void)action; (void)name; (void)why; (void)size; return -1; }
int base_brightness_get(int *cur, int *max_val) { (void)cur; (void)max_val; return -1; }
int base_brightness_set(int target, int max_ref) { (void)target; (void)max_ref; return -1; }
int base_brightness_restore(void) { return 0; }
#undef main
#undef kill
#undef waitpid
#undef fork
#undef access

/* What is installed; whether a fork is locachy-pkg's (not run) or a script
 * of the test's (run); the rc.conf writes settings makes, in order. */
static int fake_pkg_fork, fake_forks, hups, fail_rc;
static char rc_log[2048];
static const char *keys_in;
/* The network helper as a double: its status for the next request, and what
 * an applied request leaves in rc.conf (the service lines and their modes). */
static int net_status, net_calls;
static char net_last[80], net_why[160];
static int fake_tor_on, fake_clash_on;
static char fake_front[16] = "mihomo", fake_mode[16] = "tun";

static int fixture_access(const char *path, int mode)
{
    return access(path, mode);
}

/* Package k of module id installed, as pacman records it. */
static void fake_installed(const char *id, int k)
{
    const struct module *m = module_find(id);
    char dir[512], desc[600];
    assert(m && k < m->npackages);
    snprintf(dir, sizeof dir, "%s/%s-1.0-1", PACMAN_LOCAL, m->packages[k]);
    snprintf(desc, sizeof desc, "%s/desc", dir);
    assert(mkdir(dir, 0755) == 0 || errno == EEXIST);
    FILE *f = fopen(desc, "w");
    assert(f && fprintf(f, "%%NAME%%\n%s\n\n", m->packages[k]) > 0 && fclose(f) == 0);
    pkg_db_forget();
}

static pid_t fixture_fork(void)
{
    if (fake_pkg_fork) {
        fake_forks++;
        return 7000 + fake_forks;
    }
    return fork();
}

static pid_t fixture_waitpid(pid_t pid, int *status, int options)
{
    if (pid > 7000 && pid <= 7000 + fake_forks) {
        if (status) *status = 0;
        return pid;
    }
    return waitpid(pid, status, options);
}

/* Process 1 told (SIGHUP); a script of the test's ended (the command runner). */
static int fixture_kill(pid_t pid, int sig)
{
    if (pid == 1) {
        assert(sig == SIGHUP);
        hups++;
        return 0;
    }
    assert(pid > 1);
    return kill(pid, sig);
}

/* locachy_network.py set [--tor T] [--clash C]: what it was asked (net_last),
 * and when it applied, the state its rc.conf lines would then show. */
static int network_set(const char *tor, const char *clash, char *why, size_t size)
{
    net_calls++;
    snprintf(net_last, sizeof net_last, "tor=%s clash=%s", tor ? tor : "-", clash ? clash : "-");
    if (net_status == 0) {
        if (tor) {
            fake_tor_on = strcmp(tor, "off") != 0;
            if (fake_tor_on) snprintf(fake_front, sizeof fake_front, "%s", tor);
        }
        if (clash) {
            fake_clash_on = strcmp(clash, "off") != 0;
            if (fake_clash_on) snprintf(fake_mode, sizeof fake_mode, "%s", clash);
        }
    }
    snprintf(why, size, "%s", net_why);
    return net_status;
}

int rc_set(const char *name, const char *value)
{
    if (fail_rc) return -1;
    size_t n = strlen(rc_log);
    snprintf(rc_log + n, sizeof rc_log - n, "%s=%s\n", name, value ? value : "(none)");
    return 0;
}

/* One transaction: every change through rc_set. */
int rc_update(const struct conf_change *changes, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        if (rc_set(changes[i].name, changes[i].value) < 0) return -1;
    }
    return 0;
}

/* Whole files: the base library's write, inside the test's directory only. */
int conf_write_atomic(const char *path, const void *data, size_t length, mode_t mode)
{
    if (strncmp(path, TOR_TEST_DIR "/", strlen(TOR_TEST_DIR) + 1) != 0) {
        fprintf(stderr, "unexpected write of %s\n", path);
        abort();
    }
    return fixture_unused_conf_write_atomic(path, data, length, mode);
}
int rc_read(void (*fn)(const char *, const char *, void *), void *arg)
{
    if (fake_clash_on) {
        fn("service_clash", CLASH_SERVICE, arg);
        fn("clash_mode", fake_mode, arg);
    }
    if (fake_tor_on) {
        fn("service_tor", TOR_SERVICE, arg);
        fn("tor_front", fake_front, arg);
    }
    return 0;
}

static int fixture_rc_fields(struct conf_field *fields, size_t count)
{
    struct conf_fields ctx = { .fields = fields, .count = count };
    for (size_t i = 0; i < count; i++) fields[i].found = 0;
    return rc_read(take_field, &ctx);
}
int monitor_internal(const char *name) { (void)name; return 0; } /* no screens here */
int monitor_profiles_connected(struct monitor_identity *out, int max)
{ (void)out; (void)max; abort(); } /* fixture_commit() retains the screen branches, never exercised here */
int monitor_profiles_save(const struct monitor_profile_entry *entries, int n)
{ (void)entries; (void)n; abort(); }
double uptime(void) { static double t; return t += 10; }
int screen_cols(void) { return 100; }
int screen_rows(void) { return 30; }
int screen_char_cells(uint32_t cp) { return cp ? 1 : 0; }
void screen_fill(int x, int y, int w, int h, uint32_t color) { (void)x; (void)y; (void)w; (void)h; (void)color; }
void screen_text(int x, int y, const char *text, uint32_t fg, uint32_t bg)
{ (void)x; (void)y; (void)text; (void)fg; (void)bg; }
void screen_flush(void) {}
int key_get(void)
{
    assert(keys_in && *keys_in);
    return (unsigned char)*keys_in++;
}
void say(const char *fmt, ...) { (void)fmt; }
void key_close_kept(void) {} /* no window here: K_CLOSE never comes */
/* fixture_commit() reaches these for other rows only. */
void screen_bar(const char *title, const char *ime) { (void)title; (void)ime; abort(); }
int key_poll_timeout(int fd, int timeout) { (void)fd; (void)timeout; abort(); }
int screen_rescale(void) { abort(); }
int open_candidates(const char *type, char names[][OPEN_NAME], int max) { (void)type; (void)names; (void)max; abort(); }
int open_set_rule(const char *type, const char *value) { (void)type; (void)value; abort(); }
int open_containers(char names[][OPEN_NAME], int max) { (void)names; (void)max; abort(); }
int base_call(char *const argv[]) { (void)argv; abort(); }

static void script(const char *name, const char *body)
{
    char path[256];
    snprintf(path, sizeof path, "%s/%s", TOR_TEST_DIR, name);
    FILE *f = fopen(path, "w");
    assert(f && fputs(body, f) >= 0 && fclose(f) == 0 && chmod(path, 0755) == 0);
}

static void reset(void)
{
    rc_log[0] = '\0';
    notice[0] = '\0';
    hups = 0;
    net_calls = 0;
    net_status = 0;
    net_why[0] = '\0';
    net_last[0] = '\0';
}

static void choose(int dir)
{
    selected = SR_TR_MODE;
    fixture_commit(dir);
}

static void add_bridge(const char *typed)
{
    static char keys[1200];
    snprintf(keys, sizeof keys, "%s\n", typed);
    keys_in = keys;
    tor_bridge_action(0, '\n');
    assert(*keys_in == '\0');
}

int main(void)
{
    char done[512], out[1024];
    assert(mkdir(TOR_TEST_DIR, 0700) == 0 || errno == EEXIST);
    assert(mkdir(PACMAN_LOCAL, 0755) == 0 || errno == EEXIST);
    const char *slash = strrchr(__FILE__, '/');
    snprintf(modules_json, sizeof modules_json, "%.*s/../link/modules.json", slash ? (int)(slash - __FILE__) : 1,
             slash ? __FILE__ : ".");
    load_modules();
    assert(module_find("tor") && module_find("tor")->npackages == 2 && module_find("clash"));
    script("tor-client", "#!/bin/sh\n[ \"$1\" = --status ] && echo 'connecting through bridges: 10% conn_pt'\n");
    unlink(TOR_STATE "/bridges");

    /* Bridge lines: obfs4 and WebTunnel as Tor's Bridge takes them; plain
     * bridges (they do not hide Tor), meek, snowflake and junk are not. */
    assert(tor_bridge_line("obfs4 146.57.248.225:22 10A6CD36A537FCE513A322361547444B393989F0 "
                           "cert=K1gDtDAIcUfeLqbstggjIw2rtgIKqdIhUlHp82XRqNSq/mtAjp1BIC9vHKJ2FAEpGssTPw iat-mode=0",
                           out, sizeof out));
    assert(!strncmp(out, "obfs4 146.57.248.225:22 10A6", 28));
    assert(tor_bridge_line("  Bridge   webtunnel [2001:db8:3d87:6a0e:b0b5:bd1a:d0b8:43e]:443 "
                           "D0A51BE9E5E9C0A0D4B7F2D7E9D6B8D3B4F4F7A1 url=https://example.net/path ver=0.0.1\n",
                           out, sizeof out));
    assert(!strcmp(out, "webtunnel [2001:db8:3d87:6a0e:b0b5:bd1a:d0b8:43e]:443 "
                        "D0A51BE9E5E9C0A0D4B7F2D7E9D6B8D3B4F4F7A1 url=https://example.net/path ver=0.0.1"));
    assert(tor_bridge_line("obfs4 192.0.2.10:443 cert=abc iat-mode=0", out, sizeof out)); /* no fingerprint */
    assert(!tor_bridge_line("192.0.2.10:443 0123456789ABCDEF0123456789ABCDEF01234567", out, sizeof out));
    assert(!tor_bridge_line("bridge 192.0.2.10:443", out, sizeof out));
    assert(!tor_bridge_line("meek_lite 192.0.2.20:80 url=https://x front=y", out, sizeof out));
    assert(!tor_bridge_line("snowflake 192.0.2.3:80 2B280B23E1107BB62ABFC40DDCC8824814F80A72", out, sizeof out));
    assert(!tor_bridge_line("obfs4 192.0.2.10 cert=abc", out, sizeof out));       /* no port */
    assert(!tor_bridge_line("obfs4 192.0..10:443 cert=abc", out, sizeof out));    /* not an address */
    assert(!tor_bridge_line("obfs4 192.0.2.10:443 cert", out, sizeof out));       /* not KEY=VALUE */
    assert(!tor_bridge_line("obfs4 example.net:443 cert=abc", out, sizeof out));  /* a name: Tor takes addresses */
    assert(!tor_bridge_line("", out, sizeof out) && !tor_bridge_line("obfs4", out, sizeof out));
    puts("PASS bridge lines: obfs4 and WebTunnel only, as Tor's Bridge takes them");

    /* Not installed: the choice is refused, the network is not asked. */
    reset();
    choose(+1);
    assert(!tor_on && net_calls == 0 && !hups && strstr(notice, "Tor is not installed"));
    puts("PASS enabling without the package is refused");

    /* Installing is a package job only: it does not switch Tor on. */
    reset();
    fake_pkg_fork = 1;
    selected = SR_TR;
    fixture_commit(+1);
    fake_pkg_fork = 0;
    char tor_packages[160];
    snprintf(tor_packages, sizeof tor_packages, "%s %s", module_find("tor")->packages[0], module_find("tor")->packages[1]);
    assert(pkg_job && !strcmp(pkg_action, "install") && !strcmp(pkg_name, tor_packages) && !tor_on && net_calls == 0);
    assert(!strcmp(pkg_title(), module_label(module_find("tor"))) && strstr(settings_net_status(NET_TOR, 1), "installing"));
    choose(+1);
    assert(!tor_on && strstr(notice, "still being installed"));
    poll_settings_jobs(&pkg_job);
    assert(!pkg_job && strstr(notice, module_label(module_find("tor"))) && strstr(notice, "installed"));
    fake_installed("tor", 0); /* tor; lyrebird, for bridges, not yet */
    assert(!strcmp(settings_net_status(NET_TOR, 1), "off: the network goes direct"));
    puts("PASS installing is apart from switching on");

    /* No front at all: refused, never direct; the network is not asked. */
    reset();
    choose(+1);
    assert(!tor_on && net_calls == 0 && strstr(notice, "Tor never goes out directly"));
    /* A bridge line but no lyrebird: still nothing to go out through. */
    add_bridge("obfs4 192.0.2.10:443 0123456789ABCDEF0123456789ABCDEF01234567 cert=AAAA iat-mode=0");
    assert(tor_nbridges == 1 && !strcmp(tor_transports, "obfs4") && strstr(notice, "Bridge added (1 now)"));
    reset();
    choose(+1);
    assert(!tor_on && net_calls == 0 && strstr(notice, "Tor never goes out directly"));
    puts("PASS without a front (Clash off; bridges without lyrebird) Tor stays off");

    /* Clash on: through Clash, one transition (the firewall and rc.conf there). */
    for (int k = 0; k < module_find("clash")->npackages; k++) fake_installed("clash", k);
    fake_clash_on = 1;
    snprintf(fake_mode, sizeof fake_mode, "tun");
    read_rc_policy(RC_NETWORK, RC_POLICY_LAYERED);
    reset();
    choose(+1);
    assert(tor_on && tor_choice() == 1 && hups == 1 && net_calls == 1 && !strcmp(net_last, "tor=mihomo clash=-") &&
           strstr(notice, "Tor through Clash"));
    puts("PASS through Clash: one transition to tor=mihomo, then process 1 told");

    /* Clash is its front: off and removal refused; TUN to its port only allowed. */
    reset();
    selected = SR_CL_MODE;
    clash_proxy = 0;
    fixture_commit(+1); /* TUN to its port only */
    assert(clash_on && clash_proxy && net_calls == 1 && !strcmp(net_last, "tor=- clash=proxy"));
    reset();
    fixture_commit(+1); /* its port only to off: refused, Tor uses it */
    assert(clash_on && clash_proxy && net_calls == 0 && strstr(notice, "Clash is Tor's front"));
    reset();
    fake_pkg_fork = 1;
    selected = SR_CL;
    fixture_commit(+1);
    fake_pkg_fork = 0;
    assert(clash_on && !pkg_job && net_calls == 0 && strstr(notice, "Clash is Tor's front"));
    /* Nor is Tor removed while it is on (Delete; Enter would install what is
     * missing of it, lyrebird). */
    selected = SR_TR;
    fake_pkg_fork = 1;
    fixture_commit(-1);
    fake_pkg_fork = 0;
    assert(!pkg_job && strstr(notice, "Tor is on: switch it off"));
    puts("PASS a front in use: Clash off, Clash removed, Tor removed are refused");

    /* Off: one transition (the firewall and rc.conf together); the bridges
     * without lyrebird are passed over on the way. */
    reset();
    choose(+1);
    assert(!tor_on && tor_choice() == 0 && hups == 1 && net_calls == 1 && !strcmp(net_last, "tor=off clash=-") &&
           strstr(notice, "Tor off: the network goes direct"));
    puts("PASS off: one transition (tor=off), bridges without lyrebird passed over");

    /* lyrebird in: through bridges, then Left back through Clash. */
    fake_installed("tor", 1);
    reset();
    choose(-1); /* off, Left: through bridges */
    assert(tor_on && tor_choice() == 2 && net_calls == 1 && !strcmp(net_last, "tor=bridges clash=-"));
    assert(!strcmp(settings_net_status(NET_TOR, 1), "connecting through bridges: 10% conn_pt"));
    /* Clash may go now (it is on, through its port only); the bridge lines may not. */
    reset();
    selected = SR_CL_MODE;
    fixture_commit(+1); /* its port only to off */
    assert(!clash_on && net_calls == 1 && !strcmp(net_last, "tor=- clash=off") && strstr(notice, "through Tor alone"));
    tor_bridge_action(0, K_DEL);
    assert(tor_nbridges == 1 && strstr(notice, "Tor goes out through these bridges"));
    /* Clash off: through Clash is passed over too. */
    reset();
    choose(-1); /* bridges, Left: Clash (not there), then off */
    assert(!tor_on && net_calls == 1 && !strcmp(net_last, "tor=off clash=-"));
    puts("PASS through bridges; their lines kept while Tor uses them; Clash off passed over");

    /* A blocked network (status 1) leaves Tor as it was, and says why. */
    reset();
    net_status = 1;
    snprintf(net_why, sizeof net_why, "%s", "rule load failed");
    choose(+1); /* off to bridges */
    net_status = 0;
    assert(!tor_on && net_calls == 1 && hups == 1 && strstr(notice, "The network is blocked until this succeeds: rule load failed"));
    /* A refused change (status 2) changes nothing and says why. */
    reset();
    net_status = 2;
    snprintf(net_why, sizeof net_why, "%s", "refused: Tor needs Clash");
    choose(+1);
    net_status = 0;
    assert(!tor_on && net_calls == 1 && hups == 0 && strstr(notice, "Not changed: refused: Tor needs Clash"));
    puts("PASS a blocked network and a refused change leave Tor as it was, and the notice says why");

    /* Off, the bridge lines go (Delete twice); a bad line is refused. */
    reset();
    tor_bridge_action(0, K_DEL);
    assert(tor_nbridges == 1 && strstr(notice, "Delete again"));
    tor_bridge_action(0, K_DEL);
    assert(tor_nbridges == 0 && access(TOR_STATE "/bridges", F_OK) != 0);
    add_bridge("bridge 192.0.2.10:443");
    assert(tor_nbridges == 0 && strstr(notice, "Not an obfs4 or WebTunnel bridge line"));
    add_bridge("webtunnel [2001:db8::1]:443 D0A51BE9E5E9C0A0D4B7F2D7E9D6B8D3B4F4F7A1 url=https://example.net/p ver=0.0.1");
    add_bridge("Bridge obfs4 192.0.2.11:443 cert=BBBB iat-mode=0");
    assert(tor_nbridges == 2 && !strcmp(tor_transports, "obfs4, webtunnel"));
    struct stat st;
    assert(stat(TOR_STATE "/bridges", &st) == 0 && (st.st_mode & 0777) == 0600);
    puts("PASS bridge lines removed with Tor off, refused when not a bridge, kept private (0600)");

    /* Removing: tor and lyrebird together, with Tor off. */
    fake_pkg_fork = 1;
    selected = SR_TR;
    fixture_commit(+1);
    fake_pkg_fork = 0;
    assert(pkg_job && !strcmp(pkg_action, "remove") && !strcmp(pkg_name, tor_packages));
    poll_settings_jobs(&pkg_job);
    puts("PASS removing with Tor off");
    puts("settings: Tor's rows passed.");
    (void)done;
    (void)out;
    return 0;
}
