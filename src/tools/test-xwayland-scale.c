/*
 * Wayland & X11 probe for test-xwayland-scale.sh.
 *
 * Wayland subcommands (on WAYLAND_DISPLAY):
 *   layout NAME W H SCALE X Y [NAME2 W2 H2 SCALE2 X2 Y2 ...]
 *       configure headless outputs via zwlr_output_manager_v1
 *   stripes X0 Y0 W H
 *       capture the first output via wlr-screencopy and inspect a horizontal
 *       scanline for pure black/white vs blurred gray pixels
 *   drag X1 Y1 X2 Y2 LW LH
 *       press BTN_LEFT at logical (X1, Y1) and drag to (X2, Y2) over layout LW x LH
 *
 * X11 subcommands (on DISPLAY):
 *   info
 *       print RandR CRTC rects, RESOURCE_MANAGER, and _XSETTINGS_S0 settings
 *   setrm TEXT
 *       set root RESOURCE_MANAGER property (to verify unrelated keys survive)
 *   window X Y W H [popup]
 *       map an undecorated managed window with 1-px vertical black/white stripes
 *       (and optional override-redirect popup) and log ConfigureNotify,
 *       ButtonPress, and MotionNotify coordinates
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xcb/randr.h>
#include <xcb/xcb.h>

#include "wlr-output-management-unstable-v1-client-protocol.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"

/* ---- Wayland output management, screencopy & virtual pointer ---- */

struct out_head {
    struct zwlr_output_head_v1 *head;
    char name[64];
    int enabled;
};

static struct zwlr_output_manager_v1 *om;
static struct out_head heads[8];
static int nheads;
static uint32_t om_serial;
static int cfg_res;
static struct zwlr_screencopy_manager_v1 *sc_mgr;
static struct wl_shm *shm;
static struct wl_output *wl_out;
static struct wl_seat *wl_seat_obj;
static struct zwlr_virtual_pointer_manager_v1 *vp_mgr;

static void mode_size(void *d, struct zwlr_output_mode_v1 *m, int32_t w, int32_t h) { (void)d; (void)m; (void)w; (void)h; }
static void mode_refresh(void *d, struct zwlr_output_mode_v1 *m, int32_t r) { (void)d; (void)m; (void)r; }
static void mode_pref(void *d, struct zwlr_output_mode_v1 *m) { (void)d; (void)m; }
static void mode_fin(void *d, struct zwlr_output_mode_v1 *m) { (void)d; (void)m; }
static const struct zwlr_output_mode_v1_listener mode_l = { mode_size, mode_refresh, mode_pref, mode_fin };

static void head_name(void *d, struct zwlr_output_head_v1 *h, const char *n)
{
    (void)h;
    struct out_head *o = d;
    snprintf(o->name, sizeof o->name, "%s", n);
}
static void head_desc(void *d, struct zwlr_output_head_v1 *h, const char *s) { (void)d; (void)h; (void)s; }
static void head_phys(void *d, struct zwlr_output_head_v1 *h, int32_t w, int32_t hh) { (void)d; (void)h; (void)w; (void)hh; }
static void head_mode(void *d, struct zwlr_output_head_v1 *h, struct zwlr_output_mode_v1 *m) { (void)d; (void)h; zwlr_output_mode_v1_add_listener(m, &mode_l, NULL); }
static void head_en(void *d, struct zwlr_output_head_v1 *h, int32_t e) { (void)h; ((struct out_head *)d)->enabled = e; }
static void head_cur(void *d, struct zwlr_output_head_v1 *h, struct zwlr_output_mode_v1 *m) { (void)d; (void)h; (void)m; }
static void head_pos(void *d, struct zwlr_output_head_v1 *h, int32_t x, int32_t y) { (void)d; (void)h; (void)x; (void)y; }
static void head_tr(void *d, struct zwlr_output_head_v1 *h, int32_t t) { (void)d; (void)h; (void)t; }
static void head_sc(void *d, struct zwlr_output_head_v1 *h, wl_fixed_t s) { (void)d; (void)h; (void)s; }
static void head_fin(void *d, struct zwlr_output_head_v1 *h) { (void)d; (void)h; }
static void head_make(void *d, struct zwlr_output_head_v1 *h, const char *s) { (void)d; (void)h; (void)s; }
static void head_model(void *d, struct zwlr_output_head_v1 *h, const char *s) { (void)d; (void)h; (void)s; }
static void head_ser(void *d, struct zwlr_output_head_v1 *h, const char *s) { (void)d; (void)h; (void)s; }
static void head_as(void *d, struct zwlr_output_head_v1 *h, uint32_t s) { (void)d; (void)h; (void)s; }
static const struct zwlr_output_head_v1_listener head_l = {
    head_name, head_desc, head_phys, head_mode, head_en, head_cur, head_pos,
    head_tr, head_sc, head_fin, head_make, head_model, head_ser, head_as
};

