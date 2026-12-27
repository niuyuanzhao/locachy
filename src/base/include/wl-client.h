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
#include <wayland-util.h>

struct panel_font;
struct pollfd;
struct wl_display;
struct wl_interface;
struct wl_registry;

/* Internal registry helpers; slots are addresses of protocol object pointers. */
int wl_bind_once(struct wl_registry *r, uint32_t name, const char *iface, uint32_t version,
                 const struct wl_interface *type, uint32_t max, void *slot, const void *listener, void *data);
struct wl_binding {
    const struct wl_interface *type;
    uint32_t max, bit;
    void *slot;
    const void *listener;
    uint32_t min;
};
/* Return the matching row on a successful bind (or existing object). */
const struct wl_binding *wl_bind_table(struct wl_registry *r, uint32_t name, const char *iface, uint32_t version,
                                       const struct wl_binding *table, size_t count, unsigned want);
/* Allocate linked dispatcher data, appending unless prepend is set. On failure,
 * the caller still owns the protocol handle. */
void *wl_node_listen(void *head, size_t size, size_t next, int prepend, void *proxy, wl_dispatcher_func_t dispatch);
struct wl_callback;
struct wl_buffer;
struct wl_compositor;
struct wl_cursor_theme;
struct wl_keyboard;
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

/* The default display, waited for as long as seat gives the compositor to start
 * (COMPOSITOR_WAIT); seat ends its clients when it gives up. */
struct wl_display *wl_display_connect_wait(void);

/* A rounded rectangle (radius r) into W x H ARGB pixels, clipped to them:
 * filled, or (line > 0) only its border that wide; opaque argb is written,
 * translucent blended, alpha 0 draws nothing. */
void wl_draw_round_rect(uint32_t *px, int W, int H, int x, int y, int w, int h, int r, int line, uint32_t argb);

/* Text s in font f (ch pixels high) blended in fg over W x H pixels from
 * (x, y), at most maxw pixels of it (INT_MAX: all), clipped to the buffer. */
void wl_draw_text_over(uint32_t *px, int W, int H, int x, int y, const char *s, uint32_t fg,
                       const struct panel_font *f, int ch, int maxw);

/* The bytes of a pixel of a wl_shm format used here: 3 (RGB888, BGR888) or 4. */
int wl_shm_format_bytes(uint32_t format);
/* A wl_buffer of w x h pixels in format, without gaps between its rows, from a
 * sealed memfd named label; its pixels mapped at *out_px (the caller munmaps
 * w * h * wl_shm_format_bytes; NULL out_px: unmapped at once). auto_release:
 * the buffer destroys itself when the compositor releases it (a one-shot
 * frame). NULL on error, with nothing left made. */
struct wl_buffer *wl_shm_alloc_buffer(struct wl_shm *shm, int w, int h, uint32_t format, const char *label,
                                      int auto_release, uint32_t **out_px);

/* Two wl_shm buffers per surface: one may be with the compositor while the
 * other is drawn. busy: attached and not released yet. */
struct wl_shm_buf {
    struct wl_buffer *buf;
    uint32_t *px;
    size_t size;
    uint32_t format;
    int w, h, busy;
    void (*on_release)(void); /* optional wakeup after release */
    int reserved;            /* acquired for painting, but not yet committed */
};

void wl_shm_buf_free_pair(struct wl_shm_buf bufs[2]);

struct wl_shm_frame_spec {
    struct wl_shm *shm;
    struct wl_surface *surface;
    struct wp_viewport *viewport;
    struct wl_shm_buf *pool; /* NULL for an automatically released one-shot */
    size_t pool_count;
    int logical_w, logical_h, w, h;
    uint32_t format;
    unsigned flags;
    const char *label;
};

enum { WL_SHM_FRAME_THROTTLE = 1u << 0, WL_SHM_FRAME_FALLBACK_ONESHOT = 1u << 1 };

struct wl_shm_frame_pace {
    struct wl_callback **pending;
    void (*ready)(void);
};

struct wl_shm_frame {
    struct wl_shm_buf *slot;
    struct wl_buffer *buffer;
    uint32_t *px;
    size_t size;
    struct wl_shm_frame_spec spec;
    struct wl_shm_frame_pace *pace; /* NULL without THROTTLE */
};

