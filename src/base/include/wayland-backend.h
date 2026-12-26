/* The window transport for the software canvas (wayland-backend.c): an
 * explicit choice of the trusted window launcher, LOCACHY_BACKEND=wayland.
 * Without it every program stays direct. Direct-only builds (process 1's
 * musl build, programs built without CONFIG_WAYLAND) compile none of it; an
 * explicit request that cannot be met ends the program, never opening DRM or
 * input devices instead. Inside the base only; programs see base.h. */
#ifndef LOCACHY_WAYLAND_BACKEND_H
#define LOCACHY_WAYLAND_BACKEND_H
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* 0 direct (unset, empty or "direct"), 1 wayland, -1 any other value. */
static inline int wl_backend_requested(void)
{
    const char *mode = getenv("LOCACHY_BACKEND");
    if (!mode || !*mode || strcmp(mode, "direct") == 0) return 0;
    return strcmp(mode, "wayland") == 0 ? 1 : -1;
}

/* Exit statuses of a window request that cannot be met (sysexits.h's). */
#define WL_EXIT_CONFIG 78      /* an unknown backend, or not built in */
#define WL_EXIT_UNAVAILABLE 69 /* no compositor, or no window from it */

/* Only a program that links the backend (make.sh's HOOK_WIN anchors it) has
 * these: callers outside wayland-backend.c see weak declarations, NULL in a
 * direct-only program (home, lock), which then refuses a window request.
 * Every call is behind wl_backend_active() or a check of the function. */
#ifdef WL_BACKEND_IMPLEMENTATION
#define WL_BACKEND_WEAK
#else
#define WL_BACKEND_WEAK __attribute__((weak))
#endif
/* Request OSK focus, never sending text. The mode (0 off, 1 text, 2 password)
 * lets a temporary UI restore the field that had focus before it. */
WL_BACKEND_WEAK void wl_backend_text_input(int active, int password);
WL_BACKEND_WEAK int wl_backend_text_input_mode(void);

#ifdef CONFIG_WAYLAND
struct wl_display;
struct wl_seat;
struct wl_surface;
/* Connect and wait for the window's first configure. resize(w, h, scale)
 * gets the buffer size in pixels and the preferred scale, for each change;
 * frame() is called when a picture held back by an unfinished frame can be
 * shown. 0, or -1 (all undone). */
WL_BACKEND_WEAK int wl_backend_open(int (*resize)(int width, int height, double scale), void (*frame)(void));
WL_BACKEND_WEAK int wl_backend_window(void); /* the window is configured */
#ifndef WL_BACKEND_IMPLEMENTATION
static inline int wl_backend_active(void) { return wl_backend_window && wl_backend_window(); }
#endif
WL_BACKEND_WEAK void wl_backend_close(void);
/* Show the picture (w x h, XRGB), changed in [x0, x1) x [y0, y1): 0 shown,
 * 1 held back until the compositor finishes the frame it shows (frame()),
 * -1 failed. The first picture shown tells the launcher the window is ready. */
WL_BACKEND_WEAK int wl_backend_flush(const uint32_t *pixels, int w, int h, int x0, int y0, int x1, int y1);
/* Wait at most timeout_ms (-1: no limit) for window events or extra fds,
 * which keep their events and receive revents. 1 window events handled, 2
 * an extra fd is ready, 0 the time passed, -1 the window was closed or the
 * compositor has gone. */
WL_BACKEND_WEAK int wl_backend_wait(struct pollfd *extra, size_t count, int timeout_ms);
WL_BACKEND_WEAK int wl_backend_theme_changed(void); /* consume the pending repaint */
/* The next key typed, as base.h's codes (0: none), with the text it typed
 * (K_TEXT's) and its keysym name; the modifiers held. */
WL_BACKEND_WEAK int wl_backend_next_key(void);
WL_BACKEND_WEAK const char *wl_backend_text(void);
WL_BACKEND_WEAK const char *wl_backend_key_name(void);
WL_BACKEND_WEAK int wl_backend_modifiers(void);
WL_BACKEND_WEAK void wl_backend_live_modifiers(void);
/* While on, a key that types nothing (Henkan_Mode) comes as K_NAMED (keys_name_any). */
WL_BACKEND_WEAK void wl_backend_name_keys(int on);
/* A close request is K_CLOSE (base.h); after reading it the program stays
 * open on purpose (key_close_kept). wl_backend_wait's -1 after a second close
 * within 3 s of an unanswered K_CLOSE: wl_backend_close_forced() is 1 (else
 * the compositor has gone). */
WL_BACKEND_WEAK void wl_backend_close_kept(void);
WL_BACKEND_WEAK int wl_backend_close_forced(void);
/* The frame the compositor draws: 0 not answered, 1 none (client side), 2 its own. */
WL_BACKEND_WEAK int wl_backend_decoration(void);
WL_BACKEND_WEAK void wl_backend_cursor(int shape);
/* For the data device (wayland-data.c, which wl_data_init gives the
 * connection, the seat and the surface): the serials of the last key,
 * button and press events, and the keyboard focus. */
WL_BACKEND_WEAK uint32_t wl_backend_keyboard_serial(void);
WL_BACKEND_WEAK uint32_t wl_backend_button_serial(void);
WL_BACKEND_WEAK uint32_t wl_backend_press_serial(void);
WL_BACKEND_WEAK int wl_backend_keyboard_focused(void);
WL_BACKEND_WEAK unsigned wl_backend_keyboard_focus_generation(void);
/* A fresh pointer press cannot arrive during the compositor's drag grab. */
void wl_data_pointer_pressed(void);

/* The base's side, for the transport: a new size is told as K_SHOWN once
 * (screen.c); pointer events become the pointer's own (pointer.c), in
 * pixels of the picture; scrolling in wheel steps, positive down. */
int screen_window_shown(void);
void pointer_window_motion(int x, int y);
void pointer_window_scroll(int source, double v, double h, int axes);
void pointer_window_leave(void);
enum pointer_touch_ev { POINTER_TOUCH_DOWN, POINTER_TOUCH_MOVE, POINTER_TOUCH_UP, POINTER_TOUCH_CANCEL };
void pointer_window_touch(enum pointer_touch_ev ev, int slot, int x, int y);
int pointer_window_touch_fd(void);
#else
static inline int wl_backend_active(void) { return 0; }
#ifdef CONFIG_TTY
void pointer_window_motion(int x, int y);
void pointer_window_scroll(int source, double v, double h, int axes);
void pointer_window_leave(void);
#endif
#endif
#endif
