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

#ifndef DRM_QUERY_IOCTL
#define DRM_QUERY_IOCTL ioctl /* tests: a recording fake */
#endif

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

/* use(fd, id, arg) for each connector of each DRM card, opened read-only
 * (never master), until one answers 0 or more: that answer; -1 otherwise. */
static int each_connector(int (*use)(int fd, uint32_t id, void *arg), void *arg)
{
    glob_t g = { 0 };
    int result = -1;
    if (glob("/dev/dri/card[0-9]*", 0, NULL, &g) == 0) {
        for (size_t card = 0; card < g.gl_pathc && result < 0; card++) {
            int fd = open(g.gl_pathv[card], O_RDONLY | O_CLOEXEC);
            if (fd < 0) continue;
            struct drm_mode_card_res res;
            uint32_t *ids;
            if (!drm_read_resources(fd, &res, &ids, NULL, 4096)) {
                for (uint32_t i = 0; i < res.count_connectors && result < 0; i++) result = use(fd, ids[i], arg);
                free(ids);
            }
            close(fd);
        }
    }
    globfree(&g);
    return result < 0 ? -1 : result;
}

struct modes_arg { const char *name; struct monitor_mode *out; int max; };

int drm_read_connector(int fd, uint32_t id, enum drm_connector_probe probe, const char *name,
                       struct drm_mode_get_connector *connector, struct drm_mode_modeinfo **modes,
                       uint32_t **encoders)
{
    for (int attempt = 0; attempt < 4; attempt++) {
        struct drm_mode_modeinfo cached_modes[64];
        uint32_t cached_encs[8];
        struct drm_mode_get_connector c = { .connector_id = id };
        int cached = probe != PROBE_FORCE;
        if (cached) {
            c.count_modes = sizeof cached_modes / sizeof *cached_modes;
            c.count_encoders = sizeof cached_encs / sizeof *cached_encs;
            c.modes_ptr = (uintptr_t)cached_modes;
            c.encoders_ptr = (uintptr_t)cached_encs;
        }
        if (DRM_QUERY_IOCTL(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) < 0) return -1;
        if (name) {
            char actual[64];
            snprintf(actual, sizeof actual, "%s-%u", drm_connector_type_name(c.connector_type), c.connector_type_id);
            if (strcmp(name, actual)) return -2;
        }
        if (cached && (c.connection == 3 || (c.connection == 1 && !c.count_modes)) && probe == PROBE_LEASE) {
            c = (struct drm_mode_get_connector){ .connector_id = id };
            cached = 0;
            if (DRM_QUERY_IOCTL(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) < 0) return -1;
        }
        if (c.connection != 1 || !c.count_modes) return 0;
        uint32_t nm = c.count_modes, ne = c.count_encoders;
        if (nm > 4096 || ne > 4096) { errno = EOVERFLOW; return -1; }
        struct drm_mode_modeinfo *m = calloc(nm, sizeof *m);
        uint32_t *e = encoders && ne ? calloc(ne, sizeof *e) : NULL;
        if (!m || (encoders && ne && !e)) { free(m); free(e); errno = ENOMEM; return -1; }
        if (cached && nm <= sizeof cached_modes / sizeof *cached_modes &&
            (!encoders || ne <= sizeof cached_encs / sizeof *cached_encs)) {
            memcpy(m, cached_modes, nm * sizeof *m);
            if (e) memcpy(e, cached_encs, ne * sizeof *e);
        } else {
            c.modes_ptr = (uintptr_t)m;
            c.encoders_ptr = (uintptr_t)e;
            c.count_props = 0;
            if (!e) c.count_encoders = 0;
            int r = DRM_QUERY_IOCTL(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c);
            if (r < 0 || c.connection != 1 || !c.count_modes || c.count_modes > nm || (encoders && c.count_encoders > ne)) {
                int saved = errno;
                free(m); free(e);
                if (r < 0) { errno = saved; return -1; }
                if (c.connection != 1 || !c.count_modes) return 0;
                continue;
            }
        }
        c.modes_ptr = c.encoders_ptr = c.props_ptr = c.prop_values_ptr = 0;
        *connector = c;
        *modes = m;
        if (encoders) *encoders = e;
        return 1;
    }
    errno = EAGAIN;
    return -1;
}

