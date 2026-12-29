/* Verify labwc-locachy pointer-lock handling on a virtual output:
 *  - a holder that never sends "watch pointer" gets no pointer-lock packets;
 *  - a holder that sends "watch pointer" gets "pointer locked" and "pointer unlocked";
 *  - absolute motion on an output-pinned virtual pointer while locked emits
 *    relative deltas (with zero jump on the first anchor sample) instead of
 *    being silently dropped;
 *  - relative motion on the virtual pointer keeps flowing while locked.
 *
 * Usage: test-labwc-pointer-lock [NAME]
 */
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-client.h>

#include "base.h"
#include "wl-client.h"
#include "wl-output.h"
#include "pointer-constraints-unstable-v1-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "wlr-output-management-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct xdg_wm_base *wm_base;
static struct zwp_pointer_constraints_v1 *constraints;
static struct zwp_relative_pointer_manager_v1 *rel_mgr;
static struct zwlr_virtual_pointer_manager_v1 *vp_mgr;
static struct wl_heads heads;
static struct wl_output_watch outputs[8];
static size_t noutputs;

static struct wl_pointer *pointer;
static struct zwp_relative_pointer_v1 *rel_pointer;
static struct wl_surface *surface;
static struct wl_buffer *buffer;
static struct xdg_surface *xdg_surf;
static struct xdg_toplevel *toplevel;
static int configured, entered, locked_ev, unlocked_ev;
static int rel_count;
static double rel_dx[16], rel_dy[16];

static int fail(const char *msg)
{
    printf("FAIL test-labwc-pointer-lock: %s\n", msg);
    return 1;
}

static void wm_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(base, serial);
}
static const struct xdg_wm_base_listener wm_listener = { wm_ping };

static void xdg_configure(void *data, struct xdg_surface *s, uint32_t serial)
{
    (void)data;
    xdg_surface_ack_configure(s, serial);
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage(surface, 0, 0, 800, 600);
    wl_surface_commit(surface);
    configured = 1;
}
static const struct xdg_surface_listener xdg_surf_listener = { xdg_configure };

static void tl_configure(void *data, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *states)
{ (void)data; (void)t; (void)w; (void)h; (void)states; }
static void tl_close(void *data, struct xdg_toplevel *t) { (void)data; (void)t; }
static const struct xdg_toplevel_listener tl_listener = { .configure = tl_configure, .close = tl_close };

static void ptr_enter(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y)
{ (void)data; (void)p; (void)serial; (void)x; (void)y; if (s == surface) entered = 1; }
static void ptr_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s)
{ (void)data; (void)p; (void)serial; (void)s; entered = 0; }
static void ptr_motion(void *data, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y)
{ (void)data; (void)p; (void)t; (void)x; (void)y; }
static void ptr_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t t, uint32_t b, uint32_t st)
{ (void)data; (void)p; (void)serial; (void)t; (void)b; (void)st; }
static void ptr_axis(void *data, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v)
{ (void)data; (void)p; (void)t; (void)a; (void)v; }
static const struct wl_pointer_listener ptr_listener = {
    .enter = ptr_enter, .leave = ptr_leave, .motion = ptr_motion, .button = ptr_button, .axis = ptr_axis,
};

static void rel_motion(void *data, struct zwp_relative_pointer_v1 *r, uint32_t hi, uint32_t lo,
                       wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t udx, wl_fixed_t udy)
{
    (void)data; (void)r; (void)hi; (void)lo; (void)udx; (void)udy;
    if (rel_count < (int)(sizeof rel_dx / sizeof rel_dx[0])) {
        rel_dx[rel_count] = wl_fixed_to_double(dx);
        rel_dy[rel_count] = wl_fixed_to_double(dy);
    }
    rel_count++;
}
static const struct zwp_relative_pointer_v1_listener rel_listener = { rel_motion };

