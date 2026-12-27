/*
 * Drive firmware (the TUI of fwupd, BIOS settings and flashrom) by its keys
 * and pointer over a hermetic helper script double.
 *   test-firmware DIR
 * Build with base/ui.c, base/text.c and base/tty-backend.c (without
 * CONFIG_TTY: tty_backend_maybe_sudo does nothing).
 */
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static char dir[256];
static char *dpath(const char *rel);

#define FW_HELPER     dpath("helper")
#define PKG_HELPER    dpath("pkg")
#define FWUPD_PATH    dpath("fwupdmgr")
#define FLASHROM_PATH dpath("flashrom")
#define main firmware_main
#include "../progs/firmware.c"
#include "i18n-stub.h"
#undef main
static char *fw_argv[] = { "firmware", NULL }; /* main's arguments, as the program is started */
uint32_t keys_table_sym(const char *name) { (void)name; return 0; }
int screen_is_extended(void) { return 0; }
int screen_output_current(void) { return 0; }
void screen_cursor(int shape) { (void)shape; }
void key_close_kept(void) {}
const char *keys_text(void) { return NULL; } /* absent: K_TEXT types nothing */
int clipboard_get(int primary, int *fd, size_t *size) { (void)primary; (void)fd; (void)size; return -1; }
int clipboard_set(int primary, const void *text, size_t size) { (void)primary; (void)text; (void)size; return -1; }
const char *clipboard_error(int status) { (void)status; return "unavailable"; }
void tty_backend_maybe_sudo(int argc, char **argv) { (void)argc; (void)argv; }

static char *dpath(const char *rel)
{
    static char bufs[8][512];
    static int idx;
    idx = (idx + 1) % 8;
    snprintf(bufs[idx], sizeof bufs[idx], "%s/%s", dir, rel);
    return bufs[idx];
}

#define COLS 120
#define ROWS 32
static char grid[ROWS][COLS + 1], shown[ROWS][COLS + 1];
static const int *script;
static int step, mods;
static struct pointer_event mouse;
static char picked_file[PATH_MAX];

/* A key with modifiers in a script, as the key layer gives it: Ctrl+Q is
 * 17 with KEYS_CTRL, Alt+y is 'y' with KEYS_ALT. */
#define KEY(k, m) (-1000000 - ((m) << 16) - (k))
#define CTRL_Q KEY('q' & 0x1F, KEYS_CTRL)

void say(const char *fmt, ...) { (void)fmt; }

/* The system jobs' queue (jobs.h) as a double: a job runs at once, the
 * helper doubles as the service would run them (its kinds' commands), its
 * output in DIR/job-ID.log; the queue's own behaviour is test-jobs.sh's. */
#define MAX_JOBS 32
static pid_t job_pids[MAX_JOBS + 1];
static char job_kinds[MAX_JOBS + 1][24];
static int job_status[MAX_JOBS + 1], njobs_run;

int jobs_submit(const char *kind, const char *const args[], int *id, int *position, char *why, size_t size)
{
    static const char *const fixed[][4] = {
        { "fw-refresh", "fwupd-action", "refresh" }, { "fw-update", "fwupd-action", "update" },
        { "fw-verify", "fwupd-action", "verify" }, { "fw-unlock", "fwupd-action", "unlock" },
        { "fw-local-install", "fwupd-action", "local-install" },
        { "fw-install-release", "fwupd-action", "install-release" }, { "spi-probe", "spi-probe" },
        { "spi-backup", "spi-backup" }, { "spi-verify", "spi-verify" }, { "spi-write", "spi-write" },
        { "fw-device-import", "device-import" }, { "fw-device-check", "device-check" },
        { "fw-device-flash", "device-flash" }, { "pkg-install", "install" },
    };
    const char *argv[32];
    int n = 0;
    assert(njobs_run < MAX_JOBS);
    argv[n++] = strcmp(kind, "pkg-install") == 0 ? PKG_HELPER : FW_HELPER;
    for (size_t i = 0; i < sizeof fixed / sizeof fixed[0]; i++) {
        if (strcmp(kind, fixed[i][0]) != 0) continue;
        for (int k = 1; k < 4 && fixed[i][k]; k++) argv[n++] = fixed[i][k];
    }
    assert(n > 1);
    for (int i = 0; args[i]; i++) argv[n++] = args[i];
    argv[n] = NULL;
    int job = ++njobs_run;
    char log[512];
    jobs_log_path(job, log, sizeof log);
    pid_t pid = fork();
    if (pid == 0) {
        FILE *out = freopen(log, "w", stdout);
        if (!out || dup2(STDOUT_FILENO, STDERR_FILENO) < 0) _exit(126);
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }
    assert(pid > 0);
    job_pids[job] = pid;
    job_status[job] = -1;
    snprintf(job_kinds[job], sizeof job_kinds[job], "%s", kind);
    *id = job;
    *position = 0;
    snprintf(why, size, "ok");
    return 0;
}

