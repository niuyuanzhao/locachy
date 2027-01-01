/* Controller callbacks, exact mode choice, and transform/layout selection without a compositor. */
#include <assert.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <wayland-client.h>
#include "wlr-output-management-unstable-v1-client-protocol.h"
#include "base.h"
#include "monitor-profile.h"
#include "wl-output.h"
static int destroyed;
static void fixture_destroy(struct zwlr_output_configuration_v1 *c) { (void)c; destroyed++; }

struct mock_sent_head {
    struct wl_head *head;
    struct zwlr_output_mode_v1 *mode;
    int x, y, transform;
    double scale;
};
static int mock_transactions, mock_sent_n, mock_disabled_n, mock_gesture_signals, mock_dispatch_failed;
static struct mock_sent_head mock_sent[16];
static int mock_configured;
static struct monitor_conf mock_confs[16];
static const char *mock_conf_names[16];
static int mock_transforms[16];
static int mock_conf_count;

static void fixture_signal_programs(const char *comm_name, int sig)
{
    if (!strcmp(comm_name, "gestures") && sig == SIGHUP) mock_gesture_signals++;
}

static void mock_reset(void)
{
    mock_transactions = mock_sent_n = mock_disabled_n = mock_gesture_signals = 0;
    memset(mock_sent, 0, sizeof mock_sent);
}

static struct zwlr_output_configuration_v1 *fixture_create_cfg(struct zwlr_output_manager_v1 *m, uint32_t serial)
{
    (void)m; (void)serial;
    mock_transactions++;
    mock_sent_n = mock_disabled_n = 0;
    return (struct zwlr_output_configuration_v1 *)1;
}
static int fixture_cfg_dispatch(struct wl_proxy *p, wl_dispatcher_func_t fn, const void *impl, void *data)
{
    (void)p; (void)fn; (void)impl; (void)data;
    return mock_dispatch_failed ? -1 : 0;
}
static void fixture_disable_head(struct zwlr_output_configuration_v1 *c, struct zwlr_output_head_v1 *h)
{
    (void)c; (void)h;
    mock_disabled_n++;
}
static struct zwlr_output_configuration_head_v1 *fixture_enable_head(struct zwlr_output_configuration_v1 *c,
                                                                     struct zwlr_output_head_v1 *h)
{
    (void)c;
    int idx = mock_sent_n++;
    assert(idx < 16);
    mock_sent[idx] = (struct mock_sent_head){ .head = (struct wl_head *)(void *)h, .transform = -1 };
    return (struct zwlr_output_configuration_head_v1 *)(uintptr_t)(idx + 1);
}
static void fixture_set_mode(struct zwlr_output_configuration_head_v1 *ch, struct zwlr_output_mode_v1 *m)
{
    int idx = (int)(uintptr_t)ch - 1;
    mock_sent[idx].mode = m;
}
static void fixture_set_position(struct zwlr_output_configuration_head_v1 *ch, int32_t x, int32_t y)
{
    int idx = (int)(uintptr_t)ch - 1;
    mock_sent[idx].x = x;
    mock_sent[idx].y = y;
}
static void fixture_set_scale(struct zwlr_output_configuration_head_v1 *ch, wl_fixed_t scale)
{
    int idx = (int)(uintptr_t)ch - 1;
    mock_sent[idx].scale = wl_fixed_to_double(scale);
}
static void fixture_set_transform(struct zwlr_output_configuration_head_v1 *ch, int32_t transform)
{
    int idx = (int)(uintptr_t)ch - 1;
    mock_sent[idx].transform = transform;
}
static void fixture_cfg_test(struct zwlr_output_configuration_v1 *c) { (void)c; }
static void fixture_cfg_apply(struct zwlr_output_configuration_v1 *c) { (void)c; }
static int fixture_display_flush(struct wl_display *d) { (void)d; return 0; }

static int fixture_profiles_connected(struct monitor_identity *ids, int max) { (void)ids; (void)max; return 0; }
static void fixture_identity_sysfs(const char *name, struct monitor_identity *out)
{
    memset(out, 0, sizeof *out);
    snprintf(out->connector, sizeof out->connector, "%s", name);
}
static int fixture_profiles_select(const struct monitor_identity *ids, int n) { (void)ids; (void)n; return 0; }
static int fixture_monitor_conf(const char *name, struct monitor_conf *out)
{
    memset(out, 0, sizeof *out);
    snprintf(out->place, sizeof out->place, "right");
    out->transform = -1;
    for (int i = 0; i < mock_conf_count; i++) {
        if (!strcmp(mock_conf_names[i], name)) {
            *out = mock_confs[i];
            return mock_configured;
        }
    }
    return 0;
}
static int fixture_monitor_transform(const char *name)
{
    for (int i = 0; i < mock_conf_count; i++) {
        if (!strcmp(mock_conf_names[i], name)) return mock_transforms[i];
    }
    return 0;
}

