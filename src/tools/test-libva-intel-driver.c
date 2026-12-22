/* Installed libva-intel-driver VPP color-standard capability check (headless,
 * no DRM device required). Verifies i965_drv_video.so loads cleanly against
 * the target libva ABI and advertises BT.601, BT.709, and SMPTE 240M in its
 * VPP pipeline capabilities. */
#define _GNU_SOURCE
#include <assert.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <va/va.h>
#include <va/va_backend.h>
#include <va/va_version.h>
#include <va/va_vpp.h>

typedef VAStatus (*query_caps_fn)(VADriverContextP, VAContextID, VABufferID *,
                                  unsigned int, VAProcPipelineCaps *);

static int has_standard(const VAProcColorStandardType *list, unsigned n,
                        VAProcColorStandardType want)
{
    for (unsigned i = 0; i < n; i++)
        if (list[i] == want) return 1;
    return 0;
}

int main(void)
{
    const char *path = "/usr/lib/dri/i965_drv_video.so";
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        fprintf(stderr, "dlopen(%s) failed: %s\n", path, dlerror());
        return 1;
    }

    /* Match libva's loader: accept __vaDriverInit_<MAJ>_<m> for any m <= VA_MINOR_VERSION. */
    void *init_fn = NULL;
    for (int m = VA_MINOR_VERSION; m >= 0; m--) {
        char init_sym[64];
        int n = snprintf(init_sym, sizeof init_sym, "__vaDriverInit_%d_%d", VA_MAJOR_VERSION, m);
        assert(n > 0 && (size_t)n < sizeof init_sym);
        if ((init_fn = dlsym(h, init_sym)) != NULL) break;
    }
    if (!init_fn) {
        fprintf(stderr, "%s missing __vaDriverInit_%d_* entry point\n", path, VA_MAJOR_VERSION);
        dlclose(h);
        return 1;
    }

    query_caps_fn query_caps = NULL;
    *(void **)(&query_caps) = dlsym(h, "i965_QueryVideoProcPipelineCaps");
    if (!query_caps) {
        fprintf(stderr, "%s missing i965_QueryVideoProcPipelineCaps: %s\n", path, dlerror());
        dlclose(h);
        return 1;
    }

    struct VADriverContext ctx;
    memset(&ctx, 0, sizeof ctx);
    VAProcColorStandardType in_cs[VAProcColorStandardCount];
    VAProcColorStandardType out_cs[VAProcColorStandardCount];
    VAProcPipelineCaps caps;
    memset(&caps, 0, sizeof caps);
    caps.input_color_standards = in_cs;
    caps.num_input_color_standards = VAProcColorStandardCount;
    caps.output_color_standards = out_cs;
    caps.num_output_color_standards = VAProcColorStandardCount;

    VAStatus st = query_caps(&ctx, 0, NULL, 0, &caps);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "i965_QueryVideoProcPipelineCaps failed: %s (%d)\n",
                vaErrorStr(st), st);
        dlclose(h);
        return 1;
    }

    if (!caps.input_color_standards || !caps.output_color_standards ||
        !has_standard(caps.input_color_standards, caps.num_input_color_standards, VAProcColorStandardBT601) ||
        !has_standard(caps.input_color_standards, caps.num_input_color_standards, VAProcColorStandardBT709) ||
        !has_standard(caps.input_color_standards, caps.num_input_color_standards, VAProcColorStandardSMPTE240M) ||
        !has_standard(caps.output_color_standards, caps.num_output_color_standards, VAProcColorStandardBT601) ||
        !has_standard(caps.output_color_standards, caps.num_output_color_standards, VAProcColorStandardBT709) ||
        !has_standard(caps.output_color_standards, caps.num_output_color_standards, VAProcColorStandardSMPTE240M)) {
        fprintf(stderr, "VPP color standards missing BT.709/SMPTE240M (in=%u out=%u)\n",
                caps.num_input_color_standards, caps.num_output_color_standards);
        dlclose(h);
        return 1;
    }

    puts("PASS libva-intel-driver loads cleanly and advertises BT.601, BT.709, and SMPTE240M VPP color standards");
    dlclose(h);
    return 0;
}
