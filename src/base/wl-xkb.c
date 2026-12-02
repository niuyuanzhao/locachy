/*
 * Shared wl_keyboard keymap handler (xkbcommon) for Wayland host clients
 * (locachy-overview, locachy-shot).
 *
 * Window builds only (CONFIG_WAYLAND, as wayland-backend.c): process 1's musl
 * build and the live medium compile it to nothing.
 */
#ifdef CONFIG_WAYLAND
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "wl-xkb.h"

void wl_xkb_keymap(struct wl_xkb_state *xkb, uint32_t format, int32_t fd, uint32_t size)
{
    if (!xkb || format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size == 0) {
        close(fd);
        return;
    }
    char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;
    if (xkb->st) xkb_state_unref(xkb->st);
    if (xkb->map) xkb_keymap_unref(xkb->map);
    xkb->map = xkb->ctx ? xkb_keymap_new_from_string(xkb->ctx, map, XKB_KEYMAP_FORMAT_TEXT_V1,
                                                     XKB_KEYMAP_COMPILE_NO_FLAGS) : NULL;
    munmap(map, size);
    xkb->st = xkb->map ? xkb_state_new(xkb->map) : NULL;
}

void wl_xkb_modifiers(struct wl_xkb_state *xkb, uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group)
{
    if (xkb && xkb->st) xkb_state_update_mask(xkb->st, depressed, latched, locked, 0, 0, group);
}
#else
typedef int wl_xkb_not_built;
#endif
