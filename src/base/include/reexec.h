/*
 * Process 1 replacing itself in place (init/init.c): when its binary was
 * updated it packs what cannot be read back from the system into a sealed
 * memfd, keeps the descriptors that record names open across execve, and
 * runs the installed binary with LOCACHY_REEXEC_FD naming the memfd and
 * LOCACHY_REEXEC_EXE_FD pinning the executable that wrote it.
 *
 * The record is text, one "OBJECT.KEY=VALUE" line each, after a first line
 * "locachy-reexec VERSION". A reader ignores keys it does not know and keeps
 * its defaults for keys that are absent, so a new image reads an older one's
 * record; VERSION changes only when a key's meaning does. A new image that
 * does not read VERSION refuses the record (process 1 then falls back to the
 * previous binary, then to a clean restart).
 *
 * The fields of a structure or of variables are described by tables, the
 * same for writing and reading. Types: 'i' int, 'u' uint32_t, 'q' uint64_t,
 * 'd' double, 's' text in char[size] (newline and backslash escaped), 'x'
 * bytes[size] in hexadecimal, 'f' an int descriptor handed over: kept open
 * across execve, checked and made close-on-exec again by the reader (-1 when
 * it is not open there). The v1 frame lists ('k' and 'p') contain comma-separated
 * descriptor numbers; pointers also carry each device's path after a colon.
 */
#ifndef LOCACHY_REEXEC_H
#define LOCACHY_REEXEC_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define REEXEC_ENV "LOCACHY_REEXEC_FD"
#define REEXEC_EXE_ENV "LOCACHY_REEXEC_EXE_FD"
#define REEXEC_MAGIC "locachy-reexec"
#define REEXEC_VERSION 2     /* what this image writes (v2 adds running services sv.*) */
#define REEXEC_VERSION_MIN 1 /* the oldest record it reads */

struct reexec_field {
    const char *key;
    char type;
    size_t size, offset; /* offset into the structure passed as base */
    void *ptr;           /* or, with no base, the variable itself */
};
#define REEXEC_COUNT(t) (sizeof (t) / sizeof *(t))
#define REEXEC_MEMBER(s, member, key, type) { key, type, sizeof ((s *)0)->member, offsetof(s, member), NULL }
#define REEXEC_VAR(var, key, type) { key, type, sizeof (var), 0, (void *)&(var) }

/* Write OBJECT.KEY=VALUE for each field (base: the structure, or NULL for
 * variables). Descriptors of type 'f' are remembered for the execve. */
void reexec_put(FILE *out, const char *object, const struct reexec_field *fields, size_t n, const void *base);
/* Store one value read for key, if fields has it: 1, else 0. */
int reexec_get(const char *key, const char *value, const struct reexec_field *fields, size_t n, void *base);
/* The screen's part (base/screen.c): process 1's DRM card stays open, master
 * of the leases its programs hold, with its dumb buffers, which the new image
 * maps again; nothing on the outputs changes. */
#define SCREEN_HANDOVER_MAX 8
struct screen_handover {
    char name[32];
    uint32_t conn_id, crtc_id, lessee;
    int idle_off;
    unsigned char mode[68]; /* struct drm_mode_modeinfo, the kernel's ABI */
    uint32_t handle[2], fb_id[2], pitch[2];
    uint64_t size[2];       /* front and back dumb buffers; handle 0: none */
};
/* The card (-1: no direct screen) and up to max outputs in out (*count). */
int screen_handover_export(struct screen_handover *out, int max, int *count);
/* Take the card fd and the outputs over: 1 when the outputs found now are
 * the same, 0 when they differ (the caller rescans the displays), -1 when the
 * card cannot be used. font is screen_open's font path. */
int screen_handover_adopt(int fd, const struct screen_handover *in, int count, const char *font);

#endif
