/* A program as the base's programs are, opened as a window of a headless
 * labwc (LOCACHY_BACKEND=wayland): one line on stdout for each thing it
 * gets, for test-window-backend.sh. Its whole canvas is one colour and it
 * draws the top bar as programs do, so a screenshot finds the window and
 * shows whether the bar is there. k: answer the next closes with
 * key_close_kept(); u: no longer; q: end. */
#include <stdio.h>

#include "base.h"
#ifdef CONFIG_WAYLAND
#include "include/wayland-backend.h"
#endif

#if defined(WINDOW_CURSOR_UNIT)
#include <assert.h>
#include <limits.h>
#include <sys/socket.h>
#include "wl-capture.h"
#include "wl-output.h"
#include "../base/wl-client.c"

static void test_shm_pool(void)
{
    /* A real client proxy and memfds; releases delivered explicitly in fixture order. */
    int wire[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, wire) == 0);
    struct wl_display *display = wl_display_connect_to_fd(wire[0]);
    assert(display);
    struct wl_registry *registry = wl_display_get_registry(display);
    struct wl_shm *shm = wl_registry_bind(registry, 1, &wl_shm_interface, 1);
    assert(shm);
    struct wl_shm_buf pair[2] = {0}, *slot;
    assert(shm_pool_acquire(shm, pair, 2, 9, 7, WL_SHM_FORMAT_XRGB8888, "pool-test", &slot) == 0);
    assert(slot == &pair[0] && slot->w == 9 && slot->h == 7);
    slot->busy = 1;
    assert(shm_pool_acquire(shm, pair, 2, 9, 7, WL_SHM_FORMAT_XRGB8888, "pool-test", &slot) == 0);
    assert(slot == &pair[1]);
    slot->px[0] = 0x123456;
    slot->busy = 1;
    assert(shm_pool_acquire(shm, pair, 2, 7, 9, WL_SHM_FORMAT_ARGB8888, "pool-test", &slot) == 1 && !slot);
    shm_buf_release(&pair[0], pair[0].buf);
    assert(shm_pool_acquire(shm, pair, 2, 7, 9, WL_SHM_FORMAT_ARGB8888, "pool-test", &slot) == 0);
    assert(slot == &pair[0] && slot->w == 7 && slot->h == 9 && slot->format == WL_SHM_FORMAT_ARGB8888);
    assert(pair[1].busy && pair[1].px[0] == 0x123456);
    shm_buf_release(&pair[1], pair[1].buf);
    assert(shm_pool_acquire(shm, pair, 2, 9, 7, WL_SHM_FORMAT_XRGB8888, "pool-test", &slot) == 0);
    assert(slot == &pair[1] && slot->px[0] == 0x123456);
    puts("PASS SHM pool: held resize leaves busy slots intact and prefers a matching free slot");

    struct wl_compositor *compositor = wl_registry_bind(registry, 2, &wl_compositor_interface, 4);
    assert(compositor);
    struct wl_surface *surface = wl_compositor_create_surface(compositor);
    assert(surface);
    struct wl_callback *pending = NULL;
    struct wl_shm_frame_pace pace = { .pending = &pending };
    struct wl_shm_frame_spec spec = {
        .shm = shm, .surface = surface, .pool = pair, .pool_count = 2, .logical_w = 9, .logical_h = 7,
        .w = 9, .h = 7, .format = WL_SHM_FORMAT_XRGB8888, .flags = WL_SHM_FRAME_THROTTLE, .label = "frame-test",
    };
    struct wl_shm_frame frame, next;
    assert(wl_shm_frame_begin(&frame, &spec, &pace) == 0);
    assert(frame.slot == &pair[1] && frame.slot->reserved && !frame.slot->busy && frame.px[0] == 0x123456);
    assert(shm_pool_acquire(shm, pair, 2, 9, 7, WL_SHM_FORMAT_XRGB8888, "frame-test", &slot) == 0 && slot == &pair[0]);
    wl_shm_frame_end(&frame, NULL);
    assert(pending && pair[1].busy && !pair[1].reserved && !frame.px);
    spec.flags |= WL_SHM_FRAME_FALLBACK_ONESHOT;
    assert(wl_shm_frame_begin(&next, &spec, &pace) == 1 && !next.px); /* a pending frame still wins */
    shm_frame_done(&pace, pending, 0);
    assert(!pending && pair[1].busy);
    assert(wl_shm_frame_begin(&next, &spec, &pace) == 0 && next.slot == &pair[0]);
    wl_shm_frame_abort(&next);
    assert(!pair[0].reserved && !pair[0].busy && !pending);
    shm_buf_release(&pair[1], pair[1].buf);
    assert(!pair[1].busy);

    pair[0].busy = pair[1].busy = 1;
    spec.flags = WL_SHM_FRAME_FALLBACK_ONESHOT;
    assert(wl_shm_frame_begin(&frame, &spec, NULL) == 0 && frame.buffer && !frame.slot);
    wl_shm_frame_abort(&frame);
    assert(pair[0].busy && pair[1].busy && !pending);
    pair[0].busy = pair[1].busy = 0;
    puts("PASS a busy SHM pair falls back to a one-shot without releasing either pooled buffer");

    spec.pool = NULL;
    spec.pool_count = spec.flags = 0;
    spec.format = WL_SHM_FORMAT_ARGB8888;
    spec.w = 1;
    spec.h = 1;
    assert(wl_shm_frame_begin(&frame, &spec, NULL) == 0 && !frame.slot && frame.size == 4);
    struct wl_buffer *one_shot = frame.buffer;
    frame.px[0] = 0;
    wl_shm_frame_end(&frame, NULL);
    assert(!pending && !frame.buffer);
    buffer_destroy_on_release(NULL, one_shot);
    spec.logical_w = 0;
    assert(wl_shm_frame_begin(&frame, &spec, NULL) == -1 && !frame.buffer);
    puts("PASS SHM frames: reservation, pacing, release, abort, one-shot and invalid logical size");

    wl_surface_destroy(surface);
    wl_compositor_destroy(compositor);
    wl_shm_buf_free_pair(pair);
    wl_shm_destroy(shm);
    wl_registry_destroy(registry);
    wl_display_disconnect(display);
    close(wire[1]);
}