static int modes_of(int fd, uint32_t id, void *arg)
{
    struct modes_arg *a = arg;
    struct drm_mode_get_connector c;
    struct drm_mode_modeinfo *modes;
    int got = drm_read_connector(fd, id, PROBE_FORCE, a->name, &c, &modes, NULL);
    if (got <= 0) return got;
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
        int refresh = monitor_mode_millihz(m), j = 0;
        while (j < n && (a->out[j].width != m->hdisplay || a->out[j].height != m->vdisplay ||
                         a->out[j].refresh_mhz != refresh)) j++;
        if (j == n) {
            if (n == a->max) continue;
            a->out[n++] = (struct monitor_mode){ .width = m->hdisplay, .height = m->vdisplay, .refresh_mhz = refresh };
        }
        a->out[j].preferred |= !!(m->type & DRM_MODE_TYPE_PREFERRED);
        a->out[j].current |= current.hdisplay && monitor_mode_same(m, &current);
    }
    free(modes);
    return n;
}

int monitor_modes(const char *name, struct monitor_mode *out, int max)
{
    if (!name || !*name || !out || max <= 0) return -1;
    struct modes_arg a = { name, out, max };
    return each_connector(modes_of, &a);
}

int drm_object_property(int fd, uint32_t object, uint32_t type, const char *name, uint32_t *id, uint64_t *value)
{
    *id = 0;
    for (int retry = 0; retry < 4; retry++) {
        struct drm_mode_obj_get_properties list = { .obj_id = object, .obj_type = type };
        if (DRM_QUERY_IOCTL(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &list) < 0) return -1;
        uint32_t n = list.count_props;
        uint32_t *ids = calloc(n ? n : 1, sizeof *ids);
        uint64_t *values = calloc(n ? n : 1, sizeof *values);
        int ok = ids != NULL && values != NULL;
        if (ok) {
            list.props_ptr = (uintptr_t)ids;
            list.prop_values_ptr = (uintptr_t)values;
            ok = DRM_QUERY_IOCTL(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &list) == 0;
        }
        for (uint32_t i = 0; ok && list.count_props <= n && i < list.count_props && !*id; i++) {
            struct drm_mode_get_property p = { .prop_id = ids[i] };
            if (DRM_QUERY_IOCTL(fd, DRM_IOCTL_MODE_GETPROPERTY, &p) == 0 && strncmp(p.name, name, sizeof p.name) == 0) {
                *id = ids[i];
                if (value) *value = values[i];
            }
        }
        int error = errno;
        free(ids);
        free(values);
        errno = error;
        if (!ok) return -1;
        if (list.count_props <= n) return 0;
    }
    errno = EAGAIN; /* the list kept growing */
    return -1;
}

int drm_panel_transform(int fd, uint32_t connector)
{
    /* drm_panel_orientation_enum_list (drm_connector.c), in the order of the
     * transforms that turn each upright, as wlroots' backend/drm/drm.c. */
    static const char *const names[] = { "Normal", "Left Side Up", "Upside Down", "Right Side Up" };
    uint32_t id;
    uint64_t value = 0;
    if (drm_object_property(fd, connector, DRM_MODE_OBJECT_CONNECTOR, "panel orientation", &id, &value) < 0) return -1;
    if (!id) return 0;
    struct drm_mode_get_property p = { .prop_id = id };
    if (DRM_QUERY_IOCTL(fd, DRM_IOCTL_MODE_GETPROPERTY, &p) < 0 || !p.count_enum_blobs || p.count_enum_blobs > 64) return -1;
    struct drm_mode_property_enum enums[64];
    uint64_t values[64];
    p = (struct drm_mode_get_property){ .prop_id = id, .count_enum_blobs = p.count_enum_blobs,
        .count_values = p.count_values <= 64 ? p.count_values : 0,
        .enum_blob_ptr = (uintptr_t)enums, .values_ptr = (uintptr_t)values };
    if (DRM_QUERY_IOCTL(fd, DRM_IOCTL_MODE_GETPROPERTY, &p) < 0 || p.count_enum_blobs > 64) return -1;
    for (uint32_t i = 0; i < p.count_enum_blobs; i++) {
        if (enums[i].value != value) continue;
        char name[sizeof enums[i].name + 1];
        snprintf(name, sizeof name, "%.*s", (int)sizeof enums[i].name, enums[i].name);
        for (int t = 0; t < 4; t++) if (!strcmp(name, names[t])) return t;
        return 0;
    }
    return -1;
}

static int panel_of(int fd, uint32_t id, void *arg)
{
    struct drm_mode_get_connector c = { .connector_id = id };
    char actual[64];
    if (DRM_QUERY_IOCTL(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) < 0) return -1;
    snprintf(actual, sizeof actual, "%s-%u", drm_connector_type_name(c.connector_type), c.connector_type_id);
    if (strcmp(arg, actual)) return -1;
    int t = drm_panel_transform(fd, id);
    return t > 0 ? t : 0;
}

int monitor_panel_transform(const char *name)
{
    if (!name || !*name) return -1;
    return each_connector(panel_of, (void *)name);
}
