/* Fixed native host programs catalog and lexical/filesystem target validation.
 * Pure POSIX/musl-safe: no GIO or i18n runtime dependency. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base.h"
#include "file-io.h"
#include "session.h"

#ifndef APP_NATIVE_DIR
#define APP_NATIVE_DIR "/usr/local/bin"
#endif
#ifndef APP_BLUETOOTH_COMMAND
#define APP_BLUETOOTH_COMMAND "/usr/bin/bluetui"
#endif
#ifndef APP_NETWORK_COMMAND
#define APP_NETWORK_COMMAND "/usr/bin/nmtui"
#endif
#ifndef APP_MONITOR_COMMAND
#define APP_MONITOR_COMMAND "/usr/bin/btop"
#endif
#ifndef APP_TERM_COMMAND
#define APP_TERM_COMMAND "/usr/local/lib/locachy/user-shell"
#endif

static const struct base_native_program native_programs[] = {
    { "view", N_("View"), APP_NATIVE_DIR "/view", NULL, 0, BASE_NATIVE_FILE, 0, BASE_NATIVE_ALLOW_DIR, NULL },
    { "edit", N_("Edit"), APP_NATIVE_DIR "/edit", NULL, 0, BASE_NATIVE_FILE, 0, BASE_NATIVE_ALLOW_NEW, NULL },
    { "archive", N_("Archive"), APP_NATIVE_DIR "/archive", NULL, 0, BASE_NATIVE_FILE, 0, 0, NULL },
    { "files", N_("Files"), APP_NATIVE_DIR "/files", NULL, 0, BASE_NATIVE_FOLDER, 0, 0, NULL },
    { "settings", N_("Settings"), APP_NATIVE_DIR "/settings", NULL, 1, BASE_NATIVE_PAGE, 0, 0, NULL },
    { "packages", N_("Packages"), APP_NATIVE_DIR "/packages", NULL, 1, BASE_NATIVE_NONE, 0, 0, NULL },
    { "firmware", N_("Firmware"), APP_NATIVE_DIR "/firmware", NULL, 1, BASE_NATIVE_NONE, 0, 0, NULL },
    { "mixer", N_("Mixer"), APP_NATIVE_DIR "/mixer", NULL, 1, BASE_NATIVE_NONE, 0, 0, NULL },
    { "bluetooth", N_("Bluetooth"), APP_NATIVE_DIR "/term", APP_BLUETOOTH_COMMAND, 1, BASE_NATIVE_NONE, 0, 0, NULL },
    { "network", N_("Network"), APP_NATIVE_DIR "/term", APP_NETWORK_COMMAND, 1, BASE_NATIVE_NONE, 0, 0, NULL },
    { "monitor", N_("System Monitor"), APP_NATIVE_DIR "/term", APP_MONITOR_COMMAND, 1, BASE_NATIVE_NONE, 0, 0, NULL },
    { "term", N_("Terminal"), APP_NATIVE_DIR "/term", APP_TERM_COMMAND, 0, BASE_NATIVE_NONE, 0, 0, NULL },
    { "search", N_("Search"), APP_NATIVE_DIR "/search", NULL, 1, BASE_NATIVE_NONE, 1, 0, NULL },
    { "extdisplay", N_("Extended display"), APP_NATIVE_DIR "/extdisplay", NULL, 1, BASE_NATIVE_NONE, 0,
      BASE_NATIVE_DIRECT_ONLY | BASE_NATIVE_HOLD_LINK, NULL },
    { "gaming-session", N_("Gaming"), "/usr/local/lib/locachy/gaming-session", "--window", 1, BASE_NATIVE_NONE, 0,
      BASE_NATIVE_DIRECT_ONLY | BASE_NATIVE_SEAT, "gamescope" },
};

const struct base_native_program *base_native_find(const char *program)
{
    if (!program) return NULL;
    for (size_t i = 0; i < sizeof native_programs / sizeof native_programs[0]; i++)
        if (!strcmp(program, native_programs[i].program)) return &native_programs[i];
    return NULL;
}

int base_native_validate(const struct base_native_program *p, const char *target, int check_fs)
{
    if (!p || !target) { errno = EINVAL; return 0; }
    size_t n = strnlen(target, BASE_NATIVE_TARGET_MAX);
    if (n == BASE_NATIVE_TARGET_MAX) { errno = ENAMETOOLONG; return 0; }
    if (!n) return 1;
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)target[i];
        if (ch < 32 || ch == 127) { errno = EINVAL; return 0; }
    }
    if (p->target == BASE_NATIVE_PAGE) {
        static const char *const pages[] = {
            "network", "power", "devices", "peripherals", "date-time", "hardware", "control-center",
        };
        for (size_t i = 0; i < sizeof pages / sizeof pages[0]; i++)
            if (!strcmp(target, pages[i])) return 1;
        errno = ENOENT;
        return 0;
    }
    if (p->target == BASE_NATIVE_NONE || target[0] != '/') { errno = EINVAL; return 0; }
    if (!check_fs) return 1;
    struct stat st;
    if (stat(target, &st) == 0) {
        if ((S_ISDIR(st.st_mode) && (p->target == BASE_NATIVE_FOLDER || (p->flags & BASE_NATIVE_ALLOW_DIR))) ||
            (S_ISREG(st.st_mode) && p->target == BASE_NATIVE_FILE)) return 1;
        errno = EINVAL;
    } else if (errno == ENOENT && (p->flags & BASE_NATIVE_ALLOW_NEW) && target[n - 1] != '/') {
        char parent[BASE_NATIVE_TARGET_MAX];
        if (base_path_parent(target, parent, sizeof parent) == 0 && stat(parent, &st) == 0) {
            if (S_ISDIR(st.st_mode)) return 1;
            errno = ENOTDIR;
        }
    }
    return 0;
}

/* NAME is in the catalog and installed (its binary and its command), and
 * opens on the shared display as well as directly (not direct-only). */
