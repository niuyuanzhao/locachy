/*
 * Shared wl_keyboard keymap handler (xkbcommon) for Wayland host clients
 * (locachy-overview, locachy-shot).
 */
#ifndef LOCACHY_WL_XKB_H
#define LOCACHY_WL_XKB_H

#include <stdint.h>

struct wl_keyboard;
struct xkb_context;
struct xkb_keymap;
struct xkb_state;

struct wl_xkb_state {
    struct xkb_context *ctx;
    struct xkb_keymap *map;
    struct xkb_state *st;
};

/* Consumes fd. Return 0 after replacing the keymap, or -1 without changing it. */
int wl_xkb_keymap(struct wl_xkb_state *xkb, uint32_t format, int32_t fd, uint32_t size);
/* Shift, Ctrl, Alt and Super only; AltGr is not an accelerator modifier. */
int wl_xkb_effective_mods(struct xkb_state *st);
/* wl_keyboard.modifiers into the state (none yet: nothing). */
void wl_xkb_modifiers(struct wl_xkb_state *xkb, uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group);

#endif
