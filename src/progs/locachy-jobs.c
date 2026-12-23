/*
 * locachy-jobs (/usr/local/lib/locachy/locachy-jobs): the system jobs'
 * queue (base/include/jobs.h, tools/JOBS.md), a service (rc.conf
 * service_jobs: process 1 starts it, and again 5 s after it ends), as root.
 *
 * It runs the jobs programs ask for on its control socket one at a time, in
 * the order they came: package transactions, kernel and repository changes,
 * the boot image, container builds, firmware. Only the kinds of the table
 * below, each a fixed program of the system with its own fixed arguments
 * and the job's, checked here; no shell. It runs in a cgroup of its own
 * (JOBS_CGROUP/service), each job in another (JOBS_CGROUP/job-ID): none of
 * them is a program's, so a program that ends, is killed with its cgroup or
 * is frozen leaves its jobs as they are; process 1 freezes no other cgroup.
 *
 * A job: a runner (a child of the service, in a session and the cgroup of
 * the job) runs its steps with their output in JOBS_DIR/ID.log, writes how
 * it ended in ID.exit and holds a lock on ID.run while it lives. The service
 * keeps every job's state in ID.state, so that when it starts again (it
 * ended, or was ended: SIGTERM leaves a running job alone) it finds the job
 * that runs by its lock, takes its result from ID.exit once its runner has
 * ended, and goes on with the queue. When a job has ended what it left in
 * its cgroup ends (cgroup.kill: gpg-agent, say).
 *
 * Stopping a job that runs (cancel ID confirm): SIGINT, as Ctrl+C gives it,
 * to what its step runs (stop_job: pacman stops between two packages and
 * releases its lock), then, if it still runs JOBS_STOP_GRACE s later,
 * everything in its cgroup is killed. A package transaction stopped either
 * way can leave the system between two states; the service answers
 * "confirm" first, and the programs say so before asking again.
 *
 * SIGTERM ends the service alone: a running job goes on, and the next start
 * watches it. A queued job waits for that start.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/vfs.h>
#include <linux/magic.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <openssl/evp.h>

#include "base.h"
#include "config.h"
#include "exec.h"
#include "file-io.h"
#include "internal.h"
#include "jobs.h"
#include "stale.h"

#ifndef JOBS_PROC
#define JOBS_PROC "/proc"
#endif
#ifndef JOBS_UID
#define JOBS_UID 0 /* the peers' and the service's */
#endif
#ifndef JOBS_BIN
#define JOBS_BIN "/usr/local/bin" /* the programs the jobs run */
#endif
#ifndef JOBS_LIB
#define JOBS_LIB "/usr/local/lib/locachy" /* internal helpers the jobs run */
#endif
#ifndef BATTERY_MODEL_CMD
#define BATTERY_MODEL_CMD "/usr/local/bin/locachy-battery-model" /* the adaptive charging model, opt-in */
#endif
#ifndef JOBS_UNTRUSTED_KEYS
#define JOBS_UNTRUSTED_KEYS "/var/lib/locachy/builder/untrusted-keys" /* locachy-build's */
#endif
#ifndef JOBS_STOP_GRACE
#define JOBS_STOP_GRACE 20
#endif
#ifndef JOBS_DRAIN_PID
#define JOBS_DRAIN_PID 1
#endif
/* locachy-pkg's domain: package, kernel, repository and boot jobs hold it
 * (blocking, inherited by every step, released when the job ends). */
#ifndef JOBS_PKG_LOCK
#define JOBS_PKG_LOCK "/run/locachy/pkg.lock"
#endif
#ifndef JOBS_CONTAINERS
#define JOBS_CONTAINERS "/etc/locachy/containers" /* the apps' configurations, root's */
#endif
#define JOBS_KEEP 32      /* ended jobs kept, with their output */
#define JOBS_QUEUED_MAX 32
#define JOBS_DRAIN_FILE JOBS_DIR "/drain"
#define JOBS_MAX (JOBS_KEEP + JOBS_QUEUED_MAX + 2)
#define MAX_CONNS 16
#define ARGS_TEXT 4608    /* a job's arguments, NUL separated */
#define ROW_ARGS 400      /* of them in a ROW */
#define ROW_LAST 200

/* --- The kinds and their arguments --- */

enum kind_flags {
    KF_NONE        = 0,
    KF_PKG_DOMAIN  = 1 << 0, /* holds JOBS_PKG_LOCK across all steps */
    KF_INPUT_REQ   = 1 << 2, /* always requires anonymous RAM input pipe */
    KF_INPUT_OPT   = 1 << 3, /* requires input pipe when --passphrase-stdin is passed */
    KF_KEY_STOP    = 1 << 4, /* build tool that can stop for untrusted source keys */
    KF_TWO_STEP    = 1 << 5, /* two-step swap (remove, then install) */
    KF_FW_DOMAIN   = 1 << 7, /* its tool holds /run/locachy/firmware.lock: domain "firmware" */
    KF_HOST_PKG    = 1 << 8, /* a pacman transaction on the host: domain "packages" */
};

/* Slot rules describe values independently of where they occur. Ordered
 * options consume their flag before the value; unordered ones are a tail. */
enum arg_type { A_TOKEN, A_APP, A_PRINT, A_FILE, A_DIR, A_DEV, A_DEVS, A_DRIVER, A_GIB, A_LANG, A_PCR, A_REGIONS };
enum arg_lead { L_ANY, L_WORD, L_ALNUM, L_LOWER, L_LOWER_DIGIT, L_HEX, L_NOT_DASH };
struct arg_rule {
    enum arg_type type;
    uint16_t max;
    const char *chars, *prefix;
    enum arg_lead lead;
    int no_dotdot;
};
struct arg_slot {
    const char *flag, *choices;
    const struct arg_rule *rule;
    int repeat; /* final positional slot, up to the variant's argument limit */
};
struct arg_tail {
    const struct arg_slot *slots;
    unsigned allowed, require_first;
};
struct arg_variant {
    const struct arg_slot *args;
    uint8_t min, max;
    const struct arg_variant *alt;
};

#define LOWER "abcdefghijklmnopqrstuvwxyz"
#define UPPER "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
#define DIGITS "0123456789"
#define STORAGE_CHARS LOWER DIGITS "._-"
#define STORAGE_ROLES "data shared compute"
#define STORAGE_ENCRYPT "auto none luks"
#define ONOFF "on off"

static const struct arg_rule
    package = { .max = 127, .chars = "@._+-", .lead = L_WORD },
    kernel_name = { .max = 63, .chars = STORAGE_CHARS "+", .prefix = "linux" },
    app_name = { .type = A_APP },
    device_id = { .max = 96, .chars = "._:-", .lead = L_ALNUM },
    release_url = { .type = A_PRINT, .max = 1023, .prefix = "https://" },
    bios_value = { .type = A_PRINT, .max = 256 },
    input_file = { .type = A_FILE, .max = 4095 },
    output_dir = { .type = A_DIR, .max = 4095 },
    fw_name = { .max = 63, .chars = STORAGE_CHARS, .lead = L_LOWER_DIGIT, .no_dotdot = 1 },
    fw_release = { .max = 32, .chars = LOWER DIGITS "_-", .lead = L_LOWER_DIGIT, .no_dotdot = 1 },
    programmer = { .max = 127, .chars = "_:=,./-", .lead = L_WORD },
    chip = { .max = 96, .chars = "_./()+, -", .lead = L_WORD },
    regions = { .type = A_REGIONS, .max = 63, .chars = LOWER DIGITS "," },
    expected_size = { .max = 12, .chars = DIGITS },
    tpm_dev = { .max = 255, .chars = LOWER UPPER DIGITS "/_-.:", .prefix = "/dev/", .no_dotdot = 1 },
    pcrs = { .type = A_PCR, .max = 80 },
    driver = { .type = A_DRIVER },
    gpu_id = { .max = 95, .chars = "0123456789abcdefABCDEF:.,", .lead = L_HEX },
    gpu_profile = { .max = 32, .chars = LOWER DIGITS "_", .lead = L_LOWER },
    storage_name = { .max = 32, .chars = STORAGE_CHARS, .lead = L_LOWER_DIGIT },
    storage_dev = { .type = A_DEV, .max = 64, .chars = "_-", .lead = L_ALNUM },
    storage_devs = { .type = A_DEVS, .max = 64, .chars = "_-", .lead = L_ALNUM },
    win_disk = { .type = A_DEV, .max = 32, .chars = LOWER UPPER DIGITS "_-", .lead = L_NOT_DASH },
    win_size = { .type = A_GIB, .max = 4 },
    win_language = { .type = A_LANG };

