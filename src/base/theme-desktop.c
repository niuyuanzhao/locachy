/* The shared compositor's colors, from the palette roles, and the shadow
 * that marks its focused window (link/labwc-rc.xml enables drop shadows).
 * The rest of its geometry stays labwc's own and the user's. */
#include "base.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef LABWC_THEMERC_DIR
#define LABWC_THEMERC_DIR "/etc/locachy/labwc"
#endif
#ifndef LABWC_EXECUTABLE
#define LABWC_EXECUTABLE "/usr/bin/labwc"
#endif

/* Restrained frames: one neutral border for every window and flat title
 * bars; the accent stays on what is selected (the menu's active item). */
static const struct {
    const char *key;
    enum theme_role role;
} colors[] = {
    { "window.active.border.color", THEME_BORDER },
    { "window.inactive.border.color", THEME_BORDER },
    { "window.active.title.bg.color", THEME_PANEL },
    { "window.inactive.title.bg.color", THEME_INACTIVE },
    { "window.active.label.text.color", THEME_FG },
    { "window.inactive.label.text.color", THEME_DIM },
    { "window.active.button.unpressed.image.color", THEME_FG },
    { "window.inactive.button.unpressed.image.color", THEME_DIM },
    { "window.active.indicator.toggled-keybind.color", THEME_ERROR },
    { "menu.border.color", THEME_BORDER },
    { "menu.items.bg.color", THEME_SURFACE },
    { "menu.items.text.color", THEME_FG },
    { "menu.items.active.bg.color", THEME_SELECTION },
    { "menu.items.active.text.color", THEME_FG },
    { "menu.separator.color", THEME_BORDER },
    { "menu.title.bg.color", THEME_PANEL },
    { "menu.title.text.color", THEME_DIM },
    { "osd.bg.color", THEME_PANEL },
    { "osd.border.color", THEME_BORDER },
    { "osd.label.text.color", THEME_FG },
};

/* Not palette roles: black at a low opacity reads as a shadow on both
 * schemes. Only the focused window has one; the others need none. */
static const char shadow[] =
    "window.active.shadow.size: 30\n"
    "window.active.shadow.color: #00000060\n"
    "window.inactive.shadow.size: 0\n";

#define PALETTE_BEGIN "# BEGIN LOCachy palette (generated)\n"
#define PALETTE_END   "# END LOCachy palette\n"

static int palette_line(const char *line, size_t length, const char *marker)
{
    /* Also recognize a marker lacking its final newline. */
    size_t n = strlen(marker);
    return (length == n || length == n - 1) && !memcmp(line, marker, length);
}

static int replace_palette(const char *old, size_t size, int exists, char **out,
                           size_t *out_size, void *arg)
{
    (void)exists;
    const struct theme_palette *palette = arg;
    size_t begin = 0, end = 0;
    int found_begin = 0;
    for (size_t i = 0; i < size;) {
        const char *nl = memchr(old + i, '\n', size - i);
        size_t next = nl ? (size_t)(nl - old) + 1 : size;
        if (palette_line(old + i, next - i, PALETTE_BEGIN)) {
            if (found_begin) { errno = EINVAL; return -1; }
            found_begin = 1;
            begin = i;
        } else if (palette_line(old + i, next - i, PALETTE_END)) {
            if (!found_begin || end) { errno = EINVAL; return -1; }
            end = next;
        }
        i = next;
    }
    if (found_begin && !end) { errno = EINVAL; return -1; }

    struct conf_buf text = { 0 };
    int ok = conf_buf_add(&text, PALETTE_BEGIN, sizeof PALETTE_BEGIN - 1) == 0;
    for (size_t i = 0; ok && i < sizeof colors / sizeof colors[0]; i++) {
        char value[16];
        int n = snprintf(value, sizeof value, ": #%06x\n", (unsigned)palette->rgb[colors[i].role]);
        ok = conf_buf_add(&text, colors[i].key, strlen(colors[i].key)) == 0 && conf_buf_add(&text, value, (size_t)n) == 0;
    }
    ok = ok && conf_buf_add(&text, shadow, sizeof shadow - 1) == 0 &&
         conf_buf_add(&text, PALETTE_END, sizeof PALETTE_END - 1) == 0;
    int same = ok && !begin && end == text.len && !memcmp(old, text.data, text.len);
    /* Keep the user's bytes, including wildcard colors and alpha. Labwc
     * processes the lines in order, so explicit overrides still win. */
    if (!ok || same || conf_buf_add(&text, old, begin) < 0 || conf_buf_add(&text, old + end, size - end) < 0) {
        free(text.data);
        return same ? 1 : -1;
    }
    *out = text.data;
    *out_size = text.len;
    return 0;
}

int theme_apply_desktop(void)
{
    /* make.sh installs the configuration directory even without labwc. */
    if (access(LABWC_EXECUTABLE, X_OK) < 0) return errno == ENOENT ? 0 : -1;
    struct stat st;
    if (stat(LABWC_THEMERC_DIR, &st) < 0) return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
    const struct theme_palette *palette = theme_get();
    return conf_transaction(LABWC_THEMERC_DIR "/themerc-override", replace_palette, (void *)palette);
}
