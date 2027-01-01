/* No DRM device is opened: all screen ownership and buffer syscalls are mocked.
 * A view's screen (test_view) is real shared memory with a real event counter.
 * Build with the same UAPI include path as screen.c, without CONFIG_FREETYPE:
 * cc -O2 -Wall -Wextra -Werror -I src/base/include src/tools/test-screen-mirror.c -o /tmp/test-screen-mirror
 */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

static int mock_ioctl(int fd, unsigned long request, ...);
static void *mock_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off);
static int mock_munmap(void *addr, size_t len);
static int mock_close(int fd);
static int mock_usleep(useconds_t usec);
static int mock_open(const char *path, int flags, ...);
#define ioctl mock_ioctl
#define mmap mock_mmap
#define munmap mock_munmap
#define close mock_close
#define usleep mock_usleep
#define open mock_open
#define monitor_conf(n, o) test_monitor_conf(n, o)
#define monitor_internal test_monitor_internal
#define keys_inject test_keys_inject
#define osk_init test_osk_init
#define osk_set_row_height test_osk_set_row_height
#define osk_set_visibility test_osk_set_visibility
#define osk_height test_osk_height
#define osk_set_size test_osk_set_size
#define osk_draw test_osk_draw
#define osk_touch test_osk_touch
#define osk_load_rc test_osk_load_rc
#define osk_has_slot test_osk_has_slot
#define osk_action_to_syskey test_osk_action_to_syskey
#define base_screenshot_save_rgb test_screenshot_save_rgb
#define cc_layout_size test_cc_layout_size
#define cc_paint test_cc_paint
#include "base.h"
#define monitor_profiles_select_sysfs test_monitor_profiles_select_sysfs
#include "../base/screen.c"
#include "../base/psf.c" /* screen.c's font reads, through the same mocks */
#include "../base/monitor-modes.c"
#undef monitor_profiles_select_sysfs
#undef monitor_internal
#undef keys_inject
#undef cc_paint
#undef cc_layout_size
#undef base_screenshot_save_rgb
#undef osk_touch
#undef osk_load_rc
#undef osk_has_slot
#undef osk_action_to_syskey
#undef osk_draw
#undef osk_set_size
#undef osk_height
#undef osk_set_visibility
#undef osk_set_row_height
#undef osk_init
#undef monitor_conf
#undef ioctl
#undef mmap
#undef munmap
#undef close
#undef usleep
#undef open
/* The base functions screen.c calls, from their own files. */
#include "../base/font.c"
#include "../base/monitor-layout.c"
#include "../base/text.c"

static unsigned long fail_request;
static int fail_at, request_calls, fail_map;
static int buffers, frames, mappings, closes, sets, dirties, lease_calls, reject_multi;
static uint32_t lease_counts[2];
static struct drm_clip_rect clips[2];
static int single_output, external_only, disconnected, master_busy;
static int bandwidth_limit, mode_attempts, attempted_refresh[16], request_refresh, lower_resolution, active_refresh;
/* What the CRTCs show, each framebuffer with an id of its own. live: the card
 * says so too (GETENCODER, GETCRTC), as a real one; darkened: CRTCs that went
 * off; modesets: ones set to another mode or from off. */
static struct { uint32_t fb; struct drm_mode_modeinfo mode; } crtcs[2];
static uint32_t next_fb = 1000;
static int lease_gone; /* process 1 has revoked the lease: it holds nothing */
static int live, darkened, modesets, no_closefb, not_master, closefb_lines, other_cards;
static int cursor_calls, no_cursor_plane, cursor_last_x, cursor_last_y;
static int cursor_last_hot_x, cursor_last_hot_y;
static uint32_t cursor_last_handle;
static int internal_conf_transform = -1, external_conf_transform = -1;
static int internal_panel_orient = -1, external_panel_orient = -1; /* -1: no prop; else 0..3 */
/* A real 2x2 PSF2 file stands in for Terminus; Terminus itself is "missing". */
static char test_font[] = "/tmp/test-screen-font-XXXXXX";
static int font_fd = -1, scale_lines, extended_conf, positioned;
/* The descriptors a program is given for a view's screen are real ones, from
 * GIVEN on: mapped and closed as they are, and no DRM request may name them. */
enum { GIVEN = 100 };
static int given[2] = { -1, -1 };
static double internal_scale = 1.0, external_scale = 2.0;
/* When set, Terminus is "there" (the test font) but for its bold at 12, as
 * the real one; the paths asked for are kept. */
static int serve_terminus, nasked;
static char asked[4][192];
static int mock_open(const char *path, int flags, ...)
{
    if (strcmp(path, "/dev/dri/card0") == 0) return 7;
    other_cards += strncmp(path, "/dev/dri/", 9) == 0;
    if (strcmp(path, test_font) == 0) return font_fd = open(path, flags);
    if (serve_terminus && strncmp(path, BASE_FONT_DIR "/", strlen(BASE_FONT_DIR) + 1) == 0) {
        if (nasked < 4) snprintf(asked[nasked++], sizeof asked[0], "%s", path);
        if (strstr(path, "/ter-u12b.psf") == NULL) return font_fd = open(test_font, flags);
    }
    errno = ENOENT;
    return -1;
}
static void write_test_font(void)
{
    uint32_t h[8] = { PSF2_MAGIC, 0, 32, 0, 128, 2, 2, 2 };
    uint8_t glyph_bits[256] = { 0 };
    glyph_bits['A' * 2] = 0x80;     /* 'A': the left pixel in row 0, */
    glyph_bits['A' * 2 + 1] = 0x40; /* the right one in row 1 */
    int fd = mkstemp(test_font);
    assert(fd >= 0 && write(fd, h, sizeof h) == sizeof h);
    assert(write(fd, glyph_bits, sizeof glyph_bits) == sizeof glyph_bits && close(fd) == 0);
    snprintf(font_fallback, sizeof font_fallback, "%s", test_font);
}
static const char *named_internal; /* rc.conf's internal_screen */
int test_monitor_profiles_select_sysfs(void) { return 0; }
int test_monitor_internal(const char *name)
{
    return named_internal ? strcmp(name, named_internal) == 0 : strncmp(name, "eDP", 3) == 0;
}
int test_monitor_conf(const char *name, struct monitor_conf *out)
{
    memset(out, 0, sizeof *out);
    int internal = strcmp(name, "eDP-1") == 0;
    out->transform = internal ? internal_conf_transform : external_conf_transform;
    if (extended_conf) {
        out->scale = internal ? internal_scale : external_scale;
        snprintf(out->place, sizeof out->place, "%s", internal ? "origin" : "right");
        if (positioned) {
            out->has_position = 1;
            out->x = internal ? -8 : 3;
            out->y = internal ? 0 : 2;
        }
        return 1;
    }
    if (request_refresh && internal) {
        out->width = 8; out->height = 6; out->refresh_mhz = request_refresh;
        return 1;
    }
    out->scale = scale_lines && internal ? 1.5 : 0;
    return out->scale > 0 || out->transform >= 0;
}

void say(const char *fmt, ...)
{
    closefb_lines += strstr(fmt, "CLOSEFB") != NULL;
}

static int test_control_fd = -1;
int control_fd(void) { return test_control_fd; }
void control_wait_take(void) { abort(); }
int panel_containers(const char *name, unsigned long long *ram)
{
    (void)name;
    *ram = 0;
    return 0;
}
const struct panel_font *panel_font(int h, int bold)
{
    (void)h; (void)bold;
    return NULL;
}
/* The bar's status (test_live_bar): its text is the status's version. */
static int status_version, status_events, snapshot_draws, audio_held = -1, tablet_mode, repaints, shown_keys;
static int osk_fixture, osk_touches, injected;
static uint32_t screenshot_height;

/* Keyboard raster and input stand-ins; test-osk exercises the real key layout. */
void test_osk_init(struct osk *k, int dock) { *k = (struct osk){ .dock = dock }; }
void test_osk_set_row_height(struct osk *k, int h) { k->row_px = h; }
int test_osk_set_visibility(struct osk *k, enum osk_vis_cmd cmd)
{
    enum osk_vis v = cmd == OSK_VIS_HIDE ? OSK_HIDDEN : cmd == OSK_VIS_COLLAPSE ? OSK_BAR : OSK_FULL;
    if (v == k->vis) return 0;
    k->vis = v;
    return k->dirty = 1;
}
int test_osk_height(const struct osk *k, int w, int h, int scale)
{
    (void)w; (void)h; (void)scale;
    return osk_fixture && k->vis ? (k->vis == OSK_FULL ? 3 : 1) : 0;
}
void test_osk_set_size(struct osk *k, int w, int h, int s)
{
    k->dirty |= k->width != w || k->height != h || k->scale120 != s;
    k->width = w; k->height = h; k->scale120 = s;
}
void test_osk_draw(struct osk *k, uint32_t *p, int w, int h, int stride, int y0)
{
    assert(k->width == w && k->height == h - y0);
    for (int y = y0; y < h; y++) for (int x = 0; x < w; x++) p[y * stride + x] = 0xABCDEF;
}
int test_osk_touch(struct osk *k, enum osk_touch_ev ev, int slot, int x, int y, long long now,
                   osk_emit_fn emit, void *arg)
{
    (void)slot; (void)now; (void)emit; (void)arg;
    if (ev == OSK_TOUCH_DOWN) {
        assert(x >= 0 && x < k->width && y >= 0 && y < k->height);
        osk_touches++;
    }
    return 0;
}
int test_osk_load_rc(struct osk *k, enum osk_policy *policy) { (void)k; (void)policy; return 0; }
int test_osk_has_slot(const struct osk *k, int32_t id) { (void)k; (void)id; return 0; }
int test_osk_action_to_syskey(enum osk_action act) { (void)act; return 0; }
int test_screenshot_save_rgb(const char *path, const uint32_t *p, size_t stride, uint32_t w, uint32_t h,
                             char *saved, size_t size)
{
    (void)path; (void)saved; (void)size;
    assert(stride == w && p[(h - 1) * stride] != 0xABCDEF);
    screenshot_height = h;
    errno = EIO; /* no clipboard or disk writes in this fixture */
    return -1;
}
void test_cc_layout_size(const struct cc_state *cc, uint32_t scale, int w, int h, int *rw, int *rh)
{
    (void)cc; (void)scale;
    *rw = w; *rh = h;
}
int test_cc_paint(struct cc_state *cc, uint32_t *p, int w, int h, int stride,
                  int x, int y, int pw, int ph, uint32_t scale)
{
    (void)cc; (void)scale;
    assert(x >= 0 && y >= 0 && x + pw <= w && y + ph <= h);
    if (p) for (int i = y; i < y + ph; i++)
        for (int j = x; j < x + pw; j++) p[i * stride + j] = 0xFF102030;
    return ph;
}

static char sent[4][64];
void panel_snapshot_take(struct panel_snapshot *s, const char *title, const char *sub, const char *ime, int compact)
{
    (void)sub; (void)ime; (void)compact;
    memset(s, 0, sizeof *s);
    snprintf(s->title, sizeof s->title, "%s", title);
    snprintf(s->compact, sizeof s->compact, "status %d", status_version);
    s->tablet_on = tablet_mode;
}
void test_keys_inject(int key, int value, const char *text)
{
    (void)value; (void)text;
    repaints += key == K_REPAINT;
    injected++;
    shown_keys += key == K_SHOWN;
}
void panel_snapshot_draw(const struct panel_snapshot *s, uint32_t *px, int w, int h, int stride,
                         int reserve, struct panel_layout *layout)
{
    (void)s; (void)reserve;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) px[y * stride + x] = (uint32_t)status_version;
    *layout = (struct panel_layout){ .nhits = 2, .hits = { { .x0 = 0, .x1 = w / 2, .id = PANEL_BLOCK_NETWORK },
                                                           { .x0 = w / 2, .x1 = w, .id = PANEL_BLOCK_VOLUME } } };
    snapshot_draws++;
}
int base_status_poll_prepare(struct pollfd *fds, int max, int *timeout_ms)
{
    (void)fds; (void)max;
    *timeout_ms = -1;
    return 0;
}
int base_status_poll_dispatch(const struct pollfd *fds, int n, int polled, int check_status)
{
    (void)fds; (void)n; (void)polled; (void)check_status;
    return status_events;
}
void base_audio_set_persistent(int on) { audio_held = on; }
int control_send_fields(int sock, const char *const *fields)
{
    assert(sock == test_control_fd);
    memset(sent, 0, sizeof sent);
    for (int i = 0; i < 4 && fields[i]; i++) snprintf(sent[i], sizeof sent[i], "%s", fields[i]);
    return 0;
}