static void lock_locked(void *data, struct zwp_locked_pointer_v1 *lp) { (void)data; (void)lp; locked_ev++; }
static void lock_unlocked(void *data, struct zwp_locked_pointer_v1 *lp) { (void)data; (void)lp; unlocked_ev++; }
static const struct zwp_locked_pointer_v1_listener lock_listener = { lock_locked, lock_unlocked };

static void seat_caps(void *data, struct wl_seat *s, uint32_t caps)
{
    (void)data;
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer) {
        pointer = wl_seat_get_pointer(s);
        wl_pointer_add_listener(pointer, &ptr_listener, NULL);
    }
}
static const struct wl_seat_listener seat_listener = { .capabilities = seat_caps };

static void reg_global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
    (void)data;
    if (wl_bind_once(r, name, iface, ver, &wl_compositor_interface, 4, &compositor, NULL, NULL) ||
        wl_bind_once(r, name, iface, ver, &wl_shm_interface, 1, &shm, NULL, NULL) ||
        wl_bind_once(r, name, iface, ver, &wl_seat_interface, 1, &seat, &seat_listener, NULL) ||
        wl_bind_once(r, name, iface, ver, &xdg_wm_base_interface, 1, &wm_base, &wm_listener, NULL) ||
        wl_bind_once(r, name, iface, ver, &zwp_pointer_constraints_v1_interface, 1, &constraints, NULL, NULL) ||
        wl_bind_once(r, name, iface, ver, &zwp_relative_pointer_manager_v1_interface, 1, &rel_mgr, NULL, NULL) ||
        wl_bind_once(r, name, iface, ver, &zwlr_virtual_pointer_manager_v1_interface, 2, &vp_mgr, NULL, NULL) ||
        wl_heads_bind(&heads, r, name, iface, ver)) return;
    if (!strcmp(iface, wl_output_interface.name) && noutputs < sizeof outputs / sizeof *outputs &&
        wl_output_watch(&outputs[noutputs], r, name, ver) == 0) noutputs++;
}
static void reg_remove(void *data, struct wl_registry *r, uint32_t name) { (void)data; (void)r; (void)name; }
static const struct wl_registry_listener reg_listener = { reg_global, reg_remove };

static int applied;
static void cfg_ok(void *d, struct zwlr_output_configuration_v1 *c) { (void)d; (void)c; applied = 1; }
static void cfg_fail(void *d, struct zwlr_output_configuration_v1 *c) { (void)d; (void)c; applied = -1; }
static void cfg_cancel(void *d, struct zwlr_output_configuration_v1 *c) { (void)d; (void)c; applied = 2; }
static const struct zwlr_output_configuration_v1_listener cfg_listener = { cfg_ok, cfg_fail, cfg_cancel };

static int set_vout_mode(struct wl_display *d, const char *name, int w, int h)
{
    for (int tries = 0; tries < 10; tries++) {
        while (heads.changed) if (wl_display_dispatch(d) < 0) return -1;
        struct wl_head *target = heads.first;
        while (target && strcmp(target->name, name)) target = target->next;
        if (!target) return -1;
        struct zwlr_output_configuration_v1 *c = zwlr_output_manager_v1_create_configuration(heads.manager, heads.serial);
        zwlr_output_configuration_v1_add_listener(c, &cfg_listener, NULL);
        for (struct wl_head *hd = heads.first; hd; hd = hd->next) {
            if (!hd->enabled) { zwlr_output_configuration_v1_disable_head(c, hd->head); continue; }
            struct zwlr_output_configuration_head_v1 *ch = zwlr_output_configuration_v1_enable_head(c, hd->head);
            if (hd == target) {
                zwlr_output_configuration_head_v1_set_custom_mode(ch, w, h, 60000);
                zwlr_output_configuration_head_v1_set_scale(ch, wl_fixed_from_int(1));
            }
        }
        applied = 0;
        zwlr_output_configuration_v1_apply(c);
        while (!applied && wl_display_roundtrip(d) >= 0) {}
        zwlr_output_configuration_v1_destroy(c);
        if (applied != 2) return applied == 1 ? 0 : -1;
        wl_display_roundtrip(d);
    }
    return -1;
}