#define zwlr_output_configuration_v1_destroy fixture_destroy
#define zwlr_output_manager_v1_create_configuration fixture_create_cfg
#define wl_proxy_add_dispatcher fixture_cfg_dispatch
#define zwlr_output_configuration_v1_disable_head fixture_disable_head
#define zwlr_output_configuration_v1_enable_head fixture_enable_head
#define zwlr_output_configuration_head_v1_set_mode fixture_set_mode
#define zwlr_output_configuration_head_v1_set_position fixture_set_position
#define zwlr_output_configuration_head_v1_set_scale fixture_set_scale
#define zwlr_output_configuration_head_v1_set_transform fixture_set_transform
#define zwlr_output_configuration_v1_test fixture_cfg_test
#define zwlr_output_configuration_v1_apply fixture_cfg_apply
#define wl_display_flush fixture_display_flush
#define monitor_profiles_connected fixture_profiles_connected
#define monitor_identity_sysfs fixture_identity_sysfs
#define monitor_profiles_select fixture_profiles_select
/* Function-like: struct monitor_conf keeps its name. */
#define monitor_conf(name, out) fixture_monitor_conf(name, out)
#define monitor_transform fixture_monitor_transform
#define base_signal_programs fixture_signal_programs
#define main controller_main
#include "../progs/labwc-control.c"
#undef main
#undef base_signal_programs
#undef monitor_transform
#undef monitor_conf
#undef monitor_profiles_select
#undef monitor_identity_sysfs
#undef monitor_profiles_connected
#undef wl_display_flush
#undef zwlr_output_configuration_v1_apply
#undef zwlr_output_configuration_v1_test
#undef zwlr_output_configuration_head_v1_set_transform
#undef zwlr_output_configuration_head_v1_set_scale
#undef zwlr_output_configuration_head_v1_set_position
#undef zwlr_output_configuration_head_v1_set_mode
#undef zwlr_output_configuration_v1_enable_head
#undef zwlr_output_configuration_v1_disable_head
#undef wl_proxy_add_dispatcher
#undef zwlr_output_manager_v1_create_configuration
#undef zwlr_output_configuration_v1_destroy
#define wl_proxy_get_user_data(p) (p)
#ifndef CONFIG_WAYLAND
#define CONFIG_WAYLAND 1
#include "../base/wl-output.c"
#undef CONFIG_WAYLAND
#else
#include "../base/wl-output.c"
#endif
#undef wl_proxy_get_user_data
void say(const char *fmt, ...) { (void)fmt; }
double uptime(void) { return 100; }

static void drop_pending(void)
{
    memset(&layout, 0, sizeof layout);
}

