/* Read supported timings from DRM rather than sysfs' resolution-only modes.
 * No master, modeset, EDID parsing or inferred modelines. */
#include <drm/drm.h>
#include <errno.h>
#include <drm/drm_mode.h>
#include <fcntl.h>
#include <glob.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "include/base.h"
#include "include/monitor-mode.h"

const char *drm_connector_type_name(uint32_t type)
{
    static const char *const names[] = {
        "Unknown", "VGA", "DVI-I", "DVI-D", "DVI-A", "Composite", "SVIDEO", "LVDS", "Component",
        "DIN", "DP", "HDMI-A", "HDMI-B", "TV", "eDP", "Virtual", "DSI", "DPI", "Writeback", "SPI", "USB"
    };
    return type < sizeof names / sizeof names[0] ? names[type] : "Unknown";
}

int monitor_mode_millihz(const struct drm_mode_modeinfo *mode)
{
    if (!mode->htotal || !mode->vtotal) return (int)mode->vrefresh * 1000;
    int64_t refresh = ((int64_t)mode->clock * 1000000 / mode->htotal + mode->vtotal / 2) / mode->vtotal;
    if (mode->flags & DRM_MODE_FLAG_INTERLACE) refresh *= 2;
    if (mode->flags & DRM_MODE_FLAG_DBLSCAN) refresh /= 2;
    if (mode->vscan > 1) refresh /= mode->vscan;
    return refresh > 0 && refresh <= INT32_MAX ? (int)refresh : 0;
}

int monitor_mode_same(const struct drm_mode_modeinfo *a, const struct drm_mode_modeinfo *b)
{
    return a->hdisplay == b->hdisplay && a->vdisplay == b->vdisplay &&
           monitor_mode_millihz(a) == monitor_mode_millihz(b) &&
           !!(a->flags & DRM_MODE_FLAG_INTERLACE) == !!(b->flags & DRM_MODE_FLAG_INTERLACE);
}

int monitor_mode_choose(const struct drm_mode_modeinfo *modes, unsigned count,
                        const struct drm_mode_modeinfo *current,
                        int width, int height, int refresh_mhz)
{
    int best = -1, rank = -1;
    for (unsigned i = 0; i < count; i++) {
        const struct drm_mode_modeinfo *m = &modes[i];
        if (!m->hdisplay || !m->vdisplay) continue;
        if (width > 0 && (m->hdisplay != width || m->vdisplay != height)) continue;
        if (refresh_mhz > 0 && monitor_mode_millihz(m) != refresh_mhz) continue;
        int score = current && current->hdisplay && monitor_mode_same(m, current) ? 2 :
                    (m->type & DRM_MODE_TYPE_PREFERRED) ? 1 : 0;
        if (score > rank) {
            rank = score;
            best = (int)i;
        }
    }
    return best;
}

static int connector_modes(int fd, uint32_t id, const char *name, struct monitor_mode *out, int max)
{
    for (int attempt = 0; attempt < 4; attempt++) {
        struct drm_mode_get_connector c = { .connector_id = id };
        if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) < 0) return -1;
        char actual[64];
        snprintf(actual, sizeof actual, "%s-%u", drm_connector_type_name(c.connector_type), c.connector_type_id);
        if (strcmp(name, actual)) return -2;
        if (c.connection != 1 || !c.count_modes) return 0;
        uint32_t count = c.count_modes;
        if (count > 4096) return -1;
        struct drm_mode_modeinfo *modes = calloc(count, sizeof *modes);
        if (!modes) return -1;
        c.modes_ptr = (uintptr_t)modes;
        c.count_props = c.count_encoders = 0;
        int got = ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c);
        if (got < 0 || c.connection != 1) { free(modes); return -1; }
        if (c.count_modes > count) { free(modes); continue; }
        struct drm_mode_modeinfo current = { 0 };
        struct drm_mode_get_encoder enc = { .encoder_id = c.encoder_id };
        if (c.encoder_id && ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &enc) == 0 && enc.crtc_id) {
            struct drm_mode_crtc crtc = { .crtc_id = enc.crtc_id };
            if (ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &crtc) == 0 && crtc.mode_valid) current = crtc.mode;
        }
        int n = 0;
        for (uint32_t i = 0; i < c.count_modes; i++) {
            const struct drm_mode_modeinfo *m = &modes[i];
            if (!m->hdisplay || !m->vdisplay) continue;
            int refresh = monitor_mode_millihz(m);
            int j = 0;
            while (j < n && (out[j].width != m->hdisplay || out[j].height != m->vdisplay ||
                            out[j].refresh_mhz != refresh)) j++;
            if (j == n) {
                if (n == max) continue;
                out[n++] = (struct monitor_mode){ .width = m->hdisplay, .height = m->vdisplay,
                                                  .refresh_mhz = refresh };
            }
            out[j].preferred |= !!(m->type & DRM_MODE_TYPE_PREFERRED);
            out[j].current |= current.hdisplay && monitor_mode_same(m, &current);
        }
        free(modes);
        return n;
    }
    return -1;
}

const char *drm_read_resources(int fd, struct drm_mode_card_res *res,
                               uint32_t **connectors, uint32_t **crtcs, uint32_t cap)
{
    *connectors = NULL;
    if (crtcs) *crtcs = NULL;
    for (int attempt = 0; attempt < 4; attempt++) {
        *res = (struct drm_mode_card_res){ 0 };
        if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, res) < 0)
            return "DRM_IOCTL_MODE_GETRESOURCES count failed";
        uint32_t nc = res->count_connectors, nr = crtcs ? res->count_crtcs : 0;
        if (cap && (nc > cap || nr > cap)) return "too many DRM resources";
        uint32_t *cs = calloc(nc ? nc : 1, sizeof *cs);
        uint32_t *rs = crtcs ? calloc(nr ? nr : 1, sizeof *rs) : NULL;
        if (cs && (!crtcs || rs)) {
            res->connector_id_ptr = (uintptr_t)cs;
            res->crtc_id_ptr = (uintptr_t)rs;
            res->count_crtcs = nr;
            res->count_encoders = res->count_fbs = 0;
            int got = ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, res);
            if (got == 0 && res->count_connectors <= nc && (!crtcs || res->count_crtcs <= nr)) {
                *connectors = cs;
                if (crtcs) *crtcs = rs;
                return NULL;
            }
            int err = errno;
            free(cs);
            free(rs);
            if (got < 0) { errno = err; return "DRM_IOCTL_MODE_GETRESOURCES fill failed"; }
            continue;
        }
        free(cs);
        free(rs);
        return "no memory for DRM resources";
    }
    return "DRM resources kept changing";
}

int monitor_modes(const char *name, struct monitor_mode *out, int max)
{
    if (!name || !*name || !out || max <= 0) return -1;
    glob_t g = { 0 };
    int result = -1;
    if (glob("/dev/dri/card[0-9]*", 0, NULL, &g) == 0) {
        for (size_t card = 0; card < g.gl_pathc; card++) {
            int fd = open(g.gl_pathv[card], O_RDONLY | O_CLOEXEC);
            if (fd < 0) continue;
            struct drm_mode_card_res res;
            uint32_t *ids;
            if (!drm_read_resources(fd, &res, &ids, NULL, 4096)) {
                for (uint32_t i = 0; i < res.count_connectors; i++) {
                    int n = connector_modes(fd, ids[i], name, out, max);
                    if (n >= 0) { result = n; break; }
                }
                free(ids);
            }
            close(fd);
            if (result >= 0) break;
        }
    }
    globfree(&g);
    return result;
}