static int recv_msg(int fd, char *buf, size_t size, int timeout_ms)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };
    int r = poll(&p, 1, timeout_ms);
    if (r <= 0) return r;
    ssize_t n = recv(fd, buf, size - 1, MSG_DONTWAIT);
    if (n <= 0) return -1;
    buf[n] = '\0';
    return 1;
}

static int near(double got, double want) { return fabs(got - want) < 1.5; }

int main(int argc, char **argv)
{
    const char *name = argc > 1 ? argv[1] : "EXTD-lock";
    char path[108], buf[128];
    const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 5000 };
    int hold = base_runtime_socket("locachy-control.sock", path, sizeof path) < 0 ? -1 :
               base_unix_connect(path, SOCK_SEQPACKET, &deadline);
    int len = snprintf(buf, sizeof buf, "virtual-add %s only", name);
    ssize_t n = hold < 0 ? -1 : base_packet_exchange(hold, buf, (size_t)len, -1, buf, sizeof buf - 1, NULL, &deadline, 0);
    buf[n > 0 ? n : 0] = '\0';
    if (strncmp(buf, "ok ", 3)) return fail(n > 0 ? buf : "virtual-add failed");

    struct wl_display *d = wl_display_connect(NULL);
    if (!d) return fail("cannot connect to Wayland");
    wl_registry_add_listener(wl_display_get_registry(d), &reg_listener, NULL);
    for (int i = 0; i < 3; i++) if (wl_display_roundtrip(d) < 0) return fail("roundtrip failed");
    struct wl_output *out = NULL;
    for (size_t i = 0; i < noutputs; i++) if (!strcmp(outputs[i].snapshot.name, name)) out = outputs[i].snapshot.output;
    if (!out || !compositor || !shm || !seat || !wm_base || !constraints || !rel_mgr || !vp_mgr || !heads.manager)
        return fail("missing Wayland globals");
    if (set_vout_mode(d, name, 800, 600) < 0) return fail("cannot configure virtual output");

    struct zwlr_virtual_pointer_v1 *vp = zwlr_virtual_pointer_manager_v1_create_virtual_pointer_with_output(vp_mgr, seat, out);
    if (!vp) return fail("cannot create virtual pointer");
    wl_display_roundtrip(d);
    if (!pointer) return fail("no wl_pointer capability");
    rel_pointer = zwp_relative_pointer_manager_v1_get_relative_pointer(rel_mgr, pointer);
    zwp_relative_pointer_v1_add_listener(rel_pointer, &rel_listener, NULL);

    buffer = wl_shm_alloc_buffer(shm, 800, 600, WL_SHM_FORMAT_XRGB8888, "test-pointer-lock", 0, NULL);
    surface = wl_compositor_create_surface(compositor);
    xdg_surf = xdg_wm_base_get_xdg_surface(wm_base, surface);
    xdg_surface_add_listener(xdg_surf, &xdg_surf_listener, NULL);
    toplevel = xdg_surface_get_toplevel(xdg_surf);
    xdg_toplevel_add_listener(toplevel, &tl_listener, NULL);
    xdg_toplevel_set_fullscreen(toplevel, out);
    wl_surface_commit(surface);
    for (int i = 0; i < 10 && !configured; i++) wl_display_roundtrip(d);
    if (!configured) return fail("toplevel did not configure");

    /* Move the virtual pointer onto the fullscreen surface. */
    zwlr_virtual_pointer_v1_motion_absolute(vp, 1, 400, 300, 800, 600);
    zwlr_virtual_pointer_v1_frame(vp);
    wl_display_roundtrip(d);
    if (!entered) return fail("pointer did not enter fullscreen surface");

    /* Lock the pointer BEFORE subscribing to "watch pointer": legacy holders must stay quiet. */
    struct zwp_locked_pointer_v1 *lp = zwp_pointer_constraints_v1_lock_pointer(
        constraints, surface, pointer, NULL, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
    zwp_locked_pointer_v1_add_listener(lp, &lock_listener, NULL);
    wl_display_roundtrip(d);
    if (locked_ev != 1) return fail("pointer lock did not activate");
    if (recv_msg(hold, buf, sizeof buf, 100) != 0)
        return fail("unsubscribed holder received an unexpected packet");

    /* Subscribe after lock is already active: must immediately get "pointer locked". */
    if (base_packet_send(hold, "watch pointer", sizeof "watch pointer" - 1, NULL, 0, 0) < 0)
        return fail("cannot send watch pointer");
    if (recv_msg(hold, buf, sizeof buf, 2000) != 1 || strcmp(buf, "pointer locked"))
        return fail("subscribed holder did not get initial 'pointer locked'");

    /* Absolute virtual pointer moves while locked: first sample sets anchor (0 delta), next two deliver exact deltas. */
    rel_count = 0;
    zwlr_virtual_pointer_v1_motion_absolute(vp, 2, 100, 120, 800, 600); /* anchor at (100, 120) — must not jump */
    zwlr_virtual_pointer_v1_frame(vp);
    zwlr_virtual_pointer_v1_motion_absolute(vp, 3, 125, 110, 800, 600); /* delta (+25, -10) */
    zwlr_virtual_pointer_v1_frame(vp);
    zwlr_virtual_pointer_v1_motion_absolute(vp, 4, 115, 140, 800, 600); /* delta (-10, +30) */
    zwlr_virtual_pointer_v1_frame(vp);
    /* Native relative motion while locked keeps flowing too. */
    zwlr_virtual_pointer_v1_motion(vp, 5, wl_fixed_from_int(7), wl_fixed_from_int(-4));
    zwlr_virtual_pointer_v1_frame(vp);
    wl_display_roundtrip(d);

    if (rel_count != 3 ||
        !near(rel_dx[0], 25) || !near(rel_dy[0], -10) ||
        !near(rel_dx[1], -10) || !near(rel_dy[1], 30) ||
        !near(rel_dx[2], 7) || !near(rel_dy[2], -4)) {
        fprintf(stderr, "rel_count=%d [(%.1f,%.1f),(%.1f,%.1f),(%.1f,%.1f)]\n",
                rel_count, rel_dx[0], rel_dy[0], rel_dx[1], rel_dy[1], rel_dx[2], rel_dy[2]);
        return fail("locked virtual pointer absolute fallback or relative deltas mismatched");
    }

    /* Releasing the lock must notify the subscribed holder with "pointer unlocked". */
    zwp_locked_pointer_v1_destroy(lp);
    wl_display_roundtrip(d);
    if (recv_msg(hold, buf, sizeof buf, 2000) != 1 || strcmp(buf, "pointer unlocked"))
        return fail("subscribed holder did not get 'pointer unlocked'");

    /* Re-locking while already subscribed must notify "pointer locked" again. */
    lp = zwp_pointer_constraints_v1_lock_pointer(
        constraints, surface, pointer, NULL, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT);
    zwp_locked_pointer_v1_add_listener(lp, &lock_listener, NULL);
    wl_display_roundtrip(d);
    if (recv_msg(hold, buf, sizeof buf, 2000) != 1 || strcmp(buf, "pointer locked"))
        return fail("re-lock did not notify 'pointer locked'");

    zwp_locked_pointer_v1_destroy(lp);
    wl_display_roundtrip(d);
    if (recv_msg(hold, buf, sizeof buf, 2000) != 1 || strcmp(buf, "pointer unlocked"))
        return fail("second unlock did not notify 'pointer unlocked'");

    zwlr_virtual_pointer_v1_destroy(vp);
    zwp_relative_pointer_v1_destroy(rel_pointer);
    wl_display_disconnect(d);
    close(hold);
    puts("PASS labwc virtual output pointer lock notifies subscribed holder and turns locked absolute motion into deltas");
    return 0;
}