static void test_blit(void)
{
    uint32_t pixels[] = { 0x00FF0000u, 0x00FFFFFFu, 0x000000FFu };
    const struct wl_image src = { .px = pixels, .w = 3, .h = 1 };
    uint32_t out[10] = {0};
    struct wl_blit b = { .sx = 1, .sw = 2, .sh = 1, .dx = -1, .dw = 4, .dh = 2,
        .filter = WL_IMAGE_NEAREST, .alpha = 255, .flags = WL_BLIT_CLIP,
        .clip_x = 1, .clip_y = 0, .clip_w = 2, .clip_h = 1 };
    assert(wl_image_blit(&src, out, 4, 2, 5, &b) == 0);
    assert(out[0] == 0 && out[1] == pixels[2] && out[2] == pixels[2] && out[3] == 0 && out[4] == 0 && out[6] == 0);
    b.flags = 0;
    out[0] = out[1] = 0xFF000000u;
    b.alpha = 128;
    assert(wl_image_blit(&src, out, 4, 2, 5, &b) == 0);
    assert(out[0] == 0xFF808080u && out[1] == 0xFF000080u && out[5] == 0xFF808080u);
    b.alpha = 0;
    assert(wl_image_blit(&src, out, 4, 2, 5, &b) == 0 && out[0] == 0xFF808080u);

    b = (struct wl_blit){ .sx = 1, .sw = 2, .sh = 1, .dw = 3, .dh = 1, .filter = WL_IMAGE_BILINEAR, .alpha = 255 };
    assert(wl_image_blit(&src, out, 4, 2, 5, &b) == 0);
    assert(out[0] == 0xFFFFFFFFu && out[1] == 0xFF7F7FFFu && out[2] == 0xFF0000FFu);
    b.filter = WL_IMAGE_SAMPLED_BOX;
    b.dw = 1;
    assert(wl_image_blit(&src, out, 4, 2, 5, &b) == 0 && out[0] == 0xFF7F7FFFu);
    b.sw = 3;
    assert(wl_image_blit(&src, out, 4, 2, 5, &b) == -1);
    assert(wl_scale_pixels(3, 180) == 5 && wl_scale_pixels(1, 150) == 1 && wl_scale_pixels(INT_MAX, 240) == INT_MAX);
    puts("PASS image blit: cropped nearest with clip and stride, alpha fade, bilinear, sampled box and scale rounding");
}