static void om_head(void *d, struct zwlr_output_manager_v1 *m, struct zwlr_output_head_v1 *h)
{
    (void)d;
    (void)m;
    if (nheads < (int)(sizeof heads / sizeof *heads)) {
        struct out_head *o = &heads[nheads++];
        o->head = h;
        zwlr_output_head_v1_add_listener(h, &head_l, o);
    }
}
static void om_done(void *d, struct zwlr_output_manager_v1 *m, uint32_t s) { (void)d; (void)m; om_serial = s; }
static void om_fin(void *d, struct zwlr_output_manager_v1 *m) { (void)d; (void)m; }
static const struct zwlr_output_manager_v1_listener om_l = { om_head, om_done, om_fin };

static void cfg_ok(void *d, struct zwlr_output_configuration_v1 *c) { (void)d; (void)c; cfg_res = 1; }
static void cfg_fail(void *d, struct zwlr_output_configuration_v1 *c) { (void)d; (void)c; cfg_res = -1; }
static void cfg_canc(void *d, struct zwlr_output_configuration_v1 *c) { (void)d; (void)c; cfg_res = -2; }
static const struct zwlr_output_configuration_v1_listener cfg_l = { cfg_ok, cfg_fail, cfg_canc };

static uint32_t sc_w, sc_h, sc_stride;
static int sc_ready, sc_failed;
static void *sc_mem;
static size_t sc_size;
static struct wl_buffer *sc_buf;

static void sc_buffer(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t fmt, uint32_t w, uint32_t h, uint32_t stride)
{
    (void)d;
    if (sc_buf) return;
    sc_w = w;
    sc_h = h;
    sc_stride = stride;
    sc_size = (size_t)stride * h;
    int fd = memfd_create("sc", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, (off_t)sc_size) < 0) { sc_failed = 1; return; }
    sc_mem = mmap(NULL, sc_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)sc_size);
    sc_buf = wl_shm_pool_create_buffer(pool, 0, (int32_t)w, (int32_t)h, (int32_t)stride, fmt);
    wl_shm_pool_destroy(pool);
    close(fd);
    zwlr_screencopy_frame_v1_copy(f, sc_buf);
}
static void sc_flags(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t fl) { (void)d; (void)f; (void)fl; }
static void sc_ready_cb(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t sh, uint32_t sl, uint32_t ns) { (void)d; (void)f; (void)sh; (void)sl; (void)ns; sc_ready = 1; }
static void sc_fail_cb(void *d, struct zwlr_screencopy_frame_v1 *f) { (void)d; (void)f; sc_failed = 1; }
static void sc_dmabuf(void *d, struct zwlr_screencopy_frame_v1 *f, uint32_t a, uint32_t b, uint32_t c) { (void)d; (void)f; (void)a; (void)b; (void)c; }
static void sc_bufdone(void *d, struct zwlr_screencopy_frame_v1 *f) { (void)d; (void)f; }
static const struct zwlr_screencopy_frame_v1_listener sc_l = { sc_buffer, sc_flags, sc_ready_cb, sc_fail_cb, NULL, sc_dmabuf, sc_bufdone };

