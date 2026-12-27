/*
 * view-image: the rest of kimgio's types for view-render, read by
 * ImageMagick (MagickWand): ICO, CUR, MNG, PCX, SGI (image/x-rgb), TGA,
 * XBM, XCF, XPM, DDS, OpenEXR and Radiance HDR. The coder is named for each
 * file, from the content or suffix (magick_coder), and the security policy lets
 * ImageMagick read with those coders only and run no delegate programs.
 * What it reads is made 8-bit sRGB, as Okular converts what kimgio reads.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <MagickWand/MagickWand.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "view-image.h"

/* Recognition and policy use the same list; PNG serves embedded ICO images only. */
static const struct { char name[4]; const char *sig[2], *suffix[4]; } coders[] = {
    { "CUR", { NULL }, { "cur" } }, { "DDS", { "DDS " }, { "dds" } }, { "EXR", { "\x76\x2F\x31\x01" }, { "exr" } },
    { "HDR", { "#?RADIANCE\n", "#?RGBE\n" }, { "hdr" } }, { "ICO", { NULL }, { "ico" } },
    { "MNG", { "\x8AMNG\r\n\x1A\n" }, { "mng" } }, { "PCX", { NULL }, { "pcx" } }, { "PNG", { NULL }, { NULL } },
    { "SGI", { "\x01\xDA" }, { "sgi", "rgb", "rgba", "bw" } }, { "TGA", { NULL }, { "tga", "icb", "vda", "vst" } },
    { "XBM", { NULL }, { "xbm" } }, { "XCF", { "gimp xcf " }, { "xcf" } }, { "XPM", { "/* XPM */" }, { "xpm" } },
};

const char *magick_coder(const unsigned char *m, size_t n, const char *suffix)
{
    const char *match = NULL;
    for (size_t i = 0; i < sizeof coders / sizeof *coders; i++) {
        for (size_t j = 0; m && j < 2 && coders[i].sig[j]; j++) {
            size_t len = strlen(coders[i].sig[j]); /* SGI also checks storage and bytes per channel. */
            if (n >= len && !memcmp(m, coders[i].sig[j], len) &&
                (strcmp(coders[i].name, "SGI") || (n >= 4 && m[2] <= 1 && m[3] >= 1 && m[3] <= 2))) return coders[i].name;
        }
        for (size_t j = 0; suffix && !match && j < 4 && coders[i].suffix[j]; j++)
            if (!strcasecmp(suffix, coders[i].suffix[j])) match = coders[i].name;
    }
    return match;
}

int magick_start(void)
{
    static int state; /* 1 started, -1 without its policy */
    if (!state) {
        MagickWandGenesis(); /* Does not replace view-render's signal handlers. */
        /* The last matching policy wins. */
        static const char deny[] = "<policymap><policy domain=\"delegate\" rights=\"none\" pattern=\"*\"/>"
            "<policy domain=\"coder\" rights=\"none\" pattern=\"*\"/>"
            "<policy domain=\"coder\" rights=\"read\" pattern=\"{";
        static const char end[] = "}\"/></policymap>";
        char policy[sizeof deny + sizeof coders / sizeof *coders * sizeof coders[0].name + sizeof end];
        char *p = stpcpy(policy, deny);
        for (size_t i = 0; i < sizeof coders / sizeof *coders; i++) {
            p = stpcpy(p, coders[i].name);
            *p++ = ',';
        }
        stpcpy(p - 1, end);
        ExceptionInfo *ex = AcquireExceptionInfo();
        state = SetMagickSecurityPolicy(policy, ex) == MagickTrue ? 1 : -1;
        DestroyExceptionInfo(ex);
        /* Bound memory, dimensions, wall time and threads before decoding untrusted images. */
        MagickSetResourceLimit(DiskResource, 0);
        MagickSetResourceLimit(MemoryResource, 256ull << 20);
        MagickSetResourceLimit(MapResource, 256ull << 20);
        MagickSetResourceLimit(WidthResource, 16384);
        MagickSetResourceLimit(HeightResource, 16384);
        MagickSetResourceLimit(TimeResource, 30);
        MagickSetResourceLimit(ThreadResource, 1);
    }
    return state > 0;
}

