#!/usr/bin/env python3
"""Actual init unlock/resume functions with disks, token results and UI doubled.
No block devices, TPM, mounts or real hibernation are used. The LUKS metadata
is deliberately untrusted; only a successful unlock can authorize resume.
  python3 -B tools/test-init-unlock.py [SCRATCH_PARENT]
Requires a C compiler (cc).
"""
from pathlib import Path
import os
import subprocess
import sys
import tempfile

SOURCE = Path(__file__).resolve().parents[1]
SCRATCH = sys.argv[1] if len(sys.argv) > 1 else None


def function(source, declaration):
    start = source.index(declaration)
    return source[start:source.index("\n}\n", start) + 3]


PREFIX = r'''
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/sysmacros.h>
#endif
#include "exec.h"
static char policy_root_luks_uuid[48], policy_swap_luks_uuid[48];
static int policy_require_luks;
static char luks_root_dev[64], luks_swap_dev[64], resume_dev[16], winmaint_luks_pass[256];
static const char *cryptsetup_path;
static int root_open, swap_open, resume_image, luks_only, luks_passphrase_entered, coldplug_settled = -1;
/* The clock, and when (ms, -1: never) the TPM's devices are there and the
 * initramfs's drivers have settled (coldplug_settled's end). */
#define SETTLED_FD 4321
static int64_t clock_ms, tpm_at, settled_at, page_at;
static int dumps, no_screen;
static const char *asked_why, *stopped;
static int tpm_there(void) { return tpm_at >= 0 && clock_ms >= tpm_at; }
static int root_found, swap_found, root_token_ok, swap_token_ok, pass_ok, swap_pass_ok, image;
static int root_tokens, swap_tokens, root_passphrases, swap_passphrases, prompts, resume_writes;
static const char *metadata;
static char order[32];
static int check_luks_dev(const char *dev) { (void)dev; return 0; }
static void each_block_dev(int (*fn)(const char *)) {
    (void)fn;
    if (root_found) strcpy(luks_root_dev, "/fixture/root");
    if (swap_found) strcpy(luks_swap_dev, "/fixture/swap");
}
static int fixture_access(const char *path, int mode) { (void)mode; return strncmp(path, "/dev/tpm", 8) || tpm_there() ? 0 : -1; }
static int fixture_mkdir(const char *path, mode_t mode) { (void)path; (void)mode; return 0; }
static void dm_control_open(void) {}
static void node_from_sysfs(const char *dev, const char *sys, mode_t type) { (void)dev; (void)sys; (void)type; }
static void measure_phase(const char *phase) { (void)phase; }
static void say(const char *fmt, ...) { (void)fmt; }
static int run_cryptsetup(const char *cs, const char *dev, const char *mapper, const char *pass) {
    (void)cs; (void)mapper;
    int swap = strstr(dev, "swap") != NULL;
    if (pass) {
        if (swap) swap_passphrases++; else root_passphrases++;
        return pass_ok || (swap && swap_pass_ok) ? 0 : -1;
    }
    assert(strlen(order) + 2 < sizeof order);
    strcat(order, swap ? "S" : "R");
    if (swap) { swap_tokens++; return swap_token_ok && tpm_there() ? 0 : -1; }
    root_tokens++; return root_token_ok && tpm_there() ? 0 : -1;
}
static int block_matches(const char *dev, off_t offset, const char *sig, int label) {
    (void)dev; (void)offset;
    return label ? 1 : !strcmp(sig, image ? "S1SUSPEND" : "SWAPSPACE2");
}
static int swap_matches(const char *dev, const char *sig) { return block_matches(dev, 0, sig, 0); }
static int is_mapper(const char *dev, const char *name) { (void)dev; (void)name; return 1; }
static int fixture_stat(const char *dev, struct stat *st) {
    (void)dev; st->st_rdev = makedev(253, 0); return 0;
}
int base_write_file(int dirfd, const char *path, const char *value) {
    assert(dirfd == AT_FDCWD); (void)value; assert(!strcmp(path, "/sys/power/resume")); resume_writes++; return 0;
}
static int screen_open(const char *font) { (void)font; page_at = clock_ms; return !no_screen; }
static const char *boot_failed(const char *why) { stopped = why; return ""; }
static void console_graphics(void) {}
static void screen_extended(int on) { (void)on; }
static void keys_leds(int on) { (void)on; }
static void keys_release(void) {}
static void screen_release(void) {}
static const char *typed = "fixture passphrase";
static void ask_secret(const char *title, const char *label, const char *why, char *out, size_t size) {
    (void)title; (void)label; if (!prompts++) asked_why = why; snprintf(out, size, "%s", typed);
}
/* duress.h, doubled: the verifier is there when armed, and "fixture duress"
 * matches it. The real wipe powers off and never returns; this one records
 * how many passphrases had been tried at the first call. */
static int boot_duress_enabled, duress_armed, duress_wipes, wipe_after_passphrases, high;
static int duress_configured(void) { return duress_armed; }
static int duress_matches(const char *pw) { return !strcmp(pw, "fixture duress"); }
static void duress_wipe(void) {
    if (!duress_wipes++) wipe_after_passphrases = root_passphrases + swap_passphrases;
}
/* The boot policy's lock_mode (boot_policy_high) and optional require_luks. */
static const char *policy_text;
ssize_t base_read_text(const char *path, char *out, size_t size) {
    (void)path;
    if (policy_text) return snprintf(out, size, "%s", policy_text);
    return high ? snprintf(out, size, "lock_mode=high\n") : 0;
}
int64_t base_monotonic_ms(void) { return clock_ms; }
int base_deadline_left_ms(const struct base_deadline *d) { return d->at_ms > clock_ms ? (int)(d->at_ms - clock_ms) : 0; }
static int fixture_poll(struct pollfd *p, nfds_t n, int timeout) {
    assert(n == 1 && p->fd == SETTLED_FD && timeout >= 0);
    if (settled_at >= 0 && settled_at <= clock_ms + timeout) {
        if (settled_at > clock_ms) clock_ms = settled_at;
        return 1;
    }
    clock_ms += timeout;
    return 0;
}
static int fixture_close(int fd) { assert(fd == SETTLED_FD); return 0; }
/* tpm_token_device reads this metadata via base_child_run. It cannot authorize
 * the cryptsetup fixture, whose root token result is independent. */
int base_child_run(const struct base_child_spec *s) {
    dumps++;
    if (s->out.buf && s->out.cap) snprintf(s->out.buf, s->out.cap, "%s", metadata ? metadata : "");
    return 0;
}
#define access fixture_access
#define mkdir fixture_mkdir
#define poll fixture_poll
#define close fixture_close
#define stat(dev, st) fixture_stat(dev, st)
'''