static int mock_ioctl(int fd, unsigned long request, ...)
{
    assert(fd == 7 || fd == 8);
    if (request == fail_request && ++request_calls == fail_at) {
        errno = EIO;
        return -1;
    }
    if (request == DRM_IOCTL_SET_MASTER && master_busy) { errno = EBUSY; return -1; }
    if (request == DRM_IOCTL_SET_MASTER || request == DRM_IOCTL_DROP_MASTER) return 0;
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    if (request == DRM_IOCTL_MODE_GETRESOURCES) {
        struct drm_mode_card_res *r = arg;
        if (r->count_connectors >= 3) {
            uint32_t ids[] = { 101, 102, 103 };
            memcpy((void *)(uintptr_t)r->connector_id_ptr, ids, sizeof ids);
        }
        if (r->count_crtcs >= 2) {
            uint32_t ids[] = { 201, 202 };
            memcpy((void *)(uintptr_t)r->crtc_id_ptr, ids, sizeof ids);
        }
        r->count_connectors = lease_gone ? 0 : 3;
        r->count_crtcs = lease_gone ? 0 : 2;
    } else if (request == DRM_IOCTL_MODE_GETCONNECTOR) {
        struct drm_mode_get_connector *c = arg;
        uint32_t id = c->connector_id;
        if (disconnected && id == 103) {
            c->connection = 2;
            c->count_modes = 0;
            return 0;
        }
        c->connection = 1;
        c->connector_type = id == 102 ? DRM_MODE_CONNECTOR_eDP : DRM_MODE_CONNECTOR_HDMIA;
        c->connector_type_id = id - 101; /* eDP-1, HDMI-A-0 / HDMI-A-2 */
        c->encoder_id = id + 200;
        if (c->count_modes >= 2) {
            struct drm_mode_modeinfo modes[] = {
                { .hdisplay = id == 102 ? 8 : 12, .vdisplay = id == 102 ? 6 : 10, .vrefresh = 30 },
                { .hdisplay = id == 102 ? 8 : 12, .vdisplay = id == 102 ? 6 : 10,
                  .vrefresh = 60, .type = DRM_MODE_TYPE_PREFERRED }
            };
            if (lower_resolution) {
                modes[0].hdisplay = 4; modes[0].vdisplay = 3;
            }
            if (osk_fixture && id == 102) modes[0].vdisplay = modes[1].vdisplay = 12;
            memcpy((void *)(uintptr_t)c->modes_ptr, modes, sizeof modes);
        }
        if (c->count_encoders >= 2) {
            uint32_t encs[] = { id + 200, id + 300 };
            memcpy((void *)(uintptr_t)c->encoders_ptr, encs, sizeof encs);
        }
        c->count_modes = c->count_encoders = 2;
    } else if (request == DRM_IOCTL_MODE_GETENCODER) {
        struct drm_mode_get_encoder *e = arg;
        /* The first connector needs its alternative encoder for both to fit. */
        e->possible_crtcs = e->encoder_id == 301 || e->encoder_id == 302 ? 1 :
                            e->encoder_id == 401 ? 2 : 0;
        if (single_output && e->encoder_id != 302) e->possible_crtcs = 0;
        if (external_only && e->encoder_id == 302) e->possible_crtcs = 0;
        e->crtc_id = e->encoder_id == 301 || (active_refresh && e->encoder_id == 302) ? 201 : 0;
        if (live) e->crtc_id = e->encoder_id == 302 ? 201 : e->encoder_id == 301 ? 202 : 0;
    } else if (request == DRM_IOCTL_MODE_GETCRTC && live) {
        struct drm_mode_crtc *c = arg;
        c->fb_id = crtcs[c->crtc_id - 201].fb;
        c->mode_valid = c->fb_id != 0;
        c->mode = crtcs[c->crtc_id - 201].mode;
    } else if (request == DRM_IOCTL_MODE_GETCRTC) {
        struct drm_mode_crtc *c = arg;
        c->mode_valid = active_refresh != 0;
        if (active_refresh) c->mode = (struct drm_mode_modeinfo){ .hdisplay = 8, .vdisplay = 6,
                                                                 .vrefresh = (uint32_t)(active_refresh / 1000) };
    } else if (request == DRM_IOCTL_MODE_CREATE_DUMB) {
        struct drm_mode_create_dumb *d = arg;
        d->pitch = d->width == 64 ? 256 : d->width * 4 + 8; /* a cursor buffer: no padding */
        d->size = (uint64_t)d->pitch * d->height;
        d->handle = (uint32_t)++buffers;
    } else if (request == DRM_IOCTL_MODE_ADDFB) {
        struct drm_mode_fb_cmd *f = arg;
        f->fb_id = ++next_fb;
        frames++;
    } else if (request == DRM_IOCTL_MODE_MAP_DUMB) {
        struct drm_mode_map_dumb *m = arg;
        m->offset = m->handle * 4096u;
    } else if (request == DRM_IOCTL_MODE_CLOSEFB) {
        if (no_closefb) { errno = EINVAL; return -1; }
        assert(frames > 0);
        frames--;
    } else if (request == DRM_IOCTL_MODE_RMFB) {
        assert(frames > 0 && no_closefb); /* never where CLOSEFB works */
        frames--;
        for (int i = 0; i < 2; i++) if (crtcs[i].fb == *(uint32_t *)arg) { crtcs[i].fb = 0; darkened++; }
    } else if (request == DRM_IOCTL_MODE_DESTROY_DUMB) {
        assert(buffers > 0);
        buffers--;
    } else if (request == DRM_IOCTL_MODE_SETCRTC) {
        struct drm_mode_crtc *s = arg;
        __typeof__(&crtcs[0]) c = &crtcs[s->crtc_id - 201];
        if (not_master) { mode_attempts++; errno = EACCES; return -1; }
        if (!s->fb_id) {
            assert(!s->count_connectors && !s->mode_valid);
            darkened += c->fb != 0;
            c->fb = 0;
            return 0;
        }
        assert(s->count_connectors == 1 && s->mode_valid);
        if (bandwidth_limit) {
            if (mode_attempts < 16) attempted_refresh[mode_attempts++] = monitor_mode_millihz(&s->mode);
            if (monitor_mode_millihz(&s->mode) > bandwidth_limit) { errno = EINVAL; return -1; }
        }
        sets++;
        modesets += !c->fb || memcmp(&c->mode, &s->mode, sizeof c->mode);
        c->fb = s->fb_id;
        c->mode = s->mode;
    } else if (request == DRM_IOCTL_MODE_DIRTYFB) {
        struct drm_mode_fb_dirty_cmd *d = arg;
        assert(d->num_clips >= 1);
        clips[dirties++ % 2] = *(struct drm_clip_rect *)(uintptr_t)d->clips_ptr;
    } else if (request == DRM_IOCTL_MODE_CREATE_LEASE) {
        struct drm_mode_create_lease *l = arg;
        assert(lease_calls < 2);
        lease_counts[lease_calls++] = l->object_count;
        uint32_t *ids = (uint32_t *)(uintptr_t)l->object_ids;
        for (uint32_t i = 0; i < l->object_count / 2; i++) {
            assert(ids[2 * i] == outputs[i].conn_id);
            assert(ids[2 * i + 1] == outputs[i].crtc_id);
        }
        if (reject_multi && l->object_count > 2) {
            errno = EINVAL;
            return -1;
        }
        l->fd = 9;
        l->lessee_id = 42;
    } else if (request == DRM_IOCTL_MODE_GET_LEASE) {
        ((struct drm_mode_get_lease *)arg)->count_objects = lease_gone ? 0 : 3;
    } else if (request == DRM_IOCTL_MODE_CURSOR2) {
        struct drm_mode_cursor2 *c = arg;
        assert(c->crtc_id == 201 || c->crtc_id == 202);
        cursor_calls++;
        if (no_cursor_plane) { errno = ENXIO; return -1; }
        if (c->flags & DRM_MODE_CURSOR_MOVE) { cursor_last_x = c->x; cursor_last_y = c->y; }
        if (c->flags & DRM_MODE_CURSOR_BO) {
            cursor_last_handle = c->handle;
            cursor_last_hot_x = c->hot_x;
            cursor_last_hot_y = c->hot_y;
        }
    } else if (request == DRM_IOCTL_MODE_OBJ_GETPROPERTIES) {
        struct drm_mode_obj_get_properties *l = arg;
        int pv = l->obj_id == 102 ? internal_panel_orient : external_panel_orient;
        uint32_t n = pv >= 0 ? 1u : 0u;
        if (n && l->count_props >= 1) {
            ((uint32_t *)(uintptr_t)l->props_ptr)[0] = 77;
            ((uint64_t *)(uintptr_t)l->prop_values_ptr)[0] = (uint64_t)pv;
        }
        l->count_props = n;
    } else if (request == DRM_IOCTL_MODE_GETPROPERTY) {
        struct drm_mode_get_property *p = arg;
        assert(p->prop_id == 77);
        snprintf(p->name, sizeof p->name, "%s", "panel orientation");
        static const char *const names[4] = { "Normal", "Left Side Up", "Upside Down", "Right Side Up" };
        if (p->count_enum_blobs >= 4 && p->enum_blob_ptr) {
            struct drm_mode_property_enum *es = (struct drm_mode_property_enum *)(uintptr_t)p->enum_blob_ptr;
            for (int i = 0; i < 4; i++) {
                es[i].value = (uint64_t)i;
                snprintf(es[i].name, sizeof es[i].name, "%s", names[i]);
            }
        }
        p->count_enum_blobs = 4;
        p->count_values = 0;
    } else {
        assert(request == DRM_IOCTL_MODE_REVOKE_LEASE);
    }
    return 0;
}

static void *mock_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
    if (fd >= GIVEN) return mmap(addr, len, prot, flags, fd, off);
    assert(fd == 7 || fd == 8);
    if (fail_map && ++request_calls == fail_at) return MAP_FAILED;
    void *p = malloc(len);
    assert(p != NULL);
    memset(p, 0xAB, len);
    mappings++;
    return p;
}
static int mock_munmap(void *addr, size_t len)
{
    if (addr == (void *)view.head) return munmap(addr, len);
    assert(mappings > 0);
    mappings--;
    free(addr);
    return 0;
}
static int mock_close(int fd)
{
    if (fd == font_fd) {
        font_fd = -1;
        return close(fd);
    }
    if (fd >= GIVEN) return close(fd);
    assert(fd == 7 || fd == 8);
    closes++;
    return 0;
}
static int mock_usleep(useconds_t usec) { (void)usec; return 0; }

static void test_copy(void)
{
    uint32_t src[64], dst[120];
    for (uint32_t i = 0; i < 64; i++) src[i] = i + 1;
    for (uint32_t sw = 1; sw <= 8; sw++) {
        for (uint32_t sh = 1; sh <= 8; sh++) {
            for (uint32_t dw = 1; dw <= 9; dw++) {
                for (uint32_t dh = 1; dh <= 9; dh++) {
                    for (unsigned i = 0; i < 120; i++) dst[i] = UINT32_MAX;
                    struct drm_clip_rect damage = { 0, 0, 1, 1 };
                    struct drm_clip_rect c = copy_picture((uint8_t *)(dst + 1), (dw + 2) * 4,
                        dw, dh, src, sw, sh, damage, 0);
                    struct drm_clip_rect fit = fit_rect(sw, sh, dw, dh);
                    assert(fit.x1 < fit.x2 && fit.x2 <= dw && fit.y1 < fit.y2 && fit.y2 <= dh);
                    uint32_t fw = fit.x2 - fit.x1, fh = fit.y2 - fit.y1;
                    if (sw == dw && sh == dh) {
                        assert(memcmp(&c, &damage, sizeof c) == 0);
                    } else if (sw == 1 && sh == 1) {
                        assert(c.x1 == 0 && c.y1 == 0 && c.x2 == dw && c.y2 == dh);
                    } else {
                        uint32_t ex1 = fit.x1 + (fw + sw - 1) / sw;
                        uint32_t ey1 = fit.y1 + (fh + sh - 1) / sh;
                        assert(c.x1 == fit.x1 && c.y1 == fit.y1 && c.x2 == ex1 && c.y2 == ey1);
                    }
                    for (uint32_t y = 0; y < dh; y++) {
                        for (uint32_t x = 0; x < dw + 2; x++) {
                            uint32_t expected = UINT32_MAX;
                            if (x < dw && x >= c.x1 && x < c.x2 && y >= c.y1 && y < c.y2) {
                                expected = 0;
                                if (x >= fit.x1 && x < fit.x2 && y >= fit.y1 && y < fit.y2) {
                                    uint32_t sx = (x - fit.x1) * sw / fw;
                                    uint32_t sy = (y - fit.y1) * sh / fh;
                                    expected = src[sy * sw + sx];
                                }
                            }
                            assert(dst[1 + y * (dw + 2) + x] == expected);
                        }
                    }
                    assert(dst[0] == UINT32_MAX && dst[1 + dh * (dw + 2)] == UINT32_MAX);
                    /* A full-frame clip still clears the letterbox borders and copies every pixel. */
                    for (unsigned i = 0; i < 120; i++) dst[i] = UINT32_MAX;
                    struct drm_clip_rect full_damage = { 0, 0, (unsigned short)sw, (unsigned short)sh };
                    struct drm_clip_rect cf = copy_picture((uint8_t *)(dst + 1), (dw + 2) * 4,
                        dw, dh, src, sw, sh, full_damage, 0);
                    assert(cf.x1 == 0 && cf.y1 == 0 && cf.x2 == dw && cf.y2 == dh);
                    for (uint32_t y = 0; y < dh; y++) {
                        for (uint32_t x = 0; x < dw; x++) {
                            uint32_t expected = 0;
                            if (x >= fit.x1 && x < fit.x2 && y >= fit.y1 && y < fit.y2) {
                                uint32_t sx = (x - fit.x1) * sw / fw;
                                uint32_t sy = (y - fit.y1) * sh / fh;
                                expected = src[sy * sw + sx];
                            }
                            assert(dst[1 + y * (dw + 2) + x] == expected);
                        }
                    }
                }
            }
        }
    }
    struct drm_clip_rect f = fit_rect(1366, 768, 1920, 1080);
    assert(f.x1 == 0 && f.x2 == 1920 && f.y1 == 0 && f.y2 == 1079);
    f = fit_rect(1920, 1080, 1024, 768);
    assert(f.x1 == 0 && f.x2 == 1024 && f.y1 == 96 && f.y2 == 672);
    /* A non-origin dirty rectangle must not overwrite other same-size pixels. */
    memset(dst, 0, sizeof dst);
    struct drm_clip_rect d = { 1, 1, 3, 3 };
    copy_picture((uint8_t *)dst, 24, 4, 4, src, 4, 4, d, 0);
    for (uint32_t y = 0; y < 4; y++) {
        for (uint32_t x = 0; x < 6; x++) {
            assert(dst[y * 6 + x] == (x >= 1 && x < 3 && y >= 1 && y < 3 ? src[y * 4 + x] : 0));
        }
    }
}