static void test_capture_transform(void)
{
    /* Upright 3x2 reference image (each pixel distinct in R,G,B):
     *   (0,0)=A  (1,0)=B  (2,0)=C
     *   (0,1)=D  (1,1)=E  (2,1)=F
     * Drawn into a wl_shm buffer as a compositor draws an output of
     * wl_output.transform 0..3, wl_image_from_shm must recover the upright
     * 3x2 pixels A..F and swap dimensions for 90/270. */
    const uint32_t upright[6] = {
        0xFF102030u, 0xFF405060u, 0xFF708090u,
        0xFFA0B0C0u, 0xFFD0E0F0u, 0xFF112233u,
    };
    const int uw = 3, uh = 2;
    struct wl_image dst = { 0 };
    int resized = 0;
    for (uint32_t t = 0; t < 4; t++) {
        int swapped = (t & 1u) != 0;
        int bw = swapped ? uh : uw, bh = swapped ? uw : uh;
        int stride = bw + 2; /* padded stride in pixels */
        uint32_t buf[16];
        memset(buf, 0xCC, sizeof buf);
        for (int uy = 0; uy < uh; uy++) {
            for (int ux = 0; ux < uw; ux++) {
                /* Where wlroots' scene draws picture pixel (ux, uy) into the
                 * buffer of an output with transform t: wlr_box_transform by
                 * wlr_output_transform_invert(t): 90 and 270 swap). */
                int bx, by;
                switch (t) {
                case 1: bx = uy; by = uw - 1 - ux; break;
                case 2: bx = uw - 1 - ux; by = uh - 1 - uy; break;
                case 3: bx = uh - 1 - uy; by = ux; break;
                default: bx = ux; by = uy; break;
                }
                uint32_t p = upright[uy * uw + ux] & 0x00FFFFFFu;
                /* Exercise both XRGB8888 and XBGR8888 channel ordering. */
                if (t & 1u) p = (p & 0x0000FF00u) | ((p & 0xFFu) << 16) | ((p >> 16) & 0xFFu);
                buf[by * stride + bx] = p;
            }
        }
        uint32_t fmt = (t & 1u) ? WL_SHM_FORMAT_XBGR8888 : WL_SHM_FORMAT_XRGB8888;
        assert(wl_image_from_shm(buf, bw, bh, stride, fmt, t, &dst, &resized) == 0);
        assert(dst.w == uw && dst.h == uh);
        assert(resized == (t == 0)); /* size stays 3x2 after first allocation */
        for (int i = 0; i < 6; i++) assert(dst.px[i] == upright[i]);
    }
    /* Non-square buffer with transform 90 changes dst size (resized == 1). */
    const uint32_t wide[6] = { 0x00010203u, 0x00040506u, 0x00070809u, 0x000A0B0Cu, 0x000D0E0Fu, 0x00101112u };
    assert(wl_image_from_shm(wide, 3, 2, 3, WL_SHM_FORMAT_XRGB8888, WL_OUTPUT_TRANSFORM_90, &dst, &resized) == 0);
    assert(dst.w == 2 && dst.h == 3 && resized == 1);
    /* An output turned 90 shows the picture's top along the buffer's left
     * column: upright (0,0) is buffer (0,1), (1,0) is buffer (0,0). */
    assert(dst.px[0] == 0xFF0A0B0Cu && dst.px[1] == 0xFF010203u &&
           dst.px[2] == 0xFF0D0E0Fu && dst.px[3] == 0xFF040506u &&
           dst.px[4] == 0xFF101112u && dst.px[5] == 0xFF070809u);
    assert(wl_image_from_shm(wide, 3, 2, 3, WL_SHM_FORMAT_XRGB8888, WL_OUTPUT_TRANSFORM_FLIPPED, &dst, &resized) == -1 &&
           !dst.px && !dst.w);
    assert(wl_image_from_shm(NULL, 3, 2, 3, WL_SHM_FORMAT_XRGB8888, 0, &dst, &resized) == -1 && !dst.px && !dst.w);
    wl_image_free(&dst);
    puts("PASS capture transform: wl_image_from_shm recovers upright pixels for transforms 0..3 and XRGB/XBGR; a flipped one is refused");
}

int main(void)
{
    struct wl_cursor_image image = { .width = 37, .height = 51, .hotspot_x = 19, .hotspot_y = 22 };
    int x, y;
    assert(cursor_geometry(&image, 3, 24, 1, 1, &x, &y) == 1 && x == 12 && y == 10);
    assert(cursor_geometry(&image, 3, 24, 0, 1, &x, &y) == 1 && x == 19 && y == 22);
    image.width = 38;
    image.height = 50;
    assert(cursor_geometry(&image, 3, 24, 0, 1, &x, &y) == 2 && x == 9 && y == 11);
    puts("PASS cursor hotspot follows odd viewport dimensions and whole buffer scale");
    test_shm_pool();
    test_blit();
    test_capture_transform();
}
#elif defined(WINDOW_INPUT_UNIT)
#include <assert.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "file-io.h"
#include "../base/wayland-backend.c"

/* Each event as libwayland dispatches it to the backend: its opcode and
 * arguments in wayland.xml's order. The data and proxy are not looked at. */
static void keyboard_keymap(void *data, void *kb, uint32_t format, int32_t fd, uint32_t size)
{
    (void)data; (void)kb;
    keyboard_event(NULL, NULL, 0, NULL, (union wl_argument[]){ { .u = format }, { .h = fd }, { .u = size } });
}