static const struct arg_slot
    pkg[] = { { .rule = &package, .repeat = 1 }, {0} }, kernel[] = { { .rule = &kernel_name }, {0} },
    onoff[] = { { .choices = ONOFF }, {0} }, app[] = { { .rule = &app_name, .repeat = 1 }, {0} },
    section[] = { { .choices = "core=on core=off extra=on extra=off multilib=on multilib=off alarm=on alarm=off aur=on aur=off" }, {0} },
    app_data[] = { { .rule = &app_name }, { .choices = "--data" }, {0} },
    device[] = { { .rule = &device_id }, {0} }, file[] = { { .rule = &input_file }, {0} },
    release[] = { { .rule = &device_id }, { .choices = "install upgrade downgrade reinstall update", .rule = &release_url }, {0} },
    bios[] = { { .rule = &device_id }, { .rule = &bios_value }, {0} },
    dev_fw_check[] = { { .rule = &fw_name }, {0} }, dev_fw_import[] = { { .rule = &fw_name }, { .rule = &input_file }, {0} },
    dev_fw_flash[] = { { .rule = &fw_name }, { .rule = &fw_release }, {0} },
    spi_probe[] = { { .rule = &programmer }, {0} },
    spi_backup[] = { { .rule = &programmer }, { .rule = &output_dir }, {0} },
    spi_file[] = { { .rule = &programmer }, { .rule = &input_file }, {0} },
    spi_opts[] = { { .flag = "--chip", .rule = &chip }, { .flag = "--regions", .rule = &regions },
                   { .flag = "--expected-size", .rule = &expected_size }, {0} },
    tpm[] = { { .rule = &tpm_dev, .repeat = 1 }, {0} },
    tpm_enroll[] = { { .flag = "--pcrs", .choices = "none srk", .rule = &pcrs }, { .rule = &tpm_dev, .repeat = 1 }, {0} },
    secure[] = { { .flag = "--enroll" }, { .flag = "--microsoft" }, { .flag = "--passphrase-stdin" }, {0} },
    boot[] = { { .choices = "--luks --register-only --winmaint-shrink" }, {0} }, rebuild[] = { { .choices = "--force" }, {0} },
    security[] = { { .choices = "remove-duress refresh" }, {0} },
    policy_toggle[] = { { .choices = "set" }, { .choices = "login-skip auto-lock duress fingerprint face" }, { .choices = ONOFF }, {0} },
    policy_lock[] = { { .choices = "set" }, { .choices = "lock-mode" }, { .choices = "low high" }, {0} },
    win_create[] = { { .flag = "--size-gib", .rule = &win_size }, { .flag = "--disk", .rule = &win_disk }, {0} },
    win_boot[] = { { .choices = "windows locachy" }, {0} },
    win_restart[] = { { .choices = "windows" }, { .choices = "--reboot" }, {0} },
    win_lang[] = { { .flag = "--lang", .rule = &win_language }, {0} },
    gpu_driver[] = { { .choices = "auto open proprietary off", .rule = &driver }, {0} },
    gpu_gsp[] = { { .choices = "auto off on" }, {0} }, gpu_mux[] = { { .choices = "hybrid discrete" }, {0} },
    gpu_target[] = { { .choices = "all", .rule = &gpu_id }, {0} }, gpu_target_off[] = { { .choices = "all off", .rule = &gpu_id }, {0} },
    gpu_mode[] = { { .rule = &gpu_profile }, {0} }, storage[] = { { .rule = &storage_name }, {0} },
    storage_role[] = { { .rule = &storage_name }, { .choices = STORAGE_ROLES }, {0} },
    storage_auto[] = { { .rule = &storage_name }, { .choices = ONOFF }, {0} },
    attach[] = { { .flag = "--name", .rule = &storage_name }, { .flag = "--dev", .rule = &storage_dev },
                 { .flag = "--role", .choices = STORAGE_ROLES }, {0} },
    format[] = { { .flag = "--name", .rule = &storage_name }, { .flag = "--dev", .rule = &storage_dev },
                 { .flag = "--fs", .choices = "ext4 btrfs" }, { .flag = "--role", .choices = STORAGE_ROLES },
                 { .flag = "--encrypt", .choices = STORAGE_ENCRYPT }, {0} },
    array[] = { { .flag = "--name", .rule = &storage_name }, { .flag = "--devs", .rule = &storage_devs },
                { .flag = "--raid", .choices = "single raid0 raid1 raid10" }, { .flag = "--role", .choices = STORAGE_ROLES },
                { .flag = "--encrypt", .choices = STORAGE_ENCRYPT }, {0} };

/* Bit positions refer to the slots of each tail. The secure boot modifiers
 * require its first flag; the flashrom options are independent. */
static const struct arg_tail spi_chip = { spi_opts, 1, 0 }, spi_regions = { spi_opts, 3, 0 },
                             spi_size = { spi_opts, 7, 0 }, secure_opts = { secure, 7, 6 };
static const struct arg_variant tpm_clear = { tpm, 0, 16, NULL }, win_reboot = { win_restart, 2, 2, NULL },
                                security_lock = { policy_lock, 3, 3, NULL }, security_set = { policy_toggle, 3, 3, &security_lock };

struct kind {
    const char *name, *tool;  /* tool: JOBS_BIN/tool, or an absolute path */
    const char *fixed[3];     /* its arguments before the job's */
    unsigned flags;
    uint8_t min_args, max_args;
    int8_t image_arg;         /* -1: no image argument */
    const struct arg_slot *args;
    const struct arg_tail *tail;
    const struct arg_variant *alt;
};