/* Pixel-exact scanout rotation for transforms 0..3 against monitor_transform_point,
 * including 1:1 tiled (>32 px) copies, partial damage clipping, letterboxing,
 * logical size swap, panel orientation fallback/override, and HW/SW cursors. */
static void test_rotation(void)
{
    /* 1. 1:1 rotated copies across transforms 0..3, exceeding the 32x32 tile size. */
    const uint32_t dw = 37, dh = 41;
    uint32_t *src = malloc((size_t)dw * dh * sizeof *src);
    uint32_t pitch = (dw + 3) * 4;
    uint32_t *dst = malloc((size_t)(dw + 3) * dh * sizeof *dst);
    assert(src && dst);
    for (int t = 0; t < 4; t++) {
        uint32_t sw = (t & 1) ? dh : dw;
        uint32_t sh = (t & 1) ? dw : dh;
        for (uint32_t y = 0; y < sh; y++)
            for (uint32_t x = 0; x < sw; x++)
                src[y * sw + x] = 0x00100000u | (y << 8) | x;
        memset(dst, 0xEE, (size_t)(dw + 3) * dh * sizeof *dst);
        struct drm_clip_rect full = { 0, 0, (unsigned short)sw, (unsigned short)sh };
        struct drm_clip_rect nc = copy_picture((uint8_t *)dst, pitch, dw, dh, src, sw, sh, full, t);
        assert(nc.x1 == 0 && nc.y1 == 0 && nc.x2 == dw && nc.y2 == dh);
        for (uint32_t ny = 0; ny < dh; ny++) {
            for (uint32_t nx = 0; nx < dw; nx++) {
                double u = (nx + 0.5) / (double)dw, v = (ny + 0.5) / (double)dh;
                monitor_transform_point(t, &u, &v);
                uint32_t sx = (uint32_t)(u * (double)sw);
                uint32_t sy = (uint32_t)(v * (double)sh);
                assert(dst[ny * (dw + 3) + nx] == src[sy * sw + sx]);
            }
            for (uint32_t pad = dw; pad < dw + 3; pad++) assert(dst[ny * (dw + 3) + pad] == 0xEEEEEEEEu);
        }
        /* Sanity: transform 3 (270) puts picture top-left (0, 0) at native top-right (dw - 1, 0),
         * so the picture's top edge lies along the panel's native right edge (nx = dw - 1). */
        if (t == 3) {
            for (uint32_t x = 0; x < sw; x++) assert(dst[x * (dw + 3) + (dw - 1)] == src[x]);
        }
        /* Partial damage clip must only update its transformed native rectangle. */
        memset(dst, 0x55, (size_t)(dw + 3) * dh * sizeof *dst);
        struct drm_clip_rect part = { 5, 7, 17, 23 };
        struct drm_clip_rect np = copy_picture((uint8_t *)dst, pitch, dw, dh, src, sw, sh, part, t);
        for (uint32_t ny = 0; ny < dh; ny++) {
            for (uint32_t nx = 0; nx < dw; nx++) {
                double u = (nx + 0.5) / (double)dw, v = (ny + 0.5) / (double)dh;
                monitor_transform_point(t, &u, &v);
                uint32_t sx = (uint32_t)(u * (double)sw);
                uint32_t sy = (uint32_t)(v * (double)sh);
                int inside = sx >= part.x1 && sx < part.x2 && sy >= part.y1 && sy < part.y2;
                int in_np = nx >= np.x1 && nx < np.x2 && ny >= np.y1 && ny < np.y2;
                assert(inside == in_np);
                assert(dst[ny * (dw + 3) + nx] == (inside ? src[sy * sw + sx] : 0x55555555u));
            }
        }
    }
    /* 2. Letterboxed mirrored copy on a turned output: 8x6 picture into a native 10x12 panel turned 270
     * (picture-orientation 12x10, fit 12x9 at ty=0..9, black letterbox at ty=9 -> nx=0). */
    uint32_t lsrc[8 * 6], ldst[10 * 12];
    for (uint32_t y = 0; y < 6; y++)
        for (uint32_t x = 0; x < 8; x++)
            lsrc[y * 8 + x] = 0x00200000u | (y << 8) | x;
    memset(ldst, 0xCC, sizeof ldst);
    struct drm_clip_rect lfit = fit_rect(8, 6, 12, 10);
    struct drm_clip_rect lnc = copy_picture((uint8_t *)ldst, 10 * 4, 10, 12, lsrc, 8, 6,
                                            (struct drm_clip_rect){ 0, 0, 8, 6 }, 3);
    assert(lnc.x1 == 0 && lnc.y1 == 0 && lnc.x2 == 10 && lnc.y2 == 12);
    for (uint32_t ny = 0; ny < 12; ny++) {
        for (uint32_t nx = 0; nx < 10; nx++) {
            double u = (nx + 0.5) / 10.0, v = (ny + 0.5) / 12.0;
            monitor_transform_point(3, &u, &v);
            uint32_t tx = (uint32_t)(u * 12.0), ty = (uint32_t)(v * 10.0);
            uint32_t want = 0;
            if (tx >= lfit.x1 && tx < lfit.x2 && ty >= lfit.y1 && ty < lfit.y2) {
                uint32_t sx = (tx - lfit.x1) * 8 / (lfit.x2 - lfit.x1);
                uint32_t sy = (ty - lfit.y1) * 6 / (lfit.y2 - lfit.y1);
                want = lsrc[sy * 8 + sx];
            }
            assert(ldst[ny * 10 + nx] == want);
        }
    }
    free(src);
    free(dst);
    puts("PASS rotated scanout matches monitor_transform_point for transforms 0..3 (1:1 tiled, clipped, letterboxed)");

    /* 3. Lifecycle: panel orientation default (eDP-1 8x6 turned 270 -> canvas 6x8),
     * logical size swap in screen_places and extended screen_output_get, and HW/SW cursors. */
    snprintf(test_font, sizeof test_font, "%s", "/tmp/test-screen-font-XXXXXX");
    write_test_font();
    internal_panel_orient = 3; /* Right Side Up -> transform 3 (270) */
    external_panel_orient = 1; /* Left Side Up -> transform 1 (90) */
    internal_conf_transform = -1;
    external_conf_transform = -1;
    single_output = 0;
    assert(screen_take(8) && noutputs == 2);
    assert(outputs[0].transform == 3 && outputs[1].transform == 1);
    assert(drawing_surface->width == 6 && drawing_surface->height == 8); /* eDP-1 native 8x6 turned 270 -> 6x8 picture */
    struct screen_output out0;
    assert(screen_output_get(0, &out0) == 0 && out0.transform == 3 && out0.width == 6 && out0.height == 8);
    struct screen_output places[4];
    assert(screen_places(places, 4) == 2);
    assert(places[0].width == 6 && places[0].height == 8 && places[0].transform == 3);
    assert(places[1].x == 6 && places[1].width == 10 && places[1].height == 12 && places[1].transform == 1);

    /* Hardware cursor on a turned output: BO pixels, hotspot, and move position turn to match. */
    screen_cursor_move(1, 2);
    screen_cursor_visible(1);
    assert(!outputs[0].soft_cursor && !outputs[1].soft_cursor);
    assert(cursor_bo[3].handle != 0 && cursor_bo[1].handle != 0);
    /* Verify rotated BO pixels for transform 3 against cursor_image. */
    struct cursor_box box3 = cursor_place(&outputs[0]);
    int cw3 = box3.w, ch3 = box3.h, hx3 = box3.hot_x, hy3 = box3.hot_y;
    assert(cw3 == cursor_h && ch3 == cursor_w);
    const uint32_t *bo3 = (const uint32_t *)cursor_bo[3].map;
    for (int ny = 0; ny < ch3; ny++) {
        for (int nx = 0; nx < cw3; nx++) {
            double u = (nx + 0.5) / (double)cw3, v = (ny + 0.5) / (double)ch3;
            monitor_transform_point(3, &u, &v);
            int sx = (int)(u * (double)cursor_w), sy = (int)(v * (double)cursor_h);
            assert(bo3[ny * (int)cursor_bo_side[3] + nx] == cursor_image[sy * cursor_w + sx]);
        }
    }
    /* Move single rotated output and check DRM_IOCTL_MODE_CURSOR2 coordinates. */
    screen_cursor_visible(0);
    screen_release();
    single_output = 1;
    assert(screen_take(8) && noutputs == 1 && outputs[0].transform == 3 && drawing_surface->width == 6 && drawing_surface->height == 8);
    screen_cursor_move(1, 2); /* picture (1,2) in 6x8 -> native (8-1-2, 1) = (5, 1) */
    screen_cursor_visible(1);
    assert(cursor_last_handle == cursor_bo[3].handle);
    assert(cursor_last_hot_x == hx3 && cursor_last_hot_y == hy3);
    assert(cursor_last_x == 5 - hx3 && cursor_last_y == 1 - hy3);
    screen_cursor_visible(0);

    /* Software cursor on a turned output: placed around native (5, 1) and cleanly erased. */
    no_cursor_plane = 1;
    screen_fill_px(0, 0, 6, 8, 0x001020u);
    screen_flush();
    screen_cursor_move(1, 2);
    screen_cursor_visible(1);
    assert(outputs[0].soft_cursor);
    /* Hotspot of arrow is (0, 0) -> turned (3) hotspot is (cursor_h - 1, 0), so
     * native hotspot pixel (5, 1) has the opaque black tip (0x000000). */
    assert(*(uint32_t *)(outputs[0].map + 1 * outputs[0].pitch + 5 * 4) == 0x000000u);
    screen_cursor_visible(0);
    assert(*(uint32_t *)(outputs[0].map + 1 * outputs[0].pitch + 5 * 4) == 0x001020u);
    no_cursor_plane = 0;

    /* monitors.conf override takes precedence over kernel panel orientation. */
    internal_conf_transform = 2;
    assert(screen_rescale() == 1 && outputs[0].transform == 2 && drawing_surface->width == 8 && drawing_surface->height == 6);
    assert(screen_output_get(0, &out0) == 0 && out0.transform == 2 && out0.width == 8 && out0.height == 6);
    /* Turned in place (180 -> 0, the picture's size unchanged): every pixel goes
     * out again; none is skipped as already shown. Picture (0, 0) is native (7, 5)
     * at 180 and native (0, 0) at 0. */
    screen_fill_px(0, 0, 8, 6, 0x00a000u);
    screen_fill_px(0, 0, 1, 1, 0x0000b0u);
    screen_flush();
    assert(*(uint32_t *)(outputs[0].map + 5 * outputs[0].pitch + 7 * 4) == 0x0000b0u);
    internal_conf_transform = 0;
    assert(screen_rescale() == 1 && outputs[0].transform == 0 && drawing_surface->width == 8 && drawing_surface->height == 6);
    screen_flush();
    assert(*(uint32_t *)outputs[0].map == 0x0000b0u);
    assert(*(uint32_t *)(outputs[0].map + 5 * outputs[0].pitch + 7 * 4) == 0x00a000u);

    /* Extended mode with rotated outputs swaps logical and surface sizes. */
    screen_release();
    single_output = 0;
    extended_conf = 1;
    internal_scale = 1.0;
    external_scale = 2.0;
    internal_conf_transform = 3; /* eDP-1 8x6 @1 -> 6x8 */
    external_conf_transform = 1; /* HDMI-A-0 12x10 @2 -> 5x6 logical, 10x12 surface */
    assert(screen_extended(1) == 1 && screen_take(8) && screen_output_count() == 2);
    struct screen_output einfo[2];
    assert(screen_output_get(0, &einfo[0]) == 0 && screen_output_get(1, &einfo[1]) == 0);
    assert(einfo[0].transform == 3 && einfo[0].width == 6 && einfo[0].height == 8 &&
           einfo[0].pixel_width == 6 && einfo[0].pixel_height == 8);
    assert(einfo[1].transform == 1 && einfo[1].x == 6 && einfo[1].width == 5 && einfo[1].height == 6 &&
           einfo[1].pixel_width == 10 && einfo[1].pixel_height == 12);
    screen_release();
    assert(screen_extended(0) == 1);
    while (surfaces) {
        struct output_surface *next = surfaces->next;
        free(surfaces->pixels); free(surfaces->presented); free(surfaces->psf.data); free(surfaces);
        surfaces = next;
    }
    extended_conf = 0;
    internal_panel_orient = external_panel_orient = -1;
    internal_conf_transform = external_conf_transform = -1;
    drawing_surface = &mirrored;
    free(drawing_surface->pixels);
    drawing_surface->pixels = NULL;
    drop_presented(drawing_surface);
    unlink(test_font);
    snprintf(test_font, sizeof test_font, "%s", "/tmp/test-screen-font-XXXXXX"); /* mkstemp's template again */
    puts("PASS rotation lifecycle: panel orientation default, monitors.conf override, logical swap, HW/SW cursors, "
         "a turn in place repaints every pixel");
}