static void keyboard_enter(void *data, void *kb, uint32_t serial, struct wl_object *surface, struct wl_array *keys)
{
    (void)data; (void)kb;
    keyboard_event(NULL, NULL, 1, NULL, (union wl_argument[]){ { .u = serial }, { .o = surface }, { .a = keys } });
}

static void keyboard_leave(void *data, void *kb, uint32_t serial, struct wl_object *surface)
{
    (void)data; (void)kb;
    keyboard_event(NULL, NULL, 2, NULL, (union wl_argument[]){ { .u = serial }, { .o = surface } });
}

static void keyboard_key(void *data, void *kb, uint32_t serial, uint32_t time, uint32_t code, uint32_t state)
{
    (void)data; (void)kb;
    keyboard_event(NULL, NULL, 3, NULL, (union wl_argument[]){ { .u = serial }, { .u = time }, { .u = code }, { .u = state } });
}

static void keyboard_modifiers(void *data, void *kb, uint32_t serial, uint32_t depressed, uint32_t latched,
                               uint32_t locked, uint32_t group)
{
    (void)data; (void)kb;
    keyboard_event(NULL, NULL, 4, NULL, (union wl_argument[]){ { .u = serial }, { .u = depressed }, { .u = latched },
                                                               { .u = locked }, { .u = group } });
}

static void pointer_enter(void *data, void *p, uint32_t serial, struct wl_object *surface, wl_fixed_t x, wl_fixed_t y)
{
    (void)data; (void)p;
    pointer_wire_event(NULL, NULL, 0, NULL, (union wl_argument[]){ { .u = serial }, { .o = surface }, { .f = x }, { .f = y } });
}

static void pointer_leave(void *data, void *p, uint32_t serial, struct wl_object *surface)
{
    (void)data; (void)p;
    pointer_wire_event(NULL, NULL, 1, NULL, (union wl_argument[]){ { .u = serial }, { .o = surface } });
}

static void pointer_motion(void *data, void *p, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    (void)data; (void)p;
    pointer_wire_event(NULL, NULL, 2, NULL, (union wl_argument[]){ { .u = time }, { .f = x }, { .f = y } });
}

static void pointer_button(void *data, void *p, uint32_t serial, uint32_t time, uint32_t button, uint32_t state)
{
    (void)data; (void)p;
    pointer_wire_event(NULL, NULL, 3, NULL, (union wl_argument[]){ { .u = serial }, { .u = time }, { .u = button }, { .u = state } });
}

static void pointer_axis(void *data, void *p, uint32_t time, uint32_t axis, wl_fixed_t value)
{
    (void)data; (void)p;
    pointer_wire_event(NULL, NULL, 4, NULL, (union wl_argument[]){ { .u = time }, { .u = axis }, { .f = value } });
}

static void pointer_frame(void *data, void *p)
{
    (void)data; (void)p;
    pointer_wire_event(NULL, NULL, 5, NULL, (union wl_argument[]){ { .u = 0 } });
}

static void pointer_axis_source(void *data, void *p, uint32_t source)
{
    (void)data; (void)p;
    pointer_wire_event(NULL, NULL, 6, NULL, (union wl_argument[]){ { .u = source } });
}

static void pointer_axis_stop(void *data, void *p, uint32_t time, uint32_t axis)
{
    (void)data; (void)p;
    pointer_wire_event(NULL, NULL, 7, NULL, (union wl_argument[]){ { .u = time }, { .u = axis } });
}

static void pointer_axis_discrete(void *data, void *p, uint32_t axis, int32_t discrete)
{
    (void)data; (void)p;
    pointer_wire_event(NULL, NULL, 8, NULL, (union wl_argument[]){ { .u = axis }, { .i = discrete } });
}

static void pointer_axis_value120(void *data, void *p, uint32_t axis, int32_t value120)
{
    (void)data; (void)p;
    pointer_wire_event(NULL, NULL, 9, NULL, (union wl_argument[]){ { .u = axis }, { .i = value120 } });
}

static struct pointer_event next_pointer(void)
{
    assert(pointer_next());
    return *pointer_last();
}

static struct base_raw_key next_raw(void)
{
    struct base_raw_key key;
    assert(base_raw_next(&key));
    return key;
}

static void expect_raw(uint32_t code, uint32_t state, xkb_keysym_t sym, uint32_t mods, uint32_t locks)
{
    struct base_raw_key key = next_raw();
    assert(key.device == BASE_RAW_WAYLAND_DEVICE && key.code == code && key.state == state);
    assert(key.keysym == sym && key.modifiers == mods && key.locks == locks);
}