SUFFIX = r'''
static void reset(const char *json) {
    root_found = swap_found = image = swap_token_ok = 1;
    root_token_ok = pass_ok = swap_pass_ok = 0;
    root_tokens = swap_tokens = root_passphrases = swap_passphrases = prompts = resume_writes = 0;
    root_open = swap_open = resume_image = luks_only = luks_passphrase_entered = 0;
    luks_root_dev[0] = luks_swap_dev[0] = order[0] = winmaint_luks_pass[0] = '\0';
    cryptsetup_path = NULL; metadata = json;
    boot_duress_enabled = duress_armed = duress_wipes = wipe_after_passphrases = high = 0;
    policy_text = NULL;
    policy_root_luks_uuid[0] = policy_swap_luks_uuid[0] = '\0';
    policy_require_luks = 0;
    clock_ms = tpm_at = page_at = dumps = no_screen = 0;
    settled_at = coldplug_settled = -1;
    asked_why = stopped = NULL;
    typed = "fixture passphrase";
}
/* Process 1 has found the disk, and the other drivers are still loading. */
static void drivers_loading(int64_t tpm, int64_t settled) {
    tpm_at = tpm; settled_at = settled; coldplug_settled = SETTLED_FD;
}
static void try_resume(void) {
    luks_only = luks_root_dev[0] != '\0';
    check_resume_dev("/fixture/swap-mapper");
}
int main(void) {
    const char *forged[] = {
        "{\"tokens\": {}}",
        "{\"tokens\": {\"0\": {\"type\": \"locachy-tpm12\", \"keyslots\": [\"0\"], \"blob\": \"00\"}}}",
        "{\"tokens\": {\"0\": {\"type\": \"systemd-tpm2\", \"keyslots\": [\"0\"], \"tpm2-blob\": \"AA==\"}}}",
    };
    for (size_t i = 0; i < sizeof forged / sizeof forged[0]; i++) {
        reset(forged[i]);
        unlock_luks(); try_resume();
        assert(!root_open && root_tokens == 1 && swap_tokens == 1 && !strcmp(order, "SR"));
        assert(prompts == 5 && root_passphrases == 5 && !swap_passphrases);
        assert(!resume_image && !resume_writes);
    }
    puts("PASS missing/forged root TPM metadata never authorizes resume; five failed passphrases remain closed");

    reset(""); /* luksDump can find nothing, but the real token still works */
    root_token_ok = 1;
    unlock_luks(); try_resume();
    assert(root_open && swap_open && root_tokens == 1 && swap_tokens == 1 && !strcmp(order, "SR"));
    assert(resume_image && resume_writes == 1 && !prompts && !luks_passphrase_entered);
    puts("PASS successful root and swap token unlocks authorize resume without typing or metadata detection");

    reset(forged[1]); pass_ok = 1;
    unlock_luks();
    assert(!strcmp(winmaint_luks_pass, typed));
    try_resume();
    assert(winmaint_luks_pass[0] == '\0');
    assert(root_open && prompts == 1 && root_passphrases == 1 && luks_passphrase_entered);
    assert(!resume_image && resume_writes == 1);
    puts("PASS rejected root token falls back to the correct long passphrase before resume");

    reset(forged[2]); swap_token_ok = 0; pass_ok = 1;
    unlock_luks(); try_resume();
    assert(root_open && swap_open && prompts == 1 && root_passphrases == 1 && swap_passphrases == 1);
    assert(resume_writes == 1 && luks_passphrase_entered);
    puts("PASS both rejected tokens require the long passphrase before encrypted resume");

    reset(forged[1]); root_found = 0;
    unlock_luks(); try_resume();
    assert(swap_open && !luks_root_dev[0] && !root_tokens && !prompts);
    assert(!resume_image && !resume_writes);
    puts("PASS encrypted swap with an unidentified root cannot authorize resume");

    reset(""); root_found = swap_found = 0;
    unlock_luks(); try_resume();
    assert(!root_tokens && !swap_tokens && !prompts && resume_writes == 1);
    puts("PASS unencrypted-system resume is unchanged");

    reset(""); root_token_ok = 1; image = 0;
    unlock_luks(); try_resume();
    assert(root_open && swap_open && !prompts && !resume_image && resume_writes == 1);
    puts("PASS cold TPM boot without a hibernation image is unchanged");

    reset(forged[0]); duress_armed = 1; typed = "fixture duress";
    unlock_luks();
    assert(!root_open && duress_wipes >= 1 && wipe_after_passphrases == 1);
    puts("PASS armed: the duress password wipes, after the passphrase was tried with it first");

    reset(forged[0]); duress_armed = 1; pass_ok = 1;
    unlock_luks();
    assert(root_open && swap_open && !duress_wipes && prompts == 1 && luks_passphrase_entered);
    puts("PASS armed: the real passphrase opens the disk and wipes nothing");

    reset(forged[0]); duress_armed = 1; typed = "fixture duress"; pass_ok = 1;
    unlock_luks();
    assert(root_open && swap_open && !duress_wipes);
    puts("PASS armed: text that opens the disk never wipes, even when it matches the verifier");

    /* Swap and root with passphrases of their own: what opens one of them is real, also typed again. */
    reset(forged[0]); duress_armed = 1; typed = "fixture duress"; swap_token_ok = 0; swap_pass_ok = 1;
    unlock_luks();
    assert(swap_open && !root_open && !duress_wipes && prompts == 5 && swap_passphrases == 1);
    puts("PASS armed: text that opens only the swap never wipes, not even typed again for the root");

    reset(forged[0]); typed = "fixture duress";
    unlock_luks();
    assert(!root_open && !duress_wipes && prompts == 5);
    puts("PASS not armed: the duress password is only a wrong passphrase");

    reset(""); high = 1; root_token_ok = 1; pass_ok = 1;
    unlock_luks();
    assert(!root_tokens && !swap_tokens && !order[0] && prompts == 1);
    assert(root_open && swap_open && root_passphrases == 1 && swap_passphrases == 1 && luks_passphrase_entered);
    puts("PASS high mode: no TPM token is tried even when it would open the disk; the passphrase opens both");

    /* Line-anchored boot-policy parsing: comment or substring must not match. */
    reset(""); policy_text = "# lock_mode=high\nother_lock_mode=high\nlock_mode=low\nrequire_luks=1\n";
    assert(!boot_policy_high());
    root_found = swap_found = 0;
    unlock_luks();
    assert(policy_require_luks == 1);
    puts("PASS boot-policy parsing is line-anchored and honors require_luks=1");

    for (size_t i = 1; i < sizeof forged / sizeof forged[0]; i++) {
        reset(forged[i]); root_token_ok = pass_ok = 1; image = 0; drivers_loading(1200, 3000);
        unlock_luks();
        if (prompts) { puts("FAIL the TPM's driver was still loading, and the passphrase was asked at once"); return 1; }
        assert(root_open && swap_open && clock_ms >= 1200 && clock_ms <= 1250);
    }
    puts("PASS a TPM token waits for the TPM's device, whose driver is still loading, and no longer");

    reset(forged[2]); root_token_ok = pass_ok = 1; drivers_loading(-1, 2000);
    unlock_luks();
    assert(prompts == 1 && page_at == 2000 && asked_why && strstr(asked_why, "no TPM") && coldplug_settled == -1);
    reset(forged[2]); root_token_ok = pass_ok = 1; drivers_loading(-1, -1);
    unlock_luks();
    assert(prompts == 1 && page_at == 5000);
    puts("PASS a TPM that does not come: the passphrase once the drivers have settled, after 5 s at the latest");

    reset(forged[0]); pass_ok = 1; drivers_loading(-1, 4000);
    unlock_luks();
    assert(prompts == 1 && page_at == 0 && !asked_why && clock_ms == 4000);
    reset(forged[1]); high = pass_ok = 1; drivers_loading(1200, 4000);
    unlock_luks();
    assert(prompts == 1 && page_at == 0 && !dumps && !root_tokens);
    reset(forged[1]); root_token_ok = 1; image = 0; drivers_loading(0, 4000);
    unlock_luks();
    assert(!prompts && !clock_ms && !dumps);
    puts("PASS no wait before the page without a token or in high mode, and none with the TPM already there");

    reset(forged[0]); pass_ok = no_screen = 1;
    unlock_luks();
    assert(prompts == 1 && root_open && stopped && !strcmp(stopped, "no screen for the passphrase"));
    reset(forged[0]); pass_ok = 1;
    unlock_luks();
    assert(prompts == 1 && !stopped);
    puts("PASS without a screen the reason is kept, and the passphrase can still be typed");
    return 0;
}
'''