static int maximum(const struct output *list, int index, uint32_t used)
{
    if (index == 3) return 0;
    int best = maximum(list, index + 1, used);
    for (uint32_t k = 0; k < 3; k++) {
        uint32_t bit = 1u << k;
        if ((list[index].possible_crtcs & bit) && !(used & bit)) {
            int n = 1 + maximum(list, index + 1, used | bit);
            if (n > best) best = n;
        }
    }
    return best;
}

static void test_matching(void)
{
    uint32_t crtcs[] = { 201, 202, 203 };
    for (uint32_t masks = 0; masks < 512; masks++) {
        struct output list[3] = { 0 };
        uint32_t owners[32];
        for (unsigned k = 0; k < 32; k++) owners[k] = UINT32_MAX;
        for (unsigned i = 0; i < 3; i++) {
            list[i].possible_crtcs = (masks >> (i * 3)) & 7;
            list[i].preferred_crtc = 201;
        }
        int expected = maximum(list, 0, 0), count = 0;
        for (unsigned i = 0; i < 3; i++) {
            uint32_t seen = 0;
            count += match_output(list, i, crtcs, 3, owners, &seen);
        }
        assert(count == expected);
        uint32_t used = 0;
        for (unsigned i = 0; i < 3; i++) {
            if (!list[i].crtc_id) continue;
            uint32_t bit = 1u << (list[i].crtc_id - 201);
            assert((list[i].possible_crtcs & bit) && !(used & bit));
            used |= bit;
        }
    }
    struct output high = { .possible_crtcs = 1u << 31 };
    uint32_t all[32], owners[32], seen = 0;
    for (unsigned i = 0; i < 32; i++) { all[i] = i + 1; owners[i] = UINT32_MAX; }
    assert(match_output(&high, 0, all, 32, owners, &seen) && high.crtc_id == 32);
}

/* A combining mark takes no cell (base_unicode_char_cells 0): "a", U+0301,
 * "b" covers two cells, as ui_cells counts it. The layout is put back. */
static void combining_mark_cells(void)
{
    int cols_was = drawing_surface->cols, rows_was = drawing_surface->rows;
    uint32_t top_was = drawing_surface->top, bar_was = drawing_surface->bar_h;
    struct drm_clip_rect dirty_was = drawing_surface->dirty;
    layout(drawing_surface);
    drawing_surface->dirty = (struct drm_clip_rect){ 0 };
    screen_text(0, 0, "a\xcc\x81" "b", 0xFFFFFF, 0);
    assert(drawing_surface->dirty.x1 == 0 && drawing_surface->dirty.x2 == 2 * drawing_surface->glyph_w);
    screen_fill_px(0, 0, (int)drawing_surface->width, (int)drawing_surface->height, 0);
    drawing_surface->cols = cols_was;
    drawing_surface->rows = rows_was;
    drawing_surface->top = top_was;
    drawing_surface->bar_h = bar_was;
    drawing_surface->dirty = dirty_was;
    puts("PASS a combining mark is drawn in no cell of its own");
}