int jobs_status(int id, struct jobs_row *row, char *why, size_t size)
{
    (void)why;
    (void)size;
    assert(id > 0 && id <= njobs_run);
    int st;
    if (job_status[id] < 0 && waitpid(job_pids[id], &st, WNOHANG) == job_pids[id]) {
        job_status[id] = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
    }
    memset(row, 0, sizeof *row);
    row->id = id;
    snprintf(row->kind, sizeof row->kind, "%s", job_kinds[id]);
    row->status = job_status[id];
    snprintf(row->state, sizeof row->state, "%s", job_status[id] < 0 ? "running" : job_status[id] ? "failed" : "done");
    return 0;
}

int jobs_ended(const struct jobs_row *row) { return strcmp(row->state, "running") != 0; }
unsigned jobs_state_flags(const char *state)
{
    if (!state) return 0;
    if (!strcmp(state, "running")) return JOBS_STATE_RUNNING;
    if (!strcmp(state, "done")) return JOBS_STATE_TERMINAL | JOBS_STATE_DONE;
    if (!strcmp(state, "failed")) return JOBS_STATE_TERMINAL | JOBS_STATE_FAILED;
    if (!strcmp(state, "cancelled")) return JOBS_STATE_TERMINAL | JOBS_STATE_CANCELLED;
    return 0;
}
int jobs_watch_step(struct jobs_watch *watch, double now, unsigned attach_policy, struct jobs_watch_event *event)
{
    (void)attach_policy;
    event->kind = JOBS_WATCH_IDLE;
    if (now < watch->next) return 0;
    watch->next = now + watch->interval;
    if (watch->id > 0) {
        char why[128];
        if (jobs_status(watch->id, &event->row, why, sizeof why) < 0) return -1;
        event->kind = jobs_ended(&event->row) ? JOBS_WATCH_END : JOBS_WATCH_ACTIVE;
        if (event->kind == JOBS_WATCH_END) watch->id = 0;
        return 1;
    }
    return 0;
}
void jobs_log_path(int id, char *out, size_t size) { snprintf(out, size, "%s/job-%d.log", dir, id); }
int jobs_mine(struct jobs_row *rows, int max) { (void)rows; (void)max; return 0; }
const char *jobs_state_label(const char *state) { return state; }
int screen_open(const char *font) { (void)font; return 1; }
int keys_open(void) { return 1; }
int screen_cols(void) { return COLS; }
int screen_rows(void) { return ROWS; }
int screen_char_cells(uint32_t cp) { (void)cp; return 1; }
void screen_bar(const char *title, const char *ime) { (void)title; (void)ime; }
const struct pointer_event *pointer_last(void) { return &mouse; }
int keys_modifiers(void) { return mods; }

void screen_fill(int col, int row, int cols, int rows, uint32_t rgb)
{
    (void)rgb;
    for (int r = row; r < row + rows && r < ROWS; r++) {
        if (r < 0) continue;
        for (int c = col; c < col + cols && c < COLS; c++) {
            if (c >= 0) grid[r][c] = ' ';
        }
        grid[r][COLS] = '\0';
    }
}

void screen_text(int col, int row, const char *s, uint32_t fg, uint32_t bg)
{
    (void)fg;
    (void)bg;
    if (row < 0 || row >= ROWS || col < 0) return;
    for (int i = 0; s[i] && col + i < COLS; i++) {
        grid[row][col + i] = (unsigned char)s[i] >= 32 && (unsigned char)s[i] < 127 ? s[i] : '?';
    }
}

void screen_flush(void)
{
    memcpy(shown, grid, sizeof grid);
}

void open_user_dirs(char *h, size_t hs, char *ds, size_t dss)
{
    snprintf(h, hs, "%s", dir);
    snprintf(ds, dss, "Documents");
}