static void test_raw_keyboard(xkb_mod_mask_t shift)
{
    const uint32_t press = WL_KEYBOARD_KEY_STATE_PRESSED, release = WL_KEYBOARD_KEY_STATE_RELEASED;
    keyboard_enter(NULL, NULL, 40, NULL, NULL);
    keyboard_modifiers(NULL, NULL, 41, 0, 0, 0, 0);
    base_raw_enable(BASE_RAW_SHARED);

    keyboard_key(NULL, NULL, 42, 0, KEY_LEFTSHIFT, press);
    assert(keys_modifiers() == 0);
    expect_raw(KEY_LEFTSHIFT, 1, XKB_KEY_Shift_L, 0, 0);
    keyboard_modifiers(NULL, NULL, 43, shift, 0, 0, 0);
    keyboard_key(NULL, NULL, 44, 0, KEY_A, press);
    expect_raw(KEY_A, 1, XKB_KEY_A, KEYS_SHIFT, 0);
    assert(wl_backend_next_key() == 'A' && keys_modifiers() == KEYS_SHIFT);

    keyboard_key(NULL, NULL, 45, 0, KEY_LEFTSHIFT, release);
    expect_raw(KEY_LEFTSHIFT, 0, XKB_KEY_Shift_L, KEYS_SHIFT, 0);
    assert(keys_modifiers() == KEYS_SHIFT);
    /* Raw releases must not wait for the compositor mask to catch up. */
    keyboard_key(NULL, NULL, 46, 0, KEY_A, release);
    expect_raw(KEY_A, 0, XKB_KEY_A, 0, 0);
    keyboard_modifiers(NULL, NULL, 47, 0, 0, 0, 0);
    keyboard_key(NULL, NULL, 48, 0, KEY_A, press);
    expect_raw(KEY_A, 1, XKB_KEY_a, 0, 0);
    assert(wl_backend_next_key() == 'a' && keys_modifiers() == 0);
    keyboard_key(NULL, NULL, 49, 0, KEY_A, release);
    expect_raw(KEY_A, 0, XKB_KEY_a, 0, 0);
    assert(!base_raw_pending());
    puts("PASS raw Shift+A carries Shift; release clears it and preserves the press keysym");

    /* Re-enter with the same Shift still down. The compositor mask still
     * translates text, but the new raw session did not see its press. */
    keyboard_key(NULL, NULL, 50, 0, KEY_LEFTSHIFT, press);
    expect_raw(KEY_LEFTSHIFT, 1, XKB_KEY_Shift_L, 0, 0);
    keyboard_modifiers(NULL, NULL, 51, shift, 0, 0, 0);
    keyboard_leave(NULL, NULL, 52, NULL);
    assert(next_raw().state == 3);
    uint32_t held = KEY_LEFTSHIFT;
    struct wl_array keys = { .size = sizeof held, .data = &held };
    keyboard_enter(NULL, NULL, 53, NULL, &keys);
    keyboard_modifiers(NULL, NULL, 54, shift, 0, 0, 0);
    keyboard_key(NULL, NULL, 55, 0, KEY_A, press);
    expect_raw(KEY_A, 1, XKB_KEY_A, 0, 0);
    assert(wl_backend_next_key() == 'A' && keys_modifiers() == KEYS_SHIFT);
    keyboard_key(NULL, NULL, 56, 0, KEY_LEFTSHIFT, release);
    assert(!base_raw_pending());
    keyboard_modifiers(NULL, NULL, 57, 0, 0, 0, 0);
    keyboard_key(NULL, NULL, 58, 0, KEY_A, release);
    expect_raw(KEY_A, 0, XKB_KEY_A, 0, 0);
    puts("PASS Wayland focus changes cancel raw held keys without changing local text translation");

    xkb_mod_index_t caps = xkb_keymap_mod_get_index(w.xkb.map, XKB_MOD_NAME_CAPS);
    assert(caps < 32);
    keyboard_key(NULL, NULL, 59, 0, KEY_CAPSLOCK, press);
    expect_raw(KEY_CAPSLOCK, 1, XKB_KEY_Caps_Lock, 0, 0);
    keyboard_modifiers(NULL, NULL, 60, 1u << caps, 0, 1u << caps, 0);
    keyboard_key(NULL, NULL, 61, 0, KEY_CAPSLOCK, release);
    expect_raw(KEY_CAPSLOCK, 0, XKB_KEY_Caps_Lock, KEYS_CAPS, 1);
    keyboard_modifiers(NULL, NULL, 62, 0, 0, 1u << caps, 0);
    keyboard_key(NULL, NULL, 63, 0, KEY_A, press);
    expect_raw(KEY_A, 1, XKB_KEY_A, KEYS_CAPS, 1);
    assert(wl_backend_next_key() == 'A' && keys_modifiers() == 0);
    keyboard_leave(NULL, NULL, 64, NULL);
    assert(next_raw().state == 3);
    puts("PASS raw lock bits follow compositor masks without changing local modifiers");

    /* Shared mode marks Super+Space as BASE_RAW_LOCAL; exclusive mode forwards
     * Super+Space and every other global binding without BASE_RAW_LOCAL or
     * translated local actions. */
    xkb_mod_index_t logo = xkb_keymap_mod_get_index(w.xkb.map, XKB_MOD_NAME_LOGO);
    assert(logo < 32);
    keyboard_enter(NULL, NULL, 65, NULL, NULL);
    keyboard_modifiers(NULL, NULL, 66, 0, 0, 0, 0);
    base_raw_enable(BASE_RAW_SHARED);
    keyboard_key(NULL, NULL, 67, 0, KEY_LEFTMETA, press);
    assert(!next_raw().flags);
    keyboard_modifiers(NULL, NULL, 68, 1u << logo, 0, 0, 0);
    keyboard_key(NULL, NULL, 69, 0, KEY_SPACE, press);
    struct base_raw_key space = next_raw();
    assert(space.code == KEY_SPACE && space.state == 1 && (space.flags & BASE_RAW_LOCAL));
    assert(wl_backend_next_key() == ' ');
    keyboard_key(NULL, NULL, 70, 0, KEY_SPACE, release);
    assert(next_raw().flags & BASE_RAW_LOCAL);
    keyboard_key(NULL, NULL, 71, 0, KEY_LEFTMETA, release);
    assert(!next_raw().flags);
    keyboard_modifiers(NULL, NULL, 72, 0, 0, 0, 0);

    base_raw_enable(BASE_RAW_EXCLUSIVE);
    keyboard_key(NULL, NULL, 73, 0, KEY_LEFTMETA, press);
    assert(!next_raw().flags);
    keyboard_modifiers(NULL, NULL, 74, 1u << logo, 0, 0, 0);
    keyboard_key(NULL, NULL, 75, 0, KEY_SPACE, press);
    space = next_raw();
    assert(space.code == KEY_SPACE && space.state == 1 && space.keysym == XKB_KEY_space &&
           space.modifiers == KEYS_META && !(space.flags & BASE_RAW_LOCAL));
    assert(wl_backend_next_key() == 0);
    keyboard_key(NULL, NULL, 76, 0, KEY_SPACE, release);
    space = next_raw();
    assert(space.code == KEY_SPACE && space.state == 0 && !(space.flags & BASE_RAW_LOCAL));
    keyboard_key(NULL, NULL, 77, 0, KEY_L, press);
    struct base_raw_key lockk = next_raw();
    assert(lockk.code == KEY_L && lockk.state == 1 && lockk.modifiers == KEYS_META && !(lockk.flags & BASE_RAW_LOCAL));
    assert(wl_backend_next_key() == 0);
    keyboard_key(NULL, NULL, 78, 0, KEY_L, release);
    assert(next_raw().code == KEY_L);
    keyboard_key(NULL, NULL, 79, 0, KEY_LEFTMETA, release);
    assert(next_raw().code == KEY_LEFTMETA);
    keyboard_modifiers(NULL, NULL, 80, 0, 0, 0, 0);
    keyboard_key(NULL, NULL, 81, 0, KEY_VOLUMEUP, press);
    struct base_raw_key vol = next_raw();
    assert(vol.code == KEY_VOLUMEUP && vol.state == 1 && !(vol.flags & BASE_RAW_LOCAL));
    keyboard_key(NULL, NULL, 82, 0, KEY_VOLUMEUP, release);
    assert(next_raw().code == KEY_VOLUMEUP);
    assert(wl_backend_next_key() == 0 && !base_raw_pending());
    keyboard_leave(NULL, NULL, 83, NULL);
    assert(next_raw().state == 3);
    base_raw_enable(BASE_RAW_OFF);
    puts("PASS exclusive Wayland raw mode forwards Super+Space, Lock and media keys without BASE_RAW_LOCAL");
}