static void test_lifecycle(void)
{
    write_test_font();
    assert(prepare_outputs(7, PROBE_FORCE) == NULL && drawing_surface->glyph_w == 2 && drawing_surface->glyph_h == 2 && drawing_surface->scale == 1.0);
    assert(drawing_surface->bar_h == 3 && drawing_surface->top == 1 && drawing_surface->cols == 4); /* one and a half rows of the 2x2 font */
    assert(noutputs == 2 && outputs[0].conn_id == 102 && outputs[0].crtc_id == 201);
    assert(outputs[1].conn_id == 101 && outputs[1].crtc_id == 202);
    assert(drawing_surface->width == 8 && drawing_surface->height == 6);
    uint32_t *saved = drawing_surface->pixels;
    drawing_surface->pixels[0] = 0x123456;
    assert(show(7) == NULL && sets == 2 && frames == 2 && mappings == 2);
    assert(*(uint32_t *)outputs[0].map == 0x123456);
    dirties = 0;
    drawing_surface->pixels[1 * drawing_surface->width + 1] = 0x654321;
    touch(1, 1, 2, 2);
    screen_flush();
    /* Scaled output 1 (8x6 -> 12x10, fit 12x9 at y=0..9) clips DIRTYFB to the mapped sub-rect. */
    assert(dirties == 2 && clips[0].x1 == 1 && clips[0].x2 == 2);
    assert(clips[1].x1 == 2 && clips[1].x2 == 3 && clips[1].y1 == 2 && clips[1].y2 == 3);
    uint32_t lessee;
    assert(screen_lend_outputs(NULL, 0, &lessee) == 9 && lessee == 42 && lease_counts[0] == 4);
    dirties = 0;
    touch(0, 0, 1, 1);
    screen_flush();
    assert(dirties == 0 && drawing_surface->dirty.x1 != drawing_surface->dirty.x2);
    int previous_sets = sets;
    assert(screen_take_back(lessee) == 0);
    assert(sets == previous_sets && dirties == 0 && !lent); /* what the program showed stays */
    assert(screen_show() == 0 && sets == previous_sets + 2 && dirties == 0);
    lease_calls = 0;
    reject_multi = 1;
    assert(screen_lend_outputs(NULL, 0, &lessee) == 9 && lessee == 42);
    assert(lease_calls == 2 && lease_counts[0] == 4 && lease_counts[1] == 2);
    screen_take_back(lessee);
    screen_release();
    assert(!outputs && !noutputs && !buffers && !frames && !mappings && closes == 1);
    assert(drawing_surface->pixels == saved && drawing_surface->pixels[0] == 0); /* our page is not kept past a lease */
    drawing_surface->pixels[0] = 0x123456;
    assert(screen_take(8));
    assert(drawing_surface->pixels == saved && drawing_surface->width == 8 && drawing_surface->height == 6);
    screen_release();
    /* Topology errors cleanly fail; an individual output error preserves
     * the other scanout, whether the first or second allocation failed. */
    fail_request = DRM_IOCTL_MODE_GETRESOURCES;
    for (int nth = 1; nth <= 2; nth++) {
        fail_at = nth; request_calls = 0;
        assert(!screen_take(8));
        assert(!outputs && !noutputs && card == -1 && !buffers && !frames && !mappings);
    }
    unsigned long requests[] = { DRM_IOCTL_MODE_CREATE_DUMB, DRM_IOCTL_MODE_ADDFB,
                                DRM_IOCTL_MODE_MAP_DUMB, DRM_IOCTL_MODE_SETCRTC };
    for (unsigned i = 0; i < sizeof requests / sizeof requests[0]; i++) {
        for (int nth = 1; nth <= 2; nth++) {
            fail_request = requests[i]; fail_at = nth; request_calls = 0;
            assert(screen_take(8));
            int expected = requests[i] == DRM_IOCTL_MODE_SETCRTC ? 2 : 1;
            assert(noutputs == (uint32_t)expected && buffers == expected && frames == expected && mappings == expected);
            assert(drawing_surface->pixels == saved && drawing_surface->pixels[0] == 0x123456);
            screen_release();
            assert(!outputs && !noutputs && card == -1 && !buffers && !frames && !mappings);
        }
    }
    fail_request = 0;
    fail_map = 1;
    for (int nth = 1; nth <= 2; nth++) {
        fail_at = nth; request_calls = 0;
        assert(screen_take(8) && noutputs == 1);
        screen_release();
        assert(!outputs && !noutputs && card == -1 && !buffers && !frames && !mappings);
    }
    fail_map = 0;
    assert(screen_take(8));
    screen_release();
    /* A different output resizes the canvas; an unchanged one keeps it. */
    single_output = 1;
    assert(screen_take(8) && noutputs == 1 && outputs[0].conn_id == 102);
    lease_calls = 0;
    assert(screen_lend_outputs(NULL, 0, &lessee) == 9 && lease_calls == 1 && lease_counts[0] == 2);
    screen_take_back(lessee);
    screen_release();
    single_output = 0;
    external_only = disconnected = 1;
    assert(screen_take(8) && noutputs == 1 && outputs[0].conn_id == 101);
    assert(outputs[0].mode.hdisplay == 12 && drawing_surface->width == 12 && drawing_surface->height == 10);
    assert(drawing_surface->cols == 6 && drawing_surface->rows == 4 && drawing_surface->bar_h == 3 && drawing_surface->pixels[0] == 0);
    saved = drawing_surface->pixels;
    drawing_surface->pixels[0] = 0x654321;
    screen_release();
    assert(screen_take(8) && drawing_surface->pixels == saved && drawing_surface->pixels[0] == 0x654321);
    screen_release();
    external_only = disconnected = 0;
    assert(screen_refresh() == 1 && card == 7 && noutputs == 2);
    assert(drawing_surface->width == 8 && drawing_surface->height == 6 && drawing_surface->cols == 4 && drawing_surface->rows == 2 && drawing_surface->pixels[0] == 0);
    saved = drawing_surface->pixels;
    puts("PASS canvas follows the leased output size and preserves unchanged geometry");
    screen_release();
    external_only = disconnected = 1;
    snprintf(font_fallback, sizeof font_fallback, "%s", "/nonexistent/font.psf");
    drawing_surface->scale = 2; /* another scale: only then is the font read again */
    assert(!screen_take(8) && drawing_surface->width == 8 && drawing_surface->height == 6 && drawing_surface->pixels == saved && card == -1);
    snprintf(font_fallback, sizeof font_fallback, "%s", test_font);
    assert(screen_take(8) && drawing_surface->width == 12 && drawing_surface->height == 10);
    screen_release();
    external_only = disconnected = 0;
    assert(screen_take(8) && drawing_surface->width == 8 && drawing_surface->height == 6);
    saved = drawing_surface->pixels;
    puts("PASS failed resize keeps the old canvas; a later take can retry safely");
    lease_calls = 0; reject_multi = 0;
    assert(screen_lend_outputs(NULL, 0, &lessee) == 9 && active_lessee == 42);
    master_busy = 1;
    assert(screen_take_back(lessee) == -1 && active_lessee == 0 && lent == 0);
    master_busy = 0;
    assert(screen_refresh() == 1);
    screen_release();
    /* rc.conf's internal_screen: that output comes first. */
    named_internal = "HDMI-A-0";
    assert(screen_take(8) && strcmp(outputs[0].name, "HDMI-A-0") == 0);
    assert(outputs[0].internal && !outputs[1].internal);
    screen_release();
    named_internal = NULL;
    /* A scale for the first output: the font stays when no larger one can be
     * read, and the bar stays one and a half of its rows; the picture is
     * cleared. */
    scale_lines = 1;
    assert(screen_take(8) && strcmp(outputs[0].name, "eDP-1") == 0);
    assert(strcmp(outputs[1].name, "HDMI-A-0") == 0);
    assert(drawing_surface->scale == 1.5 && drawing_surface->bar_h == 3 && drawing_surface->pixels[0] == 0);
    assert(screen_rescale() == 0);
    /* The cursor: one buffer on each output's cursor plane, moved alone; a
     * scaled output gets it where the picture is fitted. Hidden, it is taken
     * off; it is not put on before it is wanted. */
    cursor_calls = 0; /* a take takes off what the last program left there */
    screen_cursor_visible(1);
    assert(cursor_calls == 2 && cursor_bo[0].handle && cursor_bo[0].map && !outputs[0].soft_cursor);
    screen_cursor_move(3, 2);
    assert(cursor_calls == 4);
    assert(cursor_last_x == 4 - hot_x && cursor_last_y == 3 - hot_y); /* HDMI 12x10: 8x6 fitted as 12x9 */
    screen_cursor_visible(0);
    assert(cursor_calls == 6);
    /* No cursor plane: blended into the scanout, the picture put back. */
    no_cursor_plane = 1;
    screen_cursor_move(0, 0); /* hidden: only remembered; its white fill is in view */
    assert(cursor_calls == 6);
    screen_cursor_visible(1);
    assert(outputs[0].soft_cursor && outputs[0].cursor_at.x1 != outputs[0].cursor_at.x2);
    int white = 0;
    for (uint32_t y = 0; y < 6; y++)
        for (uint32_t x = 0; x < 8; x++)
            white += *(uint32_t *)(outputs[0].map + y * outputs[0].pitch + x * 4) == 0xFFFFFF;
    assert(white > 0);
    screen_cursor_visible(0);
    white = 0;
    for (uint32_t y = 0; y < 6; y++)
        for (uint32_t x = 0; x < 8; x++)
            white += *(uint32_t *)(outputs[0].map + y * outputs[0].pitch + x * 4) == 0xFFFFFF;
    assert(white == 0 && outputs[0].cursor_at.x1 == outputs[0].cursor_at.x2);
    no_cursor_plane = 0;
    /* Text above 32 pixels (18 x 2.25 = 40.5): Terminus 20, each pixel 2x2;
     * at 12 pixels (18 x 0.65, below any scale settings offers) the normal
     * one, as there is no bold. */
    /* The text row at settings' scales, the nearest Terminus to 18 x the
     * scale (the shared display's bar and overlays follow it too). */
    static const struct { double scale; int px; } rows[] = {
        { 0.75, 14 }, { 1.0, 18 }, { 1.25, 24 }, { 1.5, 28 }, { 1.75, 32 },
        { 2.0, 36 }, { 2.25, 40 }, { 2.5, 44 }, { 2.75, 48 }, { 3.0, 56 },
    };
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++)
        assert(text_px(rows[i].scale) == rows[i].px);
    serve_terminus = 1;
    nasked = 0;
    assert(scaled_font(drawing_surface, 2.25) == NULL && drawing_surface->glyph_mag == 2 && drawing_surface->glyph_w == 4 && drawing_surface->glyph_h == 4);
    assert(nasked == 1 && strstr(asked[0], "/ter-u20b.psf"));
    uint32_t top_was = drawing_surface->top;
    drawing_surface->top = 0;
    screen_text(0, 0, "A", 0xFFFFFF, 0);
    drawing_surface->top = top_was;
    for (uint32_t y = 0; y < 4; y++)
        for (uint32_t x = 0; x < 4; x++)
            assert(drawing_surface->pixels[y * drawing_surface->width + x] == ((x < 2) == (y < 2) ? 0xFFFFFFu : 0u));
    nasked = 0;
    assert(scaled_font(drawing_surface, 0.65) == NULL && drawing_surface->glyph_mag == 1 && drawing_surface->glyph_w == 2 && drawing_surface->glyph_h == 2);
    assert(nasked == 2 && strstr(asked[0], "/ter-u12b.psf") && strstr(asked[1], "/ter-u12n.psf"));
    combining_mark_cells();
    serve_terminus = 0;
    scale_lines = 0;
    saved = drawing_surface->pixels;
    assert(screen_extended(1) == 1 && screen_is_extended() && screen_output_count() == 2);
    assert(screen_output_current() == 0);
    extended_conf = 1;
    assert(screen_rescale() == 1);
    struct screen_output info[2];
    assert(screen_output_get(0, &info[0]) == 0 && screen_output_get(1, &info[1]) == 0);
    assert(!strcmp(info[0].name, "eDP-1") && info[0].pixel_width == 8 && info[0].pixel_height == 6);
    assert(info[0].x == 0 && info[0].y == 0 && info[0].width == 8 && info[0].height == 6 && info[0].scale == 1);
    assert(info[1].x == 8 && info[1].y == 0 && info[1].width == 6 && info[1].height == 5 && info[1].scale == 2);
    assert(screen_output_select(0) == 0);
    screen_fill_px(0, 0, 8, 6, 0x123456);
    assert(screen_output_select(1) == 0 && screen_output_current() == 1 && screen_cols() == info[1].cols);
    screen_fill_px(0, 0, 12, 10, 0x654321);
    screen_flush();
    assert(*(uint32_t *)outputs[0].map == 0x123456 && *(uint32_t *)outputs[1].map == 0x654321);
    assert(outputs[0].surface != outputs[1].surface && outputs[0].surface->pixels != outputs[1].surface->pixels);
    assert(screen_output_select(0) == 1);
    dirties = 0;
    screen_fill_px(2, 2, 1, 1, 0xAABBCC);
    screen_flush();
    assert(dirties == 1 && clips[0].x1 == 2 && clips[0].x2 == 3 && clips[0].y1 == 2 && clips[0].y2 == 3);
    assert(*(uint32_t *)(outputs[0].map + outputs[0].pitch * 2 + 8) == 0xAABBCC);
    assert(*(uint32_t *)outputs[1].map == 0x654321);
    assert(screen_output_select(1) == 0);
    int local_x, local_y;
    assert(screen_output_at(9, 2, &local_x, &local_y) == 1 && local_x == 2 && local_y == 4);
    assert(screen_output_at(13, 5, NULL, NULL) == -1);
    int projected_x = 13, projected_y = 5;
    screen_output_project(&projected_x, &projected_y);
    assert(projected_x == 13 && projected_y == 4);
    positioned = 1;
    assert(screen_rescale() == 1 && screen_output_get(0, &info[0]) == 0 && screen_output_get(1, &info[1]) == 0);
    assert(info[0].x == -8 && info[1].x == 3 && info[1].y == 2);
    assert(screen_output_at(0, 3, NULL, NULL) == -1);
    projected_x = 0; projected_y = 3;
    screen_output_project(&projected_x, &projected_y);
    assert(projected_x == -1 && projected_y == 3);
    positioned = 0;
    assert(screen_rescale() == 1);
    puts("PASS extended outputs have distinct native canvases, per-output scale and gap-safe signed coordinates");
    uint32_t *first_pixels = outputs[0].surface->pixels, *second_pixels = outputs[1].surface->pixels;
    /* Extended mode prefers hardware cursor planes per output and falls back to software when unavailable. */
    screen_cursor_move(1, 1);
    screen_cursor_visible(1);
    assert(!outputs[0].soft_cursor && !outputs[1].soft_cursor && cursor_output == 0);
    assert(outputs[0].cursor_at.x1 == outputs[0].cursor_at.x2 && outputs[1].cursor_at.x1 == outputs[1].cursor_at.x2);
    screen_cursor_move(9, 1);
    assert(cursor_output == 1 && !outputs[1].soft_cursor);
    screen_cursor_visible(0);
    assert(cursor_output == -1);
    no_cursor_plane = 1;
    screen_cursor_move(1, 1);
    screen_cursor_visible(1);
    assert(outputs[0].soft_cursor && outputs[0].cursor_at.x1 != outputs[0].cursor_at.x2);
    assert(outputs[1].cursor_at.x1 == outputs[1].cursor_at.x2);
    screen_cursor_move(9, 1);
    assert(outputs[0].cursor_at.x1 == outputs[0].cursor_at.x2);
    assert(outputs[1].cursor_at.x1 != outputs[1].cursor_at.x2);
    assert(*(uint32_t *)outputs[0].map == 0x123456);
    screen_cursor_visible(0);
    assert(outputs[1].cursor_at.x1 == outputs[1].cursor_at.x2);
    no_cursor_plane = 0;
    screen_release();
    assert(screen_take(8) && noutputs == 2 && outputs[0].surface->pixels == first_pixels &&
           outputs[1].surface->pixels == second_pixels);
    assert(*(uint32_t *)outputs[0].map == 0x123456 && *(uint32_t *)outputs[1].map == 0x654321);
    screen_release();
    single_output = 1;
    assert(screen_take(8) && screen_output_count() == 1 && outputs[0].surface->pixels == first_pixels);
    screen_release();
    single_output = 0;
    assert(screen_take(8) && screen_output_count() == 2 && outputs[1].surface->pixels == second_pixels);
    screen_release();
    /* The second output's canvas cannot be made (a new scale, and no font
     * for it): that output is dropped, never shown without a canvas. */
    external_scale = 3.0;
    snprintf(font_fallback, sizeof font_fallback, "%s", "/nonexistent/font.psf");
    assert(screen_take(8) && screen_output_count() == 1 && !strcmp(outputs[0].name, "eDP-1"));
    assert(outputs[0].surface && outputs[0].surface->pixels == first_pixels);
    assert(screen_output_get(1, &info[1]) == -1 && screen_output_select(1) == -1);
    assert(screen_output_select(0) == 0 && screen_output_current() == 0);
    screen_fill_px(0, 0, 1, 1, 0x112233);
    screen_flush();
    assert(*(uint32_t *)outputs[0].map == 0x112233);
    assert(screen_output_at(9, 1, NULL, NULL) == -1);
    projected_x = 9; projected_y = 1;
    screen_output_project(&projected_x, &projected_y);
    assert(projected_x == 7 && projected_y == 1);
    screen_release();
    /* No output's canvas can be made: the take fails and leaves no output. */
    internal_scale = 1.5;
    assert(!screen_take(8) && screen_output_count() == 0 && !outputs && card == -1);
    assert(screen_output_select(0) == -1 && screen_output_current() == -1);
    screen_fill_px(0, 0, 1, 1, 0x445566);
    screen_flush();
    internal_scale = 1.0;
    external_scale = 2.0;
    snprintf(font_fallback, sizeof font_fallback, "%s", test_font);
    assert(screen_take(8) && screen_output_count() == 2 && outputs[0].surface->pixels == first_pixels &&
           outputs[1].surface->pixels == second_pixels);
    screen_release();
    puts("PASS extended outputs whose canvas cannot be made are dropped, never selected without one");
    assert(screen_extended(0) == 1 && !screen_is_extended() && drawing_surface->pixels == saved);
    assert(screen_output_current() == -1);
    extended_conf = 0;
    while (surfaces) {
        struct output_surface *next = surfaces->next;
        free(surfaces->pixels); free(surfaces->presented); free(surfaces->psf.data); free(surfaces);
        surfaces = next;
    }
    puts("PASS extended cursor belongs to one output and canvases survive lease release and hotplug");
    drawing_surface = &mirrored;
    free(drawing_surface->pixels);
    drawing_surface->pixels = NULL;
    drop_presented(drawing_surface);
    unlink(test_font);
}