static void reg_global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
    (void)d;
    if (!strcmp(iface, zwlr_output_manager_v1_interface.name)) {
        om = wl_registry_bind(r, name, &zwlr_output_manager_v1_interface, ver < 4 ? ver : 4);
        zwlr_output_manager_v1_add_listener(om, &om_l, NULL);
    } else if (!strcmp(iface, zwlr_screencopy_manager_v1_interface.name)) {
        sc_mgr = wl_registry_bind(r, name, &zwlr_screencopy_manager_v1_interface, ver < 3 ? ver : 3);
    } else if (!strcmp(iface, wl_shm_interface.name)) {
        shm = wl_registry_bind(r, name, &wl_shm_interface, 1);
    } else if (!strcmp(iface, wl_output_interface.name) && !wl_out) {
        wl_out = wl_registry_bind(r, name, &wl_output_interface, ver < 4 ? ver : 4);
    } else if (!strcmp(iface, wl_seat_interface.name) && !wl_seat_obj) {
        wl_seat_obj = wl_registry_bind(r, name, &wl_seat_interface, 1);
    } else if (!strcmp(iface, zwlr_virtual_pointer_manager_v1_interface.name)) {
        vp_mgr = wl_registry_bind(r, name, &zwlr_virtual_pointer_manager_v1_interface, 1);
    }
}
static void reg_rem(void *d, struct wl_registry *r, uint32_t name) { (void)d; (void)r; (void)name; }
static const struct wl_registry_listener reg_l = { reg_global, reg_rem };

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static int run_wl(int argc, char **argv)
{
    struct wl_display *d = wl_display_connect(NULL);
    if (!d) { fprintf(stderr, "wl connect failed\n"); return 1; }
    struct wl_registry *r = wl_display_get_registry(d);
    wl_registry_add_listener(r, &reg_l, NULL);
    wl_display_roundtrip(d);
    wl_display_roundtrip(d);

    if (!strcmp(argv[1], "layout")) {
        if (!om || argc < 8 || (argc - 2) % 6 != 0) return 2;
        struct zwlr_output_configuration_v1 *cfg = zwlr_output_manager_v1_create_configuration(om, om_serial);
        zwlr_output_configuration_v1_add_listener(cfg, &cfg_l, NULL);
        int used[8] = { 0 };
        for (int a = 2; a < argc; a += 6) {
            const char *want = argv[a];
            int w = atoi(argv[a + 1]), h = atoi(argv[a + 2]);
            double s = atof(argv[a + 3]);
            int x = atoi(argv[a + 4]), y = atoi(argv[a + 5]);
            int idx = -1;
            for (int i = 0; i < nheads; i++) {
                if (!strcmp(heads[i].name, want) || (!strcmp(want, "*") && !used[i])) { idx = i; break; }
            }
            if (idx < 0) { fprintf(stderr, "head %s not found\n", want); return 1; }
            used[idx] = 1;
            struct zwlr_output_configuration_head_v1 *ch = zwlr_output_configuration_v1_enable_head(cfg, heads[idx].head);
            zwlr_output_configuration_head_v1_set_custom_mode(ch, w, h, 60000);
            zwlr_output_configuration_head_v1_set_scale(ch, wl_fixed_from_double(s));
            zwlr_output_configuration_head_v1_set_position(ch, x, y);
        }
        for (int i = 0; i < nheads; i++) {
            if (!used[i]) zwlr_output_configuration_v1_disable_head(cfg, heads[i].head);
        }
        zwlr_output_configuration_v1_apply(cfg);
        while (!cfg_res && wl_display_dispatch(d) >= 0) { }
        printf("LAYOUT_RESULT=%d\n", cfg_res);
        wl_display_disconnect(d);
        return cfg_res == 1 ? 0 : 1;
    }

    if (!strcmp(argv[1], "stripes") && argc >= 6) {
        int x0 = atoi(argv[2]), y0 = atoi(argv[3]), cw = atoi(argv[4]), ch = atoi(argv[5]);
        if (!sc_mgr || !wl_out || !shm) { fprintf(stderr, "missing screencopy/output/shm\n"); return 1; }
        struct zwlr_screencopy_frame_v1 *f = zwlr_screencopy_manager_v1_capture_output(sc_mgr, 0, wl_out);
        zwlr_screencopy_frame_v1_add_listener(f, &sc_l, NULL);
        while (!sc_ready && !sc_failed && wl_display_dispatch(d) >= 0) { }
        if (!sc_ready) { fprintf(stderr, "screencopy failed\n"); return 1; }
        int pure_b = 0, pure_w = 0, gray = 0, transitions = 0;
        int y = y0 + ch / 2;
        if (y < 0 || (uint32_t)y >= sc_h) return 1;
        const uint8_t *row = (const uint8_t *)sc_mem + (size_t)y * sc_stride;
        int prev = -1;
        int start = x0 + 10, end = x0 + cw - 10;
        if (start < 0) start = 0;
        if ((uint32_t)end > sc_w) end = (int)sc_w;
        for (int x = start; x < end; x++) {
            int g = row[x * 4 + 1];
            if (g <= 5) { pure_b++; if (prev == 1) transitions++; prev = 0; }
            else if (g >= 250) { pure_w++; if (prev == 0) transitions++; prev = 1; }
            else { gray++; prev = -1; }
        }
        printf("CAP=%ux%u black=%d white=%d gray=%d transitions=%d\n",
            sc_w, sc_h, pure_b, pure_w, gray, transitions);
        wl_display_disconnect(d);
        return 0;
    }

    if (!strcmp(argv[1], "drag") && argc >= 8) {
        uint32_t x1 = (uint32_t)atoi(argv[2]), y1 = (uint32_t)atoi(argv[3]);
        uint32_t x2 = (uint32_t)atoi(argv[4]), y2 = (uint32_t)atoi(argv[5]);
        uint32_t lw = (uint32_t)atoi(argv[6]), lh = (uint32_t)atoi(argv[7]);
        if (!vp_mgr || !wl_seat_obj) { fprintf(stderr, "missing virtual pointer\n"); return 1; }
        struct zwlr_virtual_pointer_v1 *p = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(vp_mgr, wl_seat_obj);
        wl_display_roundtrip(d);
        usleep(100000);
        zwlr_virtual_pointer_v1_motion_absolute(p, now_ms(), x1, y1, lw, lh);
        zwlr_virtual_pointer_v1_frame(p);
        wl_display_roundtrip(d);
        usleep(50000);
        zwlr_virtual_pointer_v1_button(p, now_ms(), BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
        zwlr_virtual_pointer_v1_frame(p);
        wl_display_roundtrip(d);
        usleep(50000);
        zwlr_virtual_pointer_v1_motion_absolute(p, now_ms(), x2, y2, lw, lh);
        zwlr_virtual_pointer_v1_frame(p);
        wl_display_roundtrip(d);
        usleep(50000);
        zwlr_virtual_pointer_v1_button(p, now_ms(), BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
        zwlr_virtual_pointer_v1_frame(p);
        wl_display_roundtrip(d);
        zwlr_virtual_pointer_v1_destroy(p);
        wl_display_disconnect(d);
        return 0;
    }

    wl_display_disconnect(d);
    return 2;
}

/* ---- X11 probe ---- */

static xcb_atom_t intern(xcb_connection_t *c, const char *s)
{
    xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, (uint16_t)strlen(s), s), NULL);
    xcb_atom_t a = r ? r->atom : XCB_ATOM_NONE;
    free(r);
    return a;
}