int main(void)
{
    struct wl_head_mode low = { .owner=&inventory,.width=1920,.height=1080,.refresh=30000 },
                        high = { .owner=&inventory,.width=1920,.height=1080,.refresh=60000,.next=&low };
    struct wl_head h={ .owner=&inventory,.modes=&high,.current=&low };
    struct monitor_conf wanted={.width=1920,.height=1080};
    assert(pick_mode(&h,&wanted)==&low);
    wanted.refresh_mhz=60000;assert(pick_mode(&h,&wanted)==&high);
    wanted.refresh_mhz=59940;assert(pick_mode(&h,&wanted)==&low);
    struct monitor_conf automatic={0};high.preferred=1;
    assert(pick_mode(&h,&automatic)==&low); /* automatic never undoes a usable active rate */
    puts("PASS controller keeps current legacy rate, selects exact mHz, and retains current if request unavailable");
    union wl_argument one = { .i = 1 };
    inventory.changed=0;head_event(NULL,&h,4,NULL,&one);assert(inventory.changed&&h.enabled);
    inventory.changed=0;head_event(NULL,&h,4,NULL,&one);assert(!inventory.changed);
    inventory.changed=0;head_event(NULL,&h,7,NULL,&one);assert(inventory.changed&&h.transform==1);
    inventory.changed=0;head_event(NULL,&h,7,NULL,&one);assert(!inventory.changed);
    union wl_argument size[] = { { .i = 1280 }, { .i = 720 } }, refresh = { .i = 25000 };
    mode_event(NULL,&low,0,NULL,size);assert(inventory.changed&&low.width==1280&&low.height==720);
    inventory.changed=0;mode_event(NULL,&low,1,NULL,&refresh);assert(inventory.changed&&low.refresh==25000);
    puts("PASS a late enabled head, transform change, and new mode capabilities mark layout selection dirty");
    for (int phase = LAYOUT_TEST; phase <= LAYOUT_APPLY; phase++) {
        memset(&layout, 0, sizeof layout);
        layout.phase = phase;
        config_event(NULL, (void *)1, OUTPUT_CONFIG_FAILED, NULL, NULL);
        assert(layout.phase == LAYOUT_IDLE && layout.scheduled == 0 && h.current == &low);
    }
    puts("PASS failed test or commit leaves active mode unchanged with no identical retry loop");
    memset(&layout, 0, sizeof layout);
    layout.phase = LAYOUT_TEST;
    inventory.serial = 9; layout.serial = 8; inventory.changed = 0;
    config_event(NULL, (void *)1, OUTPUT_CONFIG_SUCCEEDED, NULL, NULL);
    assert(layout.phase == LAYOUT_IDLE && layout.reload && layout.scheduled > 0);
    memset(&layout, 0, sizeof layout);
    layout.phase = LAYOUT_TEST;
    config_event(NULL, (void *)1, OUTPUT_CONFIG_CANCELLED, NULL, NULL);
    assert(layout.phase == LAYOUT_IDLE && layout.reload && layout.scheduled > 0);
    memset(&layout, 0, sizeof layout);
    layout.phase = LAYOUT_TEST;
    layout.serial = inventory.serial;
    layout.heads[0] = (struct wl_head *)1; layout.modes[0] = (struct wl_head_mode *)1; layout.n = 1;
    inventory.changed = 1;
    config_event(NULL, (void *)1, OUTPUT_CONFIG_SUCCEEDED, NULL, NULL);
    assert(layout.phase == LAYOUT_IDLE && layout.reload && layout.scheduled > 0);
    assert(destroyed == 5);
    puts("PASS stale tested topology and compositor cancellation discard pending state and reselect on an event deadline");

    /* Unconfigured screens: untouched when every enabled head matches its
     * desired transform, applied when a sideways panel differs. */
    struct wl_head_mode m1 = { .mode = (struct zwlr_output_mode_v1 *)(uintptr_t)0x11, .owner = &inventory, .width = 800, .height = 1280, .refresh = 60000 };
    struct wl_head_mode m2 = { .mode = (struct zwlr_output_mode_v1 *)(uintptr_t)0x22, .owner = &inventory, .width = 1920, .height = 1080, .refresh = 60000 };
    struct wl_head h2 = { .head = (struct zwlr_output_head_v1 *)(void *)&h2, .owner = &inventory, .name = "HDMI-A-1",
                          .enabled = 1, .x = 800, .y = 0, .transform = 0, .scale = 1.0, .modes = &m2, .current = &m2 };
    struct wl_head h1 = { .head = (struct zwlr_output_head_v1 *)(void *)&h1, .owner = &inventory, .name = "DSI-1",
                          .enabled = 1, .x = 0, .y = 0, .transform = 0, .scale = 1.0, .modes = &m1, .current = &m1, .next = &h2 };
    inventory.manager = (struct zwlr_output_manager_v1 *)1;
    inventory.first = &h1;
    inventory.serial = 42;
    inventory.changed = 0;
    mock_configured = 0;
    mock_conf_count = 2;
    mock_conf_names[0] = "DSI-1"; mock_transforms[0] = 0;
    mock_conf_names[1] = "HDMI-A-1"; mock_transforms[1] = 0;
    mock_confs[0] = (struct monitor_conf){ .place = "right", .transform = -1 };
    mock_confs[1] = (struct monitor_conf){ .place = "right", .transform = -1 };

    mock_reset();
    apply_monitors(NULL);
    assert(mock_transactions == 0 && layout.phase == LAYOUT_IDLE);
    puts("PASS unconfigured outputs stay untouched when desired transform equals current transform");

    /* Sideways panel (e.g. handheld DSI-1 800x1280 with panel orientation 90)
     * with no monitors.conf: applies transform 1, keeps current modes/scales,
     * and lays HDMI-A-1 out at x=1280 (swapped logical width) instead of 800. */
    mock_transforms[0] = 1;
    mock_reset();
    inventory.done(&inventory);
    assert(mock_transactions == 0); /* A no-change compositor event is not a manual reload. */
    inventory.changed = 1;
    inventory.done(&inventory);
    inventory.changed = 0;
    assert(mock_transactions == 1 && layout.phase == LAYOUT_TEST && mock_sent_n == 2 && mock_disabled_n == 0);
    assert(mock_sent[0].head == &h1 && mock_sent[0].mode == m1.mode &&
           mock_sent[0].transform == 1 && mock_sent[0].x == 0 && mock_sent[0].y == 0 && mock_sent[0].scale == 1.0);
    assert(mock_sent[1].head == &h2 && mock_sent[1].mode == m2.mode &&
           mock_sent[1].transform == 0 && mock_sent[1].x == 1280 && mock_sent[1].y == 0 && mock_sent[1].scale == 1.0);
    drop_pending();
    puts("PASS unconfigured sideways panel applies panel transform with non-overlapping swapped layout");

    /* Once the compositor reports transform 1 and the laid-out position, a
     * re-run is a no-op. */
    h1.transform = 1; h2.x = 1280;
    mock_reset();
    apply_monitors(NULL);
    assert(mock_transactions == 0 && layout.phase == LAYOUT_IDLE);

    /* Configured monitors: transform=270 (3) swaps logical size at fractional
     * scale (1280x720 at scale 1.25 -> 576x1024) and triggers a transaction
     * when only the transform differs. */
    m1.width = 1280; m1.height = 720;
    h1.transform = 0; h1.scale = 1.25; h1.x = 0; h1.y = 0;
    h2.transform = 0; h2.scale = 1.0; h2.x = 576; h2.y = 0;
    mock_configured = 1;
    mock_confs[0] = (struct monitor_conf){ .place = "origin", .width = 1280, .height = 720, .scale = 1.25, .transform = 3 };
    mock_confs[1] = (struct monitor_conf){ .place = "right", .scale = 1.0, .transform = -1 };
    mock_transforms[0] = 3; mock_transforms[1] = 0;
    mock_reset();
    apply_monitors(NULL);
    assert(mock_transactions == 1 && layout.phase == LAYOUT_TEST && mock_sent_n == 2);
    assert(mock_sent[0].transform == 3 && mock_sent[0].x == 0 && mock_sent[0].y == 0);
    assert(mock_sent[1].transform == 0 && mock_sent[1].x == 576 && mock_sent[1].y == 0);
    /* Applying a transaction with a transform change signals gestures once (after apply succeeds, not test). */
    assert(layout.transform_changed == 1 && layout.phase == LAYOUT_TEST);
    config_event(NULL, (void *)1, OUTPUT_CONFIG_SUCCEEDED, NULL, NULL); /* test succeeded -> now applying */
    assert(layout.phase == LAYOUT_APPLY && mock_gesture_signals == 0);
    config_event(NULL, (void *)1, OUTPUT_CONFIG_SUCCEEDED, NULL, NULL); /* apply succeeded -> signals gestures */
    assert(layout.phase == LAYOUT_IDLE && mock_gesture_signals == 1);
    puts("PASS configured transform=270 triggers transaction, uses swapped logical size, and signals gestures on apply");

    /* Applying a transaction without a transform change (only position changed) does not signal gestures. */
    h1.transform = 3;
    h2.x = 700;
    mock_reset();
    apply_monitors(NULL);
    assert(layout.phase == LAYOUT_TEST && layout.transform_changed == 0);
    config_event(NULL, (void *)1, OUTPUT_CONFIG_SUCCEEDED, NULL, NULL);
    config_event(NULL, (void *)1, OUTPUT_CONFIG_SUCCEEDED, NULL, NULL);
    assert(layout.phase == LAYOUT_IDLE && mock_gesture_signals == 0);
    puts("PASS non-transform layout apply does not signal gestures");

    mock_reset();
    mock_dispatch_failed = 1;
    int previous_destroyed = destroyed;
    apply_monitors(NULL); /* Changed position still needs a transaction. */
    assert(mock_transactions == 1 && mock_sent_n == 0 && destroyed == previous_destroyed + 1);
    assert(layout.phase == LAYOUT_IDLE && layout.scheduled == 0 && mock_gesture_signals == 0);
    mock_dispatch_failed = 0;
    puts("PASS failure to register a configuration dispatcher leaves the active layout untouched");

    /* monitor-runtime watch event schedules an immediate apply (layout.scheduled == uptime()). */
    layout.scheduled = 0;
    struct { struct inotify_event ev; char name[32]; } rtev = { .ev = { .mask = IN_MOVED_TO, .len = 16 }, .name = "monitor-runtime" };
    config_watch_event(&rtev.ev, NULL);
    assert(layout.scheduled == 100);
    puts("PASS monitor-runtime inotify event triggers prompt monitor re-apply");
    return 0;
}