static void test_present_diff(void)
{
    snprintf(test_font, sizeof test_font, "%s", "/tmp/test-screen-font-XXXXXX");
    write_test_font();
    assert(screen_take(8) && noutputs == 2 && drawing_surface->width == 8 && drawing_surface->height == 6);
    /* Initial full draw populates presented snapshot. */
    dirties = 0;
    screen_fill_px(0, 0, 8, 6, 0x101820);
    screen_flush();
    assert(dirties == 2 && clips[0].x1 == 0 && clips[0].y1 == 0 && clips[0].x2 == 8 && clips[0].y2 == 6);
    assert(drawing_surface->presented_valid && drawing_surface->presented != NULL);

    /* Identical full-frame redraw skips copy and DIRTYFB completely. */
    dirties = 0;
    screen_fill_px(0, 0, 8, 6, 0x101820);
    screen_flush();
    assert(dirties == 0 && drawing_surface->dirty.x1 == drawing_surface->dirty.x2);

    /* Full-frame fill + single-row / single-cell change tightens clip in both Y and X. */
    dirties = 0;
    screen_fill_px(0, 0, 8, 6, 0x101820);
    screen_text(2, 1, "A", 0xFFFFFF, 0x101820); /* cell col=2 (x=4..6), row=1 (y=top+2=3..5) */
    screen_flush();
    assert(dirties == 2);
    /* 'A' sets (4,3) and (5,4) to 0xFFFFFF while other pixels stay 0x101820.
     * Output 1 scales 8x6 -> 12x9 (fit y=0..9) and clips DIRTYFB to the mapped sub-rect. */
    assert(clips[0].x1 == 4 && clips[0].y1 == 3 && clips[0].x2 == 6 && clips[0].y2 == 5);
    assert(clips[1].x1 == 6 && clips[1].y1 == 5 && clips[1].x2 == 9 && clips[1].y2 == 8);
    assert(*(uint32_t *)(outputs[0].map + 3 * outputs[0].pitch + 4 * 4) == 0xFFFFFF);
    assert(*(uint32_t *)(outputs[0].map + 4 * outputs[0].pitch + 5 * 4) == 0xFFFFFF);

    /* Identical full redraw of the new content again emits zero DIRTYFBs. */
    dirties = 0;
    screen_fill_px(0, 0, 8, 6, 0x101820);
    screen_text(2, 1, "A", 0xFFFFFF, 0x101820);
    screen_flush();
    assert(dirties == 0);

    /* Reverting the pixel updates scanout and tightens to the changed pixel only. */
    dirties = 0;
    screen_fill_px(0, 0, 8, 6, 0x101820);
    screen_flush();
    assert(dirties == 2 && clips[0].x1 == 4 && clips[0].y1 == 3 && clips[0].x2 == 6 && clips[0].y2 == 5);
    assert(*(uint32_t *)(outputs[0].map + 3 * outputs[0].pitch + 4 * 4) == 0x101820);

    /* Reclaiming from a lease or refreshing invalidates the snapshot and flushes. */
    uint32_t lessee = 0;
    lease_calls = 0;
    reject_multi = 0;
    assert(screen_lend_outputs(NULL, 0, &lessee) == 9);
    dirties = 0;
    int previous_sets = sets;
    screen_fill_px(0, 0, 8, 6, 0x101820);
    assert(screen_take_back(lessee) == 0 && !drawing_surface->presented_valid);
    screen_flush();
    assert(sets == previous_sets + 2 && *(uint32_t *)outputs[1].map == 0x101820);

    /* Returning from a dmabuf scanout forces a full flush even when shadow pixels match. */
    outputs[0].dmabuf_fb_id = 9999;
    frames++; /* mock RMFB decrements frames */
    dirties = 0;
    screen_fill_px(0, 0, 8, 6, 0x101820);
    screen_flush();
    assert(outputs[0].dmabuf_fb_id == 0 && dirties == 2);
    assert(clips[0].x1 == 0 && clips[0].y1 == 0 && clips[0].x2 == 8 && clips[0].y2 == 6);

    /* Hover frame transition forces scanout repaint even with unchanged shadow pixels. */
    char *desk_fields[] = { "eDP-1", "0", "0", "8", "6", "HDMI-A-0", "8", "0", "12", "10" };
    screen_desk(desk_fields, 10);
    dirties = 0;
    screen_hover(1);
    assert(dirties == 1 && *(uint32_t *)outputs[1].map == HOVER_GREEN);
    dirties = 0;
    screen_hover(-1);
    assert(dirties == 1 && *(uint32_t *)outputs[1].map == 0x101820);
    assert(*(uint32_t *)(outputs[1].map + 9 * outputs[1].pitch) == 0); /* letterbox */
    no_cursor_plane = 1;
    screen_cursor_move(0, 0);
    screen_hover(1);
    screen_cursor_visible(1);
    struct output *hovered = &outputs[1];
    assert(hovered->soft_cursor && hovered->cursor_at.x1 == 0 && hovered->cursor_at.y1 == 0 &&
           hovered->cursor_at.x2 > 0 && hovered->cursor_at.y2 > 0);
    screen_cursor_visible(0);
    assert(*(uint32_t *)hovered->map == HOVER_GREEN);
    uint32_t *interior = (uint32_t *)(hovered->map + 5 * hovered->pitch) + 6;
    *interior = 0xA0B0C0;
    screen_hover(-1);
    assert(*(uint32_t *)hovered->map == 0x101820 && *interior == 0xA0B0C0);
    no_cursor_plane = 0;
    ndesk = 0;

    /* Extended mode keeps independent per-output snapshots. */
    assert(screen_extended(1) == 1);
    assert(screen_output_select(0) >= 0);
    screen_fill_px(0, 0, 8, 6, 0x111111);
    assert(screen_output_select(1) == 0);
    screen_fill_px(0, 0, 12, 10, 0x222222);
    dirties = 0;
    screen_flush();
    assert(dirties == 2);

    /* Identical redraw on both extended outputs emits zero DIRTYFBs. */
    assert(screen_output_select(0) == 1);
    screen_fill_px(0, 0, 8, 6, 0x111111);
    assert(screen_output_select(1) == 0);
    screen_fill_px(0, 0, 12, 10, 0x222222);
    dirties = 0;
    screen_flush();
    assert(dirties == 0);

    /* Full redraw on both where only one pixel on output 1 changed flushes only output 1 tightly. */
    assert(screen_output_select(0) == 1);
    screen_fill_px(0, 0, 8, 6, 0x111111);
    assert(screen_output_select(1) == 0);
    screen_fill_px(0, 0, 12, 10, 0x222222);
    screen_fill_px(7, 4, 2, 1, 0xABCDEF);
    dirties = 0;
    screen_flush();
    assert(dirties == 1 && clips[0].x1 == 7 && clips[0].y1 == 4 && clips[0].x2 == 9 && clips[0].y2 == 5);
    assert(*(uint32_t *)(outputs[1].map + 4 * outputs[1].pitch + 7 * 4) == 0xABCDEF);

    screen_release();
    assert(screen_extended(0) == 1);
    while (surfaces) {
        struct output_surface *next = surfaces->next;
        free(surfaces->pixels); free(surfaces->presented); free(surfaces->psf.data); free(surfaces);
        surfaces = next;
    }
    drawing_surface = &mirrored;
    free(drawing_surface->pixels);
    drawing_surface->pixels = NULL;
    drop_presented(drawing_surface);
    unlink(test_font);
    puts("PASS row-wise present diff skips identical frames and tightens dirty rects in mirrored and extended modes");
}

/* The bar between frames, as the Wayland bar does: a status event or the
 * clock's 5 s draws it again and flushes it, an unchanged status draws
 * nothing; its blocks open their programs (the middle button the volume's
 * mixer); PipeWire is held while the bar is on the screen, not after. */
static void test_live_bar(void)
{
    snprintf(test_font, sizeof test_font, "%s", "/tmp/test-screen-font-XXXXXX");
    write_test_font();
    assert(screen_take(8));
    screen_bar("files", NULL);
    assert(snapshot_draws == 1 && drawing_surface->bar.valid && audio_held == 1);
    struct pollfd p[SCREEN_BAR_POLL_MAX];
    int ms, n = screen_bar_poll_prepare(p, SCREEN_BAR_POLL_MAX, &ms);
    assert(ms >= 0 && ms <= 5000);
    for (int i = 0; i < n; i++) p[i].revents = 0;
    int flushed = dirties;
    status_version = 1, status_events = 1;
    screen_bar_poll_dispatch(p, n, 1);
    assert(snapshot_draws == 2 && dirties > flushed && drawing_surface->pixels[0] == 1);
    status_events = 0;
    n = screen_bar_poll_prepare(p, SCREEN_BAR_POLL_MAX, &ms);
    for (int i = 0; i < n; i++) p[i].revents = 0;
    screen_bar_poll_dispatch(p, n, 0);
    assert(snapshot_draws == 2);
    status_version = 2;
    screen_bar_poll_dispatch(NULL, 0, 1); /* a volume key, read at once */
    assert(snapshot_draws == 3 && drawing_surface->pixels[0] == 2);
    test_control_fd = 5;
    assert(screen_osk_pointer(SCREEN_OSK_DOWN, 30, 1, 1) == 1);
    assert(!strcmp(sent[0], "call") && !strcmp(sent[1], "/usr/local/bin/settings") && !strcmp(sent[2], "--page=network"));
    assert(screen_osk_pointer(SCREEN_OSK_MIDDLE, 30, 1, 1) == 0);
    assert(screen_osk_pointer(SCREEN_OSK_MIDDLE, 30, 6, 1) == 1);
    assert(!strcmp(sent[1], "/usr/local/bin/mixer") || !strcmp(sent[2], "--page=devices"));
    test_control_fd = -1;
    screen_release();
    assert(audio_held == 0 && screen_bar_poll_prepare(p, SCREEN_BAR_POLL_MAX, &ms) == 0 && ms == -1);
    unlink(test_font); free(drawing_surface->pixels); drawing_surface->pixels = NULL;
    drop_presented(drawing_surface);
    puts("PASS direct bar: status events and the 5 s clock redraw and flush it between frames, blocks open their programs");
}

/* A program that shows something of tablet mode itself (the lock) is asked to
 * draw again when the status reports a change of it (its watch, and a change
 * from before that watch: test-status-events). */
static void test_tablet_repaint(void)
{
    snprintf(test_font, sizeof test_font, "%s", "/tmp/test-screen-font-XXXXXX");
    write_test_font();
    assert(screen_take(8));
    screen_bar("files", NULL);
    repaints = 0;
    for (int on = 1; on >= 0; on--) {
        struct pollfd p[SCREEN_BAR_POLL_MAX];
        int ms, n = screen_bar_poll_prepare(p, SCREEN_BAR_POLL_MAX, &ms), drawn = snapshot_draws;
        tablet_mode = on;
        status_events = on ? BASE_STATUS_TABLET : BASE_STATUS_AWAKE; /* either bit draws the bar again */
        screen_bar_poll_dispatch(p, n, 1);
        assert(snapshot_draws > drawn && repaints == 2 - on);
    }
    status_events = 0;
    screen_release();
    unlink(test_font); free(drawing_surface->pixels); drawing_surface->pixels = NULL;
    drop_presented(drawing_surface);
    puts("PASS tablet mode: a change of it asks the program to draw again");
}

/* Process 1 (fd 7) and a program (fd 8) in one test: what a process has of
 * its own in screen.c, for the other side. */
static struct side {
    struct output *outputs;
    uint32_t noutputs, lessee;
    int card, lent, extended, selected;
    struct output_surface *surfaces, *drawing, mirrored;
} side = { .card = -1, .drawing = &mirrored, .mirrored = { .glyph_mag = 1, .bar_h = PANEL_H } };
static void other_side(void)
{
    struct side was = { outputs, noutputs, active_lessee, card, lent, extended, selected_output, surfaces, drawing_surface, mirrored };
    outputs = side.outputs; noutputs = side.noutputs; active_lessee = side.lessee; card = side.card; lent = side.lent;
    extended = side.extended; selected_output = side.selected; surfaces = side.surfaces; drawing_surface = side.drawing;
    mirrored = side.mirrored;
    side = was;
}
static void forget_canvases(void)
{
    for (struct output_surface *s; (s = surfaces);) {
        surfaces = s->next;
        free(s->pixels); free(s->presented); free(s->psf.data); free(s);
    }
    free(mirrored.pixels); free(mirrored.psf.data);
    mirrored.pixels = NULL; mirrored.psf.data = NULL; mirrored.drawn = 0;
    drop_presented(&mirrored);
    drawing_surface = &mirrored;
    extended = 0;
}
static void paint(uint32_t rgb)
{
    for (int i = 0; i < screen_output_count(); i++) {
        screen_output_select(i);
        screen_fill_px(0, 0, 12, 10, rgb);
    }
}
static int on_screens(uint32_t rgb) { return *(uint32_t *)outputs[0].map == rgb && *(uint32_t *)outputs[1].map == rgb; }

/* The screens between programs, on a card that says what its CRTCs show. */
static void test_pictures(void)
{
    snprintf(test_font, sizeof test_font, "%s", "/tmp/test-screen-font-XXXXXX");
    write_test_font();
    live = 1;
    memset(crtcs, 0, sizeof crtcs);
    assert(prepare_outputs(7, PROBE_FORCE) == NULL && show(7) == NULL && screen_extended(1) == 1);
    paint(0x111111); /* the boot's page */
    assert(screen_show() == 0 && on_screens(0x111111));
    const uint32_t page[2] = { crtcs[0].fb, crtcs[1].fb };
    sets = darkened = modesets = 0;
    uint32_t lessee, left[2];
    for (int program = 0; program < 3; program++) {
        lease_calls = 0;
        assert(screen_lend_outputs(NULL, 0, &lessee) == 9);
        assert(!outputs[0].surface->drawn && !outputs[1].surface->pixels[0]); /* the page has served */
        memcpy(left, (uint32_t[]){ crtcs[0].fb, crtcs[1].fb }, sizeof left);
        int before = sets;
        other_side();
        extended = 1;
        assert(screen_take(8) && noutputs == 2);
        screen_osk_set(1);
        screen_flush();
        assert(sets == before && crtcs[0].fb == left[0] && crtcs[1].fb == left[1]); /* nothing painted yet */
        paint(0x222222 + (uint32_t)program);
        screen_flush();
        assert(sets == before + 2 && on_screens(0x222222 + (uint32_t)program));
        assert(crtcs[0].fb == outputs[0].fb_id && crtcs[1].fb == outputs[1].fb_id);
        memcpy(left, (uint32_t[]){ crtcs[0].fb, crtcs[1].fb }, sizeof left);
        if (program == 1) { /* it exits without a release; a child it forked does not */
            taker = getpid() + 1;
            leave_picture();
            assert(noutputs == 2);
            taker = getpid();
            leave_picture();
            assert(!noutputs && card == 8);
            card = -1;
        } else screen_release();
        forget_canvases();
        other_side();
        assert(screen_take_back(lessee) == 0);
        assert(screen_refresh() == 1); /* the same outputs */
        assert(sets == before + 2 && crtcs[0].fb == left[0] && crtcs[1].fb == left[1]);
    }
    assert(!darkened && !modesets && !other_cards);
    puts("PASS three programs in turn, one ending without a release: no CRTC off, no mode set, the picture stays until the next is painted");

    paint(0x333333);
    screen_flush();
    assert(crtcs[0].fb == page[0] && crtcs[1].fb == page[1] && on_screens(0x333333) && !darkened && !modesets);
    puts("PASS process 1's page, as drawn now, replaces a program's picture without a mode set");

    /* A display event while the program has the screens. */
    lease_calls = 0;
    assert(screen_lend_outputs(NULL, 0, &lessee) == 9);
    int before = sets;
    assert(screen_changed() == NULL);
    external_only = 0; disconnected = 0; single_output = 1; /* the external connector finds no CRTC */
    assert(!strcmp(screen_changed(), "HDMI-A-0 went"));
    assert(outputs[1].lessee == lessee && noutputs == 2 && sets == before && !darkened);
    lower_resolution = 1; single_output = 0;
    assert(!strcmp(screen_changed(), "eDP-1 has other modes"));
    lower_resolution = 0;
    assert(screen_changed() == NULL && !other_cards);
    puts("PASS a look at the connectors during a lease says what changed, touches nothing and opens no other card");

    assert(screen_take_back(lessee) == 0);
    single_output = 1;
    left[0] = crtcs[0].fb;
    assert(screen_refresh() == 1 && noutputs == 1);
    assert(crtcs[0].fb == left[0] && !crtcs[1].fb && darkened == 1 && !modesets);
    single_output = 0;
    assert(screen_refresh() == 1 && noutputs == 2 && crtcs[0].fb == left[0] && crtcs[1].fb && modesets == 1 && darkened == 1);
    puts("PASS a screen that goes is turned off and one that comes is set up; the other keeps its picture");

    /* The program set the mode monitors.conf has now: our page keeps it. */
    crtcs[0].mode = (struct drm_mode_modeinfo){ .hdisplay = 8, .vdisplay = 6, .vrefresh = 30 };
    modesets = 0;
    assert(screen_take_back(0) == 0 && monitor_mode_millihz(&outputs[0].mode) == 30000);
    paint(0x444444);
    assert(screen_show() == 0 && !modesets && on_screens(0x444444));
    puts("PASS process 1's page follows the mode the last program set");

    /* A program that can show nothing on its lease says so, at the take or at its first picture; one whose
     * lease was revoked in the meantime does not: process 1 knows. */
    lease_calls = 0;
    assert(screen_lend_outputs(NULL, 0, &lessee) == 9);
    other_side();
    test_control_fd = 5;
    memset(sent, 0, sizeof sent);
    lease_gone = 1;
    assert(!screen_take(8) && !sent[0][0]);
    lease_gone = 0;
    snprintf(font_fallback, sizeof font_fallback, "%s", "/nonexistent/font.psf");
    assert(!screen_take(8) && !strcmp(sent[0], "take-failed"));
    snprintf(font_fallback, sizeof font_fallback, "%s", test_font);
    memset(sent, 0, sizeof sent);
    extended = 1;
    assert(screen_take(8) && !sent[0][0]);
    bandwidth_limit = 1;
    paint(0x555555);
    screen_flush();
    assert(outputs[0].refused && outputs[1].refused && !strcmp(sent[0], "take-failed"));
    bandwidth_limit = 0;
    test_control_fd = -1;
    screen_release();
    forget_canvases();
    other_side();
    assert(screen_take_back(lessee) == 0);
    paint(0x666666);
    assert(screen_show() == 0 && on_screens(0x666666)); /* and process 1's page is there for it */
    puts("PASS a lease nothing can be shown on is reported, a revoked one is not");

    no_closefb = 1;
    closefb_lines = 0;
    darkened = 0;
    screen_release();
    assert(darkened == 2 && closefb_lines == 1 && !frames && !buffers && !mappings);
    puts("PASS without CLOSEFB the framebuffers are removed as before, said once");
    forget_canvases();
    direct_osk = (struct osk){ 0 };
    direct_osk_ready = 0;
    live = 0;
    memset(crtcs, 0, sizeof crtcs);
    unlink(test_font);
}

