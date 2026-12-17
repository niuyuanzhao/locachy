/* Navigation from the Linux evdev gamepad ABI. */
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "file-io.h"
#include "internal.h"

enum { REPEAT_DELAY_MS = 400, REPEAT_INTERVAL_MS = 110, PRESENT_TTL_MS = 1000 };
static int enabled = -1, present;
static long long present_until;

int gamepad_match_bits(const unsigned long *keys, const unsigned long *abs)
{
    (void)abs;
    const unsigned width = CHAR_BIT * sizeof *keys;
    return keys && (keys[BTN_SOUTH / width] & (1UL << (BTN_SOUTH % width))) &&
           !(keys[KEY_A / width] & (1UL << (KEY_A % width)));
}

/* The pad's own events: axes and BTN_* buttons (input-event-codes.h). Other
 * keys on the same node, such as volume or record, stay ordinary keys. */
int gamepad_owns(const struct input_event *ev)
{
    if (ev->type == EV_ABS) return 1;
    unsigned code = ev->code;
    return ev->type == EV_KEY && ((code >= BTN_MISC && code < KEY_OK) ||
                                  (code >= BTN_DPAD_UP && code <= BTN_DPAD_RIGHT) ||
                                  (code >= BTN_TRIGGER_HAPPY && code <= BTN_TRIGGER_HAPPY40));
}

int gamepad_enabled(void)
{
    if (enabled < 0) {
        char value[32] = "";
        enabled = !rc_get("gamepad_nav", value, sizeof value) || strcmp(value, "1") == 0;
    }
    return enabled;
}

void gamepad_reload(void)
{
    enabled = -1;
    present_until = 0;
}

static int match_fd(int fd)
{
    unsigned long keys[KEY_MAX / (CHAR_BIT * sizeof(long)) + 1] = { 0 };
    return ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) >= 0 && gamepad_match_bits(keys, NULL);
}

static int present_visit(const char *path, void *arg)
{
    (void)arg;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return 0;
    int matched = match_fd(fd) && !input_suppressed_fd(fd);
    close(fd);
    return matched;
}

int gamepad_present(void)
{
    long long now = base_monotonic_ms();
    if (now >= present_until) {
        present = base_input_event_each(present_visit, NULL) > 0;
        present_until = now + PRESENT_TTL_MS;
    }
    return present;
}

void gamepad_init_fd(struct gamepad_state *g, int fd)
{
    *g = (struct gamepad_state){ 0 };
    if (!match_fd(fd)) return;
    g->active = 1;
    struct input_absinfo info;
    if (ioctl(fd, EVIOCGABS(ABS_X), &info) >= 0)
        g->ax = (struct gamepad_axis){ .min = info.minimum, .max = info.maximum, .flat = info.flat };
    if (ioctl(fd, EVIOCGABS(ABS_Y), &info) >= 0)
        g->ay = (struct gamepad_axis){ .min = info.minimum, .max = info.maximum, .flat = info.flat };
    /* A wide-range hat can be an analog surface, not a discrete D-pad. */
    g->hat_dpad = ioctl(fd, EVIOCGABS(ABS_HAT0X), &info) >= 0 && info.maximum > 0 && info.maximum <= 2;
}

void gamepad_reset(struct gamepad_state *g)
{
    g->ax.dir = g->ay.dir = g->hold_key = 0;
    g->next_ms = 0;
}

static int direction_event(struct gamepad_state *g, int key, int down, long long now_ms)
{
    if (down) {
        g->hold_key = key;
        g->next_ms = now_ms + REPEAT_DELAY_MS;
        return key;
    }
    if (g->hold_key == key) {
        g->hold_key = 0;
        g->next_ms = 0;
    }
    return 0;
}

int gamepad_event(struct gamepad_state *g, const struct input_event *ev, long long now_ms)
{
    if (!g || !g->active || !ev) return 0;
    if (ev->type == EV_KEY) {
        static const int directions[] = { K_UP, K_DOWN, K_LEFT, K_RIGHT };
        if (ev->code >= BTN_DPAD_UP && ev->code <= BTN_DPAD_RIGHT)
            return ev->value == 0 || ev->value == 1 ?
                   direction_event(g, directions[ev->code - BTN_DPAD_UP], ev->value, now_ms) : 0;
        if (ev->value != 1) return 0;
        switch (ev->code) {
        case BTN_SOUTH: return '\n';
        case BTN_EAST: return 27;
        case BTN_WEST: return K_ACT_OSK;
        case BTN_NORTH: return '\t';
        case BTN_TL: return K_PGUP;
        case BTN_TR: return K_PGDN;
        case BTN_SELECT: return K_F1;
        case BTN_START: return K_ACT_CC;
        case BTN_MODE: return K_ACT_HOME;
        default: return 0;
        }
    }
    if (ev->type != EV_ABS) return 0;
    if (g->hat_dpad && (ev->code == ABS_HAT0X || ev->code == ABS_HAT0Y)) {
        int low = ev->code == ABS_HAT0X ? K_LEFT : K_UP;
        int high = ev->code == ABS_HAT0X ? K_RIGHT : K_DOWN;
        if (ev->value == 0)
            return g->hold_key == low || g->hold_key == high ? direction_event(g, g->hold_key, 0, now_ms) : 0;
        int key = ev->value < 0 ? low : high;
        return g->hold_key != key ? direction_event(g, key, 1, now_ms) : 0;
    }
    if (ev->code != ABS_X && ev->code != ABS_Y) return 0;
    struct gamepad_axis *a = ev->code == ABS_X ? &g->ax : &g->ay;
    if (a->max <= a->min) return 0;
    long long center = ((long long)a->min + a->max) / 2;
    long long half = ((long long)a->max - a->min) / 2;
    long long delta = ev->value - center, distance = delta < 0 ? -delta : delta;
    long long enter = half * 35 / 100, leave = half * 20 / 100;
    if (enter < a->flat) enter = a->flat;
    if (leave < a->flat) leave = a->flat;
    int dir = a->dir;
    if (distance > enter) dir = delta < 0 ? -1 : 1;
    else if (distance < leave || distance == 0) dir = 0;
    if (dir == a->dir) return 0;
    int low = ev->code == ABS_X ? K_LEFT : K_UP;
    int high = ev->code == ABS_X ? K_RIGHT : K_DOWN;
    if (a->dir) direction_event(g, a->dir < 0 ? low : high, 0, now_ms);
    a->dir = dir;
    return dir ? direction_event(g, dir < 0 ? low : high, 1, now_ms) : 0;
}

int gamepad_tick(struct gamepad_state *g, long long now_ms)
{
    if (gamepad_next_ms(g, now_ms) != 0) return 0;
    g->next_ms = now_ms + REPEAT_INTERVAL_MS;
    return g->hold_key;
}

int gamepad_next_ms(const struct gamepad_state *g, long long now_ms)
{
    if (!g || !g->active || !g->hold_key || g->next_ms <= 0) return -1;
    if (g->next_ms <= now_ms) return 0;
    return (int)(g->next_ms - now_ms);
}
