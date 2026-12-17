/*
 * settings: interactive TUI for hardware & screen layout preferences
 * (TrackPoint sensitivity & speed if hardware present, pointer acceleration,
 * battery hibernate timeout, Tailscale (installed, on, its login), the Clash
 * proxy (installed; off, TUN, or its port only; its subscription and state),
 * full-system Tor (installed; off, through Clash or through bridges; its
 * bridge lines and state),
 * Bluetooth (tools installed, its service, devices through bluetui),
 * each saved network's MAC address (its own random one, a new one each
 * time, or the card's real one) and new networks', the wallpaper, the shared display's terminal key, the time zone
 * (automatic or chosen), network time and the date, the debug cable link (to
 * repair this system from another computer), the user's password (through
 * PAM), whether the screen is locked at boot, the lock key, and
 * display layout / resolution / scale for both built-in and external
 * screens). Saves settings in /etc/locachy/rc.conf and
 * /etc/locachy/monitors.conf (the time zone: /etc/localtime), applying them
 * immediately.
 *
 * Run "settings --apply" to apply saved settings without opening the UI.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifdef SETTINGS_COMMAND_OUTPUT
/* A unit test replaces the command runner: no process runs (run_command_status). */
#define SETTINGS_RUNNER_REPLACED 1
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/rtc.h>
#include <linux/input-event-codes.h>
#include <linux/input.h> /* BUS_* */
/* json-c is in every install (base needs systemd, which needs cryptsetup,
 * which needs json-c). */
#include <json-c/json.h>

#include "base.h"
#include "auth.h"
#include "clipboard.h"
#include "control-center.h"
#include "exec.h"
#include "file-io.h"
#include "files.h"
#include "fontmatch.h"
#include "internal.h"
#include "json-helpers.h"
#include "jobs.h"
#include "labwc-config.h"
#include "monitor-layout.h"
#include "monitor-profile.h"
#include "osk.h"
#include "theme.h"
#include "tty-backend.h"
#include "ui-app.h"
#include "wayland-backend.h"


static int power_thresh_count(void);
static int rc_bat_adaptive;
static int64_t rc_bat_full_until;
extern int rc_bat_start, rc_bat_end;

#define FG          theme_rgb(THEME_FG, 0xD0D0D0)
#define BG          theme_rgb(THEME_BG, 0x101820)
#define ACCENT      theme_rgb(THEME_ACCENT, 0x80C0FF)
#define ON_ACCENT   theme_rgb(THEME_ON_ACCENT, 0x101820)
#define ACCENT_TEXT theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF)
#define DIM         theme_rgb(THEME_DIM, 0x808890)
#define SURFACE     theme_rgb(THEME_SURFACE, 0x162230)
#define CONTROL     theme_rgb(THEME_CONTROL, 0x304860)
#define SELECTION   theme_rgb(THEME_SELECTION, 0x304860)

#define MAX_MONITORS  32
#define MAX_MODES     8

/* Without rc.conf or the machine profile saying otherwise. */
enum { TP_SENS_DEFAULT = 220, TP_SPEED_DEFAULT = 180, PTR_ACCEL_DEFAULT = 4, HIB_AFTER_DEFAULT = 30,
       LID_HOLDOFF_DEFAULT = 30, BATTERY_CRITICAL_DEFAULT = 5 };
static int tp_present;
static int tp_sens = TP_SENS_DEFAULT;          /* 10..255 */
static int tp_speed = TP_SPEED_DEFAULT;        /* 10..255 */
static int tp_pts = 0;                         /* 0 or 1 */
static int ptr_accel = PTR_ACCEL_DEFAULT;      /* -10..+10 => -1.0..+1.0 */
static int hib_after = HIB_AFTER_DEFAULT;      /* 10..600 s */
static int rc_lid_holdoff = LID_HOLDOFF_DEFAULT; /* 0..120 s */
static int rc_battery_critical = BATTERY_CRITICAL_DEFAULT; /* 0..50 % */
static int tailscale_enabled; /* rc.conf has service_tailscale */
#ifndef TAILNET_SSH_SERVICE
#define TAILNET_SSH_SERVICE "/usr/local/lib/locachy/tailnet-ssh-client"
#endif
#ifndef SSH_ADMIN_CMD
#define SSH_ADMIN_CMD TAILNET_SSH_SERVICE
#endif
static int ssh_service_on;    /* rc.conf has service_tailnet_ssh */
static int ssh_listen_lan;    /* rc.conf ssh_listen == "lan" */
static int ssh_port = 22;     /* rc.conf ssh_port (1..65535) */
static int ssh_password;      /* rc.conf ssh_password == "1" */
#define MAX_SSH_KEYS 64
struct ssh_key_entry {
    int index;
    char type[48], fingerprint[96], comment[128], line[2048];
};
static struct ssh_key_entry ssh_keys[MAX_SSH_KEYS], ssh_pending[MAX_SSH_KEYS];
static int nssh_keys = -1, nssh_pending; /* nssh_keys == -1: not loaded yet */
static char ssh_host_fp[128];
static int ssh_host_fp_loaded;
static int bluetooth_on;      /* rc.conf has service_bluetooth */
static int rclone_on;         /* rc.conf has service_rclone */
/* The interface's languages: English (what the programs are written in) and
 * each catalog installed (make.sh, po/LINGUAS), by its own name. */
static const struct { const char *code, *name; } language_names[] = {
    { "zh_CN", "\xe7\xae\x80\xe4\xbd\x93\xe4\xb8\xad\xe6\x96\x87" }, /* Simplified Chinese */
};
#define MAX_LANGUAGES 16
static char languages[MAX_LANGUAGES][16]; /* [0] "": English */
static int nlanguages;

#define MAX_MACHINES 512
static char machine_profiles[MAX_MACHINES][64]; /* [0] "": generic PC */
static char machine_brands[MAX_MACHINES][64], machine_labels[MAX_MACHINES][128];
static int nmachines;
static char active_machine[64];

/* Where locachy-pkg takes LOCachy's source updates from: update_repo ("off":
 * none) and update_branch (none: main). */
#define DEFAULT_UPDATE_REPO "https://github.com/niuyuanzhao/locachy.git"
static char update_repo[256], update_branch[128];
/* And the app presets' own repository: apps_repo ("off": none) and
 * apps_branch (none: main); the catalog installed says what it is in its
 * CATALOG (origin, commit). */
#define DEFAULT_APPS_REPO "https://github.com/niuyuanzhao/locachy-apps.git"
#define APPS_CATALOG_INFO "/var/lib/locachy/apps/catalog/CATALOG"
static char apps_repo[256], apps_branch[128];

/* The boot image's command line (locachy-boot reads them each time it makes
 * it): the kernel's messages shown (boot_verbose) or quiet, and options added
 * (boot_cmdline). */
#define BOOT_IMAGE "/usr/local/lib/locachy/boot/locachy.efi"
static int boot_verbose;
static int boot_session;
static char boot_cmdline[1024];
static char boot_kernel[64] = "linux-cachyos-bore";
#ifndef KERNEL_MANIFEST
#define KERNEL_MANIFEST "/etc/locachy/packages"
#endif
static int kernel_headers_declared, kernel_headers_installed;
static char kernel_choices[64][64];
static int nkernel_choices, kernel_choice;

/* Shared two-press repeat-confirmation state (replaces 15+ ad-hoc *_asked latches). */
enum {
    REP_COMPONENT = 1, REP_SSH_HOSTKEY, REP_TPM_CLEAR, REP_DURESS_CLEAR, REP_FP_DELETE,
    REP_FACE_DELETE, REP_TOR_BRIDGES, REP_WINMAINT_RECLAIM, REP_WINMAINT_BOOT_ONCE,
    REP_WINMAINT_DEFAULT, REP_WINMAINT_REBOOT, REP_GPU_GRAPHICS, REP_GPU_UNLOCK_REMOVE,
    REP_STORAGE_REMOVE, REP_BAT_MODEL_REMOVE, REP_VM_REMOVE,
};
static struct ui_repeat settings_repeat;

static void repeat_reset(void);
static int repeat_confirm(int action, const char *id, const char *snap, const char *ask_msg);

struct machine_entry { char profile[64], brand[64], label[128]; };

static int compare_machine(const void *a, const void *b)
{
    const struct machine_entry *x = a, *y = b;
    int by_brand = strcmp(x->brand, y->brand);
    return by_brand ? by_brand : strcmp(x->label, y->label);
}

static void find_machines(void)
{
    struct machine_entry machines[MAX_MACHINES] = { { .brand = "Generic" } };
    base_copy_z(machines[0].label, sizeof machines[0].label, _("generic PC"));
    nmachines = 1;
    DIR *d = opendir(MACHINES_DIR);
    for (struct dirent *e; d && (e = readdir(d)) != NULL && nmachines < MAX_MACHINES;) {
        size_t len = strlen(e->d_name);
        struct machine_entry *m = &machines[nmachines];
        if (e->d_name[0] == '.' || len <= 5 || strcmp(e->d_name + len - 5, ".conf") || len - 5 >= sizeof m->profile) continue;
        snprintf(m->profile, sizeof m->profile, "%.*s", (int)(len - 5), e->d_name);
        char path[512];
        snprintf(path, sizeof path, MACHINES_DIR "/%s.conf", m->profile);
        struct conf_field f[] = {
            { "brand", m->brand, sizeof m->brand, 0 }, { "description", m->label, sizeof m->label, 0 },
        };
        conf_read_fields(path, f, sizeof f / sizeof *f);
        if (!m->brand[0]) base_copy_z(m->brand, sizeof m->brand, "Other");
        if (!m->label[0]) base_copy_z(m->label, sizeof m->label, m->profile);
        nmachines++;
    }
    if (d) closedir(d);
    qsort(machines + 1, (size_t)(nmachines - 1), sizeof machines[0], compare_machine);
    for (int i = 0; i < nmachines; i++) {
        memcpy(machine_profiles[i], machines[i].profile, sizeof machines[i].profile);
        memcpy(machine_brands[i], machines[i].brand, sizeof machines[i].brand);
        memcpy(machine_labels[i], machines[i].label, sizeof machines[i].label);
    }
}

static int current_machine_index(void)
{
    for (int i = 1; i < nmachines; i++)
        if (strcmp(active_machine, machine_profiles[i]) == 0) return i;
    return 0;
}

static void find_languages(void)
{
    nlanguages = 1;
    languages[0][0] = '\0';
    DIR *d = opendir(LOCALE_DIR);
    for (struct dirent *e; d && (e = readdir(d)) != NULL && nlanguages < MAX_LANGUAGES;) {
        char mo[512];
        snprintf(mo, sizeof mo, "%s/%.64s/LC_MESSAGES/" I18N_DOMAIN ".mo", LOCALE_DIR, e->d_name);
        if (e->d_name[0] != '.' && strlen(e->d_name) < sizeof languages[0] && access(mo, R_OK) == 0)
            base_copy_z(languages[nlanguages++], sizeof languages[0], e->d_name);
    }
    if (d) closedir(d);
}

/* The language's own name, its code if there is none here. */
static const char *language_name(const char *code)
{
    if (!code[0]) return "English";
    for (size_t i = 0; i < sizeof language_names / sizeof language_names[0]; i++)
        if (strcmp(language_names[i].code, code) == 0) return language_names[i].name;
    return code;
}

/* The index in languages of rc.conf's language (0: English). */
static int current_language(void)
{
    const char *l = base_language();
    for (int i = 1; i < nlanguages; i++)
        if (strncmp(l, languages[i], strlen(languages[i])) == 0) return i;
    return 0;
}
static char wallpaper_path[512]; /* rc.conf's wallpaper: the shared display's (swaybg) */
static char cc_items_cfg[256];   /* rc.conf's control_center_items: visible Control Center controls */
static int notes_dnd;
static int volume_feedback = 1;  /* rc.conf's volume_feedback: the sound theme's audio-volume-change on volume changes */
static char terminal_key[128], lock_key[128], home_key[256], search_key[128], tablet_key[128];
static char internal_input_cfg[256];
enum { TABLET_POLICY_OFF, TABLET_POLICY_TABLET, TABLET_POLICY_ON };
static int auto_rotate_mode = TABLET_POLICY_OFF;
static int tablet_disable_input_mode = TABLET_POLICY_OFF;
static int tablet_ignore_lid;
static int osk_mode = OSK_POLICY_TABLET;
static int osk_dock = 1;
static int osk_row_height = OSK_ROW_HEIGHT_DEF;
static int tablet_capable, tablet_on;
#define NIME_KEYS 4
static const char *const ime_key_names[NIME_KEYS] = { "key_ime", "key_ime_cn", "key_ime_raw", "key_ime_width" };
static char ime_keys[NIME_KEYS][128];

/* rc.conf's keys before rc.conf is read: the defaults of the one table
 * (base/key-action.c: keys_default). */
__attribute__((constructor)) static void key_fields_default(void)
{
    base_copy_z(terminal_key, sizeof terminal_key, keys_default("key_terminal"));
    base_copy_z(lock_key, sizeof lock_key, keys_default("key_lock"));
    base_copy_z(home_key, sizeof home_key, keys_default("key_home"));
    base_copy_z(search_key, sizeof search_key, keys_default("key_search"));
    base_copy_z(tablet_key, sizeof tablet_key, keys_default("key_tablet"));
    for (int i = 0; i < NIME_KEYS; i++) base_copy_z(ime_keys[i], sizeof ime_keys[i], keys_default(ime_key_names[i]));
}
/* The keyboards there are, each with the keymap it types in (keys.c: its own
 * in keyboards.conf, else the system's); a chosen keymap's key table is made
 * with keytable, as make.sh makes them again at each build. */
#define MAX_KEYBOARD_ROWS 8
static struct keys_keyboard keyboards_seen[MAX_KEYBOARD_ROWS];
static int nkeyboards_seen;
#define KEYTABLE "/usr/local/lib/locachy/keytable"
#define KEYMAP_TABLES "/usr/local/share/locachy/keymaps"
#define SYSTEM_KEYMAP_TABLE "/usr/local/share/locachy/keymap.table"
#define LABWC_ENV "/etc/locachy/labwc/environment"
#define KBD_KEYMAPS "/usr/share/kbd/keymaps"
static int login_skip;
static int auto_lock = 1;
static int lock_after = 10;
/* rc.conf lock_grace: seconds after an idle lock in which input unlocks
 * without the password; KDE's LockGrace, its presets and default 5. */
static int lock_grace = 5;
static const int lock_graces[] = { 0, 5, 30, 60, 300, 900 };
#define NLOCK_GRACES ((int)(sizeof lock_graces / sizeof lock_graces[0]))
#define DEFAULT_BLANK_AFTER 5
#define MAX_BLANK_AFTER 60
static int auto_blank, blank_after = DEFAULT_BLANK_AFTER;
/* The idle timers share these presets; zero is only for locking. */
static const int idle_afters[] = { 0, 1, 2, 5, 10, 15, 30, MAX_BLANK_AFTER };
#define NIDLE_AFTERS ((int)(sizeof idle_afters / sizeof idle_afters[0]))
/* rc.conf's repos_rank_days (the automatic mirror ranking, locachy-repos
 * rank-timer; 0 or less: by hand; 1 when unset) and the values its row
 * cycles through, the first being by hand. */
static double repos_rank_days = 1;
static const int rank_choices[] = { 0, 1, 2, 3, 5, 7, 14 };
#define NRANK_CHOICES ((int)(sizeof rank_choices / sizeof rank_choices[0]))
/* rc.conf's unlock_fingerprint="1" and unlock_face="1": the lock screen (and
 * sudo) take a fingerprint (fprintd) or a face (howdy) as well as the
 * password. */
static int fingerprint_on, face_on;
/* rc.conf's lock_mode="high" (absent, "low" or "normal": low threat level):
 * the password only, no fingerprint or face, and the disk's passphrase at
 * power-on, never the TPM (locachy-boot writes it into the boot image's
 * policy). The saved unlock_fingerprint and unlock_face stay as they are for
 * low. */
static int lock_high;
/* rc.conf's duress_enabled="1": the duress password wipes the disk
 * (locachy-boot puts its verifier into the boot image; sudo's PAM file has
 * pam_locachy_duress.so). */
static int duress_on;
static char face_dlib[8]; /* rc.conf's face_dlib: what computes faces (below) */
static int ntp_on;            /* rc.conf has service_ntp */
static int tz_auto;           /* rc.conf has service_timezone */
static int link_on;           /* rc.conf has service_link */
static int term_net = 1;      /* rc.conf's term_network is not "0": term's shell on the network */
static int tp_scroll = LABWC_TP_SCROLL_AUTO, tp_scroll_seen; /* rc.conf's touchpad_scroll */
enum { CIRCULAR_WIDTH_DEFAULT = 25, CIRCULAR_DELAY_DEFAULT = 300 };
static int circular_width = CIRCULAR_WIDTH_DEFAULT, circular_delay = CIRCULAR_DELAY_DEFAULT;
static int circular_width_set, circular_delay_set;
static int mid_scroll = LABWC_MID_SCROLL_AUTO; /* rc.conf's middle_button_scroll */
/* rc.conf's touchpad_clicks (Touchpad Clicks): unset, a touchpad clicks when
 * tapped and when pressed; "press", only when pressed; "pointing", neither:
 * tap to click off and a clickpad's own press taken away (apply_clicks).
 * Separate buttons, the TrackPoint's or a touchpad's own, still click. */
enum { CLICKS_TAP, CLICKS_PRESS, CLICKS_POINTING, NCLICKS };
static int clicks;
enum { EXTD_AUTO, EXTD_HW, EXTD_SW, NEXTD };
static int extd_decode;
/* Display and extended-display DRM card selectors (display_card, extdisplay_card),
 * Thunderbolt shared link (extdisplay_tb_shared: -1 auto, 1 on, 0 off), and
 * paired-only mode (extdisplay_paired_only). */
static char display_card_cfg[64] = "auto";
static char extdisplay_card_cfg[64] = "auto";
static struct screen_card_info drm_cards[8];
static int ndrm_cards;
static int extd_tb_shared = -1;
static int extd_paired_only;
/* Headless compute node: service_compute, compute_bind_tb, compute_gpu, compute_storage. */
#define COMPUTE_SERVICE "/usr/local/lib/locachy/compute-client"
static int compute_on;
static int compute_bind_tb;
static int compute_gpu = 1;
static char compute_storage_cfg[40];
static char compute_default_env[64];
/* Storage Volumes (locachy-storage): managed volumes and unmanaged disks from
 * `locachy-storage status --json`. */
#ifndef LOCACHY_STORAGE
#define LOCACHY_STORAGE "/usr/local/bin/locachy-storage"
#endif
#define MAX_STORAGE_VOLS 16
#define MAX_STORAGE_DISKS 16
struct storage_vol {
    char name[40];
    char fs[16];
    char raid[16];
    char role[16];
    char encrypt[16];
    int auto_mount;
    int mounted;
    uint64_t total_bytes, used_bytes;
    char health[32];
};
struct storage_disk {
    char path[64];
    char model[96];
    uint64_t size;
    int in_use;
    int is_root; /* locachy-winmaint's candidate_disks: the system disk */
};
static struct storage_vol storage_vols[MAX_STORAGE_VOLS];
static int nstorage_vols;
static struct storage_disk storage_disks[MAX_STORAGE_DISKS];
static int nstorage_disks;
static int storage_job;
static char storage_what[32];
/* Paired devices (locachy-pair): count cached from locachy-pair list --machine (-1 unknown). */
#ifndef LOCACHY_PAIR
#define LOCACHY_PAIR "/usr/local/bin/locachy-pair"
#endif
static int paired_peers_count = -1;
/* Maintenance Windows (locachy-winmaint): preferred size, status summary, and active job tracking. */
#ifndef LOCACHY_WINMAINT
#define LOCACHY_WINMAINT "/usr/local/bin/locachy-winmaint"
#endif
static const int winmaint_sizes[] = { 40, 48, 64, 96, 128 };
#define NWINMAINT_SIZES ((int)(sizeof winmaint_sizes / sizeof winmaint_sizes[0]))
static int winmaint_size_gib = 48;
static int winmaint_created, winmaint_created_gib;
/* boot-default: Windows first until switched back (state.json "boot_default"); from
 * locachy-winmaint status --json, set in this boot (Windows at the next restart) or
 * overridden (LOCachy runs although Windows starts first: picked in the firmware menu). */
static int winmaint_windows_first, winmaint_first_pending, winmaint_first_overridden;
static int winmaint_shrink_armed, winmaint_vm_locked;
static int winmaint_win_installed = -1, winmaint_tools_ready = 1;
static char winmaint_unfinalized_disk[64], winmaint_last_shrink_err[96];
static int nvm_apps;
static int winmaint_job;
static char winmaint_what[24];
/* Where a new partition goes: "" the system disk (auto), else a /dev path that
 * locachy-winmaint offers (candidate_disks); the disk it is on, once created. */
static char winmaint_disk_cfg[40], winmaint_resolved[40];
static struct storage_disk winmaint_cands[MAX_STORAGE_DISKS];
static int nwinmaint_cands;
static int tb_sync_job;
static int cpu_opt_auto = -1; /* 1 auto native ISA, 0 baseline; -1 unset (read from /usr/local/lib/locachy/cpu) */
/* rc.conf power_profile: CPU energy preference and ACPI platform profile. */
enum { PPROF_AUTO, PPROF_POWER, PPROF_BALANCED, PPROF_PERF, NPPROFS };
static int power_profile = PPROF_AUTO;
static int power_button;
/* NVIDIA DKMS driver, pre-driver GPU unlock and machine GPU power control. */
#ifndef LOCACHY_NVIDIA
#define LOCACHY_NVIDIA "/usr/local/bin/locachy-nvidia"
#endif
enum { NVGSP_AUTO, NVGSP_OFF, NVGSP_ON, NNVGSP_MODES };
static char gpu_driver_status[4096];
/* One byte per token at minimum, plus its delimiter; also Auto, Off and a display-only value. */
static const char *gpu_driver_values[sizeof gpu_driver_status / 2 + 3] = { "auto", "off" };
static int ngpu_driver_choices = 2, gpu_driver_available_choices = 2;
static int gpu_driver_choice, gpu_driver_default, gpu_driver_loaded;
static char gpu_driver_cfg[16], gpu_driver_installed[16], gpu_driver_rec[16], gpu_driver_saved[16];
static char gpu_driver_ver[48], gpu_driver_family[32];

static int gpu_driver_branch_ok(const char *name)
{
    size_t digits = strspn(name, "0123456789");
    return digits ? digits >= 2 && digits <= 6 && (!strcmp(name + digits, "xx") || !strcmp(name + digits, "xx-open")) :
           !strcmp(name, "auto") || !strcmp(name, "open") || !strcmp(name, "proprietary") || !strcmp(name, "off");
}
static int gpu_gsp_mode = NVGSP_AUTO;
static int gpu_gsp_disabled;
static int gpu_driver_job;
static char gpu_unlock_cfg[96] = "off";
static int gpu_unlock_job;
static char gpu_power_method[32];
static char gpu_power_mode[33] = "auto"; /* rc.conf gpu_power_mode, layered */
/* The machine profile's GPU power modes, from locachy-gpu-power status --json:
 * auto first, then the profile's in its order, each with its label (machine
 * data in English, as description= is); none when the status gave no modes,
 * gpu_power_error what it reported. */
#ifndef LOCACHY_GPU_POWER
#define LOCACHY_GPU_POWER "/usr/local/bin/locachy-gpu-power"
#endif
#define GPU_POWER_MAX_MODES 16
struct gpu_power_choice {
    char name[33], label[81];
};
static struct gpu_power_choice gpu_power_choices[1 + GPU_POWER_MAX_MODES];
static int ngpu_power_choices;
static char gpu_power_error[192];
static int nvidia_powerd_on;
static int gpu_power_job;
#define GPU_GRAPHICS_HELPER "/usr/local/bin/locachy-gpu-graphics"
enum { GPU_UNKNOWN, GPU_UNSUPPORTED, GPU_FIRST, GPU_SECOND };
static int gpu_graphics_auto = 1;
static int gpu_mux, gpu_dgpu, gpu_graphics_reboot = -1, gpu_graphics_job;
/* rc.conf zram: compressed in-RAM swap (/dev/zram0), "1" on (default), "0" off. */
static int zram_on = 1;
/* rc.conf service_search and search_docs (Layer 2 document content indexing). */
static int search_on;
static int search_docs = 1;
static int ime_en;            /* rc.conf's ime_english="1": optional English completion mode */
static int gamepad_nav = 1;
static char link_dev[32];     /* rc.conf's debug_link_interface: the port it reserves */
static int clash_on;          /* rc.conf has service_clash */
static int clash_proxy;       /* rc.conf's clash_mode is "proxy": its port only, no TUN */
static int tor_on;            /* rc.conf has service_tor */
static char tor_front[16];    /* rc.conf's tor_front: "mihomo" or "bridges", Tor's way out */
static int pkg_job;           /* locachy-pkg ACTION PACKAGE...: its system job, until it has ended */
static char pkg_action[16], pkg_name[1024]; /* pkg_name: packages, space-separated */
static char pkg_module[32]; /* the module the package job is for ("": another job) */
/* NetworkManager's saved Wi-Fi and wired networks and the MAC address each
 * shows: its own random one, the same each time ("stable", the default of
 * 30-locachy-network.conf), a new one each time it connects ("random"), or
 * the card's real one ("permanent": for a network that knows the machine by
 * it). Read when settings is shown. */
#define MAX_NETS 16
static const char *const mac_modes[] = { "stable", "random", "permanent" };
static const char *const mac_labels[] = {
    N_("its own, the same each time"), N_("a new one each time"), N_("the card's real one"),
};
#define NMAC_MODES ((int)(sizeof mac_modes / sizeof mac_modes[0]))
/* What a network that names none uses (a new one: its profile names none):
 * NM_MAC_CONF's, without it "stable" (30-locachy-network.conf). */
#define NM_MAC_CONF "/etc/NetworkManager/conf.d/31-locachy-mac.conf"
static int mac_default;
static struct net {
    char uuid[40], name[64], property[40];
    int mac;   /* mac_modes[] */
    int named; /* its profile names one: else it follows mac_default */
} nets[MAX_NETS];
static int nnets;

#define CLASH_SERVICE "/usr/local/lib/locachy/clash-client"
#ifndef NMTUI
#define NMTUI "/usr/bin/nmtui"
#endif
#ifndef TERM_BIN
#define TERM_BIN "/usr/local/bin/term"
#endif
#define RCLONE_SERVICE "/usr/local/lib/locachy/rclone-client"
#define CLASH_STATE "/var/lib/locachy/clash" /* clash-client's: containers do not see it */
#ifndef TOR_SERVICE
#define TOR_SERVICE "/usr/local/lib/locachy/tor-client"
#endif
#ifndef TOR_ENFORCE
#define TOR_ENFORCE "/usr/local/lib/locachy/tor-enforce" /* its firewall */
#endif
#ifndef TOR_STATE
#define TOR_STATE "/var/lib/locachy/tor" /* tor-client's: containers do not see it */
#endif
#define NTP_SERVICE "/usr/local/lib/locachy/ntp-client"
#define TIMEZONE_SERVICE "/usr/local/lib/locachy/timezone-client"
#define SEARCH_SERVICE "/usr/local/lib/locachy/locachy-searchd"
#define ZONEINFO "/usr/share/zoneinfo"
#define SETUP "/usr/local/bin/locachy-setup"

static const char *const places[] = { "right", "left", "above", "below", "origin" };
static const char *const place_labels[] = { N_("Right"), N_("Left"), N_("Above"), N_("Below"), N_("Origin") };
static const char *const rotation_labels[] = {
    N_("No rotation"), N_("90° counterclockwise"), N_("Upside down"), N_("90° clockwise")
};

struct monitor {
    char name[32];
    char status[32];
    struct monitor_identity identity;
    int is_internal;
    int place;                 /* enum monitor_place */
    char modes[MAX_MODES][32];
    int nmodes;
    int mode_sel;
    double scale;              /* one of scales[] */
    int has_position, x, y;
    int transform;             /* -1: automatic (follow panel); else 0..3 */
    int panel_transform;       /* monitor_panel_transform: 0..3, or -1 if unread */
};

/* The framebuffer programs' text is TEXT_H (18) pixels times the scale, the
 * nearest Terminus: 14 at 75%, 24 at 125%; from 200% one of half the size
 * drawn twice as large. */
static const double scales[] = { 0.75, 1.0, 1.25, 1.5, 1.75, 2.0, 2.25, 2.5, 2.75, 3.0 };
#define NSCALES ((int)(sizeof scales / sizeof scales[0]))

static struct monitor monitors[MAX_MONITORS];
static int nmonitors;

static int selected = -1;

/* What draw() must redo: entries[] (the page's settings), the screen's rows
 *  (runtime rows), the keyboards read again, and the whole screen painted. Each is
 * set where its inputs change, not on every draw. */
static int entries_dirty = 1, row_maps_dirty = 1, keyboards_dirty = 1, full_redraw = 1;
static int static_text_dirty = 1, opt_cache_dirty = 1, rule_labels_dirty = 1;
/* Set by main() once the page is shown: the rows then keep cached system text
 * (refreshed where it changes); unit tests driving draw() directly read live. */
static int in_ui_loop;
/* Read on the poll tick, at K_SHOWN and where they change, not on every draw. */
static int bri_ok, bri_cur, bri_max;
static char clash_host_text[128], rclone_text[128], hostname_text[68], zone_text[128];
static char boot_made_text[48], cpu_cur_text[48], cpu_lvl_text[48], apps_catalog_text[160];
static int foot_installed;
static char tailscale_line[160], clash_line[200], tor_line[200];
static double ts_status_at = -10.0, cl_status_at = -10.0, tr_status_at = -10.0;
static int net_due;                        /* network rows refresh once keys settle */
static int compute_due;                    /* compute/VM rows refresh once keys settle */
static double net_refreshed_at = -100.0;   /* uptime() when network rows were last read */
static int job_progress_id;
static double job_progress_at = -100.0;
static char job_progress_buf[112];
static int tpm_lang_dirty, users_lang_dirty;
static void refresh_brightness(void);
enum static_text_id { ST_NONE, ST_CLASH_HOST, ST_HOSTNAME, ST_ZONE, ST_CATALOG, ST_CPU, ST_CPU_LEVEL,
                      ST_CLOUD, ST_TERMINAL, ST_BOOT_MADE };
static void load_static_text(enum static_text_id);
static void refresh_static_text(void);
static void refresh_net_status(void);
static void invalidate_translated_caches(void);

/* Above the range of the pickers' item indices. */
#define SETTINGS_HIT_BACK 10000

static int settings_back_button(int row)
{
    /* TRANSLATORS: Esc is the Esc key; keep it. */
    return ui_button(2, row, _("Esc: back"), SETTINGS_HIT_BACK);
}

static int settings_back_clicked(const struct pointer_event *e)
{
    return e->button == BTN_LEFT && e->pressed && ui_hit_at(e->col, e->row) == SETTINGS_HIT_BACK;
}

/* TRANSLATORS: Up/Down, Enter, Left, Tab, /, F1 and Ctrl+Q are key names; keep them. */
static const char default_notice[] = N_("Up/Down: choose   Enter: change or open   Left/Tab: categories   "
                                        "/: find   F1: keys   Ctrl+Q: quit");
static char notice[512] = N_("Up/Down: choose   Enter: change or open   Left/Tab: categories   "
                             "/: find   F1: keys   Ctrl+Q: quit");

static void set_notice(const char *msg) { base_copy_z(notice, sizeof notice, msg); }

static void noticef(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void noticef(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(notice, sizeof notice, fmt, ap);
    va_end(ap);
}

static int rc_save_notice(const char *key, const char *val)
{
    if (rc_set(key, val) >= 0) return 0;
    noticef(_("Cannot write %s."), RC_CONF);
    return -1;
}

static int rc_save_int(const char *key, int val)
{
    char text[16];
    snprintf(text, sizeof text, "%d", val);
    return rc_save_notice(key, text);
}

static int repeat_confirm(int action, const char *id, const char *snap, const char *ask_msg)
{
    int r = ui_confirm_repeat(&settings_repeat, action, id, snap);
    if (r == 1) return 1;
    if (r == 0 && ask_msg) set_notice(ask_msg);
    return 0;
}

/* Input device event (an eventN of /sys/class/input) has bit set in a sysfs
 * space-separated hex bitmap (lowest word last, e.g. properties or capabilities/key). */
static int input_bitmap_has(const char *event, const char *attr, unsigned bit)
{
    char path[320], value[1024];
    snprintf(path, sizeof path, "/sys/class/input/%.64s/device/%s", event, attr);
    if (base_read_line(path, value, sizeof value) <= 0 || !value[0]) return 0;
    const unsigned word_bits = (unsigned)(sizeof(unsigned long) * CHAR_BIT);
    unsigned target_word = bit / word_bits, idx = 0;
    for (char *end = value + strlen(value); end > value; ) {
        while (end > value && end[-1] == ' ') end--;
        char *start = end;
        while (start > value && start[-1] != ' ') start--;
        if (idx == target_word)
            return ((strtoul(start, NULL, 16) >> (bit % word_bits)) & 1ul) != 0;
        idx++;
        end = start;
    }
    return 0;
}

/* Pointing sticks (INPUT_PROP_POINTING_STICK) whose driver gives the rows'
 * attributes, sensitivity, speed and press_to_select, on the device the
 * input device hangs from: psmouse's TrackPoint driver, on whichever serio
 * port it is (i8042's, an RMI4 touchpad's pass-through). tp_dirs: those
 * devices; a stick without them has no rows. */
#define MAX_POINTING_STICKS 4
static const char *const tp_attrs[] = { "sensitivity", "speed", "press_to_select" };
static char tp_dirs[MAX_POINTING_STICKS][96];
static int ntp_dirs;

static int scan_pointing_devices(int sticks)
{
    if (sticks) ntp_dirs = 0;
    int found = 0;
    DIR *d = opendir("/sys/class/input");
    for (struct dirent *e; d && !found && (!sticks || ntp_dirs < MAX_POINTING_STICKS) && (e = readdir(d)) != NULL;) {
        if (strncmp(e->d_name, "event", 5)) continue;
        if (!sticks) {
            found = !input_bitmap_has(e->d_name, "properties", INPUT_PROP_DIRECT) &&
                    (input_bitmap_has(e->d_name, "properties", INPUT_PROP_BUTTONPAD) ||
                     (input_bitmap_has(e->d_name, "capabilities/ev", EV_ABS) &&
                      input_bitmap_has(e->d_name, "capabilities/key", BTN_TOOL_FINGER)));
            continue;
        }
        if (!input_bitmap_has(e->d_name, "properties", INPUT_PROP_POINTING_STICK)) continue;
        char *dir = tp_dirs[ntp_dirs], path[sizeof tp_dirs[0] + 32];
        int writable = 1;
        snprintf(dir, sizeof tp_dirs[0], "/sys/class/input/%.32s/device/device", e->d_name);
        for (size_t i = 0; i < sizeof tp_attrs / sizeof tp_attrs[0] && writable; i++) {
            snprintf(path, sizeof path, "%.95s/%.20s", dir, tp_attrs[i]);
            writable = access(path, W_OK) == 0;
        }
        if (writable) ntp_dirs++;
    }
    if (d) closedir(d);
    return sticks ? ntp_dirs > 0 : found;
}

static int detect_pointing_stick(void) { return scan_pointing_devices(1); }

/* A monitors.conf place word as enum monitor_place; another word: right. */
static int place_index(const char *s)
{
    int place = monitor_place_from_name(s);
    return place < 0 ? MONITOR_RIGHT : place;
}

static struct monitor *find_or_add_monitor(const char *name)
{
    int created;
    struct monitor *m = base_named_slot(monitors, &nmonitors, MAX_MONITORS, sizeof *monitors,
                                        offsetof(struct monitor, name), sizeof m->name, name, 1, &created);
    if (!created) return m;
    base_copy_z(m->status, sizeof m->status, "disconnected");
    m->is_internal = monitor_internal(name);
    m->scale = 1.0;
    m->transform = -1;
    m->panel_transform = -1;
    return m;
}

static int monitor_anchor(void)
{
    int a = -1;
    for (int i = 0; i < nmonitors; i++) {
        struct monitor *m = &monitors[i];
        if (strcmp(m->status, "connected") != 0) continue;
        int rank = m->place == MONITOR_ORIGIN ? 2 : m->is_internal;
        int arank = a < 0 ? -1 : monitors[a].place == MONITOR_ORIGIN ? 2 : monitors[a].is_internal;
        if (a < 0 || rank > arank || (rank == arank && strcmp(m->name, monitors[a].name) < 0)) a = i;
    }
    return a;
}

static int monitor_parse_position(const char *text, int *x, int *y)
{
    int end = 0;
    return text && sscanf(text, "%d,%d%n", x, y, &end) == 2 && !text[end] &&
           *x >= -65536 && *x <= 65536 && *y >= -65536 && *y <= 65536;
}

static void load_monitors(void)
{
    nmonitors = 0;
    row_maps_dirty = entries_dirty = 1;
    /* 1. Discover all hardware connectors from /sys/class/drm */
    DIR *dir = opendir("/sys/class/drm");
    for (struct dirent *e; dir && (e = readdir(dir)) != NULL;) {
        const char *dash = strchr(e->d_name, '-');
        if (strncmp(e->d_name, "card", 4) != 0 || !dash || !dash[1]) continue;
        char spath[320], status[32];
        snprintf(spath, sizeof spath, "/sys/class/drm/%.255s/status", e->d_name);
        base_read_line(spath, status, sizeof status);
        struct monitor *m = status[0] ? find_or_add_monitor(dash + 1) : NULL;
        if (!m) continue;
        base_copy_z(m->status, sizeof m->status, status);
        struct monitor_mode adv[MAX_MODES];
        int count = monitor_modes(m->name, adv, MAX_MODES);
        m->nmodes = 0;
        if (count > 0) {
            for (int i = 0; i < count; i++) {
                snprintf(m->modes[m->nmodes++], sizeof m->modes[0], "%dx%d@%d", adv[i].width, adv[i].height, adv[i].refresh_mhz);
                if (adv[i].current) m->mode_sel = i;
            }
        } else {
            snprintf(spath, sizeof spath, "/sys/class/drm/%.255s/modes", e->d_name);
            FILE *f = fopen(spath, "r");
            for (char ml[32]; f && fgets(ml, sizeof ml, f) && m->nmodes < MAX_MODES;) {
                ml[strcspn(ml, "\r\n")] = '\0';
                if (ml[0]) base_copy_z(m->modes[m->nmodes++], sizeof m->modes[0], ml);
            }
            if (f) fclose(f);
        }
    }
    if (dir) closedir(dir);

    struct monitor_identity connected[MAX_MONITORS];
    int nconnected = 0;
    for (int i = 0; i < nmonitors; i++) {
        monitor_identity_sysfs(monitors[i].name, &monitors[i].identity);
        if (!strcmp(monitors[i].status, "connected")) {
            monitors[i].panel_transform = monitor_panel_transform(monitors[i].name);
            connected[nconnected++] = monitors[i].identity;
        }
    }
    int matched = monitor_profiles_select(connected, nconnected);
    if (nconnected > 0) set_notice(matched ?
        _("Saved display-set layout selected.") : _("No saved layout for this display set; legacy layout is used without changing saved profiles."));
    /* 2. Preserve legacy disconnected rows for the old-file fallback. */
    FILE *in = matched ? NULL : fopen(MONITORS_CONF, "r");
    for (char line[128]; in && fgets(line, sizeof line, in);) {
        line[strcspn(line, "\r\n")] = '\0';
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq++ = '\0';
        struct monitor *m = find_or_add_monitor(line);
        if (!m) continue;
        char *mode = strchr(eq, ','), *scale = NULL, *pos = NULL;
        if (mode) { *mode++ = '\0'; if ((scale = strchr(mode, ',')) != NULL) { *scale++ = '\0'; if ((pos = strchr(scale, ',')) != NULL) *pos++ = '\0'; } }
        m->place = place_index(eq);
        if (mode) {
            if (!m->nmodes && strcmp(m->status, "connected") && mode[0]) base_copy_z(m->modes[m->nmodes++], sizeof m->modes[0], mode);
            for (int i = 0; i < m->nmodes; i++) if (!strcmp(m->modes[i], mode)) { m->mode_sel = i; break; }
        }
        if (scale) {
            int x, y;
            if (monitor_parse_position(pos, &x, &y)) { m->has_position = 1; m->x = x; m->y = y; }
            double sc = strtod(scale, NULL);
            for (int i = 0; i < NSCALES; i++) if (sc > scales[i] - 0.01 && sc < scales[i] + 0.01) m->scale = scales[i];
        }
    }
    if (in) fclose(in);
    for (int i = 0; i < nmonitors; i++) {
        struct monitor *m = &monitors[i];
        struct monitor_conf saved = { 0 };
        if (strcmp(m->status, "connected") || !monitor_conf(m->name, &saved)) continue;
        m->place = place_index(saved.place);
        m->scale = saved.scale > 0 ? saved.scale : m->scale;
        m->has_position = saved.has_position; m->x = saved.x; m->y = saved.y;
        m->transform = saved.transform >= 0 && saved.transform < 4 ? saved.transform : -1;
        int matched_mode = saved.width == 0;
        for (int step = 0; step < m->nmodes; step++) {
            int j = (m->mode_sel + step) % m->nmodes, w = 0, h = 0, rate = 0;
            sscanf(m->modes[j], "%dx%d@%d", &w, &h, &rate);
            if (w == saved.width && h == saved.height && (!saved.refresh_mhz || saved.refresh_mhz == rate)) { m->mode_sel = j; matched_mode = 1; break; }
        }
        if (!matched_mode && m->nmodes < MAX_MODES) {
            m->mode_sel = m->nmodes++;
            snprintf(m->modes[m->mode_sel], sizeof m->modes[0], "%dx%d@%d", saved.width, saved.height, saved.refresh_mhz);
            noticef(_("%.31s: saved mode unavailable; current mode is kept until you choose another."), m->name);
        }
    }
}

static int save_monitors(void)
{
    struct monitor_profile_entry entries[MAX_MONITORS];
    int anchor = monitor_anchor(), count = 0;
    for (int i = 0; i < nmonitors; i++) {
        struct monitor *m = &monitors[i];
        if (strcmp(m->status, "connected")) continue;
        struct monitor_profile_entry *e = &entries[count++];
        e->identity = m->identity;
        memset(&e->conf, 0, sizeof e->conf);
        snprintf(e->conf.place, sizeof e->conf.place, "%s", places[i == anchor ? MONITOR_ORIGIN : m->place]);
        e->conf.scale = m->scale;
        e->conf.has_position = m->has_position; e->conf.x = m->x; e->conf.y = m->y;
        e->conf.transform = m->transform >= 0 && m->transform < 4 ? m->transform : -1;
        if (m->nmodes) sscanf(m->modes[m->mode_sel], "%dx%d@%d", &e->conf.width, &e->conf.height, &e->conf.refresh_mhz);
    }
    struct monitor_identity now[MAX_MONITORS];
    int nnow = monitor_profiles_connected(now, MAX_MONITORS);
    if (nnow != count) return -1;
    for (int i = 0; i < count; i++) {
        int present = 0;
        for (int j = 0; j < nnow; j++) present |= !strcmp(entries[i].identity.connector, now[j].connector) &&
            !strcmp(entries[i].identity.fingerprint, now[j].fingerprint);
        if (!present) return -1; /* a cable changed while the form was open */
    }
    if (monitor_profiles_save(entries, count) < 0) return -1;
    return 0;
}

static int monitor_saved(void)
{
    if (save_monitors() < 0) {
        noticef(_("Cannot save %s."), MONITOR_PROFILES_CONF);
        return 0;
    }
    set_notice(_("Saved; the shared display applies the layout when it is shown."));
    return 1;
}

/* The screen touch screens and screens' pens are on: the internal one, or
 * the only one connected; "" when that cannot be told (labwc spans all). */
static const char *touch_output(void)
{
    int internal = -1, only = -1, connected = 0;
    for (int i = 0; i < nmonitors; i++) {
        if (strcmp(monitors[i].status, "connected") != 0) continue;
        connected++;
        only = i;
        if (internal < 0 && monitors[i].is_internal) internal = i;
    }
    return internal >= 0 ? monitors[internal].name : connected == 1 ? monitors[only].name : "";
}

/* Keep the desktop's touch mapping and input preferences in the shared renderer. */
static int render_desktop(const char *template_path, char **text, size_t *size)
{
    char ime_all[NIME_KEYS * (sizeof ime_keys[0] + 1)] = "";
    for (int i = 0; i < NIME_KEYS; i++) {
        strcat(ime_all, ime_keys[i]);
        strcat(ime_all, " ");
    }
    const struct labwc_render_spec spec = {
        .template_path = template_path, .terminal = terminal_key, .home = home_key,
        .lock = lock_key, .search = search_key, .tablet = tablet_key, .ime = ime_all, .full = 1,
        .pointer_speed_tenths = ptr_accel, .touch_output = touch_output(),
        .clicks = clicks == CLICKS_TAP ? LABWC_CLICK_TAP :
                  clicks == CLICKS_POINTING ? LABWC_CLICK_POINTING : LABWC_CLICK_DEFAULT,
        .touchpad_scroll = tp_scroll, .middle_scroll = mid_scroll,
    };
    return labwc_render(&spec, text, size);
}

static int rewrite_filtered_lines(const char *path, const char *missing, const char *replacement, int in_place,
                                  const char *const keys[], int nkeys, const char *preserve, int *preserved,
                                  char **text, size_t *length)
{
    FILE *in = fopen(path, "r");
    if (!in && errno != ENOENT) return -1;
    FILE *out = open_memstream(text, length);
    if (!out) { if (in) fclose(in); return -1; }
    char *line = NULL;
    size_t capacity = 0;
    ssize_t n;
    int ok = 1, replaced = 0, newline = 1;
    if (!in && missing) ok = fputs(missing, out) != EOF;
    while (ok && in && (n = getline(&line, &capacity, in)) >= 0) {
        const char *value = line + strspn(line, " \t");
        int match = 0;
        for (int i = 0; i < nkeys; i++) {
            size_t k = strlen(keys[i]);
            if (strncmp(value, keys[i], k) || (keys[i][k - 1] != '=' && value[k] && !strchr(" \t\r\n", value[k]))) continue;
            match = 1;
            if (preserve && i == nkeys - 1) {
                const char *v = value + k;
                size_t len = strcspn(v, "\r\n");
                while (len && (v[len - 1] == ' ' || v[len - 1] == '\t')) len--;
                if (len && (len != strlen(preserve) || strncmp(v, preserve, len))) { *preserved = 1; match = 0; }
            }
            break;
        }
        if (match) {
            if (in_place && !replaced) { ok = fputs(replacement, out) != EOF; replaced = newline = 1; }
        } else {
            ok = fwrite(line, 1, (size_t)n, out) == (size_t)n;
            newline = n > 0 && line[n - 1] == '\n';
        }
    }
    free(line);
    if (in) { if (ferror(in)) ok = 0; fclose(in); }
    if (ok && !newline) ok = fputc('\n', out) != EOF;
    if (ok && replacement && !replaced) ok = fputs(replacement, out) != EOF;
    if (fclose(out) != 0) ok = 0;
    if (!ok) { free(*text); *text = NULL; }
    return ok ? 0 : -1;
}

/* labwc reloads this standard environment file on SIGHUP. Keep unrelated
 * entries and configured XKB options; the key table supplies the selected
 * layout, and its options where none are configured. */
static int keymap_environment_text(const char *table, char **text, size_t *length)
{
    static const char *const fields[] = { "layout", "model", "variant", "options" };
    static const char *const vars[] = { "XKB_DEFAULT_LAYOUT=", "XKB_DEFAULT_MODEL=", "XKB_DEFAULT_VARIANT=", "XKB_DEFAULT_OPTIONS=" };
    char values[4][128] = { "us", "pc105", "", "" }, line[512], key[32], value[128];
    int preserve = 0;
    FILE *in = fopen(table, "r");
    if (!in) return -1;
    while (fgets(line, sizeof line, in))
        if (sscanf(line, "%31s %127s", key, value) == 2)
            for (int i = 0; i < 4; i++)
                if (!strcmp(key, fields[i])) base_copy_z(values[i], sizeof values[i], !strcmp(value, "-") ? "" : value);
    fclose(in);
    if (rewrite_filtered_lines(LABWC_ENV, NULL, NULL, 0, vars, 4, "caps:capslock", &preserve, text, length) < 0) return -1;
    char *result = realloc(*text, *length + 4 * (sizeof values[0] + 32) + 1);
    if (!result) { free(*text); *text = NULL; return -1; }
    for (int i = 0; i < 4 - preserve; i++) *length += (size_t)sprintf(result + *length, "%s%s\n", vars[i], values[i]);
    *text = result;
    return 0;
}

/* The same into destination (a staged file of set_system_keymap's). */
static int keymap_environment(const char *table, const char *destination)
{
    char *text = NULL;
    size_t length = 0;
    if (keymap_environment_text(table, &text, &length) < 0) return -1;
    FILE *out = fopen(destination, "we");
    int ok = out && fwrite(text, 1, length, out) == length;
    if (out && fclose(out) != 0) ok = 0;
    free(text);
    return ok ? 0 : -1;
}

/* What apply_all (or apply_labwc) could not do, when it returns -1. */
static char apply_why[256];

/* LABWC_RC: /etc/locachy/labwc/rc.xml with this pointer acceleration, touch
 * screen, terminal key and touchpad clicks, and LABWC_ENV with the system's
 * keyboard layout; a running labwc rereads them on SIGHUP and sets its
 * devices up again. 0, or -1 with apply_why. */
static int apply_labwc(void)
{
    if (access(SYSTEM_KEYMAP_TABLE, R_OK) == 0) {
        char *env = NULL;
        size_t length = 0;
        int ok = keymap_environment_text(SYSTEM_KEYMAP_TABLE, &env, &length) == 0 && conf_write_atomic(LABWC_ENV, env, length, 0644) == 0;
        free(env);
        if (!ok) {
            snprintf(apply_why, sizeof apply_why, _("cannot write %s: %s"), LABWC_ENV, strerror(errno));
            say("settings: %s", apply_why);
            return -1;
        }
    }
    char *text = NULL;
    size_t length = 0;
    const char *template = "/etc/locachy/labwc/rc.xml";
    if (render_desktop(template, &text, &length) < 0) {
        if (errno == ENOENT) {
            if (access(SYSTEM_KEYMAP_TABLE, R_OK) == 0) base_signal_programs("labwc", SIGHUP);
            return 0;
        }
        snprintf(apply_why, sizeof apply_why, _("Cannot render %s: %s."), template, strerror(errno));
        return -1;
    }
    mkdir("/run/locachy", 0755);
    int ok = conf_write_atomic(LABWC_RC, text, length, 0644) == 0;
    free(text);
    if (!ok) { snprintf(apply_why, sizeof apply_why, _("cannot write %s: %s"), LABWC_RC, strerror(errno)); return -1; }
    base_signal_programs("labwc", SIGHUP);
    return 0;
}


/* libinput's file for local device quirks ("Installing temporary local device
 * quirks" in its documentation); settings writes sections of it. libinput
 * reads it when its context is made: a direct program's as it takes the
 * pointer (when it next has the screen), the shared display's as it starts.
 * A line libinput cannot parse disables every quirk, its own too. */
#define LOCAL_QUIRKS "/etc/libinput/local-overrides.quirks"
#define CIRCULAR_SECTION "[LOCachy touchpad circular scrolling]"
#define CLICKS_SECTION "[LOCachy touchpad clicks"

/* Preserve unselected lines verbatim for replacement; normalize selected sections for comparison. */
static void read_quirks(const char *title, FILE *all, FILE *out, int selected, int *blank)
{
    FILE *in = fopen(LOCAL_QUIRKS, "r");
    int ours = 0, sections = 0;
    size_t len = strlen(title);
    char line[512];
    while (in && out && fgets(line, sizeof line, in)) {
        if (all) fputs(line, all);
        if (line[0] == '[') {
            ours = strncmp(line, title, len) == 0;
            if (selected && ours && sections++) fputc('\n', out);
        }
        int empty = !line[strspn(line, " \t\r\n")];
        if (ours == selected && (!selected || !empty)) {
            fputs(line, out);
            if (blank) *blank = empty;
        }
    }
    if (in) fclose(in);
}

static int replace_quirks(const char *title, const char *text)
{
    char *was = NULL, *now = NULL;
    size_t was_len = 0, now_len = 0;
    FILE *old = open_memstream(&was, &was_len), *new = open_memstream(&now, &now_len);
    int blank = 1, ok = old && new;
    if (ok) read_quirks(title, old, new, 0, &blank);
    if (new && text[0]) fprintf(new, "%s%s", blank ? "" : "\n", text);
    if (old) fclose(old);
    if (new) fclose(new);
    int result = ok ? 0 : -1;
    if (ok && strcmp(was, now) != 0) {
        if (access("/etc/libinput", F_OK) != 0) mkdir("/etc/libinput", 0755);
        result = now[strspn(now, " \t\r\n")] == '\0' ? unlink(LOCAL_QUIRKS) :
                 conf_write_atomic(LOCAL_QUIRKS, now, strlen(now), 0644);
    }
    free(was);
    free(now);
    return result;
}

/* rc.conf's touchpad_scroll: "auto" leaves libinput's own hardware quirks to
 * decide (two-finger on rectangular pads, circular outer-ring scrolling only on
 * round touchpads with ModelCircularTouchpad=1). "circular" forces
 * ModelCircularTouchpad=1; "twofinger", "edge" and "none" force
 * ModelCircularTouchpad=0 so standard libinput scroll methods apply instead of
 * circular scrolling. -1 when the file cannot be written. */
static int apply_circular(void)
{
    int circ_quirk = tp_scroll == LABWC_TP_SCROLL_CIRCULAR ? 1 :
                     tp_scroll != LABWC_TP_SCROLL_AUTO ? 0 : -1;
    char text[512] = "";
    if (circ_quirk >= 0 || circular_width_set || circular_delay_set) {
        size_t n = (size_t)snprintf(text, sizeof text, "%s\n# settings: Touchpad Scrolling "
                                    "(rc.conf touchpad_scroll)\nMatchUdevType=touchpad\n", CIRCULAR_SECTION);
        if (circ_quirk >= 0) n += (size_t)snprintf(text + n, sizeof text - n, "ModelCircularTouchpad=%d\n", circ_quirk);
        if (circular_width_set)
            n += (size_t)snprintf(text + n, sizeof text - n, "AttrCircularScrollRingWidth=%d\n", circular_width);
        if (circular_delay_set) snprintf(text + n, sizeof text - n, "AttrCircularScrollDwell=%d\n", circular_delay);
    }
    return replace_quirks(CIRCULAR_SECTION, text);
}

/* The sections of LOCAL_QUIRKS whose title starts with title, as they are,
 * a blank line before each but the first; NULL when out of memory. */
static char *quirks_sections(const char *title)
{
    char *text = NULL;
    size_t len = 0;
    FILE *out = open_memstream(&text, &len);
    if (out) { read_quirks(title, NULL, out, 1, NULL); fclose(out); }
    return text;
}

/* For "pointing", a section for each clickpad here (INPUT_PROP_BUTTONPAD: its
 * surface presses its one button, BTN_LEFT) that takes that button away:
 * libinput's AttrEventCode, applied as it opens the device. It stays a
 * touchpad and points, scrolls and swipes as before; a touchpad with buttons
 * of its own is no clickpad, and a TrackPoint's buttons are its own device.
 * have: the sections there already; *count: the clickpads in all. */
static void clickpad_sections(FILE *out, const char *have, int *count)
{
    DIR *d = opendir("/sys/class/input");
    for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
        if (strncmp(e->d_name, "event", 5) != 0 || !input_bitmap_has(e->d_name, "properties", INPUT_PROP_BUTTONPAD)) continue;
        char path[320], value[256], name[200], glob[160], *section = NULL;
        size_t len = 0;
        snprintf(path, sizeof path, "/sys/class/input/%.64s/device/name", e->d_name);
        base_read_line(path, name, sizeof name);
        size_t gn = 0, gi = 0;
        for (int star = 0; name[gi] && gn + 2 < sizeof glob; gi++) {
            unsigned char c = (unsigned char)name[gi];
            if (c > ' ' && c < 0x7f && !strchr("#=*?[]\\\"'", c)) { glob[gn++] = (char)c; star = 0; }
            else if (c == ' ') {
                if (gn > 0 && name[gi + strspn(name + gi, " ")] != '\0') { glob[gn++] = ' '; star = 0; }
            } else if (!star) { glob[gn++] = '*'; star = 1; }
        }
        if (name[gi] && (!gn || glob[gn - 1] != '*')) glob[gn++] = '*';
        glob[gn] = '\0';
        unsigned long id[3];
        static const char *const ids[3] = { "bustype", "vendor", "product" };
        for (int i = 0; i < 3; i++) {
            snprintf(path, sizeof path, "/sys/class/input/%.64s/device/id/%s", e->d_name, ids[i]);
            base_read_line(path, value, sizeof value);
            id[i] = strtoul(value, NULL, 16);
        }
        const char *bus = id[0] == BUS_USB ? "usb" : id[0] == BUS_BLUETOOTH ? "bluetooth" :
                          id[0] == BUS_I8042 ? "ps2" : id[0] == BUS_RMI ? "rmi" :
                          id[0] == BUS_I2C ? "i2c" : id[0] == BUS_SPI ? "spi" : NULL;
        FILE *s = open_memstream(&section, &len);
        if (!s) continue;
        fprintf(s, "%s: %s]\n# settings: Touchpad Clicks, pointing only (rc.conf touchpad_clicks): "
                "this clickpad's own press is no click\nMatchUdevType=touchpad\n", CLICKS_SECTION, glob);
        if (bus) fprintf(s, "MatchBus=%s\n", bus);
        if (id[1] != 0) fprintf(s, "MatchVendor=0x%04lX\n", id[1] & 0xffff);
        if (id[2] != 0) fprintf(s, "MatchProduct=0x%04lX\n", id[2] & 0xffff);
        if (glob[0]) fprintf(s, "MatchName=%s\n", glob);
        fputs("AttrEventCode=-BTN_LEFT;-BTN_RIGHT;-BTN_MIDDLE\n", s);
        if (fclose(s) == 0 && !strstr(have, section)) { fprintf(out, "%s%s", *count ? "\n" : "", section); ++*count; }
        free(section);
    }
    if (d) closedir(d);
}

/* rc.conf's touchpad_clicks in LOCAL_QUIRKS: for "pointing", clickpad_sections,
 * with those written before (settings --apply may run at boot before a
 * touchpad's driver has probed it); otherwise none. Tap to click and the
 * click method are the labwc renderer's and pointer.c's. -1 when the file cannot be
 * written; *pads (if not NULL): the clickpads with a section. */
static int apply_clicks(int *pads)
{
    char *have = quirks_sections(CLICKS_SECTION), *text = NULL;
    size_t len = 0;
    FILE *out = have ? open_memstream(&text, &len) : NULL;
    int count = 0;
    if (out && clicks == CLICKS_POINTING) {
        fputs(have, out);
        for (const char *s = have; (s = strstr(s, CLICKS_SECTION)) != NULL; s++) count++;
        clickpad_sections(out, have, &count);
    }
    int result = out && fclose(out) == 0 ? replace_quirks(CLICKS_SECTION, text) : -1;
    if (pads) *pads = count;
    free(have);
    free(text);
    return result;
}

/* rc.conf's input settings put into effect: libinput's quirks, the pointing
 * sticks, the shared display's rc.xml. 0, or -1 with apply_why. */
static int apply_all(void)
{
    int result = 0;
    apply_why[0] = '\0';
    if (apply_circular() < 0 || apply_clicks(NULL) < 0) {
        snprintf(apply_why, sizeof apply_why, _("cannot write %s"), LOCAL_QUIRKS);
        result = -1;
    }
    if (tp_present) {
        const int values[] = { tp_sens, tp_speed, tp_pts };
        for (int s = 0; s < ntp_dirs; s++)
            for (size_t i = 0; i < sizeof tp_attrs / sizeof tp_attrs[0]; i++) {
                char path[sizeof tp_dirs[0] + 32];
                snprintf(path, sizeof path, "%.95s/%.20s", tp_dirs[s], tp_attrs[i]);
                FILE *f = fopen(path, "we"); /* sysfs takes the value as it is written: fclose says how */
                int ok = f && fprintf(f, "%d\n", values[i]) > 0, err = errno;
                if (f && fclose(f) != 0 && ok) { ok = 0; err = errno; }
                if (!ok) { snprintf(apply_why, sizeof apply_why, _("cannot write %s: %s"), path, strerror(err)); result = -1; }
            }
    }
    if (apply_labwc() < 0) result = -1;
    return result;
}

struct setting_option { int value; const char *wire, *label, *notice; };
static const struct setting_option extd_options[] = {
    { .value = EXTD_AUTO, .label = N_("auto (GPU if supported)"), .notice = N_("Extended display uses GPU VA-API when supported and crisp 4:4:4; applies on next session.") },
    { .value = EXTD_HW, .wire = "hw", .label = N_("GPU hardware only"), .notice = N_("Extended display decodes on the GPU only (VA-API); refused without it; applies on next session.") },
    { .value = EXTD_SW, .wire = "sw", .label = N_("CPU sandbox only"), .notice = N_("Extended display uses the CPU-only sandbox decoder; applies on next session.") },
};
static const struct setting_option power_options[] = {
    { .value = PPROF_AUTO, .wire = "auto", .label = N_("Auto (battery power-saving)") }, { .value = PPROF_POWER, .wire = "power", .label = N_("Power saver") },
    { .value = PPROF_BALANCED, .wire = "balanced", .label = N_("Balanced") }, { .value = PPROF_PERF, .wire = "performance", .label = N_("Performance") },
};
static const struct setting_option boot_session_options[] = {
    { .value = 0, .wire = "home", .label = N_("Home screen"), .notice = N_("Start at Home after boot.") },
    { .value = 1, .wire = "desktop", .label = N_("Desktop"), .notice = N_("Start the shared Wayland desktop after boot.") },
    { .value = 2, .wire = "gaming", .label = N_("Gaming"), .notice = N_("Start the full-screen gaming session after boot.") },
};
static const struct setting_option power_button_options[] = {
    { .value = 0, .wire = "poweroff", .label = N_("Power off"), .notice = N_("Short-pressing the power button powers off cleanly.") },
    { .value = 1, .wire = "sleep", .label = N_("Sleep"), .notice = N_("Short-pressing the power button puts the computer to sleep.") },
};
static const struct setting_option gamepad_nav_options[] = {
    { .wire = "0", .notice = N_("Gamepad UI navigation off.") },
    { .value = 1, .wire = "1", .notice = N_("Gamepad UI navigation on (yields to gaming sessions).") },
};

/* Replay typed values in profile, then rc.conf order. A malformed overlay
 * with KEEP policy leaves the earlier valid value, not the compiled default. */
enum rc_type { RC_PRESENT, RC_NONEMPTY, RC_TOKEN, RC_NOT0, RC_STRING, RC_INT,
               RC_SCALED_INT, RC_ENUM, RC_DOUBLE, RC_INT64 };
enum { RC_SECURITY = 1, RC_NETWORK = 2, RC_SAVE = 4, RC_TRACKPOINT = 8,
       RC_KEEP = 16, RC_SKIP_EMPTY = 32, RC_CLAMP = 64, RC_LOGICAL = 128, RC_STRICT = 256, RC_MACHINE = 512, RC_GPU_POWER = 1024, RC_GPU_UNLOCK = 2048, RC_STORAGE = 4096 };
struct rc_binding {
    const char *key;
    enum rc_type type;
    void *target;
    size_t size;
    int flags, def, min, max, digits;
    const char *token, *empty, *skip, *service;
    const struct setting_option *options;
    int count, *seen;
    int (*accept)(const char *);
};
static const struct setting_option gsp_options[] = {
    { .value = NVGSP_AUTO, .wire = "auto", .label = N_("Auto") }, { .value = NVGSP_OFF, .wire = "off", .label = N_("Off") }, { .value = NVGSP_ON, .wire = "on", .label = N_("On") },
    { .value = NVGSP_OFF, .wire = "0" }, { .value = NVGSP_ON, .wire = "1" },
};
static const struct setting_option cpu_options[] = { { .value = 1, .wire = "auto" }, { .value = 0, .wire = "baseline" } };
static const struct setting_option clicks_options[] = {
    { .value = CLICKS_TAP, .label = N_("tap and press") }, { .value = CLICKS_PRESS, .wire = "press", .label = N_("press only") },
    { .value = CLICKS_POINTING, .wire = "pointing", .label = N_("pointing only") },
};
static const struct setting_option tp_scroll_options[] = {
    { .value = LABWC_TP_SCROLL_AUTO, .wire = "auto", .label = N_("auto (device default)"), .notice = N_("Touchpad scrolling set to auto (device default); round-touchpad quirk changes apply from the next display start.") },
    { .value = LABWC_TP_SCROLL_TWOFINGER, .wire = "twofinger", .label = N_("two-finger"), .notice = N_("Every touchpad scrolls with two fingers.") },
    { .value = LABWC_TP_SCROLL_EDGE, .wire = "edge", .label = N_("edge (linear)"), .notice = N_("Every touchpad uses linear edge scrolling.") },
    { .value = LABWC_TP_SCROLL_CIRCULAR, .wire = "circular", .label = N_("circular (outer ring)"), .notice = N_("Every touchpad uses circular outer-ring scrolling: programs after home, the shared display from its next start.") },
    { .value = LABWC_TP_SCROLL_NONE, .wire = "none", .label = N_("off"), .notice = N_("Touchpad scrolling turned off.") },
};
static const struct setting_option mid_scroll_options[] = {
    { .value = LABWC_MID_SCROLL_AUTO, .wire = "auto", .label = N_("auto (device default)"), .notice = N_("Middle-button scrolling set to device default.") },
    { .value = LABWC_MID_SCROLL_ON, .wire = "on", .label = N_("on"), .notice = N_("Middle-button scrolling on for mice and pointing devices.") },
    { .value = LABWC_MID_SCROLL_OFF, .wire = "off", .label = N_("off"), .notice = N_("Middle-button scrolling turned off.") },
};
static const struct setting_option tb_options[] = {
    { .value = -1, .label = N_("auto"), .notice = N_("Thunderbolt sharing set to auto; updating firewall...") },
    { .value = 1, .wire = "1", .label = N_("on"), .notice = N_("Thunderbolt link shared inside locachy-net; updating firewall...") },
    { .value = 0, .wire = "0", .label = N_("off"), .notice = N_("Thunderbolt link kept private to extended display; updating firewall...") },
};
static const struct setting_option auto_rotate_options[] = {
    { .value = TABLET_POLICY_OFF, .wire = "off", .label = N_("Off (locked)"), .notice = N_("Automatic rotation off; current orientation stays locked.") },
    { .value = TABLET_POLICY_TABLET, .wire = "tablet", .label = N_("In tablet mode"), .notice = N_("Automatic rotation in tablet mode.") },
    { .value = TABLET_POLICY_ON, .wire = "on", .label = N_("Always"), .notice = N_("Automatic rotation always on.") },
};
static const struct setting_option tablet_input_options[] = {
    { .value = TABLET_POLICY_OFF, .wire = "off", .label = N_("Stay on"), .notice = N_("Built-in keyboard and touchpad stay on.") },
    { .value = TABLET_POLICY_TABLET, .wire = "tablet", .label = N_("Off in tablet mode"), .notice = N_("Built-in keyboard and touchpad turn off in tablet mode.") },
    { .value = TABLET_POLICY_ON, .wire = "on", .label = N_("Always off"), .notice = N_("Built-in keyboard and touchpad stay off.") },
};
static const struct setting_option osk_options[] = {
    { .value = OSK_POLICY_OFF, .wire = "off", .label = N_("Off"), .notice = N_("On-screen keyboard off.") },
    { .value = OSK_POLICY_MANUAL, .wire = "manual", .label = N_("Manual only"), .notice = N_("On-screen keyboard opens manually from the top bar.") },
    { .value = OSK_POLICY_TABLET, .wire = "tablet", .label = N_("Auto in tablet mode"), .notice = N_("On-screen keyboard appears automatically in tablet mode.") },
    { .value = OSK_POLICY_ON, .wire = "on", .label = N_("Always auto"), .notice = N_("On-screen keyboard always appears automatically on text input.") },
};
static const struct setting_option osk_dock_options[] = {
    { .value = 1, .wire = "1", .label = N_("Dock (resize windows)"), .notice = N_("On-screen keyboard docks and resizes windows above it.") },
    { .value = 0, .wire = "0", .label = N_("Float over windows"), .notice = N_("On-screen keyboard floats over windows without resizing them.") },
};

static const struct rc_binding rc_bindings[] = {
    { .key = "pointer_accel", .type = RC_SCALED_INT, .target = &ptr_accel, .flags = RC_MACHINE | RC_SAVE, .def = PTR_ACCEL_DEFAULT },
    { .key = "hibernate_after", .type = RC_INT, .target = &hib_after, .flags = RC_MACHINE | RC_SAVE, .def = HIB_AFTER_DEFAULT },
    { .key = "lid_holdoff", .type = RC_INT, .target = &rc_lid_holdoff, .flags = RC_MACHINE | RC_SAVE | RC_KEEP | RC_SKIP_EMPTY, .def = LID_HOLDOFF_DEFAULT, .max = 120 },
    { .key = "battery_critical", .type = RC_INT, .target = &rc_battery_critical, .flags = RC_MACHINE | RC_SAVE | RC_KEEP | RC_SKIP_EMPTY, .def = BATTERY_CRITICAL_DEFAULT, .max = 50 },
    { .key = "service_tailscale", .type = RC_PRESENT, .target = &tailscale_enabled, .flags = RC_SAVE, .service = "tailscale" },
    { .key = "service_tailnet_ssh", .type = RC_NONEMPTY, .target = &ssh_service_on, .flags = RC_SAVE, .token = TAILNET_SSH_SERVICE },
    { .key = "trackpoint_sensitivity", .type = RC_INT, .target = &tp_sens, .flags = RC_MACHINE | RC_SAVE | RC_TRACKPOINT, .def = TP_SENS_DEFAULT },
    { .key = "trackpoint_speed", .type = RC_INT, .target = &tp_speed, .flags = RC_MACHINE | RC_SAVE | RC_TRACKPOINT, .def = TP_SPEED_DEFAULT },
    { .key = "trackpoint_press_to_select", .type = RC_INT, .target = &tp_pts, .flags = RC_MACHINE | RC_SAVE | RC_TRACKPOINT | RC_LOGICAL },
    { .key = "machine", .type = RC_STRING, .target = active_machine, .size = sizeof active_machine }, { .key = "update_repo", .type = RC_STRING, .target = update_repo, .size = sizeof update_repo }, { .key = "update_branch", .type = RC_STRING, .target = update_branch, .size = sizeof update_branch },
    { .key = "apps_repo", .type = RC_STRING, .target = apps_repo, .size = sizeof apps_repo }, { .key = "apps_branch", .type = RC_STRING, .target = apps_branch, .size = sizeof apps_branch }, { .key = "boot_cmdline", .type = RC_STRING, .target = boot_cmdline, .size = sizeof boot_cmdline, .flags = RC_MACHINE }, { .key = "boot_kernel", .type = RC_STRING, .target = boot_kernel, .size = sizeof boot_kernel },
    { .key = "tor_front", .type = RC_STRING, .target = tor_front, .size = sizeof tor_front, .flags = RC_NETWORK }, { .key = "debug_link_interface", .type = RC_STRING, .target = link_dev, .size = sizeof link_dev }, { .key = "wallpaper", .type = RC_STRING, .target = wallpaper_path, .size = sizeof wallpaper_path },
    { .key = "control_center_items", .type = RC_STRING, .target = cc_items_cfg, .size = sizeof cc_items_cfg },
    { .key = "notifications_dnd", .type = RC_INT, .target = &notes_dnd, .flags = RC_LOGICAL },
    { .key = "gamepad_nav", .type = RC_INT, .target = &gamepad_nav, .flags = RC_MACHINE | RC_LOGICAL, .def = 1 },
    { .key = "key_terminal", .type = RC_STRING, .target = terminal_key, .size = sizeof terminal_key }, { .key = "key_lock", .type = RC_STRING, .target = lock_key, .size = sizeof lock_key }, { .key = "key_home", .type = RC_STRING, .target = home_key, .size = sizeof home_key }, { .key = "key_search", .type = RC_STRING, .target = search_key, .size = sizeof search_key },
    { .key = "key_tablet", .type = RC_STRING, .target = tablet_key, .size = sizeof tablet_key }, { .key = "internal_input", .type = RC_STRING, .target = internal_input_cfg, .size = sizeof internal_input_cfg },
    { .key = "key_ime", .type = RC_STRING, .target = ime_keys[0], .size = sizeof ime_keys[0] }, { .key = "key_ime_cn", .type = RC_STRING, .target = ime_keys[1], .size = sizeof ime_keys[1] }, { .key = "key_ime_raw", .type = RC_STRING, .target = ime_keys[2], .size = sizeof ime_keys[2] }, { .key = "key_ime_width", .type = RC_STRING, .target = ime_keys[3], .size = sizeof ime_keys[3] },
    { .key = "display_card", .type = RC_STRING, .target = display_card_cfg, .size = sizeof display_card_cfg, .empty = "auto", .flags = RC_MACHINE }, { .key = "extdisplay_card", .type = RC_STRING, .target = extdisplay_card_cfg, .size = sizeof extdisplay_card_cfg, .empty = "auto", .flags = RC_MACHINE },
    { .key = "compute_default_env", .type = RC_STRING, .target = compute_default_env, .size = sizeof compute_default_env }, { .key = "compute_storage", .type = RC_STRING, .target = compute_storage_cfg, .size = sizeof compute_storage_cfg, .skip = "none", .flags = RC_STORAGE },
    { .key = "gpu_power_method", .type = RC_STRING, .target = gpu_power_method, .size = sizeof gpu_power_method, .flags = RC_MACHINE }, { .key = "gpu_power_mode", .type = RC_STRING, .target = gpu_power_mode, .size = sizeof gpu_power_mode, .empty = "auto", .flags = RC_GPU_POWER | RC_MACHINE }, { .key = "face_dlib", .type = RC_STRING, .target = face_dlib, .size = sizeof face_dlib },
    { .key = "nvidia_driver", .type = RC_STRING, .target = gpu_driver_cfg, .size = sizeof gpu_driver_cfg, .accept = gpu_driver_branch_ok }, { .key = "gpu_unlock_targets", .type = RC_STRING, .target = gpu_unlock_cfg, .size = sizeof gpu_unlock_cfg, .skip = "0", .empty = "off", .flags = RC_GPU_UNLOCK | RC_MACHINE },
    { .key = "service_bluetooth", .type = RC_PRESENT, .target = &bluetooth_on }, { .key = "service_rclone", .type = RC_PRESENT, .target = &rclone_on },
    { .key = "service_clash", .type = RC_PRESENT, .target = &clash_on, .flags = RC_NETWORK }, { .key = "service_tor", .type = RC_PRESENT, .target = &tor_on, .flags = RC_NETWORK },
    { .key = "service_ntp", .type = RC_PRESENT, .target = &ntp_on }, { .key = "service_timezone", .type = RC_PRESENT, .target = &tz_auto }, { .key = "service_link", .type = RC_PRESENT, .target = &link_on },
    { .key = "service_search", .type = RC_PRESENT, .target = &search_on }, { .key = "service_compute", .type = RC_NONEMPTY, .target = &compute_on },
    { .key = "ssh_listen", .type = RC_TOKEN, .target = &ssh_listen_lan, .token = "lan" }, { .key = "ssh_password", .type = RC_TOKEN, .target = &ssh_password }, { .key = "boot_verbose", .type = RC_TOKEN, .target = &boot_verbose },
    { .key = "clash_mode", .type = RC_TOKEN, .target = &clash_proxy, .flags = RC_NETWORK, .token = "proxy" },
    { .key = "login_skip", .type = RC_TOKEN, .target = &login_skip, .flags = RC_SECURITY }, { .key = "auto_lock", .type = RC_NOT0, .target = &auto_lock, .flags = RC_SECURITY, .def = 1 },
    { .key = "unlock_fingerprint", .type = RC_TOKEN, .target = &fingerprint_on, .flags = RC_SECURITY }, { .key = "unlock_face", .type = RC_TOKEN, .target = &face_on, .flags = RC_SECURITY },
    { .key = "lock_mode", .type = RC_TOKEN, .target = &lock_high, .flags = RC_SECURITY, .token = "high" }, { .key = "duress_enabled", .type = RC_TOKEN, .target = &duress_on, .flags = RC_SECURITY },
    { .key = "auto_blank", .type = RC_TOKEN, .target = &auto_blank }, { .key = "extdisplay_paired_only", .type = RC_TOKEN, .target = &extd_paired_only }, { .key = "compute_bind_tb", .type = RC_TOKEN, .target = &compute_bind_tb },
    { .key = "gpu_graphics_policy", .type = RC_TOKEN, .target = &gpu_graphics_auto, .token = "auto" }, { .key = "nvidia_powerd", .type = RC_TOKEN, .target = &nvidia_powerd_on, .flags = RC_GPU_POWER | RC_MACHINE },
    { .key = "battery_charge_adaptive", .type = RC_TOKEN, .target = &rc_bat_adaptive }, { .key = "term_network", .type = RC_NOT0, .target = &term_net }, { .key = "search_docs", .type = RC_NOT0, .target = &search_docs },
    { .key = "zram", .type = RC_NOT0, .target = &zram_on }, { .key = "compute_gpu", .type = RC_NOT0, .target = &compute_gpu }, { .key = "ime_english", .type = RC_TOKEN, .target = &ime_en },
    { .key = "tablet_ignore_lid", .type = RC_TOKEN, .target = &tablet_ignore_lid },
    { .key = "auto_rotate", .type = RC_ENUM, .target = &auto_rotate_mode, .options = auto_rotate_options, .count = sizeof auto_rotate_options / sizeof *auto_rotate_options, .def = TABLET_POLICY_OFF },
    { .key = "tablet_disable_input", .type = RC_ENUM, .target = &tablet_disable_input_mode, .options = tablet_input_options, .count = sizeof tablet_input_options / sizeof *tablet_input_options, .def = TABLET_POLICY_OFF },
    { .key = "osk", .type = RC_ENUM, .target = &osk_mode, .options = osk_options, .count = sizeof osk_options / sizeof *osk_options, .def = OSK_POLICY_TABLET },
    { .key = "osk_dock", .type = RC_NOT0, .target = &osk_dock, .def = 1 }, { .key = "volume_feedback", .type = RC_NOT0, .target = &volume_feedback, .def = 1 },
    { .key = "osk_height", .type = RC_INT, .target = &osk_row_height, .flags = RC_CLAMP, .def = OSK_ROW_HEIGHT_DEF, .min = OSK_ROW_HEIGHT_MIN, .max = OSK_ROW_HEIGHT_MAX },
    { .key = "touchpad_scroll", .type = RC_ENUM, .target = &tp_scroll, .options = tp_scroll_options, .count = sizeof tp_scroll_options / sizeof *tp_scroll_options, .def = LABWC_TP_SCROLL_AUTO, .seen = &tp_scroll_seen, .flags = RC_MACHINE },
    { .key = "middle_button_scroll", .type = RC_ENUM, .target = &mid_scroll, .options = mid_scroll_options, .count = sizeof mid_scroll_options / sizeof *mid_scroll_options, .def = LABWC_MID_SCROLL_AUTO, .flags = RC_MACHINE },
    { .key = "extdisplay_tb_shared", .type = RC_ENUM, .target = &extd_tb_shared, .options = tb_options, .count = sizeof tb_options / sizeof *tb_options, .def = -1 },
    { .key = "battery_charge_start", .type = RC_INT, .target = &rc_bat_start, .flags = RC_KEEP | RC_SKIP_EMPTY, .max = 99 },
    { .key = "battery_charge_end", .type = RC_INT, .target = &rc_bat_end, .flags = RC_KEEP | RC_SKIP_EMPTY, .min = 20, .max = 100 },
    { .key = "ssh_port", .type = RC_INT, .target = &ssh_port, .flags = RC_KEEP | RC_STRICT, .def = 22, .min = 1, .max = 65535 },
    { .key = "touchpad_circular_width", .type = RC_INT, .target = &circular_width, .flags = RC_MACHINE | RC_KEEP, .def = CIRCULAR_WIDTH_DEFAULT, .min = 1, .max = 50, .seen = &circular_width_set },
    { .key = "touchpad_circular_dwell", .type = RC_INT, .target = &circular_delay, .flags = RC_MACHINE | RC_KEEP, .def = CIRCULAR_DELAY_DEFAULT, .max = 2000, .seen = &circular_delay_set },
    { .key = "lock_after", .type = RC_INT, .target = &lock_after, .flags = RC_CLAMP, .max = INT_MAX },
    { .key = "lock_grace", .type = RC_INT, .target = &lock_grace, .def = 5, .max = 900, .digits = 5 },
    { .key = "blank_after", .type = RC_INT, .target = &blank_after, .def = DEFAULT_BLANK_AFTER, .min = 1, .max = MAX_BLANK_AFTER, .digits = 5 },
    { .key = "winmaint_size_gib", .type = RC_INT, .target = &winmaint_size_gib, .flags = RC_KEEP | RC_SKIP_EMPTY, .min = 40, .max = 4096, .digits = 4 },
    { .key = "repos_rank_days", .type = RC_DOUBLE, .target = &repos_rank_days, .def = 1, .max = 3650 },
    { .key = "battery_charge_full_until", .type = RC_INT64, .target = &rc_bat_full_until },
    { .key = "touchpad_clicks", .type = RC_ENUM, .target = &clicks, .options = clicks_options, .count = sizeof clicks_options / sizeof *clicks_options, .def = CLICKS_TAP }, { .key = "power_profile", .type = RC_ENUM, .target = &power_profile, .options = power_options, .count = sizeof power_options / sizeof *power_options, .def = PPROF_AUTO },
    { .key = "extdisplay_decode", .type = RC_ENUM, .target = &extd_decode, .options = extd_options, .count = sizeof extd_options / sizeof *extd_options, .def = EXTD_AUTO }, { .key = "cpu_opt", .type = RC_ENUM, .target = &cpu_opt_auto, .options = cpu_options, .count = sizeof cpu_options / sizeof *cpu_options, .def = -1 },
    { .key = "nvidia_gsp", .type = RC_ENUM, .target = &gpu_gsp_mode, .options = gsp_options, .count = sizeof gsp_options / sizeof *gsp_options, .def = NVGSP_AUTO },
    { .key = "boot_session", .type = RC_ENUM, .target = &boot_session, .options = boot_session_options, .count = sizeof boot_session_options / sizeof *boot_session_options },
    { .key = "power_button", .type = RC_ENUM, .target = &power_button, .options = power_button_options, .count = sizeof power_button_options / sizeof *power_button_options, .flags = RC_MACHINE },
};

#define MAX_MOD_PKGS 8
static struct module_packages { char mod[32], pkgs[160]; } machine_mod_pkgs[MAX_MOD_PKGS];
static int nmachine_mod_pkgs;

static void on_rc(const char *key, const char *value, void *arg)
{
    (void)arg;
    if (strcmp(key, "touchpad_circular") == 0) {
        if (!tp_scroll_seen) {
            if (value && strcmp(value, "1") == 0) tp_scroll = LABWC_TP_SCROLL_CIRCULAR;
            else if (value && strcmp(value, "0") == 0) tp_scroll = LABWC_TP_SCROLL_TWOFINGER;
            else tp_scroll = LABWC_TP_SCROLL_AUTO;
        }
        return;
    }
    if (strncmp(key, "module_packages_", 16) == 0 && key[16]) {
        struct module_packages *m = base_named_slot(machine_mod_pkgs, &nmachine_mod_pkgs, MAX_MOD_PKGS,
                sizeof *machine_mod_pkgs, offsetof(struct module_packages, mod), sizeof m->mod,
                key + 16, value && *value, NULL);
        if (m) base_copy_z(m->pkgs, sizeof m->pkgs, value ? value : "");
        return;
    }
    for (size_t i = 0; i < sizeof rc_bindings / sizeof *rc_bindings; i++) {
        const struct rc_binding *b = &rc_bindings[i];
        if (strcmp(key, b->key) != 0) continue;
        int n = b->def, valid = 1;
        char *end;
        if (value && !*value && (b->flags & RC_SKIP_EMPTY)) return;
        if (b->type == RC_STRING) {
            if (!value || (b->skip && !strcmp(b->skip, value)) || (b->accept && !b->accept(value))) value = "";
            base_copy_z(b->target, b->size, *value || !b->empty ? value : b->empty);
            return;
        }
        switch (b->type) {
        case RC_PRESENT: n = value != NULL; break;
        case RC_NONEMPTY: n = value && *value; break;
        case RC_TOKEN: n = value && !strcmp(value, b->token ? b->token : "1"); break;
        case RC_NOT0: n = !value || strcmp(value, "0"); break;
        case RC_ENUM:
            for (int k = 0; value && k < b->count; k++)
                if (b->options[k].wire && !strcmp(value, b->options[k].wire)) n = b->options[k].value;
            break;
        case RC_DOUBLE: {
            double d = value ? strtod(value, &end) : b->def;
            if (value && (end == value || *end || d != d)) d = b->def;
            *(double *)b->target = d < b->min ? b->min : d > b->max ? b->max : d;
            return;
        }
        case RC_INT64: {
            errno = 0;
            long long x = value ? strtoll(value, &end, 10) : 0;
            *(int64_t *)b->target = value && !errno && end != value && !*end && x > 0 ? x : 0;
            return;
        }
        case RC_SCALED_INT:
            if (value) { double d = atof(value); n = (int)(d * 10.0 + (d >= 0 ? 0.5 : -0.5)); }
            break;
        case RC_INT:
            if (!value) break;
            if (b->flags & RC_STRICT) {
                if (!*value) break;
                long x = strtol(value, &end, 10);
                valid = end != value && !*end && x >= b->min && x <= b->max;
                if (valid) n = (int)x;
            } else {
                size_t digits = b->digits ? strspn(value, "0123456789") : 0;
                valid = !b->digits || (digits && digits <= (size_t)b->digits && !value[digits]);
                if (valid) n = atoi(value);
            }
            if (b->flags & RC_LOGICAL) n = !!n;
            if (b->flags & RC_CLAMP) n = base_clamp(n, b->min, b->max);
            else if (b->max && (n < b->min || n > b->max)) valid = 0;
            break;
        default: break;
        }
        if (valid || !(b->flags & RC_KEEP)) *(int *)b->target = valid ? n : b->def;
        if (value && valid && b->seen) *b->seen = 1;
        return;
    }
}

static void rc_reset_defaults(int mask)
{
    for (size_t i = 0; i < sizeof rc_bindings / sizeof *rc_bindings; i++) {
        const struct rc_binding *b = &rc_bindings[i];
        if (!(b->flags & mask)) continue;
        on_rc(b->key, NULL, NULL);
        if (b->seen) *b->seen = 0;
    }
}

static void reload_rc_policy(int mask)
{
    struct conf_field fields[sizeof rc_bindings / sizeof *rc_bindings];
    char values[sizeof fields / sizeof *fields][sizeof tor_front + 32];
    size_t n = 0;
    for (size_t i = 0; i < sizeof rc_bindings / sizeof *rc_bindings; i++) {
        const struct rc_binding *b = &rc_bindings[i];
        if (!(b->flags & mask)) continue;
        fields[n] = (struct conf_field){ b->key, values[n], sizeof values[n], 0 };
        n++;
    }
    if (rc_read_fields(fields, n) < 0) return;
    for (size_t i = 0; i < n; i++) on_rc(fields[i].name, fields[i].found ? fields[i].out : NULL, NULL);
}

static int js_string(struct json_object *obj, const char *key, char *out, size_t size)
{
    const char *s = jobj_str(obj, key, NULL);
    base_copy_z(out, size, s);
    return s != NULL;
}

/* The packages installed, from pacman's local database: an entry
 * NAME-VERSION-RELEASE each (neither of the last two has a '-'), whose desc
 * lists what else it provides (%PROVIDES%: NAME or NAME=VERSION). Read when
 * first asked, again after a package job (pkg_db_forget). */
#ifndef PACMAN_LOCAL
#define PACMAN_LOCAL "/var/lib/pacman/local"
#endif
struct pkg_list {
    char **v;
    size_t n, cap;
};
static struct pkg_list pkg_db_names, pkg_db_provided;
static int pkg_db_read; /* 0 nothing, 1 the names, 2 also what they provide */

static int by_name(const void *a, const void *b)
{
    return strcmp(a, b);
}

static int by_string(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void pkg_list_add(struct pkg_list *l, const char *name, size_t len)
{
    if (l->n == l->cap) {
        size_t cap = l->cap ? l->cap * 2 : 256;
        char **v = realloc(l->v, cap * sizeof *v);
        if (!v) return;
        l->v = v;
        l->cap = cap;
    }
    char *copy = strndup(name, len);
    if (copy) l->v[l->n++] = copy;
}

static void pkg_db_forget(void)
{
    for (int k = 0; k < 2; k++) {
        struct pkg_list *l = k ? &pkg_db_provided : &pkg_db_names;
        for (size_t i = 0; i < l->n; i++) free(l->v[i]);
        free(l->v);
        memset(l, 0, sizeof *l);
    }
    pkg_db_read = 0;
}

/* want 1: the names; 2: also what each provides. */
static void pkg_db_load(int want)
{
    if (pkg_db_read >= want) return;
    DIR *d = opendir(PACMAN_LOCAL);
    if (!d) say("settings: cannot read %s: %m", PACMAN_LOCAL);
        static char desc[65536];
    for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
        char *rel = strrchr(e->d_name, '-'), *ver = rel ? memrchr(e->d_name, '-', (size_t)(rel - e->d_name)) : NULL;
        if (e->d_name[0] == '.' || !ver || ver == e->d_name) continue;
        if (pkg_db_read < 1) pkg_list_add(&pkg_db_names, e->d_name, (size_t)(ver - e->d_name));
        if (want < 2) continue;
        char path[600];
        snprintf(path, sizeof path, "%.300s/%.255s/desc", PACMAN_LOCAL, e->d_name);
        if (base_read_text(path, desc, sizeof desc) <= 0) continue;
        char *p = strstr(desc, "%PROVIDES%\n");
        for (p = p ? p + 11 : NULL; p && *p && *p != '\n';) {
            size_t len = strcspn(p, "\n"), tok = strcspn(p, "=<>\n");
            pkg_list_add(&pkg_db_provided, p, tok < len ? tok : len);
            p += len + (p[len] == '\n');
        }
    }
    if (d) closedir(d);
    if (pkg_db_names.n) qsort(pkg_db_names.v, pkg_db_names.n, sizeof *pkg_db_names.v, by_string);
    if (pkg_db_provided.n) qsort(pkg_db_provided.v, pkg_db_provided.n, sizeof *pkg_db_provided.v, by_string);
    pkg_db_read = want;
}

static int pkg_installed(const char *name)
{
    pkg_db_load(1);
    return pkg_db_names.n && bsearch(&name, pkg_db_names.v, pkg_db_names.n, sizeof *pkg_db_names.v, by_string) != NULL;
}

static int pkg_satisfied(const char *name)
{
    if (pkg_installed(name)) return 1;
    pkg_db_load(2);
    return pkg_db_provided.n && bsearch(&name, pkg_db_provided.v, pkg_db_provided.n, sizeof *pkg_db_provided.v, by_string) != NULL;
}

/* The optional modules, as link/modules.json (installed by make.sh) defines them. */
#ifndef MODULES_JSON_PATH
#define MODULES_JSON_PATH "/usr/local/share/locachy/modules.json"
#endif
#define MAX_MODULES 48
#define MODULE_PKG_MAX 24
#define MODULE_RC_MAX 8
#define MODULE_REQ_MAX 8
struct module {
    char id[32], description[256], fontconfig_lang[16];
    char packages[MODULE_PKG_MAX][64];
    char rc_keys[MODULE_RC_MAX][48], rc_vals[MODULE_RC_MAX][160];
    char requires[MODULE_REQ_MAX][64];
    int npackages, nrc, nrequires;
};
static struct module module_tab[MAX_MODULES];
static int nmodule_tab = -1; /* -1: not read yet */
static char modules_error[160]; /* why there are none */

/* Words of a JSON array of strings into out (each without blanks): how many. */
static int js_words(struct json_object *a, char (*out)[64], int max, size_t size)
{
    int n = 0;
    size_t len = a ? json_object_array_length(a) : 0;
    for (size_t i = 0; i < len && n < max; i++) {
        struct json_object *el = json_object_array_get_idx(a, i);
        const char *w = el && json_object_is_type(el, json_type_string) ? json_object_get_string(el) : "";
        if (w[0] && strlen(w) < size && !strpbrk(w, " \t\r\n")) base_copy_z(out[n++], size, w);
    }
    return n;
}

static void load_modules(void)
{
    nmodule_tab = 0;
    modules_error[0] = '\0';
    char *text = malloc(262144);
    struct json_object *root = text && base_read_text(MODULES_JSON_PATH, text, 262144) > 0 ? jobj_parse_object(text) : NULL;
    free(text);
    if (!root) {
        snprintf(modules_error, sizeof modules_error, _("cannot read %.120s"), MODULES_JSON_PATH);
        say("settings: %s", modules_error);
        return;
    }
    json_object_object_foreach(root, id, entry) {
        struct module *m = &module_tab[nmodule_tab];
        if (nmodule_tab >= MAX_MODULES || !json_object_is_type(entry, json_type_object) || strlen(id) >= sizeof m->id) continue;
        memset(m, 0, sizeof *m);
        base_copy_z(m->id, sizeof m->id, id);
        js_string(entry, "description", m->description, sizeof m->description);
        js_string(entry, "fontconfig_lang", m->fontconfig_lang, sizeof m->fontconfig_lang);
        m->npackages = js_words(jobj_arr(entry, "packages"), m->packages, MODULE_PKG_MAX, sizeof m->packages[0]);
        m->nrequires = js_words(jobj_arr(entry, "requires"), m->requires, MODULE_REQ_MAX, sizeof m->requires[0]);
        struct json_object *rc = jobj_obj(entry, "rc");
        if (rc) {
            json_object_object_foreach(rc, key, value) {
                if (m->nrc < MODULE_RC_MAX && json_object_is_type(value, json_type_string) && key[0] &&
                    strlen(key) < sizeof m->rc_keys[0] && json_object_get_string_len(value) < (int)sizeof m->rc_vals[0]) {
                    base_copy_z(m->rc_keys[m->nrc], sizeof m->rc_keys[0], key);
                    base_copy_z(m->rc_vals[m->nrc++], sizeof m->rc_vals[0], json_object_get_string(value));
                }
            }
        }
        if (m->npackages) nmodule_tab++;
    }
    json_object_put(root);
}

static struct module *module_find(const char *id)
{
    if (nmodule_tab < 0) load_modules();
    for (int i = 0; i < nmodule_tab; i++) if (!strcmp(module_tab[i].id, id)) return &module_tab[i];
    return NULL;
}

static const char *module_label(const struct module *m) { return m->description[0] ? _(m->description) : m->id; }

static const char *module_rc_value(const char *id, const char *key)
{
    const struct module *m = module_find(id);
    for (int k = 0; m && k < m->nrc; k++) if (!strcmp(m->rc_keys[k], key)) return m->rc_vals[k];
    return "";
}

static char module_font_lang[16];
static int module_font_present = -1;

static int module_package_state(const struct module *m, int all)
{
    if (!m) return 0;
    if (m->fontconfig_lang[0]) {
        const char *lang = m->fontconfig_lang;
        if (module_font_present < 0 || strcmp(module_font_lang, lang) != 0) {
            base_copy_z(module_font_lang, sizeof module_font_lang, lang);
            module_font_present = font_lang_present(lang) == 1;
        }
        return module_font_present;
    }
    for (int k = 0; k < m->npackages; k++) if (pkg_satisfied(m->packages[k]) != all) return !all;
    return all;
}

static int module_present(const struct module *m) { return module_package_state(m, 0); }
static int module_complete(const struct module *m) { return module_package_state(m, 1); }

static int module_requires(const struct module *m, const char *id)
{
    for (int k = 0; k < m->nrequires; k++) if (!strcmp(m->requires[k], id)) return 1;
    return 0;
}

/* rc.conf with the pointer, power and Tailscale rows' values, in one transaction. */
enum { SETTINGS_SAVE_KEYS = 9 };

static const char *rc_save_text(const struct rc_binding *b, int value, char out[24])
{
    if (b->service) return value ? module_rc_value(b->service, b->key) : NULL;
    if (b->token) return value ? b->token : NULL;
    if (b->type == RC_SCALED_INT) snprintf(out, 24, "%.1f", value / 10.0);
    else snprintf(out, 24, "%d", value);
    return out;
}

/* Read the machine choice and own keys from the locked snapshot. Unlike
 * rc_read_fields, this distinguishes a missing overlay from an empty one. */
static int save_rc_transform(const char *old, size_t length, int exists, char **out, size_t *outlen, void *arg)
{
    const struct rc_binding *bindings[SETTINGS_SAVE_KEYS];
    struct conf_field local[SETTINGS_SAVE_KEYS + 1], profile[SETTINGS_SAVE_KEYS];
    char machine[64] = "", here[SETTINGS_SAVE_KEYS][160], lower[SETTINGS_SAVE_KEYS][160];
    size_t count = 0;
    for (size_t i = 0; i < sizeof rc_bindings / sizeof *rc_bindings; i++) {
        const struct rc_binding *b = &rc_bindings[i];
        if (!(b->flags & RC_SAVE) || ((b->flags & RC_TRACKPOINT) && !tp_present)) continue;
        if (count == SETTINGS_SAVE_KEYS) { errno = EOVERFLOW; return -1; }
        bindings[count] = b;
        local[count] = (struct conf_field){ b->key, here[count], sizeof here[count], 0 };
        profile[count] = (struct conf_field){ b->key, lower[count], sizeof lower[count], 0 };
        count++;
    }
    local[count] = (struct conf_field){ "machine", machine, sizeof machine, 0 };
    if (conf_read_fields_text(old, length, local, count + 1) < 0) return -1;
    if (base_valid_app_name(machine, 1)) {
        char path[sizeof MACHINES_DIR + sizeof machine + 8];
        snprintf(path, sizeof path, MACHINES_DIR "/%s.conf", machine);
        if (conf_read_fields(path, profile, count) < 0 && errno != ENOENT) return -1;
    }
    struct conf_change changes[SETTINGS_SAVE_KEYS];
    char desired[SETTINGS_SAVE_KEYS][24];
    size_t n = 0;
    for (size_t i = 0; i < count; i++) {
        const struct rc_binding *b = bindings[i];
        char def[24];
        const char *want = rc_save_text(b, *(const int *)b->target, desired[i]);
        const char *fallback = profile[i].found ? lower[i] : rc_save_text(b, b->def, def);
        const char *current = local[i].found ? here[i] : fallback;
        if (want ? current && !strcmp(current, want) : !current || !*current) continue;
        changes[n++] = (struct conf_change){ b->key, want ?
            (profile[i].found && !strcmp(lower[i], want) ? NULL : want) :
            (profile[i].found && lower[i][0] ? "" : NULL) };
    }
    if (!n) return 1;
    int rc = conf_changes_apply(old, length, exists, changes, n, out, outlen);
    *(int *)arg = rc == 0;
    return rc;
}

static int save_rc(void)
{
    if (tailscale_enabled && !module_rc_value("tailscale", "service_tailscale")[0]) {
        noticef(_("%s: no %s line in %.200s."), "tailscale", "service_tailscale", MODULES_JSON_PATH);
        return -1;
    }
    int changed = 0;
    if (conf_transaction(RC_CONF, save_rc_transform, &changed) < 0) {
        noticef(_("Cannot write %s: %s."), RC_CONF, strerror(errno));
        return -1;
    }
    if (changed) kill(1, SIGHUP);
    return 0;
}

static int module_installed(const struct module *m);

static int module_id_installed(const char *id)
{
    return module_installed(module_find(id));
}

/* Full-system Tor (tor-client, tor-enforce): installed (tor, and lyrebird
 * for bridges) and its choice are two rows, as for Clash. Tor never goes out
 * by itself, so the choices are its fronts: off (direct), through Clash
 * (mihomo), through the bridges the user gave (obfs4 or WebTunnel). A choice
 * is offered only when its front is there; a front Tor is using cannot be
 * switched off or removed, nor Tor removed while it is on; nothing goes
 * direct but by choosing off. Tor itself is the module's first package; the
 * rest of it (lyrebird) carries the bridges. */
static int tor_installed(void)
{
    const struct module *m = module_find("tor");
    return m && pkg_satisfied(m->packages[0]);
}

/* 0 off, 1 through Clash, 2 through bridges. */
static int tor_choice(void)
{
    return !tor_on ? 0 : strcmp(tor_front, "bridges") == 0 ? 2 : 1;
}

static void command_output(char *const argv[], char *buf, size_t size);
static void poll_settings_jobs(const int *only);
static int submit_job(const char *kind, const char *const args[], int *slot, const char *failed, const char *subject);
static int job_waiting(const int *slot);

static struct json_object *status_json(const char *path, char *buf, size_t size)
{
    if (access(path, X_OK) != 0) return NULL;
    char *const argv[] = { (char *)path, "status", "--json", NULL };
    buf[0] = '\0';
    command_output(argv, buf, size);
    return jobj_parse_object(buf);
}

static char tpm_summary[160] = "-", sb_summary[160] = "-", hsi_summary[96] = "-";
static int tpm_pending, tpm_bound, tpm_job;

static void load_tpm_status(void)
{
    char buf[4096] = "";
    struct json_object *root = status_json("/usr/local/bin/locachy-tpm", buf, sizeof buf), *v;
    if (!root) {
        base_copy_z(tpm_summary, sizeof tpm_summary, "-");
        if (buf[0]) { tpm_bound = tpm_pending = 0; base_copy_z(sb_summary, sizeof sb_summary, "-"); }
        return;
    }
    int ver = 0, has_luks = 0, active = 0, bound = 0, bound_own = 0, sb_own = 0, setup_mode = 0, sb = 0, pending = 0;
    const struct json_field tf[] = {
        { "tpm_active", JSON_F_BOOL, &active, 0, 0 }, { "bound_own_keys", JSON_F_BOOL, &bound_own, 0, 0 },
        { "pending", JSON_F_BOOL, &pending, 0, 0 }, { "secure_boot_own", JSON_F_BOOL, &sb_own, 0, 0 },
        { "setup_mode", JSON_F_BOOL, &setup_mode, 0, 0 }, { "secure_boot", JSON_F_BOOL, &sb, 0, 0 },
    };
    jobj_decode_fields(root, tf, sizeof tf / sizeof *tf);
    int64_t tv = jobj_int64(root, "tpm_version", 0);
    if (tv == 1 || tv == 2) ver = (int)tv;
    if ((v = jobj_arr(root, "luks_devices")) != NULL) {
        for (size_t i = 0, n = json_object_array_length(v); i < n && !has_luks; i++) {
            struct json_object *el = json_object_array_get_idx(v, i);
            has_luks = el && json_object_is_type(el, json_type_string) && json_object_get_string(el)[0];
        }
    }
    if ((v = jobj_obj(root, "enrolled")) != NULL) {
        json_object_object_foreach(v, dev_key, dev_toks) {
            (void)dev_key;
            size_t nt = dev_toks && json_object_is_type(dev_toks, json_type_array) ? json_object_array_length(dev_toks) : 0;
            for (size_t i = 0; i < nt && !bound; i++) {
                const char *ts = jobj_str(json_object_array_get_idx(dev_toks, i), "type", "");
                bound = strcmp(ts, "systemd-tpm2") == 0 || strcmp(ts, "locachy-tpm12") == 0;
            }
            if (bound) break;
        }
    }
    json_object_put(root);
    tpm_bound = has_luks && bound;
    tpm_pending = pending;
    /* TRANSLATORS: Enter and Delete are key names; keep them. */
    base_copy_z(sb_summary, sizeof sb_summary,
                sb_own ? _("on, with this computer's own keys") :
                setup_mode ? _("setup mode (Enter: enroll this computer's keys)") :
                sb ? _("on, with the firmware's keys") : _("off"));
    base_copy_z(tpm_summary, sizeof tpm_summary,
                tpm_pending ? _("bound at the next start with Secure Boot on this computer's keys") :
                !has_luks ? _("no LUKS2 disk") : ver == 0 ? _("no TPM chip") :
                !active ? _("TPM 1.2 disabled in BIOS") :
                bound ? (ver == 1 ? _("TPM 1.2 bound (Delete: unbind)") :
                         bound_own ? _("TPM 2.0 bound to this computer's Secure Boot keys (Delete: unbind)") :
                         _("TPM 2.0 bound (Delete: unbind)")) :
                ver == 2 ? _("TPM 2.0 (Enter: bind auto-unlock)") : _("TPM 1.2 (Enter: bind auto-unlock)"));
}

#define FWUPDMGR "/usr/bin/fwupdmgr"
static int hsi_loaded;

static void load_hsi(void)
{
    char buf[8192];
    hsi_loaded = 1;
    if (access(FWUPDMGR, X_OK) != 0) { base_copy_z(hsi_summary, sizeof hsi_summary, _("fwupd is not installed")); return; }
    char *const argv[] = { FWUPDMGR, "security", "--no-unreported-check", "--no-security-fix", "--no-reboot-check", NULL };
    command_output(argv, buf, sizeof buf);
    const char *id = strstr(buf, "HSI:");
    if (id) snprintf(hsi_summary, sizeof hsi_summary, "%.*s", (int)strcspn(id, "\033\r\n"), id);
    else base_copy_z(hsi_summary, sizeof hsi_summary, _("Enter: fwupd's report"));
}

#define LOCACHY_DURESS "/usr/local/bin/locachy-duress"
static int duress_pw_set, duress_luks;

static void load_duress_status(void)
{
    char buf[128] = "", word[2][16] = { "", "" };
    duress_pw_set = duress_luks = 0;
    if (access(LOCACHY_DURESS, X_OK) != 0) return;
    char *const argv[] = { LOCACHY_DURESS, "status", NULL };
    command_output(argv, buf, sizeof buf);
    if (sscanf(buf, "%15s %15s", word[0], word[1]) == 2) {
        duress_pw_set = strcmp(word[0], "set") == 0;
        duress_luks = strcmp(word[1], "luks") == 0;
    }
}

static const char *const fingers[] = {
    "right-index-finger", "left-index-finger", "right-thumb", "left-thumb", "right-middle-finger",
    "left-middle-finger", "right-ring-finger", "left-ring-finger", "right-little-finger", "left-little-finger",
};
#define NFINGERS ((int)(sizeof fingers / sizeof fingers[0]))
static char fp_enrolled[200];
static int fp_next;

static const char *const finger_labels[] = {
    N_("right index finger"), N_("left index finger"), N_("right thumb"), N_("left thumb"),
    N_("right middle finger"), N_("left middle finger"), N_("right ring finger"), N_("left ring finger"),
    N_("right little finger"), N_("left little finger"),
};

static const char *user_name(void)
{
    struct passwd *pw = getpwuid(1000);
    return pw ? pw->pw_name : NULL;
}

static void load_fingers(void)
{
    const char *user = user_name();
    char buf[2048];
    if (!module_id_installed("fprintd") || !user) {
        base_copy_z(fp_enrolled, sizeof fp_enrolled, user ? "-" : _("no user (uid 1000)"));
        return;
    }
    char *const argv[] = { "/usr/bin/fprintd-list", (char *)user, NULL };
    command_output(argv, buf, sizeof buf);
    if (strstr(buf, "found 0 devices") || strstr(buf, "No devices")) {
        base_copy_z(fp_enrolled, sizeof fp_enrolled, _("no fingerprint reader found"));
        return;
    }
    size_t n = 0;
    fp_enrolled[0] = '\0';
    for (char *s = strstr(buf, " - #"); s && n < sizeof fp_enrolled; s = strstr(s + 1, " - #")) {
        char *name = strstr(s, ": ");
        if (!name) break;
        name += 2;
        n += (size_t)snprintf(fp_enrolled + n, sizeof fp_enrolled - n, "%s%.*s", n ? ", " : "",
                              (int)strcspn(name, "\n"), name);
    }
    for (char *c = fp_enrolled; *c; c++) if (*c == '-') *c = ' ';
    if (!fp_enrolled[0]) base_copy_z(fp_enrolled, sizeof fp_enrolled, _("none yet"));
}

static int security_job;
static const char *security_done;

static int security_submit(const char *policy, const char *value, const char *queued, const char *done)
{
    const char *set[] = { "set", policy, value, NULL };
    const char *remove[] = { "remove-duress", NULL };
    if (job_waiting(&security_job)) return 0;
    if (submit_job("security-policy", policy ? set : remove, &security_job, _("Not changed: %s"), NULL) < 0) return 0;
    security_done = done;
    set_notice(queued ? queued : _("Security change queued; it shows here once applied."));
    return 1;
}

static inline void security_check(void) { poll_settings_jobs(&security_job); }

static void security_done_cb(const struct jobs_row *r, const char *log, int st)
{
    reload_rc_policy(RC_SECURITY); load_tpm_status(); load_duress_status();
    (void)log;
    if (st > 0) set_notice(security_done ? security_done : _("Security settings applied."));
    else noticef(_("Security settings not applied: %s"), r->last[0] ? r->last : _("the job failed"));
    security_done = NULL;
}

#define HOWDY "/usr/bin/howdy"
#define IR_EMITTER "/usr/bin/linux-enable-ir-emitter"
/* howdy's dlib: the AUR's python-dlib, its CPU build (python-dlib) or its
 * CUDA build (python-dlib-cuda, which provides python-dlib), each the AUR's
 * recipe with LOCachy's sed script leaving the other out (aur-patches/).
 * CUDA needs an NVIDIA GPU with NVIDIA's driver loaded (nouveau has no CUDA).
 * rc.conf's face_dlib: "cpu" or "cuda"; unset, CUDA wherever the driver is
 * loaded, as dlib's own build uses CUDA wherever it finds it. */
#ifndef NVIDIA_DRIVER
#define NVIDIA_DRIVER "/proc/driver/nvidia/version"
#endif
static int face_cuda(void)
{
    return (access(NVIDIA_DRIVER, R_OK) == 0) && strcmp(face_dlib, "cpu") != 0;
}

static const char *dlib_package(int cuda)
{
    return cuda ? "python-dlib-cuda" : "python-dlib";
}

/* The dlib installed: 2 the CUDA build, 1 the CPU one, 0 none. */
static int dlib_installed(void)
{
    return pkg_installed(dlib_package(1)) ? 2 : pkg_installed(dlib_package(0)) ? 1 : 0;
}

#define HOWDY_CONF "/etc/howdy/config.ini"
#define FACE_CAMERA_TOOL "/usr/local/bin/locachy-face-camera"
static char face_camera[160], face_choice[160];
static int face_choice_loaded;
struct face_cam {
    char path[64], name[96];
    char stable[160]; /* its /dev/v4l link (the tool's stable_path), else path */
    int ir;
};
static struct face_cam face_cams[16]; /* capture cameras cached by load_face_camera / next_face_camera */
static int nface_cams;

/* Capability enumeration only: painting settings never starts streaming.
 * Lines "NODE<TAB>CANDIDATE<TAB>NAME<TAB>STABLE"; a tool from before
 * STABLE gives three fields, and then the node stands for itself. */
static int face_cameras(struct face_cam *out, int max)
{
    char buf[8192], *save;
    char *const argv[] = { FACE_CAMERA_TOOL, "list", NULL };
    command_output(argv, buf, sizeof buf);
    int n = 0;
    for (char *line = strtok_r(buf, "\n", &save); line && n < max; line = strtok_r(NULL, "\n", &save)) {
        char *candidate = strchr(line, '\t');
        if (!candidate) continue;
        *candidate++ = '\0';
        char *name = strchr(candidate, '\t');
        if (!name) continue;
        *name++ = '\0';
        char *stable = strchr(name, '\t');
        if (stable) *stable++ = '\0';
        if (strncmp(line, "/dev/video", 10) || !line[10] ||
            strspn(line + 10, "0123456789") != strlen(line + 10) || strlen(line) >= sizeof out[n].path) continue;
        if (!stable || strncmp(stable, "/dev/v4l/", 9) != 0 || strlen(stable) >= sizeof out[n].stable)
            stable = line;
        snprintf(out[n].path, sizeof out[n].path, "%s", line);
        snprintf(out[n].name, sizeof out[n].name, "%.95s", name);
        snprintf(out[n].stable, sizeof out[n].stable, "%s", stable);
        out[n++].ir = strcmp(candidate, "1") == 0;
    }
    return n;
}

static int camera(char *out, size_t size)
{
    struct face_cam cam;
    if (!face_cameras(&cam, 1)) return 0;
    snprintf(out, size, "%.*s", (int)(size ? size - 1 : 0), cam.path);
    return 1;
}

static int face_camera_index(const struct face_cam *cams, int ncams);

static void load_face_camera(void)
{
    char line[256];
    face_camera[0] = '\0';
    FILE *f = fopen(HOWDY_CONF, "r");
    while (f && fgets(line, sizeof line, f)) {
        char *s = line + strspn(line, " \t");
        if (strncmp(s, "device_path", 11) == 0 && (s = strchr(s, '=')) != NULL) {
            s += 1 + strspn(s + 1, " \t");
            snprintf(face_camera, sizeof face_camera, "%.*s", (int)strcspn(s, " \t\r\n"), s);
        }
    }
    if (f) fclose(f);
    /* Probe capture cameras here, never on every redraw. */
    nface_cams = face_cameras(face_cams, 16);
    if (!face_choice_loaded) {
        base_copy_z(face_choice, sizeof face_choice, face_camera);
        if (face_camera_index(face_cams, nface_cams) < 0) face_choice[0] = '\0';
        face_choice_loaded = 1;
    }
}

/* Match a configured path or a stable device link to a capture node. */
static int face_camera_index(const struct face_cam *cams, int ncams)
{
    char real[PATH_MAX];
    const char *at = face_choice[0] && realpath(face_choice, real) ? real : face_choice;
    for (int i = 0; i < ncams; i++)
        if (!strcmp(cams[i].path, at)) return i;
    return -1;
}

/* Selection is a preview; Enter tests it before howdy saves the choice. It
 * is held by the camera's stable path, so that a camera renumbered before
 * Enter is still the one tested and saved. */
static int next_face_camera(int dir)
{
    nface_cams = face_cameras(face_cams, 16);
    if (nface_cams == 0) return -1;
    int to = (face_camera_index(face_cams, nface_cams) + 1 + dir + nface_cams + 1) % (nface_cams + 1);
    base_copy_z(face_choice, sizeof face_choice, to ? face_cams[to - 1].stable : "");
    return 0;
}

static char face_models[160]; /* howdy -U USER list: how many, or why none */

static void load_face_models(void)
{
    const char *user = user_name();
    char buf[4096];
    if (!module_complete(module_find("howdy")) || !user) {
        snprintf(face_models, sizeof face_models, "-");
        return;
    }
    char *const argv[] = { HOWDY, "-U", (char *)user, "list", NULL };
    command_output(argv, buf, sizeof buf);
    /* A table: a header, then a line for each model ("ID  Date  Label"). */
    int models = 0;
    for (char *line = strtok(buf, "\n"); line; line = strtok(NULL, "\n")) {
        line += strspn(line, " \t");
        models += isdigit((unsigned char)line[0]) != 0;
    }
    if (models) snprintf(face_models, sizeof face_models, P_("%d recorded", "%d recorded", models), models);
    else base_copy_z(face_models, sizeof face_models, _("none yet"));
}

static void load_faces(void)
{
    load_face_models();
    if (module_complete(module_find("howdy")) && user_name()) load_face_camera();
}

static int exec_term_window(void *arg);
struct captured_modal;
static int settings_child_run(const struct base_child_spec *, struct captured_modal *);

/* argv in term, on the screen in settings' place (or a Wayland window when
 * running under LOCACHY_BACKEND=wayland) until it ends: its status. */
static int in_term(char *const argv[])
{
    if (tty_backend_active && tty_backend_active() && tty_backend_run) return tty_backend_run(argv);
    char *call[12] = { TERM_BIN };
    for (int n = 1; n < 11 && argv[n - 1]; n++) call[n] = argv[n - 1];
    const char *backend = getenv("LOCACHY_BACKEND");
    if (!backend || strcmp(backend, "wayland")) return base_call(call);
    return settings_child_run(&(const struct base_child_spec){ .entry = exec_term_window,
        .entry_arg = call, .flags = BASE_CHILD_SESSION, .grace_ms = 2000 }, NULL);
}

/* Run argv directly for programs with their own UI, or pause after a script.
 * Script arguments occupy $1 onward; footer data never becomes shell code. */
static int run_in_term_tool(char *const argv[], const char *script, const char *words, const char *back, const char *status_fmt)
{
    if (!script) return in_term(argv);
    char line[2048];
    const char *pause = !argv && !words && !back && !status_fmt
        ? "printf '\\nEnter: back to settings. '"
        : "shift \"$(($# - 3))\"; printf '\\n'; [ -z \"$1\" ] || printf '%s\\n' \"$1\"; "
          "[ -z \"$2\" ] || printf \"$2\" \"$s\"; printf '%s' \"$3\"";
    int n = snprintf(line, sizeof line, "%s; s=$?; %s; read -r _; exit $s", script, pause);
    if (n < 0 || (size_t)n >= sizeof line) { errno = E2BIG; return -1; }
    char *cmd[11] = { "/bin/sh", "-c", line };
    if (!argv && !words && !back && !status_fmt) return in_term(cmd);
    cmd[3] = "sh";
    n = 4;
    for (int i = 0; argv && argv[i]; i++) {
        if (n >= 7) { errno = E2BIG; return -1; }
        cmd[n++] = argv[i];
    }
    cmd[n++] = (char *)(words ? words : "");
    cmd[n++] = (char *)(status_fmt ? status_fmt : "");
    cmd[n] = (char *)(back ? back : "Enter: back to settings. ");
    return in_term(cmd);
}

struct term_tool {
    char *const *argv;
    const char *script, *words, *check, *name, *ok, *fail;
    const char *(*blocked)(void);
    void (*refresh)(void);
    int *dirty;
};

static void run_term_spec(const struct term_tool *t)
{
    const char *blocked = t->blocked ? t->blocked() : NULL;
    if (blocked) set_notice(blocked);
    else if (t->check && access(t->check, X_OK) != 0) noticef(_("%s is not installed."), t->name);
    else {
        int st = run_in_term_tool(t->argv, t->script, t->words, NULL, NULL);
        if (t->refresh) t->refresh();
        const char *msg = st == 0 ? t->ok : t->fail;
        if (msg) set_notice(_(msg));
    }
    if (t->dirty) *t->dirty = 1;
}

static void test_face_camera(void)
{
    const char *user = user_name();
    if (!module_complete(module_find("howdy")) || !user || access(FACE_CAMERA_TOOL, X_OK) != 0) {
        set_notice(_("Face camera tools are not installed."));
        return;
    }
    char *const auto_cam[] = { FACE_CAMERA_TOOL, "auto", "--user", (char *)user, "--apply", "--interactive", NULL };
    char *const test_cam[] = { FACE_CAMERA_TOOL, "test", face_choice, "--user", (char *)user, "--apply", "--interactive", NULL };
    int status = in_term(face_choice[0] ? test_cam : auto_cam);
    face_choice_loaded = 0;
    load_face_camera();
    set_notice(status == 0 ? _("Camera tested and saved through howdy.") :
        _("Camera test or save failed; check the reported result."));
}

/* The manifest is the headers switch; installed state may lag a failed job. */
static void load_kernel_state(void)
{
    char header[80], line[512];
    snprintf(header, sizeof header, "%s-headers", boot_kernel);
    kernel_headers_declared = kernel_headers_installed = 0;
    FILE *f = fopen(KERNEL_MANIFEST, "r");
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "#\r\n")] = '\0';
        char *save;
        for (char *s = strtok_r(line, " \t\v\f", &save); s; s = strtok_r(NULL, " \t\v\f", &save))
            if (!strcmp(s, header)) kernel_headers_declared = 1;
    }
    if (f) fclose(f);
    kernel_headers_installed = pkg_installed(header);
}

static void load_kernel_choices(void)
{
    char buf[8192], *save;
    char *const argv[] = { "/usr/local/bin/locachy-pkg", "kernel", "list", NULL };
    command_output(argv, buf, sizeof buf);
    nkernel_choices = 1; kernel_choice = 0;
    base_copy_z(kernel_choices[0], sizeof kernel_choices[0], boot_kernel);
    for (char *s = strtok_r(buf, "\n", &save); s && nkernel_choices < 64; s = strtok_r(NULL, "\n", &save))
        if (strlen(s) < sizeof kernel_choices[0] && !strncmp(s, "linux", 5) &&
            strspn(s, "abcdefghijklmnopqrstuvwxyz0123456789+._-") == strlen(s) && strcmp(s, boot_kernel))
            base_copy_z(kernel_choices[nkernel_choices++], sizeof kernel_choices[0], s);
}

static const char *pkg_title(void)
{
    if (!strcmp(pkg_action, "kernel")) return _("Kernel packages");
    const struct module *m = pkg_module[0] ? module_find(pkg_module) : NULL;
    return m ? module_label(m) : pkg_name;
}

/* locachy-pkg ACTION PACKAGE... as a system job (locachy-jobs, tools/JOBS.md:
 * queued with the others; it goes on when settings closes, and home lists
 * it). ACTION "swap", package "OLD NEW": remove OLD, then install NEW (one
 * package in place of another it conflicts with); "kernel", package "select
 * KERNEL" or "headers on|off". */
static void start_pkg_job(const char *action, const char *package)
{
    static const struct base_label kinds[] = {
        { "install", "pkg-install" }, { "remove", "pkg-remove" }, { "swap", "pkg-swap" }, { "sync", "pkg-sync" },
    };
    char list[sizeof pkg_name], why[256] = "", *args[65];
    const char *kind = NULL;
    int n = 0, id = 0, position = 0;
    base_copy_z(list, sizeof list, package);
    char *w = strtok(list, " ");
    for (; w && n < 64; w = strtok(NULL, " ")) args[n++] = w;
    if (w) base_copy_z(why, sizeof why, "more than 64 packages");
    else {
        args[n] = NULL;
        kind = base_label_lookup(kinds, sizeof kinds / sizeof *kinds, action, NULL);
        if (!strcmp(action, "kernel") && n == 2) {
            kind = !strcmp(args[0], "select") ? "kernel-select" : !strcmp(args[0], "headers") ? "kernel-headers" : NULL;
            args[0] = args[1]; args[1] = NULL;
        } else if (!strcmp(action, "rebuild")) kind = "locachy-rebuild";
    }
    pkg_job = kind && jobs_submit(kind, (const char *const *)args, &id, &position, why, sizeof why) == 0 ? id : 0;
    if (!pkg_job) say("settings: locachy-pkg %s %s: %s", action, package, why[0] ? why : "not a job");
    base_copy_z(pkg_action, sizeof pkg_action, action);
    base_copy_z(pkg_name, sizeof pkg_name, package);
    pkg_module[0] = '\0';
}

enum component_policy { COMPONENT_PACKAGE, COMPONENT_SERVICE, COMPONENT_TAILSCALE,
                        COMPONENT_CLASH, COMPONENT_TOR, COMPONENT_BIOMETRIC, COMPONENT_FACE };

/* Modules with rows of their own do not also appear in the generic list.
 * Installing or removing them never writes their separate enable key. */
static const struct module_row {
    const char *id, *on;
    enum component_policy policy;
    int *enabled;
    const char *not_installed, *on_msg, *off_msg, *security;
    const char *install_label;
} module_rows[] = {
    { "tailscale", "service_tailscale", COMPONENT_TAILSCALE, &tailscale_enabled,
      N_("Tailscale is not installed: the line above installs it."), N_("Tailscale on."), N_("Tailscale off."),
      .install_label = N_("Tailscale installed") },
    { "clash", "service_clash", COMPONENT_CLASH, &clash_on, N_("Clash is not installed: the line above installs it."),
      .install_label = N_("Clash (mihomo) installed") },
    { "tor", "service_tor", COMPONENT_TOR, &tor_on, N_("Tor is not installed: the line above installs it."),
      .install_label = N_("Tor installed (tor, lyrebird)") },
    { "bluetooth", "service_bluetooth", COMPONENT_SERVICE, &bluetooth_on,
      N_("Bluetooth tools are not installed: the line above installs them."), N_("Bluetooth service on."), N_("Bluetooth service off."),
      .install_label = N_("Bluetooth tools installed") },
    { "fprintd", "unlock_fingerprint", COMPONENT_BIOMETRIC, &fingerprint_on,
      N_("fprintd is not installed: the line above installs it."), N_("The lock screen and sudo take a fingerprint as well as the password."),
      N_("Only the password unlocks, and sudo asks only for it."), "fingerprint", N_("Fingerprint reader (fprintd)") },
    { "howdy", "unlock_face", COMPONENT_FACE, &face_on,
      N_("howdy is not installed: the Face recognition line installs it."), N_("The lock screen and sudo take your face as well as the password."),
      N_("Your face no longer unlocks."), "face", N_("Face recognition (howdy)") },
    { "rclone", "service_rclone", COMPONENT_SERVICE, &rclone_on,
      N_("rclone is not installed: the line above installs it."), N_("Cloud drives are being mounted under ~/Drives/<remote>; their state is shown below."),
      N_("Cloud drives stop; files with uploads pending keep their drive until they are done."), .install_label = N_("Cloud drives installed (rclone)") },
    { "ime", NULL, COMPONENT_PACKAGE, .install_label = N_("Input method (Rime, English)") },
    { "ime-zh", NULL, COMPONENT_PACKAGE, .install_label = N_("Chinese Pinyin (rime-frost)") },
    { "winmaint", NULL, COMPONENT_PACKAGE, .install_label = N_("Maintenance Windows packages") },
};

static const struct module_row *module_row_id(const char *id)
{
    for (size_t i = 0; id && i < sizeof module_rows / sizeof *module_rows; i++)
        if (!strcmp(module_rows[i].id, id)) return &module_rows[i];
    return NULL;
}

static const struct module_row *module_row_of(const struct module *m) { return m ? module_row_id(m->id) : NULL; }

/* The generic list (Software: optional components): every other module, in
 * modules.json's order; a row saying why when there are none. */
static int opt_rows[MAX_MODULES], nopt_rows = -1;

static int opt_count(void)
{
    if (nopt_rows < 0) {
        if (nmodule_tab < 0) load_modules();
        nopt_rows = 0;
        for (int i = 0; i < nmodule_tab; i++)
            if (!module_row_of(&module_tab[i])) opt_rows[nopt_rows++] = i;
    }
    return nopt_rows ? nopt_rows : 1;
}

static struct module *opt_module(int i) { return i >= 0 && i < opt_count() && i < nopt_rows ? &module_tab[opt_rows[i]] : NULL; }

/* Installed as its row shows it: nothing of it left to install, and its
 * rc.conf lines there (but its row's switch). FFmpeg there for something else
 * is not the extended display turned on (home lists rc.conf's programs);
 * Enter then turns it on instead of removing FFmpeg. */
static int module_installed(const struct module *m)
{
    const struct module_row *row = module_row_of(m);
    if (!module_complete(m)) return 0;
    for (int k = 0; k < m->nrc; k++)
        if ((!row || !row->on || strcmp(m->rc_keys[k], row->on) != 0) && !rc_has(m->rc_keys[k])) return 0;
    return 1;
}

/* Install or remove module m (and what it requires / what requires it): their
 * rc.conf lines (but the rows' switches) in one transaction, process 1 told,
 * then the package job. m's package alt_from, if any, is alt_to when
 * installing (another build of it), and both go when removing. */
static int module_job_alt(const struct module *m, int install, const char *alt_from, const char *alt_to)
{
    char packages[sizeof pkg_name] = "";
    struct conf_change changes[MODULE_RC_MAX * (MODULE_REQ_MAX + 1)];
    size_t n = 0, len = 0;
    for (int i = 0; i < nmodule_tab; i++) {
        const struct module *o = &module_tab[i];
        int take = o == m || (install ? module_requires(m, o->id) && !module_complete(o)
                                      : module_requires(o, m->id) && module_present(o));
        if (!take) continue;
        const struct module_row *row = module_row_of(o);
        for (int k = 0; k < o->npackages; k++) {
            int alt = o == m && alt_from && strcmp(o->packages[k], alt_from) == 0 && strcmp(alt_from, alt_to) != 0;
            int w = snprintf(packages + len, sizeof packages - len, "%s%s%s%s", len ? " " : "",
                             alt && install ? alt_to : o->packages[k], alt && !install ? " " : "",
                             alt && !install ? alt_to : "");
            if (w < 0 || (size_t)w >= sizeof packages - len) {
                noticef(_("%s: too many packages for one job."), module_label(m));
                return -1;
            }
            len += (size_t)w;
        }
        for (int k = 0; k < o->nrc && n < sizeof changes / sizeof changes[0]; k++) {
            if (row && row->on && strcmp(o->rc_keys[k], row->on) == 0) continue;
            changes[n++] = (struct conf_change){ o->rc_keys[k], install ? o->rc_vals[k] : NULL };
        }
    }
    if (n && rc_update(changes, n) < 0) { noticef(_("Cannot write %s: %s."), RC_CONF, strerror(errno)); return -1; }
    if (n) kill(1, SIGHUP);
    start_pkg_job(install ? "install" : "remove", packages);
    base_copy_z(pkg_module, sizeof pkg_module, m->id);
    if (!pkg_job) { noticef(_("%s: the package job could not be queued."), module_label(m)); return -1; }
    noticef(install ? _("%s: installing %s.") : _("%s: removing %s."), module_label(m), packages);
    return 0;
}

static int module_job(const struct module *m, int install) { return module_job_alt(m, install, NULL, NULL); }

/* A package job found running (adopt_jobs): the module most of its packages
 * are of; of two, the one requiring the other (Chinese Pinyin over the CJK
 * fonts it brings). */
static void pkg_module_guess(void)
{
    int best = -1, best_n = 0;
    pkg_module[0] = '\0';
    if (nmodule_tab < 0) load_modules();
    for (int i = 0; i < nmodule_tab; i++) {
        const struct module *m = &module_tab[i];
        int n = 0;
        for (int k = 0; k < m->npackages; k++) {
            size_t len = strlen(m->packages[k]);
            for (const char *p = pkg_name; (p = strstr(p, m->packages[k])) != NULL; p += len)
                if ((p == pkg_name || p[-1] == ' ') && (p[len] == ' ' || !p[len])) { n++; break; }
        }
        if (n > best_n || (n && n == best_n && module_requires(m, module_tab[best].id))) { best = i; best_n = n; }
    }
    if (best >= 0) base_copy_z(pkg_module, sizeof pkg_module, module_tab[best].id);
}


/* What job id does now: the last line of its output, or where it waits in
 * the queue. Throttled to 0.5 s in the UI loop so redraws do not hammer IPC. */
static void job_progress(int id, char *out, size_t size)
{
    struct jobs_row r;
    char why[160];
    double now = in_ui_loop ? base_monotonic() : 0.0;
    if (in_ui_loop && id > 0 && id == job_progress_id && now - job_progress_at < 0.5) { base_copy_z(out, size, job_progress_buf); return; }
    job_progress_id = id; job_progress_at = now; job_progress_buf[0] = '\0';
    if (id > 0 && jobs_status(id, &r, why, sizeof why) >= 0) {
        if (!strcmp(r.state, "queued")) snprintf(job_progress_buf, sizeof job_progress_buf, _("queued (%d before it)"), r.position);
        else snprintf(job_progress_buf, sizeof job_progress_buf, "%.100s", r.last);
    }
    base_copy_z(out, size, job_progress_buf);
}

static int repos_job;
static const char *pkg_title(void);
static void load_repos(void);

/* Job progress / completion helpers */
static int pkg_busy_notice(void)
{
    if (!pkg_job && !repos_job) return 0;
    if (repos_job) set_notice(_("Wait: the repositories' job is still running."));
    else if (pkg_name[0] && (!strcmp(pkg_action, "install") || !strcmp(pkg_action, "swap") || !strcmp(pkg_action, "remove")))
        noticef(!strcmp(pkg_action, "install") ? _("Wait: %s is still being installed.") :
                !strcmp(pkg_action, "swap") ? _("Wait: %s is still being switched.") :
                _("Wait: %s is still being removed."), pkg_title());
    else set_notice(_("Wait: a package job is still running."));
    return 1;
}

/* Has the package job ended? Then say how. */
static inline void pkg_check(void) { poll_settings_jobs(&pkg_job); }

static void pkg_done(const struct jobs_row *r, const char *log, int st)
{
    (void)st;
    int ok = strcmp(r->state, "done") == 0;
    pkg_db_forget();
    module_font_present = -1;
    opt_cache_dirty = static_text_dirty = 1;
    if (!strcmp(pkg_module, "ime") || !strcmp(pkg_module, "ime-zh")) base_signal_programs("locachy-bar", SIGHUP);
    if (!strcmp(pkg_action, "rebuild")) {
        if (ok) set_notice(_("LOCachy rebuilt with the selected CPU optimization."));
        else noticef(_("LOCachy rebuild did not finish; see %s."), log);
        return;
    }
    if (!strcmp(pkg_action, "kernel")) {
        base_copy_z(boot_kernel, sizeof boot_kernel, "linux-cachyos-bore");
        rc_read(on_rc, NULL);
        load_kernel_state();
        load_kernel_choices();
        if (ok) set_notice(_("Kernel package choice applied."));
        else noticef(_("Kernel package choice did not finish; see %s."), log);
        return;
    }
    if (!strcmp(pkg_action, "apply") || !strcmp(pkg_action, "plan") || !strcmp(pkg_action, "sync")) {
        rc_read(on_rc, NULL);
        load_repos(); load_kernel_state(); load_kernel_choices();
        load_fingers(); load_faces(); load_tpm_status(); load_duress_status();
        if (strcmp(pkg_action, "plan") != 0)
            noticef(ok ? _("Package update finished.") : _("Package update did not finish; see %s."), log);
        return;
    }
    if (!strcmp(pkg_module, "fprintd")) load_fingers();
    else if (!strcmp(pkg_module, "howdy")) load_faces();
    if (ok && !strcmp(pkg_action, "swap"))
        set_notice(dlib_installed() == 2 ? _("Faces are computed on the NVIDIA GPU now.") : _("Faces are computed on the CPU now."));
    else if (ok)
        noticef(!strcmp(pkg_action, "install") ? _("%s installed; switch it on below.") : _("%s removed."), pkg_title());
    else
        noticef(!strcmp(pkg_action, "install") ? _("Could not install %s; see %s.") :
                !strcmp(pkg_action, "swap") ? _("Could not switch %s; see %s.") : _("Could not remove %s; see %s."),
                pkg_title(), log);
}

#define LOCACHY_REPOS "/usr/local/bin/locachy-repos"
static const char *const repo_sections[] = { "core", "extra", "multilib" };
static const char *const repo_labels[] = {
    N_("Core repositories"), N_("Extra repositories"), N_("Multilib (32-bit) repositories"),
};
#define NREPO_SECTIONS ((int)(sizeof repo_sections / sizeof repo_sections[0]))
static int repo_on[NREPO_SECTIONS];
static char repo_ranked[64], repo_next[40], repo_keyring[64], repos_what[24];

static void load_repos(void)
{
    char out[1024], *cur = out, *f[3];
    char *const cmd[] = { LOCACHY_REPOS, "status", NULL };
    command_output(cmd, out, sizeof out);
    repo_ranked[0] = repo_next[0] = repo_keyring[0] = '\0';
    for (int n; (n = base_tsv_next(&cur, f, 3)) >= 2;) {
        if (strcmp(f[0], "next") == 0) base_copy_z(repo_next, sizeof repo_next, f[1]);
        else if (strcmp(f[0], "keyring") == 0) base_copy_z(repo_keyring, sizeof repo_keyring, f[1]);
        for (int i = 0; i < NREPO_SECTIONS; i++)
            if (strcmp(f[0], repo_sections[i]) == 0) repo_on[i] = strcmp(f[1], "on") == 0;
        if (strcmp(f[0], "ranked") == 0 && f[1][0])
            snprintf(repo_ranked, sizeof repo_ranked, n > 2 && f[2][0] ? "%s, %s" : "%s", f[1], n > 2 ? f[2] : "");
    }
}

static void start_repos_job(const char *what)
{
    const char *const set[] = { what, NULL };
    int rank = !strcmp(what, "rank"), keyring = !strcmp(what, "keyring");
    const char *kind = rank ? "repos-rank" : keyring ? "repos-keyring" : "repos-set";
    if (submit_job(kind, rank || keyring ? NULL : set, &repos_job, _("Cannot run locachy-repos: %s"), NULL) < 0)
        repos_job = 0;
    base_copy_z(repos_what, sizeof repos_what, what);
}

static int closing;

static int close_read(int key)
{
    if (key_action(key, keys_modifiers()) != ACT_QUIT) return 0;
    closing = 1;
    return 1;
}

static int close_due(void) { return closing; }

#ifndef SETTINGS_COMMAND_OUTPUT
#define SETTINGS_COMMAND_OUTPUT
static void command_output(char *const argv[], char *buf, size_t size)
{
    (void)base_run_capture(argv, buf, size, NULL, 0, 1500);
}
#endif

#if (!defined(SETTINGS_RUN_COMMAND_STATUS) && !defined(SETTINGS_RUNNER_REPLACED)) || \
    !defined(SETTINGS_SSH_ADMIN) || !defined(SETTINGS_COMPUTE_RUN)
static int settings_capture(char *const argv[], const char *input, char *out, size_t size,
                            char *err, size_t err_size, int timeout, int trim)
{
    int status = base_run_io(argv, input, input ? strlen(input) : 0, out, size, err, err_size, timeout, 0);
    char *const text[] = { out, err };
    const size_t caps[] = { size, err_size };
    for (size_t i = 0; trim && i < 2; i++) if (text[i] && caps[i]) {
        size_t n = strlen(text[i]);
        while (n && (text[i][n - 1] == '\n' || text[i][n - 1] == '\r')) text[i][--n] = '\0';
    }
    return status >= 0 && status < 128 ? status : -1;
}
#endif

#ifdef SETTINGS_RUN_COMMAND_STATUS
static int run_command_status(char *const argv[], char *out, size_t size, int timeout_ms);
#elif defined(SETTINGS_RUNNER_REPLACED)
static int run_command_status(char *const argv[], char *out, size_t size, int timeout_ms)
{
    (void)argv; (void)timeout_ms;
    if (out && size > 0) out[0] = '\0';
    return -1;
}
#else
static int run_command_status(char *const argv[], char *out, size_t size, int timeout_ms)
{
    int r = settings_capture(argv, NULL, out, size, out, size, timeout_ms, 0);
    return (r >= 0 && r < 128) ? r : -1;
}
#endif

/* Check module pkg-job / installed / enabled gates common to tailscale, clash, tor status rows.
 * Returns a status string when short-circuited, or NULL when caller should probe live state. */
static const char *net_svc_gate(const char *mod, int installed, int enabled,
                                const char *off_text, char *line, size_t size)
{
    if ((pkg_job && !strcmp(pkg_module, mod))) {
        char progress[112];
        job_progress(pkg_job, progress, sizeof progress);
        snprintf(line, size, strcmp(pkg_action, "install") == 0 ? _("installing: %s") : _("removing: %s"),
                 progress[0] ? progress : "...");
        return line;
    }
    if (!installed) return _("not installed");
    if (!enabled) return off_text;
    return NULL;
}

/* The Tailscale account row: refreshed every 2 s at most (using uptime()). */
static const char *tailscale_status(void)
{
    static char line[160];
    const char *early = net_svc_gate("tailscale", module_id_installed("tailscale"), tailscale_enabled, _("off"),
                                     line, sizeof line);
    if (early) return early;
    if (uptime() - ts_status_at < 2.0) return line;
    ts_status_at = uptime();
    static char *const argv[] = { "/usr/bin/tailscale", "status", "--json", "--peers=false", NULL };
    char buf[16384], state[32] = "", ip[64] = "";
    command_output(argv, buf, sizeof buf);
    struct json_object *root = jobj_parse_object(buf);
    js_string(root, "BackendState", state, sizeof state);
    struct json_object *ips = jobj_arr(jobj_obj(root, "Self"), "TailscaleIPs");
    struct json_object *first = ips && json_object_array_length(ips) > 0 ? json_object_array_get_idx(ips, 0) : NULL;
    if (first && json_object_is_type(first, json_type_string)) base_copy_z(ip, sizeof ip, json_object_get_string(first));
    if (root) json_object_put(root);
    if (!strcmp(state, "Running")) snprintf(line, sizeof line, _("connected, %s"), ip[0] ? ip : _("no address yet"));
    else base_copy_z(line, sizeof line,
                     !strcmp(state, "NeedsLogin") ? _("logged out  (Enter: log in with a QR code)") :
                     !strcmp(state, "Stopped") ? _("stopped  (Enter: connect)") :
                     state[0] ? state : _("starting (tailscaled is not answering yet)"));
    return line;
}

/* The subscription's host, not its token. */
static void clash_host(char *out, size_t size)
{
    char url[1024];
    base_read_line(CLASH_STATE "/subscription", url, sizeof url);
    char *s = strstr(url, "://");
    s = s ? s + 3 : url;
    snprintf(out, size, "%.*s", (int)strcspn(s, "/?#"), s);
}

/* The Clash status row: what mihomo's controller says (its unix socket),
 * refreshed every 2 s at most (using uptime()). */
static const char *clash_status(void)
{
    static char line[200];
    char host[128], version[64] = "", secret[64], buf[512];
    const char *early = net_svc_gate("clash", module_id_installed("clash"), clash_on,
                                     _("off: the network goes direct"), line, sizeof line);
    if (early) return early;
    if (in_ui_loop) snprintf(host, sizeof host, "%s", clash_host_text);
    else clash_host(host, sizeof host);
    if (!host[0]) {
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        return _("waiting for the subscription (Enter on the line above)");
    }
    if (uptime() - cl_status_at < 2.0) return line;
    cl_status_at = uptime();
    static char *const argv[] = { "/usr/bin/curl", "--silent", "--max-time", "1", "--unix-socket",
                                  CLASH_STATE "/controller.sock", "http://localhost/version", NULL };
    command_output(argv, buf, sizeof buf);
    struct json_object *root = jobj_parse_object(buf);
    js_string(root, "version", version, sizeof version);
    if (root) json_object_put(root);
    base_read_line(CLASH_STATE "/secret", secret, sizeof secret);
    if (version[0]) snprintf(line, sizeof line, _("running %s; panel http://127.0.0.1:9090/ui (Edge), secret %s"), version, secret);
    else snprintf(line, sizeof line, _("starting (or refused: %s/test.log)"), CLASH_STATE);
    return line;
}

static int prompt(const char *label, char *text, size_t size);

/* Read a draft without changing the persisted value on cancellation or error. */
static int prompt_validated(const char *label, char *text, size_t size, int allow_empty,
                            const char *previous, const char *unchanged,
                            int (*valid)(const char *), const char *invalid)
{
    if (!prompt(label, text, size) || (!allow_empty && !text[0]) || (previous && !strcmp(previous, text))) {
        if (unchanged) set_notice(unchanged);
        return 0;
    }
    if (valid && !valid(text)) { if (invalid) noticef(invalid, text); return 0; }
    return 1;
}

/* The subscription's URL, typed: into CLASH_STATE, which containers do not
 * see; clash-client starts again with it. Nothing typed: as it was. */
static void clash_subscription(void)
{
    char text[1024] = "", path[128];
    if (!prompt_validated(_("Subscription URL (from the provider): "), text, sizeof text, 0, NULL,
                          _("Subscription unchanged."), NULL, NULL)) return;
    if (strncmp(text, "https://", 8) && strncmp(text, "http://", 7)) { set_notice(_("A subscription is an http(s) address.")); return; }
    mkdir(CLASH_STATE, 0700);
    snprintf(path, sizeof path, "%s/subscription", CLASH_STATE);
    size_t len = strlen(text);
    text[len++] = '\n'; /* prompt leaves room for it: a line of its file */
    if (conf_write_atomic(path, text, len, 0600) < 0) {
        noticef(_("Cannot write %s: %s."), path, strerror(errno));
        return;
    }
    clash_host(clash_host_text, sizeof clash_host_text);
    cl_status_at = -100.0;
    clash_line[0] = '\0';
    set_notice(_("Subscription saved: Clash takes it within seconds."));
}

#define MAX_BRIDGES 32
static int tor_nbridges;
static char tor_transports[32];

static int tor_bridge_line(const char *in, char *out, size_t size)
{
    char words[16][256];
    int n = 0;
    const char *s = in;
    while (*s && n < 16) {
        s += strspn(s, " \t\r\n");
        size_t len = strcspn(s, " \t\r\n");
        if (len == 0) break;
        if (len >= sizeof words[0]) return 0;
        memcpy(words[n], s, len);
        words[n++][len] = '\0';
        s += len;
    }
    int w = n > 0 && strcasecmp(words[0], "bridge") == 0;
    if (*s || n - w < 2 || (strcmp(words[w], "obfs4") != 0 && strcmp(words[w], "webtunnel") != 0)) return 0;
    const char *addr = words[w + 1], *colon = strrchr(addr, ':');
    if (!colon || !colon[1] || strspn(colon + 1, "0123456789") != strlen(colon + 1) || strlen(colon + 1) > 5) return 0;
    size_t host = (size_t)(colon - addr);
    if (addr[0] == '[') {
        if (host < 3 || addr[host - 1] != ']' || strspn(addr + 1, "0123456789abcdefABCDEF:.") != host - 2) return 0;
    } else {
        unsigned a, b, c, d;
        char end;
        if (sscanf(addr, "%3u.%3u.%3u.%3u%c", &a, &b, &c, &d, &end) != 5 || end != ':' ||
            strspn(addr, "0123456789.") != host) return 0;
    }
    for (int i = w + 2; i < n; i++) {
        int fp = i == w + 2 && strlen(words[i]) == 40 && strspn(words[i], "0123456789abcdefABCDEF") == 40;
        if (!fp && (strchr(words[i], '=') == NULL || words[i][0] == '=')) return 0;
    }
    size_t len = 0;
    out[0] = '\0';
    for (int i = w; i < n && len < size; i++)
        len += (size_t)snprintf(out + len, size - len, "%s%s", i > w ? " " : "", words[i]);
    return len < size;
}

static void load_bridges(void)
{
    char line[1024], bridge[1024];
    int obfs4 = 0, webtunnel = 0;
    tor_nbridges = 0;
    FILE *f = fopen(TOR_STATE "/bridges", "re");
    while (f && fgets(line, sizeof line, f))
        if (tor_bridge_line(line, bridge, sizeof bridge)) {
            tor_nbridges++;
            obfs4 |= !strncmp(bridge, "obfs4 ", 6);
            webtunnel |= !strncmp(bridge, "webtunnel ", 10);
        }
    if (f) fclose(f);
    snprintf(tor_transports, sizeof tor_transports, "%s%s%s", obfs4 ? "obfs4" : "", obfs4 && webtunnel ? ", " : "",
             webtunnel ? "webtunnel" : "");
}

static int write_bridges(const char *lines)
{
    char path[] = TOR_STATE "/bridges";
    mkdir(TOR_STATE, 0700);
    return !lines ? (unlink(path) == 0 || errno == ENOENT ? 0 : -1) : conf_write_atomic(path, lines, strlen(lines), 0600);
}

static void tor_add_bridge(void)
{
    char text[1024] = "", bridge[1024], line[1024], kept[1024];
    static char all[MAX_BRIDGES * 1024];
    size_t len = 0;
    if (tor_nbridges >= MAX_BRIDGES) {
        /* TRANSLATORS: Delete is the Delete key; keep it. */
        noticef(P_("Already %d bridge line: Delete removes them all.", "Already %d bridge lines: Delete removes them all.", MAX_BRIDGES), MAX_BRIDGES);
        return;
    }
    if (!prompt(_("Bridge line (obfs4 or webtunnel, from bridges.torproject.org): "), text, sizeof text) || !text[0]) {
        set_notice(_("Bridges unchanged."));
        return;
    }
    if (!tor_bridge_line(text, bridge, sizeof bridge)) {
        /* TRANSLATORS: Keep obfs4|webtunnel ADDRESS:PORT [FINGERPRINT] KEY=VALUE... as written. */
        set_notice(_("Not an obfs4 or WebTunnel bridge line: obfs4|webtunnel ADDRESS:PORT [FINGERPRINT] KEY=VALUE..."));
        return;
    }
    all[0] = '\0';
    FILE *f = fopen(TOR_STATE "/bridges", "re");
    while (f && fgets(line, sizeof line, f) && len < sizeof all)
        if (tor_bridge_line(line, kept, sizeof kept)) len += (size_t)snprintf(all + len, sizeof all - len, "%s\n", kept);
    if (f) fclose(f);
    if (len < sizeof all) len += (size_t)snprintf(all + len, sizeof all - len, "%s\n", bridge);
    if (len >= sizeof all || write_bridges(all) < 0) { noticef(_("Cannot write %s/bridges."), TOR_STATE); return; }
    load_bridges();
    tr_status_at = -100.0;
    tor_line[0] = '\0';
    noticef(tor_choice() == 2 ?
        P_("Bridge added (%d now): Tor takes it within seconds.", "Bridge added (%d now): Tor takes it within seconds.", tor_nbridges) :
        P_("Bridge added (%d now).", "Bridge added (%d now).", tor_nbridges), tor_nbridges);
}

static void tor_remove_bridges(void)
{
    if (tor_choice() == 2) { set_notice(_("Tor goes out through these bridges: put it through Clash or off first.")); return; }
    /* TRANSLATORS: Delete is the Delete key; keep it. */
    if (!repeat_confirm(REP_TOR_BRIDGES, "tor-bridges", NULL, _("Delete again: remove every bridge line."))) return;
    if (write_bridges(NULL) < 0) { noticef(_("Cannot remove %s/bridges."), TOR_STATE); return; }
    load_bridges();
    tr_status_at = -100.0;
    tor_line[0] = '\0';
    set_notice(_("Bridge lines removed."));
}

#ifndef NETWORK_POLICY
#define NETWORK_POLICY "/usr/local/lib/locachy/locachy_network.py"
#endif

static void load_network_policy(void) { reload_rc_policy(RC_NETWORK); }

static int network_set(const char *tor, const char *clash, char *why, size_t size);
#ifndef SETTINGS_NETWORK_SET
static int network_set(const char *tor, const char *clash, char *why, size_t size)
{
    char *argv[8];
    int n = 0;
    argv[n++] = "/usr/bin/python3";
    argv[n++] = NETWORK_POLICY;
    argv[n++] = "set";
    if (tor) { argv[n++] = "--tor"; argv[n++] = (char *)tor; }
    if (clash) { argv[n++] = "--clash"; argv[n++] = (char *)clash; }
    argv[n] = NULL;
    why[0] = '\0';
    char out[4096];
    int rc = base_run_io(argv, NULL, 0, out, sizeof out, out, sizeof out, 0, BASE_RUN_TAIL);
    if (rc < 0) return -1;
    size_t len = strlen(out);
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r')) out[--len] = '\0';
    const char *last = strrchr(out, '\n');
    base_copy_z(why, size, last ? last + 1 : out);
    return rc < 128 ? rc : -1;
}
#endif

static int network_change(const char *tor, const char *clash)
{
    char why[200];
    int status = network_set(tor, clash, why, sizeof why);
    load_network_policy();
    if (status == 0 || status == 1) kill(1, SIGHUP);
    if (status == 0) return 0;
    if (status == 2) noticef(_("Not changed: %s"), why);
    else if (status == 127 || status < 0) noticef(_("Cannot run %s."), NETWORK_POLICY);
    else noticef(_("The network is blocked until this succeeds: %s"), why);
    return -1;
}

static const char *tor_status(void)
{
    static char line[200];
    const char *early = net_svc_gate("tor", tor_installed(), tor_on, _("off: the network goes direct"), line, sizeof line);
    if (early) return early;
    if (uptime() - tr_status_at < 2.0) return line;
    tr_status_at = uptime();
    static char *const argv[] = { TOR_SERVICE, "--status", NULL };
    command_output(argv, line, sizeof line);
    line[strcspn(line, "\n")] = '\0';
    if (!line[0]) snprintf(line, sizeof line, _("no answer from %s"), TOR_SERVICE);
    return line;
}

static void load_nets(void)
{
    static char *const list[] = { "/usr/bin/nmcli", "-t", "-f", "UUID,TYPE,NAME", "connection", "show", NULL };
    char buf[8192], ln[128];
    nnets = mac_default = 0;
    FILE *in = fopen(NM_MAC_CONF, "re");
    while (in && fgets(ln, sizeof ln, in))
        for (int m = 1; m < NMAC_MODES; m++)
            if (!strncmp(ln, "wifi.cloned-mac-address=", 24) && !strncmp(ln + 24, mac_modes[m], strlen(mac_modes[m])))
                mac_default = m;
    if (in) fclose(in);
    command_output(list, buf, sizeof buf);
    for (char *line = strtok(buf, "\n"); line != NULL && nnets < MAX_NETS; line = strtok(NULL, "\n")) {
        char *type = strchr(line, ':'), *name = type ? strchr(type + 1, ':') : NULL;
        if (!name) continue;
        *type++ = '\0'; *name++ = '\0';
        const char *property = !strcmp(type, "802-11-wireless") ? "802-11-wireless.cloned-mac-address" :
                               !strcmp(type, "802-3-ethernet") ? "802-3-ethernet.cloned-mac-address" : NULL;
        if (!property) continue;
        struct net *n = &nets[nnets++];
        base_copy_z(n->uuid, sizeof n->uuid, line);
        char *d = name;
        for (char *s = name; *s; s++) { if (*s == '\\' && s[1]) s++; *d++ = *s; }
        *d = '\0';
        base_copy_z(n->name, sizeof n->name, name);
        base_copy_z(n->property, sizeof n->property, property);
    }
    for (int i = 0; i < nnets; i++) {
        char *const get[] = { "/usr/bin/nmcli", "-g", nets[i].property, "connection", "show", nets[i].uuid, NULL };
        command_output(get, buf, sizeof buf);
        nets[i].named = buf[0] && buf[0] != '\n';
        nets[i].mac = nets[i].named ? 0 : mac_default;
        for (int m = 1; m < NMAC_MODES; m++)
            if (!strncmp(buf, mac_modes[m], strlen(mac_modes[m]))) nets[i].mac = m;
    }
}

static void tailscale_login(void)
{
    char *const argv[] = { "/usr/bin/tailscale", "up", "--qr", NULL };
    int status = in_term(argv);
    noticef(status == 0 ? _("Tailscale: logged in.") : _("Tailscale login failed (status %d)."), status);
}

struct captured_modal {
    const char *path;
    char *const *argv;
    unsigned flags;
    size_t len;
    int status, cancelled, list_keys;
    char output[8192];
    int (*update)(struct captured_modal *, int, void *);
    void *arg;
};

/* Keep Settings responsive while a terminal or a captured tool is open. */
static int settings_child_run(const struct base_child_spec *spec, struct captured_modal *m)
{
    struct base_child child;
    if (base_child_start(&child, spec) < 0) return -1;
    int result = 0, done_drawing = m && m->update(m, 0, m->arg);
    double next_draw = base_monotonic() + 0.5;
    while (!result) {
        struct pollfd fds[BASE_CHILD_POLL_MAX];
        int timeout;
        size_t nfds = base_child_pollfds(&child, fds, &timeout);
        int key = 0;
        if (done_drawing) {
            poll(fds, (nfds_t)nfds, timeout);
        } else {
            key = key_poll_many(fds, nfds, timeout);
            if (m && m->list_keys && key == K_POINTER) {
                const struct pointer_event *event = pointer_last();
                if (event && settings_back_clicked(event)) key = 27;
            }
            if (close_read(key) || (m && (m->list_keys ? key > 0 && key_list_action(key, keys_modifiers()) == ACT_CANCEL :
                                           key_action(key, keys_modifiers()) == ACT_CANCEL))) {
                if (m) m->cancelled = 1;
                base_child_terminate(&child);
            }
        }
        result = base_child_step(&child, fds, nfds);
        if (m && !done_drawing && !m->cancelled) {
            double now = base_monotonic();
            if (result || child.out_len != m->len || key > 0 || now >= next_draw) {
                m->len = child.out_len;
                done_drawing = m->update(m, result > 0, m->arg);
                next_draw = now + 0.5;
            }
        }
    }
    base_child_close(&child);
    if (m) { m->status = child.status; return result < 0 && !m->cancelled ? -1 : 0; }
    return result > 0 && WIFEXITED(child.status) ? WEXITSTATUS(child.status) : -1;
}

static int run_captured_modal(struct captured_modal *m)
{
    const struct base_child_spec spec = { .path = m->path, .argv = m->argv,
        .flags = m->flags | BASE_CHILD_MERGE_ERR | BASE_CHILD_DEFAULT_NULL,
        .out = { .buf = m->output, .cap = sizeof m->output }, .grace_ms = 500 };
    return settings_child_run(&spec, m);
}

static int draw_finger_capture(struct captured_modal *m, int ended, void *arg)
{
    (void)ended;
    screen_fill(0, 0, screen_cols(), screen_rows(), BG);
    screen_bar(arg, NULL);
    screen_text(2, 2, _("Touch or swipe the finger on the reader, again each time it asks."), FG, BG);
    int r = screen_rows() - 4;
    for (const char *out = m->output, *end = out + m->len; end > out && r > 3;) {
        const char *start = end;
        while (start > out && start[-1] != '\n') start--;
        if (end > start) {
            char line[160];
            snprintf(line, sizeof line, "%.*s", (int)(end - start), start);
            screen_text(4, r--, line, strstr(line, "enroll-completed") ? theme_rgb(THEME_SUCCESS, 0x80C0FF) : FG, BG);
        }
        end = start > out ? start - 1 : out;
    }
    /* TRANSLATORS: Esc is the Esc key; keep it. */
    screen_text(2, screen_rows() - 2, _("Esc: cancel"), ACCENT_TEXT, BG);
    screen_flush();
    return 0;
}

static void enroll_finger(const char *finger)
{
    const char *user = user_name();
    if (!user) return;
    char *const argv[] = { "/usr/bin/fprintd-enroll", "-f", (char *)finger, (char *)user, NULL };
    char title[96];
    const char *finger_label = finger;
    for (int i = 0; i < NFINGERS; i++) if (!strcmp(fingers[i], finger)) finger_label = _(finger_labels[i]);
    snprintf(title, sizeof title, _("Fingerprint: %s"), finger_label);
    struct captured_modal m = { .argv = argv, .flags = BASE_CHILD_SESSION, .status = -1,
        .update = draw_finger_capture, .arg = title };
    if (run_captured_modal(&m) < 0) { noticef(_("Fingerprint not added: %.100s"), strerror(errno)); return; }
    if (m.cancelled) set_notice(_("Fingerprint not added."));
    else if (strstr(m.output, "enroll-completed")) noticef(_("Fingerprint added: %s."), finger_label);
    else {
        char *last = NULL;
        for (char *q = m.output; (q = strstr(q, "Enroll result: ")); q++) last = q;
        noticef(_("Fingerprint not added: %.100s"),
                last ? last + 15 : WIFEXITED(m.status) ? _("fprintd-enroll failed") : _("fprintd-enroll was killed"));
        notice[strcspn(notice, "\n")] = '\0';
    }
    load_fingers();
}

/* Stable row IDs are independent of the count and order of runtime items. */
enum setting_id {
    SR_TP_SENS, SR_TP_SPEED, SR_TP_PTS, SR_POINTER, SR_HIBERNATE, SR_LID_HOLDOFF, SR_BAT_CRITICAL,
    SR_TS, SR_TS_ENABLE, SR_TS_ACCOUNT, SR_CL, SR_CL_MODE, SR_CL_URL, SR_CL_STATUS,
    SR_TR, SR_TR_MODE, SR_TR_BRIDGES, SR_TR_STATUS, SR_BT, SR_BT_ENABLE, SR_BT_DEVICES, SR_NW, SR_MAC_DEFAULT,
    SR_WP, SR_CONTROL_CENTER, SR_NOTES_DND, SR_SCHEME, SR_ACCENT, SR_TK, SR_TZ, SR_NTP, SR_CLOCK, SR_DISPLAY_CARD, SR_EXTD_CARD,
    SR_EXTD_TB_SHARED, SR_EXTD_PAIRED_ONLY, SR_PAIRED_DEVICES, SR_COMPUTE, SR_COMPUTE_TB, SR_COMPUTE_GPU,
    SR_COMPUTE_STORAGE, SR_COMPUTE_MANAGER, SR_COMPUTE_SSH, SR_WINMAINT_PKG, SR_WINMAINT_MODE, SR_WIN_REBOOT,
    SR_WINMAINT, SR_WIN_STATUS, SR_WIN_BOOT_ONCE, SR_WIN_HEAL, SR_WIN_VM, SR_WIN_DISK, SR_LINK,
    SR_SEC, SR_AUTO_LOCK, SR_LOGIN, SR_LOCK_KEY, SR_LOCK_AFTER, SR_LOCK_GRACE,
    SR_FP, SR_FP_ENABLE, SR_FP_LIST, SR_FP_ADD, SR_FC, SR_FC_ENGINE, SR_FC_ENABLE, SR_FC_LIST,
    SR_FC_CAMERA, SR_FC_ADD, SR_FC_IR, SR_RCLONE, SR_RCLONE_ENABLE, SR_RCLONE_CONFIG,
    SR_LANG, SR_HOST, SR_IME, SR_IME_ZH, SR_IME_EN, SR_TPM, SR_SB, SR_HSI, SR_LOCK_MODE, SR_DURESS, SR_DURESS_ENABLE,
    SR_BRI, SR_MACH, SR_UPD, SR_UPD_BRANCH, SR_APPS_SOURCE, SR_APPS_BRANCH, SR_APPS_CATALOG,
    SR_BOOT, SR_BOOT_ARGS, SR_BOOT_IMAGE, SR_BOOT_KERNEL, SR_BOOT_HEADERS, SR_OPT, SR_REPO, SR_MIRRORS, SR_RANK_AUTO, SR_KEYRING, SR_AUR_PROVIDER,
    SR_TNET, SR_CIRC, SR_CIRC_WIDTH, SR_CIRC_DWELL, SR_MID_SCROLL, SR_CLICKS, SR_IMEK, SR_SYSTEM_KEYMAP, SR_KB,
    SR_BAT_PAGE, SR_BAT_ADAPTIVE, SR_BAT_FULL, SR_BAT_THRESH, SR_HWINFO, SR_HWCOPY, SR_NMTUI, SR_EXTD,
    SR_CPU_OPT, SR_BLANK, SR_BLANK_AFTER, SR_POWER_PROFILE, SR_ZRAM, SR_SEARCH_KEY, SR_TABLET_KEY, SR_SEARCH_SVC, SR_SEARCH_DOCS,
    SR_TABLET_MODE, SR_AUTO_ROTATE, SR_TABLET_INPUT, SR_TABLET_LID, SR_OSK, SR_OSK_DOCK, SR_OSK_HEIGHT,
    SR_GPU_DRIVER, SR_GPU_GSP, SR_GPU_UNLOCK, SR_GPU_POWER, SR_NVIDIA_POWERD, SR_GPU_GRAPHICS, SR_GPU_MUX, SR_GPU_DGPU,
    SR_STORAGE_VOLS, SR_STORAGE_DISKS, SR_SSH, SR_SSH_PORT, SR_SSH_PASSWORD, SR_SSH_KEYS, SR_SSH_HOST,
    SR_VM_APPS, SR_VM_NEW, SR_WINMAINT_CONF, SR_WINISO, SR_WINISO_LANG, SR_WINISO_CHECK,
    SR_ARRANGE, SR_MONITOR_GONE, SR_MONITOR_MODE, SR_MONITOR_SCALE, SR_MONITOR_ROTATION, SR_RULE, SR_VOLUME_FEEDBACK,
    SR_BOOT_SESSION, SR_POWER_BUTTON, SR_GAMEPAD_NAV, SR_COUNT
};

/* The cloud service's status (rclone-client): name, path, state, last
 * success, reason. The first remote whose sign-in was rejected goes into
 * relogin; the line lists what the service reports, not a guess. */
#define CLOUD_STATUS "/run/locachy/cloud/status"
static int rclone_status_summary(char *out, size_t size, char *relogin, size_t rsize)
{
    FILE *f = rclone_on ? fopen(CLOUD_STATUS, "re") : NULL;
    char line[1024], names[160] = "";
    int n = 0;
    if (relogin) relogin[0] = '\0';
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *field[5] = { 0 };
        int k = base_split_tsv(line, field, 5);
        if (k < 4) continue;
        int auth = !strcmp(field[2], "failed") && k > 4 && !strcmp(field[4], "authentication");
        const char *state = auth ? _("sign in again") : !strcmp(field[2], "ready") ? _("online") :
                            !strcmp(field[2], "mounting") ? _("connecting") :
                            !strcmp(field[2], "unmounted") ? _("unmounted") :
                            !strcmp(field[2], "refreshing") ? _("refreshing") : _("needs attention");
        if (auth && relogin && !relogin[0]) base_copy_z(relogin, rsize, field[0]);
        if (out && n < 3) { size_t cur = strlen(names); snprintf(names + cur, sizeof names - cur, "%s%.20s: %s", n ? ", " : "", field[0], state); }
        n++;
    }
    if (f) fclose(f);
    if (n && out) {
        /* TRANSLATORS: %s lists cloud drives and their states; Enter is the key; keep it. */
        snprintf(out, size, _("%s%s   Enter: configure (rclone config)"), names, n > 3 ? ", ..." : "");
    }
    return n;
}

static void rclone_remotes_summary(char *out, size_t size)
{
    const char *user = user_name();
    char path[256], line[256], names[128] = "";
    int n = 0;
    if (rclone_status_summary(out, size, NULL, 0) > 0) return;
    FILE *f = NULL;
    if (user) { snprintf(path, sizeof path, "/home/%s/.config/rclone/rclone.conf", user); f = fopen(path, "r"); }
    while (f && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = '\0';
        size_t len = strlen(line);
        if (len > 2 && line[0] == '[' && line[len - 1] == ']') {
            line[len - 1] = '\0';
            if (n < 4) { size_t cur = strlen(names); snprintf(names + cur, sizeof names - cur, "%s%.20s", n ? ", " : "", line + 1); }
            n++;
        }
    }
    if (f) fclose(f);
    /* TRANSLATORS: Enter is the Enter key; keep it. */
    if (n) snprintf(out, size, P_("%d (%s%s)   Enter: configure (rclone config)", "%d (%s%s)   Enter: configure (rclone config)", n), n, names, n > 4 ? ", ..." : "");
    else base_copy_z(out, size, _("none   Enter: configure (rclone config)"));
}

/* Resume in the selected file's directory; fall back according to the picker. */
static int pick_user_file(const char *current, const char *subdir, const char *fallback,
                          const char *mime, const char *title, char *path, size_t size)
{
    char home[256], dirs[256], dir[512] = "";
    const char *keep = NULL, *slash = strrchr(current, '/');
    struct stat st;
    open_user_dirs(home, sizeof home, dirs, sizeof dirs);
    if (slash) {
        snprintf(dir, sizeof dir, "%.*s", slash == current ? 1 : (int)(slash - current), current);
        if (!fallback || (stat(dir, &st) == 0 && S_ISDIR(st.st_mode))) keep = slash + 1;
        else dir[0] = '\0';
    }
    if (!dir[0]) {
        snprintf(dir, sizeof dir, "%.250s/%s", home, subdir);
        if (fallback && (!home[0] || stat(dir, &st) != 0 || !S_ISDIR(st.st_mode))) {
            const char *start = stat(fallback, &st) == 0 && S_ISDIR(st.st_mode) ? fallback : home[0] ? home : "/";
            base_copy_z(dir, sizeof dir, start);
        }
    }
    if (files_pick(dir, keep, mime, title, path, size)) return 1;
    if (files_close_asked()) close_read(K_CLOSE);
    return 0;
}

static void choose_wallpaper(void)
{
    char path[sizeof wallpaper_path];
    /* TRANSLATORS: Enter is the Enter key; keep it. */
    if (!pick_user_file(wallpaper_path, "Pictures", NULL, "image/", _("The wallpaper: Enter on a picture."), path, sizeof path)) {
        set_notice(_("Wallpaper left as it is."));
        return;
    }
    if (rc_save_notice("wallpaper", path) < 0) return;
    base_copy_z(wallpaper_path, sizeof wallpaper_path, path);
    set_notice(_("Wallpaper saved; the shared display shows it when it is next shown."));
}

static void draw(void);

/* F1's own keys (ui_help; every program's follow them). */
static const struct ui_help_line settings_keys[] = {
    { "Up, Down, PgUp, PgDn, Home, End", N_("Choose a category or a setting") },
    { "Enter, Space, Right, Tab", N_("From the categories into the page") },
    { "Left, Esc, q, Tab, Shift+Tab", N_("From the page back to the categories") },
    { "Enter", N_("Open a setting; Enter again: done; a line of its own: do it") },
    { "Left, Right, -, +", N_("Change the open setting") },
    { "Esc", N_("Close the open setting (a chooser: as it was); leave what was found") },
    { "Delete", N_("Remove the selected key, entry or component (some ask: Delete again)") },
    { "/, Ctrl+F", N_("Find a setting") },
    { "F3, Shift+F3", N_("The next or previous setting found") },
    { "m", N_("Secure Boot: enroll with Microsoft's keys too; Storage: mount/unmount volume") },
    { "a", N_("Storage volume: toggle auto-mount at boot") },
    { "p, Shift+arrows", N_("Screens: a screen's exact X,Y; move it (Ctrl+Shift: by 1 pixel)") },
    { "Ctrl+C", N_("Battery and hardware pages: copy the page") },
    { "Ctrl+A, Home, End", N_("In a line you type: select all, the start, the end") },
    { NULL, NULL },
};

/* F1 over the screen; Ctrl+Q or the window's close there quits (closing). */
static void pick_wrap_help(void *arg)
{
    (void)arg;
    if (ui_help(_("Settings keys"), settings_keys) == ACT_QUIT) closing = 1;
}

/* The labels of the input method's key rows. */
static const char *const ime_key_labels[NIME_KEYS] = {
    N_("Input method key"), N_("Chinese input key"), N_("Direct input key"), N_("Punctuation width key"),
};

/* The action keys.c gives for rc_name's keys (0: none of its own), as the
 * one table has it (keys_settings). */
static int rc_key_action(const char *rc_name)
{
    for (size_t i = 0; keys_settings[i].key; i++) {
        if (strcmp(rc_name, keys_settings[i].key) == 0) return keys_settings[i].action;
    }
    return 0;
}

/* name is one of the keys of another of rc.conf's settings than rc_name. */
static int key_taken(const char *rc_name, const char *name)
{
    const char *values[4 + NIME_KEYS] = { terminal_key, lock_key, search_key, tablet_key };
    const char *names[4 + NIME_KEYS] = { "key_terminal", "key_lock", "key_search", "key_tablet" };
    for (int i = 0; i < NIME_KEYS; i++) {
        values[4 + i] = ime_keys[i];
        names[4 + i] = ime_key_names[i];
    }
    for (int i = 0; i < 4 + NIME_KEYS; i++) {
        char keys[128], *save = NULL;
        if (strcmp(names[i], rc_name) == 0) continue;
        snprintf(keys, sizeof keys, "%s", values[i]);
        for (char *k = strtok_r(keys, " ", &save); k; k = strtok_r(NULL, " ", &save)) {
            if (strcmp(k, name) == 0) return 1;
        }
    }
    return 0;
}

/* A key of rc.conf (rc_name, into value; label its row's): the next key
 * pressed with Ctrl, Alt or Super, or, where bare, one that types nothing
 * (Henkan_Mode, the JIS key right of the space bar; one bound to nothing
 * comes as K_NAMED while this
 * waits), not another setting's; Esc keeps the one there is. Saved, then
 * applied (applied). */
static void choose_key(const char *label, const char *rc_name, char *value, size_t size, int bare,
                       int (*applied)(void))
{
    const char *now = value[0] ? value : _("none");
    int own = rc_key_action(rc_name);
    /* TRANSLATORS: %s is a row's label (Lock key); Ctrl, Alt, Super and Esc are key names; keep them. */
    noticef(bare ? _("%s: press it, alone if it types nothing (Henkan_Mode), "
                     "else with Ctrl, Alt or Super   Esc: keep %.40s") :
        _("%s: press it, with Ctrl, Alt or Super   Esc: keep %.40s"), label, now);
    draw();
    keys_name_any(1);
    for (;;) {
        int key = key_get(), mods = keys_modifiers();
        char name[128];
        if (key == K_CLOSE && close_read(key)) { key = 27; mods = 0; }
        if (key == K_SHOWN || key == K_REPAINT) { draw(); continue; }
        if (key == 0 || key == K_POINTER || key == K_ACT_HOME) continue;
        if (key == 27 && mods == 0) { noticef(_("%s left as it is."), label); break; }
        int known = keys_last_name(name, sizeof name) == 0;
        int typeless = known && !strchr(name, '+') && strlen(name) > 1 &&
                       strcmp(name, "Space") && strcmp(name, "Enter") && strcmp(name, "Tab");
        if ((key_action_is_bound(key) && key != own) || (known && key_taken(rc_name, name))) {
            /* TRANSLATORS: Esc is the Esc key; keep it. */
            noticef(_("That key is another of rc.conf's; press another   Esc: keep %.40s"), now);
        } else if (!known || (!(mods & (KEYS_CTRL | KEYS_ALT | KEYS_META)) && !(bare && typeless))) {
            /* TRANSLATORS: Ctrl, Alt, Super, Space, Enter, Tab and Esc are key names; keep them. */
            set_notice(bare ?
                _("A key that types nothing (Henkan_Mode), or Ctrl, Alt or Super with a letter, digit, Space, "
                "Enter or Tab") :
                _("Ctrl, Alt or Super with a letter, digit, Space, Enter or Tab"));
        } else {
            if (rc_save_notice(rc_name, name) < 0) break;
            base_copy_z(value, size, name);
            if (applied() < 0) noticef(_("%s: %s, saved; not in effect: %s."), label, value, apply_why);
            else noticef(_("%s: %s, saved and applied."), label, value);
            break;
        }
        draw();
    }
    keys_name_any(0);
}

/* Process 1 reads rc.conf's keys again (key_lock); the shared display's
 * compositor gets its consuming bindings of them. */
static int reread_keys(void)
{
    kill(1, SIGHUP);
    return apply_labwc();
}

/* The input method's keys (and key_tablet): the shared display's bar reads
 * them again; the direct programs as each next gets the screen (keys.c). */
static int reread_ime_keys(void)
{
    int result = reread_keys();
    base_signal_programs("locachy-bar", SIGHUP);
    return result;
}

static int prompt_as(const char *label, char *text, size_t size, int hidden);

/* The user's (uid 1000) password, through PAM's passwd service as root: what
 * its modules ask (the new password, again) is typed hidden at the bottom. */
static void change_password(void)
{
    struct passwd *pw = getpwuid(1000);
    struct auth a;
    char text[256];
    if (!pw || auth_start(&a, "passwd", pw->pw_name, AUTH_CHANGE) < 0) {
        set_notice(_("Cannot change the password (no user, or PAM)."));
        return;
    }
    while (!a.done) {
        struct pollfd w = { .fd = a.from, .events = POLLIN };
        if (poll(&w, 1, 5000) <= 0) break;
        if (!auth_read(&a) || !a.asking) continue;
        text[0] = '\0';
        char label[288];
        snprintf(label, sizeof label, "%s ", a.prompt);
        if (!prompt_as(label, text, sizeof text, a.asking == AUTH_ASKS_HIDDEN)) {
            auth_stop(&a);
            explicit_bzero(text, sizeof text);
            set_notice(_("Password left as it was."));
            return;
        }
        auth_answer(&a, text);
        explicit_bzero(text, sizeof text);
    }
    if (!a.done) { auth_stop(&a); set_notice(_("Password left as it was (PAM did not answer).")); }
    else if (a.status == 0) noticef(_("Password of %.40s changed."), pw->pw_name);
    else noticef(_("Password left as it was: %.100s"), a.message[0] ? a.message : _("refused"));
}

/* Default applications: the rules of open.conf (open.c), which A in an
 * open-with chooser makes; the rows below the screens. Read when settings is
 * shown, so a rule set to "no rule" stays a row until then. */
#define MAX_RULES 32
static char rule_types[MAX_RULES][OPEN_TYPE], rule_values[MAX_RULES][OPEN_NAME];
static char rule_labels[MAX_RULES][160];
static int nrules;

static void rule_label(int i, char *out, size_t size)
{
    if (!strcmp(rule_values[i], "ask")) base_copy_z(out, size, _("ask every time"));
    else if (!rule_values[i][0]) base_copy_z(out, size, _("no rule"));
    else open_label(rule_values[i], rule_types[i], out, size);
}

/* The next of: each container that opens the type (or each container, if
 * none says so), ask every time, no rule. */
static void cycle_rule(int i, int dir)
{
    char names[24][OPEN_NAME];
    int n = open_candidates(rule_types[i], names, 22), at = -1;
    if (n == 0) n = open_containers(names, 22);
    base_copy_z(names[n++], OPEN_NAME, "ask");
    names[n++][0] = '\0';
    for (int k = 0; k < n; k++) if (!strcmp(names[k], rule_values[i])) at = k;
    at = at < 0 ? 0 : (at + (dir > 0 ? 1 : n - 1)) % n;
    memcpy(rule_values[i], names[at], OPEN_NAME);
    rule_label(i, rule_labels[i], sizeof rule_labels[i]);
    noticef(open_set_rule(rule_types[i], names[at][0] ? names[at] : NULL) == 0 ? _("Saved to %s.") : _("Cannot write %s."), OPEN_RULES);
}

/* Recorded AUR dependency provider choices (AUR_PROVIDERS_FILE): capability=pkg
 * lines written when an AUR build asks to pick between providers. */
#ifndef AUR_PROVIDERS_FILE
#define AUR_PROVIDERS_FILE AUR_PROVIDERS
#endif
enum { MAX_AUR_PROVIDERS = 64 };
static char aur_prov_caps[MAX_AUR_PROVIDERS][64], aur_prov_pkgs[MAX_AUR_PROVIDERS][64];
static int naur_provs;

static void add_aur_provider_entry(const char *key, const char *value, void *arg)
{
    (void)arg;
    if (!key[0] || !value[0] || naur_provs >= MAX_AUR_PROVIDERS) return;
    for (int i = 0; i < naur_provs; i++) {
        if (strcmp(aur_prov_caps[i], key) == 0) {
            base_copy_z(aur_prov_pkgs[i], sizeof aur_prov_pkgs[i], value);
            return;
        }
    }
    base_copy_z(aur_prov_caps[naur_provs], sizeof aur_prov_caps[naur_provs], key);
    base_copy_z(aur_prov_pkgs[naur_provs], sizeof aur_prov_pkgs[naur_provs], value);
    naur_provs++;
}

static void load_aur_providers(void)
{
    naur_provs = 0;
    conf_kv_read(AUR_PROVIDERS_FILE, add_aur_provider_entry, NULL);
}

static void clear_aur_provider(int i)
{
    if (i < 0 || i >= naur_provs) return;
    if (conf_kv_set(AUR_PROVIDERS_FILE, aur_prov_caps[i], NULL) < 0) {
        noticef(_("Cannot write %s."), AUR_PROVIDERS_FILE);
        return;
    }
    load_aur_providers();
    entries_dirty = 1;
    set_notice(_("Cleared: the next AUR build will ask again."));
}

/* The time zone: /etc/localtime, a link to its zoneinfo file, which
 * timezone-client sets while it is automatic (service_timezone). */
static void current_zone(char *out, size_t size)
{
    char target[256];
    ssize_t n = readlink("/etc/localtime", target, sizeof target - 1);
    const char *zone = access("/etc/localtime", F_OK) == 0 ? _("(a file of its own)") : "UTC";
    if (n > 0) {
        target[n] = '\0';
        const char *p = strstr(target, "zoneinfo/");
        zone = p ? p + 9 : target;
    }
    snprintf(out, size, "%.100s", zone);
}

/* The automatic zone is paused, the zone kept, while full-system Tor carries
 * the network (service_tor), as timezone-client has it: through Tor ipinfo.io
 * would see its exit, and nothing goes around it. Under Clash it is asked in
 * either mode: clash-client sends ipinfo.io direct. */
/* Automatic, UTC, and the zones of zone1970.tab (one for each region whose
 * clocks have agreed since 1970), sorted. */
#define MAX_ZONES 512
static char zones[MAX_ZONES][48];
static int nzones;

static void choose_zone(const char *zone)
{
    char target[128];
    if (strcmp(zone, "Automatic") == 0) {
        if (rc_save_notice("service_timezone", TIMEZONE_SERVICE) < 0) return;
        tz_auto = 1;
        kill(1, SIGHUP); /* process 1 starts timezone-client */
        /* TRANSLATORS: Enter is the Enter key; keep it. */
        set_notice(tor_on
            ? _("Automatic paused: Tor carries the network, so ipinfo.io is not asked. Enter: choose a zone.")
            : _("Time zone: automatic, from where the network is (asked of ipinfo.io)."));
        return;
    }
    snprintf(target, sizeof target, ZONEINFO "/%s", zone);
    if (access(target, R_OK) != 0 || rc_set("service_timezone", NULL) < 0) { noticef(_("Cannot set the time zone %s."), zone); return; }
    tz_auto = 0;
    kill(1, SIGHUP); /* the automatic one ends */
    unlink("/etc/localtime.new");
    if (symlink(target, "/etc/localtime.new") < 0 || rename("/etc/localtime.new", "/etc/localtime") < 0) {
        noticef(_("Cannot write %s."), "/etc/localtime");
        return;
    }
    current_zone(zone_text, sizeof zone_text);
    noticef(_("Time zone %s: programs started from now on use it."), zone);
}

/* Multi-field form for rc.conf's control_center_items (one checkbox row per
 * catalog item + Save). */
static int cc_item_format(const struct ui_field *field, char *buf, size_t size, void *arg)
{
    (void)arg;
    char pad[96];
    snprintf(buf, size, "%s [%c]  %s", ui_pad(pad, sizeof pad, field->label, 32),
             *field->ival ? 'x' : ' ', field->empty_hint);
    return 0;
}

static int save_control_center(void *arg)
{
    const int *draft = arg;
    uint32_t mask = 0;
    char latest[sizeof cc_items_cfg];
    int n = cc_item_count();
    for (int i = 0; i < n; i++) if (draft[i]) mask |= cc_item_def(i)->bit;
    cc_items_format(mask, latest, sizeof latest);
    if (rc_save_notice("control_center_items", latest) < 0) return 0;
    base_copy_z(cc_items_cfg, sizeof cc_items_cfg, latest);
    base_signal_programs("locachy-bar", SIGHUP);
    set_notice(_("Control Center items saved."));
    return 1;
}

static void edit_control_center_form(void)
{
    char latest[sizeof cc_items_cfg];
    if (rc_get("control_center_items", latest, sizeof latest))
        base_copy_z(cc_items_cfg, sizeof cc_items_cfg, latest);
    int n = cc_item_count();
    if (n <= 0 || n + 1 > UI_FORM_MAX_FIELDS) return;
    static const struct ui_field_ops ops = { .format = cc_item_format };
    uint32_t mask = cc_items_parse(cc_items_cfg);
    int draft[UI_FORM_MAX_FIELDS];
    struct ui_field_spec specs[UI_FORM_MAX_FIELDS];
    struct ui_field fields[UI_FORM_MAX_FIELDS];
    for (int i = 0; i < n; i++) {
        const struct cc_item_def *def = cc_item_def(i);
        draft[i] = !!(mask & def->bit);
        specs[i] = (struct ui_field_spec){ .id = i + 1, .kind = UI_FIELD_TOGGLE,
            .label = _(def->label), .hint = _(def->desc), .ops = &ops,
            .offset = (size_t)i * sizeof draft[0], .size = sizeof draft[0] };
    }
    specs[n] = (struct ui_field_spec){ .id = n + 1, .kind = UI_FIELD_SUBMIT, .label = _("Save") };
    struct ui_form f = {
        .bar_title = _("Control Center"),
        .info = { _("Choose which sliders, toggles and shortcuts appear in the shared Control Center.") },
        .footer = _("Space/Enter: toggle   Tab/Arrows: move   Esc: cancel"),
        .show_back = 1,
        .tab_nav = 1,
        .notice = notice,
        .notice_size = sizeof notice,
        .fields = fields,
        .nfields = ui_form_emit_fields(fields, UI_FORM_MAX_FIELDS, specs, n + 1, draft, 0, NULL),
        .on_submit = save_control_center, .on_help = pick_wrap_help, .arg = draft,
    };
    if (ui_form_run(&f) == UI_FORM_QUIT) closing = 1;
}

static int settings_pick_list(struct ui_pick p, const char *title, const char *const *items, int count, int current)
{
    p.bar_title = _("settings");
    p.current = current >= 0 ? &current : NULL;
    p.filterable = p.show_back = 1;
    p.on_help = pick_wrap_help;
    int chosen = ui_pick_strings(&p, title, items, count, current);
    if (chosen == UI_FORM_QUIT) closing = 1;
    return chosen;
}

static int seeded_pick_match(int i, const char *filter, void *arg)
{
    const char *const *items = arg;
    return items[i] && str_find_ci(items[i], filter) != NULL;
}

static void pick_zone(void)
{
    char current[128], line[512];
    int init = -1;
    if (nzones == 0) {
        base_copy_z(zones[nzones++], sizeof zones[0], "Automatic");
        base_copy_z(zones[nzones++], sizeof zones[0], "UTC");
        FILE *in = fopen(ZONEINFO "/zone1970.tab", "r");
        while (in && nzones < MAX_ZONES && fgets(line, sizeof line, in)) {
            char *z = line[0] == '#' ? NULL : strchr(line, '\t');
            z = z ? strchr(z + 1, '\t') : NULL;
            if (z) { z++; z[strcspn(z, "\t\n")] = '\0'; snprintf(zones[nzones++], sizeof zones[0], "%.47s", z); }
        }
        if (in) fclose(in);
        qsort(zones[2], (size_t)(nzones - 2), sizeof zones[0], by_name);
    }
    current_zone(current, sizeof current);
    for (int i = 0; i < nzones; i++)
        if (tz_auto ? i == 0 : strcmp(zones[i], current) == 0) { init = i; break; }
    const char *automatic = tor_on ? _("Automatic: paused while Tor carries the network") :
                                            _("Automatic: from where the network is");
    const char *items[MAX_ZONES], *matches[MAX_ZONES];
    for (int i = 0; i < nzones; i++) items[i] = matches[i] = zones[i];
    items[0] = automatic;
    int chosen = settings_pick_list((struct ui_pick){ .empty = _("No time zone has that in its name."),
        .match = seeded_pick_match, .arg = matches },
        /* TRANSLATORS: Up/Down/PgUp/PgDn, Enter and Esc are key names; keep them. */
        _("Time zone: type to filter   Up/Down/PgUp/PgDn   Enter: choose   Esc: back"), items, nzones, init);
    if (chosen >= 0) choose_zone(zones[chosen]);
}

/* kbd's console keymaps, as the installer lists them (localectl list-keymaps). */
#define MAX_KEYMAPS 512
static char keymap_names[MAX_KEYMAPS][48];
#ifndef SETTINGS_KEYMAP_GENERATOR
static int make_keymap_table_at(const char *keymap, const char *out)
{
    char lang[64] = "C";
    struct conf_field f = { "LANG", lang, sizeof lang, 0 };
    conf_read_fields("/etc/locale.conf", &f, 1);
    if (!lang[0]) base_copy_z(lang, sizeof lang, "C");
    char *const argv[] = { KEYTABLE, (char *)keymap, (char *)out, NULL };
    struct base_child_setup setup = {
        .fd = { BASE_CHILD_NULL, BASE_CHILD_NULL, BASE_CHILD_NULL },
        .env_name = "LC_ALL", .env_value = lang,
    };
    pid_t pid = base_child_spawn(KEYTABLE, argv, &setup);
    int status = -1;
    return pid > 0 && base_child_wait(pid, 0, 0, &status) == 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}
#endif

static void apply_keyboard_layout(void)
{
    keys_reload();
    keyboards_dirty = 1;
    kill(1, SIGHUP);
    base_signal_programs("locachy-bar", SIGHUP);
}

static void set_system_keymap(const char *keymap)
{
    static const char *const paths[] = { SYSTEM_KEYMAP_TABLE, LABWC_ENV, "/etc/vconsole.conf" };
    int existed[3] = { 0 }, backed = 0, committed = 0;
    char stage[256], backup[256];
    if (make_keymap_table_at(keymap, SYSTEM_KEYMAP_TABLE ".new") < 0) {
        unlink(SYSTEM_KEYMAP_TABLE ".new"); unlink(SYSTEM_KEYMAP_TABLE ".new.tmp");
        noticef(_("No key table for layout %s; nothing changed."), keymap);
        return;
    }
    char assignment[80], *console = NULL;
    size_t length = 0;
    snprintf(assignment, sizeof assignment, "KEYMAP=%s\n", keymap);
    int vc_ok = keymap_environment(SYSTEM_KEYMAP_TABLE ".new", LABWC_ENV ".new") == 0 &&
        rewrite_filtered_lines("/etc/vconsole.conf", NULL, assignment, 0, (const char *const[]){ "KEYMAP=" }, 1, NULL, NULL, &console, &length) == 0 &&
        conf_write_atomic("/etc/vconsole.conf.new", console, length, 0644) == 0;
    free(console);
    if (!vc_ok) goto failed;
    for (int i = 0; i < 3; i++) {
        snprintf(backup, sizeof backup, "%s.old", paths[i]);
        if (access(backup, F_OK) == 0) goto failed;
    }
    for (int i = 0; i < 3; i++) {
        snprintf(backup, sizeof backup, "%s.old", paths[i]);
        existed[i] = access(paths[i], F_OK) == 0;
        if (existed[i] && link(paths[i], backup) < 0) goto rollback;
        backed++;
    }
    for (int i = 0; i < 3; i++) {
        snprintf(stage, sizeof stage, "%s.new", paths[i]);
        if (rename(stage, paths[i]) < 0) goto rollback;
        committed++;
    }
    if (rc_set("keymap", keymap) < 0) goto rollback;
    for (int i = 0; i < 3; i++) if (existed[i]) { snprintf(backup, sizeof backup, "%s.old", paths[i]); unlink(backup); }
    apply_keyboard_layout(); apply_labwc();
    /* TRANSLATORS: %s is a console keyboard layout, such as us. */
    noticef(_("System keyboard layout: %s. Explicit keyboard layouts stay unchanged; "
             "the boot unlock takes it from the next boot image."), keymap);
    return;
rollback:
    for (int i = 0; i < backed; i++) {
        snprintf(backup, sizeof backup, "%s.old", paths[i]);
        if (!existed[i] && i < committed) unlink(paths[i]);
        if (existed[i]) {
            if (rename(backup, paths[i]) < 0) say("settings: cannot restore %s: %m", paths[i]);
            else unlink(backup);
        }
    }
failed:
    for (int i = 0; i < 3; i++) { snprintf(stage, sizeof stage, "%s.new", paths[i]); unlink(stage); }
    set_notice(_("Cannot save the system keyboard layout; nothing applied."));
}

static void set_keyboard_keymap(const struct keys_keyboard *kb, const char *keymap)
{
    const char *name = kb->name[0] ? kb->name : kb->id;
    if (keymap) {
        char out[256];
        mkdir(KEYMAP_TABLES, 0755);
        snprintf(out, sizeof out, KEYMAP_TABLES "/%s.table", keymap);
        if (make_keymap_table_at(keymap, out) < 0) {
            /* TRANSLATORS: %s is a keyboard layout's name (a console keymap's). */
            noticef(_("No key table for layout %s; nothing changed."), keymap);
            return;
        }
    }
    if (keys_set_keyboard(kb->id, keymap) < 0) { noticef(_("Cannot write %s."), "/etc/locachy/keyboards.conf"); return; }
    apply_keyboard_layout();
    if (keymap) noticef(_("%.60s: layout %s from now on; the boot unlock takes it from the next boot image."), name, keymap);
    else noticef(_("%.60s: the system's layout again."), name);
}

static void pick_keymap(const struct keys_keyboard *kb)
{
    char title[256], first[96];
    const char *system = keys_layout_name("console");
    if (!system) system = "us";
    /* TRANSLATORS: %s is the system's keyboard layout (jp106). */
    snprintf(first, sizeof first, _("The system's: %s"), system);
    int init = -1, off = kb != NULL;
    int nkeymap_names = keys_list_keymaps(KBD_KEYMAPS, keymap_names, MAX_KEYMAPS);
    if (nkeymap_names < 0) nkeymap_names = 0;
    qsort(keymap_names, (size_t)nkeymap_names, sizeof keymap_names[0], by_name);
    const char *items[MAX_KEYMAPS + 1], *matches[MAX_KEYMAPS + 1];
    if (kb) { items[0] = first; matches[0] = NULL; }
    for (int i = 0; i < nkeymap_names; i++) items[i + off] = matches[i + off] = keymap_names[i];
    if (kb && !kb->own) init = 0;
    else {
        const char *cur = kb ? kb->keymap : system;
        for (int i = 0; i < nkeymap_names; i++)
            if (strcmp(keymap_names[i], cur) == 0) { init = i + off; break; }
    }
    /* TRANSLATORS: %s is a keyboard's name; Up/Down/PgUp/PgDn, Enter and Esc are key names; keep them. */
    snprintf(title, sizeof title, _("Layout of %.60s: type to filter   Up/Down/PgUp/PgDn   Enter: choose   Esc: back"),
             kb ? (kb->name[0] ? kb->name : kb->id) : _("System keyboard layout"));
    int chosen = settings_pick_list((struct ui_pick){ .empty = _("No layout has that in its name."),
        .match = seeded_pick_match, .arg = matches }, title, items, nkeymap_names + off, init);
    if (chosen < 0) return;
    if (kb) set_keyboard_keymap(kb, chosen == 0 ? NULL : keymap_names[chosen - 1]);
    else set_system_keymap(keymap_names[chosen]);
}

/* A line typed at the bottom, starting as text: 1 with Enter, 0 with Esc;
 * hidden: shown as stars. */
static int prompt_as(const char *label, char *text, size_t size, int hidden)
{
    const struct ui_prompt p = { .on_help = pick_wrap_help, .quit_flag = &closing };
    return ui_prompt_ask(&p, label, text, size, hidden ? UI_LINE_HIDDEN : 0) == 1;
}

static int prompt(const char *label, char *text, size_t size)
{
    return prompt_as(label, text, size, 0);
}

/* The date and time, typed (network time off): the system's clock, and the
 * hardware clock (UTC) that the next start reads. */
static void set_clock(void)
{
    char text[32];
    time_t t = time(NULL);
    struct tm tm, want = { 0 };
    if (ntp_on) {
        /* TRANSLATORS: Network time is the name of the line above; keep it as its translation. */
        set_notice(_("Network time sets the clock: turn Network time off to set it here."));
        return;
    }
    localtime_r(&t, &tm);
    strftime(text, sizeof text, "%Y-%m-%d %H:%M", &tm);
    /* TRANSLATORS: Enter and Esc are key names; keep them and YYYY-MM-DD HH:MM. */
    if (!prompt(_("Date and time (YYYY-MM-DD HH:MM), Enter: set, Esc: leave it: "), text, sizeof text)) {
        set_notice(_("Date and time left as they are."));
        return;
    }
    const char *end = strptime(text, "%Y-%m-%d %H:%M", &want);
    if (!end || *end) {
        noticef(_("Not a date and time as YYYY-MM-DD HH:MM: %.40s"), text);
        return;
    }
    want.tm_isdst = -1;
    struct timespec ts = { .tv_sec = mktime(&want) };
    if (ts.tv_sec == (time_t)-1 || clock_settime(CLOCK_REALTIME, &ts) < 0) {
        noticef(_("Cannot set the clock: %s"), strerror(errno));
        return;
    }
    struct tm utc;
    gmtime_r(&ts.tv_sec, &utc);
    struct rtc_time rtc = {
        .tm_sec = utc.tm_sec, .tm_min = utc.tm_min, .tm_hour = utc.tm_hour,
        .tm_mday = utc.tm_mday, .tm_mon = utc.tm_mon, .tm_year = utc.tm_year,
    };
    int fd = open("/dev/rtc0", O_RDONLY | O_CLOEXEC);
    if (fd < 0 || ioctl(fd, RTC_SET_TIME, &rtc) < 0)
        noticef(_("Clock set to %s; not the hardware clock: %s"), text, strerror(errno));
    else noticef(_("Clock set to %s, the hardware clock too."), text);
    if (fd >= 0) close(fd);
}

static int m_is_connected(const struct monitor *m)
{
    return strcmp(m->status, "connected") == 0;
}

struct arrangement_hit {
    int x, y, width, height, monitor, button;
};

static struct arrangement_hit arrangement_hits[MAX_MONITORS * 2 + 5];
static int narrangement_hits, arrangement_selected = -1, arrangement_button;
static int arrangement_pointer_col, arrangement_pointer_row, arrangement_pointer_seen;
static int arrangement_drag = -1, arrangement_drag_col, arrangement_drag_row, arrangement_drag_x, arrangement_drag_y;
static int arrangement_drag_moved, arrangement_min_x, arrangement_min_y;
static double arrangement_factor = 1;
static struct monitor arrangement_before_drag[MAX_MONITORS];

static int arrangement_rects(struct monitor_rect *rects, int *indices)
{
    int n = 0, anchor = monitor_anchor();
    for (int i = 0; i < nmonitors; i++) {
        struct monitor *m = &monitors[i];
        if (!m_is_connected(m)) continue;
        int width = 1280, height = 720, lw, lh;
        if (m->nmodes > 0) sscanf(m->modes[m->mode_sel], "%dx%d", &width, &height);
        if (width <= 0 || height <= 0) { width = 1280; height = 720; }
        int transform = m->transform >= 0 && m->transform < 4 ? m->transform : monitor_transform(m->name);
        if (transform < 0 || transform >= 4) transform = 0;
        monitor_logical_size(width, height, m->scale > 0 ? m->scale : 1.0, transform, &lw, &lh);
        rects[n] = (struct monitor_rect){ .name = m->name,
            .width = lw, .height = lh,
            .place = i == anchor ? MONITOR_ORIGIN : m->place,
            .has_position = m->has_position, .x = m->x, .y = m->y };
        indices[n++] = i;
    }
    monitor_layout(rects, (size_t)n);
    return n;
}

static void arrangement_select(int direction)
{
    int best = -1, wrap = -1;
    const char *name = arrangement_selected >= 0 ? monitors[arrangement_selected].name : "";
    for (int i = 0; i < nmonitors; i++) {
        if (!m_is_connected(&monitors[i])) continue;
        const char *candidate = monitors[i].name;
        int cmp = strcmp(candidate, name);
        int *target = (direction > 0 && cmp > 0) || (direction < 0 && cmp < 0) ? &best : &wrap;
        if (*target < 0) *target = i;
        else {
            int order = strcmp(candidate, monitors[*target].name);
            if (direction > 0 ? order < 0 : order > 0) *target = i;
        }
    }
    arrangement_selected = best < 0 ? wrap : best;
}

static void arrangement_apply(void)
{
    int i = arrangement_selected;
    if (i < 0 || i >= nmonitors || i == monitor_anchor() || !m_is_connected(&monitors[i])) return;
    struct monitor previous = monitors[i];
    monitors[i].place = arrangement_button;
    monitors[i].has_position = 0;
    if (!monitor_saved()) monitors[i] = previous;
}

static void arrangement_materialize(void)
{
    struct monitor_rect rects[MAX_MONITORS];
    int indices[MAX_MONITORS], n = arrangement_rects(rects, indices);
    for (int i = 0; i < n; i++) {
        struct monitor *m = &monitors[indices[i]];
        m->has_position = 1;
        m->x = rects[i].x;
        m->y = rects[i].y;
    }
}

static void arrangement_edit_position(int interactive, int dx, int dy)
{
    if (arrangement_selected < 0) return;
    struct monitor previous[MAX_MONITORS];
    memcpy(previous, monitors, sizeof previous);
    arrangement_materialize();
    struct monitor *m = &monitors[arrangement_selected];
    int x = base_clamp(m->x + dx, -65536, 65536), y = base_clamp(m->y + dy, -65536, 65536);
    if (interactive) {
        char value[64];
        snprintf(value, sizeof value, "%d,%d", m->x, m->y);
        if (!prompt(_("Position X,Y (logical pixels): "), value, sizeof value)) goto restore;
        if (!monitor_parse_position(value, &x, &y)) {
            set_notice(_("Enter X,Y coordinates between -65536 and 65536."));
            goto restore;
        }
    }
    m->x = x; m->y = y;
    if (monitor_saved()) return;
restore:
    memcpy(monitors, previous, sizeof previous);
}

static void arrangement_move(int dx, int dy) { arrangement_edit_position(0, dx, dy); }

/* Snapping while a screen is dragged, as KDE's display settings have it
 * (kscreen's output model): within 80 logical pixels an edge meets a
 * neighbour's edge or lines up with it (and centres line up); two screens
 * always touch, and a drag that would leave them meeting only at a corner
 * keeps the screen where it was. Exact X,Y and the arrow keys do not snap. */
#define ARRANGEMENT_SNAP 80

/* Move one screen, preserving the edge-first snap order and two-output fallback. */
static void arrangement_snap(const struct monitor_rect *rects, int n, int self, int was_x, int was_y, int *x, int *y)
{
    int width = rects[self].width, height = rects[self].height;
    for (int i = 0; i < n; i++) {
        if (i == self) continue;
        const struct monitor_rect *t = &rects[i];
        unsigned axes = 3;
        if (n == 2) {
            if (*x <= t->x + t->width && t->x <= *x + width) {
                *y = abs(*y - t->y - t->height) < abs(*y + height - t->y) ? t->y + t->height : t->y - height;
                axes = 1;
            } else if (*y <= t->y + t->height && t->y <= *y + height) {
                *x = abs(*x - t->x - t->width) < abs(*x + width - t->x) ? t->x + t->width : t->x - width;
                axes = 2;
            } else { *x = was_x; *y = was_y; return; }
        } else if (*y - (t->y + t->height) > ARRANGEMENT_SNAP || t->y - (*y + height) > ARRANGEMENT_SNAP) continue;
        for (int axis = 0; axis < 2; axis++) if (axes & (1u << axis)) {
            int *pos = axis ? y : x, start = axis ? t->y : t->x;
            int len = axis ? height : width, span = axis ? t->height : t->width;
            const int candidates[] = { start + span, start + span - len, start, start - len, start + span / 2 - len / 2 };
            for (int k = 0; k < 4 + axis; k++) if (abs(candidates[k] - *pos) < ARRANGEMENT_SNAP) {
                *pos = candidates[k];
                break;
            }
        }
    }
}

static void arrangement_hit(int x, int y, int width, int height, int monitor, int button)
{
    if (width <= 0 || height <= 0 || narrangement_hits >= (int)(sizeof arrangement_hits / sizeof arrangement_hits[0])) return;
    arrangement_hits[narrangement_hits++] = (struct arrangement_hit){ x, y, width, height, monitor, button };
}

static void arrangement_frame(struct ui_app *app, int cols, int rows, void *arg)
{
    (void)app; (void)arg;
    static const char *const buttons[] = { N_("[Right]"), N_("[Left]"), N_("[Above]"), N_("[Below]") };
    struct monitor_rect rects[MAX_MONITORS];
    int indices[MAX_MONITORS], n = arrangement_rects(rects, indices), anchor = monitor_anchor();
    narrangement_hits = 0;
    screen_fill(0, 0, cols, rows, BG);
    screen_bar(_("settings: screens"), NULL);
    screen_text(1, 2, _("Arrange screens"), ACCENT_TEXT, BG);
    char line[160];
    if (arrangement_selected >= 0) {
        struct monitor *m = &monitors[arrangement_selected];
        if (m->has_position) snprintf(line, sizeof line, _("Selected: %.31s  X %d  Y %d"), m->name, m->x, m->y);
        else snprintf(line, sizeof line, _("Selected: %.31s  %s of %.31s"), m->name,
                      _(place_labels[m->place]), anchor >= 0 ? monitors[anchor].name : _("origin"));
    } else base_copy_z(line, sizeof line, n ? _("No external screens connected") : _("No screens connected"));
    screen_text(1, 3, line, FG, BG);
    int button_lines = 1, button_x = 1;
    for (int i = 0; i < 4; i++) {
        int len = ui_cells(_(buttons[i]));
        if (button_x + len >= cols) { button_x = 1; button_lines++; }
        button_x += len + 1;
    }
    int button_row = rows - 4 - button_lines;
    if (button_row < 4) button_row = 4;
    int preview_height = button_row - 6, preview_width = cols - 2;
    if (preview_height < 3 && n > 0 && button_row > 4) {
        const char *name = arrangement_selected >= 0 ? monitors[arrangement_selected].name :
                           anchor >= 0 ? monitors[anchor].name : _("none");
        snprintf(line, sizeof line, _("Screen: %.31s"), name);
        screen_text(1, 4, line, FG, BG);
    }
    if (preview_height >= 3 && preview_width >= 8 && n) {
        int min_x = rects[0].x, min_y = rects[0].y, max_x = min_x + rects[0].width, max_y = min_y + rects[0].height;
        for (int i = 1; i < n; i++) {
            if (rects[i].x < min_x) min_x = rects[i].x;
            if (rects[i].y < min_y) min_y = rects[i].y;
            if (rects[i].x + rects[i].width > max_x) max_x = rects[i].x + rects[i].width;
            if (rects[i].y + rects[i].height > max_y) max_y = rects[i].y + rects[i].height;
        }
        int width = max_x - min_x > 0 ? max_x - min_x : 1, height = max_y - min_y > 0 ? max_y - min_y : 1;
        double factor = (double)preview_width / width;
        /* Character cells are about twice as tall as they are wide. */
        if ((double)preview_height * 2 / height < factor) factor = (double)preview_height * 2 / height;
        if (arrangement_drag < 0) { arrangement_factor = factor; arrangement_min_x = min_x; arrangement_min_y = min_y; }
        else { factor = arrangement_factor; min_x = arrangement_min_x; min_y = arrangement_min_y; }
        for (int i = 0; i < n; i++) {
            int x = 1 + (int)((rects[i].x - min_x) * factor), y = 5 + (int)((rects[i].y - min_y) * factor / 2);
            int w = (int)(rects[i].width * factor), h = (int)(rects[i].height * factor / 2);
            if (w < 1) w = 1;
            if (h < 1) h = 1;
            if (x + w > cols - 1) w = cols - 1 - x;
            if (y + h > 5 + preview_height) h = 5 + preview_height - y;
            if (w <= 0 || h <= 0) continue;
            int sel = indices[i] == arrangement_selected;
            uint32_t bg = sel ? ACCENT : CONTROL, fg = sel ? ON_ACCENT : FG;
            screen_fill(x, y, w, h, bg);
            snprintf(line, sizeof line, "%s%s", rects[i].name, indices[i] == anchor ? _(" (origin)") : "");
            line[ui_cut(line, w, sizeof line - 1)] = '\0';
            screen_text(x, y, line, fg, bg);
            if (h > 1) {
                snprintf(line, sizeof line, "%dx%d", rects[i].width, rects[i].height);
                if (w < (int)sizeof line) line[w] = '\0';
                screen_text(x, y + 1, line, fg, bg);
            }
            arrangement_hit(x, y, w, h, indices[i], -1);
        }
    }
    button_x = 1;
    for (int i = 0; i < 4; i++) {
        const char *btn = _(buttons[i]);
        int len = ui_cells(btn);
        if (button_x + len >= cols) { button_x = 1; button_row++; }
        screen_text(button_x, button_row, btn, i == arrangement_button ? ON_ACCENT : FG, i == arrangement_button ? ACCENT : CONTROL);
        if (arrangement_selected >= 0) arrangement_hit(button_x, button_row, len, 1, -1, i);
        button_x += len + 1;
    }
    /* TRANSLATORS: Enter and Esc are key names; keep them. */
    screen_text(1, rows - 3, cols < 44 ? _("Drag; p: X,Y; Esc: back") :
                _("Drag: move  p: X,Y  Hold Shift and arrows: move  Enter: preset  Esc: back"), FG, BG);
    screen_text(1, rows - 2, _(notice), ACCENT_TEXT, BG);
    settings_back_button(rows - 1);
}

static int arrangement_cancel_drag(void)
{
    if (arrangement_drag < 0) return 0;
    memcpy(monitors, arrangement_before_drag, sizeof monitors);
    arrangement_drag = -1;
    arrangement_drag_moved = 0;
    return 1;
}

/* 1 if it changed what is shown. */
static int arrangement_pointer(const struct pointer_event *event)
{
    if (event->cancelled) return event->button == BTN_LEFT && arrangement_cancel_drag();
    arrangement_pointer_col = event->col;
    arrangement_pointer_row = event->row;
    arrangement_pointer_seen = 1;
    if (arrangement_drag >= 0) {
        struct monitor *m = &monitors[arrangement_drag];
        int dx = arrangement_pointer_col - arrangement_drag_col, dy = arrangement_pointer_row - arrangement_drag_row;
        if (dx || dy) {
            arrangement_drag_moved = 1;
            double mx = dx / arrangement_factor, my = dy * 2.0 / arrangement_factor;
            mx = mx < -131072 ? -131072 : mx > 131072 ? 131072 : mx;
            my = my < -131072 ? -131072 : my > 131072 ? 131072 : my;
            int x = base_clamp(arrangement_drag_x + (int)mx, -65536, 65536);
            int y = base_clamp(arrangement_drag_y + (int)my, -65536, 65536);
            struct monitor_rect rects[MAX_MONITORS];
            int indices[MAX_MONITORS], n = arrangement_rects(rects, indices), self = -1;
            for (int i = 0; i < n; i++) if (indices[i] == arrangement_drag) self = i;
            if (self >= 0) arrangement_snap(rects, n, self, m->x, m->y, &x, &y);
            m->x = x; m->y = y;
        }
        if (event->button == BTN_LEFT && !event->pressed) {
            if (arrangement_drag_moved && monitor_saved()) arrangement_drag = -1;
            else arrangement_cancel_drag();
        }
        return 1;
    }
    if (event->button != BTN_LEFT || !event->pressed) return 0;
    for (int i = narrangement_hits - 1; i >= 0; i--) {
        struct arrangement_hit *h = &arrangement_hits[i];
        if (arrangement_pointer_col < h->x || arrangement_pointer_col >= h->x + h->width ||
            arrangement_pointer_row < h->y || arrangement_pointer_row >= h->y + h->height) continue;
        if (h->monitor >= 0) {
            arrangement_selected = h->monitor;
            arrangement_button = monitors[h->monitor].place > MONITOR_BELOW ? MONITOR_RIGHT : monitors[h->monitor].place;
            memcpy(arrangement_before_drag, monitors, sizeof monitors);
            arrangement_materialize();
            arrangement_drag = h->monitor;
            arrangement_drag_col = event->col; arrangement_drag_row = event->row;
            arrangement_drag_x = monitors[h->monitor].x; arrangement_drag_y = monitors[h->monitor].y;
            arrangement_drag_moved = 0;
        } else if (h->button >= 0) { arrangement_button = h->button; arrangement_apply(); }
        return 1;
    }
    return 0;
}

static int arrangement_wake(struct ui_app *app, enum ui_wake_reason why, const struct pollfd *fds, size_t n, void *arg)
{
    (void)app; (void)why; (void)fds; (void)n; (void)arg;
    if (arrangement_drag < 0) {
        char name[32] = "";
        if (arrangement_selected >= 0) base_copy_z(name, sizeof name, monitors[arrangement_selected].name);
        load_monitors();
        arrangement_selected = -1;
        for (int i = 0; i < nmonitors; i++)
            if (m_is_connected(&monitors[i]) && !strcmp(monitors[i].name, name)) arrangement_selected = i;
        if (arrangement_selected < 0) arrangement_select(1);
    }
    return UI_APP_REDRAW;
}

static int arrangement_input(struct ui_app *app, const struct ui_input *in, void *arg)
{
    int key = in->key;
    if (key == K_SHOWN) return arrangement_wake(app, UI_WAKE_SIGNAL, NULL, 0, arg);
    if (in->action == ACT_HELP) return UI_APP_PASS;
    if (key == K_POINTER) {
        const struct pointer_event *e = in->pointer.event;
        if (!e) return UI_APP_TAKEN;
        if (!settings_back_clicked(e)) return arrangement_pointer(e) ? UI_APP_REDRAW : UI_APP_TAKEN;
        key = 27;
    } else if (in->action == ACT_CANCEL) key = 27;
    else if (in->action != ACT_NONE || (key >= ' ' && key < 0x7f && (in->mods & (KEYS_ALT | KEYS_META))))
        return UI_APP_TAKEN; /* Alt+p is not p. */
    if (key == 27) { if (!arrangement_cancel_drag()) return UI_APP_BACK; }
    else if (key == 'p') { arrangement_cancel_drag(); arrangement_edit_position(1, 0, 0); }
    else if ((keys_modifiers() & KEYS_SHIFT) && (key == K_UP || key == K_DOWN || key == K_LEFT || key == K_RIGHT)) {
        arrangement_cancel_drag();
        int step = keys_modifiers() & KEYS_CTRL ? 1 : 10;
        arrangement_move(key == K_LEFT ? -step : key == K_RIGHT ? step : 0,
                         key == K_UP ? -step : key == K_DOWN ? step : 0);
    } else if (key == K_UP || key == K_DOWN) {
        arrangement_select(key == K_DOWN ? 1 : -1);
        if (arrangement_selected >= 0) {
            arrangement_button = monitors[arrangement_selected].place;
            if (arrangement_button > MONITOR_BELOW) arrangement_button = MONITOR_RIGHT;
        }
    } else if (key == K_LEFT) arrangement_button = (arrangement_button + 3) % 4;
    else if (key == K_RIGHT) arrangement_button = (arrangement_button + 1) % 4;
    else if (key == '\n') { arrangement_cancel_drag(); arrangement_apply(); }
    return close_due() ? UI_APP_QUIT : UI_APP_REDRAW;
}

static void arrange_screens(void)
{
    arrangement_pointer_seen = 0;
    arrangement_drag = -1;
    arrangement_selected = -1;
    for (int i = 0; i < nmonitors; i++) {
        if (i != monitor_anchor() && m_is_connected(&monitors[i])) { arrangement_selected = i; break; }
    }
    if (arrangement_selected < 0) arrangement_select(1);
    arrangement_button = arrangement_selected >= 0 ? monitors[arrangement_selected].place : MONITOR_RIGHT;
    if (arrangement_button > MONITOR_BELOW) arrangement_button = MONITOR_RIGHT;
    set_notice(_("Drag a screen to position it; p edits its exact X,Y coordinates."));
    struct ui_app app = { .custom_frame = 1, .timeout_ms = 1000, .on_frame = arrangement_frame,
                          .on_input = arrangement_input, .on_wake = arrangement_wake,
                          .help = { _("Settings keys"), settings_keys } };
    if (ui_app_run(&app) == UI_APP_QUIT) {
        arrangement_cancel_drag();
        closing = 1;
    }
}

static const char *bluetooth_tool_blocked(void)
{
    return !module_id_installed("bluetooth") ? _("Bluetooth tools are not installed: the Bluetooth tools line installs them.") :
           !bluetooth_on ? _("Bluetooth service is off: switch it on above before opening devices.") : NULL;
}

/* Categories are a sidebar; search can project settings from every category. */
enum { CAT_INPUT, CAT_DEVICES, CAT_POWER, CAT_NETWORK, CAT_STORAGE, CAT_COMPUTE, CAT_APPEARANCE, CAT_TIME,
       CAT_USERS, CAT_SECURITY, CAT_SOFTWARE, CAT_SYSTEM, NCATS };
static const char *const cat_names[NCATS] = {
    N_("Input & Output"), N_("Connected Devices"), N_("Power & Battery"), N_("Networking"), N_("Storage"),
    N_("Compute & VMs"), N_("Appearance & Apps"), N_("Language & Time"), N_("Users & Sign-in"),
    N_("Security & Privacy"), N_("Software & Updates"), N_("System"),
};
static int category, in_page, page_scroll;
static struct ui_app settings_ui;
static int opt_cache[MAX_MODULES];
static int editing; /* Left/Right edit the selected value when open. */
static char search[64]; /* what / found: the page has every category's settings with it */

#define PAGE_TOP 2
#define SIDE_BG CONTROL /* inactive choices in the hardware and battery panes */
#define EDIT_BG theme_rgb(THEME_WARNING, 0xE8B860) /* setting open for Left/Right */
#define EDIT_FG (theme_is_light() ? BG : 0x101820)
#define E_TITLE (-1) /* a group's title */
#define E_NOTE (-2)  /* a line to read, not a setting */
#define E_GAP (-3)   /* the blank line before a title */
struct entry {
    int idx;
    char text[128];
};
static struct entry *entries;
static int entry_capacity;
static int nentries;

static void item_text(int idx, char *line, size_t size);

static void *settings_grow_rows(void *rows, int *cap, size_t elem_size, const char *what)
{
    int n = *cap ? *cap * 2 : 128;
    rows = realloc(rows, (size_t)n * elem_size);
    if (!rows) { perror(what); exit(EXIT_FAILURE); }
    *cap = n;
    return rows;
}

static void add_entry(int idx, const char *text)
{
    if (idx == E_TITLE && nentries > 0) add_entry(E_GAP, NULL);
    if (nentries == entry_capacity)
        entries = settings_grow_rows(entries, &entry_capacity, sizeof *entries, "settings entries");
    struct entry *e = &entries[nentries++];
    e->idx = idx;
    base_copy_z(e->text, sizeof e->text, text ? text : "");
}

#include "settings-power.inc"
#include "settings-hwinfo.inc"
#include "settings-theme.inc"

static void build_entries(void);
static int setting_category(int idx);

static int entry_of(int idx)
{
    for (int k = 0; k < nentries; k++) if (entries[k].idx == idx) return k;
    return -1;
}

static int first_setting(void)
{
    for (int k = 0; k < nentries; k++) if (entries[k].idx >= 0) return entries[k].idx;
    return -1;
}

/* step settings down the page (up when negative), as far as there are. */
static void page_move(int step)
{
    int k = entry_of(selected), dir = step > 0 ? 1 : -1, before = selected;
    if (k < 0) { selected = first_setting(); return; }
    for (int n = step > 0 ? step : -step; n > 0; n--) {
        int j = k + dir;
        while (j >= 0 && j < nentries && entries[j].idx < 0) j += dir;
        if (j < 0 || j >= nentries) break;
        k = j;
    }
    selected = entries[k].idx;
    if (selected != before) repeat_reset(); /* a cursor move asks again */
}

/* Category c's page, its first setting selected; keys to it (focus_page)
 * or to the sidebar. */
static void show_category(int c, int focus_page)
{
    c = base_clamp(c, 0, NCATS - 1);
    if (c == CAT_SECURITY) {
        if (!hsi_loaded) load_hsi();
        if (tpm_lang_dirty) { tpm_lang_dirty = 0; load_tpm_status(); }
    }
    if ((c == CAT_SECURITY || c == CAT_USERS) && c != category && module_complete(module_find("howdy"))) {
        if (face_choice_loaded) nface_cams = face_cameras(face_cams, 16);
        else load_face_camera();
    }
    if (c == CAT_USERS && users_lang_dirty) { users_lang_dirty = 0; load_fingers(); load_face_models(); }
    if (c == CAT_POWER) {
        if (!power_loaded || base_monotonic() - power_loaded_at >= 5.0) power_refresh_devices();
        power_refresh_charge_status();
    }
    /* Network and Compute rows' statuses refresh once keys settle on their pages;
     * browsing past a category probes nothing. */
    net_due = c == CAT_NETWORK;
    compute_due = c == CAT_COMPUTE;
    if (c != category || search[0]) {
        category = c; search[0] = '\0'; page_scroll = 0;
        entries_dirty = full_redraw = 1;
        build_entries();
        selected = first_setting();
    } else if (focus_page != in_page) full_redraw = 1;
    in_page = focus_page;
    editing = 0;
}

/* The sidebar's width: the longest category and room; 0 when the screen is
 * too narrow for it and a page (then each has the screen in turn). */
static int sidebar_width(void)
{
    int w = 0;
    for (int c = 0; c < NCATS; c++) {
        int n = ui_cells(_(cat_names[c]));
        w = n > w ? n : w;
    }
    return w + 3;
}

static int page_rows(void)
{
    int n = screen_rows() - 2 - PAGE_TOP;
    return n > 1 ? n : 1;
}

/* Visual group gaps in the sidebar when the screen is tall enough (12 categories
 * + 5 gaps = 17 rows); compact without gaps on shorter screens. */
static int sidebar_has_gap_before(int c)
{
    return c == CAT_NETWORK || c == CAT_COMPUTE || c == CAT_APPEARANCE ||
           c == CAT_USERS || c == CAT_SOFTWARE;
}

static int settings_category_at(int item)
{
    if (settings_ui.sidebar_count == NCATS) return item >= 0 && item < NCATS ? item : -1;
    for (int c = 0; c < NCATS; c++) {
        if (sidebar_has_gap_before(c) && item-- == 0) return -1;
        if (item-- == 0) return c;
    }
    return -1;
}

static int entry_is_title(int i, void *arg)
{
    (void)arg;
    return entries[i].idx < 0;
}

/* The rows where Enter opens a sub-screen or prompt (on the other rows,
 * Enter and Space change the setting in place, like Right). */
static void current_hostname(char *out, size_t size)
{
    char line[128];
    FILE *f = fopen("/etc/hostname", "re");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            char *h = strchr(line, '#');
            if (h) *h = '\0';
            char *s = line + strspn(line, " \t\r\n");
            size_t len = strcspn(s, " \t\r\n");
            if (len > 0) {
                snprintf(out, size, "%.*s", (int)len, s);
                fclose(f);
                return;
            }
        }
        fclose(f);
    }
    if (gethostname(out, size) < 0 || !out[0]) base_copy_z(out, size, "locachy");
    out[size - 1] = '\0';
}

static int valid_hostname(const char *text)
{
    size_t len = strlen(text);
    if (!len || len > 63 || !isalnum((unsigned char)text[0]) || !isalnum((unsigned char)text[len - 1])) return 0;
    for (size_t i = 1; i + 1 < len; i++) if (!isalnum((unsigned char)text[i]) && text[i] != '-') return 0;
    return 1;
}

static void change_hostname(void)
{
    char text[68] = "", hline[80];
    current_hostname(text, sizeof text);
    if (!prompt_validated(_("Hostname (letters, digits, hyphens): "), text, sizeof text, 0, NULL,
                          _("Hostname unchanged."), valid_hostname, _("Invalid hostname: use 1-63 letters, digits or hyphens."))) return;
    snprintf(hline, sizeof hline, "%s\n", text);
    const char *failed = conf_write_atomic("/etc/hostname", hline, strlen(hline), 0644) < 0 ? "/etc/hostname" : NULL;
    if (!failed) {
        char new_line[192], *htext = NULL;
        size_t text_len = 0;
        snprintf(new_line, sizeof new_line, "127.0.1.1\t%s.localdomain %s\n", text, text);
        if (rewrite_filtered_lines("/etc/hosts", "127.0.0.1\tlocalhost\n::1\t\tlocalhost\n", new_line, 1,
                                   (const char *const[]){ "127.0.1.1" }, 1, NULL, NULL, &htext, &text_len) < 0 ||
            conf_write_atomic("/etc/hosts", htext, text_len, 0644) < 0) failed = "/etc/hosts";
        free(htext);
    }
    if (failed) { noticef(_("Cannot write %s."), failed); return; }
    sethostname(text, strlen(text));
    base_copy_z(hostname_text, sizeof hostname_text, text);
    kill(1, SIGHUP);
    noticef(_("Hostname set to %s."), text);
}

/* As locachy-pkg takes them: a git URL (https://, ssh:// or git@) with no
 * space, quote, backslash, $ or `; a plain branch name, never an option. */
static int valid_update_repo(const char *s)
{
    return !strcmp(s, "off") || ((strncmp(s, "https://", 8) == 0 || strncmp(s, "ssh://", 6) == 0 || strncmp(s, "git@", 4) == 0) &&
           strpbrk(s, " \t\"\\$`") == NULL);
}

static int valid_update_branch(const char *s)
{
    size_t len = strlen(s);
    if (len == 0 || len > 128 || !isalnum((unsigned char)s[0]) || strstr(s, "..") || strstr(s, "//") ||
        s[len - 1] == '/' || s[len - 1] == '.' || (len >= 5 && strcmp(s + len - 5, ".lock") == 0)) {
        return 0;
    }
    return strspn(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._/-") == len;
}

/* A source the packages program follows: LOCachy's own, or the app
 * presets'; rc.conf's repo_key ("off": none) and branch_key (none: main). */
struct source_setting {
    const char *repo_key, *branch_key, *default_repo;
    char *repo, *branch;
    size_t repo_size, branch_size;
    const char *repo_prompt, *repo_unchanged, *off, *from;
    const char *branch_prompt, *branch_unchanged, *follows;
};
/* TRANSLATORS: packages is the program's name, c the c key; keep them. */
static const struct source_setting update_source = {
    "update_repo", "update_branch", DEFAULT_UPDATE_REPO, update_repo, update_branch, sizeof update_repo,
    sizeof update_branch, N_("Update repository (git URL, or off): "), N_("Update repository unchanged."),
    N_("Source updates off."), N_("Source updates from %.120s: c in packages checks it."), N_("Branch to follow: "),
    N_("Update branch unchanged."), N_("Following branch %.100s: c in packages checks it."),
};
/* TRANSLATORS: packages is the program's name, c the c key; keep them. */
static const struct source_setting apps_source = {
    "apps_repo", "apps_branch", DEFAULT_APPS_REPO, apps_repo, apps_branch, sizeof apps_repo, sizeof apps_branch,
    N_("App presets repository (git URL, or off): "), N_("App presets repository unchanged."),
    N_("App preset updates off."), N_("App presets from %.120s: c in packages checks it."),
    N_("App presets branch to follow: "), N_("App presets branch unchanged."),
    N_("App presets follow branch %.100s: c in packages checks it."),
};

static void change_source_field(const struct source_setting *src, int is_branch)
{
    char text[256];
    const char *cur = is_branch ? src->branch : src->repo;
    snprintf(text, is_branch ? 128 : sizeof text, "%s", cur[0] ? cur : (is_branch ? "main" : src->default_repo));
    if (!prompt_validated(_(is_branch ? src->branch_prompt : src->repo_prompt), text, is_branch ? 128 : sizeof text,
                          0, NULL, _(is_branch ? src->branch_unchanged : src->repo_unchanged),
                          is_branch ? valid_update_branch : valid_update_repo, is_branch
                          ? _("Not a branch name: letters, digits, . _ / - (from a letter or digit).")
                          : _("Not an https://, ssh:// or git@ URL (or off)."))) return;
    int clear_branch = is_branch && strcmp(text, "main") == 0;
    if (rc_save_notice(is_branch ? src->branch_key : src->repo_key, clear_branch ? NULL : text) < 0) return;
    snprintf(is_branch ? src->branch : src->repo, is_branch ? src->branch_size : src->repo_size, "%s",
             clear_branch ? "" : text);
    if (!is_branch && strcmp(text, "off") == 0) set_notice(_(src->off));
    else noticef(_(is_branch ? src->follows : src->from), text);
}

static void apps_catalog_summary(char *out, size_t size)
{
    char origin[32] = "", commit[48] = "";
    struct conf_field f[] = {
        { "origin", origin, sizeof origin, 0 }, { "commit", commit, sizeof commit, 0 },
    };
    if (conf_read_fields(APPS_CATALOG_INFO, f, sizeof f / sizeof *f) < 0) { snprintf(out, size, "%s", _("none")); return; }
    if (strcmp(origin, "bootstrap") == 0) snprintf(out, size, "%s", _("from the system, not yet from the apps repository"));
    else if (strcmp(origin, "medium") == 0) snprintf(out, size, _("%.7s from the installation medium"), commit[0] ? commit : "?");
    else snprintf(out, size, _("%.7s from the apps repository"), commit[0] ? commit : "?");
}

static int boot_job;
static void make_boot_image(void)
{
    if (submit_job("boot", NULL, &boot_job, _("Could not make the boot image: %s"), NULL) < 0) return;
    set_notice(_("Making the boot image (locachy-boot)..."));
}

static const char lock_high_unlock[] = N_("High threat level: only the password unlocks. Set the threat level to low "
                                          "first.");

static int tpm_high_refused(void)
{
    if (lock_high)
        set_notice(_("TPM disk auto-unlock is off at high threat level: the disk asks for "
                     "its passphrase at power-on."));
    return lock_high;
}

static void duress_set_row(void)
{
    if (access(LOCACHY_DURESS, X_OK) != 0) { noticef(_("%s is not installed."), "locachy-duress"); return; }
    if (duress_on && (security_job || boot_job)) {
        set_notice(security_job ? _("A security change is still being applied.") :
            _("The boot image is still being made."));
        return;
    }
    int st = run_in_term_tool(NULL, LOCACHY_DURESS " set", NULL, NULL, NULL);
    load_duress_status();
    if (st != 0) noticef(_("%s did not finish."), "locachy-duress set");
    else if (duress_on) {
        make_boot_image();
        if (boot_job) set_notice(_("Duress password set. Making the boot image (it carries the password)..."));
    } else set_notice(_("Duress password set: switch Duress wipes the disk on to arm it."));
}

static void duress_clear_row(void)
{
    /* TRANSLATORS: Delete is the Delete key; keep it. */
    if (!repeat_confirm(REP_DURESS_CLEAR, "duress-clear", NULL,
                        _("Delete again: remove the duress password (duress goes off)."))) return;
    security_submit(NULL, NULL, NULL, _("Duress password removed; duress is off."));
}

static void load_drm_cards(void)
{
    ndrm_cards = screen_list_cards(drm_cards, (int)(sizeof drm_cards / sizeof drm_cards[0]));
    if (ndrm_cards < 0) ndrm_cards = 0;
}

static int drm_card_match_index(const char *selector)
{
    if (!selector || !selector[0] || strcmp(selector, "auto") == 0) return -1;
    for (int i = 0; i < ndrm_cards; i++)
        if (!strcmp(selector, drm_cards[i].name) ||
            (drm_cards[i].driver[0] && !strcmp(selector, drm_cards[i].driver)) ||
            (drm_cards[i].pci[0] && !strcmp(selector, drm_cards[i].pci))) return i;
    return -2;
}

static void drm_card_label(const char *selector, char *out, size_t size)
{
    if (!selector || !selector[0] || strcmp(selector, "auto") == 0) { base_copy_z(out, size, _("auto")); return; }
    int idx = drm_card_match_index(selector);
    if (idx < 0) { snprintf(out, size, "%.63s", selector); return; }
    if (!strcmp(selector, drm_cards[idx].name) && drm_cards[idx].driver[0])
        snprintf(out, size, "%.16s (%.32s)", drm_cards[idx].name, drm_cards[idx].driver);
    else if (strcmp(selector, drm_cards[idx].name) != 0)
        snprintf(out, size, "%.63s (%.16s)", selector, drm_cards[idx].name);
    else snprintf(out, size, "%.16s", drm_cards[idx].name);
}

static int submit_tb_sync(void)
{
    return submit_job("tb-sync", NULL, &tb_sync_job, _("Saved, but could not refresh Thunderbolt filter: %s"), NULL) == 0;
}

static void load_paired_peers(void)
{
    char buf[8192], *cur = buf, *f[2];
    paired_peers_count = -1;
    if (access(LOCACHY_PAIR, X_OK) != 0) return;
    char *const argv[] = { LOCACHY_PAIR, "list", "--machine", NULL };
    command_output(argv, buf, sizeof buf);
    int count = 0;
    while (base_tsv_next(&cur, f, 2) >= 2) count++;
    paired_peers_count = count;
}

static void manage_paired_devices(void)
{
    run_term_spec(&(const struct term_tool){ .check = LOCACHY_PAIR, .name = "locachy-pair", .refresh = load_paired_peers,
        .script = "/usr/bin/sudo " LOCACHY_PAIR " list",
        .words = "Pair: sudo " LOCACHY_PAIR " add --name NAME   Revoke: sudo " LOCACHY_PAIR " revoke NAME",
        .ok = N_("Paired devices closed."), .fail = N_("Paired devices did not finish.") });
}

static int ssh_admin_run(char *const argv[], const char *stdin_text, char *out, size_t out_size);
#ifndef SETTINGS_SSH_ADMIN
#define SETTINGS_SSH_ADMIN
static int ssh_admin_run(char *const argv[], const char *stdin_text, char *out, size_t out_size)
{
    return settings_capture(argv, stdin_text, out, out_size, out, out_size, 5000, 1);
}
#endif

/* The SSH row: 0 off, 1 Tailscale only, 2 Tailscale and the LAN. */
static int ssh_mode_value(void)
{
    return !ssh_service_on ? 0 : ssh_listen_lan ? 2 : 1;
}

static void ssh_reload_service(void)
{
    if (access(SSH_ADMIN_CMD, X_OK) != 0) return;
    char *const argv[] = { SSH_ADMIN_CMD, "--reload", NULL }, out[256];
    ssh_admin_run(argv, NULL, out, sizeof out);
}

/* Unified loader for authorized (pending == 0) and pending (pending != 0) SSH keys. */
static int ssh_load_keys(const char *user, int pending)
{
    struct ssh_key_entry *dst = pending ? ssh_pending : ssh_keys;
    int *cnt = pending ? &nssh_pending : &nssh_keys;
    *cnt = 0;
    if (!user) user = user_name();
    if (!user || access(SSH_ADMIN_CMD, X_OK) != 0) return -1;
    char buf[16384], *cur = buf, *f[5];
    char *const argv[] = { SSH_ADMIN_CMD, pending ? "--keys-pending" : "--keys-list", (char *)user, NULL };
    if (ssh_admin_run(argv, NULL, buf, sizeof buf) != 0) return -1;
    for (int n; *cnt < MAX_SSH_KEYS && (n = base_tsv_next(&cur, f, 5)) > 0;) {
        char *end = NULL;
        long idx = n >= (pending ? 5 : 3) ? strtol(f[0], &end, 10) : 0;
        if (!end || end == f[0] || *end || idx < 1 || (pending && !f[4][0])) continue;
        struct ssh_key_entry *e = &dst[(*cnt)++];
        e->index = (int)idx;
        base_copy_z(e->type, sizeof e->type, f[1]);
        base_copy_z(e->fingerprint, sizeof e->fingerprint, f[2]);
        base_copy_z(e->comment, sizeof e->comment, n > 3 ? f[3] : "");
        base_copy_z(e->line, sizeof e->line, pending && n > 4 ? f[4] : "");
    }
    return 0;
}

static void load_ssh_host_fp(void)
{
    ssh_host_fp[0] = '\0';
    ssh_host_fp_loaded = 1;
    if (access(SSH_ADMIN_CMD, X_OK) != 0) return;
    char buf[256];
    char *const argv[] = { SSH_ADMIN_CMD, "--host-key-fingerprint", NULL };
    if (ssh_admin_run(argv, NULL, buf, sizeof buf) == 0 && strncmp(buf, "SHA256:", 7) == 0) {
        buf[strcspn(buf, " \t\r\n")] = '\0';
        base_copy_z(ssh_host_fp, sizeof ssh_host_fp, buf);
    }
}

static int valid_tcp_port(const char *text)
{
    char *end;
    long port = strtol(text, &end, 10);
    return end != text && !*end && port >= 1 && port <= 65535;
}

static void ssh_edit_port_row(void)
{
    char text[16];
    snprintf(text, sizeof text, "%d", ssh_port);
    if (!prompt_validated(_("sshd port (1-65535): "), text, sizeof text, 1, NULL, _("sshd port unchanged."),
                          valid_tcp_port, _("Invalid sshd port: %.32s (use 1-65535)."))) return;
    if (strspn(text, "0123456789") != strlen(text)) { noticef(_("Invalid sshd port: %.32s (use 1-65535)."), text); return; }
    int port = atoi(text);
    if (rc_save_int("ssh_port", (int)port) < 0) return;
    ssh_port = (int)port;
    ssh_reload_service();
    noticef(_("sshd port set to %d."), ssh_port);
}

static void ssh_regen_host_key_row(void)
{
    if (access(SSH_ADMIN_CMD, X_OK) != 0) {
        repeat_reset();
        noticef(_("%s is not installed."), "tailnet-ssh-client");
        return;
    }
    /* TRANSLATORS: Enter is the Enter key; keep it. */
    if (!repeat_confirm(REP_SSH_HOSTKEY, "ssh-hostkey", NULL,
                        _("Enter again: regenerate sshd host key (clients must remove the old known_hosts entry).")))
        return;
    char out[256];
    char *const argv[] = { SSH_ADMIN_CMD, "--host-key-regen", NULL };
    if (ssh_admin_run(argv, NULL, out, sizeof out) != 0) {
        const char *last = strrchr(out, '\n'), *msg = last ? last + 1 : out;
        noticef(_("Cannot regenerate sshd host key: %.120s"), msg[0] ? msg : _("command failed"));
        return;
    }
    out[strcspn(out, " \t\r\n")] = '\0';
    if (strncmp(out, "SHA256:", 7) == 0) { base_copy_z(ssh_host_fp, sizeof ssh_host_fp, out); ssh_host_fp_loaded = 1; }
    else load_ssh_host_fp();
    noticef(_("sshd host key regenerated (%.48s); update clients' known_hosts."),
        ssh_host_fp[0] ? ssh_host_fp : _("done"));
}

static int ssh_keys_admin(char *const argv[], const char *stdin_text, const char *failed, const char *fallback,
                          const char *done)
{
    char out[256];
    if (ssh_admin_run(argv, stdin_text, out, sizeof out) != 0) {
        const char *last = strrchr(out, '\n'), *msg = last ? last + 1 : out;
        noticef(failed, msg[0] ? msg : fallback);
        return -1;
    }
    out[strcspn(out, " \t\r\n")] = '\0';
    ssh_load_keys(NULL, 0);
    if (strstr(done, "%")) noticef(done, out[0] ? out : _("ok"));
    else set_notice(done);
    return 0;
}

static int ssh_add_key_line(const char *user, const char *key_line)
{
    char payload[4096];
    if (!user || !key_line || !key_line[0]) return -1;
    snprintf(payload, sizeof payload, "%.4094s\n", key_line);
    char *const argv[] = { SSH_ADMIN_CMD, "--keys-add", (char *)user, NULL };
    return ssh_keys_admin(argv, payload, _("Cannot add SSH public key: %.120s"), _("invalid key"),
                          _("Added SSH public key (%.48s)."));
}

static void ssh_comment_host(const char *comment, char *out, size_t size)
{
    out[0] = '\0';
    if (!comment || !comment[0]) return;
    const char *at = strrchr(comment, '@'), *h = at ? at + 1 : comment;
    size_t n = strcspn(h, " .\t");
    if (n) snprintf(out, size, "%.*s", (int)n, h);
}

struct ssh_keys_ctx {
    const char *user;
    int pending;
    struct ui_repeat del_rep;
};

static int ssh_keys_format(int idx, char *buf, size_t size, void *arg)
{
    const struct ssh_keys_ctx *c = arg;
    if (c->pending) {
        const struct ssh_key_entry *e = &ssh_pending[idx];
        char host[64];
        ssh_comment_host(e->comment, host, sizeof host);
        snprintf(buf, size, "%3d. %-24.24s  %-14.14s  %.60s",
                 e->index, host[0] ? host : _("(no comment)"), e->type, e->fingerprint);
        return 0;
    }
    static const char *const act_labels[4] = {
        N_("[ Receive from another computer (one-time link) ]"),
        N_("[ Approve pending keys from ~/.ssh ]"),
        N_("[ Import public key file ]"),
        N_("[ + Add public key ]"),
    };
    if (idx < 4) { snprintf(buf, size, "%s", _(act_labels[idx])); return THEME_ACCENT_TEXT; }
    if (nssh_keys == 0) { snprintf(buf, size, "%s", _("No authorized public keys yet.")); return THEME_DIM; }
    const struct ssh_key_entry *e = &ssh_keys[idx - 4];
    if (e->comment[0]) snprintf(buf, size, "%2d. %-16.16s  %.50s  %.80s", e->index, e->type, e->fingerprint, e->comment);
    else snprintf(buf, size, "%2d. %-16.16s  %.50s", e->index, e->type, e->fingerprint);
    return 0;
}

static void ssh_receive_key_modal(const char *user);
static void ssh_paste_key_action(const char *user)
{
    char key_text[2048] = "";
    if (!prompt(_("Paste SSH public key (ssh-ed25519 / ssh-rsa ...): "), key_text, sizeof key_text) || !key_text[0]) {
        if (!close_due()) set_notice(_("No key added."));
        return;
    }
    ssh_add_key_line(user, key_text);
}

static int ssh_keys_act(int idx, int key, int dir, void *arg);

static int ssh_keys_rebuild(struct ui_field *out, int max, void *arg)
{
    const struct ssh_keys_ctx *c = arg;
    if (c->pending && nssh_pending == 0) {
        out[0] = (struct ui_field){ .kind = UI_FIELD_STATIC, .empty_hint = _("No pending keys in ~/.ssh/authorized_keys.") };
        return 1;
    }
    int n = c->pending ? nssh_pending : 4 + (nssh_keys > 0 ? nssh_keys : 1);
    if (n > max) n = max;
    for (int i = 0; i < n; i++) out[i] = (struct ui_field){ .kind = UI_FIELD_ACTION, .format = ssh_keys_format, .on_act = ssh_keys_act };
    return n;
}

static int ssh_keys_act(int idx, int key, int dir, void *arg)
{
    struct ssh_keys_ctx *c = arg;
    (void)dir;
    if (key != '\n') return 0;
    if (c->pending) {
        if (idx < 0 || idx >= nssh_pending) return 0;
        if (ssh_add_key_line(c->user, ssh_pending[idx].line) == 0) ssh_load_keys(c->user, 1);
        return 1;
    }
    if (idx >= 4) return 0;
    ui_repeat_clear(&c->del_rep);
    if (idx == 0) ssh_receive_key_modal(c->user);
    else if (idx == 1) {
        if (ssh_load_keys(c->user, 1) != 0) { set_notice(_("Cannot read pending keys from ~/.ssh/authorized_keys.")); return 1; }
        notice[0] = '\0';
        struct ssh_keys_ctx pctx = { .user = c->user, .pending = 1 };
        struct ui_form f = {
            .bar_title = _("Pending keys (approve)"),
            .info = {
                _("Host comes from each key's own comment (written by its owner) and is not verified."),
                _("On that host, compare the fingerprint: ssh-keygen -lf ~/.ssh/id_ed25519.pub"),
                _("  #  Host (from comment)        Type            Fingerprint"),
            },
            .footer = _("Enter: approve selected key   Esc: back"),
            .show_back = 1, .notice = notice, .notice_size = sizeof notice,
            .rebuild = ssh_keys_rebuild, .on_help = pick_wrap_help, .arg = &pctx,
        };
        if (ui_form_run(&f) == UI_FORM_QUIT) closing = 1;
    } else if (idx == 2) {
        char key_path[512] = "";
        if (!prompt(_("Path to SSH public key file (e.g. /home/user/.ssh/id_ed25519.pub): "), key_path, sizeof key_path)) {
            if (!close_due()) set_notice(_("No key imported."));
        } else if (key_path[0] != '/') set_notice(_("Enter an absolute path to a public key file."));
        else ssh_keys_admin((char *const[]){ SSH_ADMIN_CMD, "--keys-add", (char *)c->user, key_path, NULL }, NULL,
                            _("Cannot import SSH public key: %.120s"), _("command failed"), _("Imported SSH public key (%.48s)."));
    } else ssh_paste_key_action(c->user);
    return close_due() ? UI_FORM_QUIT : 1;
}

struct ssh_recv_state {
    size_t parsed;
    int ready, got_key, timeout_secs;
    double ready_at;
    char host[128], login[128], url[256], peer_ip[96], ktype[48], kfp[96], kcomment[128], kline[2048], err_msg[160];
};

static int update_ssh_capture(struct captured_modal *m, int ended, void *arg)
{
    struct ssh_recv_state *s = arg;
    char *buf = m->output;
    size_t *parsed = &s->parsed;
    for (;;) {
        char *ln = buf + *parsed, *nl = strchr(ln, '\n');
        if (!nl) { if (!ended || *parsed >= m->len) break; *parsed = m->len; }
        else { *nl = '\0'; *parsed = (size_t)(nl - buf) + 1; }
        if (!ln[0]) continue;
        char *f[6] = { 0 };
        int n = base_split_tsv(ln, f, 6);
        if (n >= 2 && !strcmp(f[0], "HOST")) {
            base_copy_z(s->host, sizeof s->host, f[1]);
            base_copy_z(s->login, sizeof s->login, n > 2 ? f[2] : "");
        } else if (n >= 3 && !strcmp(f[0], "READY") && f[1][0]) {
            base_copy_z(s->url, sizeof s->url, f[1]);
            if (atoi(f[2]) > 0) s->timeout_secs = atoi(f[2]);
            s->ready = 1; s->ready_at = base_monotonic();
        } else if (n >= 6 && !strcmp(f[0], "KEY") && f[5][0]) {
            base_copy_z(s->peer_ip, sizeof s->peer_ip, f[1]); base_copy_z(s->ktype, sizeof s->ktype, f[2]);
            base_copy_z(s->kfp, sizeof s->kfp, f[3]); base_copy_z(s->kcomment, sizeof s->kcomment, f[4]);
            base_copy_z(s->kline, sizeof s->kline, f[5]); s->got_key = 1;
        } else if (n >= 1) base_copy_z(s->err_msg, sizeof s->err_msg, f[0]);
    }
    if (s->got_key || ended) return 1;
    char line[320];
    screen_fill(0, 0, screen_cols(), screen_rows(), BG);
    screen_bar(_("Receive SSH public key"), NULL);
    ui_hits_clear();
    if (s->ready) {
        int rem = s->timeout_secs - (int)(base_monotonic() - s->ready_at);
        screen_text(4, 4, _("Run this command on the other computer to send its public key:"), FG, BG);
        snprintf(line, sizeof line, "curl -T ~/.ssh/id_ed25519.pub %s", s->url);
        screen_text(4, 6, line, ACCENT_TEXT, BG);
        snprintf(line, sizeof line, _("Waiting for key upload (%d s left)..."), rem < 0 ? 0 : rem);
        screen_text(4, 8, line, DIM, BG);
    } else screen_text(4, 4, _("Starting one-time receiver..."), FG, BG);
    screen_text(2, screen_rows() - 3, _("Esc: cancel"), ACCENT_TEXT, BG);
    settings_back_button(screen_rows() - 2);
    screen_flush();
    return 0;
}

static void ssh_receive_key_modal(const char *user)
{
    char *const argv[] = { SSH_ADMIN_CMD, "--receive-key", (char *)user, "--timeout", "120", NULL };
    struct ssh_recv_state st = { .timeout_secs = 120 };
    struct captured_modal m = { .path = SSH_ADMIN_CMD, .argv = argv, .list_keys = 1,
        .update = update_ssh_capture, .arg = &st };
    if (run_captured_modal(&m) < 0) { set_notice(_("Cannot start SSH key receiver.")); return; }
    if (m.cancelled || !st.got_key) {
        int code = m.cancelled ? 130 : (WIFEXITED(m.status) ? WEXITSTATUS(m.status) : -1);
        if (code == 124) set_notice(_("SSH key receive timed out; no key added."));
        else if (code == 130) set_notice(_("SSH key receive cancelled; no key added."));
        else noticef(_("SSH key receive failed: %.120s"), st.err_msg[0] ? st.err_msg : _("command failed"));
        return;
    }

    char body[1024], claimed[64];
    size_t off = (size_t)(st.host[0] && st.login[0]
        ? snprintf(body, sizeof body, _("Sent from:   %s  (Tailscale device of %s)\n"), st.host, st.login)
        : st.host[0]
        ? snprintf(body, sizeof body, _("Sent from:   %s  (Tailscale device)\n"), st.host)
        : snprintf(body, sizeof body, "%s\n", _("Sent from:   unknown (not a Tailscale address, or Tailscale has no record of it)")));
    off += (size_t)snprintf(body + off, sizeof body - off, _("Peer IP:     %s\nKey type:    %s\nFingerprint: %s\n"),
                            st.peer_ip, st.ktype, st.kfp);
    if (st.kcomment[0]) off += (size_t)snprintf(body + off, sizeof body - off, _("Comment:     %s\n"), st.kcomment);
    ssh_comment_host(st.kcomment, claimed, sizeof claimed);
    if (st.host[0] && claimed[0]) {
        const char *a = claimed, *b = st.host;
        int same = 1;
        for (;;) {
            while (*a && !isalnum((unsigned char)*a)) a++;
            while (*b && !isalnum((unsigned char)*b)) b++;
            if (!*a || !*b) { same = !*a && !*b; break; }
            if (tolower((unsigned char)*a++) != tolower((unsigned char)*b++)) { same = 0; break; }
        }
        if (!same)
            snprintf(body + off, sizeof body - off,
                     _("\nThe key comment names %s, but Tailscale says %s: check before approving."), claimed, st.host);
    }
    const char *btns[2] = { _("Approve and add key"), _("Reject") };
    int r = ui_ask_buttons_run(&(struct ui_buttons){
        .bar_title = _("Confirm received SSH public key"), .title = _("Verify this key before approving:"),
        .text = body, .buttons = btns, .n = 2, .def = 0, .cancel = 1, .on_help = pick_wrap_help,
    });
    if (r == UI_FORM_QUIT) closing = 1;
    if (r == 0) ssh_add_key_line(user, st.kline);
    else set_notice(_("Received SSH public key rejected."));
}

static int ssh_auth_key(int key, int mods, int sel, void *arg)
{
    struct ssh_keys_ctx *c = arg;
    int act = key_list_action(key, mods);
    if (act == ACT_DELETE || act == ACT_DELETE_PERMANENT || key == K_DEL) {
        if (sel < 4 || nssh_keys == 0) set_notice(_("Select a key below to remove it."));
        else {
            char id[16];
            snprintf(id, sizeof id, "%d", ssh_keys[sel - 4].index);
            if (ui_confirm_repeat(&c->del_rep, 1, id, ssh_keys[sel - 4].fingerprint) != 1)
                noticef(_("Delete again: remove key #%d (%.48s)."), ssh_keys[sel - 4].index, ssh_keys[sel - 4].fingerprint);
            else ssh_keys_admin((char *const[]){ SSH_ADMIN_CMD, "--keys-remove", (char *)c->user, id, NULL }, NULL,
                                _("Cannot remove SSH public key: %.120s"), _("command failed"), _("SSH public key removed."));
        }
        return 1;
    }
    ui_repeat_clear(&c->del_rep);
    if (key == 'a' || key == 'A') { ssh_paste_key_action(c->user); return close_due() ? UI_FORM_QUIT : 1; }
    return 0;
}

static void manage_ssh_authorized_keys(void)
{
    const char *user = user_name();
    if (!user) { set_notice(_("No regular local user (uid 1000) found.")); return; }
    if (access(SSH_ADMIN_CMD, X_OK) != 0) { noticef(_("%s is not installed."), "tailnet-ssh-client"); return; }
    ssh_load_keys(NULL, 0);
    char title[128];
    snprintf(title, sizeof title, _("sshd AuthorizedKeys (%.40s)"), user);
    notice[0] = '\0';
    struct ssh_keys_ctx ctx = { .user = user };
    struct ui_form f = {
        .bar_title = title,
        .footer = _("Enter: run action   a: paste key   Delete: remove selected   Esc: back"),
        .show_back = 1, .notice = notice, .notice_size = sizeof notice,
        .rebuild = ssh_keys_rebuild, .on_key = ssh_auth_key, .on_help = pick_wrap_help, .arg = &ctx,
    };
    int r = ui_form_run(&f);
    if (r == UI_FORM_QUIT) closing = 1;
    ui_repeat_clear(&ctx.del_rep);
    if (r != UI_FORM_QUIT) noticef(P_("sshd AuthorizedKeys: %d key.",
                    "sshd AuthorizedKeys: %d keys.", nssh_keys), nssh_keys);
}

static void winmaint_load_targets(void);

static int winmaint_can_run(int need_created, int rep_action, const char *ask_msg)
{
    if (job_waiting(&winmaint_job)) { repeat_reset(); return 0; }
    if (need_created) {
        winmaint_load_targets();
        if (!winmaint_created) { repeat_reset(); set_notice(_("Maintenance Windows is not created yet.")); return 0; }
    }
    if (!rep_action) { repeat_reset(); return 1; }
    if (ask_msg) return repeat_confirm(rep_action, "winmaint", NULL, ask_msg);
    if (settings_repeat.action != rep_action) repeat_reset();
    return 1;
}

static void winmaint_status_row(void)
{
    if (!winmaint_can_run(0, REP_WINMAINT_RECLAIM, NULL)) return;
    winmaint_load_targets();
    if (!winmaint_created && winmaint_shrink_armed && !winmaint_unfinalized_disk[0]) {
        if (!winmaint_can_run(0, REP_WINMAINT_RECLAIM, _("Enter again: cancel the armed offline shrink plan."))) return;
        if (submit_job("winmaint-reclaim", NULL, &winmaint_job, _("Could not cancel the shrink plan: %s"), NULL) == 0) set_notice(_("Cancelling the armed shrink plan..."));
        return;
    }
    if (!winmaint_created) {
        repeat_reset();
        char sz[16], ok[128];
        snprintf(sz, sizeof sz, "%d", winmaint_size_gib);
        const char *disk = winmaint_unfinalized_disk[0] ? winmaint_unfinalized_disk : winmaint_disk_cfg;
        const char *args[] = { "--size-gib", sz, "--disk", disk, NULL };
        if (!disk[0]) args[2] = NULL;
        if (winmaint_unfinalized_disk[0])
            snprintf(ok, sizeof ok, _("Finishing Maintenance Windows setup on %.40s..."), winmaint_unfinalized_disk);
        else
            snprintf(ok, sizeof ok, _("Creating Maintenance Windows partition (%d GiB)..."), winmaint_size_gib);
        if (submit_job("winmaint-create", args, &winmaint_job, _("Could not create Maintenance Windows: %s"), NULL) == 0) set_notice(ok);
        return;
    }
    if (!winmaint_can_run(0, REP_WINMAINT_RECLAIM, _("Enter again: reclaim the Windows partition (the second Enter removes it)"))) return;
    if (submit_job("winmaint-reclaim", NULL, &winmaint_job, _("Could not reclaim Maintenance Windows: %s"), NULL) == 0) set_notice(_("Reclaiming Maintenance Windows partition..."));
}

static void winmaint_boot_once_row(void)
{
    if (!winmaint_can_run(1, REP_WINMAINT_BOOT_ONCE, _("Enter again: arm one-shot bare-metal Windows boot (LOCachy stays default)."))) return;
    if (submit_job("winmaint-boot-once", NULL, &winmaint_job, _("Could not arm one-shot Windows boot: %s"), NULL) == 0) set_notice(_("Arming one-shot Windows boot..."));
}

static void winmaint_start_default(int reboot)
{
    int rep = reboot ? REP_WINMAINT_REBOOT : REP_WINMAINT_DEFAULT;
    if (!winmaint_can_run(1, rep, reboot ? _("Enter again: Windows starts first until switched back, and the computer restarts now.") : NULL)) return;
    int on = reboot || !winmaint_windows_first;
    if (!reboot) {
        if (on && !winmaint_can_run(0, rep, _("Enter again: Windows starts first on every restart until switched back (LOCachy stays second)."))) return;
        repeat_reset();
    }
    const char *args[] = { on ? "windows" : "locachy", reboot ? "--reboot" : NULL, NULL };
    if (submit_job("winmaint-boot-default", args, &winmaint_job,
                    reboot ? _("Could not restart into Windows: %s") : _("Could not change which system starts first: %s"), NULL) == 0)
        set_notice(reboot ? _("Restarting into Windows...") : on ? _("Setting Windows to start first...") : _("Setting LOCachy to start first again..."));
}

static void winmaint_default_row(void) { winmaint_start_default(0); }
static void winmaint_reboot_row(void) { winmaint_start_default(1); }

static void winmaint_heal_boot_row(void)
{
    if (winmaint_can_run(0, 0, NULL))
        if (submit_job("winmaint-heal-boot", NULL, &winmaint_job, _("Could not heal UEFI boot order: %s"), NULL) == 0) set_notice(_("Restoring LOCachy first in UEFI boot order..."));
}

#define WINMAINT_APP "winmaint"
static void winmaint_vm_row(void);

static inline void winmaint_check(void) { poll_settings_jobs(&winmaint_job); }

static void winmaint_done(const struct jobs_row *r, const char *log, int st)
{
    (void)r; (void)log;
    if (st > 0) {
        const struct base_label notes[] = {
            { "create", winmaint_created ? N_("Maintenance Windows partition created.") :
                N_("Maintenance Windows shrink plan armed; reboot to finish creation.") },
            { "reclaim", N_("Maintenance Windows partition reclaimed.") },
            { "boot-once", winmaint_windows_first ? N_("Windows already starts first until switched back; nothing was armed.") :
                N_("One-shot Windows boot armed; LOCachy stays default on the following restart.") },
            { "boot-default", winmaint_windows_first ? N_("Windows starts first until switched back; LOCachy stays in the firmware boot menu.") :
                N_("LOCachy starts first again.") },
            { "heal-boot", winmaint_windows_first ? N_("UEFI boot order healed; Windows stays first until switched back.") :
                N_("UEFI boot order healed; LOCachy is first.") },
        };
        set_notice(_(base_label_lookup(notes, sizeof notes / sizeof *notes, winmaint_what, N_("Maintenance Windows job finished."))));
    }
    winmaint_what[0] = '\0';
}

/* NVIDIA GPU: the pre-driver unlock (gpu-unlock, fetched from GitHub by
 * locachy-gpu-unlock) and the machine's power mode run as system jobs that
 * rewrite rc.conf; settings reads it back when they end. */
#ifndef GPU_UNLOCK_DOC
#define GPU_UNLOCK_DOC "/usr/share/doc/gpu-unlock/README.md"
#endif

/* The TSV snapshot owns the advertised IDs; missing saved IDs are display-only. */
static void load_gpu_driver_status(void)
{
    char *save, *branches = NULL, *configured = NULL, *cur = gpu_driver_status, *f[2];
    char *const argv[] = { LOCACHY_NVIDIA, "status", "--tsv", NULL };
    gpu_driver_installed[0] = gpu_driver_ver[0] = gpu_driver_rec[0] = gpu_driver_family[0] = gpu_driver_status[0] = '\0';
    gpu_gsp_disabled = 0; gpu_driver_loaded = 1;
    if (access(LOCACHY_NVIDIA, X_OK) == 0) command_output(argv, gpu_driver_status, sizeof gpu_driver_status);
    size_t len = strlen(gpu_driver_status);
    if (len == sizeof gpu_driver_status - 1 && gpu_driver_status[len - 1] != '\n') {
        char *last = strrchr(gpu_driver_status, '\n');
        *(last ? last : gpu_driver_status) = '\0';
    }
    while (base_tsv_next(&cur, f, 2) == 2) {
        if (!strcmp(f[0], "branches")) branches = f[1];
        else if (!strcmp(f[0], "configured") && gpu_driver_branch_ok(f[1])) configured = f[1];
        else if (!strcmp(f[0], "installed") && ((gpu_driver_branch_ok(f[1]) && strcmp(f[1], "auto")) || !strcmp(f[1], "mixed")))
            base_copy_z(gpu_driver_installed, sizeof gpu_driver_installed, f[1]);
        else if (!strcmp(f[0], "recommended") && gpu_driver_branch_ok(f[1]) && strcmp(f[1], "auto"))
            base_copy_z(gpu_driver_rec, sizeof gpu_driver_rec, f[1]);
        else if (!strcmp(f[0], "gpu_family")) base_copy_z(gpu_driver_family, sizeof gpu_driver_family, f[1]);
        else if (!strcmp(f[0], "dkms_version")) base_copy_z(gpu_driver_ver, sizeof gpu_driver_ver, f[1]);
        else if (!strcmp(f[0], "gsp_disabled")) gpu_gsp_disabled = !strcmp(f[1], "1");
    }
    ngpu_driver_choices = 1;
    for (char *b = branches ? strtok_r(branches, ",", &save) : NULL; b; b = strtok_r(NULL, ",", &save)) {
        if (!gpu_driver_branch_ok(b) || !strcmp(b, "off")) continue;
        int i = 0;
        while (i < ngpu_driver_choices && strcmp(b, gpu_driver_values[i])) i++;
        if (i == ngpu_driver_choices) gpu_driver_values[ngpu_driver_choices++] = b;
    }
    gpu_driver_values[ngpu_driver_choices++] = "off";
    gpu_driver_available_choices = ngpu_driver_choices;
    const char *current = gpu_driver_cfg[0] ? gpu_driver_cfg : configured ? configured :
                          gpu_driver_branch_ok(gpu_driver_installed) ? gpu_driver_installed : "off";
    gpu_driver_default = 0;
    while (gpu_driver_default < ngpu_driver_choices && strcmp(current, gpu_driver_values[gpu_driver_default])) gpu_driver_default++;
    if (gpu_driver_default == ngpu_driver_choices) {
        base_copy_z(gpu_driver_saved, sizeof gpu_driver_saved, current);
        gpu_driver_values[gpu_driver_default] = gpu_driver_saved;
        ngpu_driver_choices++;
    }
    gpu_driver_choice = gpu_driver_default;
}

static const char *gpu_driver_label(void)
{
    const char *branch = gpu_driver_values[gpu_driver_choice];
    return !strcmp(branch, "auto") ? _("Auto (by detected GPU)") : !strcmp(branch, "off") ? _("Off (not installed)") :
           !strcmp(branch, "open") ? _("Open DKMS") : branch;
}

static int gpu_driver_requires_gsp(void)
{
    const char *branch = gpu_driver_values[gpu_driver_default];
    const char *active = gpu_driver_installed;
    if (!active[0] || !strcmp(active, "off")) active = !strcmp(branch, "auto") ? gpu_driver_rec : branch;
    size_t digits = strspn(active, "0123456789");
    return !strcmp(active, "open") || (digits && !strcmp(active + digits, "xx-open"));
}

static void gpu_driver_refresh(void)
{
    gpu_driver_cfg[0] = '\0';
    rc_read(on_rc, NULL);
    load_gpu_driver_status();
}
static void gpu_driver_apply_row(void)
{
    if (job_waiting(&gpu_driver_job)) return;
    const char *branch = gpu_driver_values[gpu_driver_choice];
    if (gpu_driver_choice >= gpu_driver_available_choices) {
        noticef(_("NVIDIA driver branch %s is unavailable. Choose another branch."), branch);
        return;
    }
    const char *args[] = { branch, NULL };
    if (submit_job("gpu-driver-set", args, &gpu_driver_job, _("Could not start NVIDIA driver change: %s"), NULL) < 0) return;
    noticef(!strcmp(branch, "off") ?
        _("Removing NVIDIA DKMS driver and rebuilding boot image...") :
        _("Installing NVIDIA DKMS driver (%s) and rebuilding boot image..."), branch);
}

static void load_gpu_power_status(void)
{
    char buf[8192];
    ngpu_power_choices = 1;
    gpu_power_error[0] = '\0';
    struct json_object *root = status_json(LOCACHY_GPU_POWER, buf, sizeof buf);
    if (root) {
        struct json_object *modes = jobj_arr(root, "modes");
        js_string(root, "error", gpu_power_error, sizeof gpu_power_error);
        for (size_t i = 0, n = modes ? json_object_array_length(modes) : 0; i < n; i++) {
            struct json_object *m = json_object_array_get_idx(modes, i);
            const char *name = jobj_str(m, "name", "");
            size_t nlen = strlen(name);
            if (ngpu_power_choices > GPU_POWER_MAX_MODES || !nlen || nlen > 32 || !islower((unsigned char)name[0]) ||
                strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789_") != nlen || strcmp(name, "auto") == 0) continue;
            struct gpu_power_choice *c = &gpu_power_choices[ngpu_power_choices++];
            base_copy_z(c->name, sizeof c->name, name);
            base_copy_z(c->label, sizeof c->label, jobj_str(m, "label", ""));
        }
        json_object_put(root);
    }
    if (ngpu_power_choices == 1) ngpu_power_choices = 0;
    else { base_copy_z(gpu_power_choices[0].name, sizeof gpu_power_choices[0].name, "auto"); gpu_power_choices[0].label[0] = '\0'; }
}

static void gpu_power_describe(int i, char *out, size_t size)
{
    if (i == 0) base_copy_z(out, size, _("Auto (follow power profile)"));
    else if (gpu_power_choices[i].label[0]) snprintf(out, size, "%s (%s)", gpu_power_choices[i].name, gpu_power_choices[i].label);
    else base_copy_z(out, size, gpu_power_choices[i].name);
}

static int gpu_power_choice_index(const char *name)
{
    for (int i = 0; i < ngpu_power_choices; i++)
        if (strcmp(gpu_power_choices[i].name, name) == 0) return i;
    return -1;
}

static void load_gpu_graphics(void)
{
    char out[256], *cur = out, *f[2];
    command_output((char *const[]){ GPU_GRAPHICS_HELPER, "status", "--tsv", NULL }, out, sizeof out);
    gpu_mux = gpu_dgpu = GPU_UNKNOWN;
    gpu_graphics_reboot = -1;
    while (base_tsv_next(&cur, f, 2) == 2) {
        if (!strcmp(f[0], "mux")) gpu_mux = !strcmp(f[1], "hybrid") ? GPU_FIRST : !strcmp(f[1], "discrete") ? GPU_SECOND : !strcmp(f[1], "unsupported") ? GPU_UNSUPPORTED : gpu_mux;
        else if (!strcmp(f[0], "dgpu")) gpu_dgpu = !strcmp(f[1], "on") ? GPU_FIRST : !strcmp(f[1], "off") ? GPU_SECOND : !strcmp(f[1], "unsupported") ? GPU_UNSUPPORTED : gpu_dgpu;
        else if (!strcmp(f[0], "reboot")) gpu_graphics_reboot = !strcmp(f[1], "0") ? 0 : !strcmp(f[1], "1") ? 1 : gpu_graphics_reboot;
    }
}

static inline void gpu_graphics_check(void) { poll_settings_jobs(&gpu_graphics_job); }

static void gpu_graphics_done(const struct jobs_row *r, const char *log, int st)
{
    (void)r; (void)log;
    if (st > 0) set_notice(gpu_graphics_reboot == 1 ?
            _("Graphics setting saved in firmware. Restart to apply it.") : _("Graphics setting updated."));
}

static void gpu_graphics_action(int idx)
{
    int mux = idx == SR_GPU_MUX;
    load_gpu_graphics();
    int current = mux ? gpu_mux : gpu_dgpu;
    if (gpu_graphics_job || gpu_graphics_reboot != 0 || current < GPU_FIRST) {
        repeat_reset();
        set_notice(gpu_graphics_job ? _("Wait for the current graphics job.") :
            gpu_graphics_reboot == 1 ? _("Restart before changing graphics firmware again.") :
            current == GPU_UNSUPPORTED ? _("This graphics switch is not exposed by this machine's firmware.") :
            _("The current graphics firmware state could not be verified."));
        return;
    }
    int to_second = current == GPU_FIRST;
    const char *id = mux ? "mux" : "dgpu", *snap = to_second ? "2" : "1";
    /* TRANSLATORS: Enter is the Enter key; keep it. */
    const char *msg = mux ? (to_second ? _("Enter again: switch to direct NVIDIA display after restart.") :
                                         _("Enter again: switch to hybrid display after restart.")) :
                            (to_second ? _("Enter again: disable NVIDIA, its display ports and CUDA.") :
                                         _("Enter again: enable the NVIDIA GPU."));
    if (!repeat_confirm(REP_GPU_GRAPHICS, id, snap, msg)) return;
    const char *args[] = { mux ? (to_second ? "discrete" : "hybrid") : (to_second ? "off" : "on"), NULL };
    if (submit_job(mux ? "gpu-graphics-mux" : "gpu-graphics-dgpu", args, &gpu_graphics_job,
                   _("Could not start the graphics change: %s"), NULL) < 0) return;
    set_notice(_("Changing graphics firmware setting..."));
}

static void gpu_unlock_action(void)
{
    const char *kind = "gpu-unlock-set", *value = "off";
    repeat_reset();
    if (job_waiting(&gpu_unlock_job)) return;
    if (!(access(GPU_UNLOCK_DOC, R_OK) == 0)) { kind = "gpu-unlock-install"; value = "all"; }
    else if (strcmp(gpu_unlock_cfg, "off") == 0) value = "all";
    const char *args[] = { value, NULL };
    if (submit_job(kind, args, &gpu_unlock_job, _("Could not start the NVIDIA GPU unlock: %s"), NULL) < 0) return;
    set_notice(!strcmp(kind, "gpu-unlock-install") ?
        _("Fetching gpu-unlock from GitHub and building it; this takes a while...") :
        !strcmp(value, "all") ? _("Turning the NVIDIA GPU unlock on...") : _("Turning the NVIDIA GPU unlock off..."));
}

static void gpu_unlock_remove_row(void)
{
    if (job_waiting(&gpu_unlock_job)) return;
    if (!(access(GPU_UNLOCK_DOC, R_OK) == 0)) { repeat_reset(); set_notice(_("NVIDIA GPU unlock is not installed.")); return; }
    /* TRANSLATORS: Delete is the Delete key; keep it. */
    if (!repeat_confirm(REP_GPU_UNLOCK_REMOVE, "gpu-unlock", NULL,
                        _("Press Delete again to remove gpu-unlock and rebuild the boot image."))) return;
    if (submit_job("gpu-unlock-remove", NULL, &gpu_unlock_job, _("Could not remove NVIDIA GPU unlock: %s"), NULL) < 0) return;
    set_notice(_("Removing NVIDIA GPU unlock and rebuilding the boot image..."));
}

static int storage_disks_from_json(struct json_object *list, const char *size_key,
                                   struct storage_disk *out, int include_in_use)
{
    int count = 0;
    for (size_t i = 0, n = list ? json_object_array_length(list) : 0; i < n && count < MAX_STORAGE_DISKS; i++) {
        struct json_object *o = json_object_array_get_idx(list, i);
        struct storage_disk d = { 0 };
        const struct json_field df[] = {
            { "path", JSON_F_STR, d.path, sizeof d.path, 0 }, { "model", JSON_F_STR, d.model, sizeof d.model, 0 },
            { "in_use", JSON_F_BOOL, &d.in_use, 0, 0 }, { "is_root", JSON_F_BOOL, &d.is_root, 0, 0 },
            { size_key, JSON_F_U64, &d.size, 0, 0 },
        };
        jobj_decode_fields(o, df, sizeof df / sizeof *df);
        if (!strncmp(d.path, "/dev/", 5) && (include_in_use || !d.in_use)) out[count++] = d;
    }
    return count;
}

static void load_storage_status(void)
{
    static char buf[32768];
    nstorage_vols = nstorage_disks = 0;
    struct json_object *root = status_json(LOCACHY_STORAGE, buf, sizeof buf), *arr;
    if (!root) return;
    char cs[40];
    if (js_string(root, "compute_storage", cs, sizeof cs))
        base_copy_z(compute_storage_cfg, sizeof compute_storage_cfg, strcmp(cs, "none") == 0 ? "" : cs);
    if ((arr = jobj_arr(root, "volumes")) != NULL) {
        for (size_t i = 0, n = json_object_array_length(arr); i < n && nstorage_vols < MAX_STORAGE_VOLS; i++) {
            struct json_object *o = json_object_array_get_idx(arr, i), *u = jobj_obj(o, "usage");
            struct storage_vol v = { 0 };
            const struct json_field vf[] = {
                { "name", JSON_F_STR, v.name, sizeof v.name, 0 }, { "fs", JSON_F_STR, v.fs, sizeof v.fs, 0 },
                { "raid", JSON_F_STR, v.raid, sizeof v.raid, 0 }, { "role", JSON_F_STR, v.role, sizeof v.role, 0 },
                { "encrypt", JSON_F_STR, v.encrypt, sizeof v.encrypt, 0 }, { "health", JSON_F_STR, v.health, sizeof v.health, 0 },
                { "auto_mount", JSON_F_BOOL, &v.auto_mount, 0, 0 }, { "mounted", JSON_F_BOOL, &v.mounted, 0, 0 },
            };
            jobj_decode_fields(o, vf, sizeof vf / sizeof *vf);
            const struct json_field usage[] = {
                { "total_bytes", JSON_F_U64, &v.total_bytes, 0, 0 }, { "used_bytes", JSON_F_U64, &v.used_bytes, 0, 0 },
            };
            jobj_decode_fields(u, usage, sizeof usage / sizeof *usage);
            if (v.name[0]) storage_vols[nstorage_vols++] = v;
        }
    }
    nstorage_disks = storage_disks_from_json(jobj_arr(root, "available_disks"), "size", storage_disks, 0);
    json_object_put(root);
}

static void load_compute_status(void);

static inline void storage_check(void) { poll_settings_jobs(&storage_job); }

static void storage_refresh(void) { load_storage_status(); load_compute_status(); }

static void winmaint_disk_text(char *out, size_t size)
{
    if (winmaint_created) { base_copy_z(out, size, winmaint_resolved[0] ? winmaint_resolved : _("the system disk")); return; }
    if (!winmaint_disk_cfg[0]) { base_copy_z(out, size, _("System disk (auto)")); return; }
    for (int i = 0; i < nwinmaint_cands; i++) {
        if (strcmp(winmaint_cands[i].path, winmaint_disk_cfg) == 0) {
            char sz[24];
            text_human_size((long long)winmaint_cands[i].size, sz, sizeof sz);
            snprintf(out, size, "%s (%.40s, %s)", winmaint_disk_cfg, winmaint_cands[i].model, sz);
            return;
        }
    }
    base_copy_z(out, size, winmaint_disk_cfg);
}

static void winmaint_cycle_disk(int dir)
{
    const char *choices[MAX_STORAGE_DISKS + 1] = { "" };
    int n = 1, cur = 0;
    if (winmaint_created) { set_notice(_("The disk is fixed once Maintenance Windows exists.")); return; }
    for (int i = 0; i < nwinmaint_cands; i++)
        if (!winmaint_cands[i].is_root) choices[n++] = winmaint_cands[i].path;
    if (n == 1) {
        winmaint_disk_cfg[0] = '\0';
        set_notice(_("No other internal disk can host Maintenance Windows: the system disk is used."));
        return;
    }
    for (int i = 0; i < n; i++) if (strcmp(choices[i], winmaint_disk_cfg) == 0) { cur = i; break; }
    base_copy_z(winmaint_disk_cfg, sizeof winmaint_disk_cfg, choices[(cur + (dir > 0 ? 1 : n - 1)) % n]);
    char text[160];
    winmaint_disk_text(text, sizeof text);
    noticef(_("Maintenance Windows goes on %s."), text);
}

static void winmaint_load_targets(void)
{
    static char buf[16384];
    nwinmaint_cands = 0;
    winmaint_resolved[0] = winmaint_unfinalized_disk[0] = winmaint_last_shrink_err[0] = '\0';
    winmaint_created = winmaint_created_gib = winmaint_windows_first = winmaint_first_pending = winmaint_first_overridden = 0;
    winmaint_shrink_armed = winmaint_vm_locked = 0;
    winmaint_win_installed = -1;
    winmaint_tools_ready = 1;
    struct json_object *root = status_json(LOCACHY_WINMAINT, buf, sizeof buf);
    if (!root) return;
    char mode[16] = "";
    double g = 0;
    const struct json_field wf[] = {
        { "configured", JSON_F_BOOL, &winmaint_created, 0, 0 }, { "win_c_gib", JSON_F_DOUBLE, &g, 0, 0 },
        { "boot_default", JSON_F_STR, mode, sizeof mode, 0 },
        { "boot_default_pending_reboot", JSON_F_BOOL, &winmaint_first_pending, 0, 0 },
        { "boot_default_overridden", JSON_F_BOOL, &winmaint_first_overridden, 0, 0 },
        { "shrink_plan_armed", JSON_F_BOOL, &winmaint_shrink_armed, 0, 0 },
        { "lock_held", JSON_F_BOOL, &winmaint_vm_locked, 0, 0 },
        { "windows_installed", JSON_F_BOOL, &winmaint_win_installed, 0, 0 },
        { "tools_ready", JSON_F_BOOL, &winmaint_tools_ready, 0, 0 },
        { "resolved_disk", JSON_F_STR, winmaint_resolved, sizeof winmaint_resolved, 0 },
        { "unfinalized_disk", JSON_F_STR, winmaint_unfinalized_disk, sizeof winmaint_unfinalized_disk, 0 },
        { "last_shrink_error", JSON_F_STR, winmaint_last_shrink_err, sizeof winmaint_last_shrink_err, 0 },
    };
    jobj_decode_fields(root, wf, sizeof wf / sizeof *wf);
    if (g > 0 && g <= 1048576) winmaint_created_gib = (int)(g + 0.5);
    winmaint_windows_first = strcmp(mode, "windows") == 0;
    nwinmaint_cands = storage_disks_from_json(jobj_arr(root, "candidate_disks"), "size_bytes", winmaint_cands, 1);
    json_object_put(root);
}

static void storage_cycle_role(int vol_idx, int dir)
{
    static const char *const roles[] = { "shared", "data", "compute" };
    repeat_reset();
    if (vol_idx < 0 || vol_idx >= nstorage_vols || job_waiting(&storage_job)) return;
    const struct storage_vol *v = &storage_vols[vol_idx];
    int cur = 0;
    for (int i = 0; i < 3; i++) if (strcmp(v->role, roles[i]) == 0) { cur = i; break; }
    const char *next = roles[(cur + (dir > 0 ? 1 : 2)) % 3], *args[] = { v->name, next, NULL };
    if (submit_job("storage-set-role", args, &storage_job, _("Could not change volume role: %s"), NULL) < 0) return;
    noticef(_("Setting role of %.32s to %s..."), v->name, next);
}

static void storage_toggle_vol(int vol_idx, int auto_mode)
{
    repeat_reset();
    if (vol_idx < 0 || vol_idx >= nstorage_vols || job_waiting(&storage_job)) return;
    const struct storage_vol *v = &storage_vols[vol_idx];
    const char *args[] = { v->name, auto_mode ? (v->auto_mount ? "off" : "on") : NULL, NULL };
    const char *job = auto_mode ? "storage-set-auto" : (v->mounted ? "storage-umount" : "storage-mount");
    const char *err = auto_mode ? _("Could not change auto-mount for %.32s: %s")
                                : (v->mounted ? _("Could not unmount %.32s: %s") : _("Could not mount %.32s: %s"));
    if (submit_job(job, args, &storage_job, err, v->name) < 0) return;
    noticef(auto_mode
        ? (v->auto_mount ? _("Disabling auto-mount for %.32s...") : _("Enabling auto-mount for %.32s..."))
        : (v->mounted ? _("Unmounting %.32s...") : _("Mounting %.32s...")), v->name);
}

static void storage_remove_row(int vol_idx)
{
    if (vol_idx < 0 || vol_idx >= nstorage_vols || job_waiting(&storage_job)) return;
    const struct storage_vol *v = &storage_vols[vol_idx];
    char ask[160];
    /* TRANSLATORS: Delete is the Delete key; keep it. */
    snprintf(ask, sizeof ask, _("Delete again: detach volume %.32s from LOCachy (disk data is NOT wiped)."), v->name);
    if (!repeat_confirm(REP_STORAGE_REMOVE, v->name, NULL, ask)) return;
    const char *args[] = { v->name, NULL };
    if (submit_job("storage-remove", args, &storage_job, _("Could not detach %.32s: %s"), v->name) < 0) return;
    noticef(_("Detaching volume %.32s from LOCachy..."), v->name);
}

static void storage_manage_disks_row(void)
{
    repeat_reset();
    if (job_waiting(&storage_job)) return;
    if (access(LOCACHY_STORAGE, X_OK) != 0) { noticef(_("%s is not installed."), "locachy-storage"); return; }
    int status = run_in_term_tool(NULL, "/usr/bin/sudo " LOCACHY_STORAGE " status",
        "Attach: sudo " LOCACHY_STORAGE " create --mode attach --name NAME --dev /dev/DEV --role shared\n"
        "Format: sudo " LOCACHY_STORAGE " create --mode format --name NAME --dev /dev/DEV --fs ext4 --role shared "
        "--encrypt luks\n"
        "Array:  sudo " LOCACHY_STORAGE " create --mode array --name NAME --devs /dev/D1,/dev/D2 --raid raid1 "
        "--role shared --encrypt luks", NULL, NULL);
    load_storage_status();
    entries_dirty = 1;
    set_notice(status == 0 ? _("Storage manager closed.") : _("Storage manager did not finish."));
}

/* Step a sorted int table in direction dir, wrapping at [first..last]. */
static int cycle_numeric_choice(double cur, const int *vals, int n, int dir, int start_at_first)
{
    if (n <= 0) return (int)cur;
    if (start_at_first) {
        int i = 0;
        for (int k = 0; k < n; k++) if (vals[k] == cur) { i = k; break; }
        return vals[(i + (dir < 0 ? n - 1 : 1)) % n];
    }
    int i = dir > 0 ? 0 : n - 1;
    while (i >= 0 && i < n && (dir > 0 ? vals[i] <= cur : vals[i] >= cur)) i += dir;
    return vals[(i + n) % n];
}

#include "settings-compute.inc"
#include "settings-vm.inc"

static void storage_cycle_compute(int dir)
{
    repeat_reset();
    if (job_waiting(&storage_job)) return;
    const char *name = compute_storage_name(), *choices[MAX_STORAGE_VOLS + 1] = { "" };
    int n = 1, cur = name[0] ? -1 : 0;
    for (int i = 0; i < nstorage_vols; i++) {
        if (!compute_volume_eligible(&storage_vols[i]) || compute_root_storage(storage_vols[i].name)) continue;
        if (strcmp(name, storage_vols[i].name) == 0) cur = n;
        choices[n++] = storage_vols[i].name;
    }
    if (n == 1 && cur == 0) {
        set_notice(_("No storage volume has role shared or compute; add one or change a volume role first."));
        return;
    }
    const char *target = choices[cur < 0 ? 0 : (cur + (dir > 0 ? 1 : n - 1)) % n];
    const char *args[] = { target[0] ? target : "none", NULL };
    if (submit_job("storage-set-compute", args, &storage_job, _("Could not change compute storage: %s"), NULL) < 0) return;
    if (target[0]) noticef(_("Setting default compute storage to %.32s..."), target);
    else set_notice(_("Clearing default compute storage..."));
}

struct job_messages { const char *what, *ok, *fail_last, *fail_log; };

static void repos_adopt(const struct jobs_row *r, const char *suffix)
{
    (void)suffix;
    base_copy_z(repos_what, sizeof repos_what, !strcmp(r->kind, "repos-set") ? r->args :
                !strcmp(r->kind, "repos-keyring") ? "keyring" : "rank");
}

static void pkg_adopt(const struct jobs_row *r, const char *suffix)
{
    int kernel_job = !strncmp(r->kind, "kernel-", 7);
    base_copy_z(pkg_action, sizeof pkg_action, kernel_job ? "kernel" : suffix);
    if (kernel_job) {
        snprintf(pkg_name, sizeof pkg_name, "%s %.100s", !strcmp(suffix, "select") ? "select" : "headers", r->args);
        pkg_module[0] = '\0';
    } else { base_copy_z(pkg_name, sizeof pkg_name, r->args); pkg_module_guess(); }
}

static void winiso_adopt(const struct jobs_row *r, const char *suffix)
{
    (void)suffix;
    const char *lang = strstr(r->args, "--lang ");
    if (lang) snprintf(winiso_job_lang, sizeof winiso_job_lang, "%.20s", lang + 7);
}

/* Slot identity is the address of its job id. Prefix kinds end in '*'. */
static const struct job_slot_spec {
    int *slot;
    const char *kinds[4];
    const char *wait, *queued;
    void (*refresh)(void);
    void (*on_done)(const struct jobs_row *, const char *, int);
    void (*on_adopt)(const struct jobs_row *, const char *);
    struct job_messages messages;
    const struct job_messages *variants; /* terminated by an entry with no what */
    const char *subject;
    char *what;
    size_t wsize;
    int clear_what, reset_rc, clear_repeat;
    enum static_text_id cache;
} settings_job_slots[] = {
    { &pkg_job, { "kernel-*", "pkg-*" }, .on_done = pkg_done, .on_adopt = pkg_adopt },
    { &repos_job, { "repos-rank", "repos-rank-due", "repos-set", "repos-keyring" }, .refresh = load_repos,
      .on_adopt = repos_adopt, .what = repos_what, .wsize = sizeof repos_what,
      .messages = { .ok = N_("Repositories changed: the next update moves the packages."), .fail_last = "%s",
                    .fail_log = N_("Could not change the repositories; see %s.") },
      .variants = (const struct job_messages[]){
          { "rank", N_("Mirrors ranked."), NULL, N_("Some mirror lists were not ranked; see %s.") },
          { "keyring", N_("Package keyring rebuilt and verified."), NULL, N_("Package keyring rebuild failed; see %s.") }, { 0 } } },
    { &boot_job, { "boot" }, .cache = ST_BOOT_MADE,
      .messages = { .ok = N_("Boot image made: the next start uses it."), .fail_log = N_("Could not make the boot image; see %s.") } },
    { &tpm_job, { "tpm-*", "secure-boot" }, .refresh = load_tpm_status, .queued = N_("queued (%d before it)"),
      .messages = { .ok = N_("%s done."), .fail_log = N_("%s did not finish.") }, .subject = "TPM/Secure Boot" },
    { &security_job, { "security-policy" }, N_("Wait: a security change is still being applied."), .on_done = security_done_cb },
    { &winmaint_job, { "winmaint-*" }, N_("Wait: a Maintenance Windows job is still running."),
      .refresh = winmaint_load_targets, .on_done = winmaint_done, .what = winmaint_what, .wsize = sizeof winmaint_what,
      .messages.fail_last = N_("Maintenance Windows job failed: %s") },
    { &tb_sync_job, { "tb-sync" }, .messages = { .ok = N_("Thunderbolt filter updated."), .fail_last = N_("Thunderbolt filter update failed: %s") } },
    { &gpu_driver_job, { "gpu-driver-*" }, N_("Wait: an NVIDIA driver job is still running."), .refresh = gpu_driver_refresh,
      .messages = { .ok = N_("NVIDIA driver updated; the boot image was rebuilt. Restart to use it."), .fail_last = N_("NVIDIA driver change failed: %s") } },
    { &gpu_unlock_job, { "gpu-unlock-*" }, N_("Wait: the NVIDIA GPU unlock job is still running."), .reset_rc = RC_GPU_UNLOCK, .clear_repeat = 1,
      .messages = { .ok = N_("NVIDIA GPU unlock updated; the boot image was rebuilt."), .fail_last = N_("NVIDIA GPU unlock failed: %s") } },
    { &gpu_power_job, { "gpu-power*" }, N_("Wait: the GPU power job is still running."), .reset_rc = RC_GPU_POWER, .refresh = load_gpu_power_status,
      .messages = { .ok = N_("GPU power setting applied."), .fail_last = N_("GPU power change failed: %s") } },
    { &gpu_graphics_job, { "gpu-graphics-mux", "gpu-graphics-dgpu" }, .refresh = load_gpu_graphics,
      .on_done = gpu_graphics_done, .messages.fail_last = N_("Graphics change failed: %s") },
    { &storage_job, { "storage-*" }, N_("Wait: a storage job is still running."), .refresh = storage_refresh, .reset_rc = RC_STORAGE, .clear_repeat = 1,
      .what = storage_what, .wsize = sizeof storage_what, .clear_what = 1,
      .messages = { .ok = N_("Storage operation finished."), .fail_last = N_("Storage operation failed: %s") },
      .variants = (const struct job_messages[]){
          { .what = "mount", .ok = N_("Storage volume mounted.") },
          { .what = "umount", .ok = N_("Storage volume unmounted.") },
          { .what = "set-role", .ok = N_("Storage volume role updated.") },
          { .what = "set-auto", .ok = N_("Storage volume auto-mount updated.") },
          { .what = "set-compute", .ok = N_("Default compute storage updated.") },
          { .what = "remove", .ok = N_("Storage volume detached from LOCachy (disk data kept).") }, { 0 } } },
    { &bat_model_job, { "battery-model-*" }, N_("Wait: an adaptive charging model job is still running."),
      .refresh = power_refresh_devices, .on_done = bat_model_done, .what = bat_model_what, .wsize = sizeof bat_model_what,
      .messages = { .ok = N_("Adaptive charging model downloaded and verified."), .fail_last = N_("Could not download adaptive charging model: %s") },
      .variants = (const struct job_messages[]){ { "remove", N_("Adaptive charging model removed."),
          N_("Could not remove adaptive charging model: %s"), NULL }, { 0 } } },
    { &winiso_job, { "winiso-fetch" }, .refresh = load_winiso_status, .on_done = winiso_done,
      .on_adopt = winiso_adopt, .messages.fail_last = N_("Windows ISO download failed: %.120s") },
    { &vm_remove_job, { "app-remove" }, N_("Wait: a VM removal job is already running."), .refresh = load_vm_apps,
      .messages = { .ok = N_("Removed VM app '%.40s'."), .fail_last = N_("Remove VM app failed: %.120s") },
      .subject = vm_remove_name, .what = vm_remove_name, .clear_what = 1 },
};
static const size_t job_slot_count = sizeof settings_job_slots / sizeof *settings_job_slots;

static const char *job_suffix(const struct job_slot_spec *s, const char *kind)
{
    for (size_t i = 0; i < sizeof s->kinds / sizeof *s->kinds && s->kinds[i]; i++) {
        const char *match = s->kinds[i];
        size_t n = strlen(match);
        if (match[n - 1] == '*') { if (!strncmp(kind, match, --n)) return kind + n; }
        else if (!strcmp(kind, match)) return kind + n;
    }
    return NULL;
}

static int submit_job(const char *kind, const char *const args[], int *slot, const char *failed, const char *subject)
{
    char why[256] = "";
    int id = 0, position = 0;
    if (jobs_submit(kind, args, &id, &position, why, sizeof why) < 0) {
        if (subject) noticef(failed, subject, why);
        else noticef(failed, why);
        return -1;
    }
    *slot = id;
    for (size_t i = 0; i < job_slot_count; i++) {
        const struct job_slot_spec *s = &settings_job_slots[i];
        if (s->slot != slot) continue;
        const char *what = job_suffix(s, kind);
        if (s->wsize && what && *what) base_copy_z(s->what, s->wsize, what);
        if (s->queued) noticef(_(s->queued), position);
        break;
    }
    return 0;
}

static int job_waiting(const int *slot)
{
    if (!*slot) return 0;
    for (size_t i = 0; i < job_slot_count; i++) {
        const struct job_slot_spec *s = &settings_job_slots[i];
        if (s->slot == slot && s->wait) { set_notice(_(s->wait)); return 1; }
    }
    return 0;
}

static void poll_settings_jobs(const int *only)
{
    for (size_t i = 0; i < job_slot_count; i++) {
        const struct job_slot_spec *s = &settings_job_slots[i];
        if (!*s->slot || (only && s->slot != only)) continue;
        struct jobs_row r;
        char log[96], why[160];
        if (*s->slot <= 0 || jobs_status(*s->slot, &r, why, sizeof why) < 0 || !jobs_ended(&r)) continue;
        jobs_log_path(*s->slot, log, sizeof log);
        *s->slot = 0;
        entries_dirty = full_redraw = 1;
        const struct job_messages *m = &s->messages;
        for (const struct job_messages *v = s->variants; v && v->what; v++)
            if (!strcmp(v->what, s->what)) { m = v; break; }
        if (s->clear_repeat) repeat_reset();
        if (s->reset_rc) { rc_reset_defaults(s->reset_rc); rc_read(on_rc, NULL); }
        if (s->refresh) s->refresh();
        if (s->cache) load_static_text(s->cache);
        int st = !strcmp(r.state, "done") && r.status == 0 ? 1 : -1;
        if (st > 0 && m->ok) {
            if (s->subject) noticef(_(m->ok), s->subject); else set_notice(_(m->ok));
        } else if (st < 0) {
            const struct job_messages *fm = m->fail_last || m->fail_log ? m : &s->messages;
            if (fm->fail_last && r.last[0]) noticef(_(fm->fail_last), r.last);
            else if (fm->fail_log) noticef(_(fm->fail_log), s->subject ? s->subject : log);
            else if (fm->fail_last) noticef(_(fm->fail_last), log);
        }
        if (s->on_done) s->on_done(&r, log, st);
        if (s->clear_what) s->what[0] = '\0';
    }
}

static unsigned settings_jobs_mask(void)
{
    unsigned m = 0;
    for (size_t i = 0; i < job_slot_count; i++) if (*settings_job_slots[i].slot) m |= 1u << i;
    return m;
}

static void adopt_jobs(void)
{
    static struct jobs_row rows[JOBS_ROWS_MAX];
    int n = jobs_mine(rows, JOBS_ROWS_MAX);
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < n; i++) {
            const struct jobs_row *r = &rows[i];
            if (jobs_ended(r) || (pass == 0 && r->position != 0)) continue;
            for (size_t j = 0; j < job_slot_count; j++) {
                const struct job_slot_spec *s = &settings_job_slots[j];
                const char *suffix = job_suffix(s, r->kind);
                if (*s->slot || !suffix) continue;
                *s->slot = r->id;
                if (s->on_adopt) s->on_adopt(r, suffix);
                else if (s->wsize) base_copy_z(s->what, s->wsize, suffix);
                break;
            }
        }
}

static void repeat_reset(void)
{
    ui_repeat_clear(&settings_repeat);
}

/* As locachy-boot takes them: letters, digits, spaces and . , : = / + - _ @ !. */
static int valid_boot_cmdline(const char *s)
{
    return strlen(s) < sizeof boot_cmdline &&
           strspn(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.,:=/+-_@! ") == strlen(s);
}

static void change_boot_cmdline(void)
{
    char text[sizeof boot_cmdline];
    snprintf(text, sizeof text, "%s", boot_cmdline);
    if (!prompt_validated(_("Kernel options (added to the command line; empty: none): "), text, sizeof text,
                          1, boot_cmdline, _("Kernel options unchanged."), valid_boot_cmdline,
                          _("Kernel options: letters, digits, spaces and . , : = / + - _ @ ! only."))) return;
    if (rc_save_notice("boot_cmdline", text[0] ? text : NULL) < 0) return;
    snprintf(boot_cmdline, sizeof boot_cmdline, "%s", text);
    make_boot_image();
}

static int module_packages_changed(struct module_packages *old, int nold)
{
    for (int pass = 0; pass < 2; pass++) {
        const struct module_packages *from = pass ? machine_mod_pkgs : old;
        struct module_packages *to = pass ? old : machine_mod_pkgs;
        int nfrom = pass ? nmachine_mod_pkgs : nold, nto = pass ? nold : nmachine_mod_pkgs;
        for (int i = 0; i < nfrom; i++) {
            const struct module_packages *m = base_named_slot(to, &nto, MAX_MOD_PKGS,
                sizeof *m, offsetof(struct module_packages, mod), sizeof m->mod, from[i].mod, 0, NULL);
            if (strcmp(from[i].pkgs, m ? m->pkgs : "") && module_id_installed(from[i].mod)) return 1;
        }
    }
    return 0;
}

static void choose_machine(int i)
{
    const char *value = machine_profiles[i][0] ? machine_profiles[i] : NULL;
    char old_cmdline[sizeof boot_cmdline];
    struct module_packages old_mod_pkgs[MAX_MOD_PKGS];
    int nold_mod_pkgs = nmachine_mod_pkgs;
    memcpy(old_mod_pkgs, machine_mod_pkgs, sizeof old_mod_pkgs);
    base_copy_z(old_cmdline, sizeof old_cmdline, boot_cmdline);
    if (rc_save_notice("machine", value) < 0) return;
    base_copy_z(active_machine, sizeof active_machine, value);
    int had_gpu_power = gpu_power_method[0] != '\0';
    nmachine_mod_pkgs = 0;
    rc_reset_defaults(RC_MACHINE);
    rc_read(on_rc, NULL);
    load_gpu_power_status(); load_monitors();
    int applied = apply_all();
    kill(1, SIGHUP);
    int queued_gpu = (gpu_power_method[0] || had_gpu_power) && !gpu_power_job &&
                     submit_job("gpu-power-apply", NULL, &gpu_power_job, "%s", NULL) == 0;
    int queued_boot = strcmp(old_cmdline, boot_cmdline) != 0 && !boot_job &&
                      submit_job("boot", NULL, &boot_job, "%s", NULL) == 0;
    int queued_pkg = 0;
    if (module_packages_changed(old_mod_pkgs, nold_mod_pkgs) && !pkg_job) {
        start_pkg_job("sync", "");
        queued_pkg = pkg_job != 0;
    }
    noticef(queued_gpu && queued_boot ? _("Machine profile: %s (applying GPU power and rebuilding boot image...).") :
            queued_gpu ? _("Machine profile: %s (applying GPU power...).") :
            queued_boot ? _("Machine profile: %s (rebuilding boot image...).") : _("Machine profile: %s."), machine_labels[i]);
    if (queued_pkg) { size_t len = strlen(notice); snprintf(notice + len, sizeof notice - len, _(" Syncing machine packages...")); }
    if (applied < 0) { size_t len = strlen(notice); snprintf(notice + len, sizeof notice - len, _(" Not in effect: %s."), apply_why); }
}

static const char *machine_pick_group(int i, void *arg) { (void)arg; return machine_brands[i]; }

static int machine_pick_match(int i, const char *filter, void *arg)
{
    (void)arg;
    return str_find_ci(machine_profiles[i], filter) || str_find_ci(machine_labels[i], filter) || str_find_ci(machine_brands[i], filter);
}

static void machine_pick_draw_row(int item, const char *label, int is_sel, int current, struct ui_rect area, void *arg)
{
    (void)arg;
    if (item < 0) { screen_text(2, area.row, label, ACCENT_TEXT, BG); return; }
    char line[256];
    snprintf(line, sizeof line, "[%c] %s", current ? '*' : ' ', label);
    ui_put_fit(2, area.row, line, area.cols > 4 ? area.cols - 4 : 1, 0,
               is_sel ? ON_ACCENT : FG, is_sel ? ACCENT : BG);
}

static void pick_machine(void)
{
    find_machines();
    const char *items[sizeof machine_labels / sizeof *machine_labels];
    for (int i = 0; i < nmachines; i++) items[i] = machine_labels[i];
    int chosen = settings_pick_list((struct ui_pick){
        .subtitle = "", .empty = _("No matching machine profile."),
        .group = machine_pick_group, .match = machine_pick_match, .draw_row = machine_pick_draw_row,
    }, _("Machine profile: arrows to select; Enter: apply; Esc: back"), items, nmachines, current_machine_index());
    if (chosen >= 0) choose_machine(chosen);
}

/* Rows share their widget, dispatch and layout metadata. Domain callbacks
 * are only needed where a value is not a direct RC binding. */
enum setting_kind { SK_BOOL_RC, SK_CYCLE_RC, SK_RANGE_RC, SK_SERVICE_COMPONENT, SK_ACTION,
                    SK_SUBPAGE, SK_PICKER, SK_FORM_OPEN, SK_KEY_CAPTURE, SK_READONLY_INFO };
enum setting_view { SV_TEXT, SV_SWITCH, SV_CHOICE, SV_METER, SV_SWATCH };
enum { SF_IND = 1, SF_HUP = 2, SF_SEARCH = 4, SF_SSH = 8, SF_TB = 16, SF_BOOT = 32, SF_TRACKPOINT = 64,
       SF_BRANCH = 128, SF_INVERT = 256, SF_CIRCULAR = 512, SF_BAR = 1024, SF_LABWC = 2048, SF_DECIMAL = 4096, SF_TIME = 8192, SF_SECURITY_BOOT = 16384 };
enum setting_provider { SP_SINGLE, SP_NET, SP_IME, SP_KEYBOARD, SP_OUTPUT, SP_THRESHOLD, SP_VOLUME, SP_VM, SP_REPO, SP_MODULE, SP_RULE, SP_AUR_PROVIDER };
struct row_ref { enum setting_id id; int slot; char identity[KEYS_ID_SIZE]; };
struct setting_value {
    enum setting_view view;
    const char *label;
    char label_buf[128], value[320], note[192];
};
struct setting_row {
    enum setting_id id;
    int section;
    enum setting_kind kind;
    enum setting_view view;
    int flags;
    const char *label, *hint, *key, *security;
    void *target;
    size_t size;
    const struct setting_option *options;
    int noptions;
    const int *presets;
    int npresets, *explicit_value;
    const char *saved;
    const struct term_tool *tool;
    const char *repo_action, *repo_queued;
    enum setting_provider provider;
    const char *module_id;
    void (*enter)(void);
    int (*apply)(void);
    void (*adjust)(int);
    void (*adjust_slot)(int, int);
    void (*select_option)(const struct setting_row *, const struct setting_option *);
    int min, max, step;
    const char *format, *zero, *note;
    const char *alternate_hint;
    const int *hint_flag;
    const char *unavailable_module, *unavailable_note;
    const int *available_flag;
    const char *text, *text_default, *text_module, *empty_note;
    const int *empty_count;
    void (*note_fn)(void);
    const struct source_setting *source;
    void (*remove)(void);
    void (*shortcut)(void);
    int shortcut_key;
    enum static_text_id cache, extra_cache;
    const int *loaded;
    void (*refresh)(void);
};
static void apply_click_choice(const struct setting_row *, const struct setting_option *);
static void describe_domain(const struct setting_row *, int, struct setting_value *);
static void commit_domain(const struct setting_row *, int, int);
static int action_domain(const struct setting_row *, int, int);

static int component_installed(const struct module_row *s)
{
    if (s->policy == COMPONENT_TOR) return tor_installed();
    if (s->policy == COMPONENT_FACE) return module_complete(module_find("howdy"));
    return module_id_installed(s->id);
}

static const struct setting_row *setting_row_at(int idx);
static void setting_describe(const struct setting_row *r, int slot, struct setting_value *v);
static int setting_opens(const struct setting_row *r)
{
    return r && (r->kind == SK_ACTION || r->kind == SK_PICKER || r->kind == SK_SUBPAGE ||
                 r->kind == SK_FORM_OPEN || r->kind == SK_KEY_CAPTURE);
}

static int setting_picker(int idx)
{
    const struct setting_row *r = setting_row_at(idx);
    return r && r->kind == SK_PICKER;
}

static int setting_readonly(int idx)
{
    const struct setting_row *r = setting_row_at(idx);
    return !r || r->kind == SK_READONLY_INFO ||
           (r->id == SR_BAT_THRESH && power_charge_managed()) ||
           (r->id == SR_TABLET_MODE && !tablet_capable) ||
           (r->id == SR_TABLET_INPUT && !internal_input_cfg[0]);
}

static void row_hint(void);
static void picker_cancel(void);

#define SETTINGS_HIT_CONTROL UI_APP_HIT_USER /* + twice the physical row, +1 for Right */

static int settings_pointer(const struct ui_input *input)
{
    enum ui_pointer_kind kind = input->pointer_kind;
    const struct pointer_event *e = input->pointer.event;
    if (kind == UI_POINTER_SCROLL && e->wheel) {
        if (e->col < settings_ui.layout.sidebar.cols) show_category(category - e->wheel, 0);
        else {
            int prev = selected;
            page_move(-e->wheel);
            if (selected != prev || !in_page) { editing = 0; row_hint(); }
            in_page = 1;
        }
        return -1;
    }
    if (kind != UI_POINTER_CLICK && kind != UI_POINTER_DOUBLE) return 0;
    int hit = input->pointer.hit;
    if (hit >= UI_APP_HIT_SIDEBAR && hit < UI_APP_HIT_TAB) {
        int c = settings_category_at(settings_ui.sidebar_top + hit - UI_APP_HIT_SIDEBAR);
        if (c < 0) return 0;
        show_category(c, 1);
        return -1;
    }
    if (hit == UI_APP_HIT_BUTTON) { if (editing && setting_picker(selected)) picker_cancel(); editing = 0; return 27; }
    int offset = e->row - settings_ui.layout.body.row, pos = settings_ui.list_top + offset;
    if (pos < 0 || pos >= nentries || (hit < SETTINGS_HIT_CONTROL && (hit < UI_APP_HIT_LIST || hit >= UI_APP_HIT_PANE))) return 0;
    int idx = entries[pos].idx, was_editing = editing, moved = idx != selected || !in_page;
    const struct setting_row *r = setting_row_at(idx);
    if (!r) return 0;
    int picker = r->kind == SK_PICKER, action = setting_opens(r) || r->kind == SK_SERVICE_COMPONENT;
    selected = idx; in_page = 1;
    if (kind == UI_POINTER_DOUBLE && action) { editing = picker; return '\n'; }
    int control = SETTINGS_HIT_CONTROL + 2 * offset;
    if (r->view == SV_SWATCH && hit == control) { editing = 0; return '\n'; }
    if ((picker || (!action && !setting_readonly(idx))) && (hit == control || hit == control + 1)) {
        editing = 1;
        return hit == control ? K_LEFT : K_RIGHT;
    }
    editing = 0;
    if (moved || was_editing) row_hint();
    return -1;
}

static void sidebar_key(int key)
{
    if (key == K_UP || key == K_DOWN) show_category(category + (key == K_UP ? -1 : 1), 0);
    else if (key == K_BOL || key == K_PGUP || key == K_EOL || key == K_PGDN) show_category(key == K_BOL || key == K_PGUP ? 0 : NCATS - 1, 0);
    else if (key == '\n' || key == ' ' || key == K_RIGHT || key == '\t') in_page = 1;
}

static void find_setting(void)
{
    char text[sizeof search];
    base_copy_z(text, sizeof text, search);
    if (!prompt(_("Find a setting: "), text, sizeof text)) return;
    base_copy_z(search, sizeof search, text);
    page_scroll = 0;
    build_entries();
    if (!search[0]) return;
    if (first_setting() < 0) { noticef(_("No setting has \"%.40s\"."), search); search[0] = '\0'; build_entries(); return; }
    selected = first_setting(); in_page = 1; editing = 0;
    /* TRANSLATORS: Esc is the Esc key; keep it. */
    noticef(_("Settings with \"%.40s\"   Esc: back to the categories"), search);
}

static void refresh_brightness(void)
{
    bri_cur = bri_max = 0;
    bri_ok = base_brightness_get(&bri_cur, &bri_max) == 0 && bri_max > 0;
}

static void refresh_tablet_state(void)
{
    base_tablet_state(TABLET_STATE, &tablet_capable, &tablet_on);
}

static void refresh_indexed_settings(void)
{
    if (in_ui_loop && static_text_dirty) { refresh_static_text(); static_text_dirty = 0; }
    if (opt_cache_dirty) {
        for (int i = 0; i < opt_count(); i++) { const struct module *m = opt_module(i); opt_cache[i] = m && module_installed(m); }
        opt_cache_dirty = 0;
    }
    if (rule_labels_dirty) {
        for (int i = 0; i < nrules; i++) rule_label(i, rule_labels[i], sizeof rule_labels[i]);
        rule_labels_dirty = 0;
    }
}

/* A network layer's status row: while the page is up and the layer is
 * installed, on and not being changed, its daemon's state as
 * refresh_net_status last read it; else the immediate flag-based state. */
static const char *net_row_text(const char *id, int installed, int on, const char *line, const char *(*status)(void))
{
    return (!in_ui_loop || (pkg_job && !strcmp(pkg_module, id)) || !installed || !on) ? status() : (line[0] ? line : "...");
}

static void refresh_net_status(void)
{
    base_copy_z(tailscale_line, sizeof tailscale_line, tailscale_status());
    base_copy_z(clash_line, sizeof clash_line, clash_status());
    base_copy_z(tor_line, sizeof tor_line, tor_status());
    net_refreshed_at = uptime();
    net_due = 0;
}

static void invalidate_translated_caches(void)
{
    entries_dirty = full_redraw = static_text_dirty = rule_labels_dirty = tpm_lang_dirty = users_lang_dirty = 1;
    if (nmachines > 0) base_copy_z(machine_labels[0], sizeof machine_labels[0], _("generic PC"));
    hw_forget_readings();
    power_handoff_loaded = job_progress_id = hsi_loaded = 0;
    power_last_handoff[0] = tailscale_line[0] = clash_line[0] = tor_line[0] = job_progress_buf[0] = '\0';
    ts_status_at = cl_status_at = tr_status_at = -100.0;
    if (category == CAT_NETWORK) net_due = 1; else net_refreshed_at = -100.0;
    if (category == CAT_COMPUTE) compute_due = 1;
}

enum setting_section {
    SS_POINTER, SS_KEYBOARD, SS_DISPLAY, SS_TABLET, SS_GRAPHICS, SS_SOUND, SS_BT, SS_PAIR, SS_LINK,
    SS_POWER, SS_GPU_POWER, SS_BLANK, SS_BATTERY, SS_NET, SS_TS, SS_SSH, SS_CL, SS_TR, SS_TERM,
    SS_STORAGE, SS_CLOUD, SS_COMPUTE, SS_VM, SS_WIN, SS_WINISO, SS_COLORS, SS_WP, SS_CC, SS_RULES,
    SS_KEYS, SS_SEARCH, SS_LANG, SS_TIME, SS_USERS, SS_LOCK, SS_THREAT, SS_DISK, SS_DURESS,
    SS_HSI, SS_UPDATE, SS_REPOS, SS_AUR_PROV, SS_OPTIONAL, SS_ABOUT, SS_BOOT, SS_COUNT
};
static const struct { int category; const char *title; } setting_sections[] = {
    { CAT_INPUT, N_("Mouse & Touchpad") }, { CAT_INPUT, N_("Keyboard") },
    { CAT_INPUT, N_("Display & Monitor") }, { CAT_INPUT, N_("Tablet Mode") },
    { CAT_INPUT, N_("NVIDIA GPU") },
    { CAT_DEVICES, N_("Sound") },
    { CAT_DEVICES, N_("Bluetooth") }, { CAT_DEVICES, N_("Paired Devices") }, { CAT_DEVICES, N_("Debug Cable") },
    { CAT_POWER, N_("Power Management") }, { CAT_POWER, N_("NVIDIA GPU power") },
    { CAT_POWER, N_("Display") }, { CAT_POWER, N_("Battery & Energy") },
    { CAT_NETWORK, N_("Network") }, { CAT_NETWORK, N_("Tailscale") }, { CAT_NETWORK, N_("SSH Server (sshd)") },
    { CAT_NETWORK, N_("Clash") }, { CAT_NETWORK, N_("Tor") }, { CAT_NETWORK, N_("Terminal") },
    { CAT_STORAGE, N_("Storage Volumes") }, { CAT_STORAGE, N_("Cloud Drives") },
    { CAT_COMPUTE, N_("Compute Node") }, { CAT_COMPUTE, N_("Virtual Machines") },
    { CAT_COMPUTE, N_("Maintenance Windows") }, { CAT_COMPUTE, N_("Windows Installation Media") },
    { CAT_APPEARANCE, N_("Colors") }, { CAT_APPEARANCE, N_("Wallpaper") }, { CAT_APPEARANCE, N_("Control Center") },
    { CAT_APPEARANCE, N_("Default Applications") },
    { CAT_APPEARANCE, N_("Shortcuts") }, { CAT_APPEARANCE, N_("Global Search") },
    { CAT_TIME, N_("Region & Language") }, { CAT_TIME, N_("Date & Time") }, { CAT_USERS, N_("Users") },
    { CAT_SECURITY, N_("Screen Locking") }, { CAT_SECURITY, N_("Threat Level") }, { CAT_SECURITY, N_("Disk Encryption") },
    { CAT_SECURITY, N_("Duress") }, { CAT_SECURITY, N_("Host Security") },
    { CAT_SOFTWARE, N_("Software Update") }, { CAT_SOFTWARE, N_("Software Sources") },
    { CAT_SOFTWARE, N_("AUR Dependency Providers") }, { CAT_SOFTWARE, N_("Optional Components") },
    { CAT_SYSTEM, N_("About This System") }, { CAT_SYSTEM, N_("Boot") },
};

static const struct settings_text_cache {
    char *text;
    size_t size;
    void (*read)(char *, size_t);
    const char *path;
    const char *module;
    int *host;
    int mtime;
} static_text[] = {
    [ST_CLASH_HOST] = { .text = clash_host_text, .size = sizeof clash_host_text, .read = clash_host },
    [ST_HOSTNAME] = { .text = hostname_text, .size = sizeof hostname_text, .read = current_hostname },
    [ST_ZONE] = { .text = zone_text, .size = sizeof zone_text, .read = current_zone },
    [ST_CATALOG] = { .text = apps_catalog_text, .size = sizeof apps_catalog_text, .read = apps_catalog_summary },
    [ST_CPU] = { .text = cpu_cur_text, .size = sizeof cpu_cur_text, .path = "/usr/local/lib/locachy/cpu" },
    [ST_CPU_LEVEL] = { .text = cpu_lvl_text, .size = sizeof cpu_lvl_text, .path = "/usr/local/lib/locachy/level" },
    [ST_CLOUD] = { .text = rclone_text, .size = sizeof rclone_text, .read = rclone_remotes_summary, .module = "rclone" },
    [ST_TERMINAL] = { .path = "foot", .host = &foot_installed },
    [ST_BOOT_MADE] = { .text = boot_made_text, .size = sizeof boot_made_text, .path = BOOT_IMAGE, .mtime = 1 },
};

static void load_static_text(enum static_text_id id)
{
    const struct settings_text_cache *c = &static_text[id];
    if (c->host) *c->host = open_host(c->path);
    else if (c->mtime) {
        struct stat st;
        c->text[0] = '\0';
        if (stat(c->path, &st) == 0) strftime(c->text, c->size, "%Y-%m-%d %H:%M", localtime(&st.st_mtime));
    } else if (c->module && !module_id_installed(c->module)) c->text[0] = '\0';
    else if (c->read) c->read(c->text, c->size);
    else if (c->path) base_read_line(c->path, c->text, c->size);
}

static void refresh_static_text(void)
{
    for (int i = 1; i < (int)(sizeof static_text / sizeof *static_text); i++) load_static_text(i);
}

static const struct setting_row setting_rows[] = {
    { .id = SR_TP_SENS, .section = SS_POINTER, .kind = SK_RANGE_RC, .view = SV_METER, .label = N_("TrackPoint Sensitivity"),
      .target = &tp_sens, .min = 10, .max = 255, .step = 10, .format = "%3d / 255", .flags = SF_TRACKPOINT },
    { .id = SR_TP_SPEED, .section = SS_POINTER, .kind = SK_RANGE_RC, .view = SV_METER, .label = N_("TrackPoint Speed"),
      .target = &tp_speed, .min = 10, .max = 255, .step = 10, .format = "%3d / 255", .flags = SF_TRACKPOINT },
    { .id = SR_TP_PTS, .section = SS_POINTER, .kind = SK_RANGE_RC, .view = SV_SWITCH, .label = N_("TrackPoint Press-to-Select"),
      .target = &tp_pts, .min = 0, .max = 1, .flags = SF_TRACKPOINT },
    { .id = SR_POINTER, .section = SS_POINTER, .kind = SK_RANGE_RC, .view = SV_METER, .label = N_("Pointer Acceleration"),
      .target = &ptr_accel, .min = -10, .max = 10, .step = 1, .format = "%+4.1f" },
    { .id = SR_CLICKS, .section = SS_POINTER, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Touchpad Clicks"), .key = "touchpad_clicks",
      .target = &clicks, .options = clicks_options, .noptions = sizeof clicks_options / sizeof *clicks_options, .select_option = apply_click_choice },
    { .id = SR_CIRC, .section = SS_POINTER, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Touchpad Scrolling"), .key = "touchpad_scroll",
      .target = &tp_scroll, .options = tp_scroll_options, .noptions = sizeof tp_scroll_options / sizeof *tp_scroll_options, .flags = SF_CIRCULAR | SF_LABWC },
    { .id = SR_CIRC_WIDTH, .section = SS_POINTER, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Circular scroll range"), .flags = SF_IND | SF_CIRCULAR, .key = "touchpad_circular_width",
      .target = &circular_width, .explicit_value = &circular_width_set, .min = 1, .max = 50, .step = 1, .format = "%d",
      .saved = N_("Saved in libinput; applies when the pointer context next opens.") },
    { .id = SR_CIRC_DWELL, .section = SS_POINTER, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Circular scroll dwell"), .flags = SF_IND | SF_CIRCULAR, .key = "touchpad_circular_dwell",
      .target = &circular_delay, .explicit_value = &circular_delay_set, .max = 2000, .step = 50, .format = "%d ms",
      .saved = N_("Saved in libinput; applies when the pointer context next opens.") },
    { .id = SR_MID_SCROLL, .section = SS_POINTER, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Middle-button Scrolling"), .key = "middle_button_scroll",
      .target = &mid_scroll, .options = mid_scroll_options, .noptions = sizeof mid_scroll_options / sizeof *mid_scroll_options, .flags = SF_LABWC },
    { .id = SR_IME, .section = SS_KEYBOARD, .kind = SK_SERVICE_COMPONENT, .view = SV_SWITCH, .module_id = "ime" },
    { .id = SR_IME_ZH, .section = SS_KEYBOARD, .kind = SK_SERVICE_COMPONENT, .view = SV_SWITCH, .module_id = "ime-zh", .flags = SF_IND },
    { .id = SR_IME_EN, .section = SS_KEYBOARD, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("English completion mode"), .flags = SF_IND | SF_BAR, .key = "ime_english",
      .target = &ime_en, .unavailable_module = "ime", .unavailable_note = N_("  (input method not installed)"), .noptions = 2, .options = (const struct setting_option[]){ { .wire = "0", .notice = N_("English completion mode off.") }, { .value = 1, .wire = "1", .notice = N_("English completion mode on.") } } },
    { .id = SR_IMEK, .section = SS_KEYBOARD, .kind = SK_KEY_CAPTURE, .provider = SP_IME },
    { .id = SR_SYSTEM_KEYMAP, .section = SS_KEYBOARD, .kind = SK_FORM_OPEN, .label = N_("System keyboard layout") },
    { .id = SR_KB, .section = SS_KEYBOARD, .kind = SK_FORM_OPEN, .provider = SP_KEYBOARD },
    { .id = SR_GAMEPAD_NAV, .section = SS_KEYBOARD, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Gamepad navigation"),
      .key = "gamepad_nav", .target = &gamepad_nav, .options = gamepad_nav_options, .noptions = sizeof gamepad_nav_options / sizeof *gamepad_nav_options,
      .flags = SF_HUP | SF_BAR, .hint = N_("Enter: use a standard game controller to navigate menus, lock screen and on-screen keyboard.") },
    { .id = SR_BRI, .section = SS_DISPLAY, .kind = SK_RANGE_RC, .view = SV_CHOICE, .label = N_("Screen brightness"),
      .refresh = refresh_brightness },
    { .id = SR_ARRANGE, .section = SS_DISPLAY, .kind = SK_SUBPAGE, .enter = arrange_screens, .hint = N_("Enter: arrange the screens with the direction buttons."),
      .format = N_("Arrange screens...  [Enter]") },
    { .id = SR_MONITOR_GONE, .section = SS_DISPLAY, .kind = SK_READONLY_INFO, .provider = SP_OUTPUT },
    { .id = SR_MONITOR_MODE, .section = SS_DISPLAY, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .provider = SP_OUTPUT, .flags = SF_IND },
    { .id = SR_MONITOR_SCALE, .section = SS_DISPLAY, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .provider = SP_OUTPUT, .flags = SF_IND },
    { .id = SR_MONITOR_ROTATION, .section = SS_DISPLAY, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .provider = SP_OUTPUT, .flags = SF_IND },
    { .id = SR_EXTD, .section = SS_DISPLAY, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Extended display video"), .key = "extdisplay_decode",
      .target = &extd_decode, .options = extd_options, .noptions = sizeof extd_options / sizeof *extd_options },
    { .id = SR_DISPLAY_CARD, .section = SS_DISPLAY, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Display GPU"), .key = "display_card",
      .target = display_card_cfg, .size = sizeof display_card_cfg, .refresh = load_drm_cards },
    { .id = SR_EXTD_CARD, .section = SS_DISPLAY, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Extended display GPU"), .key = "extdisplay_card",
      .target = extdisplay_card_cfg, .size = sizeof extdisplay_card_cfg, .refresh = load_drm_cards },
    { .id = SR_EXTD_TB_SHARED, .section = SS_DISPLAY, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Thunderbolt shared link"), .key = "extdisplay_tb_shared",
      .target = &extd_tb_shared, .options = tb_options, .noptions = sizeof tb_options / sizeof *tb_options, .flags = SF_TB },
    { .id = SR_EXTD_PAIRED_ONLY, .section = SS_DISPLAY, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Extended display paired only"), .key = "extdisplay_paired_only",
      .target = &extd_paired_only, .noptions = 2, .options = (const struct setting_option[]){ { .wire = "0", .notice = N_("Extended display allows one-time pairing codes; applies on next session.") }, { .value = 1, .wire = "1", .notice = N_("Extended display accepts paired devices only; applies on next session.") } } },
    { .id = SR_TABLET_MODE, .section = SS_TABLET, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Tablet mode"),
      .target = &tablet_on },
    { .id = SR_AUTO_ROTATE, .section = SS_TABLET, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Automatic rotation"), .key = "auto_rotate",
      .target = &auto_rotate_mode, .options = auto_rotate_options, .noptions = sizeof auto_rotate_options / sizeof *auto_rotate_options, .flags = SF_HUP | SF_BAR },
    { .id = SR_TABLET_INPUT, .section = SS_TABLET, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Built-in keyboard and touchpad"), .key = "tablet_disable_input",
      .target = &tablet_disable_input_mode, .options = tablet_input_options, .noptions = sizeof tablet_input_options / sizeof *tablet_input_options, .flags = SF_HUP | SF_BAR },
    { .id = SR_TABLET_LID, .section = SS_TABLET, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Ignore the lid in tablet mode"), .flags = SF_HUP, .key = "tablet_ignore_lid",
      .target = &tablet_ignore_lid, .noptions = 2, .options = (const struct setting_option[]){ { .wire = "0", .notice = N_("Lid close locks and sleeps as usual in tablet mode.") }, { .value = 1, .wire = "1", .notice = N_("Lid close is ignored in tablet mode.") } } },
    { .id = SR_OSK, .section = SS_TABLET, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("On-screen keyboard"), .key = "osk",
      .target = &osk_mode, .options = osk_options, .noptions = sizeof osk_options / sizeof *osk_options, .flags = SF_BAR,
      .hint = N_("Left/Right: choose when the on-screen keyboard appears automatically; the top bar's Kbd toggle shows in tablet mode, and always with Manual only or Always auto.") },
    { .id = SR_OSK_DOCK, .section = SS_TABLET, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("On-screen keyboard placement"), .key = "osk_dock",
      .target = &osk_dock, .options = osk_dock_options, .noptions = sizeof osk_dock_options / sizeof *osk_dock_options, .flags = SF_BAR,
      .hint = N_("Left/Right: dock shrinks windows above the keyboard; float places it over windows without resizing them.") },
    { .id = SR_OSK_HEIGHT, .section = SS_TABLET, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("On-screen keyboard height"),
      .target = &osk_row_height, .key = "osk_height", .flags = SF_BAR, .min = OSK_ROW_HEIGHT_MIN,
      .max = OSK_ROW_HEIGHT_MAX, .step = OSK_ROW_HEIGHT_STEP, .format = "%d px",
      .saved = N_("On-screen keyboard height: %d px per row."), .hint = N_("Left/Right: adjust key row height in logical pixels (28-88 px).") },
    { .id = SR_GPU_DRIVER, .section = SS_GRAPHICS, .kind = SK_PICKER, .view = SV_CHOICE, .label = N_("NVIDIA driver (DKMS)"),
      .enter = gpu_driver_apply_row,
      .hint = N_("Choose Auto, a packaged DKMS branch, or Off; Enter applies."), .refresh = load_gpu_driver_status, .loaded = &gpu_driver_loaded },
    { .id = SR_GPU_GSP, .section = SS_GRAPHICS, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("NVIDIA GSP firmware"), .flags = SF_IND,
      .target = &gpu_gsp_mode, .options = gsp_options, .noptions = NNVGSP_MODES, .hint = N_("Open DKMS always uses GSP firmware."),
      .refresh = load_gpu_driver_status, .loaded = &gpu_driver_loaded },
    { .id = SR_GPU_GRAPHICS, .section = SS_GRAPHICS, .kind = SK_BOOL_RC, .view = SV_CHOICE, .label = N_("Hybrid graphics policy"), .hint_flag = &gpu_graphics_auto, .alternate_hint = N_("automatic; keeps explicit display-card choices"),
      .hint = N_("off; leaves existing routing unchanged"), .key = "gpu_graphics_policy",
      .target = &gpu_graphics_auto, .noptions = 2, .options = (const struct setting_option[]){ { .wire = "off", .notice = N_("Graphics policy saved. Applies when graphics next starts.") }, { .value = 1, .wire = "auto", .notice = N_("Graphics policy saved. Applies when graphics next starts.") } } },
    { .id = SR_GPU_MUX, .section = SS_GRAPHICS, .kind = SK_ACTION, .label = N_("Firmware display routing"), .hint = N_("Enter twice: change firmware MUX routing; restart is required and no automatic restart occurs.") },
    { .id = SR_GPU_DGPU, .section = SS_GRAPHICS, .kind = SK_ACTION, .label = N_("NVIDIA discrete GPU"), .hint = N_("Enter twice: enable or disable the dGPU only when firmware confirms it is safe.") },
    { .id = SR_GPU_UNLOCK, .section = SS_GRAPHICS, .kind = SK_ACTION, .label = N_("NVIDIA GPU unlock (gpu-unlock)"),
      .enter = gpu_unlock_action, .remove = gpu_unlock_remove_row,
      .hint = N_("Enter: fetch gpu-unlock from GitHub and build it, or turn it on or off   Delete: remove") },
    { .id = SR_VOLUME_FEEDBACK, .section = SS_SOUND, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Volume change sound"), .key = "volume_feedback",
      .target = &volume_feedback, .unavailable_module = "audio", .unavailable_note = N_("  (audio not installed)"), .noptions = 2, .options = (const struct setting_option[]){ { .wire = "0", .notice = N_("No sound when the volume changes.") }, { .value = 1, .wire = "1", .notice = N_("A short sound plays on the output when its volume changes or it is chosen.") } } },
    { .id = SR_BT, .section = SS_BT, .kind = SK_SERVICE_COMPONENT, .view = SV_SWITCH, .module_id = "bluetooth" },
    { .id = SR_BT_ENABLE, .section = SS_BT, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Bluetooth service"), .module_id = "bluetooth", .flags = SF_IND },
    { .id = SR_BT_DEVICES, .section = SS_BT, .kind = SK_SUBPAGE, .label = N_("Bluetooth devices"), .flags = SF_IND,
      .tool = &(const struct term_tool){ .argv = (char *const[]){ "/usr/bin/bluetui", NULL }, .blocked = bluetooth_tool_blocked,
          .ok = N_("Bluetooth devices: bluetui closed."), .fail = N_("Bluetooth devices: bluetui did not finish.") },
      .hint = N_("Enter: open Bluetooth devices in bluetui (the service must be on).") },
    { .id = SR_PAIRED_DEVICES, .section = SS_PAIR, .kind = SK_SUBPAGE, .label = N_("Paired devices"), .enter = manage_paired_devices,
      .hint = N_("Enter: list paired devices in a terminal (pair or revoke with locachy-pair).") },
    { .id = SR_LINK, .section = SS_LINK, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Debug cable link") },
    { .id = SR_HIBERNATE, .section = SS_POWER, .kind = SK_RANGE_RC, .view = SV_METER, .label = N_("Hibernate Timeout"),
      .target = &hib_after, .min = 10, .max = 600, .step = 10, .format = "%3d s" },
    { .id = SR_LID_HOLDOFF, .section = SS_POWER, .kind = SK_RANGE_RC, .view = SV_CHOICE, .label = N_("Lid Close Holdoff"),
      .target = &rc_lid_holdoff, .min = 0, .max = 120, .step = 5, .format = "%d s", .zero = N_("0 s (off)") },
    { .id = SR_BAT_CRITICAL, .section = SS_POWER, .kind = SK_RANGE_RC, .view = SV_CHOICE, .label = N_("Critical Battery Level"),
      .target = &rc_battery_critical, .min = 0, .max = 50, .step = 1, .format = "%d%%", .zero = N_("off") },
    { .id = SR_POWER_PROFILE, .section = SS_POWER, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Power profile"), .key = "power_profile",
      .target = &power_profile, .options = power_options, .noptions = sizeof power_options / sizeof *power_options, .flags = SF_HUP },
    { .id = SR_POWER_BUTTON, .section = SS_POWER, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Power button"),
      .key = "power_button", .target = &power_button, .options = power_button_options, .noptions = sizeof power_button_options / sizeof *power_button_options,
      .flags = SF_HUP, .hint = N_("Left/Right: action when the hardware power button is pressed.") },
    { .id = SR_ZRAM, .section = SS_POWER, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Compressed RAM swap (zram)"), .flags = SF_HUP, .key = "zram",
      .target = &zram_on, .noptions = 2, .options = (const struct setting_option[]){ { .wire = "0", .notice = N_("Compressed RAM swap (zram) off.") }, { .value = 1, .wire = "1", .notice = N_("Compressed RAM swap (zram) on.") } } },
    { .id = SR_GPU_POWER, .section = SS_GPU_POWER, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("GPU power mode") },
    { .id = SR_NVIDIA_POWERD, .section = SS_GPU_POWER, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("NVIDIA Dynamic Boost (nvidia-powerd)") },
    { .id = SR_BLANK, .section = SS_BLANK, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Turn off display automatically"), .flags = SF_HUP, .key = "auto_blank",
      .target = &auto_blank, .noptions = 2, .options = (const struct setting_option[]){ { .wire = "0" }, { .value = 1, .wire = "1" } } },
    { .id = SR_BLANK_AFTER, .section = SS_BLANK, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Turn off display after"),
      .target = &blank_after, .key = "blank_after", .presets = idle_afters + 1, .npresets = NIDLE_AFTERS - 1,
      .flags = SF_HUP | SF_TIME },
    { .id = SR_BAT_ADAPTIVE, .section = SS_BATTERY, .kind = SK_BOOL_RC, .view = SV_CHOICE, .label = N_("Adaptive Charging"),
      .target = &rc_bat_adaptive, .options = (const struct setting_option[]){ { .label = N_("off") }, { .value = 1, .label = N_("on") } }, .remove = power_model_remove_row, .shortcut_key = 'r',
      .shortcut = power_model_fetch_row,
      .hint = N_("Enter+Left/Right: on/off   r: download model   Delete, twice: remove model") },
    { .id = SR_BAT_FULL, .section = SS_BATTERY, .kind = SK_ACTION, .label = N_("Charge to Full Now"), .enter = charge_to_full_now,
      .note_fn = power_charge_notes },
    { .id = SR_BAT_THRESH, .section = SS_BATTERY, .kind = SK_RANGE_RC, .view = SV_CHOICE, .provider = SP_THRESHOLD,
      .adjust_slot = adjust_power_threshold },
    { .id = SR_BAT_PAGE, .section = SS_BATTERY, .kind = SK_SUBPAGE, .label = N_("Battery curves & health"), .enter = power_curves_page,
      .note_fn = add_power_category_notes,
      .hint = N_("Enter: open battery curves, health and handoff history.") },
    { .id = SR_NMTUI, .section = SS_NET, .kind = SK_SUBPAGE, .label = N_("Connections (Wi-Fi, Ethernet)"), .tool = &(const struct term_tool){
          .argv = (char *const[]){ NMTUI, NULL }, .check = NMTUI, .name = "nmtui", .refresh = load_nets, .dirty = &entries_dirty,
          .ok = N_("Network connections: nmtui closed."), .fail = N_("Network connections: nmtui did not finish.") },
      .hint = N_("Enter: set up Wi-Fi or wired connections in nmtui.") },
    { .id = SR_NW, .section = SS_NET, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .provider = SP_NET },
    { .id = SR_MAC_DEFAULT, .section = SS_NET, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("MAC on new networks"),
      .empty_note = N_("No saved network yet."), .empty_count = &nnets },
    { .id = SR_TS, .section = SS_TS, .kind = SK_SERVICE_COMPONENT, .view = SV_SWITCH, .module_id = "tailscale" },
    { .id = SR_TS_ENABLE, .section = SS_TS, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Tailscale VPN"), .module_id = "tailscale", .flags = SF_IND },
    { .id = SR_TS_ACCOUNT, .section = SS_TS, .kind = SK_ACTION, .label = N_("Tailscale account"), .flags = SF_IND },
    { .id = SR_SSH, .section = SS_SSH, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("SSH server (sshd)") },
    { .id = SR_SSH_PORT, .section = SS_SSH, .kind = SK_FORM_OPEN, .label = N_("sshd port"), .enter = ssh_edit_port_row, .flags = SF_IND,
      .hint = N_("Enter: set sshd port (1-65535).") },
    { .id = SR_SSH_PASSWORD, .section = SS_SSH, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("sshd password login"), .flags = SF_IND | SF_SSH, .key = "ssh_password",
      .target = &ssh_password, .noptions = 2, .options = (const struct setting_option[]){ { .wire = "0", .notice = N_("sshd password login disabled (public key only).") }, { .value = 1, .wire = "1", .notice = N_("sshd password login enabled (root login stays disabled).") } } },
    { .id = SR_SSH_KEYS, .section = SS_SSH, .kind = SK_SUBPAGE, .label = N_("sshd AuthorizedKeys"), .enter = manage_ssh_authorized_keys, .flags = SF_IND,
      .hint = N_("Enter: manage sshd AuthorizedKeys (add or remove public keys).") },
    { .id = SR_SSH_HOST, .section = SS_SSH, .kind = SK_ACTION, .label = N_("sshd host key"), .enter = ssh_regen_host_key_row, .flags = SF_IND,
      .hint = N_("Enter, twice: regenerate sshd host key."), .refresh = load_ssh_host_fp, .loaded = &ssh_host_fp_loaded },
    { .id = SR_CL, .section = SS_CL, .kind = SK_SERVICE_COMPONENT, .view = SV_SWITCH, .module_id = "clash" },
    { .id = SR_CL_MODE, .section = SS_CL, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Clash proxy"), .flags = SF_IND },
    { .id = SR_CL_URL, .section = SS_CL, .kind = SK_FORM_OPEN, .label = N_("Clash subscription"), .enter = clash_subscription, .flags = SF_IND,
      .hint = N_("Enter: type the subscription's URL"), .cache = ST_CLASH_HOST, .text = clash_host_text, .text_default = N_("not set (Enter)") },
    { .id = SR_CL_STATUS, .section = SS_CL, .kind = SK_READONLY_INFO, .label = N_("Clash status"), .flags = SF_IND, .cache = ST_CLASH_HOST,
      .hint = N_("The panel: open its address in Edge (on the network), with the secret shown.") },
    { .id = SR_TR, .section = SS_TR, .kind = SK_SERVICE_COMPONENT, .view = SV_SWITCH, .module_id = "tor" },
    { .id = SR_TR_MODE, .section = SS_TR, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Tor for the whole system"), .flags = SF_IND },
    { .id = SR_TR_BRIDGES, .section = SS_TR, .kind = SK_FORM_OPEN, .label = N_("Tor bridges"), .enter = tor_add_bridge, .flags = SF_IND, .remove = tor_remove_bridges,
      .hint = N_("Enter: add a bridge line (bridges.torproject.org)   Delete: remove them all") },
    { .id = SR_TR_STATUS, .section = SS_TR, .kind = SK_READONLY_INFO, .label = N_("Tor status"), .flags = SF_IND,
      .hint = N_("Tor's state: tor-client --status") },
    { .id = SR_TNET, .section = SS_TERM, .kind = SK_BOOL_RC, .view = SV_CHOICE, .label = N_("Network in the terminal"), .key = "term_network",
      .target = &term_net, .noptions = 2, .options = (const struct setting_option[]){ { .wire = "0", .notice = N_("The terminal's shell has no network from its next start.") }, { .value = 1, .notice = N_("The terminal's shell is on the network from its next start.") } } },
    { .id = SR_STORAGE_VOLS, .section = SS_STORAGE, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .provider = SP_VOLUME,
      .empty_note = N_("No extra storage volumes configured."), .adjust_slot = storage_cycle_role,
      .hint = N_("Enter+Left/Right: role   m: mount/unmount   a: auto-mount   Delete, twice: detach") },
    { .id = SR_STORAGE_DISKS, .section = SS_STORAGE, .kind = SK_SUBPAGE, .label = N_("Unmanaged disks"), .enter = storage_manage_disks_row,
      .hint = N_("Enter: open storage manager in a terminal (attach, format, or create btrfs array).") },
    { .id = SR_RCLONE, .section = SS_CLOUD, .kind = SK_SERVICE_COMPONENT, .view = SV_SWITCH, .module_id = "rclone" },
    { .id = SR_RCLONE_ENABLE, .section = SS_CLOUD, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Cloud drives (in ~/Drives)"), .module_id = "rclone", .flags = SF_IND },
    { .id = SR_RCLONE_CONFIG, .section = SS_CLOUD, .kind = SK_ACTION, .label = N_("Cloud remotes (iCloud, Drive)"), .flags = SF_IND,
      .cache = ST_CLOUD, .text = rclone_text, .text_module = "rclone", .text_default = N_("not installed"),
      .hint = N_("Enter: open rclone config in a terminal (iCloud, Google Drive, OneDrive, WebDAV).") },
    { .id = SR_COMPUTE, .section = SS_COMPUTE, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Compute service"), .flags = SF_HUP, .key = "service_compute",
      .target = &compute_on, .noptions = 2, .options = (const struct setting_option[]){ { .value = 0, .notice = N_("Compute service disabled.") }, { .value = 1, .wire = COMPUTE_SERVICE, .notice = N_("Compute service enabled.") } },
      .refresh = load_compute_status, .loaded = &compute_snap.loaded },
    { .id = SR_COMPUTE_TB, .section = SS_COMPUTE, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Compute API over Thunderbolt"), .flags = SF_IND | SF_TB, .key = "compute_bind_tb",
      .target = &compute_bind_tb, .noptions = 2, .options = (const struct setting_option[]){ { .wire = "0", .notice = N_("Compute listens on Tailscale only; updating firewall...") }, { .value = 1, .wire = "1", .notice = N_("Compute binds on Thunderbolt too; updating firewall...") } },
      .refresh = load_compute_status, .loaded = &compute_snap.loaded },
    { .id = SR_COMPUTE_GPU, .section = SS_COMPUTE, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Compute GPU passthrough"), .flags = SF_IND, .key = "compute_gpu",
      .target = &compute_gpu, .noptions = 2, .options = (const struct setting_option[]){ { .wire = "0", .notice = N_("Compute GPU passthrough off; applies to new compute containers.") }, { .value = 1, .wire = "1", .notice = N_("Compute GPU passthrough on; applies to new compute containers.") } },
      .refresh = load_compute_status, .loaded = &compute_snap.loaded },
    { .id = SR_COMPUTE_STORAGE, .section = SS_COMPUTE, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Compute storage volume"), .flags = SF_IND,
      .refresh = load_compute_status, .loaded = &compute_snap.loaded, .adjust = storage_cycle_compute, .shortcut = compute_mount_storage_action, .shortcut_key = 'm',
      .hint = N_("Left/Right: choose compute storage volume   m: mount or unmount selected volume.") },
    { .id = SR_COMPUTE_MANAGER, .section = SS_COMPUTE, .kind = SK_SUBPAGE, .label = N_("Compute Node Manager"),
      .enter = manage_compute_node, .flags = SF_IND,
      .refresh = load_compute_status, .loaded = &compute_snap.loaded,
      .hint = N_("Enter: open interactive Compute Node Manager (storage, envs, VMs, images, pairing).") },
    { .id = SR_COMPUTE_SSH, .section = SS_COMPUTE, .kind = SK_SUBPAGE, .label = N_("Client SSH config"), .enter = compute_view_ssh_config, .flags = SF_IND,
      .refresh = load_compute_status, .loaded = &compute_snap.loaded,
      .hint = N_("Enter: view and copy generated OpenSSH client config for this compute node.") },
    { .id = SR_VM_APPS, .section = SS_VM, .kind = SK_SUBPAGE, .provider = SP_VM, .empty_note = N_("No virtual machine apps configured."),
      .hint = N_("Enter: open on desktop   e: settings   s: stop   Delete, twice: remove") },
    { .id = SR_VM_NEW, .section = SS_VM, .kind = SK_FORM_OPEN, .label = N_("New virtual machine app"), .enter = vm_new_app_row,
      .format = N_("Enter: create Windows or Linux VM for Home"),
      .hint = N_("Enter: create a new Windows or Linux VM app for Home.") },
    { .id = SR_WINMAINT_PKG, .section = SS_WIN, .kind = SK_SERVICE_COMPONENT, .view = SV_SWITCH, .module_id = "winmaint" },
    { .id = SR_WIN_DISK, .section = SS_WIN, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Windows target disk"), .adjust = winmaint_cycle_disk },
    { .id = SR_WINMAINT, .section = SS_WIN, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Windows partition size"),
      .target = &winmaint_size_gib, .key = "winmaint_size_gib", .presets = winmaint_sizes, .npresets = NWINMAINT_SIZES, .format = "%d GiB",
      .saved = N_("Windows partition size set to %d GiB (used when creating).") },
    { .id = SR_WIN_STATUS, .section = SS_WIN, .kind = SK_ACTION, .label = N_("Maintenance Windows"), .enter = winmaint_status_row,
      .refresh = winmaint_load_targets },
    { .id = SR_WIN_VM, .section = SS_WIN, .kind = SK_ACTION, .label = N_("Windows virtual machine"), .enter = winmaint_vm_row,
      .refresh = winmaint_load_targets, .shortcut = winmaint_stop_vm_row, .shortcut_key = 's',
      .hint = N_("Enter: open Maintenance Windows on the desktop (also available from Home).") },
    { .id = SR_WINMAINT_CONF, .section = SS_WIN, .kind = SK_FORM_OPEN, .label = N_("Maintenance VM settings"), .enter = winmaint_conf_row,
      .refresh = load_vm_apps,
      .hint = N_("Enter: configure Maintenance Windows VM settings (winmaint.conf).") },
    { .id = SR_WIN_BOOT_ONCE, .section = SS_WIN, .kind = SK_ACTION, .label = N_("Boot Windows once (bare metal)"),
      .enter = winmaint_boot_once_row,
      .refresh = winmaint_load_targets,
      .hint = N_("Enter, twice: arm one-shot bare-metal Windows boot (LOCachy stays default).") },
    { .id = SR_WINMAINT_MODE, .section = SS_WIN, .kind = SK_ACTION, .label = N_("Start in Windows by default (until switched back)"),
      .enter = winmaint_default_row, .hint_flag = &winmaint_windows_first,
      .alternate_hint = N_("Enter: LOCachy starts first again (Windows stays in the firmware boot menu)."),
      .hint = N_("Enter, twice: Windows starts first on every restart until switched back (LOCachy stays second)."),
      .refresh = winmaint_load_targets },
    { .id = SR_WIN_REBOOT, .section = SS_WIN, .kind = SK_ACTION, .label = N_("Reboot into Windows now"), .enter = winmaint_reboot_row,
      .hint = N_("Enter, twice: Windows starts first until switched back, and the computer restarts now."),
      .refresh = winmaint_load_targets },
    { .id = SR_WIN_HEAL, .section = SS_WIN, .kind = SK_ACTION, .label = N_("Heal boot order"), .enter = winmaint_heal_boot_row,
      .refresh = winmaint_load_targets,
      .hint = N_("Enter: restore LOCachy first in UEFI boot order.") },
    { .id = SR_WINISO, .section = SS_WINISO, .kind = SK_ACTION, .label = N_("Windows 11 ISO"), .enter = winiso_fetch_row,
      .refresh = load_winiso_status,
      .hint = N_("Enter: download official Windows 11 ISO with SHA-256 verification.") },
    { .id = SR_WINISO_LANG, .section = SS_WINISO, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Windows 11 ISO language"),
      .refresh = load_winiso_status, .text = winiso_lang_sel, .adjust = winiso_cycle_lang, .shortcut = winiso_prompt_lang, .shortcut_key = 'e',
      .hint = N_("Enter+Left/Right: cycle language   e: enter custom tag (e.g. zh-CN)") },
    { .id = SR_WINISO_CHECK, .section = SS_WINISO, .kind = SK_ACTION, .label = N_("virtio-win ISO & check"), .enter = winiso_check_service_row,
      .refresh = load_winiso_status,
      .hint = N_("Enter: check Microsoft Windows 11 download service (no download).") },
    { .id = SR_SCHEME, .section = SS_COLORS, .kind = SK_FORM_OPEN, .view = SV_SWATCH, .enter = choose_colors, .hint = N_("Enter: choose a color") },
    { .id = SR_ACCENT, .section = SS_COLORS, .kind = SK_FORM_OPEN, .view = SV_SWATCH, .enter = choose_colors, .hint = N_("Enter: choose a color") },
    { .id = SR_WP, .section = SS_WP, .kind = SK_FORM_OPEN, .label = N_("Wallpaper"), .enter = choose_wallpaper,
      .hint = N_("Enter: choose a picture in the file manager   Delete: no wallpaper") },
    { .id = SR_CONTROL_CENTER, .section = SS_CC, .kind = SK_FORM_OPEN, .label = N_("Control center items"), .enter = edit_control_center_form,
      .hint = N_("Enter: choose which sliders, toggles and shortcuts appear in the Control Center.") },
    { .id = SR_NOTES_DND, .section = SS_CC, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Do not disturb"), .flags = SF_BAR, .key = "notifications_dnd",
      .target = &notes_dnd, .noptions = 2, .options = (const struct setting_option[]){ { .wire = "0", .notice = N_("Do not disturb is off: notification pop-ups are shown.") }, { .value = 1, .wire = "1", .notice = N_("Do not disturb is on: notification pop-ups are muted.") } } },
    /* TRANSLATORS: A is the A key; keep it. */
    { .id = SR_RULE, .section = SS_RULES, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .provider = SP_RULE, .empty_note = N_("None yet: A in an open-with chooser makes one."),
      .adjust_slot = cycle_rule },
    { .id = SR_TK, .section = SS_KEYS, .kind = SK_KEY_CAPTURE, .label = N_("Terminal key (shared display)"), .key = "key_terminal",
      .target = terminal_key, .size = sizeof terminal_key, .apply = apply_labwc, .cache = ST_TERMINAL, .hint = N_("Enter: press a new key (a window of foot, the terminal)   Delete: none"), .note = N_("No terminal key") },
    { .id = SR_SEARCH_KEY, .section = SS_KEYS, .kind = SK_KEY_CAPTURE, .label = N_("Global search key"), .key = "key_search",
      .target = search_key, .size = sizeof search_key, .apply = reread_keys, .hint = N_("Enter: press a new global search key   Delete: none"), .note = N_("No global search key") },
    { .id = SR_TABLET_KEY, .section = SS_KEYS, .kind = SK_KEY_CAPTURE, .label = N_("Tablet mode key"), .key = "key_tablet",
      .target = tablet_key, .size = sizeof tablet_key, .apply = reread_ime_keys, .hint = N_("Enter: press a new tablet mode key   Delete: none"), .note = N_("No tablet mode key") },
    { .id = SR_SEARCH_SVC, .section = SS_SEARCH, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Search index service"), .flags = SF_HUP, .key = "service_search",
      .target = &search_on, .noptions = 2, .options = (const struct setting_option[]){ { .value = 0, .notice = N_("Global search index service off.") }, { .value = 1, .wire = SEARCH_SERVICE, .notice = N_("Global search index service on.") } } },
    { .id = SR_SEARCH_DOCS, .section = SS_SEARCH, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Document content indexing"), .flags = SF_IND | SF_HUP | SF_SEARCH, .key = "search_docs",
      .target = &search_docs, .available_flag = &search_on, .unavailable_note = N_("  (search service off)"), .noptions = 2, .options = (const struct setting_option[]){ { .wire = "0", .notice = N_("Document content indexing off (file names only).") }, { .value = 1, .wire = "1", .notice = N_("Document content indexing on.") } } },
    { .id = SR_LANG, .section = SS_LANG, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Language") },
    { .id = SR_TZ, .section = SS_TIME, .kind = SK_FORM_OPEN, .label = N_("Time zone"), .enter = pick_zone, .cache = ST_ZONE },
    { .id = SR_NTP, .section = SS_TIME, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Network time"), .flags = SF_HUP, .key = "service_ntp",
      .target = &ntp_on, .noptions = 2, .options = (const struct setting_option[]){ { .value = 0, .notice = N_("Network time off: Enter on Date and time sets the clock.") }, { .value = 1, .wire = NTP_SERVICE, .notice = N_("Network time on: the clock is set from the network.") } } },
    { .id = SR_CLOCK, .section = SS_TIME, .kind = SK_FORM_OPEN, .label = N_("Date and time"), .enter = set_clock,
      .hint = N_("Enter: set the date and time.") },
    { .id = SR_SEC, .section = SS_USERS, .kind = SK_FORM_OPEN, .label = N_("Password"), .enter = change_password,
      .format = N_("[Enter: change]"),
      .hint = N_("Enter: a new password for the user (it unlocks the screen, and sudo).") },
    { .id = SR_FP, .section = SS_USERS, .kind = SK_SERVICE_COMPONENT, .view = SV_SWITCH, .module_id = "fprintd" },
    { .id = SR_FP_ENABLE, .section = SS_USERS, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Unlock with a fingerprint"), .module_id = "fprintd", .flags = SF_IND },
    { .id = SR_FP_LIST, .section = SS_USERS, .kind = SK_READONLY_INFO, .label = N_("Fingerprints"), .flags = SF_IND, .text = fp_enrolled, .text_module = "fprintd", .text_default = "-",
      .hint = N_("Delete: delete these fingerprints (asks once more).") },
    { .id = SR_FP_ADD, .section = SS_USERS, .kind = SK_PICKER, .view = SV_CHOICE, .label = N_("Add a fingerprint"), .flags = SF_IND },
    { .id = SR_FC, .section = SS_USERS, .kind = SK_SERVICE_COMPONENT, .view = SV_SWITCH, .module_id = "howdy" },
    { .id = SR_FC_ENGINE, .section = SS_USERS, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Faces computed on"), .flags = SF_IND },
    { .id = SR_FC_ENABLE, .section = SS_USERS, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Unlock with your face"), .module_id = "howdy", .flags = SF_IND },
    { .id = SR_FC_LIST, .section = SS_USERS, .kind = SK_READONLY_INFO, .label = N_("Faces"), .flags = SF_IND, .hint = N_("Delete: forget these faces (asks once more).") },
    { .id = SR_FC_CAMERA, .section = SS_USERS, .kind = SK_PICKER, .view = SV_CHOICE, .label = N_("Camera for faces"), .flags = SF_IND,
      .enter = test_face_camera },
    { .id = SR_FC_ADD, .section = SS_USERS, .kind = SK_ACTION, .label = N_("Add a face"), .flags = SF_IND, .hint = N_("Enter: record your face (howdy add).") },
    { .id = SR_FC_IR, .section = SS_USERS, .kind = SK_ACTION, .label = N_("Infrared emitter"), .flags = SF_IND,
      .hint = N_("Enter: find and switch on the camera's infrared emitter (linux-enable-ir-emitter configure).") },
    { .id = SR_AUTO_LOCK, .section = SS_LOCK, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Auto-lock"), .target = &auto_lock, .security = "auto-lock",
      .options = (const struct setting_option[]){
          { .wire = "off", .notice = N_("Auto-lock off: closing the lid, sleeping and idling do not lock the screen.") },
          { .wire = "on", .notice = N_("Auto-lock on: closing the lid, sleeping and idling lock the screen.") } } },
    { .id = SR_LOGIN, .section = SS_LOCK, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Password at boot"),
      .target = &login_skip, .flags = SF_INVERT, .security = "login-skip",
      .options = (const struct setting_option[]){
          { .wire = "off", .notice = N_("At boot: the lock screen first, the password to go on.") },
          { .wire = "on", .notice = N_("At boot: home at once.") } } },
    { .id = SR_LOCK_KEY, .section = SS_LOCK, .kind = SK_KEY_CAPTURE, .label = N_("Lock key"), .key = "key_lock",
      .target = lock_key, .size = sizeof lock_key, .apply = reread_keys, .hint_flag = &auto_lock,
      .hint = N_("Enter: press a new lock key   Delete: none"),
      .alternate_hint = N_("Enter: press a new lock key   Delete: none (auto-lock still locks)") },
    { .id = SR_LOCK_AFTER, .section = SS_LOCK, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Lock screen after"),
      .target = &lock_after, .key = "lock_after", .presets = idle_afters, .npresets = NIDLE_AFTERS, .flags = SF_HUP | SF_TIME, .zero = N_("never") },
    { .id = SR_LOCK_GRACE, .section = SS_LOCK, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Unlock without password within"), .target = &lock_grace, .key = "lock_grace", .presets = lock_graces, .npresets = NLOCK_GRACES, .flags = SF_HUP | SF_TIME,
      .zero = N_("no") },
    { .id = SR_LOCK_MODE, .section = SS_THREAT, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Threat level"),
      .target = &lock_high, .security = "lock-mode", .flags = SF_SECURITY_BOOT,
      .options = (const struct setting_option[]){
          { .wire = "low", .label = N_("low"), .notice = N_("Threat level low: the unlock ways switched on work again; bind the TPM again to use it. Making the boot image...") },
          { .wire = "high", .label = N_("high"), .notice = N_("Threat level high: only the password unlocks, and the disk asks for its passphrase at power-on (no TPM key slot). Making the boot image...") } } },
    { .id = SR_TPM, .section = SS_DISK, .kind = SK_ACTION, .label = N_("TPM disk auto-unlock"), .hint_flag = &lock_high,
      .hint = N_("Enter: bind LUKS2 auto-unlock to TPM (1.2 or 2.0)   Delete: unbind"),
      .alternate_hint = N_("TPM disk auto-unlock is off at high threat level: the disk asks for its passphrase at power-on.") },
    { .id = SR_SB, .section = SS_DISK, .kind = SK_ACTION, .label = N_("Secure Boot"), .text = sb_summary, .hint = N_("Enter: this computer's own Secure Boot keys into the firmware (setup mode)   M: Microsoft's too (Windows, Microsoft-signed boot media)") },
    { .id = SR_DURESS, .section = SS_DURESS, .kind = SK_FORM_OPEN, .label = N_("Duress password"), .enter = duress_set_row,
      .hint = N_("Enter: set the duress password (in a terminal)   Delete, twice: remove it") },
    { .id = SR_DURESS_ENABLE, .section = SS_DURESS, .kind = SK_BOOL_RC, .view = SV_SWITCH, .label = N_("Duress wipes the disk"),
      .target = &duress_on, .flags = SF_IND | SF_SECURITY_BOOT, .security = "duress",
      .options = (const struct setting_option[]){
          { .wire = "off", .notice = N_("Duress off: the duress password wipes nothing. Making the boot image...") },
          { .wire = "on", .notice = N_("Duress on: the duress password wipes the disk at power-on, on the lock screen and in sudo. Making the boot image...") } } },
    { .id = SR_HSI, .section = SS_HSI, .kind = SK_SUBPAGE, .label = N_("Host security (fwupd)"), .text = hsi_summary,
      .tool = &(const struct term_tool){ .check = FWUPDMGR, .name = "fwupd", .refresh = load_hsi,
          .script = FWUPDMGR " security --no-unreported-check --no-reboot-check" },
      .hint = N_("Enter: fwupd's report (fwupdmgr security), with the fixes it offers") },
    { .id = SR_UPD, .section = SS_UPDATE, .kind = SK_FORM_OPEN, .label = N_("Update repository"), .source = &update_source,
      .hint = N_("Enter: the git repository LOCachy's source updates come from (or off).") },
    { .id = SR_UPD_BRANCH, .section = SS_UPDATE, .kind = SK_FORM_OPEN, .label = N_("Update branch"), .source = &update_source, .flags = SF_IND | SF_BRANCH,
      .hint = N_("Enter: the branch of that repository to follow (main by default).") },
    { .id = SR_APPS_SOURCE, .section = SS_UPDATE, .kind = SK_FORM_OPEN, .label = N_("App presets from"), .source = &apps_source,
      .hint = N_("Enter: the git repository the app presets come from (or off).") },
    { .id = SR_APPS_BRANCH, .section = SS_UPDATE, .kind = SK_FORM_OPEN, .label = N_("App presets branch"), .source = &apps_source, .flags = SF_IND | SF_BRANCH,
      .hint = N_("Enter: the branch of the app presets' repository to follow (main by default).") },
    { .id = SR_APPS_CATALOG, .section = SS_UPDATE, .kind = SK_READONLY_INFO, .label = N_("App presets installed"), .flags = SF_IND, .cache = ST_CATALOG, .text = apps_catalog_text,
      .hint = N_("The app presets installed: c in packages checks for newer ones.") },
    { .id = SR_CPU_OPT, .section = SS_UPDATE, .kind = SK_PICKER, .view = SV_CHOICE, .label = N_("CPU build optimization"), .cache = ST_CPU, .extra_cache = ST_CPU_LEVEL },
    { .id = SR_REPO, .section = SS_REPOS, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .provider = SP_REPO },
    { .id = SR_MIRRORS, .section = SS_REPOS, .kind = SK_ACTION, .label = N_("Mirrors"), .repo_action = "rank",
      .hint = N_("Enter: rank the mirrors from here again (reflector, rate-mirrors)."), .repo_queued = N_("Ranking the mirrors (reflector, rate-mirrors)...") },
    { .id = SR_RANK_AUTO, .section = SS_REPOS, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Rank mirrors automatically"),
      .target = &repos_rank_days, .key = "repos_rank_days", .presets = rank_choices, .npresets = NRANK_CHOICES, .flags = SF_DECIMAL },
    { .id = SR_KEYRING, .section = SS_REPOS, .kind = SK_ACTION, .label = N_("Package keyring"), .repo_action = "keyring",
      .hint = N_("Enter: rebuild the package keyring, update keyring packages, and verify all repositories."),
      .repo_queued = N_("Rebuilding and verifying the package keyring...") },
    { .id = SR_AUR_PROVIDER, .section = SS_AUR_PROV, .kind = SK_ACTION, .provider = SP_AUR_PROVIDER, .empty_note = N_("None yet: recorded when an AUR build asks you to choose between multiple providers."),
      .hint = N_("Delete or Enter: forget this choice so the next AUR build asks again.") },
    { .id = SR_OPT, .section = SS_OPTIONAL, .kind = SK_SERVICE_COMPONENT, .provider = SP_MODULE },
    { .id = SR_HOST, .section = SS_ABOUT, .kind = SK_FORM_OPEN, .label = N_("Hostname"), .enter = change_hostname, .cache = ST_HOSTNAME,
      .hint = N_("Enter: set this computer's hostname (/etc/hostname).") },
    { .id = SR_MACH, .section = SS_ABOUT, .kind = SK_FORM_OPEN, .label = N_("Machine profile"), .enter = pick_machine,
      .hint = N_("Enter: choose a machine profile by brand.") },
    { .id = SR_HWINFO, .section = SS_ABOUT, .kind = SK_SUBPAGE, .label = N_("Hardware & system information"), .enter = hwinfo_page,
      .format = N_("CPU, memory, storage SMART, sensors, PCI, USB   (Enter: open)"),
      .hint = N_("Enter: open hardware, storage SMART and live sensor browser.") },
    { .id = SR_HWCOPY, .section = SS_ABOUT, .kind = SK_ACTION, .label = N_("Copy system summary"), .enter = copy_system_summary_action,
      .note_fn = add_about_system_notes,
      .format = N_("(Enter: copy to clipboard)"),
      .hint = N_("Enter: copy system and hardware summary to clipboard.") },
    { .id = SR_BOOT_SESSION, .section = SS_BOOT, .kind = SK_CYCLE_RC, .view = SV_CHOICE, .label = N_("Start session"),
      .key = "boot_session", .target = &boot_session, .options = boot_session_options, .noptions = sizeof boot_session_options / sizeof *boot_session_options,
      .flags = SF_HUP, .hint = N_("Left/Right: session opened after boot (falls back to Home if unavailable).") },
    { .id = SR_BOOT, .section = SS_BOOT, .kind = SK_BOOL_RC, .view = SV_CHOICE, .label = N_("Boot messages"), .flags = SF_BOOT, .key = "boot_verbose",
      .target = &boot_verbose, .noptions = 2, .options = (const struct setting_option[]){ { .label = N_("hidden (quiet)") }, { .value = 1, .wire = "1", .label = N_("shown") } } },
    { .id = SR_BOOT_ARGS, .section = SS_BOOT, .kind = SK_FORM_OPEN, .label = N_("Kernel options"), .enter = change_boot_cmdline,
      .hint = N_("Enter: options added to the kernel's command line, made into the boot image.") },
    { .id = SR_BOOT_IMAGE, .section = SS_BOOT, .kind = SK_ACTION, .label = N_("Boot image"), .enter = make_boot_image,
      .cache = ST_BOOT_MADE,
      .hint = N_("Enter: make the boot image again (locachy-boot), as pacman's hooks do after updates.") },
    { .id = SR_BOOT_KERNEL, .section = SS_BOOT, .kind = SK_PICKER, .view = SV_CHOICE, .label = N_("Boot kernel") },
    { .id = SR_BOOT_HEADERS, .section = SS_BOOT, .kind = SK_SERVICE_COMPONENT, .view = SV_SWITCH, .label = N_("Kernel headers") },
};
/* Collection rows are projected in provider order. The copied identity lets a
 * redraw follow the same object when a provider refresh reorders its slots. */
static struct row_ref *runtime_rows;
static int nruntime, runtime_capacity;

static int provider_count(enum setting_provider provider)
{
    switch (provider) {
    case SP_NET: return nnets;
    case SP_IME: return NIME_KEYS;
    case SP_KEYBOARD: return nkeyboards_seen;
    case SP_OUTPUT: return nmonitors;
    case SP_THRESHOLD: return power_thresh_count();
    case SP_VOLUME: return nstorage_vols;
    case SP_VM: return nvm_apps;
    case SP_REPO: return NREPO_SECTIONS;
    case SP_MODULE: return opt_count();
    case SP_RULE: return nrules;
    case SP_AUR_PROVIDER: return naur_provs;
    default: return 0;
    }
}

static const char *provider_identity(enum setting_provider provider, int slot, char *buf, size_t size)
{
    switch (provider) {
    case SP_NET: return nets[slot].uuid[0] ? nets[slot].uuid : nets[slot].name;
    case SP_IME: return ime_key_names[slot];
    case SP_KEYBOARD: return keyboards_seen[slot].id;
    case SP_OUTPUT: return monitors[slot].name;
    case SP_THRESHOLD: {
        int bi = power_thresh_bat_index();
        if (bi < 0) return "";
        const struct bat_device *b = &power_devs[bi];
        snprintf(buf, size, "%s:%d", b->pack_id, power_thresh_is_end(b, slot));
        return buf;
    }
    case SP_VOLUME: return storage_vols[slot].name;
    case SP_VM: return vm_apps[slot].name;
    case SP_REPO: return repo_sections[slot];
    case SP_MODULE: { const struct module *m = opt_module(slot); return m ? m->id : ""; }
    case SP_RULE: return rule_types[slot];
    case SP_AUR_PROVIDER: return aur_prov_caps[slot];
    default: return "";
    }
}

static const struct setting_row *setting_spec(enum setting_id id)
{
    for (int i = 0; i < (int)(sizeof setting_rows / sizeof *setting_rows); i++) if (setting_rows[i].id == id) return &setting_rows[i];
    return NULL;
}

static const struct row_ref *setting_ref(int idx)
{
    return idx >= SR_COUNT && idx - SR_COUNT < nruntime ? &runtime_rows[idx - SR_COUNT] : NULL;
}

static const struct setting_row *setting_row_at(int idx)
{
    const struct row_ref *ref = setting_ref(idx);
    const struct setting_row *r = setting_spec(ref ? ref->id : (enum setting_id)idx);
    return ref || (r && r->provider == SP_SINGLE) ? r : NULL;
}

static int setting_category(int idx)
{
    const struct setting_row *r = setting_row_at(idx);
    return r ? setting_sections[r->section].category : -1;
}

static void build_row_maps(void)
{
    if (keyboards_dirty) {
        nkeyboards_seen = keys_keyboards(keyboards_seen, MAX_KEYBOARD_ROWS);
        keyboards_dirty = 0;
        entries_dirty = 1;
    }
    if (row_maps_dirty) entries_dirty = 1;
    row_maps_dirty = 0;
}

/* Whether a row is offered at all: TrackPoint rows need a pointing stick;
 * the circular-scroll range and dwell belong to circular scrolling (shown
 * also once customized, so a set value stays reachable). */
static int setting_row_shown(const struct setting_row *r)
{
    if ((r->flags & SF_TRACKPOINT) && !tp_present) return 0;
    if ((r->id == SR_CIRC_WIDTH || r->id == SR_CIRC_DWELL) &&
        tp_scroll != LABWC_TP_SCROLL_CIRCULAR && !circular_width_set && !circular_delay_set) return 0;
    return 1;
}

static void build_entries(void)
{
    const struct row_ref *old = setting_ref(selected);
    struct row_ref keep = old ? *old : (struct row_ref){ .id = SR_COUNT };
    nentries = nruntime = 0;
    int output_section = -1;
    for (int i = 0; i < (int)(sizeof setting_rows / sizeof *setting_rows); i++) {
        const struct setting_row *r = &setting_rows[i];
        int cat = setting_sections[r->section].category;
        int shown = search[0] || cat == category;
        if (!setting_row_shown(r)) continue;
        char title[128], line[512];
        const char *group = _(setting_sections[r->section].title);
        if (search[0]) snprintf(title, sizeof title, "%.60s: %.60s", _(cat_names[cat]), group);
        else if (shown && r->section != output_section) { add_entry(E_TITLE, group); output_section = r->section; }
        if (r->id == SR_MONITOR_MODE || r->id == SR_MONITOR_SCALE || r->id == SR_MONITOR_ROTATION) continue;
        int count = r->provider == SP_SINGLE ? 1 : provider_count(r->provider);
        /* Outputs are ordered by connector, not by field. */
        static const enum setting_id monitor_fields[] = {
            SR_MONITOR_GONE, SR_MONITOR_MODE, SR_MONITOR_SCALE, SR_MONITOR_ROTATION
        };
        int fields = r->id == SR_MONITOR_GONE ? (int)(sizeof monitor_fields / sizeof *monitor_fields) : 1;
        for (int slot = 0; slot < count; slot++) for (int field = 0; field < fields; field++) {
            if (fields > 1 && m_is_connected(&monitors[slot]) != (field != 0)) continue;
            const struct setting_row *s = field ? setting_spec(monitor_fields[field]) : r;
            int idx;
            if (s->provider == SP_SINGLE) idx = s->id;
            else {
                if (nruntime == runtime_capacity)
                    runtime_rows = settings_grow_rows(runtime_rows, &runtime_capacity, sizeof *runtime_rows, "settings rows");
                struct row_ref *ref = &runtime_rows[nruntime];
                char identity[KEYS_ID_SIZE];
                ref->id = s->id;
                ref->slot = slot;
                base_copy_z(ref->identity, sizeof ref->identity, provider_identity(s->provider, slot, identity, sizeof identity));
                idx = SR_COUNT + nruntime++;
            }
            if (!shown) continue;
            if (search[0]) {
                item_text(idx, line, sizeof line);
                if (!strcasestr(title, search) && !strcasestr(line, search)) continue;
                if (r->section != output_section) { add_entry(E_TITLE, title); output_section = r->section; }
            }
            add_entry(idx, NULL);
        }
        if (shown && !search[0]) {
            if (r->note_fn) r->note_fn();
            if (r->empty_note && !(r->empty_count ? *r->empty_count : count)) add_entry(E_NOTE, _(r->empty_note));
            switch (r->id) {
            case SR_CLOCK:
                /* TRANSLATORS: Enter is the Enter key; keep it. */
                if (tz_auto && tor_on) add_entry(E_NOTE, _("Tor carries the network: ipinfo.io is not asked. Enter: choose a zone."));
                break;
            case SR_DURESS_ENABLE:
                add_entry(E_NOTE, _("Typed where a password is asked, it wipes the encrypted disk at once and powers off."));
                add_entry(E_NOTE, _("The login password and disk passphrase always win: it must differ from both. Needs an encrypted disk."));
                break;
            default: break;
            }
        }
    }
    if (keep.id != SR_COUNT) {
        selected = -1;
        for (int i = 0; i < nruntime; i++) if (runtime_rows[i].id == keep.id && !strcmp(runtime_rows[i].identity, keep.identity)) {
            selected = SR_COUNT + i;
            break;
        }
        if (selected < 0) { editing = 0; repeat_reset(); }
    }
    entries_dirty = 0;
}

static void describe_value(struct setting_value *v, enum setting_view view,
                           const char *label, const char *text, const char *note)
{
    if (label) { base_copy_z(v->label_buf, sizeof v->label_buf, label); v->label = v->label_buf; }
    if (text != v->value) base_copy_z(v->value, sizeof v->value, text);
    if (note && note != v->note) base_copy_z(v->note, sizeof v->note, note);
    v->view = view;
}

static void describe_domain(const struct setting_row *r, int i, struct setting_value *v)
{
    enum setting_id idx = r->id;
    char *vbuf = v->value;
    const size_t vsize = sizeof v->value;
    switch (idx) {
    case SR_TS_ACCOUNT: describe_value(v, SV_TEXT, NULL, net_row_text("tailscale", module_id_installed("tailscale"), tailscale_enabled, tailscale_line, tailscale_status), NULL); return;
    case SR_CL_STATUS: describe_value(v, SV_TEXT, NULL, net_row_text("clash", module_id_installed("clash"), clash_on && clash_host_text[0], clash_line, clash_status), NULL); return;
    case SR_TR_STATUS: describe_value(v, SV_TEXT, NULL, net_row_text("tor", tor_installed(), tor_on, tor_line, tor_status), NULL); return;
    case SR_CL_MODE:
        describe_value(v, SV_CHOICE, NULL, !clash_on ? (tor_on ? _("off: through Tor alone") : _("off: direct")) :
            clash_proxy ? _("its port only: 127.0.0.1:7890") : _("TUN: every container on the network"),
            !module_id_installed("clash") ? _("  (not installed)") : !clash_on || !tor_on ? "" :
            tor_choice() == 1 ? _("  Tor's front: carries Tor only") : _("  over Tor: no UDP (UDP-only proxies fail)"));
        return;
    case SR_TR_MODE: {
        static const char *const choices[] = { N_("off: direct"), N_("through Clash (mihomo)"), N_("through bridges") };
        describe_value(v, SV_CHOICE, NULL, _(choices[tor_choice()]), tor_installed() ? "" : _("  (not installed)"));
        return;
    }
    case SR_TR_BRIDGES: {
        char bridges[96];
        if (tor_nbridges) snprintf(bridges, sizeof bridges, "%d (%s)", tor_nbridges, tor_transports);
        else base_copy_z(bridges, sizeof bridges, _("none"));
        snprintf(vbuf, vsize, tor_nbridges ? _("%s   Enter: add one   Delete: remove all") : _("%s   Enter: add one"), bridges);
        return;
    }
    case SR_BT_DEVICES: describe_value(v, SV_TEXT, NULL, !module_id_installed("bluetooth") ? _("not installed") : !bluetooth_on ? _("service off") : _("Enter: open bluetui"), NULL); return;
    case SR_MAC_DEFAULT: describe_value(v, SV_CHOICE, NULL, _(mac_labels[mac_default]), NULL); return;
    case SR_NW:
        snprintf(v->label_buf, sizeof v->label_buf, _("MAC on %.24s"), nets[i].name);
        v->label = v->label_buf;
        describe_value(v, SV_CHOICE, NULL, _(mac_labels[nets[i].mac]), NULL);
        return;
    case SR_WP: {
        const char *w = strrchr(wallpaper_path, '/');
        snprintf(vbuf, vsize, "%.80s", wallpaper_path[0] ? (w ? w + 1 : wallpaper_path) : _("none"));
        return;
    }
    case SR_CONTROL_CENTER: {
        uint32_t mask = cc_items_parse(cc_items_cfg);
        int total = cc_item_count(), enabled = 0;
        for (int k = 0; k < total; k++) {
            const struct cc_item_def *def = cc_item_def(k);
            if (def && (mask & def->bit)) enabled++;
        }
        if (enabled == 0) base_copy_z(vbuf, vsize, _("none"));
        else snprintf(vbuf, vsize, _("%d / %d enabled"), enabled, total);
        return;
    }
    case SR_IMEK: describe_value(v, SV_TEXT, _(ime_key_labels[i]), ime_keys[i][0] ? ime_keys[i] : _("none"), NULL); return;
    case SR_SYSTEM_KEYMAP: { const char *km = keys_layout_name("console"); describe_value(v, SV_TEXT, NULL, km ? km : "us", NULL); return; }
    case SR_KB: {
        const struct keys_keyboard *kb = &keyboards_seen[i];
        snprintf(vbuf, vsize, !kb->own ? _("%s, the system's") : kb->missing ? _("%s, its own: no key table, types as the system's") : _("%s, its own"),
                 !kb->own ? (kb->keymap[0] ? kb->keymap : "us") : kb->keymap);
        describe_value(v, SV_TEXT, kb->name[0] ? kb->name : kb->id, vbuf, NULL);
        return;
    }
    case SR_TZ: snprintf(vbuf, vsize, tz_auto && tor_on ? _("Automatic paused (Tor): %.60s") : tz_auto ? _("Automatic: %.60s") : "%.60s", zone_text); return;
    case SR_CLOCK: { char now[48]; time_t t = time(NULL); struct tm tm; tzset(); localtime_r(&t, &tm); strftime(now, sizeof now, "%Y-%m-%d %H:%M %Z", &tm); describe_value(v, SV_TEXT, NULL, now, NULL); return; }
    case SR_LINK: describe_value(v, SV_SWITCH, NULL, (link_on) ? _("ON ") : _("OFF"), NULL); if (link_on) snprintf(v->note, sizeof v->note, _("  on %.20s"), link_dev[0] ? link_dev : "?"); return;
    case SR_PAIRED_DEVICES:
        if (paired_peers_count > 0) snprintf(vbuf, vsize, P_("%d paired  (Enter: manage)", "%d paired  (Enter: manage)", paired_peers_count), paired_peers_count);
        else base_copy_z(vbuf, vsize, paired_peers_count == 0 ? _("none  (Enter: manage)") : _("Manage  (Enter)"));
        return;
    case SR_COMPUTE:
    case SR_COMPUTE_GPU: {
        int gpu = idx == SR_COMPUTE_GPU;
        describe_value(v, SV_SWITCH, NULL, (gpu ? compute_gpu : compute_on) ? _("ON ") : _("OFF"), "");
        if (gpu && compute_snap.loaded && compute_snap.gpu_devices > 0)
            snprintf(v->note, 160, "  %d CDI GPU device(s): %.40s", compute_snap.gpu_devices, compute_snap.gpu_kinds);
        else if (!gpu && compute_on && compute_snap.loaded)
            snprintf(v->note, 128, compute_snap.daemon_running ? _("  port %d, running") : _("  port %d, daemon not running"), compute_snap.port);
        else if (gpu ? compute_snap.loaded : compute_on)
            snprintf(v->note, gpu ? 160 : 128, "  %s", gpu ? _("no CDI GPU spec (tools/COMPUTE.md)") : _("status unavailable"));
        return;
    }
    case SR_COMPUTE_STORAGE: {
        const char *svol = compute_storage_name();
        const char *warn = compute_snap.storage_error[0] ? _(" [Podman store: status unavailable]") :
                           compute_snap.storage_nosuid ? _(" [Podman store nosuid]") : "";
        if (storage_job) base_copy_z(vbuf, vsize, _("working..."));
        else if (!svol[0]) snprintf(vbuf, vsize, "%s%s", _("root disk"), warn);
        else if (compute_snap.loaded && !compute_snap.storage_mounted) snprintf(vbuf, vsize, _("%.32s [UNMOUNTED]  m: mount%s"), svol, warn);
        else if (compute_snap.loaded && compute_snap.storage_total > 0) {
            char free_s[24];
            text_human_size((long long)compute_snap.storage_free, free_s, sizeof free_s);
            snprintf(vbuf, vsize, _("%.32s%s (%s free, m: unmount)"), svol, warn, free_s);
        } else snprintf(vbuf, vsize, "%.32s%s", svol, warn);
        return;
    }
    case SR_COMPUTE_MANAGER:
        if (compute_snap.loaded)
            snprintf(vbuf, vsize, _("imgs:%d  envs:%d/%d  vms:%d/%d   (Enter: manage)"),
                     compute_snap.nimages, compute_snap.nenvs_running, compute_snap.nenvs, compute_snap.nvms_running, compute_snap.nvms);
        else base_copy_z(vbuf, vsize, _("Enter: open Compute Node Manager"));
        return;
    case SR_COMPUTE_SSH:
        if (compute_snap.loaded && compute_snap.ssh_prefix[0]) snprintf(vbuf, vsize, _("ssh %.32s -p %d   (Enter: view / copy)"), compute_snap.ssh_prefix, compute_snap.ssh_port);
        else base_copy_z(vbuf, vsize, _("Enter: view / copy SSH config"));
        return;
    case SR_WINMAINT_MODE:
    case SR_WIN_REBOOT:
        describe_value(v, SV_TEXT, NULL, winmaint_job && !strcmp(winmaint_what, "boot-default") ? _("working...") :
            !winmaint_created ? _("not created") : idx == SR_WIN_REBOOT ? _("Enter, twice: restart into Windows") :
            !winmaint_windows_first ? _("[OFF] LOCachy starts first") :
            winmaint_first_pending ? _("[ON] Windows from the next restart") :
            winmaint_first_overridden ? _("[ON] LOCachy was picked in the firmware menu; Enter: switch back") :
            _("[ON] Windows starts first"), NULL);
        return;
    case SR_WIN_DISK: { char t[160]; winmaint_disk_text(t, sizeof t); snprintf(vbuf, vsize, "%.120s", t); return; }
    case SR_WIN_STATUS:
        if (winmaint_created && !winmaint_job && winmaint_created_gib > 0)
            snprintf(vbuf, vsize, winmaint_win_installed == 1 ? _("created, %d GiB (Windows installed)") :
                     winmaint_win_installed == 0 ? _("created, %d GiB (Windows not installed)") : _("created, %d GiB"),
                     winmaint_created_gib);
        else if (winmaint_created && !winmaint_job)
            base_copy_z(vbuf, vsize, winmaint_win_installed == 1 ? _("created (Windows installed)") :
                        winmaint_win_installed == 0 ? _("created (Windows not installed)") : _("created"));
        else if (!winmaint_job && !winmaint_created && winmaint_unfinalized_disk[0])
            snprintf(vbuf, vsize, _("tail partitions on %.32s (Enter: finish)"), winmaint_unfinalized_disk);
        else if (!winmaint_job && !winmaint_created && winmaint_shrink_armed)
            base_copy_z(vbuf, vsize, _("shrink plan armed (reboot to finish; Enter, twice: cancel)"));
        else if (!winmaint_job && !winmaint_created && winmaint_last_shrink_err[0])
            snprintf(vbuf, vsize, _("not created (last shrink: %.48s)"), winmaint_last_shrink_err);
        else base_copy_z(vbuf, vsize, winmaint_job ? _("working...") : _("not created"));
        return;
    case SR_WIN_BOOT_ONCE: describe_value(v, SV_TEXT, NULL, winmaint_job && !strcmp(winmaint_what, "boot-once") ? _("working...") : !winmaint_created ? _("not created") : _("Enter: arm next boot"), NULL); return;
    case SR_WIN_HEAL: describe_value(v, SV_TEXT, NULL, winmaint_job && !strcmp(winmaint_what, "heal-boot") ? _("working...") : _("Enter: keep LOCachy first"), NULL); return;
    case SR_WIN_VM:
        describe_value(v, SV_TEXT, NULL, !winmaint_created ? _("not created") :
            !winmaint_tools_ready ? _("install Maintenance Windows packages above first") :
            winmaint_vm_locked ? _("RUNNING   (Enter: show, s: QMP stop)") :
            winmaint_win_installed == 0 && !winmaint_has_iso() ? _("needs Windows ISO (download below or set in VM settings)") :
            winmaint_win_installed == 0 ? _("Enter: start Windows installer VM") :
            _("Enter: open Windows VM   (s: stop)"), NULL);
        return;
    case SR_AUTO_LOCK: if (lock_high) describe_value(v, SV_TEXT, NULL, _("on (high threat level)"), NULL); return;
    case SR_GPU_DRIVER: {
        char state[128], inner[96];
        const char *action = gpu_driver_choice < gpu_driver_available_choices ? _("Enter: apply") : _("unavailable");
        if (gpu_driver_job) snprintf(state, sizeof state, "  %s", _("working..."));
        else {
            if (gpu_driver_installed[0] && strcmp(gpu_driver_installed, "off"))
                snprintf(inner, sizeof inner, "%s %s%s%.24s", _("installed"), gpu_driver_installed, gpu_driver_ver[0] ? " " : "", gpu_driver_ver);
            else if (gpu_driver_family[0] && strcmp(gpu_driver_family, "none"))
                snprintf(inner, sizeof inner, _("detected %.24s, rec %s"), gpu_driver_family, gpu_driver_rec[0] ? gpu_driver_rec : _("unknown"));
            else base_copy_z(inner, sizeof inner, gpu_driver_installed[0] ? _("not installed") : _("status unavailable"));
            snprintf(state, sizeof state, "  %s (%s)", inner, action);
        }
        describe_value(v, SV_CHOICE, NULL, gpu_driver_label(), state);
        return;
    }
    case SR_GPU_GSP: {
        const char *note = gpu_driver_job ? _("working...") : gpu_driver_requires_gsp() ? _("(open requires GSP)") :
                           gpu_gsp_disabled ? _("(NVreg_EnableGpuFirmware=0 configured)") : "";
        if (note[0]) snprintf(v->note, sizeof v->note, "  %s", note);
        return;
    }
    case SR_GPU_GRAPHICS:
        describe_value(v, SV_CHOICE, NULL, gpu_graphics_auto ? _("automatic") : _("leave unchanged"),
                        gpu_graphics_auto && strcmp(display_card_cfg, "auto") ? _(" (manual display GPU selected)") : "");
        return;
    case SR_GPU_MUX:
    case SR_GPU_DGPU: {
        int mux = idx == SR_GPU_MUX, state = mux ? gpu_mux : gpu_dgpu;
        const char *value = state == GPU_UNKNOWN ? _("unknown") : state == GPU_UNSUPPORTED ? _("not supported") :
            mux ? (state == GPU_FIRST ? _("hybrid") : _("direct NVIDIA")) : (state == GPU_FIRST ? _("on") : _("off"));
        snprintf(vbuf, vsize, "%s%s", gpu_graphics_job ? _("working...") : value,
                 state >= GPU_FIRST && gpu_graphics_reboot == 1 ? _(" (firmware change pending restart)") : "");
        return;
    }
    case SR_GPU_UNLOCK: {
        v->view = SV_SWITCH;
        const char *text = gpu_unlock_job ? _("working...") : !(access(GPU_UNLOCK_DOC, R_OK) == 0) ? _("not installed") :
            !strcmp(gpu_unlock_cfg, "off") ? _("OFF") : !strcmp(gpu_unlock_cfg, "all") ? _("ON") : NULL;
        if (text) base_copy_z(vbuf, vsize, text); else snprintf(vbuf, vsize, "%s: %s", _("ON"), gpu_unlock_cfg);
        return;
    }
    case SR_GPU_POWER: {
        int k = gpu_power_choice_index(gpu_power_mode);
        if (gpu_power_job) base_copy_z(vbuf, vsize, _("working..."));
        else if (!gpu_power_method[0]) base_copy_z(vbuf, vsize, _("not on this machine"));
        else if (gpu_power_error[0] || k < 0) base_copy_z(vbuf, vsize, ngpu_power_choices || gpu_power_error[0] ? _("profile error") : _("unavailable"));
        else gpu_power_describe(k, vbuf, vsize);
        return;
    }
    case SR_NVIDIA_POWERD: base_copy_z(vbuf, vsize, gpu_power_job ? _("working...") : nvidia_powerd_on ? _("ON ") : _("OFF")); return;
    case SR_STORAGE_VOLS: {
        const struct storage_vol *vol = &storage_vols[i];
        char spec[48], state[64], health[40] = "";
        snprintf(v->label_buf, sizeof v->label_buf, "Volume: %.32s", vol->name);
        if (vol->raid[0] && strcmp(vol->raid, "single")) snprintf(spec, sizeof spec, "%.15s %.15s", vol->fs[0] ? vol->fs : _("unknown"), vol->raid);
        else snprintf(spec, sizeof spec, "%.15s", vol->fs[0] ? vol->fs : _("unknown"));
        if (storage_job) base_copy_z(state, sizeof state, _("working..."));
        else if (vol->mounted && vol->total_bytes > 0) {
            char used_s[24], tot_s[24];
            text_human_size((long long)vol->used_bytes, used_s, sizeof used_s);
            text_human_size((long long)vol->total_bytes, tot_s, sizeof tot_s);
            snprintf(state, sizeof state, "%s / %s", used_s, tot_s);
        } else base_copy_z(state, sizeof state, vol->mounted ? _("mounted") : _("unmounted"));
        if (vol->health[0] && strcmp(vol->health, "healthy")) snprintf(health, sizeof health, " [!%.24s]", vol->health);
        snprintf(v->note, sizeof v->note, "  %s  %s  %s  %s%s", spec,
                 !strcmp(vol->encrypt, "luks") ? "LUKS" : _("plain"), vol->auto_mount ? _("auto") : _("manual"), state, health);
        v->label = v->label_buf;
        snprintf(vbuf, vsize, "%.15s", vol->role[0] ? vol->role : "data");
        return;
    }
    case SR_STORAGE_DISKS:
        if (access(LOCACHY_STORAGE, X_OK) != 0 && nstorage_disks == 0) base_copy_z(vbuf, vsize, _("not installed"));
        else if (nstorage_disks == 0) base_copy_z(vbuf, vsize, _("none  (Enter: manage via CLI)"));
        else {
            char sz[24];
            text_human_size((long long)storage_disks[0].size, sz, sizeof sz);
            if (nstorage_disks == 1) snprintf(vbuf, vsize, _("1 unmanaged disk: %.40s (%s)  (Enter: manage)"), storage_disks[0].path, sz);
            else snprintf(vbuf, vsize, _("%d unmanaged disks: %.32s (%s), ...  (Enter: manage)"), nstorage_disks, storage_disks[0].path, sz);
        }
        return;
    case SR_SSH: {
        static const char *const modes[] = { N_("Off"), N_("Tailscale only"), N_("LAN & Tailscale") };
        char note[128];
        snprintf(note, sizeof note, "%s%s",
                 ssh_service_on && !ssh_listen_lan && !tailscale_enabled ? _("  (Tailscale is off)") : "",
                 ssh_service_on && tor_on ? _("  (blocked while Tor is on)") : "");
        describe_value(v, SV_CHOICE, NULL, _(modes[ssh_mode_value()]), note);
        return;
    }
    case SR_SSH_PORT: snprintf(vbuf, vsize, _("%d   (Enter)"), ssh_port); return;
    case SR_SSH_KEYS: { if (!in_ui_loop && nssh_keys < 0) ssh_load_keys(NULL, 0); int cnt = nssh_keys >= 0 ? nssh_keys : 0; snprintf(vbuf, vsize, P_("%d key   (Enter)", "%d keys   (Enter)", cnt), cnt); return; }
    case SR_SSH_HOST:
        if (ssh_host_fp[0]) snprintf(vbuf, vsize, _("%.64s   (Enter: regenerate)"), ssh_host_fp);
        else base_copy_z(vbuf, vsize, _("not generated yet   (Enter: generate)"));
        return;
    case SR_VM_APPS: {
        const struct vm_app_cfg *app = &vm_apps[i];
        snprintf(v->label_buf, sizeof v->label_buf, "VM: %.26s", app->name);
        snprintf(vbuf, vsize, "%-7s  %-8.8s %-7.7s %5dM/%dc  %s/%s", app->running ? _("RUNNING") : _("stopped"),
                 app->vm_kind, app->vm_os, app->vm_memory, app->vm_cpus,
                 app->vm_disk_bus[0] ? app->vm_disk_bus : _("auto"), app->vm_nic[0] ? app->vm_nic : _("auto"));
        v->label = v->label_buf;
        return;
    }
    case SR_WINMAINT_CONF: {
        struct vm_app_cfg wcfg;
        vm_load_winmaint_conf(&wcfg);
        snprintf(vbuf, vsize, _("%d MiB, %d vCPU, disk %s, NIC %s, freeze:%s  (Enter)"),
                 wcfg.vm_memory, wcfg.vm_cpus, wcfg.vm_disk_bus[0] ? wcfg.vm_disk_bus : _("auto"),
                 wcfg.vm_nic[0] ? wcfg.vm_nic : _("auto"), wcfg.vm_freeze);
        return;
    }
    case SR_WINISO:
    case SR_WINISO_CHECK: {
        int win = idx == SR_WINISO;
        if (win && winiso_job) snprintf(vbuf, vsize, _("downloading (%s, job #%d)..."), winiso_job_lang[0] ? winiso_job_lang : winiso_lang_sel, winiso_job);
        else if (win ? winiso_st.win_path[0] : winiso_st.virtio_path[0]) {
            char sz[24];
            text_human_size((long long)(win ? winiso_st.win_size : winiso_st.virtio_size), sz, sizeof sz);
            if (win) snprintf(vbuf, vsize, _("READY [%s, %s]   (Enter: re-download %s)"), winiso_st.win_lang[0] ? winiso_st.win_lang : "default", sz, winiso_lang_sel);
            else snprintf(vbuf, vsize, _("READY (%s)   (Enter: check Microsoft download)"), sz);
        } else if (win) snprintf(vbuf, vsize, _("not downloaded   (Enter: download %s)"), winiso_lang_sel);
        else base_copy_z(vbuf, vsize, _("not installed (install Maintenance Windows packages above)   (Enter: check)"));
        return;
    }
    case SR_FP_ADD: if (module_id_installed("fprintd")) describe_value(v, SV_CHOICE, NULL, _(finger_labels[fp_next]), _("  Enter: add")); else v->view = SV_TEXT; return;
    case SR_FC_ENGINE:
        if ((access(NVIDIA_DRIVER, R_OK) == 0)) base_copy_z(vbuf, vsize, face_cuda() ? _("the NVIDIA GPU (CUDA)") : _("the CPU"));
        else describe_value(v, SV_TEXT, NULL, _("the CPU (no NVIDIA driver here)"), NULL);
        return;
    case SR_FC_LIST:
    case SR_FC_CAMERA:
    case SR_FC_ADD:
    case SR_FC_IR:
        if (!module_complete(module_find("howdy"))) describe_value(v, SV_TEXT, NULL, "-", NULL);
        else if (idx == SR_FC_LIST) describe_value(v, SV_TEXT, NULL, face_models, NULL);
        else if (idx == SR_FC_CAMERA) {
            if (!face_choice_loaded && module_complete(module_find("howdy"))) load_face_camera();
            int ci = face_camera_index(face_cams, nface_cams);
            if (ci >= 0) {
                char label[256];
                snprintf(label, sizeof label, "%s  %s%s", face_cams[ci].path, face_cams[ci].name, face_cams[ci].ir ? _(" (infrared candidate)") : "");
                base_copy_z(vbuf, 81, label);
            } else base_copy_z(vbuf, 81, face_choice[0] ? face_choice : _("Automatic (infrared candidates)"));
            snprintf(v->note, sizeof v->note, "  %s", _("Enter: test"));
        }
        else if (idx == SR_FC_ADD) describe_value(v, SV_TEXT, NULL, _("Enter: in a terminal (howdy add)"), NULL);
        else describe_value(v, SV_TEXT, NULL, access(IR_EMITTER, X_OK) == 0 ? _("Enter: set it up (linux-enable-ir-emitter)") : _("linux-enable-ir-emitter not installed"), NULL);
        return;
    case SR_LANG: if (!nlanguages) find_languages(); snprintf(vbuf, vsize, "%.60s", language_name(languages[current_language()])); return;
    case SR_HOST: snprintf(vbuf, vsize, "%.63s   %s", hostname_text, _("(Enter: change)")); return;
    case SR_TPM: describe_value(v, SV_TEXT, NULL, lock_high ? _("off at high threat level (the passphrase at power-on)") : tpm_summary, NULL); return;
    case SR_DURESS: describe_value(v, SV_TEXT, NULL, duress_pw_set ? _("set") : _("not set"), NULL); return;
    case SR_BRI: if (bri_ok) snprintf(vbuf, vsize, "%d%%", (bri_cur * 100 + bri_max / 2) / bri_max); else describe_value(v, SV_TEXT, NULL, _("not supported"), NULL); return;
    case SR_MACH: {
        if (!nmachines) find_machines();
        int mi = current_machine_index();
        snprintf(vbuf, vsize, "%.60s  %s", mi > 0 ? machine_labels[mi] : (active_machine[0] ? active_machine : _("generic PC")), _("Enter: choose"));
        return;
    }
    case SR_BOOT_KERNEL:
    case SR_BOOT_HEADERS: {
        int kernel = idx == SR_BOOT_KERNEL;
        char note[64];
        snprintf(note, sizeof note, "  %s", pkg_job && !strcmp(pkg_action, "kernel") ? _("working...") :
                 kernel ? _("Enter: apply") : kernel_headers_installed ? _("installed") : kernel_headers_declared ? _("not installed") : "");
        if (kernel) { snprintf(vbuf, vsize, "%.63s", nkernel_choices ? kernel_choices[kernel_choice] : boot_kernel); describe_value(v, SV_CHOICE, NULL, vbuf, note); }
        else describe_value(v, SV_SWITCH, NULL, (kernel_headers_declared) ? _("ON ") : _("OFF"), note);
        return;
    }
    case SR_BOOT_ARGS: snprintf(vbuf, vsize, "%.120s   %s", boot_cmdline[0] ? boot_cmdline : _("none"), _("(Enter: change)")); return;
    case SR_BOOT_IMAGE: {
        char made[112];
        snprintf(made, sizeof made, boot_made_text[0] ? _("made %s") : "%s", boot_made_text[0] ? boot_made_text : _("not made yet"));
        snprintf(vbuf, vsize, "%s   %s", made, _("(Enter: make it again)"));
        return;
    }
    case SR_RANK_AUTO: {
        char every[48] = "", when[64] = "", tail[80];
        if (repos_rank_days <= 0) base_copy_z(every, sizeof every, _("only by hand"));
        else if (repos_rank_days == (int)repos_rank_days) snprintf(every, sizeof every, P_("every %d day", "every %d days", (int)repos_rank_days), (int)repos_rank_days);
        else snprintf(every, sizeof every, _("every %g days"), repos_rank_days);
        if (!strcmp(repo_next, "now")) base_copy_z(when, sizeof when, _("due now"));
        else if (repo_next[0] && strcmp(repo_next, "off")) snprintf(when, sizeof when, _("next %s"), repo_next);
        snprintf(tail, sizeof tail, "   %s", when);
        describe_value(v, SV_CHOICE, NULL, every, tail);
        return;
    }
    case SR_REPO:
    case SR_MIRRORS:
    case SR_KEYRING: {
        char progress[112] = "";
        if (repos_job) { job_progress(repos_job, vbuf, vsize); snprintf(progress, sizeof progress, "%.100s", vbuf[0] ? vbuf : "..."); }
        if (idx == SR_REPO) {
            size_t n = strlen(repo_sections[i]);
            if (repos_job && !strncmp(repos_what, repo_sections[i], n) && repos_what[n] == '=') {
                snprintf(vbuf, vsize, _("checking: %s"), progress);
                describe_value(v, SV_TEXT, _(repo_labels[i]), vbuf, NULL);
            } else describe_value(v, SV_CHOICE, _(repo_labels[i]), repo_on[i] ? _("on") : _("off"), NULL);
        } else if (idx == SR_KEYRING) {
            if (repos_job && !strcmp(repos_what, "keyring")) snprintf(vbuf, vsize, _("rebuilding: %s"), progress);
            else {
                char kr[112];
                snprintf(kr, sizeof kr, repo_keyring[0] ? _("verified %s") : "%s", repo_keyring[0] ? repo_keyring : _("not verified here yet"));
                snprintf(vbuf, vsize, "%s   %s", kr, _("(Enter: rebuild & verify)"));
            }
        } else if (repos_job && !strcmp(repos_what, "rank")) { snprintf(vbuf, vsize, _("ranking: %s"), progress);  }
        else {
            char rk[112];
            snprintf(rk, sizeof rk, repo_ranked[0] ? _("ranked %s") : "%s", repo_ranked[0] ? repo_ranked : _("not ranked here yet"));
            snprintf(vbuf, vsize, "%s   %s", rk, _("(Enter: rank them again)"));
        }
        return;
    }
    case SR_OPT: {
        const struct module *m = opt_module(i);
        if (!m) describe_value(v, SV_TEXT, NULL, modules_error, NULL);
        else if ((pkg_job && !strcmp(pkg_module, m->id))) {
            char progress[112];
            job_progress(pkg_job, progress, sizeof progress);
            snprintf(vbuf, vsize, !strcmp(pkg_action, "install") ? _("installing: %s") : _("removing: %s"), progress[0] ? progress : "...");
            describe_value(v, SV_TEXT, m->id, vbuf, NULL);
        } else {
            snprintf(vbuf, vsize, "%-13s  %.140s", (in_ui_loop ? opt_cache[i] : module_installed(m)) ? _("installed") : _("not installed"), module_label(m));
            describe_value(v, SV_TEXT, m->id, vbuf, NULL);
        }
        return;
    }
    case SR_BAT_PAGE: power_summary_text(vbuf, vsize); return;
    case SR_BAT_ADAPTIVE: {
        const char *state = !power_can_manage_charge() ? _("Charging control unsupported") :
                            power_charge_known && power_charge.adaptive != rc_bat_adaptive ? _("Waiting for battery service") :
                            bat_model_job ? (!strcmp(bat_model_what, "remove") ? _("Removing model...") : _("Downloading model...")) : "";
        snprintf(v->note, sizeof v->note, " %s", state);
        return;
    }
    case SR_BAT_FULL: {
        const char *why = power_full_unavailable();
        describe_value(v, SV_TEXT, NULL, why ? why : power_full_active() ? _("Full charge override active") :
                power_full_pending ? _("Waiting for battery service") : _("Enter: request full charge"), NULL);
        return;
    }
    case SR_BAT_THRESH: {
        int bi = power_thresh_bat_index();
        const struct bat_device *b = bi >= 0 ? &power_devs[bi] : NULL;
        int end = power_thresh_is_end(b, i);
        v->label = end ? _("Charge stop threshold") : _("Charge start threshold");
        if (power_charge_managed()) {
            v->view = SV_TEXT;
            int saved = end ? rc_bat_end : rc_bat_start;
            if (saved < 0) base_copy_z(vbuf, vsize, _("not set for manual charging"));
            else snprintf(vbuf, vsize, _("%d%% saved for manual charging"), saved);
        } else {
            int val = !b ? (end ? 100 : 95) :
                bat_charge_control_kind(b) == BAT_CTL_SW_BEHAVIOUR ?
                    (end ? (rc_bat_end >= 20 ? rc_bat_end : 100) :
                           (rc_bat_start >= 0 && rc_bat_start < (rc_bat_end >= 20 ? rc_bat_end : 100) ?
                            rc_bat_start : bat_default_start(rc_bat_end >= 20 ? rc_bat_end : 100))) :
                    (end ? b->end_thresh : b->start_thresh);
            snprintf(vbuf, vsize, "%d%%", val);
        }
        return;
    }
    case SR_NMTUI: describe_value(v, SV_TEXT, NULL, access(NMTUI, X_OK) == 0 ? _("Enter: open nmtui") : _("not installed"), NULL); return;
    case SR_CPU_OPT: {
        int is_auto = cpu_opt_auto >= 0 ? cpu_opt_auto : (cpu_cur_text[0] && strcmp(cpu_cur_text, cpu_lvl_text));
        const char *shown = is_auto ? (cpu_cur_text[0] ? cpu_cur_text : "native") : (cpu_lvl_text[0] ? cpu_lvl_text : "baseline");
        char note[64];
        snprintf(vbuf, vsize, is_auto ? _("auto (%s)") : _("baseline (%s)"), shown);
        snprintf(note, sizeof note, "  %s", pkg_job && !strcmp(pkg_action, "rebuild") ? _("rebuilding...") : _("Enter: rebuild"));
        describe_value(v, SV_CHOICE, NULL, vbuf, note);
        return;
    }
    case SR_TABLET_MODE:
        if (!tablet_capable) describe_value(v, SV_TEXT, NULL, _("This machine has no tablet mode"), NULL);
        return;
    case SR_TABLET_INPUT:
        if (!internal_input_cfg[0]) describe_value(v, SV_TEXT, NULL, _("No built-in devices are declared"), NULL);
        return;
    case SR_MONITOR_GONE:
    case SR_MONITOR_MODE:
    case SR_MONITOR_SCALE:
    case SR_MONITOR_ROTATION: {
        const struct monitor *m = &monitors[i];
        if (idx == SR_MONITOR_GONE) snprintf(vbuf, vsize, _("Screen %-12.12s (disconnected)"), m->name);
        else if (idx == SR_MONITOR_MODE) {
            char mode_label[80], padded[96];
            const char *mode = m->nmodes > 0 ? m->modes[m->mode_sel] : _("preferred");
            int w, h, hz;
            if (sscanf(mode, "%dx%d@%d", &w, &h, &hz) == 3 && hz > 0) { snprintf(mode_label, sizeof mode_label, "%dx%d %.3f Hz", w, h, hz / 1000.0); mode = mode_label; }
            snprintf(v->label_buf, sizeof v->label_buf, m->is_internal ? _("Laptop %-10.10s Resolution:") : _("Screen %-10.10s Resolution:"), m->name);
            base_copy_z(vbuf, vsize, ui_pad(padded, sizeof padded, mode, 27));
        } else if (idx == SR_MONITOR_SCALE) {
            snprintf(v->label_buf, sizeof v->label_buf, m->is_internal ? _("Laptop %-10.10s Scale:") : _("Screen %-10.10s Scale:"), m->name);
            snprintf(vbuf, vsize, "%3d%%", (int)(m->scale * 100 + 0.5));
            base_copy_z(v->note, sizeof v->note, _("  (text and windows)"));
        } else {
            snprintf(v->label_buf, sizeof v->label_buf, m->is_internal ? _("Laptop %-10.10s Rotation:") : _("Screen %-10.10s Rotation:"), m->name);
            if (m->transform >= 0 && m->transform < 4) base_copy_z(vbuf, vsize, _(rotation_labels[m->transform]));
            else {
                int eff = monitor_transform(m->name);
                if (eff >= 0 && eff < 4) snprintf(vbuf, vsize, _("Automatic (%s)"), _(rotation_labels[eff]));
                else base_copy_z(vbuf, vsize, _("Automatic"));
            }
        }
        v->label = idx == SR_MONITOR_GONE ? NULL : v->label_buf;
        return;
    }
    case SR_RULE: v->label = rule_types[i]; if (in_ui_loop) snprintf(vbuf, vsize, "%.60s", rule_labels[i]); else rule_label(i, vbuf, 61); return;
    case SR_AUR_PROVIDER: v->label = aur_prov_caps[i]; snprintf(vbuf, vsize, "%.63s", aur_prov_pkgs[i]); return;
    default: return;
    }
}

static void component_state(const struct setting_row *r, int slot, int *present, int *complete)
{
    if (r->provider == SP_MODULE) {
        const struct module *m = opt_module(slot);
        *complete = m && (in_ui_loop && !opt_cache_dirty ? opt_cache[slot] : module_installed(m));
        *present = *complete || module_present(m);
    } else if (!r->module_id) *present = *complete = kernel_headers_declared;
    else {
        const struct module_row *m = module_row_id(r->module_id);
        *present = component_installed(m);
        *complete = *present && (m->policy != COMPONENT_TOR || module_id_installed(m->id));
    }
}

static void setting_describe(const struct setting_row *r, int slot, struct setting_value *v)
{
    *v = (struct setting_value){ .view = r->view, .label = r->label ? _(r->label) : NULL };
    if (!in_ui_loop) {
        if (r->cache) load_static_text(r->cache);
        if (r->extra_cache) load_static_text(r->extra_cache);
        if (r->refresh && (!r->loaded || !*r->loaded)) r->refresh();
    }
    if (r->kind == SK_SERVICE_COMPONENT && r->module_id) {
        const struct module_row *m = module_row_id(r->module_id);
        int installed = component_installed(m);
        v->label = _(m->install_label);
        if (m->policy != COMPONENT_TAILSCALE && m->policy != COMPONENT_CLASH && (pkg_job && !strcmp(pkg_module, m->id))) {
            char progress[112];
            job_progress(pkg_job, progress, sizeof progress);
            v->view = SV_TEXT;
            snprintf(v->value, sizeof v->value, !strcmp(pkg_action, "install") ? _("installing: %s") :
                     !strcmp(pkg_action, "swap") ? _("switching: %s") : _("removing: %s"), progress[0] ? progress : "...");
        } else {
            base_copy_z(v->value, sizeof v->value, installed ? _("YES") : _("NO "));
            if (m->policy == COMPONENT_TOR && installed && !module_id_installed(m->id))
                base_copy_z(v->note, sizeof v->note, _("  lyrebird (for bridges) not installed"));
            else if (r->flags & SF_IND && !installed && !module_id_installed("ime"))
                base_copy_z(v->note, sizeof v->note, _("  (installs Rime too)"));
        }
    } else if (r->kind == SK_BOOL_RC && r->module_id) {
        const struct module_row *m = module_row_id(r->module_id);
        if (m->security && lock_high) describe_value(v, SV_TEXT, NULL, _("off (high threat level)"), NULL);
        else describe_value(v, SV_SWITCH, NULL, (*m->enabled) ? _("ON ") : _("OFF"), !component_installed(m) ? _("  (not installed)") :
                             r->id == SR_TS_ENABLE && tor_on ? _("  (Tor is on: no way around it, its UDP is dropped)") : NULL);
    } else if (r->kind == SK_KEY_CAPTURE && r->target) {
        const char *key = r->target;
        base_copy_z(v->value, sizeof v->value, *key ? key : _("none"));
        if (r->id == SR_TK && !foot_installed) base_copy_z(v->note, sizeof v->note, _("  (foot is not installed)"));
    } else if (r->kind == SK_RANGE_RC && r->target) {
        int value = *(int *)r->target;
        if (!r->step) describe_value(v, SV_SWITCH, NULL, (value) ? _("ON ") : _("OFF"), NULL);
        else if (!value && r->zero) base_copy_z(v->value, sizeof v->value, _(r->zero));
        else {
            if (r->id == SR_POINTER) snprintf(v->note, sizeof v->note, r->format, value / 10.0);
            else snprintf(v->note, sizeof v->note, r->format, value);
            if (r->view == SV_METER) {
                int mhi = r->id == SR_HIBERNATE ? 300 : r->max;
                int filled = base_clamp((int)(((long long)value - r->min) * 20 / (mhi > r->min ? mhi - r->min : 1)), 0, 20);
                for (int k = 0; k < 20; k++) v->value[k] = k < filled ? '#' : '-';
                v->value[20] = '\0';
                size_t n = strlen(v->note);
                memmove(v->note + 2, v->note, n + 1);
                memcpy(v->note, "  ", 2);
            } else { base_copy_z(v->value, sizeof v->value, v->note); v->note[0] = '\0'; }
        }
    } else if (r->kind == SK_BOOL_RC && r->target) {
        int on = !!*(int *)r->target ^ !!(r->flags & SF_INVERT);
        const char *label = r->options ? r->options[on].label : NULL;
        if (label) base_copy_z(v->value, sizeof v->value, _(label));
        else if (r->view == SV_SWITCH) describe_value(v, SV_SWITCH, NULL, (on) ? _("ON ") : _("OFF"), NULL);
        else base_copy_z(v->value, sizeof v->value, on ? _("on") : _("off"));
    } else if (r->kind == SK_CYCLE_RC && r->target && (r->format || (r->flags & SF_TIME))) {
        int value = *(int *)r->target;
        if (r->id == SR_LOCK_GRACE && lock_high) describe_value(v, SV_TEXT, NULL, _("no (high threat level)"), NULL);
        else if (!value && r->zero) base_copy_z(v->value, sizeof v->value, _(r->zero));
        else if (r->id == SR_LOCK_GRACE && value % 60) snprintf(v->value, sizeof v->value, P_("%d s", "%d s", value), value);
        else if (r->flags & SF_TIME) {
            int minutes = r->id == SR_LOCK_GRACE ? value / 60 : value;
            snprintf(v->value, sizeof v->value, P_("%d min", "%d min", minutes), minutes);
        } else snprintf(v->value, sizeof v->value, r->format, value);
    } else if (r->options) {
        int value = *(int *)r->target;
        for (int i = 0; i < r->noptions; i++) if (r->options[i].value == value) {
            base_copy_z(v->value, sizeof v->value, _(r->options[i].label));
            break;
        }
    } else if (r->kind == SK_CYCLE_RC && r->size) drm_card_label(r->target, v->value, sizeof v->value);
    else if (r->source) {
        const struct source_setting *s = r->source;
        int off = !strcmp(s->repo, "off");
        if (r->flags & SF_BRANCH)
            snprintf(v->value, sizeof v->value, "%.100s   %s", s->branch[0] ? s->branch : "main", off ? _("(updates off)") : _("(Enter: change)"));
        else snprintf(v->value, sizeof v->value, "%.120s   %s", off ? _("off") : s->repo[0] ? s->repo : s->default_repo, _("(Enter: change)"));
    } else if (r->text) {
        const char *text = r->text;
        if (r->text_default && (r->text_module ? !module_id_installed(r->text_module) : !text[0])) text = _(r->text_default);
        base_copy_z(v->value, sizeof v->value, text);
    }
    else if (r->format) base_copy_z(v->value, sizeof v->value, _(r->format));
    if ((r->flags & SF_TB) && tb_sync_job) snprintf(v->note, sizeof v->note, "  %s", _("working..."));
    if (r->unavailable_note && ((r->available_flag && !*r->available_flag) ||
            (r->unavailable_module && !module_id_installed(r->unavailable_module))))
        base_copy_z(v->note, sizeof v->note, _(r->unavailable_note));
    describe_domain(r, slot, v);
}

struct setting_span { int start, width, split; };
static struct setting_span setting_render(int idx, char *line, size_t size)
{
    struct setting_span span = { 0 };
    const struct setting_row *r = setting_row_at(idx);
    const struct row_ref *ref = setting_ref(idx);
    line[0] = '\0';
    if (!r) return span;
    if (r->view == SV_SWATCH) {
        const struct theme_config fallback = { .scheme = THEME_DARK, .accent = ACCENT };
        const struct theme_config *cfg = theme_get ? &theme_get()->config : &fallback;
        char label[96];
        int scheme = idx == SR_SCHEME;
        const char *pad = ui_pad(label, sizeof label, scheme ? _("Color scheme") : _("Accent color"), THEME_LABEL_CELLS);
        if (scheme) snprintf(line, size, "%s     %s", pad, _(scheme_names[cfg->scheme]));
        else snprintf(line, size, "%s     %s #%06X", pad, accent_label(accent_choice(cfg)),
                      (unsigned)cfg->accent);
        return (struct setting_span){ THEME_LABEL_CELLS, ui_cells(line) - THEME_LABEL_CELLS, 0 };
    }
    struct setting_value v;
    setting_describe(r, ref ? ref->slot : 0, &v);
    if (!v.label) { base_copy_z(line, size, v.value); return span; }
    char padded[128], control[328], prefix[128];
    int indent = r->flags & SF_IND;
    snprintf(prefix, sizeof prefix, "%s%.95s%s", indent ? "  " : "", ui_pad(padded, sizeof padded, v.label, indent ? 30 : 32),
             v.value[0] || v.view != SV_TEXT ? " " : "");
    const char *format = v.view == SV_CHOICE ? "< %s >" :
                         (v.view == SV_SWITCH || v.view == SV_METER) ? "[%s]" : "%s";
    snprintf(control, sizeof control, format, v.value);
    snprintf(line, size, "%s%s%s", prefix, control, v.note);
    if (v.view != SV_TEXT && r->kind != SK_SERVICE_COMPONENT && !setting_readonly(idx) &&
        (!setting_opens(r) || r->kind == SK_PICKER)) {
        span.start = ui_cells(prefix);
        span.width = ui_cells(control);
        if (v.view != SV_SWITCH) span.split = span.width / 2;
    }
    return span;
}

static void item_text(int idx, char *line, size_t size) { (void)setting_render(idx, line, size); }
static int settings_sidebar_title(int item, void *arg) { (void)arg; return settings_category_at(item) < 0; }

static const char *settings_sidebar_label(int item, char *buf, size_t size, void *arg)
{
    (void)buf; (void)size; (void)arg;
    int c = settings_category_at(item);
    return c < 0 ? "" : _(cat_names[c]);
}

static void draw_setting_row(int item, struct ui_rect area, int on, int focused, void *arg)
{
    (void)arg;
    int row = area.row, idx = entries[item].idx, x = area.col + (area.col ? 1 : 2);
    if (idx == E_TITLE) screen_text(x - 1, row, entries[item].text, ACCENT_TEXT, BG);
    else if (idx == E_NOTE) screen_text(x + 2, row, entries[item].text, DIM, BG);
    if (idx < 0) return;
    char line[512];
    uint32_t bg = on ? (focused ? (editing ? EDIT_BG : ACCENT) : SELECTION) : BG;
    uint32_t fg = on && focused ? (editing ? EDIT_FG : ON_ACCENT) : FG;
    struct setting_span span = setting_render(idx, line, sizeof line);
    screen_fill(area.col, row, area.cols, 1, bg);
    screen_text(x, row, line, fg, bg);
    int col = x + span.start, width = span.width;
    if (width > screen_cols() - col) width = screen_cols() - col;
    int hit = SETTINGS_HIT_CONTROL + 2 * (row - settings_ui.layout.body.row);
    if (idx == SR_SCHEME || idx == SR_ACCENT) {
        uint32_t first = idx == SR_SCHEME ? BG : ACCENT;
        theme_swatch(col, row, first, idx == SR_SCHEME ? FG : first, fg, bg);
        if (width > 0) ui_hit(col, row, width, 1, hit);
    } else if (width > 0) {
        int left = span.split < width ? span.split : width;
        if (left) ui_hit(col, row, left, 1, hit);
        if (width > left) ui_hit(col + left, row, width - left, 1, hit + 1);
    }
}

static void settings_frame(struct ui_app *app, int cols, int rows, void *arg)
{
    (void)arg;
    if (in_ui_loop) refresh_indexed_settings();
    if (!in_ui_loop) keyboards_dirty = row_maps_dirty = entries_dirty = 1;
    if (keyboards_dirty || row_maps_dirty) build_row_maps();
    if (entries_dirty) { build_entries(); full_redraw = 1; }
    if (!search[0] && selected >= 0 && entry_of(selected) < 0) {
        int c = setting_category(selected); /* chosen elsewhere: the page of its category */
        if (c >= 0) { category = c; page_scroll = 0; build_entries(); full_redraw = 1; }
    }
    if (entry_of(selected) < 0) selected = first_setting();
    int gaps = 0;
    for (int c = 0; c < NCATS; c++) gaps += sidebar_has_gap_before(c);
    if (rows - PAGE_TOP - 2 < NCATS + gaps) gaps = 0;
    app->sidebar_width = sidebar_width();
    if (app->sidebar_count != NCATS + gaps) app->sidebar_top = 0;
    app->sidebar_count = NCATS + gaps;
    int sidebar_sel = -1;
    if (!search[0]) {
        sidebar_sel = category;
        if (app->sidebar_count != NCATS)
            for (int i = 0; i <= category; i++) sidebar_sel += sidebar_has_gap_before(i);
    }
    if (app->sidebar_sel != sidebar_sel) app->frame_gen++;
    app->sidebar_sel = sidebar_sel;
    app->focus = in_page ? UI_FOCUS_LIST : UI_FOCUS_SIDEBAR;
    app->list_count = nentries;
    app->list_sel = entry_of(selected);
    ui_scroll_to_entry_arg(app->list_sel, nentries, page_rows(), &page_scroll, entry_is_title, NULL);
    app->list_top = page_scroll;
    app->bar_title = _("settings");
    app->help.title = _("Settings keys");
    app->notice = _(notice);
    static struct ui_app_button back;
    /* TRANSLATORS: Esc is the Esc key; keep it. */
    back.label = _("Esc: back");
    app->buttons = &back;
    app->nbuttons = in_page && cols < app->sidebar_width + app->min_body_cols;
    /* TRANSLATORS: settings and home are programs' names; keep them. */
    app->footer = settings_jobs_mask() ? _("A system job of settings' runs or waits: it goes on if settings closes; home lists it.") : NULL;
    if (full_redraw) app->frame_gen++;
    full_redraw = 0;
}

static void draw(void)
{
    settings_ui.dirty = full_redraw ? UI_APP_REDRAW : UI_APP_ROW_DIRTY;
    ui_app_draw(&settings_ui);
}

/* Write key in rc.conf, update *flag, optionally SIGHUP init and set notice. */
static int rc_toggle_setting(const char *key, int *flag, const char *on_val, const char *off_val,
                             int sighup, const char *on_msg, const char *off_msg)
{
    int next = !*flag;
    if (rc_save_notice(key, next ? on_val : off_val) < 0) return 0;
    *flag = next;
    if (sighup) kill(1, SIGHUP);
    if (next ? on_msg : off_msg) set_notice(next ? on_msg : off_msg);
    return 1;
}

/* Mode choices keep their backend's fail-closed transaction. The same rule
 * applies both when turning a service off and when removing its packages. */
static int component_turn_off(const struct module_row *s, int removing)
{
    if (s->policy == COMPONENT_CLASH && tor_choice() == 1) {
        set_notice(_("Clash is Tor's front: put Tor through bridges or off first."));
        return 0;
    }
    if (removing && s->policy == COMPONENT_TOR && *s->enabled) {
        set_notice(_("Tor is on: switch it off on the line below before removing it."));
        return 0;
    }
    if (!removing || !s->enabled || (!*s->enabled && s->policy != COMPONENT_SERVICE)) return 1;
    if (s->policy == COMPONENT_CLASH) return network_change(NULL, "off") >= 0;
    if (s->security) return security_submit(s->security, "off", NULL, NULL);
    if (s->policy == COMPONENT_TAILSCALE) {
        *s->enabled = 0;
        if (save_rc() == 0) return 1;
        *s->enabled = 1;
        return 0;
    }
    if (rc_save_notice(s->on, NULL) < 0) return 0;
    *s->enabled = 0;
    kill(1, SIGHUP);
    return 1;
}

static void row_hint_text(int idx, char *out, size_t size);

static void setting_commit(const struct setting_row *r, int slot, int dir)
{
    enum setting_id id = r->id;
    if (r->kind == SK_RANGE_RC && r->target) {
        int *p = r->target, was = *p;
        *p = base_clamp(r->step ? was + dir * r->step : !was, r->min, r->max);
        if (save_rc() < 0) *p = was;
        else if (apply_all() < 0) noticef(_("Saved to %s; not in effect: %s."), RC_CONF, apply_why);
        else noticef(_("Saved to %s and applied."), RC_CONF);
        return;
    }
    if (r->kind == SK_CYCLE_RC && r->size) {
        char *cfg = r->target;
        const char *label = _(r->label);
        load_drm_cards();
        int match = drm_card_match_index(cfg), n = 1 + ndrm_cards;
        if (ndrm_cards == 0 && match == -1) { noticef(_("%s: no DRM cards found; keeping auto."), label); return; }
        int cur = match == -1 ? 0 : match >= 0 ? match + 1 : -1;
        int next = cur < 0 ? (dir > 0 ? 0 : n - 1) : (cur + (dir > 0 ? 1 : n - 1)) % n;
        const char *val = next == 0 ? "auto" : drm_cards[next - 1].name;
        if (rc_save_notice(r->key, val) < 0) return;
        base_copy_z(cfg, r->size, val);
        char shown[128];
        drm_card_label(cfg, shown, sizeof shown);
        noticef(_("%s: %s (takes effect on next start)."), label, shown);
        return;
    }
    if (r->kind == SK_BOOL_RC && r->key && r->options) {
        int *flag = r->target;
        const struct setting_option *on = &r->options[1], *off = &r->options[0];
        if (!rc_toggle_setting(r->key, flag, on->wire, off->wire, r->flags & SF_HUP,
                               (r->flags & SF_TB) || !on->notice ? NULL : _(on->notice),
                               (r->flags & SF_TB) || !off->notice ? NULL : _(off->notice))) return;
        if (r->flags & SF_BOOT) make_boot_image();
        else if (r->flags & SF_TB) { if (submit_tb_sync()) set_notice(_(*flag ? on->notice : off->notice)); }
        else if (r->flags & SF_SSH) ssh_reload_service();
        else if (r->flags & SF_SEARCH) base_signal_programs("locachy-searchd", SIGHUP);
        else if (r->flags & SF_BAR) base_signal_programs("locachy-bar", SIGHUP);
        else if (!on->notice && !off->notice) noticef(_("Saved to %s."), RC_CONF);
        return;
    }
    if (r->module_id) {
        const struct module_row *s = module_row_id(r->module_id);
        if (pkg_busy_notice()) return;
        if (r->kind == SK_SERVICE_COMPONENT) {
            const struct module *m = module_find(s->id);
            if (!m) {
                noticef(_("%s: not in %.200s%s%.160s."), s->id, MODULES_JSON_PATH, modules_error[0] ? ": " : "", modules_error);
                return;
            }
            int install = (!module_installed(m) && (dir > 0 || !module_present(m)));
            if (!install && !component_turn_off(s, 1)) return;
            if (s->policy == COMPONENT_FACE) {
                char cam[32];
                if (install && !camera(cam, sizeof cam)) {
                    set_notice(_("No camera: face recognition needs one (an infrared one, as for Windows Hello)."));
                    return;
                }
                module_job_alt(m, install, dlib_package(0), install ? dlib_package(face_cuda()) : dlib_package(1));
            } else module_job(m, install);
            return;
        }
        int *flag = s->enabled;
        if (s->security && lock_high) { set_notice(_(lock_high_unlock)); return; }
        if ((s->policy != COMPONENT_SERVICE || !*flag) && !component_installed(s)) { set_notice(_(s->not_installed)); return; }
        if (s->security) {
            security_submit(s->security, *flag ? "off" : "on", NULL, _(*flag ? s->off_msg : s->on_msg));
        } else if (s->policy == COMPONENT_TAILSCALE) {
            *flag = !*flag;
            if (save_rc() < 0) { *flag = !*flag; return; }
            ts_status_at = -100.0; tailscale_line[0] = '\0';
            set_notice(_(*flag ? s->on_msg : s->off_msg));
        } else {
            const char *service = module_rc_value(s->id, s->on);
            if (!*flag && !service[0]) { noticef(_("%s: no %s line in %.200s."), s->id, s->on, MODULES_JSON_PATH); return; }
            if (rc_toggle_setting(s->on, flag, service, NULL, 1, _(s->on_msg), _(s->off_msg))) static_text_dirty = 1;
        }
        return;
    }
    if (r->options && r->key) {
        int *value = r->target, i = 0;
        while (i < r->noptions && r->options[i].value != *value) i++;
        const struct setting_option *next = &r->options[(i + dir + r->noptions) % r->noptions];
        if (r->select_option) { r->select_option(r, next); return; }
        if (rc_save_notice(r->key, next->wire) < 0) return;
        *value = next->value;
        if (id == SR_CIRC) {
            tp_scroll_seen = 1;
            if (rc_has("touchpad_circular")) rc_set("touchpad_circular", NULL);
            entries_dirty = 1;
        }
        if (r->flags & SF_HUP) kill(1, SIGHUP);
        if (r->flags & SF_BAR) base_signal_programs("locachy-bar", SIGHUP);
        if ((r->flags & SF_CIRCULAR) && apply_circular() < 0) { noticef(_("Cannot write %s."), LOCAL_QUIRKS); return; }
        if (r->flags & SF_LABWC) apply_labwc();
        if (next->notice && (!(r->flags & SF_TB) || submit_tb_sync())) set_notice(_(next->notice));
        if (id == SR_POWER_PROFILE) {
            if (gpu_power_method[0] && !strcmp(gpu_power_mode, "auto") && !gpu_power_job)
                (void)submit_job("gpu-power-apply", NULL, &gpu_power_job, "%s", NULL);
            noticef(_("Power profile: %s."), _(next->label));
        }
        return;
    }
    if (r->adjust) r->adjust(dir);
    else if (r->adjust_slot) r->adjust_slot(slot, dir);
    else commit_domain(r, slot, dir);
}

/* Restore the chosen RC value if publishing the clickpad rules fails. */
static void apply_click_choice(const struct setting_row *r, const struct setting_option *next)
{
    int previous = clicks, pads = 0;
    if (rc_save_notice(r->key, next->wire) < 0) return;
    clicks = next->value;
    char *before = quirks_sections(CLICKS_SECTION);
    if (apply_clicks(&pads) < 0) {
        free(before);
        clicks = previous;
        rc_set(r->key, r->options[previous].wire);
        noticef(_("Cannot write %s."), LOCAL_QUIRKS);
        return;
    }
    char *after = quirks_sections(CLICKS_SECTION);
    int restart = !before || !after || strcmp(before, after) != 0;
    free(before);
    free(after);
    apply_labwc();
    const char *what = clicks == CLICKS_TAP ? _("Touchpads click when tapped or pressed") :
                       clicks == CLICKS_PRESS ? _("Touchpads click when pressed, not when tapped") :
                       pads ? _("Touchpads only point; separate buttons still click") :
                       _("Touchpads do not tap; none here clicks by pressing its surface");
    noticef(restart ? _("%s: programs after home, the shared display from its next start.") :
        _("%s: programs after home, the shared display at once."), what);
    if (clicks != CLICKS_TAP && !pads && !scan_pointing_devices(0)) {
        size_t n = strlen(notice);
        snprintf(notice + n, sizeof notice - n, " %s",
                 _("No standard touchpad detected; HID mouse-emulated touchpads handle tapping in hardware."));
    }
}

static void commit_domain(const struct setting_row *r, int slot, int dir)
{
    enum setting_id id = r->id;
    if (r->security) {
        int on = !*(int *)r->target;
        const char *blocked = NULL;
        if (id == SR_AUTO_LOCK && lock_high) blocked = N_("Not changed: the high threat level requires automatic locking.");
        else if (id == SR_LOGIN && on && tpm_bound)
            blocked = N_("Not changed: the TPM opens the disk at power-on, so the lock at boot must stay. Unbind the TPM first.");
        else if (id == SR_LOCK_MODE && on && !auto_lock)
            blocked = N_("Not changed: the high threat level keeps automatic locking. Turn Auto-lock on first.");
        else if (id == SR_DURESS_ENABLE && on) {
            load_duress_status();
            if (!duress_pw_set || !duress_luks) blocked = N_("Duress needs the duress password set and an encrypted disk.");
        }
        if (blocked) { set_notice(_(blocked)); return; }
        const char *notice_key = id == SR_LOGIN && on && auto_lock
            ? N_("At boot: home at once (the lock key and auto-lock still lock).") : r->options[on].notice;
        const char *msg = _(notice_key);
        int boot = !!(r->flags & SF_SECURITY_BOOT);
        security_submit(r->security, r->options[on].wire, boot ? msg : NULL, boot ? NULL : msg);
        return;
    }
    if (r->presets || (r->key && r->step)) {
        int grace = id == SR_LOCK_GRACE, blank = id == SR_BLANK_AFTER, decimal = !!(r->flags & SF_DECIMAL);
        if (grace && lock_high) { set_notice(_("Not changed: at the high threat level every lock asks for the password.")); return; }
        int *value = r->target;
        double current = decimal ? *(double *)r->target : *value;
        int val = r->presets ? cycle_numeric_choice(current, r->presets, r->npresets, dir, 0) :
                              base_clamp(*value + r->step * dir, r->min, r->max);
        if (rc_save_int(r->key, val) < 0) return;
        if (decimal) *(double *)r->target = val;
        else *value = val;
        if (r->explicit_value) {
            int was_set = *r->explicit_value;
            *r->explicit_value = 1;
            if (apply_circular() < 0) {
                *value = (int)current;
                *r->explicit_value = was_set;
                if (was_set) rc_save_int(r->key, *value); else rc_set(r->key, NULL);
                noticef(_("Cannot write %s."), LOCAL_QUIRKS);
                return;
            }
        }
        if (r->flags & SF_HUP) kill(1, SIGHUP);
        if (r->flags & SF_BAR) base_signal_programs("locachy-bar", SIGHUP);
        if (r->saved) noticef(_(r->saved), val);
        else if (decimal) {
            load_repos();
            if (val <= 0) set_notice(_("Mirrors are ranked by hand only (Enter on Mirrors ranks them now)."));
            else noticef(P_("Mirrors are ranked again every %d day.", "Mirrors are ranked again every %d days.", val), val);
        }
        else if (blank) noticef(_("Saved to %s."), RC_CONF);
        else if (grace && !val) set_notice(_("Every lock asks for the password at once."));
        else if (grace) noticef(P_("After an idle lock, a key or the pointer within %d second unlocks it "
                                   "without the password. The lock key, the lid and sleep always ask.",
                                   "After an idle lock, a key or the pointer within %d seconds unlocks it "
                                   "without the password. The lock key, the lid and sleep always ask.", val), val);
        else if (val) noticef(!auto_lock && !lock_high ?
            P_("Idle lock set to %d min (off until Auto-lock is turned on).",
               "Idle lock set to %d min (off until Auto-lock is turned on).", val) :
            P_("Locked after %d min without input (on the shared display, not while a video plays).",
               "Locked after %d min without input (on the shared display, not while a video plays).", val), val);
        else set_notice(!auto_lock && !lock_high ? _("Never locked for want of input (auto-lock is off).") :
                        _("Never locked for want of input (the lock key and the lid still lock)."));
        return;
    }
    switch (id) {
    case SR_TS_ACCOUNT: {
        const char *state = tailscale_status();
        if (dir > 0 && (!strcmp(state, _("logged out  (Enter: log in with a QR code)")) ||
                        !strcmp(state, _("stopped  (Enter: connect)")))) {
            tailscale_login();
            ts_status_at = -100.0;
            tailscale_line[0] = '\0';
        } else noticef(_("Tailscale: %.140s."), state);
        return;
    }
    case SR_CL_MODE: {
        const struct module_row *clash = module_row_id("clash");
        if (pkg_busy_notice()) return;
        if (!module_id_installed(clash->id)) { set_notice(_(clash->not_installed)); return; }
        int now = !clash_on ? 0 : clash_proxy ? 2 : 1, next = (now + (dir > 0 ? 1 : 2)) % 3;
        if (next == 0 && !component_turn_off(clash, 0)) return;
        static const char *const modes[] = { "off", "tun", "proxy" };
        if (network_change(NULL, modes[next]) < 0) return;
        cl_status_at = -100.0;
        clash_line[0] = '\0';
        set_notice(next == 0 ? (tor_on ? _("Clash off: the network goes through Tor alone.") : _("Clash off: the network goes direct.")) :
                   next == 1 ? _("Clash TUN: every container on the network goes through it.") :
                   _("Clash, its port only: containers started from now on are told of it (start running ones again)."));
        return;
    }
    case SR_TR_MODE: {
        if (pkg_busy_notice()) return;
        if (!tor_installed()) { set_notice(_(module_row_id("tor")->not_installed)); return; }
        int now = tor_choice(), next = now;
        do { next = (next + (dir > 0 ? 1 : 2)) % 3; } while (next != now &&
            !((next == 0) || (next == 1 && module_id_installed("clash") && clash_on) ||
              (next == 2 && tor_nbridges > 0 && module_id_installed("tor"))));
        if (next == now) {
            set_notice(_("Tor never goes out directly: switch Clash on, or add a bridge line "
                         "(obfs4 or WebTunnel) with lyrebird installed."));
            return;
        }
        static const char *const fronts[] = { "off", "mihomo", "bridges" };
        if (network_change(fronts[next], NULL) == 0)
            set_notice(next == 0 ? _("Tor off: the network goes direct.") :
                       next == 1 ? _("Tor through Clash: all the network goes through Tor; Clash carries Tor only.") :
                       _("Tor through bridges: all the network goes through Tor, Tor through the bridges."));
        tr_status_at = -100.0;
        tor_line[0] = '\0';
        return;
    }
    case SR_NW: {
        struct net *n = &nets[slot];
        int mac = (n->mac + (dir < 0 ? NMAC_MODES - 1 : 1)) % NMAC_MODES;
        char *const argv[] = { "/usr/bin/nmcli", "connection", "modify", n->uuid, n->property, (char *)mac_modes[mac], NULL };
        if (base_run_status(argv, 0) != 0) { noticef(_("Could not change %.60s (nmcli)."), n->name); return; }
        n->mac = mac; n->named = 1;
        noticef(mac == 1 ? _("%.60s: a new MAC address each time, from when it next connects.") :
                mac == 2 ? _("%.60s: the card's real MAC address, from when it next connects.") :
                _("%.60s: its own MAC address, the same each time, from when it next connects."), n->name);
        return;
    }
    case SR_MAC_DEFAULT: {
        int mac = (mac_default + (dir < 0 ? NMAC_MODES - 1 : 1)) % NMAC_MODES;
        if (mac == 0) {
            if (unlink(NM_MAC_CONF) < 0 && errno != ENOENT) { noticef(_("Cannot write %s."), NM_MAC_CONF); return; }
        } else {
            char text[320];
            int len = snprintf(text, sizeof text,
                               "# Written by settings (MAC on new networks): the MAC address of a network\n"
                               "# that names none of its own (30-locachy-network.conf: stable).\n[connection]\n"
                               "wifi.cloned-mac-address=%s\nethernet.cloned-mac-address=%s\n", mac_modes[mac], mac_modes[mac]);
            if (conf_write_atomic(NM_MAC_CONF, text, (size_t)len, 0644) < 0) { noticef(_("Cannot write %s: %s."), NM_MAC_CONF, strerror(errno)); return; }
        }
        mac_default = mac;
        for (int i = 0; i < nnets; i++) if (!nets[i].named) nets[i].mac = mac;
        static char *const reload_argv[] = { "/usr/bin/nmcli", "general", "reload", "conf", NULL };
        noticef(base_run_status(reload_argv, 0) != 0
                ? _("Saved MAC policy (%s), but nmcli reload failed; applies when NetworkManager restarts.")
                : _("New networks, and saved ones that name none: %s, from when they next connect."),
                _(mac_labels[mac_default]));
        return;
    }
    case SR_LINK: {
        char *const argv[] = { SETUP, "debug-link", link_on ? "off" : "on", NULL };
        int status = base_run_status(argv, 0);
        if (status != 0) {
            noticef(_("locachy-setup debug-link %s failed (status %d)."),
                link_on ? "off" : "on", status >= 0 && status < 128 ? status : -1);
            return;
        }
        link_on = !link_on;
        kill(1, SIGHUP);
        noticef(link_on ? _("Debug cable link on: %.20s is kept for it.") :
            _("Debug cable link off: %.20s is NetworkManager's again (the network restarts)."),
            link_dev[0] ? link_dev : _("the port"));
        return;
    }
    case SR_FC_ENGINE: {
        if (pkg_busy_notice()) return;
        if (access(NVIDIA_DRIVER, R_OK) != 0) { set_notice(_("CUDA needs an NVIDIA GPU with NVIDIA's driver loaded (nvidia or nvidia-open); here faces are computed on the CPU.")); return; }
        int cuda = !face_cuda();
        if (rc_save_notice("face_dlib", cuda ? "cuda" : "cpu") < 0) return;
        base_copy_z(face_dlib, sizeof face_dlib, cuda ? "cuda" : "cpu");
        if (dlib_installed() && dlib_installed() != cuda + 1) {
            char swap[64];
            snprintf(swap, sizeof swap, "%s %s", dlib_package(!cuda), dlib_package(cuda));
            start_pkg_job("swap", swap);
            noticef(cuda ? _("Faces on the NVIDIA GPU: building %s (with cuda and cudnn: about 2.9 GiB to download).") :
                    _("Faces on the CPU: building %s."), dlib_package(cuda));
        } else {
            set_notice(cuda ? _("Faces will be computed on the NVIDIA GPU (cuda and cudnn: about 2.9 GiB to download when installed).") :
                       _("Faces will be computed on the CPU."));
        }
        return;
    }
    case SR_FC_CAMERA:
        set_notice(!module_complete(module_find("howdy")) ? _("howdy is not installed.") :
                   next_face_camera(dir) < 0 ? _("No V4L2 capture camera found.") :
                   _("Enter: test this camera and save it if usable; Automatic tests infrared candidates."));
        return;
    case SR_LANG: {
        if (!nlanguages) find_languages();
        int next = (current_language() + (dir < 0 ? nlanguages - 1 : 1)) % nlanguages;
        char value[32], lconf[64];
        snprintf(value, sizeof value, "%s.UTF-8", languages[next]);
        if (rc_save_notice("language", next ? value : NULL) < 0) return;
        snprintf(lconf, sizeof lconf, "LANG=%s\n", next ? value : "en_US.UTF-8");
        if (conf_write_atomic("/etc/locale.conf", lconf, strlen(lconf), 0644) < 0) {
            noticef(_("Cannot write %s: %s."), "/etc/locale.conf", strerror(errno));
            return;
        }
        base_language_reload();
        invalidate_translated_caches();
        kill(1, SIGHUP);
        noticef(_("Language: %s."), language_name(languages[next]));
        return;
    }
    case SR_BRI: {
        int bcur = 0, bmax = 0;
        if (base_brightness_get(&bcur, &bmax) < 0 || bmax <= 0) { set_notice(_("No controllable backlight on this display.")); return; }
        int step = bmax >= 20 ? (bmax + 10) / 20 : 1, floor = bmax <= 16 ? 0 : 1;
        int next = base_clamp(dir > 0 ? bcur + step : bcur - step, floor, bmax);
        if (base_brightness_set(next, bmax) == 0) { refresh_brightness(); noticef(_("Screen brightness: %d%%."), (next * 100 + bmax / 2) / bmax); }
        else set_notice(_("Cannot set screen brightness."));
        return;
    }
    case SR_BOOT_KERNEL:
    case SR_BOOT_HEADERS:
        if (pkg_job || repos_job) { set_notice(_("Wait: a package job is still running.")); return; }
        if (id == SR_BOOT_KERNEL) {
            if (!nkernel_choices) load_kernel_choices();
            kernel_choice = (kernel_choice + dir + nkernel_choices) % nkernel_choices;
            set_notice(_("Enter: install and select this kernel; the previous kernel stays available."));
        } else {
            load_kernel_state();
            start_pkg_job("kernel", kernel_headers_declared ? "headers off" : "headers on");
            set_notice(_("Applying the headers choice through the host package manifest..."));
        }
        return;
    case SR_REPO: {
        char what[24];
        if (repos_job || pkg_job) { set_notice(repos_job ? _("Wait: the repositories' job is still running.") : _("Wait: a package job is still running.")); return; }
        snprintf(what, sizeof what, "%s=%s", repo_sections[slot], repo_on[slot] ? "off" : "on");
        start_repos_job(what);
        if (repos_job) set_notice(_("Checking the declared packages against the repositories..."));
        return;
    }
    case SR_OPT: {
        const struct module *m = opt_module(slot);
        if (!m) { noticef(_("Optional components: %s."), modules_error); return; }
        if (pkg_busy_notice()) return;
        module_job(m, (!module_installed(m) && (dir > 0 || !module_present(m))));
        opt_cache_dirty = 1;
        return;
    }
    case SR_FP_ADD: fp_next = (fp_next + dir + NFINGERS) % NFINGERS; return;
    case SR_GPU_DRIVER:
        if (gpu_driver_choice >= gpu_driver_available_choices) gpu_driver_choice = dir < 0 ? gpu_driver_available_choices - 1 : 0;
        else gpu_driver_choice = (gpu_driver_choice + (dir < 0 ? gpu_driver_available_choices - 1 : 1)) % gpu_driver_available_choices;
        noticef(_("NVIDIA driver: %s. Press Enter to apply."), gpu_driver_label());
        return;
    case SR_GPU_GSP: {
        if (job_waiting(&gpu_driver_job)) return;
        int step = dir < 0 ? NNVGSP_MODES - 1 : 1, next = (gpu_gsp_mode + step) % NNVGSP_MODES;
        if (next == NVGSP_OFF && gpu_driver_requires_gsp()) next = (next + step) % NNVGSP_MODES;
        const char *args[] = { gsp_options[next].wire, NULL };
        if (submit_job("gpu-driver-gsp", args, &gpu_driver_job, _("Could not change NVIDIA GSP policy: %s"), NULL) < 0) return;
        gpu_gsp_mode = next;
        noticef(_("Setting NVIDIA GSP firmware policy to %s..."), gsp_options[next].wire);
        return;
    }
    case SR_GPU_POWER:
    case SR_NVIDIA_POWERD: {
        int power = id == SR_GPU_POWER, next = 0;
        if (power && !gpu_power_method[0]) { set_notice(_("This machine has no GPU power control (its machine profile has none).")); return; }
        if (job_waiting(&gpu_power_job)) return;
        if (power && !ngpu_power_choices) {
            if (gpu_power_error[0]) noticef(_("Machine profile error: %s"), gpu_power_error);
            else set_notice(_("No GPU power modes: locachy-gpu-power status gave none."));
            return;
        }
        if (power) {
            int cur = gpu_power_choice_index(gpu_power_mode);
            if (cur >= 0) next = (cur + (dir < 0 ? ngpu_power_choices - 1 : 1)) % ngpu_power_choices;
        }
        const char *args[] = { power ? gpu_power_choices[next].name : nvidia_powerd_on ? "off" : "on", NULL };
        if (submit_job(power ? "gpu-power-apply" : "gpu-powerd", args, &gpu_power_job,
                       power ? _("Could not change the GPU power mode: %s") : _("Could not change the Dynamic Boost setting: %s"), NULL) < 0) return;
        if (power) { char what[160]; gpu_power_describe(next, what, sizeof what); noticef(_("Applying GPU power mode: %s..."), what); }
        else set_notice(_("Saving the NVIDIA Dynamic Boost setting..."));
        return;
    }
    case SR_SSH: {
        int next = (ssh_mode_value() + (dir > 0 ? 1 : 2)) % 3, next_on = next != 0, next_lan = next == 2;
        const struct conf_change on[] = { { "ssh_listen", next_lan ? "lan" : "tailscale" }, { "service_tailnet_ssh", TAILNET_SSH_SERVICE } };
        const struct conf_change off[] = { { "service_tailnet_ssh", NULL } };
        if (next_on ? rc_update(on, 2) < 0 : rc_update(off, 1) < 0) { noticef(_("Cannot write %s: %s."), RC_CONF, strerror(errno)); return; }
        ssh_service_on = next_on;
        if (next_on) ssh_listen_lan = next_lan;
        kill(1, SIGHUP);
        ssh_reload_service();
        set_notice(!next_on ? _("SSH server (sshd) disabled.") :
            next_lan ? (tor_on ? _("SSH server (sshd) set to LAN & Tailscale (blocked while Tor is on).") : _("SSH server (sshd) enabled on LAN & Tailscale.")) :
            !tailscale_enabled ? _("SSH server (sshd) set to Tailscale only (Tailscale is off: waiting for tailscale0).") :
            tor_on ? _("SSH server (sshd) set to Tailscale only (blocked while Tor is on).") : _("SSH server (sshd) enabled on Tailscale only."));
        return;
    }
    case SR_TABLET_MODE: {
        if (!tablet_capable) { set_notice(_("This machine has no tablet mode.")); return; }
        int next = !tablet_on;
        const char *fields[] = { "tablet", next ? "on" : "off", NULL };
        int ctl = control_fd(), sent = ctl >= 0 && control_send_fields(ctl, fields) == 0;
        if (!sent) {
            const char *rt = getenv("XDG_RUNTIME_DIR");
            char sock[256];
            if (rt && rt[0] == '/' &&
                snprintf(sock, sizeof sock, "%s/locachy-control.sock", rt) < (int)sizeof sock &&
                access(sock, F_OK) == 0 && access("/usr/local/lib/locachy/labwc-control", X_OK) == 0) {
                char *const argv[] = { "/usr/local/lib/locachy/labwc-control", "--action", "tablet", NULL };
                sent = base_run_io(argv, NULL, 0, NULL, 0, NULL, 0, 2000, 0) == 0;
            }
        }
        if (!sent) {
            set_notice(_("Cannot reach process 1 to switch tablet mode; use the Control Center on the shared display."));
            return;
        }
        tablet_on = next;
        set_notice(next ? _("Tablet mode on.") : _("Tablet mode off."));
        return;
    }
    case SR_BAT_ADAPTIVE: adjust_adaptive_charging(); return;
    case SR_CPU_OPT: {
        char cpu_cur[48] = "", cpu_lvl[48] = "";
        base_read_line("/usr/local/lib/locachy/cpu", cpu_cur, sizeof cpu_cur);
        base_read_line("/usr/local/lib/locachy/level", cpu_lvl, sizeof cpu_lvl);
        int next = !(cpu_opt_auto >= 0 ? cpu_opt_auto : (cpu_cur[0] && strcmp(cpu_cur, cpu_lvl) != 0));
        if (rc_save_notice("cpu_opt", next ? "auto" : "baseline") < 0) return;
        cpu_opt_auto = next;
        set_notice(next ? _("Saved native CPU auto-optimization; press Enter to rebuild LOCachy now.") :
                   _("Saved portable baseline ISA; press Enter to rebuild LOCachy now."));
        return;
    }
    case SR_MONITOR_MODE:
    case SR_MONITOR_SCALE:
    case SR_MONITOR_ROTATION: {
        struct monitor *m = &monitors[slot];
        if (!m_is_connected(m)) return;
        struct monitor previous = *m;
        if (id == SR_MONITOR_MODE && m->nmodes > 1) m->mode_sel = (m->mode_sel + (dir > 0 ? 1 : m->nmodes - 1)) % m->nmodes;
        else if (id == SR_MONITOR_SCALE) {
            int si = 0;
            while (si < NSCALES - 1 && scales[si] < m->scale - 0.01) si++;
            m->scale = scales[(si + (dir > 0 ? 1 : NSCALES - 1)) % NSCALES];
        } else if (id == SR_MONITOR_ROTATION) {
            m->transform = monitor_transform_step(m->transform, dir);
        }
        if (!monitor_saved()) *m = previous;
        else {
            if (id == SR_MONITOR_ROTATION && m->transform == -1 && access(MONITOR_RUNTIME_CONF, F_OK) == 0) {
                char rot[32] = "";
                on_rc("auto_rotate", rc_get("auto_rotate", rot, sizeof rot) ? rot : NULL, NULL);
                if (auto_rotate_mode == TABLET_POLICY_OFF)
                    (void)conf_kv_set(MONITOR_RUNTIME_CONF, m->name, NULL);
            }
            screen_rescale();
        }
        return;
    }
    default: {
        char h[sizeof notice];
        row_hint_text(selected, h, sizeof h);
        if (h[0]) set_notice(h);
        return;
    }
    }
}

static void row_hint_text(int idx, char *out, size_t size)
{
    out[0] = '\0';
    const struct setting_row *r = setting_row_at(idx);
    if (!r) return;
    enum setting_id id = r->id;
    if (r->repo_action && (repos_job || pkg_job))
        base_copy_z(out, size, repos_job ? _("Wait: the repositories' job is still running.") : _("Wait: a package job is still running."));
    else if (r->hint) base_copy_z(out, size, _(r->hint_flag && *r->hint_flag ? r->alternate_hint : r->hint));
    else if (id == SR_TS_ACCOUNT)
        snprintf(out, size, _("Tailscale: %.140s."), net_row_text("tailscale", module_id_installed("tailscale"),
                                                                    tailscale_enabled, tailscale_line, tailscale_status));
    else if (id == SR_CLICKS && clicks != CLICKS_TAP && !scan_pointing_devices(0))
        base_copy_z(out, size, _("No standard touchpad detected; HID mouse-emulated touchpads handle tapping in hardware."));
    else if (id == SR_TABLET_MODE && !tablet_capable) base_copy_z(out, size, _("This machine has no tablet mode."));
    else if (id == SR_TABLET_INPUT && !internal_input_cfg[0]) base_copy_z(out, size, _("No built-in devices are declared in the machine profile (internal_input)."));
    else if (id == SR_TZ) base_copy_z(out, size, tz_auto && tor_on ? _("Automatic paused: Tor carries the network, so ipinfo.io is not asked. Enter: choose a zone.") : _("Enter: choose the time zone."));
    else if (id == SR_BAT_FULL) { const char *why = power_full_unavailable(); base_copy_z(out, size, why ? why : _("Enter: allow a full charge until unplugged or for up to 24 hours.")); }
    else if (id == SR_BAT_THRESH && power_charge_managed()) base_copy_z(out, size, _("Manual thresholds are saved but not applied while charging is managed."));
    else if (id == SR_WIN_STATUS) base_copy_z(out, size, winmaint_created ? _("Enter, twice: reclaim the Windows partition and return its space.") :
        winmaint_shrink_armed && !winmaint_unfinalized_disk[0] ? _("Enter, twice: cancel the armed offline shrink plan.") :
        _("Enter: create the Maintenance Windows partition with the size above."));
}

static void row_hint(void)
{
    const struct setting_row *r = setting_row_at(selected);
    if (!r) return;
    enum setting_id id = r->id;
    if (r->kind == SK_SERVICE_COMPONENT) {
        int present, complete;
        const struct row_ref *ref = setting_ref(selected);
        component_state(r, ref ? ref->slot : 0, &present, &complete);
        set_notice(complete ? _("Installed   Delete, twice: remove it") :
            present ? _("Enter: install the rest   Delete, twice: remove it") : _("Enter: install it"));
    } else if (setting_picker(selected)) set_notice(_("Enter, then Left/Right: choose   Enter again: do it"));
    else if (id == SR_COMPUTE_STORAGE) {
        noticef("%s   ", _("Enter: edit"));
        size_t len = strlen(notice);
        row_hint_text(selected, notice + len, sizeof notice - len);
    } else if (setting_opens(r) || setting_readonly(selected)) {
        char hint[512];
        row_hint_text(selected, hint, sizeof hint);
        set_notice(hint[0] ? hint : _("Enter: open it"));
    } else if (r->hint && (id == SR_BAT_ADAPTIVE || id == SR_STORAGE_VOLS || id == SR_WINISO_LANG)) set_notice(_(r->hint));
    else set_notice(_("Enter, then Left/Right: change it   Enter again: done"));
}

static void picker_cancel(void)
{
    const struct setting_row *r = setting_row_at(selected);
    if (!r) return;
    if (r->id == SR_FC_CAMERA) { face_choice_loaded = 0; load_face_camera(); }
    else if (r->id == SR_BOOT_KERNEL) kernel_choice = 0;
    else if (r->id == SR_GPU_DRIVER) gpu_driver_choice = gpu_driver_default;
}

static int action_domain(const struct setting_row *r, int slot, int key)
{
    enum setting_id id = r->id;
    int enter = key == '\n', del = key == K_DEL;
    int sc = key > 0 && key <= UCHAR_MAX ? tolower((unsigned char)key) : key;
    if (enter && r->source) { change_source_field(r->source, r->flags & SF_BRANCH); return 1; }
    if (enter && r->tool) { run_term_spec(r->tool); return 1; }
    if (enter && r->enter) { r->enter(); return 1; }
    if (del && r->remove) { r->remove(); return 1; }
    if (r->shortcut && sc == r->shortcut_key) { r->shortcut(); return 1; }
    if (enter && id == SR_TS_ACCOUNT) setting_commit(r, slot, 1);
    else if (del && id == SR_WP) {
        if (rc_save_notice("wallpaper", NULL) == 0) { wallpaper_path[0] = '\0'; set_notice(_("No wallpaper; the shared display shows that when it is next shown.")); }
    } else if (enter && id == SR_SYSTEM_KEYMAP) pick_keymap(NULL);
    else if ((enter || del) && id == SR_KB) {
        if (enter) pick_keymap(&keyboards_seen[slot]); else set_keyboard_keymap(&keyboards_seen[slot], NULL);
    } else if (enter && (id == SR_BOOT_KERNEL || id == SR_CPU_OPT || r->repo_action)) {
        if (pkg_job || repos_job) set_notice(r->repo_action && repos_job ? _("Wait: the repositories' job is still running.") : _("Wait: a package job is still running."));
        else if (id == SR_BOOT_KERNEL) {
            char args[96];
            snprintf(args, sizeof args, "select %s", nkernel_choices ? kernel_choices[kernel_choice] : boot_kernel);
            start_pkg_job("kernel", args);
            set_notice(_("Applying the kernel choice through the host package manifest..."));
        } else if (id == SR_CPU_OPT) {
            start_pkg_job("rebuild", "--force");
            set_notice(pkg_job ? _("Rebuilding LOCachy with the selected CPU optimization in background...") : _("Cannot start rebuild job."));
        } else {
            start_repos_job(r->repo_action);
            if (repos_job) set_notice(_(r->repo_queued));
        }
    } else if ((id == SR_TPM && enter) || (id == SR_SB && (enter || sc == 'm'))) {
        if (id == SR_TPM && tpm_high_refused()) return 1;
        if (access("/usr/local/bin/locachy-tpm", X_OK) != 0) { noticef(_("%s is not installed."), "locachy-tpm"); return 1; }
        if (id == SR_TPM && login_skip) { set_notice(_("Not bound: with no lock at boot, anyone who turns it on would be in. Turn the boot lock on first.")); return 1; }
        char *const bind[] = { "/usr/local/bin/locachy-tpm", "enroll", NULL };
        int st = id == SR_TPM ? in_term(bind) : run_in_term_tool(NULL,
            enter ? "/usr/local/bin/locachy-tpm secure-boot --enroll" : "/usr/local/bin/locachy-tpm secure-boot --enroll --microsoft",
            NULL, NULL, NULL);
        load_tpm_status();
        if (id == SR_TPM) noticef(st == 0 ? _("%s done.") : _("%s did not finish."), "locachy-tpm enroll");
        else if (st != 0) noticef(_("%s did not finish."), "locachy-tpm secure-boot");
        else set_notice(tpm_pending ? _("Secure Boot keys enrolled. At the next start the passphrase is asked once; the TPM is bound to the new keys then.") :
                        _("Secure Boot keys enrolled; turn Secure Boot on in the firmware if it does not come on by itself."));
    } else if (del && id == SR_TPM && (lock_high || access("/usr/local/bin/locachy-tpm", X_OK) == 0)) {
        if (tpm_high_refused()) repeat_reset();
        else if (repeat_confirm(REP_TPM_CLEAR, "tpm-clear", NULL, _("Delete again: unbind TPM disk auto-unlock (boot will ask passphrase)."))) {
            (void)submit_job("tpm-clear", NULL, &tpm_job, "%s", NULL);
        }
    } else if (del && id == SR_DURESS && access(LOCACHY_DURESS, X_OK) == 0) duress_clear_row();
    else if (enter && id == SR_FP_ADD) {
        if (module_id_installed("fprintd")) enroll_finger(fingers[fp_next]);
        else set_notice(_("fprintd is not installed: the Fingerprint reader line installs it."));
    } else if (enter && (id == SR_FC_ADD || id == SR_FC_IR)) {
        const char *user = user_name();
        int add = id == SR_FC_ADD;
        if (!module_complete(module_find("howdy")) || !user || (!add && access(IR_EMITTER, X_OK) != 0))
            noticef(_("%s is not installed."), add ? "howdy" : "linux-enable-ir-emitter");
        else {
            char *const howdy_add[] = { FACE_CAMERA_TOOL, "add", "--user", (char *)user, "--interactive", NULL };
            char *const emitter[] = { IR_EMITTER, "configure", NULL };
            int st = in_term(add ? howdy_add : emitter);
            noticef(st == 0 ? _("%s done.") : _("%s did not finish."), add ? "howdy add" : "linux-enable-ir-emitter configure");
            load_faces();
        }
    } else if (del && ((id == SR_FC_LIST && module_complete(module_find("howdy"))) || (id == SR_FP_LIST && module_id_installed("fprintd")))) {
        int is_face = id == SR_FC_LIST;
        const char *user = user_name();
        char ask[160], buf[1024];
        snprintf(ask, sizeof ask, is_face ? _("Delete again: forget every face of %.40s.") : _("Delete again: delete every fingerprint of %.40s."), user ? user : _("the user"));
        if (repeat_confirm(is_face ? REP_FACE_DELETE : REP_FP_DELETE, is_face ? "face" : "fp", NULL, ask)) {
            char *const f_argv[] = { HOWDY, "-U", (char *)user, "-y", "clear", NULL };
            char *const p_argv[] = { "/usr/bin/fprintd-delete", (char *)user, NULL };
            int rc = user ? run_command_status(is_face ? f_argv : p_argv, buf, sizeof buf, 10000) : -1;
            if (is_face) load_face_models(); else load_fingers();
            if (rc != 0) noticef(is_face ? _("Could not clear faces (howdy exited %d).") : _("Could not delete fingerprints (fprintd-delete exited %d)."), rc);
            else noticef(is_face ? _("Faces: %.100s.") : _("Fingerprints: %.100s."), is_face ? face_models : fp_enrolled);
        }
    } else if (enter && id == SR_RCLONE_CONFIG) {
        if (!module_id_installed("rclone")) set_notice(_("rclone is not installed: the Cloud drives installed line installs it."));
        else {
            char relogin[256];
            rclone_status_summary(NULL, 0, relogin, sizeof relogin);
            char *const config[] = { RCLONE_SERVICE, "--config", NULL };
            char *const reconnect[] = { RCLONE_SERVICE, "--reconnect", relogin, NULL };
            int st = in_term(relogin[0] ? reconnect : config);
            load_static_text(ST_CLOUD);
            set_notice(st == 0 ? _("rclone config done.") : _("rclone config did not finish."));
        }
    } else if (enter && (id == SR_GPU_MUX || id == SR_GPU_DGPU)) gpu_graphics_action(selected);
    else if (id == SR_VM_APPS) {
        if (enter) vm_app_start_row(slot);
        else if (sc == 'e') { repeat_reset(); vm_app_form(&vm_apps[slot]); entries_dirty = full_redraw = 1; }
        else if (sc == 's') vm_app_stop_row(slot);
        else if (del) vm_app_remove_row(slot);
        else return 0;
    } else if (id == SR_STORAGE_VOLS) {
        if (sc == 'm' || sc == 'a') storage_toggle_vol(slot, sc == 'a');
        else if (del) storage_remove_row(slot);
        else return 0;
    } else if ((enter || del) && id == SR_AUR_PROVIDER) {
        clear_aur_provider(slot);
    } else return 0;
    return 1;
}

static int setting_dispatch(int key)
{
    const struct setting_row *r = setting_row_at(selected);
    const struct row_ref *ref = setting_ref(selected);
    /* Polling jobs can refresh a provider before the next paint. Never apply
     * a key intended for a row that moved or disappeared in the old frame. */
    if (r && ref) {
        char buf[KEYS_ID_SIZE];
        if (ref->slot >= provider_count(r->provider) ||
            strcmp(ref->identity, provider_identity(r->provider, ref->slot, buf, sizeof buf))) {
            entries_dirty = full_redraw = 1; editing = 0; repeat_reset();
            return 1;
        }
    }
    int slot = ref ? ref->slot : 0, picker = r && r->kind == SK_PICKER;
    int component = r && r->kind == SK_SERVICE_COMPONENT;
    int dir = key == K_LEFT || key == '-' ? -1 : key == K_RIGHT || key == '+' || key == '=' ? 1 : 0;
    if (editing) {
        if (dir && r && !setting_readonly(selected)) { setting_commit(r, slot, dir); return 1; }
        editing = 0;
        if (key == '\n' && picker) return action_domain(r, slot, key);
        if (key == 27 || key == '\n' || key == ' ') {
            if (key == 27 && picker) picker_cancel();
            set_notice(_(default_notice));
            return 1;
        }
    }
    if (key == K_LEFT || key == '\t' || key == 27) { in_page = 0; return 1; }
    if (key == K_UP || key == K_DOWN || key == K_PGUP || key == K_PGDN || key == K_BOL || key == K_EOL) {
        page_move(key == K_UP ? -1 : key == K_DOWN ? 1 : key == K_PGUP ? -page_rows() :
                  key == K_PGDN ? page_rows() : key == K_BOL ? -nentries : nentries);
        row_hint();
        return 1;
    }
    if (!r) return 0;
    if (dir) { row_hint(); return 1; }
    if (component && (key == '\n' || key == K_DEL)) {
        int present, complete;
        component_state(r, slot, &present, &complete);
        if (pkg_job || repos_job) setting_commit(r, slot, 1);
        else if (key == '\n') { if (complete) row_hint(); else setting_commit(r, slot, 1); }
        else if (!present) set_notice(_("Not installed: Enter installs it."));
        else {
            char id[KEYS_ID_SIZE + 16];
            snprintf(id, sizeof id, "%d:%s", r->id, ref ? ref->identity : "");
            if (repeat_confirm(REP_COMPONENT, id, NULL, _("Delete again: remove it, with what only it needs.")))
                setting_commit(r, slot, -1);
        }
        return 1;
    }
    if ((key == K_DEL || key == '\n') && r->kind == SK_KEY_CAPTURE) {
        int ime = r->provider == SP_IME;
        const char *label = _(ime ? ime_key_labels[slot] : r->label), *name = ime ? ime_key_names[slot] : r->key;
        char *value = ime ? ime_keys[slot] : r->target;
        int (*apply)(void) = ime ? reread_ime_keys : r->apply;
        if (key == '\n') choose_key(label, name, value, ime ? sizeof ime_keys[slot] : r->size, ime, apply);
        else if (rc_save_notice(name, "") == 0) {
            value[0] = '\0';
            int applied = apply ? apply() : 0;
            if (r->id == SR_LOCK_KEY) set_notice(auto_lock ? _("No lock key: auto-lock still locks.") : _("No lock key."));
            else if (applied < 0) noticef(ime ? _("%s: none, saved; not in effect: %s.") : _("%s: saved; not in effect: %s."), ime ? label : _(r->note), apply_why);
            else noticef(ime ? _("%s: none, saved and applied.") : _("%s: saved and applied."), ime ? label : _(r->note));
        }
        return 1;
    }
    if (key == '\n' || key == ' ') {
        int readonly = setting_readonly(selected);
        if (picker || (!setting_opens(r) && !readonly && !component)) {
            editing = 1;
            set_notice(picker ? _("Left/Right: choose   Enter: do it   Esc: leave it") : _("Left/Right: change   Enter or Esc: done"));
            return 1;
        }
        if (key == ' ' || readonly) { row_hint(); return 1; }
    }
    return action_domain(r, slot, key);
}

static int open_page(const char *name)
{
    static const struct { const char *name; int category; enum setting_id selected; } pages[] = {
        { "network", CAT_NETWORK, SR_COUNT }, { "power", CAT_POWER, SR_COUNT }, { "devices", CAT_DEVICES, SR_BT },
        { "date-time", CAT_TIME, SR_TZ }, { "hardware", CAT_SYSTEM, SR_HWINFO }, { "storage", CAT_STORAGE, SR_COUNT },
        { "compute", CAT_COMPUTE, SR_COUNT }, { "users", CAT_USERS, SR_COUNT }, { "software", CAT_SOFTWARE, SR_COUNT },
        { "control-center", CAT_APPEARANCE, SR_CONTROL_CENTER },
    };
    for (size_t i = 0; i < sizeof pages / sizeof *pages; i++) {
        if (strcmp(name, pages[i].name) != 0) continue;
        show_category(pages[i].category, 1);
        selected = pages[i].selected == SR_COUNT ? first_setting() : (int)pages[i].selected;
        editing = 0;
        full_redraw = 1;
        return 1;
    }
    return 0;
}

static int request_fd = -1;

static void request_open(void)
{
    const char *s = getenv("LOCACHY_REQUEST_FD");
    char *end = NULL;
    long fd = s ? strtol(s, &end, 10) : -1;
    unsetenv("LOCACHY_REQUEST_FD");
    if (!s || !end || *end || fd < 3 || fd > 1023 || fcntl((int)fd, F_GETFD) < 0) return;
    fcntl((int)fd, F_SETFD, FD_CLOEXEC);
    fcntl((int)fd, F_SETFL, fcntl((int)fd, F_GETFL) | O_NONBLOCK);
    request_fd = (int)fd;
}

static void requests(void)
{
    static char line[128];
    static size_t have;
    while (request_fd >= 0) {
        ssize_t n = read(request_fd, line + have, sizeof line - 1 - have);
        if (n < 0 && errno == EINTR) continue;
        if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) { close(request_fd); request_fd = -1; break; }
        if (n < 0) break;
        have += (size_t)n;
        char *nl;
        while ((nl = memchr(line, '\n', have)) != NULL) {
            *nl = '\0';
            if (strncmp(line, "page ", 5) == 0) open_page(line + 5);
            size_t used = (size_t)(nl - line) + 1;
            memmove(line, nl + 1, have - used);
            have -= used;
        }
        if (have == sizeof line - 1) have = 0;
    }
}

static int exec_term_window(void *arg)
{
    char *const *call = arg;
    const char *arg0 = call[1] ? call[1] : call[0], *base = strrchr(arg0, '/');
    base = base && base[1] ? base + 1 : arg0;
    unsetenv("LOCACHY_WINDOW_READY_FD");
    unsetenv("LOCACHY_REQUEST_FD");
    char id[96];
    snprintf(id, sizeof id, "settings-terminal-%d", (int)getpid());
    setenv("LOCACHY_WINDOW_APP_ID", id, 1);
    setenv("LOCACHY_WINDOW_TITLE", strcmp(base, "sh") == 0 ? "Settings" : base, 1);
    execv(call[0], call);
    return 127;
}

static void settings_poll_jobs(int force)
{
    static double last_poll = -10.0;
    double now = uptime();
    if (!force && now - last_poll < 0.5) return;
    last_poll = now;
    unsigned before = settings_jobs_mask();
    adopt_jobs();
    poll_settings_jobs(NULL);
    if (before != settings_jobs_mask()) entries_dirty = full_redraw = 1;
}

static void refresh_peer_and_compute_status(void)
{
    load_paired_peers(); ssh_load_keys(NULL, 0); load_ssh_host_fp();
    winmaint_load_targets(); load_storage_status(); load_compute_status(); load_vm_apps(); load_winiso_status();
}

static void refresh_visible_settings(int shown)
{
    if (shown || (!net_due && !compute_due) || settings_jobs_mask()) {
        load_monitors(); keyboards_dirty = 1;
        refresh_static_text(); static_text_dirty = 0;
        refresh_brightness(); refresh_tablet_state();
    }
    if (shown) {
        if (category == CAT_POWER || search[0]) power_refresh_devices();
        nrules = open_rules(rule_types, rule_values, MAX_RULES);
        rule_labels_dirty = 1;
        load_aur_providers();
        load_nets(); load_kernel_state(); load_drm_cards();
        refresh_peer_and_compute_status();
        opt_cache_dirty = 1;
        refresh_indexed_settings();
    }
    if (net_due || (category == CAT_NETWORK && uptime() - net_refreshed_at >= 2.0)) refresh_net_status();
    if (compute_due && !shown) { load_compute_status(); load_vm_apps(); load_winiso_status(); winmaint_load_targets(); }
    compute_due = 0;
    entries_dirty = full_redraw = 1;
}

static int settings_tick(struct ui_app *app, void *arg)
{
    (void)arg;
    if (close_due()) return UI_APP_EXIT;
    app->extra_fds[0].fd = request_fd;
    app->timeout_ms = settings_jobs_mask() ? 500 : (net_due || compute_due) ? 150 : 2000;
    return full_redraw || entries_dirty ? UI_APP_REDRAW : UI_APP_CONT;
}

static int settings_wake(struct ui_app *app, enum ui_wake_reason why, const struct pollfd *fds, size_t n, void *arg)
{
    (void)app; (void)arg;
    requests();
    if (n > 1 && (fds[1].revents & POLLIN) && power_charge_watch_changed(fds[1].fd) &&
        (category == CAT_POWER || search[0])) {
        power_refresh_devices();
        entries_dirty = full_redraw = 1;
    }
    settings_poll_jobs(why == UI_WAKE_TIMEOUT);
    if (close_due()) return UI_APP_EXIT;
    if (why == UI_WAKE_TIMEOUT) refresh_visible_settings(0);
    return full_redraw || entries_dirty ? UI_APP_REDRAW : UI_APP_CONT;
}

static int settings_input(struct ui_app *app, const struct ui_input *input, void *arg)
{
    (void)app; (void)arg;
    int key = input->key, mods = input->mods, act = input->action;
    if (key == K_REPAINT || (full_redraw && key == K_POINTER)) return UI_APP_REDRAW;
    settings_poll_jobs(key == K_SHOWN);
    if (close_due()) return UI_APP_EXIT;
    if (key == K_SHOWN) { refresh_visible_settings(1); return UI_APP_REDRAW; }
    if (key == K_ACT_HOME) return UI_APP_TAKEN;
    if (key == K_POINTER) {
        int previous = selected;
        key = settings_pointer(input);
        if (selected != previous) repeat_reset();
        if (key <= 0) return key || full_redraw ? UI_APP_REDRAW : UI_APP_TAKEN;
        act = ACT_NONE; mods = 0;
    }
    if (key != '\n' && key != K_DEL) repeat_reset();
    if (act == ACT_HELP) return UI_APP_PASS;
    if (act == ACT_FIND_NEXT || act == ACT_FIND_PREV) {
        if (search[0]) { in_page = 1; editing = 0; page_move(act == ACT_FIND_NEXT ? 1 : -1); row_hint(); }
        return UI_APP_ROW_DIRTY;
    }
    if (act == ACT_CANCEL) key = 27;
    else if (act == ACT_FIND) key = '/';
    else if (act == ACT_NEXT_FIELD || act == ACT_PREV_FIELD) key = '\t';
    else if (act == ACT_DELETE || act == ACT_DELETE_PERMANENT) key = K_DEL;
    else if (act != ACT_NONE || (key >= ' ' && key < 0x7f && (mods & (KEYS_ALT | KEYS_META)))) return UI_APP_TAKEN;

    int nav = key == K_UP || key == K_DOWN || key == K_PGUP || key == K_PGDN || key == K_BOL || key == K_EOL;
    if (!nav && category == CAT_NETWORK) net_due = 1;
    if (key == '/') {
        if (in_ui_loop) refresh_indexed_settings();
        find_setting();
        return UI_APP_REDRAW;
    }
    if (key == 27 && search[0] && !editing) {
        search[0] = '\0'; in_page = 0; entries_dirty = 1;
        set_notice(_(default_notice));
        return UI_APP_REDRAW;
    }
    if (in_page) {
        int handled = setting_dispatch(key);
        if (close_due()) return UI_APP_EXIT;
        if (nav && !full_redraw && !entries_dirty) return UI_APP_ROW_DIRTY;
        if (handled) entries_dirty = 1; /* a mutation can also change search membership */
        return handled || full_redraw || entries_dirty ? UI_APP_REDRAW : UI_APP_TAKEN;
    }
    sidebar_key(key);
    if (in_page) { row_hint(); net_due = category == CAT_NETWORK; compute_due = category == CAT_COMPUTE; }
    return in_page || full_redraw || entries_dirty ? UI_APP_REDRAW : UI_APP_TAKEN;
}

static struct ui_app settings_ui = {
    .content_top = PAGE_TOP, .min_body_cols = 48, .sidebar_single_pane = 1,
    .reserve_notice = 1, .retain_frame = 1, .sidebar_label = settings_sidebar_label,
    .sidebar_is_title = settings_sidebar_title, .list_is_title = entry_is_title,
    .draw_row = draw_setting_row, .on_frame = settings_frame, .on_tick = settings_tick,
    .on_wake = settings_wake, .on_input = settings_input, .help = { N_("Settings keys"), settings_keys },
};

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN); /* an answer to a PAM child that has ended (auth.c) */
    int applying = argc > 1 && strcmp(argv[1], "--apply") == 0;
    if (!applying) tty_backend_maybe_sudo(argc, argv);
    double t0 = applying ? uptime() : 0;
    if (applying) say("settings: applying at %.3f s", t0);
    tp_present = detect_pointing_stick();
    rc_read(on_rc, NULL);
    double ready = applying ? uptime() : 0;
    load_monitors();
    double monitors_ready = applying ? uptime() : 0;
    int colors_status = applying ? theme_apply(0) : 0; /* apply_labwc below sends its usual reload */
    if (apply_all() < 0) say("settings: %s", apply_why);
    if (applying) {
        base_brightness_restore();
        base_signal_programs("locachy-bar", SIGHUP);
        if (colors_status < 0) say("settings: cannot apply all desktop colors");
        say("settings: applied at %.3f s: input/config %.0f ms, monitors %.0f ms, devices %.0f ms",
            uptime(), (ready - t0) * 1000, (monitors_ready - ready) * 1000,
            (uptime() - monitors_ready) * 1000);
        return colors_status < 0;
    }

    screen_open(BASE_FONT);
    keys_open();
    nrules = open_rules(rule_types, rule_values, MAX_RULES);
    load_aur_providers();
    load_nets(); load_fingers(); load_face_models(); load_bridges();
    load_tpm_status(); load_duress_status(); load_repos();
    load_kernel_state(); load_kernel_choices(); load_drm_cards();
    load_gpu_graphics(); load_gpu_driver_status(); load_gpu_power_status();
    load_modules();
    refresh_peer_and_compute_status();
    refresh_static_text(); refresh_brightness(); refresh_tablet_state(); refresh_indexed_settings();
    static_text_dirty = opt_cache_dirty = rule_labels_dirty = 0;
    keyboards_dirty = row_maps_dirty = entries_dirty = 1;
    adopt_jobs(); request_open(); build_row_maps(); build_entries();
    for (int i = 1; i < argc; i++) {
        if (strncmp(argv[i], "--page=", 7) == 0 && !open_page(argv[i] + 7))
            noticef(_("No settings page is named %.40s."), argv[i] + 7);
    }
    in_ui_loop = net_due = 1;
    int charge_watch = power_charge_watch_open();
    struct pollfd fds[] = { { .fd = request_fd, .events = POLLIN },
                            { .fd = charge_watch, .events = POLLIN } };
    settings_ui.extra_fds = fds;
    settings_ui.nextra_fds = charge_watch >= 0 ? 2 : 1;
    ui_app_run(&settings_ui);
    if (charge_watch >= 0) close(charge_watch);
    return 0;
}