static const struct kind kinds[] = {
    { "pkg-install", "locachy-pkg", { "install" }, KF_PKG_DOMAIN | KF_KEY_STOP | KF_HOST_PKG, 1, 32, -1, .args = pkg },
    { "pkg-remove", "locachy-pkg", { "remove" }, KF_PKG_DOMAIN | KF_KEY_STOP | KF_HOST_PKG, 1, 32, -1, .args = pkg },
    { "pkg-swap", "locachy-pkg", { "remove" }, KF_PKG_DOMAIN | KF_KEY_STOP | KF_TWO_STEP | KF_HOST_PKG, 2, 2, -1, .args = pkg }, /* OLD NEW */
    { "pkg-sync", "locachy-pkg", { "sync" }, KF_PKG_DOMAIN | KF_KEY_STOP | KF_HOST_PKG, 0, 0, -1, .args = NULL },
    { "pkg-plan", "locachy-pkg", { "plan" }, KF_PKG_DOMAIN | KF_KEY_STOP | KF_HOST_PKG, 0, 0, -1, .args = NULL },
    { "pkg-apply", "locachy-pkg", { "apply" }, KF_PKG_DOMAIN | KF_KEY_STOP | KF_HOST_PKG, 0, JOBS_ARGS_MAX - 1, -1, .args = app },
    { "kernel-select", "locachy-pkg", { "kernel", "select" }, KF_PKG_DOMAIN | KF_KEY_STOP | KF_HOST_PKG, 1, 1, -1, .args = kernel },
    { "kernel-headers", "locachy-pkg", { "kernel", "headers" }, KF_PKG_DOMAIN | KF_KEY_STOP | KF_HOST_PKG, 1, 1, -1, .args = onoff },
    { "repos-rank", "locachy-repos", { "rank" }, KF_PKG_DOMAIN, 0, 0, -1, .args = NULL },
    { "repos-rank-due", "locachy-repos", { "rank", "--due" }, KF_PKG_DOMAIN, 0, 0, -1, .args = NULL }, /* the periodic one (rank-timer) */
    { "repos-set", "locachy-repos", { "apply", "--set" }, KF_PKG_DOMAIN, 1, 1, -1, .args = section },
    { "repos-keyring", "locachy-repos", { "keyring" }, KF_PKG_DOMAIN | KF_HOST_PKG, 0, 0, -1, .args = NULL },
    { "boot", "locachy-boot", { NULL }, KF_PKG_DOMAIN, 0, 1, -1, .args = boot },
    { "locachy-rebuild", "locachy-pkg", { "rebuild" }, KF_PKG_DOMAIN | KF_KEY_STOP | KF_HOST_PKG, 0, 1, -1, .args = rebuild },
    { "locachy-source", "locachy-pkg", { "source-update" }, KF_PKG_DOMAIN | KF_KEY_STOP | KF_HOST_PKG, 0, 0, -1, .args = NULL },
    { "tpm-pending", "locachy-tpm", { "enroll", "--pending" }, KF_PKG_DOMAIN, 0, 0, -1, .args = NULL },
    { "tpm-enroll", "locachy-tpm", { "enroll", "--passphrase-stdin" }, KF_PKG_DOMAIN | KF_INPUT_REQ, 2, 18, -1, .args = tpm_enroll, .alt = &tpm_clear },
    { "tpm-prepare", "locachy-tpm", { "prepare", "--passphrase-stdin" }, KF_PKG_DOMAIN | KF_INPUT_REQ, 0, 0, -1, .args = NULL },
    { "tpm-clear", "locachy-tpm", { "clear" }, KF_PKG_DOMAIN, 0, 16, -1, .args = tpm },
    { "secure-boot", "locachy-tpm", { "secure-boot" }, KF_PKG_DOMAIN | KF_INPUT_OPT, 0, 3, -1, .args = NULL, .tail = &secure_opts },
    { "app-build", "locachy-app", { "build" }, KF_KEY_STOP, 1, 1, -1, .args = app },      /* an app with host not "1" */
    { "app-host-build", "locachy-app", { "build" }, KF_PKG_DOMAIN | KF_KEY_STOP | KF_HOST_PKG, 1, 1, -1, .args = app }, /* an app with host="1" */
    { "app-rollback", "locachy-app", { "rollback" }, KF_KEY_STOP, 1, 1, -1, .args = app },
    { "app-remove", "locachy-app", { "remove" }, KF_KEY_STOP, 1, 2, -1, .args = app_data },
    { "fw-refresh", "locachy-firmware", { "fwupd-action", "refresh" }, KF_FW_DOMAIN, 0, 0, -1, .args = NULL },
    { "fw-update", "locachy-firmware", { "fwupd-action", "update" }, KF_FW_DOMAIN, 0, 0, -1, .args = NULL },
    { "fw-verify", "locachy-firmware", { "fwupd-action", "verify" }, KF_FW_DOMAIN, 1, 1, -1, .args = device },
    { "fw-unlock", "locachy-firmware", { "fwupd-action", "unlock" }, KF_FW_DOMAIN, 1, 1, -1, .args = device },
    { "fw-local-install", "locachy-firmware", { "fwupd-action", "local-install" }, KF_FW_DOMAIN, 1, 1, 0, .args = file },
    { "fw-install-release", "locachy-firmware", { "fwupd-action", "install-release" }, KF_FW_DOMAIN, 2, 2, -1, .args = release },
    { "bios-set", "locachy-firmware", { "bios-set" }, KF_FW_DOMAIN, 2, 2, -1, .args = bios },
    { "security-policy", "locachy-security", { NULL }, KF_PKG_DOMAIN, 1, 1, -1, .args = security, .alt = &security_set },
    { "spi-probe", "locachy-firmware", { "spi-probe" }, KF_FW_DOMAIN, 1, 3, -1, .args = spi_probe, .tail = &spi_chip },
    { "spi-backup", "locachy-firmware", { "spi-backup" }, KF_FW_DOMAIN, 2, 6, -1, .args = spi_backup, .tail = &spi_regions },
    { "spi-verify", "locachy-firmware", { "spi-verify" }, KF_FW_DOMAIN, 2, 6, 1, .args = spi_file, .tail = &spi_regions },
    { "spi-write", "locachy-firmware", { "spi-write" }, KF_FW_DOMAIN, 2, 8, 1, .args = spi_file, .tail = &spi_size },
    { "fw-device-import", "locachy-firmware", { "device-import" }, KF_FW_DOMAIN, 2, 2, 1, .args = dev_fw_import },
    { "fw-device-check", "locachy-firmware", { "device-check" }, KF_FW_DOMAIN, 1, 1, -1, .args = dev_fw_check },
    { "fw-device-flash", "locachy-firmware", { "device-flash" }, KF_FW_DOMAIN, 2, 2, -1, .args = dev_fw_flash },
    { "tb-sync", JOBS_LIB "/network-client", { "--sync-tb-filter" }, KF_NONE, 0, 0, -1, .args = NULL },
    { "winmaint-create", "locachy-winmaint", { "create" }, KF_PKG_DOMAIN, 2, 4, -1, .args = win_create },
    { "winmaint-reclaim", "locachy-winmaint", { "reclaim" }, KF_PKG_DOMAIN, 0, 0, -1, .args = NULL },
    { "winmaint-boot-once", "locachy-winmaint", { "boot-once" }, KF_NONE, 0, 0, -1, .args = NULL },
    { "winmaint-boot-default", "locachy-winmaint", { "boot-default" }, KF_NONE, 1, 1, -1, .args = win_boot, .alt = &win_reboot },
    { "winiso-fetch", "locachy-winiso", { "fetch", "windows" }, KF_NONE, 0, 2, -1, .args = win_lang },
    { "winmaint-heal-boot", "locachy-winmaint", { "heal-boot" }, KF_NONE, 0, 0, -1, .args = NULL },
    { "gpu-driver-set", "locachy-nvidia", { "set" }, KF_PKG_DOMAIN, 1, 1, -1, .args = gpu_driver },
    { "gpu-driver-gsp", "locachy-nvidia", { "gsp" }, KF_PKG_DOMAIN, 1, 1, -1, .args = gpu_gsp },
    { "gpu-unlock-install", "locachy-gpu-unlock", { "install", "--target" }, KF_PKG_DOMAIN, 1, 1, -1, .args = gpu_target },
    { "gpu-unlock-set", "locachy-gpu-unlock", { "set" }, KF_PKG_DOMAIN, 1, 1, -1, .args = gpu_target_off },
    { "gpu-unlock-remove", "locachy-gpu-unlock", { "remove" }, KF_PKG_DOMAIN, 0, 0, -1, .args = NULL },
    { "gpu-power-apply", "locachy-gpu-power", { "apply" }, KF_PKG_DOMAIN, 0, 1, -1, .args = gpu_mode },
    { "gpu-powerd", "locachy-gpu-power", { "nvidia-powerd" }, KF_NONE, 1, 1, -1, .args = onoff },
    { "gpu-graphics-mux", "locachy-gpu-graphics", { "set-mux" }, KF_FW_DOMAIN, 1, 1, -1, .args = gpu_mux },
    { "gpu-graphics-dgpu", "locachy-gpu-graphics", { "set-dgpu" }, KF_NONE, 1, 1, -1, .args = onoff },
    { "storage-mount", "locachy-storage", { "mount" }, KF_NONE, 1, 1, -1, .args = storage },
    { "storage-umount", "locachy-storage", { "umount" }, KF_NONE, 1, 1, -1, .args = storage },
    { "storage-set-role", "locachy-storage", { "set-role" }, KF_NONE, 2, 2, -1, .args = storage_role },
    { "storage-set-auto", "locachy-storage", { "set-auto" }, KF_NONE, 2, 2, -1, .args = storage_auto },
    { "storage-set-compute", "locachy-storage", { "set-compute-storage" }, KF_NONE, 1, 1, -1, .args = storage },
    { "storage-remove", "locachy-storage", { "remove" }, KF_NONE, 1, 1, -1, .args = storage },
    { "storage-attach", "locachy-storage", { "create", "--mode", "attach" }, KF_NONE, 6, 6, -1, .args = attach },
    { "storage-format", "locachy-storage", { "create", "--mode", "format" }, KF_NONE, 10, 10, -1, .args = format },
    { "storage-array", "locachy-storage", { "create", "--mode", "array" }, KF_NONE, 10, 10, -1, .args = array },
    { "battery-model-fetch", BATTERY_MODEL_CMD, { "fetch" }, KF_NONE, 0, 0, -1, .args = NULL },
    { "battery-model-remove", BATTERY_MODEL_CMD, { "remove" }, KF_NONE, 0, 0, -1, .args = NULL },
};

static const struct kind *kind_named(const char *name)
{
    const struct kind *end = kinds + sizeof kinds / sizeof *kinds, *k = kinds;
    while (k != end && strcmp(k->name, name)) k++;
    return k != end ? k : NULL;
}

static int charset_token(const char *s, size_t n, const struct arg_rule *r)
{
    if (!n || n > r->max || (r->no_dotdot && strstr(s, ".."))) return 0;
    unsigned char c = (unsigned char)s[0];
    if ((r->lead == L_WORD && (c == '-' || c == '.')) || (r->lead == L_ALNUM && !isalnum(c)) ||
        (r->lead == L_LOWER && !islower(c)) || (r->lead == L_LOWER_DIGIT && !islower(c) && !isdigit(c)) ||
        (r->lead == L_HEX && !isxdigit(c)) || (r->lead == L_NOT_DASH && c == '-')) return 0;
    for (size_t i = 0; i < n; i++)
        if (!strchr(r->chars, s[i]) && !((r->lead == L_WORD || r->lead == L_ALNUM) && isalnum((unsigned char)s[i]))) return 0;
    return 1;
}

static int valid_arg(const struct arg_slot *slot, const char *s)
{
    size_t n = strlen(s);
    for (const char *p = slot->choices; n && p && *p;) {
        const char *end = strchrnul(p, ' ');
        if ((size_t)(end - p) == n && memcmp(p, s, n) == 0) return 1;
        p = *end ? end + 1 : end;
    }
    const struct arg_rule *r = slot->rule;
    if (!r || (r->prefix && strncmp(s, r->prefix, strlen(r->prefix)))) return 0;
    switch (r->type) {
    case A_TOKEN: return charset_token(s, n, r);
    case A_APP: return base_valid_app_name(s, 0);
    case A_PRINT: case A_FILE: case A_DIR: {
        if (n > r->max) return 0;
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) if (*p < 32 || *p == 127) return 0;
        if (r->type == A_PRINT) return !r->prefix || !strchr(s, ' '); /* a URL has no spaces */
        struct stat st;
        return s[0] == '/' && stat(s, &st) == 0 && (r->type == A_DIR ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode));
    }
    case A_DEV: case A_DEVS: {
        int count = 0, list = r->type == A_DEVS;
        for (const char *p = s; *p;) {
            size_t len = strcspn(p, ",");
            if (++count > (list ? 16 : 1) || len <= 5 || strncmp(p, "/dev/", 5) || !charset_token(p + 5, len - 5, r)) return 0;
            if (!p[len]) break;
            if (!*(p += len + 1)) return 0;
        }
        return count >= (list ? 2 : 1);
    }
    case A_DRIVER: {
        size_t d = strspn(s, DIGITS);
        return d >= 2 && d <= 6 && (!strcmp(s + d, "xx") || !strcmp(s + d, "xx-open"));
    }
    case A_GIB:
        return n >= 2 && n <= r->max && s[0] != '0' && strspn(s, DIGITS) == n && atoi(s) >= 40 && atoi(s) <= 4096;
    case A_LANG: {
        size_t lang = strspn(s, LOWER);
        if (lang < 2 || lang > 3 || s[lang] != '-') return 0;
        const char *reg = s + lang + 1;
        size_t len = strlen(reg);
        return (len == 2 && strspn(reg, UPPER) == 2) || (len == 3 && strspn(reg, DIGITS) == 3);
    }
    case A_PCR:
        if (!n || n > r->max) return 0;
        for (const char *p = s; *p;) {
            char *end;
            long v = strtol(p, &end, 10);
            if (!isdigit((unsigned char)*p) || end == p || v > 23 || (*end && *end != '+' && *end != ',')) return 0;
            p = *end ? end + 1 : end;
            if (*end && !*p) return 0;
        }
        return 1;
    case A_REGIONS:
        return n && n <= r->max && s[0] != ',' && s[n - 1] != ',' && !strstr(s, ",,") && strspn(s, r->chars) == n;
    }
    return 0;
}

