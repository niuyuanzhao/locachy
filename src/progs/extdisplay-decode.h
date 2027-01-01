#ifndef LOCACHY_EXTDISPLAY_DECODE_H
#define LOCACHY_EXTDISPLAY_DECODE_H
#include "extdisplay-protocol.h"
#include "extdisplay-ipc.h"
struct extdisplay_decoder;
int extdisplay_vaapi_init(int render_fd, unsigned *hw_caps);
int extdisplay_decoder_available(enum extdisplay_codec codec);
struct extdisplay_decoder *extdisplay_decoder_open(enum extdisplay_codec codec, uint32_t width, uint32_t height);
/* Decode a validated wire Annex-B access unit, or reject invalid framing.
 * Rendering is deferred to caller-provided storage. */
int extdisplay_decoder_step(struct extdisplay_decoder *, const void *, size_t);
int extdisplay_decoder_size(const struct extdisplay_decoder *, uint32_t *width, uint32_t *height);
/* Pipelined 3-slot VA-API VPP + DRM PRIME export: prepare_dmabuf runs VPP into
 * slot (0..EXTDISPLAY_DMABUF_SLOTS-1) and syncs VPP completion (vaSyncSurface)
 * before returning so DRM never scans out an unfinished frame. */
int extdisplay_decoder_prepare_dmabuf(struct extdisplay_decoder *, uint32_t slot);
#if defined(CONFIG_EXTDISPLAY_VAAPI) && defined(EXTDISPLAY_DECODE_TEST)
/* The VA memory type prepare_dmabuf imports its scanout buffers as, from the
 * VASurfaceAttribMemoryType bits the driver advertises: DRM_PRIME_2, else
 * DRM_PRIME, else 0 (the driver's own surfaces, exported). */
uint32_t extdisplay_vpp_import_type(uint32_t memory_types);
#endif
/* Get the slot's identity; with fds, also export the layout and owned PRIME
 * descriptors. 1 on success, 0 if unavailable, -1 if export failed. */
int extdisplay_decoder_export_slot(struct extdisplay_decoder *, uint32_t slot, int *fds, struct extdisplay_dmabuf *info);
int extdisplay_decoder_render(struct extdisplay_decoder *, uint32_t *dst);
void extdisplay_decoder_disable_dmabuf(struct extdisplay_decoder *);
void extdisplay_decoder_close(struct extdisplay_decoder *);
#endif