int main(void)
{
    /* Exercise the real dispatchers with exact event ordering, including a
     * stop frame with no axis_source and a leave with a held button. */
    w.display = (struct wl_display *)&w; /* only wl_backend_active uses it */
    w.configured = 1;
    w.xkb.ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    assert(w.xkb.ctx);
    w.xkb.map = xkb_keymap_new_from_names(w.xkb.ctx, &(struct xkb_rule_names){ .layout = "us" },
                                         XKB_KEYMAP_COMPILE_NO_FLAGS);
    assert(w.xkb.map);
    w.xkb.st = xkb_state_new(w.xkb.map);
    assert(w.xkb.st);
    int bad = memfd_create("invalid-keymap", MFD_CLOEXEC);
    assert(bad >= 0 && write(bad, "broken", 6) == 6 && lseek(bad, 0, SEEK_SET) == 0);
    struct stat bad_before, bad_after;
    assert(fstat(bad, &bad_before) == 0);
    struct wl_xkb_state original = w.xkb;
    w.repeat_code = KEY_A;
    keyboard_keymap(NULL, NULL, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, bad, 6);
    assert(w.xkb.map == original.map && w.xkb.st == original.st && w.repeat_code == KEY_A);
    /* say() may lazily open /dev/kmsg when root and reuse the freed fd slot. */
    assert((fcntl(bad, F_GETFD) == -1 && errno == EBADF) ||
           (fstat(bad, &bad_after) == 0 && (bad_after.st_dev != bad_before.st_dev || bad_after.st_ino != bad_before.st_ino)));
    char *map_text = xkb_keymap_get_as_string(original.map, XKB_KEYMAP_FORMAT_TEXT_V1);
    assert(map_text);
    size_t map_size = strlen(map_text) + 1;
    int good = base_memfd_sealed("valid-keymap", map_size, map_text);
    free(map_text);
    assert(good >= 0);
    keyboard_keymap(NULL, NULL, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, good, (uint32_t)map_size);
    assert(w.xkb.map != original.map && w.xkb.st && !w.repeat_code);
    puts("PASS rejected Wayland keymap keeps state and repeat; valid replacement clears repeat");
    xkb_mod_index_t shift = xkb_keymap_mod_get_index(w.xkb.map, XKB_MOD_NAME_SHIFT);
    assert(shift < 32);
    test_raw_keyboard((xkb_mod_mask_t)1u << shift);
    keyboard_enter(NULL, NULL, 10, NULL, NULL);
    keyboard_modifiers(NULL, NULL, 11, 1u << shift, 0, 0, 0);
    pointer_motion(NULL, NULL, 0, wl_fixed_from_int(32), wl_fixed_from_int(48));
    next_pointer();
    assert(keys_modifiers() == KEYS_SHIFT);
    keyboard_key(NULL, NULL, 12, 0, KEY_B, WL_KEYBOARD_KEY_STATE_PRESSED);
    keyboard_modifiers(NULL, NULL, 13, 0, 0, 0, 0);
    assert(wl_backend_next_key() == 'B' && keys_modifiers() == KEYS_SHIFT);
    char name[64];
    assert(keys_last_name(name, sizeof name) == 0 && !strcmp(name, "Shift+B"));
    pointer_motion(NULL, NULL, 0, 0, 0);
    next_pointer();
    assert(keys_modifiers() == 0);
    keyboard_modifiers(NULL, NULL, 14, 1u << shift, 0, 0, 0);
    keyboard_leave(NULL, NULL, 15, NULL);
    assert(keys_modifiers() == 0 && wl_backend_keyboard_serial() == 14 && !wl_backend_keyboard_focused());
    puts("PASS pointer events use live modifiers; queued keys keep their modifier snapshot");

    int v = WL_POINTER_AXIS_VERTICAL_SCROLL, h = WL_POINTER_AXIS_HORIZONTAL_SCROLL;
    pointer_scroll_events(1);
    pointer_axis_source(NULL, NULL, WL_POINTER_AXIS_SOURCE_FINGER);
    pointer_axis(NULL, NULL, 0, v, wl_fixed_from_int(15));
    pointer_axis(NULL, NULL, 0, h, wl_fixed_from_int(30));
    pointer_frame(NULL, NULL);
    struct pointer_event e = next_pointer();
    assert(e.scroll_phase == SCROLL_BEGIN && e.scroll_source == SCROLL_FINGER);
    e = next_pointer();
    assert(e.wheel == -1 && e.hwheel == 2);
    pointer_axis_stop(NULL, NULL, 0, v);
    pointer_frame(NULL, NULL);
    assert(!pointer_next());
    pointer_axis_stop(NULL, NULL, 0, h);
    pointer_frame(NULL, NULL);
    e = next_pointer();
    assert(e.scroll_phase == SCROLL_END && e.scroll_source == SCROLL_FINGER && !pointer_next());
    pointer_axis_source(NULL, NULL, WL_POINTER_AXIS_SOURCE_FINGER);
    pointer_frame(NULL, NULL); /* source-only frame must not contaminate the next one */
    pointer_axis_value120(NULL, NULL, v, 120);
    pointer_axis_discrete(NULL, NULL, h, 2);
    pointer_frame(NULL, NULL);
    e = next_pointer();
    assert(e.wheel == -1 && e.hwheel == 2 && e.scroll_source == SCROLL_WHEEL && !pointer_next());
    puts("PASS scroll stop retains the finger source; wheel steps are decoded per axis");

    pointer_axis_source(NULL, NULL, WL_POINTER_AXIS_SOURCE_CONTINUOUS);
    pointer_axis(NULL, NULL, 0, v, wl_fixed_from_int(15));
    pointer_frame(NULL, NULL);
    next_pointer();
    next_pointer();
    pointer_button(NULL, NULL, 21, 0, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    pointer_button(NULL, NULL, 22, 0, BTN_RIGHT, WL_POINTER_BUTTON_STATE_PRESSED);
    pointer_button(NULL, NULL, 23, 0, BTN_MIDDLE, WL_POINTER_BUTTON_STATE_PRESSED);
    pointer_button(NULL, NULL, 24, 0, BTN_SIDE, WL_POINTER_BUTTON_STATE_PRESSED);
    assert(wl_backend_press_serial() == 23);
    next_pointer();
    next_pointer();
    next_pointer();
    w.enter_serial = 20;
    pointer_axis(NULL, NULL, 0, v, wl_fixed_from_int(15));
    unsigned events = w.events;
    pointer_leave(NULL, NULL, 25, NULL);
    assert(!w.enter_serial && !w.last_axis_source && w.events > events);
    for (int i = 0; i < 3; i++) {
        static const int buttons[] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE };
        e = next_pointer();
        assert(e.button == buttons[i] && !e.pressed && e.cancelled && e.buttons == (7 & ~((2 << i) - 1)));
    }
    e = next_pointer();
    assert(e.scroll_phase == SCROLL_CANCEL && e.scroll_source == SCROLL_CONTINUOUS && !e.buttons);
    e = next_pointer();
    assert(e.x == -1 && e.y == -1 && !e.button && !e.buttons);
    pointer_frame(NULL, NULL);
    assert(!pointer_next());
    puts("PASS pointer leave cancels held buttons and scroll without a genuine release");

    pointer_enter(NULL, NULL, 27, NULL, wl_fixed_from_int(32), wl_fixed_from_int(48));
    next_pointer();
    pointer_button(NULL, NULL, 28, 0, BTN_MIDDLE, WL_POINTER_BUTTON_STATE_RELEASED);
    assert(!pointer_next());
    pointer_button(NULL, NULL, 29, 0, BTN_MIDDLE, WL_POINTER_BUTTON_STATE_PRESSED);
    e = next_pointer();
    assert(e.button == BTN_MIDDLE && e.pressed && !e.cancelled && e.clicks == 1);
    pointer_button(NULL, NULL, 30, 0, BTN_MIDDLE, WL_POINTER_BUTTON_STATE_RELEASED);
    e = next_pointer();
    assert(e.button == BTN_MIDDLE && !e.pressed && !e.cancelled);
    puts("PASS a late release is ignored; the next genuine click starts a new sequence");

    pointer_motion(NULL, NULL, 0, wl_fixed_from_int(32), wl_fixed_from_int(48));
    next_pointer();
    pointer_leave(NULL, NULL, 31, NULL);
    e = next_pointer();
    assert(e.x == -1 && e.y == -1 && !e.button && !e.buttons && !pointer_next());
    puts("PASS pointer leave clears hover without a button or scroll gesture");
    w.display = NULL;
    wl_backend_close();
    return 0;
}
#else
#define COLOUR 0x2A6FDBu

