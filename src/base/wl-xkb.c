/*
 * Shared wl_keyboard keymap handler (xkbcommon) for Wayland host clients
 * (locachy-overview, locachy-shot).
 *
 * Window builds only (CONFIG_WAYLAND, as wayland-backend.c): process 1's musl
 * build and the live medium compile it to nothing.
 */
#ifdef CONFIG_WAYLAND
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "base.h"
#include "file-io.h"
#include "wl-xkb.h"

int wl_xkb_keymap(struct wl_xkb_state *xkb, uint32_t format, int32_t fd, uint32_t size)
{
    struct xkb_keymap *map = NULL;
    if (xkb && xkb->ctx && format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size && size <= (1u << 20)) {
        char *text = malloc(size);
        /* Copy a bounded regular file, so a short or truncated map cannot fault the client. */
        struct stat info;
        if (text && fstat(fd, &info) == 0 && S_ISREG(info.st_mode) &&
            lseek(fd, 0, SEEK_SET) == 0 && base_read_bytes_fd(fd, text, size) == (ssize_t)size)
            map = xkb_keymap_new_from_buffer(xkb->ctx, text, strnlen(text, size),
                                              XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
        free(text);
    }
    close(fd);
    if (!map) return -1;
    struct xkb_state *state = xkb_state_new(map);
    if (!state) { xkb_keymap_unref(map); return -1; }
    xkb_state_unref(xkb->st);
    xkb_keymap_unref(xkb->map);
    xkb->map = map;
    xkb->st = state;
    return 0;
}

int wl_xkb_effective_mods(struct xkb_state *st)
{
    if (!st) return 0;
    return (xkb_state_mod_name_is_active(st, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0 ? KEYS_SHIFT : 0) |
           (xkb_state_mod_name_is_active(st, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0 ? KEYS_CTRL : 0) |
           (xkb_state_mod_name_is_active(st, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0 ? KEYS_ALT : 0) |
           (xkb_state_mod_name_is_active(st, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0 ? KEYS_META : 0);
}

void wl_xkb_modifiers(struct wl_xkb_state *xkb, uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group)
{
    if (xkb && xkb->st) xkb_state_update_mask(xkb->st, depressed, latched, locked, 0, 0, group);
}
#else
typedef int wl_xkb_not_built;
#endif