static int valid_args(const struct kind *k, const char *const *a, int n)
{
    const struct arg_variant first = { k->args, k->min_args, k->max_args, k->alt };
    for (const struct arg_variant *v = &first; v; v = v->alt) {
        if (n < v->min || n > v->max) continue;
        int i = 0, ok = 1;
        const struct arg_tail *tail = k->tail;
        for (const struct arg_slot *p = v->args; p && (p->rule || p->choices) && i < n && ok;) {
            if (p->flag && (strcmp(a[i++], p->flag) || i == n)) { ok = 0; break; }
            ok = valid_arg(p, a[i++]);
            if (!p->repeat) p++;
        }
        unsigned seen = 0;
        while (ok && tail && i < n) {
            const struct arg_slot *p = tail->slots;
            unsigned bit = 1;
            while (p->flag && strcmp(a[i], p->flag)) { ++p; bit <<= 1; }
            if (!p->flag || !(tail->allowed & bit) || (seen & bit)) { ok = 0; break; }
            seen |= bit;
            i++;
            if (p->rule || p->choices) ok = i < n && valid_arg(p, a[i++]);
        }
        if (ok && i == n && (!tail || !(seen & tail->require_first) || (seen & 1))) return 1;
    }
    return 0;
}

/* --- The jobs --- */

enum { PIDFD_NOT_ADOPTED = -2, PIDFD_LOCK_ONLY = -1 };

struct job {
    int id, status, nargs;
    const struct kind *kind; /* resolved at submission or state reload */
    char state[16], from[32];
    char args[ARGS_TEXT];  /* nargs arguments, NUL separated */
    char last[ROW_LAST];   /* its output's last line, once it has ended */
    pid_t runner;          /* 0: none */
    int pidfd;             /* a child, an adopted runner's pidfd, or lock-only adoption */
    int input;            /* anonymous pipe, RAM only; -1 without input (never saved) */
    double stop_at;        /* now_s() when a stopping job is killed; 0 */
    long long submitted, started, ended;
    long long image_size;  /* the image it was given, copied at acceptance (JOBS_DIR/ID.input) */
    char image_sha256[65]; /* "" without one */
};

static struct job jobs[JOBS_MAX];
static int njobs, next_id = 1;
static unsigned long long drain_epoch;
static int drain_fd = -1;

#define JOBS_IMAGE_MAX (64LL * 1024 * 1024)

/* Streams in to out (-1: nowhere), hashing what it reads, at most limit bytes:
 * the digest as 64 hex digits into hex, the count into *bytes. 0, or -1. */
static int sha256_stream(int in, int out, long long limit, long long *bytes, char *hex)
{
    EVP_MD_CTX *s = EVP_MD_CTX_new();
    unsigned char buf[65536], md[EVP_MAX_MD_SIZE];
    unsigned int mlen = 0;
    int ok = s && EVP_DigestInit_ex(s, EVP_sha256(), NULL) == 1;
    *bytes = 0;
    while (ok) {
        ssize_t r = read(in, buf, sizeof buf);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { ok = r == 0; break; }
        *bytes += r;
        ok = *bytes <= limit && EVP_DigestUpdate(s, buf, (size_t)r) == 1 &&
             (out < 0 || base_write_all(out, buf, (size_t)r, 0) == 0);
    }
    ok = ok && EVP_DigestFinal_ex(s, md, &mlen) == 1 && mlen == 32;
    EVP_MD_CTX_free(s);
    if (!ok) return -1;
    base_hex_encode(md, mlen, hex);
    return 0;
}

static const char *const *job_args(const struct job *j, const char **out)
{
    const char *p = j->args;
    for (int i = 0; i < j->nargs; i++) {
        out[i] = p;
        p += strlen(p) + 1;
    }
    out[j->nargs] = NULL;
    return out;
}

static int needs_input(const struct kind *k, const char *const *a, int nargs)
{
    if (k->flags & KF_INPUT_REQ) return 1;
    if (!(k->flags & KF_INPUT_OPT)) return 0;
    for (int i = 0; i < nargs; i++) {
        if (strcmp(a[i], "--passphrase-stdin") == 0) return 1;
    }
    return 0;
}

static void job_path(int id, const char *what, char *path, size_t size)
{
    if (!what) snprintf(path, size, "%s/job-%d", JOBS_CGROUP, id);
    else if (!strncmp(what, "cgroup.", 7)) snprintf(path, size, "%s/job-%d/%s", JOBS_CGROUP, id, what);
    else snprintf(path, size, "%s/%d.%s", JOBS_DIR, id, what);
}

/* ID.state, whole or not at all (the shared locked publication, config.h). */
static void save(const struct job *j)
{
    char path[512];
    job_path(j->id, "state", path, sizeof path);
    char *buf = NULL;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    if (!f) {
        say("locachy-jobs: cannot format %s: %s", path, strerror(errno));
        return;
    }
    fprintf(f, "kind=%s\nstate=%s\nstatus=%d\nfrom=%s\nrunner=%d\nsubmitted=%lld\nstarted=%lld\nended=%lld\n",
            j->kind->name, j->state, j->status, j->from, (int)j->runner, j->submitted, j->started, j->ended);
    const char *a[JOBS_ARGS_MAX + 1];
    job_args(j, a);
    for (int i = 0; i < j->nargs; i++) fprintf(f, "arg=%s\n", a[i]);
    if (j->last[0]) fprintf(f, "last=%s\n", j->last);
    if (j->image_sha256[0]) fprintf(f, "image_size=%lld\nimage_sha256=%s\n", j->image_size, j->image_sha256);
    int ferr = ferror(f);
    if (fclose(f) != 0 || ferr || conf_write_atomic(path, buf, len, 0600) < 0) {
        say("locachy-jobs: cannot write %s: %s", path, strerror(errno));
    }
    free(buf);
}

struct queue_summary {
    int ended, running, queued;
    struct job *next;
};

/* Running jobs always precede queued jobs. Count queued IDs below before
 * (or all when before is zero), in dispatch order. */
static struct queue_summary queue_summary(int before)
{
    struct queue_summary q = {0};
    for (int i = 0; i < njobs; i++) {
        struct job *j = &jobs[i];
        unsigned f = jobs_state_flags(j->state);
        if (f & JOBS_STATE_TERMINAL) q.ended++;
        else if (f & (JOBS_STATE_RUNNING | JOBS_STATE_STOPPING)) q.running++;
        else if ((f & JOBS_STATE_QUEUED) && (!before || j->id < before)) {
            if (!q.next) q.next = j;
            q.queued++;
        }
    }
    return q;
}

static int queue_position(int id, unsigned flags)
{
    if (flags & JOBS_STATE_TERMINAL) return -1;
    if (!(flags & JOBS_STATE_QUEUED) || (flags & (JOBS_STATE_RUNNING | JOBS_STATE_STOPPING))) return 0;
    struct queue_summary q = queue_summary(id);
    return q.running + q.queued;
}

static struct job *job_by_id(int id)
{
    for (int i = 0; i < njobs; i++) if (jobs[i].id == id) return &jobs[i];
    return NULL;
}

/* text into out (size bytes), cut on a character's start if it is longer. */
static void copy_cut(char *out, size_t size, const char *text)
{
    const unsigned char *s = (const unsigned char *)text, *p = s, *end = s + strlen(text);
    size_t n = 0;
    if (!size) return;
    while (p < end) {
        (void)base_utf8_next(&p, end, BASE_UTF8_TOLERANT);
        if ((size_t)(p - s) >= size) break;
        n = (size_t)(p - s);
    }
    memcpy(out, text, n);
    out[n] = '\0';
}

/* Read j's log tail from a line start; if last_only, extract sanitized last line. */
static void log_tail(const struct job *j, char *out, size_t size, int last_only)
{
    char path[512], tail[2048];
    char *buf = last_only ? tail : out;
    size_t cap = last_only ? sizeof tail : size;
    job_path(j->id, "log", path, sizeof path);
    buf[0] = '\0';
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd >= 0) {
        struct stat st;
        off_t from = fstat(fd, &st) == 0 && st.st_size > (off_t)cap - 1 ? st.st_size - (off_t)cap + 1 : 0;
        ssize_t n = pread(fd, buf, cap - 1, from);
        close(fd);
        if (n > 0) {
            buf[n] = '\0';
            for (ssize_t i = 0; i < n; i++) if (buf[i] == '\0') buf[i] = ' ';
            if (from > 0) {
                char *nl = strchr(buf, '\n');
                memmove(buf, nl ? nl + 1 : buf + n, strlen(nl ? nl + 1 : buf + n) + 1);
            }
        }
    }
    if (!last_only) return;
    char *end = buf + strlen(buf);
    while (end > buf && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ')) *--end = '\0';
    char *line = strrchr(buf, '\n');
    line = line ? line + 1 : buf;
    char *cr = strrchr(line, '\r');
    if (cr) line = cr + 1;
    copy_cut(out, size, line);
    for (char *p = out; *p; p++) if ((unsigned char)*p < 32 || *p == 127) *p = ' ';
}

/* A ROW (jobs.h). */
static void row(const struct job *j, char *out, size_t size)
{
    char all[ARGS_TEXT] = "", args[ROW_ARGS], last[ROW_LAST];
    const char *a[JOBS_ARGS_MAX + 1];
    job_args(j, a);
    size_t len = 0;
    for (int i = 0; i < j->nargs && len < sizeof all; i++)
        len += (size_t)snprintf(all + len, sizeof all - len, "%s%s", i ? " " : "", a[i]);
    copy_cut(args, sizeof args, all);
    unsigned f = jobs_state_flags(j->state);
    if (f & JOBS_STATE_TERMINAL) base_copy_z(last, sizeof last, j->last);
    else log_tail(j, last, sizeof last, 1);
    int pos = queue_position(j->id, f);
    const struct kind *k = j->kind;
    const char *domain = (k->flags & KF_FW_DOMAIN) ? "firmware" : (k->flags & KF_HOST_PKG) ? "packages" : "system";
    snprintf(out, size, "%d\t%s\t%s\t%d\t%d\t%s\t%s\t%s\t%s", j->id, k->name, j->state, j->status, pos,
             j->from, args, last, domain);
}