int base_native_window_capable(const char *name)
{
    const struct base_native_program *p = base_native_find(name);
    return p && !(p->flags & BASE_NATIVE_DIRECT_ONLY) && access(p->binary, X_OK) == 0 &&
           (!p->argument || access(p->argument, X_OK) == 0);
}

/* What a top bar's status block opens, the same on both bars: a program of
 * this catalog and the settings page it opens there, or 0 for a block that
 * opens none. Volume opens the mixer and Bluetooth (its service on) its own
 * program where they are installed, else their settings page; a pending
 * update opens packages. */
int base_native_for_block(enum panel_block id, const char **program, const char **page)
{
    *program = "settings";
    *page = NULL;
    static const struct { const char *page, *app, *enable_key; } blocks[] = {
        [PANEL_BLOCK_VOLUME] = { "devices", "mixer", NULL },
        [PANEL_BLOCK_BLUETOOTH] = { "devices", "bluetooth", "service_bluetooth" },
        [PANEL_BLOCK_NETWORK] = { .page = "network" },
        [PANEL_BLOCK_BATTERY] = { .page = "power" },
        [PANEL_BLOCK_TIME] = { .page = "date-time" },
        [PANEL_BLOCK_PERIPH] = { .page = "peripherals" },
        [PANEL_BLOCK_UPDATE] = { .app = "packages" },
        [PANEL_BLOCK_MONITOR] = { "hardware", "monitor", NULL },
    };
    if ((unsigned)id >= sizeof blocks / sizeof *blocks) return 0;
    const char *app = blocks[id].app, *fallback = blocks[id].page, *key = blocks[id].enable_key;
    if (app && (!fallback || ((!key || rc_has(key)) && base_native_window_capable(app)))) *program = app;
    else *page = fallback;
    return app || fallback;
}

int base_native_window_name(const char *name)
{
    return name && !strncmp(name, "window-", 7);
}

int base_native_binary_has_flags(const char *binary, unsigned flags)
{
    if (!binary) return 0;
    for (size_t i = 0; i < sizeof native_programs / sizeof native_programs[0]; i++)
        if (native_programs[i].binary && !strcmp(binary, native_programs[i].binary) &&
            (native_programs[i].flags & flags) == flags) return 1;
    return 0;
}