unsigned char *magick_rgba(const void *data, size_t n, const char *coder, uint64_t max_pixels, int *w, int *h,
                           char *why, size_t why_size)
{
    snprintf(why, why_size, "cannot read it");
    if (!magick_start()) {
        snprintf(why, why_size, "ImageMagick's security policy could not be set");
        return NULL;
    }
    /* Larger images are refused before their pixels are allocated. */
    MagickSetResourceLimit(AreaResource, max_pixels < UINT64_MAX ? max_pixels + 1 : max_pixels);
    MagickWand *wand = NewMagickWand();
    unsigned char *px = NULL;
    char name[32];
    int xcf = !strcmp(coder, "XCF");
    /* "CODER:" in the name, or it goes by the content's magic bytes to
     * whichever coder claims them; [0]: the first image, as kimgio shows,
     * but of an XCF all its layers. */
    snprintf(name, sizeof name, xcf ? "%s:image" : "%s:image[0]", coder);
    if (!MagickSetFilename(wand, name) || !MagickReadImageBlob(wand, data, n)) goto magick_error;
    MagickSetFirstIterator(wand);
    if (xcf) {
        /* kimgio shows an XCF's visible layers made one, each at its offset
         * over a transparent canvas, as GIMP does: ImageMagick gives them
         * bottom first, the hidden ones not composed. */
        PixelWand *none = NewPixelWand();
        PixelSetColor(none, "none");
        MagickSetImageBackgroundColor(wand, none);
        DestroyPixelWand(none);
        MagickWand *flat = MagickMergeImageLayers(wand, FlattenLayer);
        if (!flat) goto magick_error;
        DestroyMagickWand(wand);
        wand = flat;
    }
    size_t iw = MagickGetImageWidth(wand), ih = MagickGetImageHeight(wand);
    if (!iw || !ih || iw > INT_MAX || ih > INT_MAX || iw > max_pixels / ih || iw > SIZE_MAX / 4 / ih) {
        snprintf(why, why_size, "too large or no pixels");
        goto done;
    }
    /* OpenEXR's values are linear light, which ImageMagick's reader leaves
     * called sRGB (kimgio calls them linear sRGB); Radiance's were multiplied
     * by their EXPOSURE, which kimgio divides out. */
    if (!strcmp(coder, "EXR")) {
        ColorspaceType linear = MagickGetImageColorspace(wand) == GRAYColorspace ? LinearGRAYColorspace : RGBColorspace;
        if (!MagickSetImageColorspace(wand, linear)) goto magick_error;
    } else if (!strcmp(coder, "HDR")) {
        char *e = MagickGetImageProperty(wand, "hdr:exposure");
        double exposure = e ? strtod(e, NULL) : 0;
        MagickRelinquishMemory(e);
        if (exposure > 0 && !MagickEvaluateImage(wand, DivideEvaluateOperator, exposure)) goto magick_error;
    }
    /* Then sRGB, as Okular converts what kimgio reads to it. */
    if (!MagickTransformImageColorspace(wand, sRGBColorspace)) goto magick_error;
    if (!(px = malloc(iw * ih * 4))) {
        snprintf(why, why_size, "out of memory");
        goto done;
    }
    if (!MagickExportImagePixels(wand, 0, 0, iw, ih, "RGBA", CharPixel, px)) goto magick_error;
    *w = (int)iw;
    *h = (int)ih;
    goto done;

magick_error: {
        ExceptionType severity;
        char *d = MagickGetException(wand, &severity);
        if (d && *d) snprintf(why, why_size, "%s", d);
        MagickRelinquishMemory(d);
        free(px);
        px = NULL;
    }
done:
    DestroyMagickWand(wand);
    return px;
}