/* Forget the oldest ended jobs beyond JOBS_KEEP, their files with them (their
 * lock files too: the service is the only writer of a job's state). */
static void prune(int count)
{
    for (int i = 0; i < njobs && count > JOBS_KEEP;) {
        if (!(jobs_state_flags(jobs[i].state) & JOBS_STATE_TERMINAL)) {
            i++;
            continue;
        }
        static const char *const files[] = { "state", "state.lock", "log", "exit", "exit.lock", "run", "input" };
        for (size_t k = 0; k < sizeof files / sizeof *files; k++) {
            char path[512];
            job_path(jobs[i].id, files[k], path, sizeof path);
            unlink(path);
        }
        memmove(&jobs[i], &jobs[i + 1], (size_t)(njobs - i - 1) * sizeof *jobs);
        njobs--;
        count--;
    }
}

enum job_event { JOB_EV_START, JOB_EV_STOP, JOB_EV_CANCEL_QUEUED, JOB_EV_FINISH };

static void job_transition(struct job *j, enum job_event event, int status)
{
    char path[512];
    if (event == JOB_EV_START) {
        j->started = (long long)time(NULL);
        snprintf(j->state, sizeof j->state, "running");
        save(j);
        say("locachy-jobs: job %d (%s) runs (runner %d)", j->id, j->kind->name, (int)j->runner);
        return;
    }
    if (event == JOB_EV_STOP) {
        if (jobs_state_flags(j->state) & JOBS_STATE_STOPPING) return;
        snprintf(j->state, sizeof j->state, "stopping");
        j->stop_at = uptime() + JOBS_STOP_GRACE;
        save(j);
        say("locachy-jobs: job %d (%s) stopping", j->id, j->kind->name);
        /* SIGINT to what the job's step runs (so pacman releases its lock); to
         * the step itself only when it runs nothing. */
        long pids[256], pid;
        int n = 0, others = 0;
        pid_t step = 0;
        job_path(j->id, "cgroup.procs", path, sizeof path);
        FILE *in = fopen(path, "re");
        while (in && n < 256 && fscanf(in, "%ld", &pid) == 1) {
            if (pid <= 1 || pid == (long)j->runner || pid == (long)getpid()) continue;
            char spath[64];
            struct base_proc_stat stat;
            snprintf(spath, sizeof spath, "/proc/%ld/stat", pid);
            if (base_proc_stat(AT_FDCWD, spath, &stat) == 0 && (pid_t)stat.parent == j->runner) step = (pid_t)pid;
            pids[n++] = pid;
        }
        if (in) fclose(in);
        for (int i = 0; i < n; i++) {
            if (pids[i] != (long)step && kill((pid_t)pids[i], SIGINT) == 0) others++;
        }
        if (!others && step > 0) kill(step, SIGINT);
        else if (!others && j->runner > 0) kill(-j->runner, SIGINT); /* no list: its runner's group */
        say("locachy-jobs: job %d (%s): interrupted %d process%s%s", j->id, j->kind->name, others,
            others == 1 ? "" : "es", others ? "" : " (its step itself)");
        return;
    }
    if (j->input >= 0) { close(j->input); j->input = -1; }
    if (event == JOB_EV_CANCEL_QUEUED) {
        job_path(j->id, "input", path, sizeof path); /* its image's copy, if it had one */
        unlink(path);
        snprintf(j->state, sizeof j->state, "cancelled");
        j->ended = (long long)time(NULL);
        save(j);
        say("locachy-jobs: job %d (%s) removed from the queue", j->id, j->kind->name);
        return;
    }
    if (status < 0) {
        long long es;
        job_path(j->id, "exit", path, sizeof path);
        status = base_read_ll(path, &es) == 0 && es >= 0 && es <= 255 ? (int)es : -1;
    }
    const struct kind *k = j->kind;
    struct stat st;
    int stopping = (jobs_state_flags(j->state) & JOBS_STATE_STOPPING) != 0;
    int for_choices = !stopping && status == 4 && (k->flags & KF_KEY_STOP);
    int for_keys = !stopping && !for_choices && status != 0 && (k->flags & KF_KEY_STOP) &&
                   (status == 3 || (stat(JOBS_UNTRUSTED_KEYS, &st) == 0 && st.st_size > 0 && (long long)st.st_mtime >= j->started));
    base_copy_z(j->state, sizeof j->state, stopping ? "cancelled" : status == 0 ? "done" :
                for_choices ? "choices" : for_keys ? "keys" : "failed");
    j->status = status;
    j->runner = 0;
    j->stop_at = 0;
    j->ended = (long long)time(NULL);
    if (j->pidfd >= 0) close(j->pidfd);
    j->pidfd = PIDFD_NOT_ADOPTED;
    /* What an ended job left in its cgroup ends; the cgroup goes. */
    job_path(j->id, NULL, path, sizeof path);
    int cdir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (cdir >= 0) { (void)cgroup_kill_wait(cdir, 1000); close(cdir); }
    rmdir(path);
    log_tail(j, j->last, sizeof j->last, 1);
    static const char *const drop[] = { "run", "exit", "input" };
    for (size_t d = 0; d < sizeof drop / sizeof drop[0]; d++) {
        job_path(j->id, drop[d], path, sizeof path);
        unlink(path);
    }
    save(j);
    say("locachy-jobs: job %d (%s) %s, status %d", j->id, j->kind->name, j->state, status);
}

/* --- The runner and queue dispatch --- */

/* Dispatch after submission or completion, or acknowledge an empty drain.
 * A failed start goes through the same completion path and tries the next job. */
static void advance_queue(void)
{
    for (;;) {
        struct queue_summary q = queue_summary(0);
        if (q.ended > JOBS_KEEP) {
            prune(q.ended);
            continue; /* pruning may move q.next */
        }
        if (q.running) return;
        struct job *j = q.next;
        if (!j) {
            if (drain_fd >= 0 && q.ended == njobs) {
                char text[64], packet[64 + sizeof "drained"];
                snprintf(text, sizeof text, "%llu", drain_epoch);
                ssize_t n = base_packet_pack(packet, sizeof packet, (const char *[]){ "drained", text, NULL });
                if (n >= 0) (void)base_packet_send(drain_fd, packet, (size_t)n, NULL, 0, MSG_DONTWAIT);
                close(drain_fd);
                drain_fd = -1;
            }
            return;
        }
        char path[512];
        job_path(j->id, NULL, path, sizeof path);
        if (mkdir(path, 0755) < 0 && errno != EEXIST) say("locachy-jobs: cannot make %s: %s", path, strerror(errno));
        job_path(j->id, "log", path, sizeof path);
        int log = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (log >= 0) {
            const char *a[JOBS_ARGS_MAX + 1];
            job_args(j, a);
            dprintf(log, "locachy-jobs: job %d: %s", j->id, j->kind->name);
            for (int i = 0; i < j->nargs; i++) dprintf(log, " %s", a[i]);
            dprintf(log, " (from %s)\n", j->from);
            close(log);
        }
        job_path(j->id, "run", path, sizeof path);
        int lock = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        pid_t pid = -1;
        if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) < 0)
            say("locachy-jobs: cannot lock %s: %s", path, strerror(errno));
        else if ((pid = fork()) < 0)
            say("locachy-jobs: cannot start job %d: %s", j->id, strerror(errno));
        if (pid == 0) {
            /* Runner child: in its own session and the job's cgroup. */
            struct base_fd_map keep[2] = { { lock, lock } };
            size_t nkeep = 1;
            if (j->input >= 0) keep[nkeep++] = (struct base_fd_map){ j->input, j->input };
            /* Close the service's sockets and other jobs' input (including fds >= 1024). */
            if (base_child_prepare_fds(keep, nkeep, 3) < 0) _exit(126);
            if (fcntl(lock, F_SETFD, FD_CLOEXEC) < 0 ||
                (j->input >= 0 && fcntl(j->input, F_SETFD, FD_CLOEXEC) < 0)) _exit(126);
            setsid();
            signal(SIGINT, SIG_IGN); /* a stop's SIGINT is for its steps; it says how they ended */
            signal(SIGTERM, SIG_IGN);
            signal(SIGHUP, SIG_IGN);
            signal(SIGCHLD, SIG_DFL);
            sigset_t none;
            sigemptyset(&none);
            sigprocmask(SIG_SETMASK, &none, NULL);
            job_path(j->id, "log", path, sizeof path);
            int rlog = open(path, O_WRONLY | O_APPEND | O_CLOEXEC | O_NOFOLLOW);
            job_path(j->id, "cgroup.procs", path, sizeof path);
            if (cgroup_write(AT_FDCWD, path, "0") < 0) {
                if (rlog >= 0) dprintf(rlog, "locachy-jobs: cannot enter %s: %s; not run\n", path, strerror(errno));
                _exit(125); /* never outside its cgroup */
            }
            const struct kind *k = j->kind;
            /* Not CLOEXEC: each step inherits it, so package tools see the held domain. */
            if (k->flags & KF_PKG_DOMAIN) {
                int domain = open(JOBS_PKG_LOCK, O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
                if (domain < 0 || flock(domain, LOCK_EX) < 0) {
                    if (rlog >= 0) dprintf(rlog, "locachy-jobs: cannot take %s: %s; not run\n", JOBS_PKG_LOCK, strerror(errno));
                    _exit(125);
                }
            }
            if (j->image_sha256[0]) {
                char digest[65];
                struct stat st;
                long long bytes;
                job_path(j->id, "input", path, sizeof path);
                int ifd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
                int intact = ifd >= 0 && fstat(ifd, &st) == 0 && S_ISREG(st.st_mode) &&
                             (long long)st.st_size == j->image_size &&
                             sha256_stream(ifd, -1, j->image_size, &bytes, digest) == 0 &&
                             strcmp(digest, j->image_sha256) == 0;
                if (ifd >= 0) close(ifd);
                if (!intact) {
                    if (rlog >= 0) dprintf(rlog, "locachy-jobs: its image is not as it was when the job was accepted; not run\n");
                    _exit(125);
                }
            }
            int status = 0, steps = (k->flags & KF_TWO_STEP) ? 2 : 1;
            const char *a[JOBS_ARGS_MAX + 1];
            job_args(j, a);
            char tool[256], *argv[JOBS_ARGS_MAX + 8];
            if (k->tool[0] == '/') base_copy_z(tool, sizeof tool, k->tool);
            else snprintf(tool, sizeof tool, "%s/%s", JOBS_BIN, k->tool);
            for (int step = 0; step < steps && status == 0; step++) {
                int argc = 0;
                argv[argc++] = tool;
                if (k->flags & KF_TWO_STEP) {
                    argv[argc++] = step == 0 ? "remove" : "install";
                    argv[argc++] = (char *)a[step];
                } else {
                    for (int i = 0; i < 3 && k->fixed[i]; i++) argv[argc++] = (char *)k->fixed[i];
                    for (int i = 0; i < j->nargs; i++) argv[argc++] = (char *)a[i];
                }
                argv[argc] = NULL;
                pid_t cpid = fork();
                if (cpid == 0) {
                    int input = j->input >= 0 ? j->input : open("/dev/null", O_RDONLY | O_CLOEXEC);
                    if (input < 0 || dup2(input, STDIN_FILENO) < 0) _exit(126);
                    if (input != STDIN_FILENO) close(input);
                    if (rlog >= 0) { dup2(rlog, STDOUT_FILENO); dup2(rlog, STDERR_FILENO); }
                    signal(SIGINT, SIG_DFL); signal(SIGTERM, SIG_DFL); signal(SIGHUP, SIG_DFL);
                    umask(022);
                    unsetenv("LOCACHY_CONTROL");
                    unsetenv("LOCACHY_PKG_LOCK");
                    execv(argv[0], argv);
                    dprintf(STDERR_FILENO, "locachy-jobs: cannot run %s: %s\n", argv[0], strerror(errno));
                    _exit(127);
                }
                int st;
                status = base_child_wait(cpid, 0, 0, &st) < 0 ? 126 : WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
            }
            char exit_text[32];
            job_path(j->id, "exit", path, sizeof path);
            int exit_len = snprintf(exit_text, sizeof exit_text, "%d\n", status);
            if (exit_len <= 0 || conf_write_atomic(path, exit_text, (size_t)exit_len, 0600) < 0) {
                int saved_err = errno;
                if (rlog >= 0) dprintf(rlog, "locachy-jobs: cannot publish %s: %s\n", path, strerror(saved_err));
                say("locachy-jobs: cannot publish %s: %s", path, strerror(saved_err));
            }
            _exit(status & 255);
        }
        if (lock >= 0) close(lock);
        if (pid < 0) {
            job_transition(j, JOB_EV_FINISH, 126);
            continue;
        }
        if (j->input >= 0) { close(j->input); j->input = -1; } /* only the runner keeps this job's input */
        j->runner = pid;
        job_transition(j, JOB_EV_START, -1);
        return;
    }
}