static void dump_x11_info(xcb_connection_t *c, xcb_screen_t *s)
{
    printf("ROOT=%ux%u RANDR=", s->width_in_pixels, s->height_in_pixels);
    xcb_randr_get_screen_resources_current_reply_t *rr =
        xcb_randr_get_screen_resources_current_reply(c,
            xcb_randr_get_screen_resources_current(c, s->root), NULL);
    int printed = 0;
    if (rr) {
        int n = xcb_randr_get_screen_resources_current_crtcs_length(rr);
        xcb_randr_crtc_t *crtcs = xcb_randr_get_screen_resources_current_crtcs(rr);
        for (int i = 0; i < n; i++) {
            xcb_randr_get_crtc_info_reply_t *ci =
                xcb_randr_get_crtc_info_reply(c, xcb_randr_get_crtc_info(c, crtcs[i], 0), NULL);
            if (ci && ci->width > 0) {
                printf("%s%ux%u+%d+%d", printed++ ? "," : "", ci->width, ci->height, ci->x, ci->y);
            }
            free(ci);
        }
        free(rr);
    }
    if (!printed) printf("none");
    printf("\n");

    xcb_atom_t rm = intern(c, "RESOURCE_MANAGER");
    xcb_get_property_reply_t *rmr = xcb_get_property_reply(c,
        xcb_get_property(c, 0, s->root, rm, XCB_ATOM_STRING, 0, 4096), NULL);
    if (rmr && xcb_get_property_value_length(rmr) > 0) {
        const char *v = xcb_get_property_value(rmr);
        int len = xcb_get_property_value_length(rmr);
        printf("RM=");
        for (int i = 0; i < len; i++) putchar(v[i] == '\n' ? ';' : v[i]);
        printf("\n");
    } else {
        printf("RM=\n");
    }
    free(rmr);

    xcb_atom_t xs0 = intern(c, "_XSETTINGS_S0");
    xcb_atom_t xss = intern(c, "_XSETTINGS_SETTINGS");
    xcb_get_selection_owner_reply_t *owr = xcb_get_selection_owner_reply(c, xcb_get_selection_owner(c, xs0), NULL);
    if (owr && owr->owner != XCB_NONE) {
        xcb_get_property_reply_t *xr = xcb_get_property_reply(c,
            xcb_get_property(c, 0, owr->owner, xss, xss, 0, 4096), NULL);
        if (xr && xcb_get_property_value_length(xr) >= 12) {
            const uint8_t *b = xcb_get_property_value(xr);
            size_t len = (size_t)xcb_get_property_value_length(xr);
            uint32_t serial, cnt;
            memcpy(&serial, b + 4, 4);
            memcpy(&cnt, b + 8, 4);
            printf("XSETTINGS serial=%u count=%u", serial, cnt);
            size_t off = 12;
            for (uint32_t i = 0; i < cnt && off + 4 <= len; i++) {
                uint8_t type = b[off];
                uint16_t nlen;
                memcpy(&nlen, b + off + 2, 2);
                size_t pad = (nlen + 3u) & ~3u;
                if (type == 0 && off + 4 + pad + 8 <= len) {
                    int32_t val;
                    memcpy(&val, b + off + 4 + pad + 4, 4);
                    printf(" %.*s=%d", nlen, (const char *)(b + off + 4), val);
                    off += 4 + pad + 8;
                } else break;
            }
            printf("\n");
        }
        free(xr);
    } else {
        printf("XSETTINGS=none\n");
    }
    free(owr);
    fflush(stdout);
}