int main(void)
{
    int keep = 0;
    setvbuf(stdout, NULL, _IOLBF, 0);
    screen_open(BASE_FONT);
    keys_open();
    for (;;) {
        int key = key_get();
        if (key == K_SHOWN) {
            int w, h, gw, gh, top, decoration = 0;
            screen_pixels(&w, &h);
            screen_cells(&gw, &gh, &top);
#ifdef CONFIG_WAYLAND
            decoration = wl_backend_decoration();
#endif
            screen_fill_px(0, 0, w, h, COLOUR);
            screen_bar("window test", NULL);
            screen_text(0, 2, "window backend", 0xFFFFFF, COLOUR);
            screen_flush();
            printf("SHOWN %d %d %d %d %d %d %d\n", w, h, screen_cols(), screen_rows(), top, gh, decoration);
        } else if (key == K_POINTER) {
            const struct pointer_event *e = pointer_last();
            if (e->button) printf("BUTTON %d %d %d %d %d\n", e->button, e->pressed, e->clicks, e->x, e->y);
            else if (e->wheel || e->hwheel) printf("WHEEL %d %d\n", e->wheel, e->hwheel);
            else printf("MOTION %d %d\n", e->x, e->y);
        } else if (key == K_CLOSE) {
            printf("CLOSE\n");
            if (keep) {
                key_close_kept();
                printf("KEPT\n");
            }
        } else if (key == K_TEXT) {
            printf("TEXT %s\n", keys_text());
        } else if (key != 0) {
            printf("KEY %d %d\n", key, keys_modifiers());
            if (key == 'k') keep = 1;
            if (key == 'u') keep = 0;
            if (key == 'q') return 0;
        }
    }
}
#endif
