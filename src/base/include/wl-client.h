/*
 * The shared display's own clients (locachy-bar, locachy-overview,
 * locachy-shot): the ARGB source-over blend, rounded rectangles and text
 * over pixels, wl_shm buffers (one-shot or a double-buffered pair), the
 * integer-scaled cursor, the seat's devices as its capabilities come and
 * go, an XKB-driven keyboard listener, and a surface with its fractional
 * scale and viewport. Built in base/wl-client.c (window builds, CONFIG_WAYLAND).
 */
#ifndef LOCACHY_WL_CLIENT_H
#define LOCACHY_WL_CLIENT_H

#include <stddef.h>
#include <stdint.h>

struct panel_font;
struct wl_buffer;
struct wl_compositor;
struct wl_cursor_theme;
struct wl_keyboard;
struct wl_keyboard_listener;
struct wl_pointer;
struct wl_pointer_listener;
struct wl_seat;
struct wl_shm;
struct wl_surface;
struct wl_touch;
struct wl_touch_listener;
struct wl_xkb_state;
struct wp_fractional_scale_manager_v1;
struct wp_fractional_scale_v1;
struct wp_fractional_scale_v1_listener;
struct wp_viewport;
struct wp_viewporter;

/* Straight-alpha ARGB8888 src over dst: an opaque 0xFFRRGGBB. */
uint32_t argb_blend(uint32_t dst, uint32_t src);

/* CLOCK_MONOTONIC in milliseconds, as the Wayland events' times count them. */
int64_t wl_now_ms(void);

/* A pointer's axis events for a program that scrolls nowhere (the same
 * signature as wl_pointer_listener.axis, which takes a wl_fixed_t). */
void wl_noop_pointer_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis, int32_t value);

/* A rounded rectangle (radius r) into W x H ARGB pixels, clipped to them:
 * filled, or (line > 0) only its border that wide; opaque argb is written,
 * translucent blended, alpha 0 draws nothing. */
void wl_draw_round_rect(uint32_t *px, int W, int H, int x, int y, int w, int h, int r, int line, uint32_t argb);

/* Text s in font f (ch pixels high) blended in fg over W x H pixels from
 * (x, y), at most maxw pixels of it (INT_MAX: all), clipped to the buffer. */
void wl_draw_text_over(uint32_t *px, int W, int H, int x, int y, const char *s, uint32_t fg,
                       const struct panel_font *f, int ch, int maxw);

/* A wl_buffer of w x h 4-byte pixels in format, from a sealed memfd named
 * label; its pixels mapped at *out_px (the caller munmaps w * h * 4 bytes;
 * NULL out_px: unmapped at once). auto_release: the buffer destroys itself
 * when the compositor releases it (a one-shot frame). NULL on error, with
 * nothing left made. */
struct wl_buffer *wl_shm_alloc_buffer(struct wl_shm *shm, int w, int h, uint32_t format, const char *label,
                                      int auto_release, uint32_t **out_px);

/* Two wl_shm buffers per surface: one may be with the compositor while the
 * other is drawn. busy: attached and not released yet. */
struct wl_shm_buf {
    struct wl_buffer *buf;
    uint32_t *px;
    size_t size;
    int w, h, busy;
};

void wl_shm_buf_free_pair(struct wl_shm_buf bufs[2]);
/* A free slot of bufs at w x h in format (made anew when its size changed),
 * its memfd named label; NULL when both are with the compositor or on error
 * (nothing is left allocated then). */
struct wl_shm_buf *wl_shm_buf_acquire(struct wl_shm *shm, struct wl_shm_buf bufs[2], int w, int h, uint32_t format,
                                      const char *label);

/* buf attached to surf and all of it (bw x bh buffer pixels) damaged and
 * committed, shown at lw x lh logical pixels when viewport is not NULL. */
void wl_surface_commit_buffer(struct wl_surface *surf, struct wp_viewport *viewport, struct wl_buffer *buf,
                              int lw, int lh, int bw, int bh);

/* The pointer's cursor: the XCURSOR_THEME at XCURSOR_SIZE (24) times the
 * screen's scale rounded up, at a whole buffer scale (a theme's image that
 * is not a multiple of it is shown at 1); the first of names the theme has.
 * surface: made by the program once it has a compositor. */
struct wl_cursor_state {
    struct wl_cursor_theme *theme;
    struct wl_surface *surface;
    int size;
};

void wl_cursor_apply(struct wl_cursor_state *st, struct wl_shm *shm, struct wl_pointer *p, uint32_t serial,
                     uint32_t scale120, const char *const *names);

/* The seat's pointer, keyboard and touch, each made when the seat has it
 * and its listener is set, destroyed when the seat loses it (its keyboard
 * listener gets keyboard_data). on_pointer_made runs after a pointer is
 * made (the bar's relative pointer), on_pointer_lost before it is destroyed. */
struct wl_seat_devices {
    struct wl_pointer *pointer;
    const struct wl_pointer_listener *pointer_listener;
    void (*on_pointer_made)(struct wl_pointer *p);
    void (*on_pointer_lost)(void);
    struct wl_keyboard *keyboard;
    const struct wl_keyboard_listener *keyboard_listener;
    void *keyboard_data;
    struct wl_touch *touch;
    const struct wl_touch_listener *touch_listener;
};

void wl_seat_apply_caps(struct wl_seat_devices *dev, struct wl_seat *seat, uint32_t caps);
/* seat's capabilities applied to dev as they come (wl_seat_apply_caps). */
void wl_seat_devices_attach(struct wl_seat_devices *dev, struct wl_seat *seat);

/* A keyboard whose keymap and modifiers go into xkb (wl-xkb.h) and whose
 * keys go to on_key(ctx, evdev key, state): keyboard_listener =
 * &wl_xkb_keyboard_listener with keyboard_data = this. */
struct wl_xkb_keyboard {
    struct wl_xkb_state *xkb;
    void (*on_key)(void *ctx, uint32_t key, uint32_t state);
    void *ctx;
};
extern const struct wl_keyboard_listener wl_xkb_keyboard_listener;

/* A surface drawn at the screen's fractional scale and shown at its logical
 * size: its wp_fractional_scale_v1 (listener with data) and wp_viewport,
 * both or neither (without both managers, or when either cannot be made).
 * NULL when the compositor gives no surface. */
struct wl_surface *wl_scaled_surface_create(struct wl_compositor *compositor,
                                            struct wp_fractional_scale_manager_v1 *scale_mgr,
                                            struct wp_viewporter *viewporter, struct wp_fractional_scale_v1 **fscale,
                                            struct wp_viewport **viewport,
                                            const struct wp_fractional_scale_v1_listener *listener, void *data);

#endif