int files_pick(const char *start_dir, const char *keep, const char *type,
               const char *what, char *out, size_t size)
{
    (void)start_dir;
    (void)keep;
    (void)type;
    (void)what;
    if (!picked_file[0]) return 0;
    snprintf(out, size, "%s", picked_file);
    return 1;
}

int files_close_asked(void) { return 0; }

int key_poll_timeout(int fd, int timeout)
{
    (void)fd;
    (void)timeout;
    int k = script[step];
    mods = 0;
    if (k == 0) {
        mods = KEYS_CTRL; /* the script has ended: Ctrl+Q */
        return 'q' & 0x1F;
    }
    step++;
    if (k == -1) { /* until the last job's process has ended, however slow the machine; jobs_status reaps it */
        siginfo_t ended;
        usleep(40000);
        assert(!njobs_run || job_status[njobs_run] >= 0 ||
               waitid(P_PID, (id_t)job_pids[njobs_run], &ended, WEXITED | WNOWAIT) == 0);
        return 0;
    }
    if (k <= -1000000) {
        k = -1000000 - k;
        mods = k >> 16;
        return k & 0xFFFF;
    }
    return k;
}

int key_get(void) { return key_poll_timeout(-1, -1); }
int key_poll_many(struct pollfd *extra, size_t count, int timeout)
{
    (void)extra;
    (void)count;
    return key_poll_timeout(-1, timeout);
}

static int count_of(const char *haystack, const char *needle)
{
    int n = 0;
    for (const char *p = haystack; (p = strstr(p, needle)) != NULL; p++) n++;
    return n;
}

static void read_calls(char *calls, size_t size)
{
    FILE *cf = fopen(dpath("calls"), "r");
    assert(cf);
    size_t nr = fread(calls, 1, size - 1, cf);
    fclose(cf);
    calls[nr] = '\0';
}