static int run_x11(int argc, char **argv)
{
    xcb_connection_t *c = xcb_connect(NULL, NULL);
    if (xcb_connection_has_error(c)) { fprintf(stderr, "x11 connect failed\n"); return 1; }
    xcb_screen_t *s = xcb_setup_roots_iterator(xcb_get_setup(c)).data;

    if (!strcmp(argv[1], "info")) {
        dump_x11_info(c, s);
        xcb_disconnect(c);
        return 0;
    }

    if (!strcmp(argv[1], "setrm") && argc >= 3) {
        xcb_atom_t rm = intern(c, "RESOURCE_MANAGER");
        xcb_change_property(c, XCB_PROP_MODE_REPLACE, s->root, rm, XCB_ATOM_STRING, 8,
            (uint32_t)strlen(argv[2]), argv[2]);
        xcb_flush(c);
        free(xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL));
        xcb_disconnect(c);
        return 0;
    }

    if (!strcmp(argv[1], "window") && argc >= 6) {
        int wx = atoi(argv[2]), wy = atoi(argv[3]), ww = atoi(argv[4]), wh = atoi(argv[5]);
        xcb_window_t w = xcb_generate_id(c);
        uint32_t vals[2] = {
            0x000000,
            XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_STRUCTURE_NOTIFY |
            XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_MOTION
        };
        xcb_create_window(c, XCB_COPY_FROM_PARENT, w, s->root, (int16_t)wx, (int16_t)wy,
            (uint16_t)ww, (uint16_t)wh, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, s->root_visual,
            XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, vals);

        uint32_t mhints[5] = { 2, 0, 0, 0, 0 };
        xcb_change_property(c, XCB_PROP_MODE_REPLACE, w, intern(c, "_MOTIF_WM_HINTS"),
            intern(c, "_MOTIF_WM_HINTS"), 32, 5, mhints);
        uint32_t shints[18] = { 0 };
        shints[0] = (1u << 0) | (1u << 2);
        xcb_change_property(c, XCB_PROP_MODE_REPLACE, w, XCB_ATOM_WM_NORMAL_HINTS,
            XCB_ATOM_WM_SIZE_HINTS, 32, 18, shints);

        xcb_gcontext_t gc_w = xcb_generate_id(c), gc_b = xcb_generate_id(c);
        uint32_t fgw = 0xffffff, fgb = 0x000000;
        xcb_create_gc(c, gc_w, w, XCB_GC_FOREGROUND, &fgw);
        xcb_create_gc(c, gc_b, w, XCB_GC_FOREGROUND, &fgb);

        xcb_window_t pop = XCB_NONE;
        if (argc > 6 && !strcmp(argv[6], "popup")) {
            pop = xcb_generate_id(c);
            uint32_t pvals[3] = { 0x00ff00, 1, XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_BUTTON_PRESS };
            xcb_create_window(c, XCB_COPY_FROM_PARENT, pop, s->root,
                (int16_t)(wx + 300), (int16_t)(wy + 150), 150, 90, 0,
                XCB_WINDOW_CLASS_INPUT_OUTPUT, s->root_visual,
                XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, pvals);
        }

        dump_x11_info(c, s);
        xcb_map_window(c, w);
        if (pop != XCB_NONE) xcb_map_window(c, pop);
        xcb_flush(c);

        int fd = xcb_get_file_descriptor(c);
        for (int iter = 0; iter < 600; iter++) {
            xcb_generic_event_t *ev;
            while ((ev = xcb_poll_for_event(c)) != NULL) {
                uint8_t t = ev->response_type & 0x7f;
                if (t == XCB_EXPOSE) {
                    xcb_expose_event_t *ex = (xcb_expose_event_t *)ev;
                    if (ex->window == w && ex->count == 0) {
                        for (int x = 0; x < ww; x++) {
                            xcb_rectangle_t r = { (int16_t)x, 0, 1, (uint16_t)wh };
                            xcb_poly_fill_rectangle(c, w, (x & 1) ? gc_w : gc_b, 1, &r);
                        }
                        xcb_flush(c);
                        free(xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL));
                        printf("DRAWN %dx%d\n", ww, wh);
                        fflush(stdout);
                    }
                } else if (t == XCB_CONFIGURE_NOTIFY) {
                    xcb_configure_notify_event_t *cn = (xcb_configure_notify_event_t *)ev;
                    if (cn->window == w) {
                        ww = cn->width;
                        wh = cn->height;
                        printf("CONFIG pos=%d,%d size=%ux%u\n", cn->x, cn->y, cn->width, cn->height);
                        fflush(stdout);
                    }
                } else if (t == XCB_BUTTON_PRESS) {
                    xcb_button_press_event_t *bp = (xcb_button_press_event_t *)ev;
                    printf("CLICK win=%s event=%d,%d root=%d,%d\n",
                        bp->event == pop ? "popup" : "main",
                        bp->event_x, bp->event_y, bp->root_x, bp->root_y);
                    fflush(stdout);
                } else if (t == XCB_MOTION_NOTIFY) {
                    xcb_motion_notify_event_t *mn = (xcb_motion_notify_event_t *)ev;
                    if (mn->event == w) {
                        printf("MOTION event=%d,%d root=%d,%d\n",
                            mn->event_x, mn->event_y, mn->root_x, mn->root_y);
                        fflush(stdout);
                    }
                }
                free(ev);
            }
            if (xcb_connection_has_error(c)) break;
            struct pollfd p = { .fd = fd, .events = POLLIN };
            poll(&p, 1, 50);
        }
        xcb_disconnect(c);
        return 0;
    }

    xcb_disconnect(c);
    return 2;
}

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    if (!strcmp(argv[1], "layout") || !strcmp(argv[1], "stripes") || !strcmp(argv[1], "drag"))
        return run_wl(argc, argv);
    return run_x11(argc, argv);
}