static void check_dock_output(int output, int is_input, void *arg)
{
    int *visits = arg, w, h;
    struct screen_output info;
    assert(screen_output_current() == output && screen_output_get(output, &info) == 0);
    screen_pixels(&w, &h);
    assert(w == info.pixel_width && h == info.pixel_height - (is_input ? screen_osk_height() : 0));
    assert(screen_rows() == info.rows);
    *visits |= 1 << output;
}

static void test_overlay_restore(void)
{
    uint32_t pixels[24];
    for (size_t i = 0; i < sizeof pixels / sizeof *pixels; i++) pixels[i] = 0x123456;
    struct output_surface c = { .pixels = pixels, .width = 6, .height = 4, .dirty = { 0, 0, 6, 4 } };
    const struct cc_rect rects[] = { { 0, 2, 6, 2 }, { 2, 1, 3, 2 } };
    direct_osk.width = 6;
    direct_osk.height = 2;
    unsigned saved = overlay_compose(&c, rects, 0);
    assert(saved == (1u << DIRECT_OVERLAY_COUNT) - 1);
    assert(pixels[2 * 6] == 0xABCDEF);
    assert(pixels[2 * 6 + 2] == 0x102030); /* Control Center above keyboard. */
    overlay_restore(&c, rects, saved);
    for (size_t i = 0; i < sizeof pixels / sizeof *pixels; i++) assert(pixels[i] == 0x123456);
    for (int i = 0; i < DIRECT_OVERLAY_COUNT; i++) {
        free(overlays[i].under);
        overlays[i] = (struct direct_overlay){ 0 };
    }
    puts("PASS direct overlays: composited in display order and restored in reverse without leaking into capture");
}

static void test_dock_osk(void)
{
    snprintf(test_font, sizeof test_font, "%s", "/tmp/test-screen-font-XXXXXX");
    write_test_font();
    test_osk_init(&direct_osk, 1);
    direct_osk_ready = 1;
    osk_fixture = 1;
    assert(screen_take(8));
    struct output_surface *c = drawing_surface;
    int w = c->width, h = c->height, full_rows = screen_rows(), pw, ph;
    screen_fill_px(0, 0, w, h, 0x112233);
    screen_flush();
    int shown = shown_keys, repainted = repaints;
    screen_osk_set(OSK_FULL);
    screen_pixels(&pw, &ph);
    assert(pw == w && ph == h - screen_osk_height() && ph < h);
    assert(c->height == (uint32_t)h && screen_rows() < full_rows && shown_keys == shown + 1);
    struct screen_output info;
    assert(screen_output_get(0, &info) == 0 && info.pixel_height == h && info.rows == screen_rows());
    assert(direct_cc_geometry(c).y + direct_cc_geometry(c).h <= ph);
    screen_fill(0, 0, screen_cols(), full_rows, 0x445566);
    assert(c->pixels[(ph - 1) * w] == 0x445566);
    uint32_t src[] = { 0x123456, 0x789ABC };
    screen_blit(0, ph - 1, 1, 2, src, 1);
    screen_text(0, screen_rows(), "A", 0xFFFFFF, 0xFFFFFF);
    screen_flush();
    assert(c->pixels[(ph - 1) * w] == src[0] && c->pixels[ph * w] == 0x112233);
    assert(*(uint32_t *)(outputs[0].map + ph * outputs[0].pitch) == 0xABCDEF);
    assert(!screen_osk_pointer(SCREEN_OSK_HOVER, 0, 0, ph - 1));
    assert(screen_osk_pointer(SCREEN_OSK_HOVER, 0, 0, ph));
    assert(!screen_osk_pointer(SCREEN_OSK_DOWN, 0, 0, ph - 1));
    assert(screen_osk_pointer(SCREEN_OSK_DOWN, 0, 0, ph) && osk_touches == 1);
    screen_osk_set(OSK_FULL);
    assert(shown_keys == shown + 1 && repaints == repainted);
    screen_osk_set(OSK_BAR);
    assert(screen_osk_height() == 1 && shown_keys == shown + 2);
    direct_take_screenshot(0);
    assert(screenshot_height == (uint32_t)h - 1 && screen_rows() == full_rows && shown_keys == shown + 3);
    assert(*(uint32_t *)(outputs[0].map + (h - 1) * outputs[0].pitch) == 0x112233);

    direct_osk.dock = 0;
    screen_osk_set(OSK_FULL);
    screen_pixels(&pw, &ph);
    assert(ph == h && screen_rows() == full_rows && repaints == repainted + 1);
    screen_fill_px(0, 0, w, h, 0x665544);
    screen_flush();
    assert(c->pixels[(h - 1) * w] == 0x665544);
    assert(*(uint32_t *)(outputs[0].map + (h - 1) * outputs[0].pitch) == 0xABCDEF);
    direct_take_screenshot(0);
    assert(screenshot_height == (uint32_t)h && repaints == repainted + 2 && shown_keys == shown + 3);
    assert(*(uint32_t *)(outputs[0].map + (h - 1) * outputs[0].pitch) == 0x665544);

    assert(screen_extended(1) && screen_output_count() == 2);
    direct_osk.dock = 1;
    screen_osk_set(OSK_FULL);
    shown = shown_keys;
    int visited = 0;
    screen_draw_outputs(0, check_dock_output, &visited);
    assert(visited == 3 && shown_keys == shown);
    visited = 0;
    screen_draw_outputs(1, check_dock_output, &visited);
    assert(visited == 3 && shown_keys == shown + 1 && screen_output_current() == 1);
    screen_flush();
    assert(shown_keys == shown + 1);
    direct_osk.dock = 0;
    direct_osk_emit(&(struct osk_event){ .kind = OSK_EV_ACTION, .action = OSK_ACT_DOCK_TOGGLE }, NULL);
    assert(!drawing_surface->reserved_h && shown_keys == shown + 2);
    /* While locked its keys type, but none leaves the lock or changes the input method. */
    static const enum osk_action guarded[] = { OSK_ACT_HOME, OSK_ACT_LOCK, OSK_ACT_IME_TOGGLE };
    for (int locked = 1; locked >= 0; locked--) {
        screen_set_locked(locked);
        for (size_t i = 0; i < sizeof guarded / sizeof *guarded; i++) {
            int was = injected;
            direct_osk_emit(&(struct osk_event){ .kind = OSK_EV_ACTION, .action = guarded[i] }, NULL);
            assert(injected == was + !locked);
        }
        int was = injected;
        direct_osk_emit(&(struct osk_event){ .kind = OSK_EV_KEY, .key = 'a' }, NULL);
        assert(injected == was + 1);
    }
    puts("PASS direct OSK: Home, Lock and the input method do nothing while the screen is locked");
    screen_osk_set(OSK_HIDDEN);
    screen_release();
    forget_canvases();
    mirrored = (struct output_surface){ .glyph_mag = 1, .bar_h = PANEL_H };
    direct_osk_ready = osk_fixture = 0;
    unlink(test_font);
    puts("PASS direct OSK docks only on the active canvas, clips app paint, redraws once, and preserves Float screenshots");
}

/* The side that sends the picture: its memory, its events. */
static struct engine {
    int mem, event;
    size_t size;
    struct view_screen_header *head;
    uint32_t *px, w, h, pitch; /* pixels a row */
} engine;

static void engine_make(uint32_t w, uint32_t h, uint32_t pitch, int sealed)
{
    size_t size = VIEW_SCREEN_PIXELS + (size_t)pitch * 4 * h;
    int mem = sealed ? base_memfd_sealed("test-view", size, NULL) :
                       memfd_create("test-view", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    int event = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    assert(mem >= 0 && event >= 0 && (sealed || ftruncate(mem, (off_t)size) == 0));
    void *map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, mem, 0);
    assert(map != MAP_FAILED);
    engine = (struct engine){ .mem = mem, .event = event, .size = size, .head = map,
                              .px = (uint32_t *)((uint8_t *)map + VIEW_SCREEN_PIXELS), .w = w, .h = h, .pitch = pitch };
    engine.head->magic = VIEW_SCREEN_MAGIC;
    engine.head->width = w;
    engine.head->height = h;
    engine.head->stride = pitch * 4;
}

static void engine_end(const struct engine *e)
{
    assert(munmap(e->head, e->size) == 0 && close(e->mem) == 0 && close(e->event) == 0);
}

static int view_take(uint32_t w, uint32_t h, double scale)
{
    given[0] = fcntl(engine.mem, F_DUPFD_CLOEXEC, GIVEN);
    given[1] = fcntl(engine.event, F_DUPFD_CLOEXEC, GIVEN);
    assert(given[0] >= GIVEN && given[1] >= GIVEN);
    return screen_take_view("view", given[0], given[1], w, h, scale);
}

static int view_closed(const int fds[2]) { return fcntl(fds[0], F_GETFD) < 0 && fcntl(fds[1], F_GETFD) < 0; }

/* The events since the last look, always at a whole picture. */
static int view_events(void)
{
    uint64_t n = 0;
    assert(!(atomic_load(&engine.head->seq) & 1u));
    return read(engine.event, &n, sizeof n) == (ssize_t)sizeof n ? (int)n : 0;
}

static uint32_t view_at(uint32_t x, uint32_t y) { return engine.px[y * engine.pitch + x]; }

static int view_all(uint32_t rgb)
{
    for (uint32_t y = 0; y < engine.h; y++)
        for (uint32_t x = 0; x < engine.w; x++) if (view_at(x, y) != rgb) return 0;
    return 1;
}

