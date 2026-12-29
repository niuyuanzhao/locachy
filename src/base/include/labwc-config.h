#ifndef LOCACHY_LABWC_CONFIG_H
#define LOCACHY_LABWC_CONFIG_H

#include <stddef.h>

/* Seconds the compositor has to start: a slow computer needs over 5 the first time. */
#define COMPOSITOR_WAIT 30
#define LABWC_FALLBACK_RC "/run/locachy/labwc-rc.fallback.xml"

enum labwc_click_mode { LABWC_CLICK_DEFAULT, LABWC_CLICK_TAP, LABWC_CLICK_POINTING };
enum labwc_touchpad_scroll {
    LABWC_TP_SCROLL_AUTO = 0,
    LABWC_TP_SCROLL_TWOFINGER,
    LABWC_TP_SCROLL_EDGE,
    LABWC_TP_SCROLL_CIRCULAR,
    LABWC_TP_SCROLL_NONE,
};
enum labwc_middle_scroll {
    LABWC_MID_SCROLL_AUTO = 0,
    LABWC_MID_SCROLL_ON,
    LABWC_MID_SCROLL_OFF,
};
enum labwc_xwayland_scale { LABWC_XWAYLAND_SYSTEM = 0, LABWC_XWAYLAND_NATIVE };
struct labwc_render_spec {
    const char *template_path;
    /* Comma/space-separated key specs. NULL uses key defaults, except IME:
     * NULL or empty leaves its bindings out. An empty value disables a key. */
    const char *terminal, *home, *lock, *search, *tablet, *ime;
    int full; /* false: fallback key bindings and click/scroll policy */
    int pointer_speed_tenths;
    enum labwc_click_mode clicks;
    enum labwc_touchpad_scroll touchpad_scroll;
    enum labwc_middle_scroll middle_scroll;
    enum labwc_xwayland_scale xwayland_scale;
    const char *touch_output;
    void (*bad_key)(const char *rc_key, const char *key, void *arg);
    void *arg;
};
/* Render the line-oriented labwc template to an allocated NUL-terminated
 * buffer. The caller owns it and decides how to publish it. */
int labwc_render(const struct labwc_render_spec *s, char **xml, size_t *len);
/* Render the seat fallback from layered rc settings, without IME bindings.
 * Unreadable settings are logged and use defaults; output ownership and
 * render errors are the same as labwc_render(). */
int labwc_render_from_rc(const char *template_path, char **xml, size_t *len,
                         void (*bad_key)(const char *rc_key, const char *key, void *arg), void *arg);

struct rc_idle_policy {
    int auto_lock, lock_high, auto_blank;
    int lock_minutes, grace_seconds, blank_minutes;
};
/* Always fills defaults; returns -1 if the layered configuration was unreadable. */
int rc_idle_policy_read(struct rc_idle_policy *out);

#endif