/* --- Starting again: the jobs of the last run --- */

static int lock_held(const struct job *j)
{
    char path[512];
    job_path(j->id, "run", path, sizeof path);
    int fd = open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return 0;
    int held = flock(fd, LOCK_EX | LOCK_NB) < 0 && errno == EWOULDBLOCK;
    close(fd);
    return held;
}

/* --- Requests --- */

struct conn {
    int fd;
    pid_t pid;
    char from[32];
};
static struct conn conns[MAX_CONNS];
static int nconns;

static void request(struct conn *c)
{
    static char msg[JOBS_MSG_MAX + 1], reply[JOBS_MSG_MAX];
    const char *fields[JOBS_MAX + 2] = { "error" };
    char why[160], text[JOBS_LOG_TAIL], id_s[16], pos_s[16];
    int input = -1;
    size_t nfds = 0;
    ssize_t len = base_packet_recv(c->fd, msg, sizeof msg - 1, &input, 1, &nfds, MSG_DONTWAIT);
    if (len <= 0) {
        if (len < 0 && errno == EMSGSIZE) { fields[1] = "malformed request"; goto send_reply; }
        if (len == 0 || errno != EAGAIN) goto disconnect;
        return; /* no packet and therefore no received descriptor */
    }
    char *f[JOBS_ARGS_MAX + 4];
    int n = base_packet_fields(msg, (size_t)len, f, (int)(sizeof f / sizeof *f));
    struct job *j = NULL;
    if (n >= 2 && f[1][0] && strspn(f[1], "0123456789") == strlen(f[1]) && strlen(f[1]) <= 9) {
        j = job_by_id(atoi(f[1]));
    }
    if (n == 0 || msg[len - 1] == '\0' || (nfds > 0 && strcmp(f[0], "submit") != 0)) {
        fields[1] = "malformed request";
    } else if (strcmp(f[0], "submit") == 0 && n >= 2) {
        const struct kind *k = kind_named(f[1]);
        char args_text[ARGS_TEXT];
        if (!k) { fields[1] = "no such kind of job"; goto send_reply; }
        if (drain_epoch) { fields[1] = "the system is shutting down; no new system job is accepted"; goto send_reply; }
        if (n - 2 >= JOBS_ARGS_MAX) { fields[1] = "too many arguments"; goto send_reply; }
        const char *args[JOBS_ARGS_MAX] = { 0 };
        for (int i = 2; i < n; i++) args[i - 2] = f[i];
        if (!valid_args(k, args, n - 2)) {
            snprintf(why, sizeof why, "the arguments of %s are not valid", k->name);
            fields[1] = why;
            goto send_reply;
        }
        /* An app's build: the kind (and so the package domain) is the one its
         * configuration says now, never the one a caller would rather have. */
        if (!strcmp(k->name, "app-build") || !strcmp(k->name, "app-host-build")) {
            char cpath[512], lpath[520], ctext[65537];
            struct stat cst;
            snprintf(cpath, sizeof cpath, "%s/%s.conf", JOBS_CONTAINERS, f[2]);
            snprintf(lpath, sizeof lpath, "%s.lock", cpath);
            if (access(cpath, F_OK) != 0) {
                snprintf(why, sizeof why, "there is no app %s", f[2]);
                fields[1] = why;
                goto send_reply;
            }
            int lfd = open(lpath, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (lfd < 0 || fstat(lfd, &cst) < 0 || !S_ISREG(cst.st_mode) || cst.st_nlink != 1 ||
                cst.st_uid != (uid_t)JOBS_UID || flock(lfd, LOCK_EX) < 0) {
                snprintf(why, sizeof why, "the configuration of %s cannot be locked", f[2]);
                if (lfd >= 0) close(lfd);
                fields[1] = why;
                goto send_reply;
            }
            ssize_t clen;
            int host = -1, cfd = open(cpath, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
            if (cfd < 0) {
                snprintf(why, sizeof why, "the configuration of %s cannot be read: %s", f[2], strerror(errno));
            } else if (fstat(cfd, &cst) < 0 || !S_ISREG(cst.st_mode) || cst.st_uid != (uid_t)JOBS_UID || (cst.st_mode & 022)) {
                snprintf(why, sizeof why, "the configuration of %s is not root's own file", f[2]);
            } else if ((clen = base_read_regular_fd(cfd, ctext, sizeof ctext)) < 0) {
                if (errno == EFBIG) snprintf(why, sizeof why, "the configuration of %s is too large", f[2]);
                else snprintf(why, sizeof why, "the configuration of %s cannot be read: %s", f[2], strerror(errno));
            } else {
                char value[3] = ""; /* at least two bytes of the value to reject a longer one */
                struct conf_field field = { "host", value, sizeof value, 0 };
                if (conf_read_fields_text(ctext, (size_t)clen, &field, 1) < 0)
                    snprintf(why, sizeof why, _("the configuration of %s cannot be parsed: %s"), f[2], strerror(errno));
                else host = !strcmp(value, "1");
            }
            if (cfd >= 0) close(cfd);
            close(lfd);
            if (host < 0) { fields[1] = why; goto send_reply; }
            if (host != !strcmp(k->name, "app-host-build")) {
                fields[1] = "the app's host setting changed; open it again";
                goto send_reply;
            }
        }
        ssize_t packed = base_packet_pack(args_text, sizeof args_text, args);
        if (packed < 0) { fields[1] = "the arguments are too long"; goto send_reply; }
        int need_in = needs_input(k, args, n - 2);
        int ready = 0;
        if (need_in && input >= 0) {
            /* Input must already be complete: a bounded anonymous read pipe with no writer. */
            struct stat ist;
            struct statfs ifs;
            int bytes = 0, flags = fcntl(input, F_GETFL);
            struct pollfd pfd = { .fd = input, .events = POLLIN };
            ready = flags >= 0 && (flags & O_ACCMODE) == O_RDONLY && fstat(input, &ist) == 0 &&
                    S_ISFIFO(ist.st_mode) && fstatfs(input, &ifs) == 0 && ifs.f_type == PIPEFS_MAGIC &&
                    ioctl(input, FIONREAD, &bytes) == 0 && bytes > 0 && bytes <= JOBS_INPUT_MAX &&
                    poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLHUP);
        }
        if ((need_in && !ready) || (!need_in && input >= 0)) {
            fields[1] = "this kind needs exactly its complete RAM-only input pipe, or takes no input";
            goto send_reply;
        }
        struct queue_summary q = queue_summary(0);
        if (q.queued >= JOBS_QUEUED_MAX) { fields[1] = "the queue is full"; goto send_reply; }
        if (njobs == JOBS_MAX) prune(q.ended);
        if (njobs == JOBS_MAX) { fields[1] = "too many jobs"; goto send_reply; }
        /* Its image, copied into JOBS_DIR/ID.input now: the job's argument names the copy. */
        int image = k->image_arg;
        char spool[512] = "", digest[65] = "";
        long long image_bytes = 0;
        if (image >= 0) {
            struct stat ist;
            job_path(next_id, "input", spool, sizeof spool);
            int in = open(f[2 + image], O_RDONLY | O_CLOEXEC | O_NOFOLLOW), out = -1;
            why[0] = '\0';
            if (in < 0 || fstat(in, &ist) < 0 || !S_ISREG(ist.st_mode))
                snprintf(why, sizeof why, "the image cannot be read: %s", in < 0 ? strerror(errno) : "not a regular file");
            else if (ist.st_size > JOBS_IMAGE_MAX)
                snprintf(why, sizeof why, "the image is larger than %lld MiB", JOBS_IMAGE_MAX / (1024 * 1024));
            else if ((out = open(spool, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600)) < 0)
                snprintf(why, sizeof why, "the image cannot be taken: %s", strerror(errno));
            else {
                int ok = sha256_stream(in, out, JOBS_IMAGE_MAX, &image_bytes, digest) == 0 && fsync(out) == 0;
                if (close(out) < 0) ok = 0;
                if (!ok) { unlink(spool); snprintf(why, sizeof why, "the image could not be copied or hashed"); }
            }
            if (in >= 0) close(in);
            if (why[0]) { fields[1] = why; goto send_reply; }
            args[image] = spool;
            packed = base_packet_pack(args_text, sizeof args_text, args);
            if (packed < 0) {
                unlink(spool);
                fields[1] = "the arguments are too long";
                goto send_reply;
            }
        }
        struct job *nj = &jobs[njobs++];
        *nj = (struct job){ .id = next_id++, .kind = k, .image_size = image_bytes,
                            .pidfd = PIDFD_NOT_ADOPTED, .input = input, .status = -1,
                            .nargs = n - 2, .submitted = (long long)time(NULL) };
        input = -1;
        base_copy_z(nj->image_sha256, sizeof nj->image_sha256, digest);
        if (nj->nargs) memcpy(nj->args, args_text, (size_t)packed + 1);
        snprintf(nj->state, sizeof nj->state, "queued");
        base_copy_z(nj->from, sizeof nj->from, c->from);
        save(nj);
        say("locachy-jobs: job %d (%s) queued by %s", nj->id, nj->kind->name, c->from);
        int id = nj->id;
        advance_queue(); /* may move jobs: by id from here */
        struct job *cur = job_by_id(id);
        unsigned cf = cur ? jobs_state_flags(cur->state) : JOBS_STATE_TERMINAL;
        int pos = queue_position(id, cf);
        snprintf(id_s, sizeof id_s, "%d", id);
        snprintf(pos_s, sizeof pos_s, "%d", pos);
        fields[0] = "ok";
        fields[1] = id_s;
        fields[2] = pos_s;
    } else if (strcmp(f[0], "drain") == 0 && n == 2) {
        char *end = NULL;
        unsigned long long epoch = strtoull(f[1], &end, 10);
        /* The socket was already checked for UID and cgroup at accept. */
        int may_drain = 1;
#ifndef JOBS_TEST_DRAIN_ANY
        may_drain = c->pid == JOBS_DRAIN_PID;
#endif
        if (!may_drain || !f[1][0] || !end || *end || epoch == 0 || epoch < drain_epoch) {
            fields[1] = "drain refused";
        } else {
            if (epoch != drain_epoch) {
                drain_epoch = epoch;
                char dtext[32];
                int dlen = snprintf(dtext, sizeof dtext, "%llu\n", drain_epoch);
                if (dlen <= 0 || conf_write_atomic(JOBS_DRAIN_FILE, dtext, (size_t)dlen, 0600) < 0)
                    say("locachy-jobs: cannot save drain epoch: %s", strerror(errno));
            }
            if (drain_fd >= 0) close(drain_fd);
            drain_fd = c->fd;
            *c = conns[--nconns];
            say("locachy-jobs: draining for process 1, epoch %llu", drain_epoch);
            advance_queue();
            return;
        }
    } else if (strcmp(f[0], "list") == 0 && n == 1) {
        /* Allow 16 bytes per number, the field caps, and eight separators. */
        enum { ROW_SIZE = 3 * 16 + 24 + 16 + 32 + ROW_ARGS + ROW_LAST + sizeof "firmware" + 8 };
        _Static_assert(sizeof "ok" + JOBS_MAX * ROW_SIZE <= JOBS_MSG_MAX, "job rows must fit one reply");
        fields[0] = "ok";
        /* The request text is no longer needed; use its buffer for the rows. */
        for (int i = 0; i < njobs; i++) {
            char *slot = msg + (size_t)i * ROW_SIZE;
            row(&jobs[i], slot, ROW_SIZE);
            fields[i + 1] = slot;
        }
    } else if ((strcmp(f[0], "status") == 0 || strcmp(f[0], "log") == 0) && n == 2) {
        if (!j) fields[1] = "no such job";
        else {
            if (f[0][0] == 's') row(j, text, sizeof text);
            else log_tail(j, text, sizeof text, 0);
            fields[0] = "ok";
            fields[1] = text;
        }
    } else if (strcmp(f[0], "cancel") == 0 && (n == 2 || (n == 3 && strcmp(f[2], "confirm") == 0))) {
        if (!j) {
            fields[1] = "no such job";
        } else {
            unsigned flags = jobs_state_flags(j->state);
            if (flags & JOBS_STATE_TERMINAL) {
                fields[0] = "ok";
                fields[1] = "ended";
            } else if (flags & JOBS_STATE_QUEUED) {
                job_transition(j, JOB_EV_CANCEL_QUEUED, -1);
                advance_queue();
                fields[0] = "ok";
                fields[1] = "removed";
            } else if (n != 3) {
                snprintf(why, sizeof why, "job %d runs: stopping it can leave the system half-changed; cancel %d confirm",
                         j->id, j->id);
                fields[0] = "confirm";
                fields[1] = why;
            } else {
                job_transition(j, JOB_EV_STOP, -1);
                fields[0] = "ok";
                fields[1] = "stopping";
            }
        }
    } else {
        fields[1] = "unknown request";
    }
send_reply:
    if (input >= 0) { close(input); input = -1; }
    len = base_packet_pack(reply, sizeof reply, fields);
    if (len >= 0 && base_packet_send(c->fd, reply, (size_t)len, NULL, 0, MSG_DONTWAIT) == 0) return;
disconnect:
    if (input >= 0) close(input);
    close(c->fd);
    *c = conns[--nconns];
}

static void stop_on_signal(int sig, void *arg)
{
    if (sig == SIGTERM || sig == SIGINT) *(int *)arg = 1;
}

int main(int argc, char **argv)
{
    (void)argv;
    if (argc != 1) {
        fprintf(stderr, "usage: locachy-jobs (the service: rc.conf service_jobs)\n");
        return 2;
    }
    umask(077);
    if (geteuid() != JOBS_UID) {
        say("locachy-jobs: the service runs as root");
        return 2;
    }
    /* JOBS_DIR: root's, 0700, not a link; its parent made if missing. */
    {
        char parent[sizeof JOBS_DIR];
        if (base_path_parent(JOBS_DIR, parent, sizeof parent) == 0 && strcmp(parent, "/") &&
            strcmp(parent, ".") && mkdir(parent, 0755) == 0) chmod(parent, 0755);
        int dfd = (mkdir(JOBS_DIR, 0700) < 0 && errno != EEXIST) ? -1 :
                  open(JOBS_DIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        struct stat st;
        int ok = dfd >= 0 && fstat(dfd, &st) == 0 && st.st_uid == geteuid() && fchmod(dfd, 0700) == 0;
        if (dfd >= 0) close(dfd);
        if (!ok) {
            say("locachy-jobs: %s is not a folder of root's", JOBS_DIR);
            return 1;
        }
    }
    /* JOBS_CGROUP/service, entered. */
    {
        if ((mkdir(JOBS_CGROUP, 0755) < 0 && errno != EEXIST) ||
            (mkdir(JOBS_CGROUP "/service", 0755) < 0 && errno != EEXIST) ||
            cgroup_write(AT_FDCWD, JOBS_CGROUP "/service/cgroup.procs", "0") < 0) {
            say("locachy-jobs: cannot enter %s/service: %s", JOBS_CGROUP, strerror(errno));
            return 1;
        }
    }
    const int handled[] = { SIGCHLD, SIGTERM, SIGINT, SIGHUP };
    int signals = base_signalfd_open(handled, sizeof handled / sizeof *handled, 1, NULL);
    if (signals < 0) { say("locachy-jobs: signalfd: %s", strerror(errno)); return 1; }
    signal(SIGPIPE, SIG_IGN);
    /* Restore saved drain epoch and jobs from the last run. */
    {
        char path[512], line[ARGS_TEXT + 16];
        long long epoch;
        drain_epoch = base_read_ll(JOBS_DRAIN_FILE, &epoch) == 0 && epoch > 0 ? (unsigned long long)epoch : 0;
        DIR *d = opendir(JOBS_DIR);
        struct dirent *e;
        while (d && (e = readdir(d)) != NULL && njobs < JOBS_MAX) {
            int id = 0, nlen = 0;
            if (sscanf(e->d_name, "%d.state%n", &id, &nlen) != 1 || id <= 0 || e->d_name[nlen] != '\0') continue;
            snprintf(path, sizeof path, "%s/%s", JOBS_DIR, e->d_name);
            FILE *in = fopen(path, "re");
            if (!in) continue;
            struct job cur = { .id = id, .pidfd = PIDFD_NOT_ADOPTED, .input = -1 };
            char kind[24] = ""; /* kind field width of the saved row */
            enum { STATE_INT, STATE_PID = -1, STATE_LL = -2 };
            const struct { const char *key; void *out; int size; } fields[] = {
                { "kind", kind, sizeof kind }, { "state", cur.state, sizeof cur.state },
                { "status", &cur.status, STATE_INT }, { "from", cur.from, sizeof cur.from },
                { "runner", &cur.runner, STATE_PID }, { "submitted", &cur.submitted, STATE_LL },
                { "started", &cur.started, STATE_LL }, { "ended", &cur.ended, STATE_LL },
                { "last", cur.last, sizeof cur.last }, { "image_size", &cur.image_size, STATE_LL },
                { "image_sha256", cur.image_sha256, sizeof cur.image_sha256 },
            };
            size_t used = 0;
            /* Keep the bounded state-file grammar: split at the first '=' and strip only LF. */
            while (fgets(line, sizeof line, in)) {
                line[strcspn(line, "\n")] = '\0';
                char *v = strchr(line, '=');
                if (!v) continue;
                *v++ = '\0';
                if (!strcmp(line, "arg")) {
                    size_t an = strlen(v) + 1;
                    if (cur.nargs < JOBS_ARGS_MAX && an <= sizeof cur.args - used) {
                        memcpy(cur.args + used, v, an);
                        used += an;
                        cur.nargs++;
                    }
                    continue;
                }
                for (size_t i = 0; i < sizeof fields / sizeof *fields; i++) {
                    if (strcmp(line, fields[i].key)) continue;
                    void *out = fields[i].out;
                    switch (fields[i].size) {
                    case STATE_INT: *(int *)out = atoi(v); break;
                    case STATE_PID: *(pid_t *)out = (pid_t)atoi(v); break;
                    case STATE_LL: *(long long *)out = atoll(v); break;
                    default: base_copy_z(out, (size_t)fields[i].size, v); break;
                    }
                    break;
                }
            }
            fclose(in);
            if (id >= next_id) next_id = id + 1;
            cur.kind = kind_named(kind);
            if (!cur.kind || !jobs_state_flags(cur.state)) continue;
            int pos = njobs++;
            while (pos > 0 && jobs[pos - 1].id > cur.id) { jobs[pos] = jobs[pos - 1]; pos--; }
            jobs[pos] = cur;
            struct job *j = &jobs[pos];
            const char *a[JOBS_ARGS_MAX + 1];
            if ((jobs_state_flags(j->state) & JOBS_STATE_QUEUED) &&
                (!valid_args(j->kind, job_args(j, a), j->nargs) || needs_input(j->kind, a, j->nargs))) {
                snprintf(j->state, sizeof j->state, "failed"); /* invalid or RAM-only input lost: never run */
                j->status = 125;
                snprintf(j->last, sizeof j->last, "not run after service restart: input unavailable or arguments invalid; submit again");
                j->ended = (long long)time(NULL);
                save(j);
            }
        }
        if (d) closedir(d);
        for (int i = 0; i < njobs; i++) {
            struct job *j = &jobs[i];
            if (!(jobs_state_flags(j->state) & (JOBS_STATE_RUNNING | JOBS_STATE_STOPPING)) || j->pidfd != PIDFD_NOT_ADOPTED) continue;
            if (j->runner > 0 && lock_held(j)) {
                j->pidfd = (int)syscall(SYS_pidfd_open, j->runner, 0);
                if (lock_held(j)) {
                    say("locachy-jobs: job %d (%s) still runs (runner %d): watched", j->id, j->kind->name, (int)j->runner);
                    if (jobs_state_flags(j->state) & JOBS_STATE_STOPPING) j->stop_at = uptime() + JOBS_STOP_GRACE;
                    continue;
                }
            }
            say("locachy-jobs: job %d (%s) ended while the service did not run", j->id, j->kind->name);
            job_transition(j, JOB_EV_FINISH, -1);
        }
    }
    int listener = base_unix_listen(JOBS_CONTROL, SOCK_SEQPACKET, 0600);
    if (listener < 0) { say("locachy-jobs: cannot listen on %s: %s", JOBS_CONTROL, strerror(errno)); return 1; }
    advance_queue();
    say("locachy-jobs: ready: %d jobs kept", njobs);

    for (;;) {
        struct pollfd p[2 + MAX_CONNS + JOBS_MAX];
        int watched[JOBS_MAX], n = 0, nwatched = 0, timeout = -1, completed = 0;
        p[n++] = (struct pollfd){ .fd = signals, .events = POLLIN };
        p[n++] = (struct pollfd){ .fd = listener, .events = POLLIN };
        for (int i = 0; i < nconns; i++) p[n++] = (struct pollfd){ .fd = conns[i].fd, .events = POLLIN };
        for (int i = 0; i < njobs; i++) {
            struct job *j = &jobs[i];
            if (j->pidfd >= 0) {
                watched[nwatched++] = j->id;
                p[n++] = (struct pollfd){ .fd = j->pidfd, .events = POLLIN };
            } else if (j->pidfd == PIDFD_LOCK_ONLY && (timeout < 0 || timeout > 1000)) timeout = 1000;
            if (j->stop_at > 0) {
                int left = (int)((j->stop_at - uptime()) * 1000) + 1;
                if (timeout < 0 || left < timeout) timeout = left < 0 ? 0 : left;
            }
        }
        if (poll(p, (nfds_t)n, timeout) < 0 && errno != EINTR) { say("locachy-jobs: poll: %s", strerror(errno)); return 1; }
        if (p[0].revents & POLLIN) {
            int stop = 0, status;
            if (base_signalfd_drain(signals, stop_on_signal, &stop) < 0) {
                say("locachy-jobs: cannot read signals: %s", strerror(errno));
                return 1;
            }
            for (pid_t pid; (pid = waitpid(-1, &status, WNOHANG)) > 0;)
                for (int i = 0; i < njobs; i++)
                    if (jobs[i].runner == pid && jobs[i].pidfd == PIDFD_NOT_ADOPTED) {
                        job_transition(&jobs[i], JOB_EV_FINISH, WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
                        completed = 1;
                        break;
                    }
            if (stop) {
                struct queue_summary q = queue_summary(0);
                int pending = njobs - q.ended;
                prune(q.ended);
                say("locachy-jobs: ending; %d job%s not ended", pending, pending == 1 ? "" : "s");
                close(listener);
                unlink(JOBS_CONTROL);
                return 0;
            }
        }
        for (int i = 0; i < nwatched; i++) {
            if (!(p[2 + nconns + i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            struct job *j = job_by_id(watched[i]);
            if (j && j->pidfd >= 0) { close(j->pidfd); j->pidfd = PIDFD_LOCK_ONLY; }
        }
        for (int i = 0; i < njobs; i++) {
            struct job *j = &jobs[i];
            if (j->pidfd == PIDFD_LOCK_ONLY && !lock_held(j)) {
                job_transition(j, JOB_EV_FINISH, -1);
                completed = 1;
                continue;
            }
            if (j->stop_at > 0 && uptime() >= j->stop_at) {
                char path[512];
                say("locachy-jobs: job %d (%s) still runs %d s after its stop: killed", j->id, j->kind->name, JOBS_STOP_GRACE);
                j->stop_at = 0;
                job_path(j->id, "cgroup.kill", path, sizeof path);
                (void)cgroup_write(AT_FDCWD, path, "1");
                if (j->runner > 0) kill(-j->runner, SIGKILL);
            }
        }
        if (completed) advance_queue();
        for (int i = nconns - 1; i >= 0; i--)
            if (p[2 + i].revents & (POLLIN | POLLHUP | POLLERR)) request(&conns[i]);
        if (p[1].revents & POLLIN) {
            int s = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK), accepted = 0;
            if (s >= 0 && nconns < MAX_CONNS) {
                const uid_t uid = JOBS_UID;
                const struct base_unix_policy policy = { .uids = &uid, .nuids = 1, .proc_root = JOBS_PROC,
                                                         .flags = BASE_UNIX_ALLOW_NO_PIDFD };
                struct base_unix_peer peer;
                struct conn *nc = &conns[nconns];
                int ok = base_unix_peer(s, &policy, &peer) == 0;
                const char *why = ok ? peer.cgroup : errno == ESRCH ? "gone" : strerror(errno);
                snprintf(nc->from, sizeof nc->from, "%.*s", (int)sizeof nc->from - 1, peer.comm[0] ? peer.comm : "?");
                for (char *cp = nc->from; *cp; cp++) if ((unsigned char)*cp < 32 || *cp == 127 || *cp == '=') *cp = '_';
                enum base_cgroup_peer_kind pkind = base_cgroup_peer_kind(peer.cgroup);
                nc->pid = peer.id.pid;
                if (!ok && nc->pid > 0 && peer.id.uid != uid)
                    say("locachy-jobs: pid %d (uid %u) refused: not root", (int)nc->pid, (unsigned)peer.id.uid);
                else if (!ok || pkind == BASE_PEER_CONTAINER || pkind == BASE_PEER_UNKNOWN)
                    say("locachy-jobs: pid %d (%s) refused: %s%s", (int)nc->pid, nc->from, ok ? "0::" : "", why);
                base_unix_peer_close(&peer);
                accepted = ok && (pkind == BASE_PEER_HOST || pkind == BASE_PEER_WINDOW);
            }
            if (accepted) conns[nconns++].fd = s;
            else if (s >= 0) close(s);
        }
    }
}