CRYPTSETUP_PREFIX = r'''
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "exec.h"
#define SPAWN_SESSION BASE_CHILD_SESSION
#define SPAWN_LOG 4u
#define SPAWN_QUIET 8u
void say(const char *fmt, ...) { (void)fmt; }
static int mapper_nodes;
static void ensure_mapper_nodes(const char *mapper) {
    assert(!strcmp(mapper, "locachy-crypt") || !strcmp(mapper, "locachy-swap-crypt"));
    mapper_nodes++;
}
'''

CRYPTSETUP_SUFFIX = r'''
/* This executable is also the fake cryptsetup child. The real extracted
 * function forks, pipes the secret, execv's this file and waits for its exit. */
static int fake_cryptsetup(int argc, char **argv) {
    int token = !strcmp(getenv("FIXTURE_MODE"), "token");
    int swap = !strcmp(getenv("FIXTURE_MAPPER"), "locachy-swap-crypt");
    const char *expected[12] = { "cryptsetup", "open", "--type", "luks" };
    int n = 4;
    if (token) expected[n++] = "--token-only";
    else {
        expected[n++] = "--disable-external-tokens";
        expected[n++] = "--key-file";
        expected[n++] = "-";
    }
    if (swap) expected[n++] = "--allow-discards";
    expected[n++] = "/fixture/luks";
    expected[n++] = getenv("FIXTURE_MAPPER");
    assert(argc == n);
    for (int i = 0; i < n; i++) assert(!strcmp(argv[i], expected[i]));
    char secret[256] = "";
    size_t used = 0;
    ssize_t got;
    while ((got = read(STDIN_FILENO, secret + used, sizeof secret - 1 - used)) > 0) {
        used += (size_t)got;
        assert(used < sizeof secret - 1);
    }
    assert(got == 0);
    if (token) assert(!used); /* The token branch gets /dev/null, never the console. */
    else assert(!strcmp(secret, getenv("FIXTURE_SECRET")));
    FILE *log = fopen(getenv("FIXTURE_LOG"), "w");
    assert(log);
    for (int i = 0; i < argc; i++) fprintf(log, "%s\n", argv[i]);
    fprintf(log, "secret-bytes=%zu\n", used);
    assert(fclose(log) == 0);
    /* The TPM is usable, but only the explicit token mode can use it.
     * With passphrase mode isolated, a wrong typed secret must fail. */
    return token || !strcmp(secret, "fixture exact passphrase") ? 0 : 2;
}
static void test_command(const char *executable, const char *mapper, const char *secret, int success) {
    assert(setenv("FIXTURE_MODE", secret ? "passphrase" : "token", 1) == 0);
    assert(setenv("FIXTURE_MAPPER", mapper, 1) == 0);
    assert(setenv("FIXTURE_SECRET", secret ? secret : "", 1) == 0);
    int before = mapper_nodes;
    assert(run_cryptsetup(executable, "/fixture/luks", mapper, secret) == (success ? 0 : -1));
    assert(mapper_nodes == before + success);
    assert(access(getenv("FIXTURE_LOG"), R_OK) == 0);
    assert(unlink(getenv("FIXTURE_LOG")) == 0);
}
int main(int argc, char **argv) {
    if (argc > 1) return fake_cryptsetup(argc, argv);
    test_command(argv[0], "locachy-crypt", "fixture exact passphrase", 1);
    test_command(argv[0], "locachy-swap-crypt", "fixture exact passphrase", 1);
    puts("PASS actual cryptsetup subprocess disables external tokens for root/swap passphrases and pipes exact bytes");
    test_command(argv[0], "locachy-crypt", "wrong passphrase", 0);
    test_command(argv[0], "locachy-swap-crypt", "wrong passphrase", 0);
    puts("PASS actual cryptsetup subprocess rejects wrong root/swap passphrases even when the TPM is usable");
    test_command(argv[0], "locachy-crypt", NULL, 1);
    test_command(argv[0], "locachy-swap-crypt", NULL, 1);
    puts("PASS actual cryptsetup token subprocess remains token-only with null stdin; swap alone allows discards");
    return 0;
}
'''