/* A frame reserves one slot until end/abort; do not begin another on the
 * same surface in between. With THROTTLE, pace and its callback slot must
 * outlive the callback. Destroy any pending callback on surface teardown.
 * FALLBACK_ONESHOT retries a busy or failed pool acquisition, not a paced frame.
 * Returns 1 when paced or all slots unavailable, 0 acquired, -1 on error. */
int wl_shm_frame_begin(struct wl_shm_frame *frame, const struct wl_shm_frame_spec *spec,
                       struct wl_shm_frame_pace *pace);
/* Commit with buffer-pixel damage (NULL: full buffer); consume the frame.
 * Frame pacing and compositor ownership end on separate protocol events. */
void wl_shm_frame_end(struct wl_shm_frame *frame, const int damage[4]); /* x, y, w, h */
void wl_shm_frame_abort(struct wl_shm_frame *frame);

/* The pointer's cursor: the XCURSOR_THEME at XCURSOR_SIZE (24) times the
 * screen's scale rounded up, the first of names the theme has (NULL hides).
 * Supply a surface or a compositor for lazy creation. A viewporter can
 * preserve logical size even when the image does not divide by the scale. */
struct wl_cursor_state {
    struct wl_cursor_theme *theme;
    struct wl_surface *surface;
    struct wl_compositor *compositor;
    struct wp_viewporter *viewporter;
    struct wp_viewport *viewport;
    int size;
};

void wl_cursor_apply(struct wl_cursor_state *st, struct wl_shm *shm, struct wl_pointer *p, uint32_t serial,
                     uint32_t scale120, const char *const *names);

void wl_cursor_close(struct wl_cursor_state *st);

/* Prepare one display read (0), report pending callbacks (1), or fail (-1).
 * Only 0 requires exactly one finish; neither function dispatches callbacks. */
int wl_poll_prepare(struct wl_display *display, struct pollfd *slot);
int wl_poll_finish(struct wl_display *display, short revents, int poll_result);

/* The seat's pointer, keyboard and touch, each made when the seat has it
 * and its event handler is set, destroyed when the seat loses it. An _event
 * dispatcher gets the wire events themselves, instead of the listener.
 * on_pointer_made runs after a pointer is made (the bar's relative pointer),
 * on_pointer_lost before it is destroyed. */
struct wl_seat_devices {
    struct wl_pointer *pointer;
    const struct wl_pointer_listener *pointer_listener; /* enter to axis; the rest is dropped */
    wl_dispatcher_func_t pointer_event;
    void *pointer_data;
    void (*on_pointer_made)(struct wl_pointer *p);
    void (*on_pointer_lost)(void);
    struct wl_keyboard *keyboard;
    wl_dispatcher_func_t keyboard_event;
    void *keyboard_data;
    void (*on_keyboard_lost)(void);
    struct wl_touch *touch;
    const struct wl_touch_listener *touch_listener;
    wl_dispatcher_func_t touch_event;
    void *touch_data;
    void (*on_touch_lost)(void);
};

/* Apply the seat capabilities to dev as they arrive. */
void wl_seat_devices_attach(struct wl_seat_devices *dev, struct wl_seat *seat);
/* Cancel focus/gestures and release all devices before tearing down the seat. */
void wl_seat_devices_clear(struct wl_seat_devices *dev);

/* A keyboard whose keymap and modifiers go into xkb (wl-xkb.h) and whose
 * presses go to on_key(symbol, modifiers, text): use wl_xkb_keyboard_event
 * with keyboard_data pointing here. */
struct wl_xkb_keyboard {
    struct wl_xkb_state *xkb;
    void (*on_key)(uint32_t sym, int mods, const char *utf8);
    int text; /* translate printable input as well as shortcuts */
};
int wl_xkb_keyboard_event(const void *impl, void *target, uint32_t opcode, const struct wl_message *msg,
                          union wl_argument *args);

/* Create the surface and its paired fractional-scale objects when possible.
 * With integer_viewport, keep a viewport even without fractional scale. */
struct wl_surface *wl_scaled_surface_create(struct wl_compositor *compositor,
                                            struct wp_fractional_scale_manager_v1 *scale_mgr,
                                            struct wp_viewporter *viewporter, struct wp_fractional_scale_v1 **fscale,
                                            struct wp_viewport **viewport,
                                            const struct wp_fractional_scale_v1_listener *listener, void *data,
                                            int integer_viewport);

#endif