static void test_view(void)
{
    enum { W = 40, H = 30, PITCH = 48 };
    const uint32_t back = 0x101820, left = 0x777777;
    snprintf(test_font, sizeof test_font, "%s", "/tmp/test-screen-font-XXXXXX");
    write_test_font();
    engine_make(W, H, PITCH, 1);
    for (int i = 0; i < PITCH * H; i++) engine.px[i] = left; /* the last program's picture */

    assert(view_take(W, H, 1.5) == 1 && noutputs == 1 && screen_output_count() == 1);
    struct screen_output o;
    assert(screen_output_get(0, &o) == 0 && !strcmp(o.name, "view") && !o.internal && !o.transform);
    assert(o.width == W && o.height == H && o.scale == 1.5 && o.cols == W / 2);
    assert(!view_events() && view_all(left)); /* it stays until this one has painted */
    screen_fill_px(0, 0, W, H, back);
    screen_flush();
    assert(view_events() == 1 && view_all(back) && view_at(W, 0) == left); /* rows of the header's stride */
    uint32_t seq;
    assert(view_screen_copy_begin(engine.head, &seq) && view_screen_copy_end(engine.head, seq));
    screen_fill_px(0, 0, W, H, back);
    screen_flush();
    assert(!view_events() && view_screen_copy_end(engine.head, seq));
    screen_fill_px(5, 6, 1, 1, 0xABCDEF);
    screen_flush();
    assert(view_events() == 1 && view_at(5, 6) == 0xABCDEF && view_at(6, 6) == back);
    assert(!view_screen_copy_end(engine.head, seq)); /* a copy during that is dropped */
    (void)scanout(&outputs[0].front);
    assert(!view_screen_copy_begin(engine.head, &seq)); /* and none is begun while it is written */
    view_commit();
    assert(view_events() == 1);
    puts("PASS view: the canvas at its own scale in shared memory, one event for what changed, none for nothing");

    screen_fill_px(0, 0, W, H, back);
    screen_flush();
    screen_cursor_move(3, 8);
    (void)view_events();
    screen_cursor_visible(1);
    assert(view_events() == 1 && view_at(3, 8) == 0 && view_at(2, 8) == back); /* the arrow's black tip */
    screen_cursor_move(30, 20);
    assert(view_events() == 1 && view_at(3, 8) == back && view_at(30, 20) == 0);
    screen_fill_px(0, 0, W, H, 0x203040);
    screen_flush();
    assert(view_events() == 1 && view_at(30, 20) == 0 && view_at(29, 20) == 0x203040);
    screen_cursor(CURSOR_NONE);
    screen_fill_px(0, 0, W, H, back);
    screen_flush();
    assert(view_events() == 2 && view_all(back));
    screen_cursor(CURSOR_ARROW);
    assert(view_events() == 1 && view_at(30, 20) == 0);
    screen_cursor_visible(0);
    assert(view_events() == 1 && view_all(back));
    puts("PASS view: the pointer is drawn into the picture, moves, stays over a new picture and leaves none of it behind");

    status_version = 7;
    screen_bar("files", NULL);
    screen_flush();
    assert(view_events() == 1 && view_at(0, 0) == 7 && view_at(W - 1, drawing_surface->bar_h - 1) == 7);
    test_osk_init(&direct_osk, 1);
    direct_osk_ready = osk_fixture = 1;
    screen_osk_set(OSK_FULL);
    assert(view_events() == 1 && screen_osk_height() == 3 && view_at(0, H - 1) == 0xABCDEF && view_at(0, H - 4) == back);
    assert(screen_osk_pointer(SCREEN_OSK_DOWN, 0, 0, H - 1) == 1);
    screen_osk_set(OSK_HIDDEN);
    assert(view_events() == 1 && view_at(0, H - 1) == back);
    direct_osk = (struct osk){ 0 };
    direct_osk_ready = osk_fixture = 0;
    direct_cc_open = direct_cc_dirty = 1;
    screen_flush();
    const struct cc_rect cc = cc_rect;
    assert(view_events() == 1 && cc.w > 0 && cc.h > 0 && view_at((uint32_t)cc.x, (uint32_t)cc.y) == 0x102030);
    direct_cc_set(0, 0, 1);
    assert(view_events() == 1 && view_at((uint32_t)cc.x, (uint32_t)cc.y) == back);
    direct_take_screenshot(0);
    assert(screenshot_height == H && !view_events());
    puts("PASS view: the bar, the keyboard's strip, Control Center and a screenshot are as on a connector");

    char *desk_fields[] = { "eDP-1", "0", "0", "8", "6", "view", "8", "0", "40", "30" };
    int gx = -1, gy = -1;
    screen_desk(desk_fields, 10);
    assert(screen_desk_project(1, 5, 5, &gx, &gy) == 0 && gx == 13 && gy == 5);
    assert(!screen_desk_foreign(gx, gy) && screen_desk_foreign(2, 2));
    screen_hover(0);
    assert(view_events() == 1 && view_at(0, H - 1) == HOVER_GREEN);
    screen_hover(-1);
    assert(view_events() == 1 && view_at(0, H - 1) == back);
    screen_desk(desk_fields, 5); /* a desktop without this screen: no way out of it */
    assert(screen_desk_project(1, 5, 5, &gx, &gy) < 0 && !screen_desk_foreign(2, 2));
    screen_desk(NULL, 0);
    puts("PASS view: a place on the desktop as process 1 gives it, and no edge to other screens without one");

    const struct screen_dmabuf_planes planes = { .num_planes = 1 };
    char node[64];
    errno = 0;
    assert(screen_present_shm_flip(drawing_surface->pixels, W, H) == -1 && errno == ENOTSUP);
    errno = 0;
    assert(screen_present_dmabuf_planes(&planes, W, H) == -1 && errno == ENOTSUP);
    assert(screen_flip_fd() == -1 && screen_flip_complete() == 0 && screen_idle_power(0) == -1);
    assert(screen_mode_millihz() == 0 && screen_render_node_for("auto", node, sizeof node) == -1 && !view_events());
    puts("PASS view: flips, dma-bufs and DPMS are refused, so that callers draw on the canvas");

    screen_release();
    assert(view_closed(given) && !view.on && card == -1 && !noutputs && view_at(0, H - 1) == back && !view_events());
    for (int i = 0; i < PITCH * H; i++) engine.px[i] = 0x999999; /* another program, killed as it wrote */
    atomic_store(&engine.head->seq, 5u);
    assert(view_take(W, H, 1.5) == 1);
    assert(atomic_load(&engine.head->seq) == 6u && view_events() == 1 && view_at(0, 0) == 7 && view_at(0, H - 1) == back);
    puts("PASS view: released with its picture left, taken again with all of this program's own");

    const struct engine smaller = engine;
    const int before[2] = { given[0], given[1] };
    engine_make(50, 20, 50, 1);
    assert(view_take(50, 20, 1) == 1 && view_closed(before) && !view_events());
    assert(drawing_surface->width == 50 && drawing_surface->height == 20 && drawing_surface->scale == 1);
    engine_end(&smaller);
    screen_fill_px(0, 0, 50, 20, back);
    screen_flush();
    assert(view_events() == 1 && view_all(back));
    screen_desk((char *[]){ "view", "8", "0", "50", "20" }, 5);
    assert(screen_extended(1) == 1 && screen_output_get(0, &o) == 0 && o.x == 8 && o.pixel_width == 50 && o.scale == 1);
    screen_fill_px(0, 0, 50, 20, 0x223344);
    screen_flush();
    screen_cursor_move(8 + 4, 3);
    (void)view_events();
    screen_cursor_visible(1);
    assert(view_events() == 1 && view_at(4, 3) == 0 && view_at(3, 3) == 0x223344);
    assert(screen_extended(0) == 1 && view_events() >= 1); /* the one canvas again, as it was */
    screen_cursor_visible(0);
    screen_flush();
    assert(view_events() >= 1 && view_all(back));
    screen_desk(NULL, 0);
    screen_release();
    engine_end(&engine);
    puts("PASS view: a new size is another take, extended mode has its one output");

    enum { MAGIC, SAID, NARROW, LONG, UNSEALED, FAULTS };
    test_control_fd = 5;
    for (int fault = 0; fault < FAULTS; fault++) {
        engine_make(W, H, W, fault != UNSEALED);
        if (fault == MAGIC) engine.head->magic++;
        if (fault == NARROW) engine.head->stride = W * 4 - 4;
        if (fault == LONG) engine.head->stride = PITCH * 4; /* rows past the descriptor's end */
        memset(sent, 0, sizeof sent);
        assert(!view_take(fault == SAID ? W + 1 : W, H, 1) && !strcmp(sent[0], "take-failed"));
        assert(view_closed(given) && !view.on && card == -1 && !noutputs && !view_events());
        engine_end(&engine);
    }
    test_control_fd = -1;
    assert(screen_take(8) && noutputs == 2 && outputs[0].crtc_id); /* a lease again, as before */
    screen_release();
    forget_canvases();
    unlink(test_font);
    puts("PASS view: a wrong header, size or seal is refused, said to process 1, and nothing of it is kept");
}

int main(void)
{
    setenv("LOCACHY_LANG", "C", 1); /* the bar's titles in English, not as this machine's rc.conf says */
    test_copy();
    test_matching();
    test_lifecycle();
    test_present_diff();
    /* A reduced-bandwidth link refuses 60 Hz but advertised 30 Hz works. */
    snprintf(test_font, sizeof test_font, "%s", "/tmp/test-screen-font-XXXXXX");
    write_test_font();
    single_output = 1; request_refresh = 60000; bandwidth_limit = 30000;
    mode_attempts = 0;
    assert(screen_take(8) && noutputs == 1);
    assert(mode_attempts == 2 && attempted_refresh[0] == 60000 && attempted_refresh[1] == 30000);
    assert(monitor_mode_millihz(&outputs[0].mode) == 30000 && request_refresh == 60000);
    assert(outputs[0].mode.hdisplay == 8 && outputs[0].mode.vdisplay == 6);
    screen_release();
    bandwidth_limit = 0; mode_attempts = 0;
    assert(screen_take(8) && monitor_mode_millihz(&outputs[0].mode) == 60000);
    screen_release();
    active_refresh = 30000; bandwidth_limit = 30000; mode_attempts = 0;
    assert(screen_take(8) && noutputs == 1 && mode_attempts == 2);
    assert(attempted_refresh[0] == 60000 && attempted_refresh[1] == 30000);
    assert(monitor_mode_millihz(&outputs[0].mode) == 30000);
    screen_release(); active_refresh = 0;
    puts("PASS a refused requested mode restores the previously active advertised timing first");
    bandwidth_limit = 1; mode_attempts = 0;
    assert(!screen_take(8) && !outputs && !noutputs && !buffers && !frames && !mappings);
    assert(mode_attempts == 2);
    puts("PASS all advertised modes refused: bounded attempts and no leaked framebuffer or stale output");
    bandwidth_limit = 30000; lower_resolution = 1;
    assert(screen_take(8) && drawing_surface->width == 4 && drawing_surface->height == 3 && noutputs == 1);
    assert(outputs[0].mode.hdisplay == 4 && outputs[0].mode.vdisplay == 3);
    screen_release();
    puts("PASS lower-resolution fallback resizes the direct canvas and preserves output usability");
    assert(screen_extended(1) && screen_take(8));
    assert(screen_output_count() == 1 && outputs[0].surface->width == 4 && outputs[0].surface->height == 3);
    assert(screen_output_select(0) >= 0 && drawing_surface->width == 4 && drawing_surface->height == 3);
    screen_fill_px(0, 0, 4, 3, 0); screen_flush();
    screen_release();
    assert(screen_extended(0));
    while (surfaces) {
        struct output_surface *next = surfaces->next;
        free(surfaces->pixels); free(surfaces->presented); free(surfaces->psf.data); free(surfaces); surfaces = next;
    }
    puts("PASS extended fallback rebuilds the native per-output canvas before scanout");
    request_refresh = single_output = bandwidth_limit = lower_resolution = 0;
    unlink(test_font);
    drawing_surface = &mirrored;
    free(drawing_surface->pixels); drawing_surface->pixels = NULL;
    drop_presented(drawing_surface);
    puts("PASS refused 60 Hz falls back to advertised 30 Hz; desired 60 Hz stays and a later take retries it");
    snprintf(test_font, sizeof test_font, "%s", "/tmp/test-screen-font-XXXXXX");
    write_test_font();
    assert(screen_take(8));
    /* Process 1's page is refused on one screen: that is off, and set up again. */
    assert(screen_take_back(0) == 0 && !active_lessee && !lent);
    bandwidth_limit = 1; darkened = 0;
    screen_fill_px(0, 0, 8, 6, 0x101820);
    assert(screen_show() == -1 && darkened == 2 && screen_changed() && strstr(screen_changed(), "took no mode"));
    bandwidth_limit = 0;
    assert(screen_refresh() == 1 && !outputs[0].refused && screen_show() == 0);
    /* While another file is master nothing is tried again, and nothing hangs on it. */
    assert(screen_take_back(0) == 0);
    not_master = 1; mode_attempts = 0;
    assert(screen_show() == -1 && mode_attempts == 2); /* once on each screen, no other mode */
    not_master = 0;
    assert(screen_refresh() == 1);
    screen_release();
    unlink(test_font); free(drawing_surface->pixels); drawing_surface->pixels = NULL;
    drop_presented(drawing_surface);
    puts("PASS a page no mode takes leaves the screen off, not with a program's picture, until the outputs are set up again");
    test_pictures();
    test_live_bar();
    test_tablet_repaint();
    test_overlay_restore();
    test_dock_osk();
    test_view();
    test_rotation(); /* last: it leaves the fixture's counters as its own takes do */
    puts("screen mirror: copy/fit, maximum CRTC matching, lease fallback and cleanup passed");
    return 0;
}