source = (SOURCE / "init/init.c").read_text()
functions = ["static int boot_policy_get(", "static void boot_drivers_wait(", "static const char *tpm_token_device(", "static void unlock_with_passphrase(",
             "static const char *unlock_with_tpm(", "static int boot_policy_high(", "static void unlock_luks(",
             "static int check_resume_dev("]
inc = [f"-I{SOURCE / 'base/include'}", f"-I{SOURCE / 'base'}"]
base_lib = os.environ.get("LOCACHY_BASE_LIB")
if base_lib and (Path(base_lib) / "liblocachy.a").is_file():
    cmd_link = ["-flto=auto", "-Wl,--gc-sections", str(Path(base_lib) / "liblocachy.a"), "-lm"]
else:
    cmd_link = ["-Wl,--gc-sections", str(SOURCE / "base/exec.c"), str(SOURCE / "base/sandbox.c"),
                str(SOURCE / "base/file-io.c"), str(SOURCE / "base/cgroup.c"), str(SOURCE / "base/time.c"), "-lm"]
with tempfile.TemporaryDirectory(prefix="init-unlock-", dir=SCRATCH) as tmp:
    root = Path(tmp)
    c = root / "test.c"
    c.write_text(PREFIX + "\n".join(function(source, name) for name in functions) + SUFFIX)
    subprocess.run(["cc", "-O2", "-Wall", "-Wextra", "-Werror", "-D_GNU_SOURCE", *inc,
                    str(c), "-o", str(root / "test")],
                   check=True, timeout=60)
    subprocess.run([str(root / "test")], check=True, timeout=30)
    command_c = root / "cryptsetup-command.c"
    cmd_funcs = ["static int helper_output(", "static int run(", "static int run_cryptsetup("]
    command_c.write_text(CRYPTSETUP_PREFIX + "\n".join(function(source, name) for name in cmd_funcs) + CRYPTSETUP_SUFFIX)
    executable = root / "cryptsetup-command"
    subprocess.run(["cc", "-O2", "-Wall", "-Wextra", "-Werror", "-D_GNU_SOURCE",
                    "-ffunction-sections", "-fdata-sections", *inc,
                    str(command_c), *cmd_link, "-o", str(executable)],
                   check=True, timeout=60)
    subprocess.run([str(executable)], env=dict(os.environ, FIXTURE_LOG=str(root / "cryptsetup-argv.log")),
                   check=True, timeout=30)
