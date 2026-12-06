/* Advertised DRM mode identity and selection (monitor-modes.c). Refresh units
 * match wlroots' calculate_refresh_rate: millihertz, including
 * interlace/doublescan/vscan. */
#ifndef LOCACHY_MONITOR_MODE_H
#define LOCACHY_MONITOR_MODE_H
#include <drm/drm_mode.h>
#include <stdint.h>

/* The kernel's name of DRM connector type `type` (drm_connector_enum_list in
 * drm_connector.c), the prefix of connector names such as eDP-1 or HDMI-A-2;
 * "Unknown" for a type this table does not know. */
const char *drm_connector_type_name(uint32_t type);
/* Query on an already-open fd, without acquiring master. Returned arrays
 * belong to the caller. CRTCs are optional; cap=0 allows any resource count.
 * Returns NULL on success or the reason for failure. */
const char *drm_read_resources(int fd, struct drm_mode_card_res *res,
                               uint32_t **connectors, uint32_t **crtcs, uint32_t cap);

int monitor_mode_millihz(const struct drm_mode_modeinfo *mode);
/* Same size, refresh and interlacing. */
int monitor_mode_same(const struct drm_mode_modeinfo *a, const struct drm_mode_modeinfo *b);
/* Exact refresh requests never select a different rate at the same size.
 * A legacy size-only request preserves the active rate before preferred.
 * Without a requested size, preserve an active advertised mode first.
 * The index into modes, or -1. */
int monitor_mode_choose(const struct drm_mode_modeinfo *modes, unsigned count,
                        const struct drm_mode_modeinfo *current,
                        int width, int height, int refresh_mhz);
#endif