static int screen_contains(const char *needle)
{
    for (int r = 0; r < ROWS; r++) {
        if (strstr(shown[r], needle)) return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0); /* a line at once: the job double forks, and a child flushes what is buffered */
    assert(argc == 2);
    snprintf(dir, sizeof dir, "%s", argv[1]);
    assert(mkdir(dir, 0755) == 0);

    /* Executable markers for fwupdmgr and flashrom */
    const char *bins[] = { "fwupdmgr", "flashrom", "pkg" };
    for (int i = 0; i < 3; i++) {
        FILE *f = fopen(dpath(bins[i]), "w");
        assert(f);
        fprintf(f, "#!/bin/sh\necho '%s' \"$@\" >> %s/calls\n", bins[i], dir);
        fclose(f);
        assert(chmod(dpath(bins[i]), 0755) == 0);
    }

    FILE *hf = fopen(FW_HELPER, "w");
    assert(hf);
    fprintf(hf,
            "#!/bin/sh\n"
            "echo \"$@\" >> %s/calls\n"
            "SHA_STOCK='1111111111111111111111111111111111111111111111111111111111111111'\n"
            "SHA_NOTAP='2222222222222222222222222222222222222222222222222222222222222222'\n"
            "case \"$1\" in\n"
            "  fwupd-devices) printf 'sys01\\tSystem Firmware\\tLENOVO\\t0.1.27\\t0.1.29\\tupdate:0.1.29\\n' ;;\n"
            "  fwupd-releases) printf '0.1.29\\tupgrade\\tlvfs\\thttps://lvfs/29.cab\\tFixes S3\\n"
            "0.1.25\\tdowngrade\\tlvfs\\thttps://lvfs/25.cab\\tOlder release\\n' ;;\n"
            "  bios-list) printf 'SecurityChip\\tInactive\\tActive;Inactive;Disable\\tenumeration\\tTPM\\n' ;;\n"
            "  bios-set) printf '%%s = %%s\\n' \"$2\" \"$3\" ;;\n"
            "  spi-programmers) printf 'internal\\t1\\tInternal SPI\\nch341a_spi\\t1\\tWCH CH341A\\n' ;;\n"
            "  spi-probe) printf 'CHIP\\tW25Q64.V\\t4096\\tfd,gbe,bios\\nProbing...\\rProbed OK\\n' ;;\n"
            "  device-list)\n"
            "    if [ -f %s/mdev-ready ]; then\n"
            "      printf 'dev-fw\\tPeripheral Controller\\tnotap\\tstock;notap\\tready\\tReady to flash verified image\\n'\n"
            "    else\n"
            "      printf 'dev-fw\\tPeripheral Controller\\tnotap\\tstock;notap\\tstock-missing\\tImport verified stock.bin first\\n'\n"
            "    fi ;;\n"
            "  device-info)\n"
            "    if [ \"$3\" = stock ]; then\n"
            "      printf '%%s\\tstock\\tStock factory firmware\\t%%s\\tready\\t1\\n' \"$2\" \"$SHA_STOCK\"\n"
            "    else\n"
            "      printf '%%s\\tnotap\\tPatched no-tap firmware\\t%%s\\tready\\t1\\tA305A108\\n' \"$2\" \"$SHA_NOTAP\"\n"
            "    fi ;;\n"
            "  device-import)\n"
            "    : > %s/mdev-ready\n"
            "    echo \"imported $2 $3\" ;;\n"
            "  *) echo \"done $*\" ;;\n"
            "esac\n", dir, dir, dir);
    fclose(hf);
    assert(chmod(FW_HELPER, 0755) == 0);

    /* Create one 2048-byte wrong-sized ROM and one 4096-byte matching ROM */
    char bad_rom[512], good_rom[512];
    snprintf(bad_rom, sizeof bad_rom, "%s/bad.rom", dir);
    snprintf(good_rom, sizeof good_rom, "%s/good.rom", dir);
    FILE *rf = fopen(bad_rom, "wb");
    assert(rf);
    char zeros[4096] = { 0 };
    assert(fwrite(zeros, 1, 2048, rf) == 2048);
    fclose(rf);
    rf = fopen(good_rom, "wb");
    assert(rf);
    assert(fwrite(zeros, 1, 4096, rf) == 4096);
    fclose(rf);

    /* 0. Esc, q and Alt+q at the top do not quit, nor does home's key; F1
     * shows the keys (Esc closes them); Ctrl+Q quits, as the window's close
     * does. */
    script = (const int[]){ 27, 'q', KEY('q', KEYS_ALT), K_ACT_HOME, K_F1, 27, KEY('q' & 0x1F, KEYS_CTRL), 0 };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0 && step == 7);
    assert(screen_contains("Ctrl+Q: quit") && !screen_contains("q: home"));
    const char *help = strstr(shown[ROWS - 1], "F1: help");
    assert(help);
    mouse = (struct pointer_event){ .col = (int)(help - shown[ROWS - 1]), .row = ROWS - 1, .button = BTN_LEFT, .pressed = 1, .clicks = 1 };
    script = (const int[]){ K_POINTER, CTRL_Q, 0 }; /* Ctrl+Q in the clicked help quits too */
    step = 0;
    assert(firmware_main(1, fw_argv) == 0 && step == 2);
    script = (const int[]){ K_CLOSE, 0 };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0 && step == 1);
    puts("PASS firmware: Esc, q, Alt+q and home's key at the top stay; F1 helps; Ctrl+Q and the window's close quit");

    /* 1. Devices page -> Enter releases -> select downgrade -> n cancel -> y confirm -> wait -> Esc ->
     * Ctrl+Shift+Tab three times to BIOS (4 tabs) -> Right cycles -> Ctrl+Tab SPI -> Right selects ch341a_spi -> 'p' probe -> wait;
     * q in the releases goes back as Esc does. */
    #define CTRL_TAB KEY('\t', KEYS_CTRL)
    #define CTRL_STAB KEY('\t', KEYS_CTRL | KEYS_SHIFT)
    script = (const int[]){
        '\n', K_DOWN, '\n', 'n', '\n', 'y', -1, -1, 27,
        '\n', 'q', CTRL_STAB, CTRL_STAB, CTRL_STAB, K_RIGHT,
        CTRL_TAB, K_RIGHT, 'p', -1, -1,
        CTRL_Q, 0
    };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0);
    assert(detected_bytes == 4096 && strstr(detected_chip, "W25Q64.V") != NULL);
    assert(screen_contains("Probed OK") && !screen_contains("Probing..."));
    assert(page == PAGE_SPI);

    /* 2. SPI write guard: wrong-sized 2048B image is refused before confirmation; 4096B image asks y/n, n cancels, y writes */
    snprintf(picked_file, sizeof picked_file, "%s", bad_rom);
    script = (const int[]){ 'w', CTRL_Q, 0 };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0);
    assert(screen_contains("Refused: image is 2048 B, but probed chip is 4096 B."));

    /* The confirmation dialog waits through Space, Alt+y, home's key, q, x and K_SHOWN;
     * Ctrl+Q quits with it unanswered and nothing written; Enter and Esc cancel cleanly. */
    char calls[8192] = "";
    snprintf(picked_file, sizeof picked_file, "%s", good_rom);
    script = (const int[]){ 'w', ' ', KEY('y', KEYS_ALT), K_ACT_HOME, 'q', 'x', K_SHOWN, CTRL_Q, 0 };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0 && step == 8);
    script = (const int[]){ 'w', '\n', CTRL_Q, 0 };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0 && screen_contains("Cancelled; nothing written."));
    script = (const int[]){ 'w', 27, CTRL_Q, 0 };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0 && screen_contains("Cancelled; nothing written."));
    read_calls(calls, sizeof calls);
    assert(count_of(calls, "spi-write") == 0);
    puts("PASS firmware: confirmation waits through Space, Alt+y, home's key, q and K_SHOWN; Enter and Esc cancel");

    script = (const int[]){ 'w', 'n', 'w', 'y', -1, -1, CTRL_Q, 0 };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0);

    read_calls(calls, sizeof calls);
    assert(strstr(calls, "fwupd-action install-release sys01 https://lvfs/25.cab") != NULL);
    assert(strstr(calls, "bios-set SecurityChip Disable") != NULL);
    assert(strstr(calls, "spi-probe ch341a_spi") != NULL);
    assert(strstr(calls, "spi-write ch341a_spi") != NULL);
    assert(strstr(calls, "--expected-size 4096") != NULL);
    assert(!strstr(calls, "bad.rom"));
    assert(count_of(calls, "spi-write") == 1);

    /* 3. Machine Firmware tab: stock-missing refuses w and Enter before confirmation,
     * shows note in bottom pane, 'c' runs device-check, and 'i' imports via device-import. */
    script = (const int[]){ CTRL_TAB, 'w', CTRL_Q, 0 };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0 && page == PAGE_MACHINE);
    assert(mdevs.n == 1 && strcmp(mdev_var[0], "notap") == 0);
    assert(screen_contains("Import the verified stock firmware first (press i)."));
    assert(screen_contains("Import verified stock.bin first"));
    script = (const int[]){ '\n', CTRL_Q, 0 };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0);
    assert(screen_contains("Import the verified stock firmware first (press i)."));
    read_calls(calls, sizeof calls);
    assert(count_of(calls, "device-flash") == 0 && count_of(calls, "device-info") == 0);

    snprintf(picked_file, sizeof picked_file, "%s", good_rom);
    script = (const int[]){ 'c', -1, -1, 'i', -1, -1, CTRL_Q, 0 };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0);
    assert(mdevs.n == 1 && strcmp(mdevs.rows[0][MDEV_STATE], "ready") == 0);
    assert(strcmp(mdev_var[0], "notap") == 0);
    read_calls(calls, sizeof calls);
    assert(strstr(calls, "device-check dev-fw") != NULL);
    assert(strstr(calls, "device-import dev-fw ") != NULL);
    puts("PASS firmware: Machine Firmware stock-missing refuses flash; check and import run jobs and reload");

    /* 4. Machine Firmware ready state: default is recommended 'notap', Left/Right cycles to 'stock'
     * and back, 'w' shows full 64-char SHA-256 in confirm dialog, n/Esc cancel without flashing,
     * y invokes device-flash <pkg> <variant>. */
    script = (const int[]){ 'w', CTRL_Q, 0 };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0);
    assert(screen_contains("2222222222222222222222222222222222222222222222222222222222222222"));
    assert(screen_contains("Stock base: A305A108"));
    assert(screen_contains("Patched no-tap firmware"));
    script = (const int[]){ 'w', 'n', 'w', 27, CTRL_Q, 0 };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0 && screen_contains("Cancelled; nothing written."));
    read_calls(calls, sizeof calls);
    assert(count_of(calls, "device-flash") == 0);

    script = (const int[]){ K_RIGHT, 'w', CTRL_Q, 0 };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0 && strcmp(mdev_var[0], "stock") == 0);
    assert(screen_contains("1111111111111111111111111111111111111111111111111111111111111111"));
    assert(!screen_contains("Stock base:"));
    assert(screen_contains("Stock factory firmware"));
    script = (const int[]){ K_LEFT, K_RIGHT, 'w', 'y', -1, -1, CTRL_Q, 0 };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0 && strcmp(mdev_var[0], "stock") == 0);
    read_calls(calls, sizeof calls);
    assert(strstr(calls, "device-flash dev-fw stock") != NULL);
    assert(count_of(calls, "device-flash") == 1);
    puts("PASS firmware: Machine Firmware cycles variants, shows full 64-char SHA-256 confirm, cancels cleanly and flashes on y");

    /* A click on the left or right half of "< value >" is Left or Right on its row, on both pages that have one. */
    for (int click = 0; click < 4; click++) {
        int spi = click < 2, right = click % 2, r = 0;
        page = spi ? PAGE_SPI : PAGE_MACHINE;
        script = (const int[]){ CTRL_Q, 0 };
        step = 0;
        assert(firmware_main(1, fw_argv) == 0);
        while (r < ROWS && !strstr(shown[r], spi ? "Target region" : "Peripheral Controller")) r++;
        assert(r < ROWS);
        const char *from = strstr(shown[r], "< "), *to = from ? strstr(from, " >") : NULL;
        assert(to);
        int region = cur_region_opt, variant = strcmp(mdev_var[0], "stock") == 0;
        mouse = (struct pointer_event){ .col = (int)(right ? to + 1 - shown[r] : from - shown[r]), .row = r,
                                        .button = BTN_LEFT, .pressed = 1, .clicks = 1 };
        script = (const int[]){ K_POINTER, CTRL_Q, 0 };
        step = 0;
        assert(firmware_main(1, fw_argv) == 0 && step == 2);
        if (spi) {
            assert(nregion_opts > 2 && sel[PAGE_SPI] == SPI_ROW_REGIONS);
            assert(cur_region_opt == (region + (right ? 1 : nregion_opts - 1)) % nregion_opts);
        } else assert((strcmp(mdev_var[0], "stock") == 0) == !variant);
    }
    puts("PASS firmware: a click on either half of < value > changes it, on SPI Flash and Machine Firmware");

    /* A helper that fails says why: fwupd's reason on the Devices page,
     * the BIOS page, SPI programmers, and Machine Firmware, never "nothing there". */
    hf = fopen(FW_HELPER, "w");
    assert(hf);
    fprintf(hf,
            "#!/bin/sh\n"
            "case \"$1\" in\n"
            "  fwupd-devices) echo 'locachy-firmware: fwupd: daemon is broken (code 14)' >&2; exit 1 ;;\n"
            "  bios-list) echo 'No kernel firmware attributes, and fwupd: denied' >&2; exit 1 ;;\n"
            "  spi-programmers) printf 'internal\\t1\\tInternal SPI\\n'; echo 'USB programmers not listed: flashrom -L failed' >&2; exit 1 ;;\n"
            "  device-list) echo 'machine firmware manifest invalid' >&2; exit 1 ;;\n"
            "esac\n");
    fclose(hf);
    page = PAGE_FWUPD;
    script = (const int[]){ CTRL_Q, 0 };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0);
    assert(screen_contains("fwupd failed: locachy-firmware: fwupd: daemon is broken (code 14)"));
    assert(!screen_contains("No updatable devices reported yet"));
    script = (const int[]){ CTRL_TAB, CTRL_Q, 0 };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0 && page == PAGE_BIOS);
    assert(screen_contains("BIOS settings not read: No kernel firmware attributes, and fwupd: denied"));
    assert(!screen_contains("No kernel firmware-attributes exposed"));
    script = (const int[]){ CTRL_TAB, CTRL_Q, 0 };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0 && page == PAGE_SPI && nprogs >= 1 && strcmp(progs[0].spec, "internal") == 0);
    assert(screen_contains("USB programmers not listed: flashrom -L failed"));
    script = (const int[]){ CTRL_TAB, CTRL_Q, 0 };
    step = 0;
    assert(firmware_main(1, fw_argv) == 0 && page == PAGE_MACHINE);
    assert(screen_contains("Machine firmware not read: machine firmware manifest invalid"));
    assert(!screen_contains("No peripheral device firmware is declared"));
    puts("PASS firmware: a failing helper's reason is shown (fwupd, BIOS settings, programmers, Machine Firmware), not an empty list");

    puts("test-firmware C UI: fwupd releases, BIOS settings, SPI probe, Machine Firmware, size guard and Y/N confirmations PASSED.");
    return 0;
}
