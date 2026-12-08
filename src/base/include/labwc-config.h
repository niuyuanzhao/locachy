#ifndef LOCACHY_LABWC_CONFIG_H
#define LOCACHY_LABWC_CONFIG_H

#include <stddef.h>

enum labwc_click_mode { LABWC_CLICK_DEFAULT, LABWC_CLICK_TAP, LABWC_CLICK_POINTING };
struct labwc_render_spec {
    const char *template_path;
    /* Comma/space-separated key specs. NULL uses key defaults, except IME:
     * NULL or empty leaves its bindings out. An empty value disables a key. */
    const char *terminal, *home, *lock, *search, *tablet, *ime;
    int full; /* false: key bindings only (seat fallback) */
    int pointer_speed_tenths;
    enum labwc_click_mode clicks;
    const char *touch_output;
    void (*bad_key)(const char *rc_key, const char *key, void *arg);
    void *arg;
};
/* Render the line-oriented labwc template to an allocated NUL-terminated
 * buffer. The caller owns it and decides how to publish it. */
int labwc_render(const struct labwc_render_spec *s, char **xml, size_t *len);

struct rc_idle_policy {
    int auto_lock, lock_high, auto_blank;
    int lock_minutes, grace_seconds, blank_minutes;
};
/* Always fills defaults; returns -1 if the layered configuration was unreadable. */
int rc_idle_policy_read(struct rc_idle_policy *out);

#endif
