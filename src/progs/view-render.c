/*
 * view-render: the documents of view (view-proto.h), each request on fd 3
 * answered in turn until view closes its end. It runs as the user, with
 * no_new_privs and no network, and refuses to run otherwise.
 *
 * The formats are those of Okular's generators. MuPDF reads most of them;
 * DjVu is djvulibre's and PostScript libspectre's (Ghostscript), as in
 * Okular. What MuPDF cannot read is first made into something it can:
 * plain text into UTF-8 (its encoding detected), WebP, HEIF/AVIF, JPEG XL,
 * camera RAW (LibRaw) and the images ImageMagick reads (ICO, MNG, PCX, SGI,
 * TGA, XBM, XCF, XPM, DDS, OpenEXR, Radiance HDR: view-image.c) into PAM, a
 * G3/G4 fax into PNG, DVI into PDF (dvipdfmx), gzip and bzip2 into what they
 * hold. Comic books (zip, tar, RAR, 7z or a folder) are a document of their
 * images in Okular's natural order, read by MuPDF's archive and image
 * readers, or by libarchive and the libraries above. OpenDocument text
 * (Okular's ooo generator) is made XHTML for MuPDF, CHM (its chm generator,
 * by chmlib) an EPUB of its pages; OpenRaster and Krita images are the
 * merged image they carry.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <archive.h>
#include <archive_entry.h>
#include <chm_lib.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <iconv.h>
#include <jxl/decode.h>
#include <libdjvu/ddjvuapi.h>
#include <libdjvu/miniexp.h>
#include <libheif/heif.h>
#include <libraw.h>
#include <libspectre/spectre.h>
#include <limits.h>
#include <math.h>
#include <mupdf/fitz.h>
#include <mupdf/pdf.h>
#include <net/if.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <webp/decode.h>
#include <webp/demux.h>

#include "base.h"
#include "exec.h"
#include "file-io.h"
#include "session.h"
#include "view-image.h"
#include "view-proto.h"

#define DVIPDFMX "/usr/bin/dvipdfmx"
#define MAX_UNPACKED (1ull << 30) /* gzip/bzip2 contents at most this big */
#define MAX_CSS (1 << 20)
#define MAX_QUADS 4096
#define FAX_COLUMNS 1728          /* as Okular's fax generator assumes */
#define FAX_MAX_ROWS 65536

/* MuPDF's document handlers, to tell which one a file is for. */
extern fz_document_handler pdf_document_handler, xps_document_handler, epub_document_handler,
    mobi_document_handler, fb2_document_handler, md_document_handler, txt_document_handler,
    html_document_handler, xhtml_document_handler, cbz_document_handler, img_document_handler,
    svg_document_handler;

static fz_context *ctx;
static fz_cookie cookie;           /* SIGUSR1 sets its abort */
static enum document_kind { NONE, MUPDF, DJVU, PS } kind;
static fz_document *doc;
static int locked, npages, has_text;
static char format[64], title[256];
static int data_fd = -1;           /* unpacked contents the document is read from */
static int sys_errno;              /* the errno of the last FZ_ERROR_SYSTEM thrown here */

/* MuPDF: the page of the last requests, and its text. */
static fz_page *page;
static int page_no = -1;
static fz_rect page_box;
static fz_stext_page *page_text;

/* Bulk results: a buffer copied into a sealed memfd, or a memfd written in place. */
struct out {
    fz_buffer *buf;
    int fd;
    void *map;
    size_t size;
};

__attribute__((format(printf, 3, 4)))
static void fail(struct view_reply *r, int status, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->text, sizeof r->text, fmt, ap);
    va_end(ap);
    r->status = status;
}

/* Throw with an errno kept for the reply. */
__attribute__((noreturn))
static void throw_errno(int err, const char *what)
{
    sys_errno = err;
    fz_throw(ctx, FZ_ERROR_SYSTEM, "%s: %s", what, strerror(err));
}

static void on_usr1(int sig) { (void)sig; cookie.abort = 1; }

/* src into dst of size bytes, NUL ended and cut between UTF-8 characters;
 * flat: tabs and line endings made spaces. 1 if it was cut. */
static int copy_text(char *dst, size_t size, const char *src, int flat)
{
    size_t n = src ? strlen(src) : 0, k = n < size - 1 ? n : size - 1;
    if (k < n) while (k > 0 && ((unsigned char)src[k] & 0xC0) == 0x80) k--;
    for (size_t i = 0; i < k; i++) dst[i] = flat && (src[i] == '\t' || src[i] == '\n' || src[i] == '\r') ? ' ' : src[i];
    dst[k] = '\0';
    return k < n;
}

/* "KEY\tVALUE\n", with the same flattening as the fixed reply fields. */
static void put_info(fz_buffer *b, const char *key, const char *value)
{
    if (!value || !*value) return;
    size_t n = strlen(value);
    fz_append_printf(ctx, b, "%s\t", key);
    fz_append_data(ctx, b, value, n + 1);
    unsigned char *data;
    size_t end = fz_buffer_storage(ctx, b, &data);
    char *field = (char *)data + end - n - 1;
    copy_text(field, n + 1, field, 1);
    data[end - 1] = '\n';
}

static const char *extension(const char *name)
{
    const char *slash = strrchr(name, '/'), *dot = strrchr(name, '.');
    return dot && (!slash || dot > slash) ? dot + 1 : "";
}

static int ext_is(const char *e, const char *list)
{
    char want[16];
    for (const char *s = list; *s;) {
        size_t n = strcspn(s, " ");
        snprintf(want, sizeof want, "%.*s", (int)n, s);
        if (!strcasecmp(e, want)) return 1;
        s += n + (s[n] == ' ');
    }
    return 0;
}

/* in converted from encoding to UTF-8, appended to out: 0, or -1 if it is not that encoding. */
static int convert(fz_buffer *out, const char *encoding, const unsigned char *in, size_t n)
{
    iconv_t cd = iconv_open("UTF-8", encoding);
    if (cd == (iconv_t)-1) return -1;
    char chunk[16384], *src = (char *)in;
    size_t left = n;
    int ok = 0;
    while (left > 0) {
        char *dst = chunk;
        size_t room = sizeof chunk, r = iconv(cd, &src, &left, &dst, &room);
        fz_append_data(ctx, out, chunk, sizeof chunk - room);
        if (r == (size_t)-1 && errno != E2BIG) { ok = -1; break; }
    }
    iconv_close(cd);
    return ok;
}

/* s appended to out in UTF-8: as it is if it is UTF-8, else from the code
 * page cp (or Latin-1, where that fails). */
static void put_text(fz_buffer *out, const unsigned char *s, size_t n, const char *cp)
{
    unsigned char *o;
    size_t at = fz_buffer_storage(ctx, out, &o);
    if (base_utf8_valid(s, n)) fz_append_data(ctx, out, s, n);
    else if (convert(out, cp, s, n) < 0) {
        fz_resize_buffer(ctx, out, at);
        for (size_t i = 0; i < n; i++) fz_append_rune(ctx, out, s[i]);
    }
}

/* The 16- and 32-bit numbers at p, little endian when le, else big endian
 * (UTF-16, EXIF's TIFF, the boxes of PNG, HEIF and JPEG XL, CHM's tables). */
static unsigned u16(const unsigned char *p, int le) { return le ? p[0] | p[1] << 8 : p[0] << 8 | p[1]; }
static uint32_t u32(const unsigned char *p, int le)
{
    return le ? p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24 : (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

enum image_type { IMAGE_OTHER, IMAGE_RAW, IMAGE_WEBP, IMAGE_HEIF, IMAGE_JXL };

/* Camera RAW signatures come from shared-mime-info; TIFF-based RAW uses its suffix. */
static enum image_type image_type(const unsigned char *m, size_t n, const char *name)
{
    static const struct { const char *sig; size_t len; } sigs[] = {
        { "II\x1A\0\0\0HEAPCCDR", 14 }, { "FUJIFILMCCD-RAW ", 16 }, { "\0MRM", 4 },
        { "IIRO\x08\0\0\0", 8 }, { "IIU\0\x08\0\0\0", 8 }, { "IIU\0\x18\0\0\0", 8 }, { "FOVb", 4 },
    };
    if (name && ext_is(extension(name), VIEW_RAW_EXTS)) return IMAGE_RAW;
    for (size_t i = 0; i < sizeof sigs / sizeof *sigs; i++)
        if (n >= sigs[i].len && !memcmp(m, sigs[i].sig, sigs[i].len)) return IMAGE_RAW;
    if (n >= 12 && !memcmp(m, "RIFF", 4) && !memcmp(m + 8, "WEBP", 4)) return IMAGE_WEBP;
    if (n >= 12 && !memcmp(m + 4, "ftyp", 4) && heif_check_filetype(m, (int)(n > INT_MAX ? INT_MAX : n)) == heif_filetype_yes_supported)
        return IMAGE_HEIF;
    if (!n) return IMAGE_OTHER;
    JxlSignature sig = JxlSignatureCheck(m, n);
    return sig == JXL_SIG_CODESTREAM || sig == JXL_SIG_CONTAINER ? IMAGE_JXL : IMAGE_OTHER;
}

static struct heif_error heif_open_primary(const unsigned char *s, size_t n,
                                          struct heif_context **hc, struct heif_image_handle **handle)
{
    static int initialized;
    if (!initialized) { heif_init(NULL); initialized = 1; }
    *hc = heif_context_alloc();
    if (!*hc) return (struct heif_error){ heif_error_Memory_allocation_error, heif_suberror_Unspecified, "cannot decode" };
    struct heif_error e = heif_context_read_from_memory_without_copy(*hc, s, n, NULL);
    return e.code ? e : heif_context_get_primary_image_handle(*hc, handle);
}

/* Decode the first/primary image as Okular's Qt plugins do, then give MuPDF
 * a PAM. Keep borrowed pixels alive until the rows have been copied. */
static fz_buffer *convert_pam(const unsigned char *data, size_t n, const char *name)
{
    static const char *const tuple[] = { NULL, "GRAYSCALE", NULL, "RGB", "RGB_ALPHA" };
    enum image_type type = image_type(data, n, name);
    fz_buffer *b = NULL;
    libraw_data_t *lr = NULL;
    libraw_processed_image_t *raw = NULL;
    WebPAnimDecoder *webp = NULL;
    uint8_t *rgba = NULL;
    struct heif_context *hc = NULL;
    struct heif_image_handle *handle = NULL;
    struct heif_image *heif = NULL;
    JxlDecoder *jxl = NULL;
    unsigned char *owned = NULL;
    fz_var(type); fz_var(b); fz_var(lr); fz_var(raw); fz_var(webp); fz_var(rgba);
    fz_var(hc); fz_var(handle); fz_var(heif); fz_var(jxl); fz_var(owned);
    fz_try(ctx) {
        const unsigned char *px = NULL;
        int w = 0, h = 0, c = 4;
        size_t stride = 0;
        if (type == IMAGE_RAW) {
            /* Camera white balance (else auto), AHD, sRGB, camera orientation, 8-bit. */
            lr = libraw_init(0);
            if (!lr) fz_throw(ctx, FZ_ERROR_LIBRARY, "cannot start LibRaw");
            lr->params.use_camera_wb = lr->params.use_auto_wb = lr->params.output_color = 1;
            lr->params.user_qual = 3; lr->params.output_bps = 8;
            int e = libraw_open_buffer(lr, data, n);
            if (e == LIBRAW_SUCCESS && (uint64_t)lr->sizes.width * lr->sizes.height > VIEW_MAX_PIXELS)
                fz_throw(ctx, FZ_ERROR_LIMIT, "RAW image of %d x %d pixels", lr->sizes.width, lr->sizes.height);
            if (e == LIBRAW_SUCCESS) e = libraw_unpack(lr);
            if (e == LIBRAW_SUCCESS) e = libraw_dcraw_process(lr);
            if (e == LIBRAW_SUCCESS) raw = libraw_dcraw_make_mem_image(lr, &e);
            if (!raw) fz_throw(ctx, FZ_ERROR_FORMAT, "RAW image: %s", libraw_strerror(e));
            w = raw->width; h = raw->height; c = raw->colors;
            if (raw->type != LIBRAW_IMAGE_BITMAP || raw->bits != 8 || c < 1 || c > 4 || c == 2 ||
                raw->data_size < (size_t)w * (size_t)h * (size_t)c)
                fz_throw(ctx, FZ_ERROR_FORMAT, "RAW image: no 8-bit pixels");
            px = raw->data;
        } else if (type == IMAGE_WEBP) {
            WebPBitstreamFeatures f;
            if (WebPGetFeatures(data, n, &f) != VP8_STATUS_OK) fz_throw(ctx, FZ_ERROR_FORMAT, "broken WebP image");
            if (!f.has_animation) {
                px = rgba = WebPDecodeRGBA(data, n, &w, &h);
                if (!px) fz_throw(ctx, FZ_ERROR_FORMAT, "broken WebP image");
            } else {
                WebPAnimDecoderOptions opt;
                WebPAnimDecoderOptionsInit(&opt);
                opt.color_mode = MODE_RGBA;
                WebPData wd = { data, n };
                webp = WebPAnimDecoderNew(&wd, &opt);
                WebPAnimInfo info;
                uint8_t *frame;
                int ts;
                if (!webp || !WebPAnimDecoderGetInfo(webp, &info) || !WebPAnimDecoderGetNext(webp, &frame, &ts))
                    fz_throw(ctx, FZ_ERROR_FORMAT, "broken animated WebP image");
                px = frame; w = (int)info.canvas_width; h = (int)info.canvas_height;
            }
        } else if (type == IMAGE_HEIF) {
            struct heif_error e = heif_open_primary(data, n, &hc, &handle);
            if (!e.code) e = heif_decode_image(handle, &heif, heif_colorspace_RGB, heif_chroma_interleaved_RGBA, NULL);
            if (e.code) fz_throw(ctx, FZ_ERROR_FORMAT, "%s", e.message ? e.message : "cannot decode");
            px = heif_image_get_plane_readonly2(heif, heif_channel_interleaved, &stride);
            w = heif_image_get_width(heif, heif_channel_interleaved);
            h = heif_image_get_height(heif, heif_channel_interleaved);
            if (!px || stride < (size_t)w * 4) fz_throw(ctx, FZ_ERROR_FORMAT, "no RGBA pixels");
        } else if (type == IMAGE_JXL) {
            jxl = JxlDecoderCreate(NULL);
            JxlPixelFormat fmt = { 4, JXL_TYPE_UINT8, JXL_NATIVE_ENDIAN, 0 };
            JxlBasicInfo info = { 0 };
            size_t size = 0;
            int done = 0;
            if (!jxl || JxlDecoderSubscribeEvents(jxl, JXL_DEC_BASIC_INFO | JXL_DEC_FULL_IMAGE) != JXL_DEC_SUCCESS ||
                JxlDecoderSetInput(jxl, data, n) != JXL_DEC_SUCCESS) {
                fz_throw(ctx, FZ_ERROR_LIBRARY, "cannot start the JPEG XL decoder");
            }
            JxlDecoderCloseInput(jxl);
            while (!done) {
                JxlDecoderStatus s = JxlDecoderProcessInput(jxl);
                if (s == JXL_DEC_BASIC_INFO && JxlDecoderGetBasicInfo(jxl, &info) == JXL_DEC_SUCCESS) {
                    /* Pixels come out oriented; the size is before that. */
                    w = (int)(info.orientation > 4 ? info.ysize : info.xsize);
                    h = (int)(info.orientation > 4 ? info.xsize : info.ysize);
                    if (!w || !h || (uint64_t)w * (uint64_t)h > VIEW_MAX_PIXELS) break;
                } else if (s == JXL_DEC_NEED_IMAGE_OUT_BUFFER && !owned) {
                    if (JxlDecoderImageOutBufferSize(jxl, &fmt, &size) != JXL_DEC_SUCCESS || size != (size_t)w * (size_t)h * 4 ||
                        !(owned = malloc(size)) || JxlDecoderSetImageOutBuffer(jxl, &fmt, owned, size) != JXL_DEC_SUCCESS) break;
                } else if (s == JXL_DEC_FULL_IMAGE && owned) done = 1;
                else break;
            }
            if (!done) fz_throw(ctx, FZ_ERROR_FORMAT, "broken or too large JPEG XL image");
            px = owned;
        } else {
            const char *coder = magick_coder_content(data, n);
            if (!coder && name) coder = magick_coder_name(name);
            if (!coder) fz_throw(ctx, FZ_ERROR_UNSUPPORTED, "unknown image type");
            char why[256];
            px = owned = magick_rgba(data, n, coder, VIEW_MAX_PIXELS, &w, &h, why, sizeof why);
            if (!px) fz_throw(ctx, FZ_ERROR_FORMAT, "%s image: %s", coder, why);
        }
        if (w <= 0 || h <= 0 || (uint64_t)w * (uint64_t)h > VIEW_MAX_PIXELS)
            fz_throw(ctx, FZ_ERROR_LIMIT, "image of %d x %d pixels", w, h);
        size_t row = (size_t)w * (size_t)c;
        if (!stride) stride = row;
        b = fz_new_buffer(ctx, row * (size_t)h + 80);
        fz_append_printf(ctx, b, "P7\nWIDTH %d\nHEIGHT %d\nDEPTH %d\nMAXVAL 255\nTUPLTYPE %s\nENDHDR\n", w, h, c, tuple[c]);
        for (int y = 0; y < h; y++) fz_append_data(ctx, b, px + (size_t)y * stride, row);
    }
    fz_always(ctx) {
        if (raw) libraw_dcraw_clear_mem(raw);
        if (lr) libraw_close(lr);
        if (webp) WebPAnimDecoderDelete(webp);
        if (rgba) WebPFree(rgba);
        if (heif) heif_image_release(heif);
        if (handle) heif_image_handle_release(handle);
        if (hc) heif_context_free(hc);
        if (jxl) JxlDecoderDestroy(jxl);
        free(owned);
    }
    fz_catch(ctx) {
        fz_drop_buffer(ctx, b);
        if (type == IMAGE_HEIF) {
            char why[256];
            snprintf(why, sizeof why, "%s", fz_caught_message(ctx));
            fz_throw(ctx, FZ_ERROR_FORMAT, "HEIF/AVIF image: %s", why);
        }
        fz_rethrow(ctx);
    }
    return b;
}

/* A G3 or G4 fax as Okular's fax generator reads it (faxdocument.cpp): a
 * raw stream of FAX_COLUMNS columns, its height what it holds; .g3 is one-
 * dimensional G3 (Okular's g31expand), anything else G4; a 64-byte
 * ghostscript/PC Research header is skipped, its byte 29 saying fine (196
 * lines an inch) or normal (98) resolution. Made a PNG of 204 dots an inch
 * (the fax's across), so the page has the fax's paper size. */
static const char FAX_MAGIC[] = "\000PC Research, Inc\000\000\000\000\000\000";

/* EXIF, an image's TIFF-structured metadata, where each format keeps it:
 * JPEG's APP1 segment, TIFF itself, PNG's eXIf chunk, WebP's EXIF chunk
 * (libwebp's demuxer), HEIF's Exif item (libheif) and JPEG XL's Exif box;
 * the tags Gwenview shows and dates images by (Exiv2's names below). Camera
 * RAW's are LibRaw's. */
struct exif {
    char date[20];             /* Exif.Photo.DateTimeOriginal, "YYYY:MM:DD HH:MM:SS" */
    char date_image[20];       /* Exif.Image.DateTimeOriginal */
    char digitized[20];        /* Exif.Photo.DateTimeDigitized */
    char date_file[20];        /* Exif.Image.DateTime */
    char make[64], model[64];  /* Exif.Image.Make, Exif.Image.Model */
    double exposure, fnumber, focal; /* Exif.Photo.ExposureTime, FNumber, FocalLength; 0: none */
    int iso, flash;            /* Exif.Photo.ISOSpeedRatings; Exif.Photo.Flash, -1: none */
};

/* The IFD at off of TIFF data t (n bytes), and the Exif IFD it points to. */
static void exif_ifd(const unsigned char *t, size_t n, int le, uint32_t off, struct exif *x, int depth)
{
    static const unsigned char sizes[] = { 0, 1, 1, 2, 4, 8, 1, 1, 2, 4, 8, 4, 8 };
    if (depth > 1 || off < 8 || (uint64_t)off + 2 > n) return;
    unsigned count = u16(t + off, le);
    for (unsigned i = 0; i < count && (uint64_t)off + 2 + 12 * (i + 1) <= n; i++) {
        const unsigned char *e = t + off + 2 + 12 * i;
        unsigned tag = u16(e, le), type = u16(e + 2, le);
        uint32_t cnt = u32(e + 4, le), at = u32(e + 8, le);
        uint64_t size = type < sizeof sizes ? (uint64_t)sizes[type] * cnt : 0;
        const unsigned char *d = size <= 4 ? e + 8 : at + size <= n ? t + at : NULL;
        if (!size || !d) continue;
        double ratio = type == 5 && u32(d + 4, le) ? (double)u32(d, le) / u32(d + 4, le) : 0;
        unsigned short_value = type == 3 ? u16(d, le) : type == 4 ? u32(d, le) : 0;
        if (type == 2 && (tag == 0x010F || tag == 0x0110 || tag == 0x0132 || tag == 0x9003 || (tag == 0x9004 && depth))) {
            char *out = tag == 0x010F ? x->make : tag == 0x0110 ? x->model : tag == 0x0132 ? x->date_file :
                        tag == 0x9004 ? x->digitized : depth ? x->date : x->date_image;
            size_t cap = tag == 0x010F ? sizeof x->make : tag == 0x0110 ? sizeof x->model : sizeof x->date, k = 0;
            for (; k < cnt && d[k] && k + 1 < cap; k++) out[k] = d[k] < ' ' || d[k] == 0x7F ? ' ' : (char)d[k];
            while (k && out[k - 1] == ' ') k--;
            out[k] = '\0';
        } else if (tag == 0x829A) x->exposure = ratio;
        else if (tag == 0x829D) x->fnumber = ratio;
        else if (tag == 0x920A) x->focal = ratio;
        else if (tag == 0x8827 && short_value) x->iso = (int)short_value;
        else if (tag == 0x9209 && (type == 3 || type == 4)) x->flash = (int)short_value;
        else if (tag == 0x8769 && type == 4) exif_ifd(t, n, le, at, x, depth + 1);
    }
}

static void exif_tiff(const unsigned char *t, size_t n, struct exif *x)
{
    if (n >= 6 && !memcmp(t, "Exif\0\0", 6)) {
        t += 6;
        n -= 6;
    }
    int le = n >= 8 && !memcmp(t, "II", 2);
    if (n < 8 || (!le && memcmp(t, "MM", 2)) || u16(t + 2, le) != 42) return;
    exif_ifd(t, n, le, u32(t + 4, le), x, 0);
}

/* Comic books, as Okular's comicbook generator reads them: the images of a
 * zip, tar, RAR or 7z archive or of a folder (and its folders one level
 * down; for Gwenview's gallery, VIEW_GALLERY, only its own), in natural
 * order of their paths (or OPEN's: by date taken or size), one a page. Zip and tar are read
 * by MuPDF's archive code, folders from the disk, the rest by libarchive
 * into memory. A page is decoded when it is shown, by MuPDF's image code or
 * the decoders above (WebP, HEIF, JPEG XL, camera RAW, ImageMagick). */
typedef struct {
    fz_document super;
    fz_archive *arch;
    char *dir;                 /* a folder's path (its files' sizes and times) */
    char **names;
    int count, cap;
} comic_doc;

static comic_doc *comic;       /* the document, if it is one */
static int open_empty;         /* the last OPEN was a folder or archive without images */

typedef struct {
    fz_page super;
    fz_image *image;
} comic_page;

/* An image by its name (view-proto.h's lists, ImageMagick's coders, camera RAW). */
static int is_image_name(const char *name)
{
    const char *base = basename(name), *e = extension(name);
    /* Hidden files, and the resource forks macOS adds, are not pages. */
    if (base[0] == '.' || !strncmp(name, "__MACOSX/", 9)) return 0;
    return ext_is(e, VIEW_CORE_IMAGE_EXTS) || ext_is(e, VIEW_RAW_EXTS) || magick_coder_name(name) != NULL;
}

static void fz_grow(fz_context *c, void **ptr, int *cap, int count, size_t elem)
{
    if (count < *cap) return;
    int next = *cap ? (*cap > INT_MAX / 2 ? INT_MAX : *cap * 2) : 64;
    if (next <= count || (size_t)next > SIZE_MAX / elem) fz_throw(c, FZ_ERROR_LIMIT, "array too large");
    *ptr = fz_realloc(c, *ptr, (size_t)next * elem);
    *cap = next;
}

static void comic_drop(fz_context *c, fz_document *doc_)
{
    comic_doc *d = (comic_doc *)doc_;
    for (int i = 0; i < d->count; i++) fz_free(c, d->names[i]);
    fz_free(c, d->names); fz_free(c, d->dir); fz_drop_archive(c, d->arch);
}

static int comic_count(fz_context *c, fz_document *doc_, int chapter) { (void)c; (void)chapter; return ((comic_doc *)doc_)->count; }

/* The page's size as MuPDF's cbz pages have it: the image at its resolution,
 * its EXIF orientation applied. */
static fz_rect comic_bound(fz_context *c, fz_page *page_, fz_box_type box)
{
    (void)box;
    fz_image *image = ((comic_page *)page_)->image;
    if (!image) fz_throw(c, FZ_ERROR_FORMAT, "comic book page cannot be decoded");
    int xres, yres;
    fz_image_resolution(image, &xres, &yres);
    float w = image->w * 72.0f / xres, h = image->h * 72.0f / yres;
    uint8_t o = fz_image_orientation(c, image);
    return o == 0 || (o & 1) ? fz_make_rect(0, 0, w, h) : fz_make_rect(0, 0, h, w);
}

static void comic_run(fz_context *c, fz_page *page_, fz_device *dev, fz_matrix ctm, fz_cookie *ck)
{
    (void)ck;
    fz_image *image = ((comic_page *)page_)->image;
    if (!image) fz_throw(c, FZ_ERROR_FORMAT, "comic book page cannot be decoded");
    fz_rect b = comic_bound(c, page_, FZ_MEDIA_BOX);
    fz_matrix m = fz_post_scale(fz_image_orientation_matrix(c, image), b.x1, b.y1);
    fz_fill_image(c, dev, image, fz_concat(m, ctm), 1, fz_default_color_params);
}

static void comic_drop_page(fz_context *c, fz_page *page_) { fz_drop_image(c, ((comic_page *)page_)->image); }

static fz_page *comic_load(fz_context *c, fz_document *doc_, int chapter, int number)
{
    (void)chapter;
    comic_doc *d = (comic_doc *)doc_;
    if (number < 0 || number >= d->count) fz_throw(c, FZ_ERROR_ARGUMENT, "no page %d", number);
    comic_page *p = fz_new_derived_page(c, comic_page, doc_);
    p->super.bound_page = comic_bound; p->super.run_page_contents = comic_run; p->super.drop_page = comic_drop_page;
    fz_buffer *buf = NULL, *conv = NULL;
    fz_var(buf); fz_var(conv);
    fz_try(c) {
        buf = fz_read_archive_entry(c, d->arch, d->names[number]);
        unsigned char *s;
        size_t n = fz_buffer_storage(c, buf, &s);
        /* A camera RAW is LibRaw's, TIFF-based or not. */
        if (n >= 8 && !ext_is(extension(d->names[number]), VIEW_RAW_EXTS) && fz_recognize_image_format(c, s) != FZ_IMAGE_UNKNOWN) {
            p->image = fz_new_image_from_buffer(c, buf);
        } else {
            /* No resolution in them: MuPDF's 96 dpi for such images. */
            conv = convert_pam(s, n, d->names[number]);
            p->image = fz_new_image_from_buffer(c, conv);
            p->image->xres = p->image->yres = 96;
        }
    }
    fz_always(c) { fz_drop_buffer(c, buf); fz_drop_buffer(c, conv); }
    fz_catch(c) {
        /* Not a blank page that says nothing: the page's error, with why. */
        char why[256];
        snprintf(why, sizeof why, "%s", fz_caught_message(c));
        fz_drop_page(c, &p->super);
        fz_throw(c, FZ_ERROR_FORMAT, "cannot decode %s: %s", d->names[number], why);
    }
    return &p->super;
}

/* A folder's images, and those of its folders, as Okular lists them (not
 * hidden ones; down to max levels: one, or none for a gallery). */
static void comic_list_dir(comic_doc *d, const char *dir, const char *prefix, int depth, int max)
{
    char path[PATH_MAX], name[PATH_MAX], full[PATH_MAX];
    snprintf(path, sizeof path, "%s%s%s", dir, *prefix ? "/" : "", prefix);
    DIR *dp = opendir(path);
    if (!dp) { if (depth == 0) throw_errno(errno, "cannot read the folder"); return; }
    struct dirent *e;
    fz_try(ctx) {
        while ((e = readdir(dp)) != NULL) {
            struct stat st;
            if (e->d_name[0] == '.' || snprintf(name, sizeof name, "%s%s%s", prefix, *prefix ? "/" : "", e->d_name) >= (int)sizeof name ||
                snprintf(full, sizeof full, "%s/%s", dir, name) >= (int)sizeof full || stat(full, &st) < 0) continue;
            if (S_ISDIR(st.st_mode) && depth < max) comic_list_dir(d, dir, name, depth + 1, max);
            else if (S_ISREG(st.st_mode) && is_image_name(name)) {
                void *names = d->names;
                fz_grow(ctx, &names, &d->cap, d->count, sizeof *d->names);
                d->names = names; d->names[d->count] = fz_strdup(ctx, name); d->count++;
            }
        }
    }
    fz_always(ctx) closedir(dp);
    fz_catch(ctx) fz_rethrow(ctx);
}

/* What is known of page i of a comic book without decoding it: its EXIF
 * (a RAW's, LibRaw's), and a folder's file's size and time. */
struct page_info {
    int64_t size;              /* -1: unknown */
    time_t mtime;              /* 0: unknown */
    int w, h;
    struct exif x;
};

#define INFO_HEAD (256 << 10)  /* where JPEG, PNG and TIFF keep their EXIF */
#define INFO_MAX (64 << 20)    /* WebP, HEIF and JPEG XL read whole, up to this */

static void exif_time(char *out, size_t size, time_t t)
{
    struct tm tm;
    if (!t || !localtime_r(&t, &tm) || !strftime(out, size, "%Y:%m:%d %H:%M:%S", &tm)) out[0] = '\0';
}

/* A RAW's metadata, as LibRaw has it, from its path or its bytes. */
static void raw_info(const char *path, const unsigned char *s, size_t n, struct exif *x)
{
    libraw_data_t *lr = libraw_init(0);
    if (!lr) return;
    if ((path ? libraw_open_file(lr, path) : libraw_open_buffer(lr, s, n)) == LIBRAW_SUCCESS) {
        exif_time(x->date, sizeof x->date, lr->other.timestamp);
        snprintf(x->make, sizeof x->make, "%s", lr->idata.make);
        snprintf(x->model, sizeof x->model, "%s", lr->idata.model);
        x->exposure = lr->other.shutter > 0 ? lr->other.shutter : 0;
        x->fnumber = lr->other.aperture > 0 ? lr->other.aperture : 0;
        x->focal = lr->other.focal_len > 0 ? lr->other.focal_len : 0;
        x->iso = lr->other.iso_speed > 0 ? (int)lroundf(lr->other.iso_speed) : 0;
    }
    libraw_close(lr);
}

/* Standalone images retain their full-file and first-page dimension checks.
 * Comic metadata is best effort, with a bounded probe for loose pages. */
static void image_info(comic_doc *d, int i, const char *path, int stat_file, struct page_info *info)
{
    const char *name = d ? d->names[i] : path;
    char full[PATH_MAX];
    if (d) path = d->dir && snprintf(full, sizeof full, "%s/%s", d->dir, name) < (int)sizeof full ? full : NULL;
    struct stat st;
    *info = (struct page_info){ .size = -1, .x.flash = -1 };
    if (path && stat_file && stat(path, &st) == 0) { info->size = st.st_size; info->mtime = st.st_mtime; }
    int raw = ext_is(extension(name), VIEW_RAW_EXTS);
    if (raw && path) { raw_info(path, NULL, 0, &info->x); return; }
    unsigned char *head = NULL, *whole = NULL;
    fz_buffer *b = NULL;
    fz_image *image = NULL;
    fz_var(head); fz_var(whole); fz_var(b); fz_var(image); fz_var(path);
    fz_try(ctx) {
        unsigned char *s;
        size_t n;
        if (d && path) {
            int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
            head = fd >= 0 ? malloc(INFO_HEAD) : NULL;
            ssize_t got = head ? pread(fd, head, INFO_HEAD, 0) : -1;
            n = got > 0 ? (size_t)got : 0;
            if (n == INFO_HEAD && info->size > INFO_HEAD && info->size <= INFO_MAX) {
                enum image_type type = image_type(head, n, NULL);
                if ((type == IMAGE_WEBP || type == IMAGE_HEIF || type == IMAGE_JXL) && (whole = malloc((size_t)info->size))) {
                    got = pread(fd, whole, (size_t)info->size, 0);
                    n = got > 0 ? (size_t)got : 0;
                }
            }
            if (fd >= 0) close(fd);
            s = whole ? whole : head;
        } else {
            b = d ? fz_read_archive_entry(ctx, d->arch, name) : fz_read_file(ctx, path);
            n = fz_buffer_storage(ctx, b, &s);
            if (d) info->size = (int64_t)n;
        }
        if (raw) raw_info(NULL, s, n, &info->x);
        else {
            struct exif *x = &info->x;
            if (n >= 4 && (!memcmp(s, "II*\0", 4) || !memcmp(s, "MM\0*", 4))) {
                exif_tiff(s, n, x);
            } else if (n >= 4 && s[0] == 0xFF && s[1] == 0xD8) {
                for (size_t i = 2; i + 4 <= n && s[i] == 0xFF && s[i + 1] != 0xDA;) {
                    size_t len = (size_t)s[i + 2] << 8 | s[i + 3];
                    if (s[i + 1] == 0xE1 && len >= 8 && i + 2 + len <= n && !memcmp(s + i + 4, "Exif\0\0", 6)) {
                        exif_tiff(s + i + 4, len - 2, x);
                        break;
                    }
                    i += 2 + len;
                }
            } else if (n >= 8 && !memcmp(s, "\x89PNG\r\n\x1A\n", 8)) {
                for (size_t i = 8; i + 12 <= n;) {
                    uint32_t len = u32(s + i, 0);
                    if ((uint64_t)i + 12 + len > n) break;
                    if (!memcmp(s + i + 4, "eXIf", 4)) { exif_tiff(s + i + 8, len, x); break; }
                    if (!memcmp(s + i + 4, "IDAT", 4) || !memcmp(s + i + 4, "IEND", 4)) break;
                    i += 12 + len;
                }
            } else {
                enum image_type type = image_type(s, n, NULL);
                if (type == IMAGE_WEBP) {
                    WebPData wd = { s, n };
                    WebPDemuxer *dmux = WebPDemux(&wd);
                    WebPChunkIterator it;
                    if (dmux && WebPDemuxGetChunk(dmux, "EXIF", 1, &it)) {
                        exif_tiff(it.chunk.bytes, it.chunk.size, x);
                        WebPDemuxReleaseChunkIterator(&it);
                    }
                    WebPDemuxDelete(dmux);
                } else if (type == IMAGE_HEIF) {
                    struct heif_context *hc = NULL;
                    struct heif_image_handle *handle = NULL;
                    heif_item_id id;
                    if (!heif_open_primary(s, n, &hc, &handle).code &&
                        heif_image_handle_get_list_of_metadata_block_IDs(handle, "Exif", &id, 1) == 1) {
                        size_t size = heif_image_handle_get_metadata_size(handle, id);
                        unsigned char *d = size >= 4 ? malloc(size) : NULL;
                        /* After a 4-byte offset to the TIFF header (ISO/IEC 23008-12). */
                        if (d && !heif_image_handle_get_metadata(handle, id, d).code && 4 + (uint64_t)u32(d, 0) < size) {
                            exif_tiff(d + 4 + u32(d, 0), size - 4 - u32(d, 0), x);
                        }
                        free(d);
                    }
                    if (handle) heif_image_handle_release(handle);
                    if (hc) heif_context_free(hc);
                } else if (n >= 12 && !memcmp(s, "\0\0\0\x0CJXL \r\n\x87\n", 12)) {
                    for (size_t i = 0; i + 8 <= n;) {
                        uint64_t len = u32(s + i, 0);
                        if (len < 8 || i + len > n) break;
                        if (!memcmp(s + i + 4, "Exif", 4) && len >= 12 && 12 + (uint64_t)u32(s + i + 8, 0) < len) {
                            exif_tiff(s + i + 12 + u32(s + i + 8, 0), len - 12 - u32(s + i + 8, 0), x);
                            break;
                        }
                        i += len;
                    }
                }
            }
        }
        if (!d && i == 0 && n >= 8 && fz_recognize_image_format(ctx, s) != FZ_IMAGE_UNKNOWN) {
            image = fz_new_image_from_buffer(ctx, b);
            uint8_t turn = fz_image_orientation(ctx, image);
            info->w = turn > 4 ? image->h : image->w; info->h = turn > 4 ? image->w : image->h;
        }
    }
    fz_always(ctx) { free(head); free(whole); fz_drop_image(ctx, image); fz_drop_buffer(ctx, b); }
    fz_catch(ctx) {
        if (!d) fz_rethrow(ctx);
        fz_report_error(ctx); say("comic book page %s: cannot read its information", name);
    }
}

struct comic_key {
    char *name, date[20];
    int64_t size;
    time_t mtime;
};
static int sort_mode;

/* Gwenview's order: by date (+ mtime), by size, or natural case-insensitive
 * name (Okular's collator / KIO's), then exact name. */
static int comic_cmp(const void *pa, const void *pb)
{
    const struct comic_key *a = pa, *b = pb;
    int key = sort_mode & VIEW_SORT_MASK, r = 0;
    if (key == VIEW_SORT_DATE) {
        r = strcmp(a->date, b->date);
        if (!r) r = (a->mtime > b->mtime) - (a->mtime < b->mtime);
    } else if (key == VIEW_SORT_SIZE) {
        r = (a->size > b->size) - (a->size < b->size);
    }
    if (!r) r = natural_cmp(a->name, b->name, 0);
    if (!r) r = strcmp(a->name, b->name);
    return (sort_mode & VIEW_SORT_DESCENDING) ? -r : r;
}

enum { COMIC_MUPDF, COMIC_DIR, COMIC_LIBARCHIVE };

static void open_comic(const char *path, int how, int mode)
{
    comic_doc *d = fz_new_derived_document(ctx, comic_doc);
    d->super.drop_document = comic_drop; d->super.count_pages = comic_count; d->super.load_page = comic_load;
    struct archive *la = NULL;
    fz_buffer *buf = NULL;
    struct comic_key *k = NULL;
    fz_var(la); fz_var(buf); fz_var(k);
    fz_try(ctx) {
        if (how == COMIC_DIR) {
            d->arch = fz_open_directory(ctx, path);
            d->dir = fz_strdup(ctx, path);
            comic_list_dir(d, path, "", 0, mode & VIEW_GALLERY ? 0 : 1);
        } else {
            int entries = 0, status = ARCHIVE_EOF;
            if (how == COMIC_MUPDF) {
                d->arch = fz_open_archive(ctx, path);
                entries = fz_count_archive_entries(ctx, d->arch);
            } else {
                /* Libarchive images are retained in memory. */
                la = archive_read_new();
                archive_read_support_filter_all(la);
                archive_read_support_format_all(la);
                if (archive_read_open_filename(la, path, 65536) != ARCHIVE_OK) fz_throw(ctx, FZ_ERROR_FORMAT, "%s", archive_error_string(la));
                d->arch = fz_new_tree_archive(ctx, NULL);
            }
            struct archive_entry *e = NULL;
            for (int i = 0; la ? (status = archive_read_next_header(la, &e)) == ARCHIVE_OK : i < entries;) {
                const char *name;
                if (la) {
                    if (archive_entry_filetype(e) != AE_IFREG) continue;
                    name = archive_entry_pathname_utf8(e);
                    if (!name) name = archive_entry_pathname(e);
                } else name = fz_list_archive_entry(ctx, d->arch, i++);
                if (!name || !is_image_name(name)) continue;
                if (la) {
                    la_int64_t size = archive_entry_size(e);
                    buf = fz_new_buffer(ctx, size > 0 ? (size_t)size : 65536);
                    for (;;) {
                        char chunk[65536];
                        la_ssize_t n = archive_read_data(la, chunk, sizeof chunk);
                        if (n == 0) break;
                        if (n < 0) fz_throw(ctx, FZ_ERROR_FORMAT, "%s: %s", name, archive_error_string(la));
                        fz_append_data(ctx, buf, chunk, (size_t)n);
                    }
                    fz_tree_archive_add_buffer(ctx, d->arch, name, buf);
                    fz_drop_buffer(ctx, buf); buf = NULL;
                }
                void *names = d->names;
                fz_grow(ctx, &names, &d->cap, d->count, sizeof *d->names);
                d->names = names; d->names[d->count] = fz_strdup(ctx, name); d->count++;
            }
            if (la && status != ARCHIVE_EOF) fz_throw(ctx, FZ_ERROR_FORMAT, "%s", archive_error_string(la));
        }
        if (d->count == 0) { open_empty = 1; fz_throw(ctx, FZ_ERROR_FORMAT, "no images in this comic book"); }
        int key = mode & VIEW_SORT_MASK;
        k = fz_malloc_array(ctx, d->count, struct comic_key);
        for (int i = 0; i < d->count; i++) {
            k[i] = (struct comic_key){ .name = d->names[i] };
            if (key == VIEW_SORT_DATE || key == VIEW_SORT_SIZE) {
                struct page_info info;
                image_info(d, i, NULL, 1, &info);
                k[i].size = info.size; k[i].mtime = info.mtime;
                const char *const tags[] = { info.x.date, info.x.date_image, info.x.digitized, info.x.date_file };
                int dated = 0;
                for (size_t j = 0; j < sizeof tags / sizeof *tags && !dated; j++) {
                    struct tm tm = { 0 };
                    const char *end = strptime(tags[j], "%Y:%m:%d %H:%M:%S", &tm);
                    if (end && !*end) { snprintf(k[i].date, sizeof k[i].date, "%s", tags[j]); dated = 1; }
                }
                if (!dated) exif_time(k[i].date, sizeof k[i].date, info.mtime);
            }
        }
        sort_mode = mode;
        qsort(k, (size_t)d->count, sizeof *k, comic_cmp);
        for (int i = 0; i < d->count; i++) d->names[i] = k[i].name;
    }
    fz_always(ctx) { fz_free(ctx, k); fz_drop_buffer(ctx, buf); if (la) archive_read_free(la); }
    fz_catch(ctx) { fz_drop_document(ctx, &d->super); fz_rethrow(ctx); }
    comic = d; doc = &d->super;
    snprintf(format, sizeof format, "%s", "Comic book"); has_text = 0;
}

/* DjVu, by djvulibre as in Okular. Its text layer is words with boxes in
 * page pixels from the bottom left; here they are points from the top left
 * like MuPDF's, and search and selection work on them by words. A page's
 * initial rotation is drawn, but its text is taken as unrotated. */
static ddjvu_context_t *djvu_ctx;
static ddjvu_document_t *djvu_doc;

struct djvu_word {
    fz_rect box;
    int line;
    char *text;
};

static struct {
    int page, count, cap;
    struct djvu_word *words;
} dtext = { .page = -1 };

static void djvu_messages(int wait)
{
    const ddjvu_message_t *m;
    if (wait) ddjvu_message_wait(djvu_ctx);
    while ((m = ddjvu_message_peek(djvu_ctx)) != NULL) {
        if (m->m_any.tag == DDJVU_ERROR) say("DjVu: %s", m->m_error.message);
        ddjvu_message_pop(djvu_ctx);
    }
}

static ddjvu_pageinfo_t djvu_info(int n)
{
    ddjvu_pageinfo_t info;
    ddjvu_status_t s;
    if (n < 0 || n >= npages) fz_throw(ctx, FZ_ERROR_ARGUMENT, "no page %d", n);
    while ((s = ddjvu_document_get_pageinfo(djvu_doc, n, &info)) < DDJVU_JOB_OK) djvu_messages(1);
    if (s != DDJVU_JOB_OK || info.dpi <= 0 || info.width <= 0 || info.height <= 0)
        fz_throw(ctx, FZ_ERROR_FORMAT, "broken DjVu page %d", n + 1);
    return info;
}

/* Page n's index for a DjVu link: "#12" (the 12th page), "#+1"/"#-1"
 * (relative to page from), or "#name" (a page's file id, name or title). */
static int djvu_target(const char *url, int from)
{
    if (!url || url[0] != '#') return -1;
    const char *s = url + 1;
    char *end;
    if (*s == '+' || *s == '-') {
        long d = strtol(s, &end, 10);
        return *end || from + d < 0 || from + d >= npages ? -1 : (int)(from + d);
    }
    long n = strtol(s, &end, 10);
    if (*s && !*end) return n >= 1 && n <= npages ? (int)n - 1 : -1;
    for (int i = 0, files = ddjvu_document_get_filenum(djvu_doc); i < files; i++) {
        ddjvu_fileinfo_t fi;
        if (ddjvu_document_get_fileinfo(djvu_doc, i, &fi) != DDJVU_JOB_OK || fi.type != 'P') continue;
        if ((fi.id && !strcmp(fi.id, s)) || (fi.name && !strcmp(fi.name, s)) || (fi.title && !strcmp(fi.title, s))) return fi.pageno;
    }
    return -1;
}

static void djvu_walk(miniexp_t e, const ddjvu_pageinfo_t *info, int *line, int depth)
{
    if (!miniexp_consp(e) || depth > 32) return;
    miniexp_t type = miniexp_car(e);
    int c[4];
    for (int i = 0; i < 4; i++) {
        miniexp_t v = miniexp_nth(i + 1, e);
        if (!miniexp_numberp(v)) return;
        c[i] = miniexp_to_int(v);
    }
    miniexp_t rest = miniexp_cdr(miniexp_cdr(miniexp_cdr(miniexp_cdr(miniexp_cdr(e)))));
    if (miniexp_symbolp(type) && !strcmp(miniexp_to_name(type), "line")) (*line)++;
    if (miniexp_stringp(miniexp_car(rest))) {
        if (dtext.count == dtext.cap) {
            int cap = dtext.cap ? dtext.cap * 2 : 256;
            struct djvu_word *w = realloc(dtext.words, (size_t)cap * sizeof *w);
            if (!w) return;
            dtext.words = w; dtext.cap = cap;
        }
        char *text = strdup(miniexp_to_str(miniexp_car(rest)));
        float s = 72.0f / info->dpi;
        fz_rect box = { c[0] * s, (info->height - c[3]) * s, c[2] * s, (info->height - c[1]) * s };
        if (text) dtext.words[dtext.count++] = (struct djvu_word){ box, *line, text };
        return;
    }
    for (; miniexp_consp(rest); rest = miniexp_cdr(rest)) djvu_walk(miniexp_car(rest), info, line, depth + 1);
}

/* Page n's words, kept for the requests about it in a row. */
static void djvu_text(int n)
{
    if (n >= 0 && dtext.page == n) return;
    ddjvu_pageinfo_t info = {0};
    if (n >= 0) info = djvu_info(n);
    for (int i = 0; i < dtext.count; i++) free(dtext.words[i].text);
    free(dtext.words);
    memset(&dtext, 0, sizeof dtext);
    dtext.page = -1;
    if (n < 0) return;
    miniexp_t e;
    while ((e = ddjvu_document_get_pagetext(djvu_doc, n, "word")) == miniexp_dummy) djvu_messages(1);
    int line = 0;
    djvu_walk(e, &info, &line, 0);
    ddjvu_miniexp_release(djvu_doc, e);
    dtext.page = n;
}

/* The page's words as one string (spaces between words, newlines between
 * lines), with each character's word and place in it, for searching. */
struct runes { int *cp, *word, *index, n; };

/* The boxes of characters from to to (a word's box divided evenly among
 * its characters), one a line, appended as view_rects of hit. */
static int djvu_boxes(fz_buffer *out, const struct runes *s, int from, int to, int hit)
{
    int count = 0, cur_line = -1;
    struct view_rect cur = { 0 };
    for (int i = from; i < to; i++) {
        int w = s->word[i];
        if (w < 0) continue;
        const struct djvu_word *wd = &dtext.words[w];
        int len = fz_utflen(wd->text);
        float cw = (wd->box.x1 - wd->box.x0) / (len > 0 ? len : 1);
        fz_rect b = { wd->box.x0 + cw * s->index[i], wd->box.y0, wd->box.x0 + cw * (s->index[i] + 1), wd->box.y1 };
        if (wd->line != cur_line) {
            if (cur_line >= 0) { fz_append_data(ctx, out, &cur, sizeof cur); count++; }
            cur = (struct view_rect){ b.x0, b.y0, b.x1, b.y1, hit };
            cur_line = wd->line;
        } else {
            cur.x0 = fminf(cur.x0, b.x0); cur.y0 = fminf(cur.y0, b.y0);
            cur.x1 = fmaxf(cur.x1, b.x1); cur.y1 = fmaxf(cur.y1, b.y1);
        }
    }
    if (cur_line >= 0) { fz_append_data(ctx, out, &cur, sizeof cur); count++; }
    return count;
}

/* Words a to b of the page's text appended to out, a space between words and
 * a new line between lines: the bytes appended. */
static size_t djvu_join(fz_buffer *out, int a, int b)
{
    size_t at = fz_buffer_storage(ctx, out, NULL);
    for (int i = a; i <= b; i++) {
        if (i > a) fz_append_byte(ctx, out, dtext.words[i].line != dtext.words[i - 1].line ? '\n' : ' ');
        fz_append_string(ctx, out, dtext.words[i].text);
    }
    return fz_buffer_storage(ctx, out, NULL) - at;
}

static void words_reply(fz_buffer *boxes, fz_buffer *texts, struct view_reply *r, struct out *o)
{
    unsigned char *s;
    size_t n = fz_buffer_storage(ctx, boxes, &s);
    o->buf = fz_new_buffer(ctx, n + 16);
    fz_append_data(ctx, o->buf, s, n);
    r->count = (int)(n / sizeof(struct view_rect));
    n = fz_buffer_storage(ctx, texts, &s);
    fz_append_data(ctx, o->buf, s, n);
    r->w = (int)n;
}

static void djvu_outline_walk(fz_buffer *out, miniexp_t items, int level, int *count)
{
    for (; miniexp_consp(items) && level < 64; items = miniexp_cdr(items)) {
        /* ("title" "#page" children ...) */
        miniexp_t item = miniexp_car(items);
        if (!miniexp_consp(item) || !miniexp_stringp(miniexp_car(item))) continue;
        miniexp_t url = miniexp_nth(1, item);
        struct view_outline v = { level, -1, 0, "" };
        snprintf(v.title, sizeof v.title, "%s", miniexp_to_str(miniexp_car(item)));
        if (miniexp_stringp(url)) v.page = djvu_target(miniexp_to_str(url), 0);
        fz_append_data(ctx, out, &v, sizeof v);
        (*count)++;
        djvu_outline_walk(out, miniexp_cddr(item), level + 1, count);
    }
}

/* DjVu query ops: SEARCH, SELECT, WORDS, LINKS, OUTLINE. */
static void djvu_op(const struct view_request *q, struct view_reply *r, struct out *o)
{
    if (q->op == VIEW_OUTLINE) {
        miniexp_t e;
        while ((e = ddjvu_document_get_outline(djvu_doc)) == miniexp_dummy) djvu_messages(1);
        o->buf = fz_new_buffer(ctx, 256);
        fz_try(ctx) {
            if (miniexp_consp(e) && miniexp_symbolp(miniexp_car(e)) && !strcmp(miniexp_to_name(miniexp_car(e)), "bookmarks"))
                djvu_outline_walk(o->buf, miniexp_cdr(e), 0, &r->count);
        }
        fz_always(ctx) ddjvu_miniexp_release(djvu_doc, e);
        fz_catch(ctx) fz_rethrow(ctx);
        return;
    }
    if (q->op == VIEW_LINKS) {
        ddjvu_pageinfo_t info = djvu_info(q->page);
        miniexp_t anno;
        while ((anno = ddjvu_document_get_pageanno(djvu_doc, q->page)) == miniexp_dummy) djvu_messages(1);
        miniexp_t *links = ddjvu_anno_get_hyperlinks(anno);
        o->buf = fz_new_buffer(ctx, 256);
        fz_try(ctx) {
            for (int i = 0; links && links[i]; i++) {
                /* (maparea URL COMMENT AREA ...); URL is "href" or (url "href" "target"). */
                miniexp_t url = miniexp_nth(1, links[i]), area = miniexp_nth(3, links[i]);
                if (miniexp_consp(url)) url = miniexp_nth(1, url);
                if (!miniexp_stringp(url) || !miniexp_consp(area)) continue;
                int x0 = INT_MAX, y0 = INT_MAX, x1 = INT_MIN, y1 = INT_MIN, k = 0, v[64];
                const char *shape = miniexp_symbolp(miniexp_car(area)) ? miniexp_to_name(miniexp_car(area)) : "";
                for (miniexp_t p = miniexp_cdr(area); miniexp_consp(p) && k < 64; p = miniexp_cdr(p))
                    if (miniexp_numberp(miniexp_car(p))) v[k++] = miniexp_to_int(miniexp_car(p));
                if (!strcmp(shape, "poly") || !strcmp(shape, "line")) {
                    for (int j = 0; j + 1 < k; j += 2) {
                        x0 = v[j] < x0 ? v[j] : x0; x1 = v[j] > x1 ? v[j] : x1;
                        y0 = v[j + 1] < y0 ? v[j + 1] : y0; y1 = v[j + 1] > y1 ? v[j + 1] : y1;
                    }
                } else if (k >= 4) { x0 = v[0], y0 = v[1], x1 = v[0] + v[2], y1 = v[1] + v[3]; }
                if (x0 > x1 || y0 > y1) continue;
                float s = 72.0f / info.dpi;
                fz_rect b = { x0 * s, (info.height - y1) * s, x1 * s, (info.height - y0) * s };
                struct view_link l = { b.x0, b.y0, b.x1, b.y1, -1, 0, 0, "" };
                const char *href = miniexp_to_str(url);
                snprintf(l.uri, sizeof l.uri, "%s", href);
                if (href[0] == '#' && (l.page = djvu_target(href, q->page)) < 0) continue;
                fz_append_data(ctx, o->buf, &l, sizeof l);
                r->count++;
            }
        }
        fz_always(ctx) { free(links); ddjvu_miniexp_release(djvu_doc, anno); }
        fz_catch(ctx) fz_rethrow(ctx);
        return;
    }
    djvu_text(q->page);
    if (q->op == VIEW_WORDS) {
        fz_buffer *boxes = fz_new_buffer(ctx, 256), *texts = NULL;
        fz_var(texts);
        fz_try(ctx) {
            texts = fz_new_buffer(ctx, 256);
            for (int i = 0; i < dtext.count; i++) {
                const struct djvu_word *w = &dtext.words[i];
                if (!(w->box.x0 < fmaxf(q->ax, q->bx) && w->box.x1 > fminf(q->ax, q->bx) &&
                      w->box.y0 < fmaxf(q->ay, q->by) && w->box.y1 > fminf(q->ay, q->by))) continue;
                struct view_rect v = { w->box.x0, w->box.y0, w->box.x1, w->box.y1, w->line };
                fz_append_data(ctx, boxes, &v, sizeof v);
                fz_append_string(ctx, texts, w->text);
                fz_append_byte(ctx, texts, 0);
            }
            words_reply(boxes, texts, r, o);
        }
        fz_always(ctx) { fz_drop_buffer(ctx, boxes); fz_drop_buffer(ctx, texts); }
        fz_catch(ctx) fz_rethrow(ctx);
        return;
    }
    int needle[VIEW_TEXT], m = 0, a = -1, b = -1;
    if (q->op == VIEW_SEARCH) {
        int c;
        for (const char *t = q->text; *t && m < VIEW_TEXT;) {
            t += fz_chartorune(&c, t);
            needle[m++] = isspace(c) ? ' ' : fz_tolower(c);
        }
        if (m == 0) return;
    } else {
        o->buf = fz_new_buffer(ctx, 256);
        float px[2] = { q->ax, q->bx }, py[2] = { q->ay, q->by };
        int end[2] = { -1, -1 };
        for (int k = 0; k < 2; k++) {
            float bd = INFINITY;
            for (int i = 0; i < dtext.count; i++) {
                fz_rect bx = dtext.words[i].box;
                float dx = px[k] < bx.x0 ? bx.x0 - px[k] : px[k] > bx.x1 ? px[k] - bx.x1 : 0;
                float dy = py[k] < bx.y0 ? bx.y0 - py[k] : py[k] > bx.y1 ? py[k] - bx.y1 : 0;
                if (dx * dx + dy * dy < bd) { bd = dx * dx + dy * dy; end[k] = i; }
            }
        }
        a = end[0]; b = end[1];
        if (a < 0 || b < 0) return;
        if (a > b) { int t = a; a = b; b = t; }
        if (q->mode == VIEW_SELECT_LINES) {
            while (a > 0 && dtext.words[a - 1].line == dtext.words[a].line) a--;
            while (b + 1 < dtext.count && dtext.words[b + 1].line == dtext.words[b].line) b++;
        }
    }
    struct runes s = { 0 };
    fz_var(s);
    if (!o->buf) o->buf = fz_new_buffer(ctx, 256);
    fz_try(ctx) {
        size_t cap = 16;
        for (int i = 0; i < dtext.count; i++) cap += strlen(dtext.words[i].text) + 1;
        s.cp = fz_malloc_array(ctx, cap, int); s.word = fz_malloc_array(ctx, cap, int); s.index = fz_malloc_array(ctx, cap, int);
        for (int i = 0; i < dtext.count; i++) {
            if (i > 0) { s.cp[s.n] = ' '; s.word[s.n] = -1; s.index[s.n++] = 0; }
            int k = 0, c;
            for (const char *t = dtext.words[i].text; *t; k++) {
                t += fz_chartorune(&c, t);
                s.cp[s.n] = fz_tolower(c); s.word[s.n] = i; s.index[s.n++] = k;
            }
        }
        if (q->op == VIEW_SEARCH) {
            for (int i = 0, hit = 0; i + m <= s.n; i++) {
                if (memcmp(&s.cp[i], needle, (size_t)m * sizeof *needle)) continue;
                r->count += djvu_boxes(o->buf, &s, i, i + m, hit++);
                i += m - 1;
            }
        } else {
            int from = 0, to = 0;
            while (from < s.n && s.word[from] != a) from++;
            for (to = from; to < s.n && (s.word[to] < 0 || s.word[to] <= b); to++) {}
            r->count = djvu_boxes(o->buf, &s, from, to, 0);
            r->w = (int)djvu_join(o->buf, a, b); /* the selected text, after its boxes */
        }
    }
    fz_always(ctx) { fz_free(ctx, s.cp); fz_free(ctx, s.word); fz_free(ctx, s.index); }
    fz_catch(ctx) fz_rethrow(ctx);
}

/* PostScript and EPS, by libspectre (Ghostscript) as Okular's spectre
 * generator: pages drawn, no text. */
static SpectreDocument *ps;

/* DjVu and PostScript are native backends; DVI uses dvipdfmx in a private
 * directory, then opens the resulting PDF through MuPDF. */
static void open_special(const char *path, struct view_reply *r, enum document_kind backend)
{
    static const char *const names[] = { [MUPDF] = "DVI", [DJVU] = "DjVu", [PS] = "PostScript" };
    kind = backend; has_text = backend != PS;
    snprintf(format, sizeof format, "%s", names[backend]);
    if (backend == DJVU) {
        djvu_ctx = ddjvu_context_create("view-render");
        djvu_doc = djvu_ctx ? ddjvu_document_create_by_filename_utf8(djvu_ctx, path, 1) : NULL;
        if (!djvu_doc) { fail(r, EINVAL, "Cannot open this DjVu document"); return; }
        while (!ddjvu_document_decoding_done(djvu_doc)) djvu_messages(1);
        djvu_messages(0);
        if (ddjvu_document_decoding_error(djvu_doc) || (npages = ddjvu_document_get_pagenum(djvu_doc)) <= 0)
            fail(r, EINVAL, "Broken DjVu document");
        return;
    }
    if (backend == PS) {
        ps = spectre_document_new();
        spectre_document_load(ps, path);
        SpectreStatus s = spectre_document_status(ps);
        if (s != SPECTRE_STATUS_SUCCESS) fail(r, EINVAL, "PostScript: %s", spectre_status_to_string(s));
        else if ((npages = (int)spectre_document_get_n_pages(ps)) <= 0) fail(r, EINVAL, "PostScript without pages");
        return;
    }
    char dir[] = "/tmp/view-render-XXXXXX", pdf[64], cwd[PATH_MAX];
    if (access(DVIPDFMX, X_OK) != 0) { fail(r, ENOENT, "DVI needs TeX: install texlive-bin"); return; }
    if (data_fd < 0 && base_path_parent(path, cwd, sizeof cwd) < 0) {
        fail(r, errno, "Cannot resolve the DVI directory: %s", strerror(errno)); return;
    }
    if (!mkdtemp(dir)) { fail(r, errno, "Cannot make a temporary directory: %s", strerror(errno)); return; }
    snprintf(pdf, sizeof pdf, "%s/out.pdf", dir);
    /* Resolve \special files beside a loose DVI. For an unpacked DVI keep
     * only its memfd (at the same number) and use the temporary directory. */
    int rc = base_child_run(&(struct base_child_spec){ .path = DVIPDFMX, .flags = BASE_CHILD_CLOSE_FDS,
        .argv = (char *[]){ "dvipdfmx", "-q", "-o", pdf, (char *)path, NULL },
        .sandbox = &(struct base_child_sandbox){ .cwd = data_fd < 0 ? cwd : dir },
        .map = &(struct base_fd_map){ data_fd, data_fd }, .nmaps = data_fd >= 0 });
    if (rc == 0) {
        fz_try(ctx) doc = fz_open_document(ctx, pdf);
        fz_catch(ctx) fail(r, EINVAL, "dvipdfmx's PDF: %s", fz_caught_message(ctx));
    } else if (rc < 0) fail(r, errno, "Cannot run dvipdfmx: %s", strerror(errno));
    else fail(r, EINVAL, "dvipdfmx could not convert this DVI file");
    unlink(pdf); /* MuPDF keeps it open */
    rmdir(dir);
}

/* MuPDF documents. Coordinates are moved so the page's top left is (0, 0). */
static void drop_page(void)
{
    fz_drop_stext_page(ctx, page_text); fz_drop_page(ctx, page);
    page_text = NULL; page = NULL; page_no = -1;
}

/* Page n, loaded once for the requests about it in a row. */
static void load_page(int n)
{
    if (n < 0 || n >= npages) fz_throw(ctx, FZ_ERROR_ARGUMENT, "no page %d", n);
    if (n == page_no) return;
    drop_page();
    page = fz_load_page(ctx, doc, n);
    page_no = n;
    page_box = fz_bound_page(ctx, page);
}

/* Its text, made with the cookie SIGUSR1 aborts. */
static fz_stext_page *load_text(int n)
{
    load_page(n);
    if (page_text) return page_text;
    fz_stext_options opts;
    fz_init_stext_options(ctx, &opts);
    fz_stext_page *t = fz_new_stext_page(ctx, page_box);
    fz_device *dev = NULL;
    fz_var(dev);
    fz_try(ctx) {
        dev = fz_new_stext_device(ctx, t, &opts);
        fz_run_page(ctx, page, dev, fz_identity, &cookie);
        fz_close_device(ctx, dev);
        if (cookie.abort) fz_throw(ctx, FZ_ERROR_ABORT, "cancelled");
    }
    fz_always(ctx) fz_drop_device(ctx, dev);
    fz_catch(ctx) { fz_drop_stext_page(ctx, t); fz_rethrow(ctx); }
    return page_text = t;
}

/* An internal link's page and place on it: the page, or -1. An outline
 * item without a URI supplies its destination directly. */
static int resolve(const char *uri, const fz_outline *item, float *x, float *y)
{
    fz_location loc;
    float lx, ly;
    if (item) { loc = item->page; lx = 0; ly = item->y; }
    else { fz_link_dest d = fz_resolve_link_dest(ctx, doc, uri); loc = d.loc; lx = d.x; ly = d.y; }
    int n = loc.chapter < 0 ? -1 : fz_page_number_from_location(ctx, doc, loc);
    if (!item && (n < 0 || n >= npages)) return -1;
    fz_rect box = {0};
    if (n == page_no) box = page_box;
    else {
        fz_page *p = NULL;
        fz_var(p); fz_var(box);
        fz_try(ctx) { p = fz_load_page(ctx, doc, n); box = fz_bound_page(ctx, p); }
        fz_always(ctx) fz_drop_page(ctx, p);
        fz_catch(ctx) fz_report_error(ctx);
    }
    if (item) *y = (isfinite(ly) ? ly : 0) - box.y0;
    else {
        *x = fmaxf(0, isfinite(lx) && lx ? lx - box.x0 : 0);
        *y = fmaxf(0, isfinite(ly) && ly ? ly - box.y0 : 0);
    }
    return n;
}

struct hits { fz_buffer *buf; fz_point o; int hit, count; };

static int on_hit(fz_context *c, void *opaque, int n, fz_quad *quads)
{
    struct hits *h = opaque;
    for (int i = 0; i < n; i++) {
        fz_rect b = fz_rect_from_quad(quads[i]);
        struct view_rect v = { b.x0 - h->o.x, b.y0 - h->o.y, b.x1 - h->o.x, b.y1 - h->o.y, h->hit };
        fz_append_data(c, h->buf, &v, sizeof v);
        h->count++;
    }
    h->hit++;
    return 0;
}

/* The text of page t (loaded) from (ax, ay) to (bx, by), as a selection in
 * mode snaps it: its ends in *a and *b, its quads (at most MAX_QUADS, in
 * *quads, which the caller frees) and their count. */
static int select_text(fz_stext_page *t, const struct view_request *q, int mode, fz_point *a, fz_point *b, fz_quad **quads)
{
    *a = fz_make_point(q->ax + page_box.x0, q->ay + page_box.y0);
    *b = fz_make_point(q->bx + page_box.x0, q->by + page_box.y0);
    fz_quad h = fz_snap_selection(ctx, t, a, b, mode);
    /* From the middles of the snapped ends: MuPDF ends a selection at a
     * line's last character on its lower corner, which a closely set next
     * line (reflowed text) would then claim. */
    *a = fz_make_point((h.ul.x + h.ll.x) / 2, (h.ul.y + h.ll.y) / 2);
    *b = fz_make_point((h.ur.x + h.lr.x) / 2, (h.ur.y + h.lr.y) / 2);
    *quads = fz_malloc_array(ctx, MAX_QUADS, fz_quad);
    return fz_highlight_selection(ctx, t, *a, *b, *quads, MAX_QUADS);
}

static void outline_walk(fz_buffer *out, fz_outline *item, int level, int *count)
{
    for (; item && level < 64; item = item->next) {
        struct view_outline v = { level, -1, 0, "" };
        copy_text(v.title, sizeof v.title, item->title, 1);
        if (item->uri && !fz_is_external_link(ctx, item->uri)) {
            float x;
            v.page = resolve(item->uri, NULL, &x, &v.y);
        } else if (!item->uri && item->page.chapter >= 0) {
            v.page = resolve(NULL, item, NULL, &v.y);
        }
        fz_append_data(ctx, out, &v, sizeof v);
        (*count)++;
        outline_walk(out, item->down, level + 1, count);
    }
}

/* Page queries: MuPDF and DjVu supply them; PostScript returns no payload. */
static void query_page(const struct view_request *q, struct view_reply *r, struct out *o)
{
    if (kind == DJVU) { djvu_op(q, r, o); return; }
    if (kind != MUPDF) return;
    static const int modes[] = { FZ_SELECT_CHARS, FZ_SELECT_WORDS, FZ_SELECT_LINES };
    if (q->op == VIEW_OUTLINE) {
        fz_outline *ol = fz_load_outline(ctx, doc);
        fz_try(ctx) {
            o->buf = fz_new_buffer(ctx, 256);
            outline_walk(o->buf, ol, 0, &r->count);
        }
        fz_always(ctx) fz_drop_outline(ctx, ol);
        fz_catch(ctx) fz_rethrow(ctx);
        return;
    }
    if (q->op == VIEW_LINKS) {
        load_page(q->page);
        fz_link *links = fz_load_links(ctx, page);
        fz_try(ctx) {
            o->buf = fz_new_buffer(ctx, 256);
            for (fz_link *l = links; l; l = l->next) {
                if (!l->uri) continue;
                struct view_link v = { l->rect.x0 - page_box.x0, l->rect.y0 - page_box.y0,
                                       l->rect.x1 - page_box.x0, l->rect.y1 - page_box.y0, -1, 0, 0, "" };
                copy_text(v.uri, sizeof v.uri, l->uri, 1);
                if (!fz_is_external_link(ctx, l->uri) && (v.page = resolve(l->uri, NULL, &v.x, &v.y)) < 0) continue;
                fz_append_data(ctx, o->buf, &v, sizeof v);
                r->count++;
            }
        }
        fz_always(ctx) fz_drop_link(ctx, links);
        fz_catch(ctx) fz_rethrow(ctx);
        return;
    }
    fz_stext_page *t = load_text(q->page);
    if (q->op == VIEW_SEARCH) {
        o->buf = fz_new_buffer(ctx, 256);
        struct hits h = { o->buf, { page_box.x0, page_box.y0 }, 0, 0 };
        if (q->text[0]) fz_search_stext_page_cb(ctx, t, q->text, on_hit, &h);
        r->count = h.count;
        return;
    }
    if (q->op == VIEW_SELECT) {
        fz_point a, b;
        fz_quad *quads = NULL;
        char *text = NULL;
        fz_var(quads); fz_var(text);
        fz_try(ctx) {
            int n = select_text(t, q, q->mode >= 0 && q->mode <= VIEW_SELECT_LINES ? modes[q->mode] : FZ_SELECT_CHARS, &a, &b, &quads);
            o->buf = fz_new_buffer(ctx, (size_t)n * sizeof(struct view_rect) + 256);
            for (int i = 0; i < n; i++) {
                fz_rect box = fz_rect_from_quad(quads[i]);
                struct view_rect v = { box.x0 - page_box.x0, box.y0 - page_box.y0, box.x1 - page_box.x0, box.y1 - page_box.y0, 0 };
                fz_append_data(ctx, o->buf, &v, sizeof v);
            }
            text = fz_copy_selection(ctx, t, a, b, 0);
            fz_append_data(ctx, o->buf, text, strlen(text));
            r->count = n; r->w = (int)strlen(text);
        }
        fz_always(ctx) { fz_free(ctx, quads); fz_free(ctx, text); }
        fz_catch(ctx) fz_rethrow(ctx);
        return;
    }
    /* VIEW_WORDS: characters between white space, on a line. */
    fz_buffer *boxes = fz_new_buffer(ctx, 256), *texts = NULL, *word = NULL;
    fz_var(texts); fz_var(word);
    fz_try(ctx) {
        texts = fz_new_buffer(ctx, 256);
        word = fz_new_buffer(ctx, 64);
        int line = 0;
        for (fz_stext_block *b = t->first_block; b; b = b->next) {
            if (b->type != FZ_STEXT_BLOCK_TEXT) continue;
            for (fz_stext_line *l = b->u.t.first_line; l; l = l->next, line++) {
                fz_rect box = fz_empty_rect;
                for (fz_stext_char *c = l->first_char;; c = c->next) {
                    int space = !c || c->c == ' ' || c->c == '\t' || c->c == 0xA0 || c->c == 0x3000;
                    if (space && !fz_is_empty_rect(box)) {
                        fz_rect at = fz_translate_rect(box, -page_box.x0, -page_box.y0);
                        if (at.x0 < fmaxf(q->ax, q->bx) && at.x1 > fminf(q->ax, q->bx) &&
                            at.y0 < fmaxf(q->ay, q->by) && at.y1 > fminf(q->ay, q->by)) {
                            struct view_rect v = { at.x0, at.y0, at.x1, at.y1, line };
                            unsigned char *s;
                            size_t n = fz_buffer_storage(ctx, word, &s);
                            fz_append_data(ctx, boxes, &v, sizeof v); fz_append_data(ctx, texts, s, n); fz_append_byte(ctx, texts, 0);
                        }
                        fz_clear_buffer(ctx, word);
                        box = fz_empty_rect;
                    }
                    if (!c) break;
                    if (space) continue;
                    box = fz_union_rect(box, fz_rect_from_quad(c->quad));
                    fz_append_rune(ctx, word, c->c);
                }
            }
        }
        words_reply(boxes, texts, r, o);
    }
    fz_always(ctx) { fz_drop_buffer(ctx, boxes); fz_drop_buffer(ctx, texts); fz_drop_buffer(ctx, word); }
    fz_catch(ctx) fz_rethrow(ctx);
}

/* PDF fonts, as Okular's Properties > Fonts lists them (poppler's
 * FontInfoScanner): those of every page's resources and of the forms they
 * use, each once. */
struct seen {
    int *num, n, cap;
};

static int seen_before(struct seen *s, pdf_obj *obj)
{
    int num = pdf_to_num(ctx, obj);
    if (!num) return 0; /* a direct object: cannot be shared */
    for (int i = 0; i < s->n; i++) if (s->num[i] == num) return 1;
    void *items = s->num;
    fz_grow(ctx, &items, &s->cap, s->n, sizeof *s->num);
    s->num = items;
    s->num[s->n++] = num;
    return 0;
}

static void scan_resources(fz_buffer *b, pdf_obj *res, struct seen *s, int depth)
{
    if (!res || depth > 8) return;
    pdf_obj *fonts = pdf_dict_get(ctx, res, PDF_NAME(Font));
    for (int i = 0, n = pdf_dict_len(ctx, fonts); i < n; i++) {
        pdf_obj *font = pdf_dict_get_val(ctx, fonts, i);
        if (!pdf_is_dict(ctx, font) || seen_before(s, font)) continue;
        pdf_obj *subtype = pdf_dict_get(ctx, font, PDF_NAME(Subtype)), *desc_font = font;
        const char *name = pdf_to_name(ctx, pdf_dict_get(ctx, font, PDF_NAME(BaseFont))), *type = "Unknown";
        if (pdf_name_eq(ctx, subtype, PDF_NAME(Type0))) {
            desc_font = pdf_array_get(ctx, pdf_dict_get(ctx, font, PDF_NAME(DescendantFonts)), 0);
            type = pdf_name_eq(ctx, pdf_dict_get(ctx, desc_font, PDF_NAME(Subtype)), PDF_NAME(CIDFontType2)) ? "CID TrueType" : "CID Type 0";
        } else if (pdf_name_eq(ctx, subtype, PDF_NAME(Type1)) || pdf_name_eq(ctx, subtype, PDF_NAME(MMType1))) type = "Type 1";
        else if (pdf_name_eq(ctx, subtype, PDF_NAME(TrueType))) type = "TrueType";
        else if (pdf_name_eq(ctx, subtype, PDF_NAME(Type3))) type = "Type 3";
        pdf_obj *desc = pdf_dict_get(ctx, desc_font, PDF_NAME(FontDescriptor));
        pdf_obj *file3 = pdf_dict_get(ctx, desc, PDF_NAME(FontFile3));
        int embedded = pdf_dict_get(ctx, desc, PDF_NAME(FontFile)) || pdf_dict_get(ctx, desc, PDF_NAME(FontFile2)) || file3;
        const char *f3 = pdf_to_name(ctx, pdf_dict_get(ctx, file3, PDF_NAME(Subtype)));
        char kind_[32];
        snprintf(kind_, sizeof kind_, "%s%s", type, !strcmp(f3, "Type1C") || !strcmp(f3, "CIDFontType0C") ? "C" : !strcmp(f3, "OpenType") ? " (OpenType)" : "");
        /* "ABCDEF+Name" is a subset. */
        int subset = strlen(name) > 7 && name[6] == '+';
        for (int j = 0; subset && j < 6; j++) subset = name[j] >= 'A' && name[j] <= 'Z';
        if (pdf_name_eq(ctx, subtype, PDF_NAME(Type3)) && !*name) name = "[Type 3 font]";
        fz_append_printf(ctx, b, "Font\t%s (%s, %s)\n", *name ? name + (subset ? 7 : 0) : "[none]", kind_,
                         embedded ? subset ? "embedded subset" : "embedded" : "not embedded");
    }
    pdf_obj *xobjs = pdf_dict_get(ctx, res, PDF_NAME(XObject));
    for (int i = 0, n = pdf_dict_len(ctx, xobjs); i < n; i++) {
        pdf_obj *x = pdf_dict_get_val(ctx, xobjs, i);
        if (pdf_name_eq(ctx, pdf_dict_get(ctx, x, PDF_NAME(Subtype)), PDF_NAME(Form)) && !seen_before(s, x))
            scan_resources(b, pdf_dict_get(ctx, x, PDF_NAME(Resources)), s, depth + 1);
    }
}

/* "D:20240102030405+01'00'" as "2024-01-02 03:04:05 +01:00"; what is not a PDF
 * date (fewer than 8 digits) is copied as it is, without its "D:". */
static void format_pdf_date(char *out, size_t size, const char *d)
{
    if (!strncmp(d, "D:", 2)) d += 2;
    int digits = 0;
    while (isdigit((unsigned char)d[digits])) digits++;
    if (digits < 8) {
        snprintf(out, size, "%s", d);
        return;
    }
    snprintf(out, size, "%.4s-%.2s-%.2s", d, d + 4, d + 6);
    if (digits >= 12) {
        size_t l = strlen(out);
        snprintf(out + l, size - l, " %.2s:%.2s:%.2s", d + 8, d + 10, digits >= 14 ? d + 12 : "00");
    }
    const char *z = d + digits;
    size_t l = strlen(out);
    if (*z == 'Z') snprintf(out + l, size - l, " UTC");
    else if ((*z == '+' || *z == '-') && isdigit((unsigned char)z[1]) && isdigit((unsigned char)z[2])) {
        snprintf(out + l, size - l, " %c%.2s:%.2s", *z, z + 1, isdigit((unsigned char)z[4]) ? z + 4 : "00");
    }
}

/* A PDF's embedded files (the EmbeddedFiles name tree, as Okular lists
 * them), the file spec of index, or their count when index is -1. */
static pdf_obj *embedded(int index, int *count, fz_buffer *list)
{
    pdf_document *pdf = kind == MUPDF ? pdf_specifics(ctx, doc) : NULL;
    pdf_obj *found = NULL;
    fz_var(found);
    *count = 0;
    if (!pdf) return NULL;
    pdf_obj *tree = pdf_load_name_tree(ctx, pdf, PDF_NAME(EmbeddedFiles));
    fz_try(ctx) {
        for (int i = 0, n = pdf_dict_len(ctx, tree); i < n; i++) {
            pdf_obj *fs = pdf_dict_get_val(ctx, tree, i);
            if (!pdf_is_embedded_file(ctx, fs)) continue;
            if (list) {
                pdf_filespec_params p;
                pdf_get_filespec_params(ctx, fs, &p);
                long long size = p.size;
                if (size < 0) {
                    fz_buffer *c = pdf_load_embedded_file_contents(ctx, fs);
                    size = (long long)fz_buffer_storage(ctx, c, NULL);
                    fz_drop_buffer(ctx, c);
                }
                char name[512], line[600];
                copy_text(name, sizeof name, p.filename ? p.filename : "", 1);
                snprintf(line, sizeof line, "%d\t%s\t%lld\n", *count, name, size);
                fz_append_string(ctx, list, line);
            }
            if (*count == index) found = pdf_keep_obj(ctx, fs);
            (*count)++;
        }
    }
    fz_always(ctx) pdf_drop_obj(ctx, tree);
    fz_catch(ctx) fz_rethrow(ctx);
    return found;
}

/* PDF interaction (view-proto.h's VIEW_PDF_*): annotations, form fields,
 * signatures and saving, by view-pdf.c on MuPDF's journal, for a document
 * opened as a PDF (not a DVI made into one, nor one unpacked from gzip,
 * whose file is not a PDF to save over). The session is attached at the
 * first such request, after any password, and kept with that document.
 * Nothing in a request is trusted: every field it uses is checked first. A
 * page edited is dropped, so the next RENDER draws it anew. */
#include "view-pdf.c"

static view_pdf *vp_session;
static int vp_signatures, vp_signed; /* signature fields, and those signed */

static void vp_request(const struct view_request *q, struct view_reply *r, struct out *o)
{
    if (kind != MUPDF || !doc || locked || strcmp(format, "PDF") != 0 || !pdf_specifics(ctx, doc)) {
        fail(r, ENOTSUP, "%s documents cannot be annotated or filled in", format[0] ? format : "These");
        return;
    }
    if (data_fd >= 0) { fail(r, ENOTSUP, "A compressed PDF cannot be annotated or filled in"); return; }
    if (!vp_session) {
        vp_session = view_pdf_attach(ctx, doc);
        view_pdf_signatures sl = { 0 };
        fz_var(sl);
        fz_try(ctx) {
            sl = view_pdf_list_signatures(vp_session);
            vp_signatures = sl.count;
            for (int i = 0; i < sl.count; i++) vp_signed += sl.items[i].signed_value != 0;
        }
        fz_always(ctx) view_pdf_drop_signatures(ctx, &sl);
        fz_catch(ctx) { view_pdf_drop(vp_session); vp_session = NULL; vp_signatures = vp_signed = 0; fz_rethrow(ctx); }
    }
    view_pdf *p = vp_session;
    view_pdf_id id = { q->page, q->object, q->generation };
    const int op = q->op;
    /* Comparisons reject infinities and NaNs, including unused wire fields. */
    const float far = 1e5f;
    const float geometry[] = { q->ax, q->ay, q->bx, q->by };
    const unsigned all_fields = VIEW_SET_CONTENTS | VIEW_SET_AUTHOR | VIEW_SET_COLOR | VIEW_SET_OPACITY | VIEW_SET_WIDTH | VIEW_SET_ICON;
    const char *author_end = memchr(q->author, '\0', sizeof q->author);
    int ok = (q->color_n == 0 || q->color_n == 1 || q->color_n == 3 || q->color_n == 4) &&
             q->opacity >= 0 && q->opacity <= 1 && q->width >= 0 && q->width <= 100 &&
             q->object >= 0 && q->generation >= 0 && q->generation <= 65535 && !(q->mask & ~all_fields) &&
             memchr(q->icon, '\0', sizeof q->icon) && author_end &&
             base_utf8_valid((const unsigned char *)q->author, (size_t)(author_end - q->author));
    for (int k = 0; ok && k < 4; k++) ok = q->color[k] >= 0 && q->color[k] <= 1 && geometry[k] >= -far && geometry[k] <= far;
    for (const char *ic = q->icon; ok && *ic; ic++) ok = isalnum((unsigned char)*ic) != 0;
    if (ok && (op == VIEW_PDF_CREATE || op == VIEW_PDF_WRITE ||
               (op == VIEW_PDF_UPDATE && (q->mask & VIEW_SET_CONTENTS)))) {
        const char *end = memchr(q->text, '\0', sizeof q->text);
        ok = end && base_utf8_valid((const unsigned char *)q->text, (size_t)(end - q->text));
    }
    if (ok && op == VIEW_PDF_CREATE) {
        int total = 0;
        ok = q->count >= 0 && q->count <= VIEW_PDF_POINTS && q->strokes >= 0 && q->strokes <= VIEW_PDF_STROKES;
        for (int i = 0; ok && i < q->strokes; i++) { ok = q->stroke[i] >= 1 && q->stroke[i] <= VIEW_PDF_POINTS; total += ok ? q->stroke[i] : 0; }
        ok = ok && (!q->strokes || total == q->count);
        for (int i = 0; ok && i < 2 * q->count; i++) ok = q->points[i] >= -far && q->points[i] <= far;
    } else if (ok && op == VIEW_PDF_UPDATE) ok = q->mask != 0;
    else if (ok && op == VIEW_PDF_SET) ok = q->count >= 0 && q->count <= 64;
    else if (ok && op == VIEW_PDF_WRITE) ok = q->text[0] == '/' && (q->mode == 0 || q->mode == VIEW_PDF_INVALIDATE_SIGNATURES);
    if (!ok) { fail(r, EINVAL, "A malformed PDF request"); return; }

    int edits = op == VIEW_PDF_CREATE || op == VIEW_PDF_UPDATE || op == VIEW_PDF_MOVE ||
                op == VIEW_PDF_DELETE || op == VIEW_PDF_UNDO || op == VIEW_PDF_REDO || op == VIEW_PDF_SET;
    fz_buffer *options = NULL;
    fz_quad *quads = NULL;
    fz_point *points = NULL;
    view_pdf_signatures sigs = { 0 };
    fz_var(options); fz_var(quads); fz_var(points); fz_var(sigs);
    fz_try(ctx) {
        switch (op) {
        case VIEW_PDF_STATUS: r->count = vp_signatures; break;
        case VIEW_PDF_ANNOTS:
        case VIEW_PDF_FIELDS: {
            static const unsigned char widget_types[] = {
                [PDF_WIDGET_TYPE_TEXT] = VIEW_FIELD_TEXT + 1, [PDF_WIDGET_TYPE_CHECKBOX] = VIEW_FIELD_CHECKBOX + 1,
                [PDF_WIDGET_TYPE_RADIOBUTTON] = VIEW_FIELD_RADIO + 1, [PDF_WIDGET_TYPE_COMBOBOX] = VIEW_FIELD_COMBO + 1,
                [PDF_WIDGET_TYPE_LISTBOX] = VIEW_FIELD_LIST + 1, [PDF_WIDGET_TYPE_BUTTON] = VIEW_FIELD_BUTTON + 1,
                [PDF_WIDGET_TYPE_SIGNATURE] = VIEW_FIELD_SIGNATURE + 1,
            };
            load_page(q->page);
            pdf_page *pg = pdf_page_from_fz_page(ctx, page);
            fz_point orig = fz_make_point(page_box.x0, page_box.y0);
            int fields = op == VIEW_PDF_FIELDS;
            o->buf = fz_new_buffer(ctx, 1024);
            if (fields) options = fz_new_buffer(ctx, 256);
            for (pdf_annot *a = fields ? pdf_first_widget(ctx, pg) : pdf_first_annot(ctx, pg); a;
                 a = fields ? pdf_next_widget(ctx, a) : pdf_next_annot(ctx, a)) {
                enum pdf_annot_type type = fields ? PDF_ANNOT_WIDGET : pdf_annot_type(ctx, a);
                /* Okular lists neither pop-up windows nor links and widgets as annotations. */
                if (!fields && (type == PDF_ANNOT_POPUP || type == PDF_ANNOT_LINK || type == PDF_ANNOT_WIDGET)) continue;
                if (r->count == VIEW_PDF_ITEMS) { r->flags |= VIEW_PDF_MORE; break; }
                pdf_obj *obj = pdf_annot_obj(ctx, a);
                fz_rect rect = fields ? pdf_bound_widget(ctx, a) :
                               pdf_annot_has_rect(ctx, a) ? pdf_annot_rect(ctx, a) : pdf_bound_annot(ctx, a);
                int num = pdf_to_num(ctx, obj), gen = pdf_to_gen(ctx, obj);
                float xy[] = { rect.x0 - orig.x, rect.y0 - orig.y, rect.x1 - orig.x, rect.y1 - orig.y };
                for (int k = 0; k < 4; k++) if (!isfinite(xy[k])) xy[k] = 0;
                if (fields) {
                    struct view_field f = { .object = num, .generation = gen, .x0 = xy[0], .y0 = xy[1], .x1 = xy[2], .y1 = xy[3] };
                    enum pdf_widget_type wt = pdf_widget_type(ctx, a);
                    int wire = (unsigned)wt < sizeof widget_types / sizeof *widget_types ? widget_types[wt] : 0;
                    f.type = wire ? wire - 1 : VIEW_FIELD_OTHER; f.flags = pdf_field_flags(ctx, obj);
                    f.readonly = !!pdf_widget_is_readonly(ctx, a); f.required = !!(f.flags & PDF_FIELD_IS_REQUIRED);
                    if (f.type == VIEW_FIELD_TEXT) { int max = pdf_text_widget_max_len(ctx, a); f.max_length = max > 0 ? max : 0; }
                    char *name = pdf_load_field_name(ctx, obj);
                    f.truncated = copy_text(f.name, sizeof f.name, name, 0);
                    fz_free(ctx, name);
                    f.truncated |= copy_text(f.value, sizeof f.value, pdf_annot_field_value(ctx, a), 0);
                    if (f.type == VIEW_FIELD_CHECKBOX || f.type == VIEW_FIELD_RADIO)
                        f.truncated |= copy_text(f.on_value, sizeof f.on_value, pdf_to_name(ctx, pdf_button_field_on_state(ctx, obj)), 0);
                    f.first_option = r->w;
                    if (f.type == VIEW_FIELD_COMBO || f.type == VIEW_FIELD_LIST) {
                        f.multiselect = pdf_choice_widget_is_multiselect(ctx, a);
                        f.editable_choice = f.type == VIEW_FIELD_COMBO && (f.flags & PDF_CH_FIELD_IS_EDIT);
                        int n = pdf_choice_field_option_count(ctx, obj);
                        pdf_obj *selected = pdf_dict_get_inheritable(ctx, obj, PDF_NAME(V));
                        int array = pdf_is_array(ctx, selected), nv = array ? pdf_array_len(ctx, selected) : (pdf_is_string(ctx, selected) ? 1 : 0);
                        for (int k = 0; k < n; k++) {
                            if (r->w == VIEW_PDF_OPTIONS) { f.truncated = 1; r->flags |= VIEW_PDF_MORE; break; }
                            struct view_option v = { 0 };
                            v.truncated = copy_text(v.label, sizeof v.label, pdf_choice_field_option(ctx, obj, 0, k), 0);
                            const char *val = pdf_choice_field_option(ctx, obj, 1, k);
                            v.truncated |= copy_text(v.value, sizeof v.value, val, 0);
                            for (int si = 0; si < nv && !v.selected; si++) {
                                const char *chosen = pdf_to_text_string(ctx, array ? pdf_array_get(ctx, selected, si) : selected);
                                v.selected = !strcmp(chosen ? chosen : "", val ? val : "");
                            }
                            fz_append_data(ctx, options, &v, sizeof v);
                            f.options++; r->w++;
                        }
                    }
                    fz_append_data(ctx, o->buf, &f, sizeof f);
                } else {
                    struct view_annot v = { .object = num, .generation = gen, .x0 = xy[0], .y0 = xy[1], .x1 = xy[2], .y1 = xy[3] };
                    v.type = view_pdf_annotation_wire(type); v.flags = pdf_annot_flags(ctx, a);
                    int nc = 0;
                    pdf_annot_color(ctx, a, &nc, v.color);
                    v.color_n = nc >= 0 && nc <= 4 ? nc : 0;
                    for (int k = 0; k < 4; k++) if (!isfinite(v.color[k])) v.color[k] = 0;
                    v.opacity = pdf_annot_opacity(ctx, a);
                    if (!isfinite(v.opacity)) v.opacity = 0;
                    if (pdf_annot_has_border(ctx, a)) v.width = pdf_annot_border_width(ctx, a);
                    if (!isfinite(v.width)) v.width = 0;
                    v.editable = v.type != VIEW_ANNOT_OTHER;
                    copy_text(v.subtype, sizeof v.subtype, pdf_string_from_annot_type(ctx, type), 0);
                    if (pdf_annot_has_icon_name(ctx, a)) copy_text(v.icon, sizeof v.icon, pdf_annot_icon_name(ctx, a), 0);
                    if (pdf_annot_has_author(ctx, a)) v.truncated = copy_text(v.author, sizeof v.author, pdf_annot_author(ctx, a), 0);
                    v.truncated |= copy_text(v.contents, sizeof v.contents, pdf_annot_contents(ctx, a), 0);
                    fz_append_data(ctx, o->buf, &v, sizeof v);
                }
                r->count++;
            }
            if (options) { unsigned char *data; size_t n = fz_buffer_storage(ctx, options, &data); fz_append_data(ctx, o->buf, data, n); }
            break;
        }
        case VIEW_PDF_SIGNATURES: {
            sigs = view_pdf_list_signatures(p);
            o->buf = fz_new_buffer(ctx, 1024);
            for (int i = 0; i < sigs.count && i < VIEW_PDF_ITEMS; i++) {
                const view_pdf_signature *sg = &sigs.items[i];
                int st[2] = { sg->digest_status, sg->certificate_status };
                for (int k = 0; k < 2; k++)
                    st[k] = st[k] == VIEW_PDF_SIGNATURE_UNAVAILABLE ? VIEW_SIG_UNAVAILABLE :
                            st[k] == PDF_SIGNATURE_ERROR_NOT_SIGNED ? VIEW_SIG_NOT_SIGNED : VIEW_SIG_UNKNOWN;
                struct view_signature v = { .page = sg->id.page, .is_signed = sg->signed_value != 0,
                    .digest = st[0], .certificate = st[1],
                    .changes = sg->change_status >= -2 ? sg->change_status : -2, .modified = sg->document_modified };
                char date[64];
                format_pdf_date(date, sizeof date, sg->date ? sg->date : "");
                copy_text(v.field, sizeof v.field, sg->field, 0); copy_text(v.name, sizeof v.name, sg->name, 0);
                copy_text(v.reason, sizeof v.reason, sg->reason, 0); copy_text(v.location, sizeof v.location, sg->location, 0);
                copy_text(v.date, sizeof v.date, date, 0); copy_text(v.error, sizeof v.error, sg->error, 0);
                fz_append_data(ctx, o->buf, &v, sizeof v);
                r->count++;
            }
            break;
        }
        case VIEW_PDF_CREATE:
        case VIEW_PDF_UPDATE:
        case VIEW_PDF_MOVE: {
            int create = op == VIEW_PDF_CREATE, view_type = q->mode, n = q->count;
            enum pdf_annot_type type = create ? view_pdf_annotation_mupdf(view_type) : (enum pdf_annot_type)0;
            if (type == (enum pdf_annot_type)-1) { fail(r, EINVAL, "No such annotation type %d", view_type); break; }
            fz_point at = {0};
            fz_rect rect = {0};
            if (op != VIEW_PDF_UPDATE) {
                load_page(q->page);
                at = (fz_point){ page_box.x0, page_box.y0 };
                rect = (fz_rect){ fminf(q->ax, q->bx) + at.x, fminf(q->ay, q->by) + at.y,
                                  fmaxf(q->ax, q->bx) + at.x, fmaxf(q->ay, q->by) + at.y };
                if (op == VIEW_PDF_MOVE) { view_pdf_transform_annotation(p, id, rect); break; }
            }
            view_pdf_annotation_spec sp = {0};
            if (create) {
                sp = view_pdf_default_annotation(type, rect);
                points = fz_malloc_array(ctx, n > 0 ? n : 1, fz_point);
                for (int i = 0; i < n; i++) points[i] = fz_make_point(q->points[2 * i] + at.x, q->points[2 * i + 1] + at.y);
                if (view_type >= VIEW_ANNOT_HIGHLIGHT && view_type <= VIEW_ANNOT_STRIKE_OUT) {
                    /* The text between the two ends, as a selection takes it. */
                    memset(&cookie, 0, sizeof cookie);
                    fz_point a, b;
                    int found = select_text(load_text(q->page), q, FZ_SELECT_CHARS, &a, &b, &quads);
                    /* MuPDF snaps to the nearest text however far: only what the drag spans is marked. */
                    fz_rect span = fz_expand_rect(rect, 2);
                    sp.quad_count = 0;
                    for (int i = 0; i < found; i++)
                        if (!fz_is_empty_rect(fz_intersect_rect(fz_rect_from_quad(quads[i]), span))) quads[sp.quad_count++] = quads[i];
                    if (sp.quad_count < 1) fz_throw(ctx, FZ_ERROR_ARGUMENT, "There is no text there to mark");
                    sp.quads = quads; sp.rect = fz_empty_rect;
                    for (int i = 0; i < sp.quad_count; i++) sp.rect = fz_union_rect(sp.rect, fz_rect_from_quad(quads[i]));
                } else if (view_type == VIEW_ANNOT_LINE || view_type == VIEW_ANNOT_POLYGON || view_type == VIEW_ANNOT_POLY_LINE || view_type == VIEW_ANNOT_INK) {
                    int least = view_type == VIEW_ANNOT_POLYGON ? 3 : view_type == VIEW_ANNOT_INK ? 1 : 2;
                    if (n < least || (view_type == VIEW_ANNOT_LINE && n != 2)) fz_throw(ctx, FZ_ERROR_ARGUMENT, "Too few points");
                    sp.rect = fz_make_rect(points[0].x, points[0].y, points[0].x, points[0].y);
                    for (int i = 1; i < n; i++) sp.rect = fz_include_point_in_rect(sp.rect, points[i]);
                    sp.rect = fz_expand_rect(sp.rect, q->width / 2 + 1); /* a rectangle with area */
                    if (view_type == VIEW_ANNOT_LINE) { sp.line[0] = points[0]; sp.line[1] = points[1]; }
                    else if (view_type == VIEW_ANNOT_INK) { sp.stroke_count = q->strokes ? q->strokes : 1; sp.stroke_sizes = q->strokes ? q->stroke : &n; sp.point_count = n; sp.points = points; }
                    else { sp.vertex_count = n; sp.vertices = points; }
                } else if (!(rect.x1 > rect.x0 && rect.y1 > rect.y0)) {
                    fz_throw(ctx, FZ_ERROR_ARGUMENT, "An annotation needs a rectangle with an area");
                }
                if (view_type == VIEW_ANNOT_FREE_TEXT) sp.font_size = 10; /* Okular's tools: 10 points */
            }
            unsigned fields = create ? all_fields : q->mask, mask = 0;
            if (fields & VIEW_SET_CONTENTS) mask |= VIEW_PDF_CONTENTS, sp.contents = q->text;
            if (fields & VIEW_SET_AUTHOR) mask |= VIEW_PDF_AUTHOR, sp.author = q->author;
            if (fields & VIEW_SET_COLOR) { mask |= VIEW_PDF_COLOR; sp.color_n = q->color_n; memcpy(sp.color, q->color, sizeof sp.color); }
            if (fields & VIEW_SET_OPACITY) mask |= VIEW_PDF_OPACITY, sp.opacity = q->opacity;
            if (fields & VIEW_SET_WIDTH) mask |= VIEW_PDF_WIDTH, sp.width = q->width;
            if (fields & VIEW_SET_ICON) {
                if (q->icon[0]) mask |= VIEW_PDF_ICON, sp.icon = q->icon;
                else if (!create) fz_throw(ctx, FZ_ERROR_ARGUMENT, "No icon given");
            }
            if (create) {
                view_pdf_id created = view_pdf_create_annotation(p, q->page, &sp);
                r->w = created.object; r->h = created.generation;
            } else view_pdf_update_annotation(p, id, mask, &sp);
            break;
        }
        case VIEW_PDF_DELETE: view_pdf_delete_annotation(p, id); break;
        case VIEW_PDF_UNDO:
        case VIEW_PDF_REDO: {
            int redo = op == VIEW_PDF_REDO;
            pdf_document *pdf = pdf_specifics(ctx, doc);
            if (!(redo ? pdf_can_redo(ctx, pdf) : pdf_can_undo(ctx, pdf)))
                fz_throw(ctx, FZ_ERROR_ARGUMENT, "There is nothing to %s", redo ? "redo" : "undo");
            if (redo) view_pdf_redo(p); else view_pdf_undo(p);
            break;
        }
        case VIEW_PDF_SET: {
            const char *values[64];
            size_t at = 0;
            for (int i = 0; i < q->count; i++) {
                const char *end = at < VIEW_TEXT ? memchr(q->text + at, '\0', VIEW_TEXT - at) : NULL;
                if (!end || !base_utf8_valid((const unsigned char *)q->text + at, (size_t)(end - (q->text + at))))
                    fz_throw(ctx, FZ_ERROR_ARGUMENT, "A malformed field value");
                values[i] = q->text + at;
                at = (size_t)(end - q->text) + 1;
            }
            view_pdf_set_widget(p, id, q->count, values);
            break;
        }
        case VIEW_PDF_WRITE: {
            int consent = 0;
            fz_var(consent);
            fz_try(ctx) view_pdf_save(p, q->text, q->mode == VIEW_PDF_INVALIDATE_SIGNATURES ? VIEW_PDF_ALLOW_SIGNATURE_INVALIDATION : 0);
            fz_catch(ctx) {
                if (fz_caught(ctx) != FZ_ERROR_ARGUMENT || !strstr(fz_caught_message(ctx), "invalidation consent")) fz_rethrow(ctx);
                consent = 1;
                fz_ignore_error(ctx);
            }
            if (consent) fail(r, EPERM, "Saving the changes would invalidate the document's signatures");
            break;
        }
        }
    }
    fz_always(ctx) {
        fz_drop_buffer(ctx, options); fz_free(ctx, quads); fz_free(ctx, points);
        view_pdf_drop_signatures(ctx, &sigs);
        if (edits) drop_page();
    }
    fz_catch(ctx) fz_rethrow(ctx);
    if (!r->status) {
        view_pdf_status st = view_pdf_get_status(p);
        pdf_document *pdf = pdf_specifics(ctx, doc);
        r->flags |= (st.dirty ? VIEW_PDF_DIRTY : 0) | (st.can_undo ? VIEW_PDF_CAN_UNDO : 0) |
                    (st.can_redo ? VIEW_PDF_CAN_REDO : 0) | (st.can_annotate ? VIEW_PDF_CAN_ANNOTATE : 0) |
                    (st.can_fill_forms ? VIEW_PDF_CAN_FILL : 0) | (st.has_xfa ? VIEW_PDF_HAS_XFA : 0) |
                    (vp_signed ? VIEW_PDF_HAS_SIGNED : 0);
        if (pdf_array_len(ctx, pdf_dict_getp(ctx, pdf_trailer(ctx, pdf), "Root/AcroForm/Fields")) > 0) r->flags |= VIEW_PDF_HAS_FORMS;
        r->revision = st.revision;
    }
}

/* Opening. */
static float open_w, open_h, open_em; /* OPEN's layout, for after AUTH */
static char open_path[PATH_MAX];      /* the document's file */

static void close_document(void)
{
    view_pdf_drop(vp_session); vp_session = NULL; vp_signatures = vp_signed = 0; drop_page(); fz_drop_document(ctx, doc);
    doc = NULL; comic = NULL;
    djvu_text(-1);
    if (djvu_doc) ddjvu_document_release(djvu_doc);
    if (djvu_ctx) ddjvu_context_release(djvu_ctx);
    djvu_doc = NULL; djvu_ctx = NULL;
    if (ps) spectre_document_free(ps);
    ps = NULL;
    if (data_fd >= 0) close(data_fd);
    data_fd = -1; kind = NONE; locked = npages = has_text = 0; format[0] = title[0] = '\0';
}

/* Takes the buffer reference, including on an open error. */
static void open_buffer(const char *magic, fz_buffer *b)
{
    fz_try(ctx) doc = fz_open_document_with_buffer(ctx, magic, b);
    fz_always(ctx) fz_drop_buffer(ctx, b);
    fz_catch(ctx) fz_rethrow(ctx);
}

/* Plain text (in UTF-8), an image MuPDF cannot read (PAM) and a fax (PNG):
 * the file made what MuPDF reads. */
enum { CONV_TEXT, CONV_IMAGE, CONV_G3, CONV_G4 };

static void open_converted(const char *path, const char *name, int how)
{
    static const char *const magic[] = { "txt", "pam", "png", "png" }, *const names[] = { "Plain text", "Image", "Fax", "Fax" };
    fz_buffer *raw = fz_read_file(ctx, path), *conv = NULL, *rows = NULL;
    fz_stream *mem = NULL, *fax = NULL;
    fz_pixmap *pix = NULL;
    fz_var(raw); fz_var(conv); fz_var(rows); fz_var(mem); fz_var(fax); fz_var(pix);
    fz_try(ctx) {
        unsigned char *s;
        size_t n = fz_buffer_storage(ctx, raw, &s);
        if (how == CONV_TEXT) {
            /* Plain text, as Okular's txt generator reads it: BOM (UTF-8 / UTF-16LE /
             * UTF-16BE), else valid UTF-8, else GB18030, else Latin-1. */
            conv = fz_new_buffer(ctx, n + 16);
            fz_append_data(ctx, conv, "\xEF\xBB\xBF", 3);
            if (n >= 3 && !memcmp(s, "\xEF\xBB\xBF", 3)) fz_append_data(ctx, conv, s + 3, n - 3);
            else if (n >= 2 && (!memcmp(s, "\xFF\xFE", 2) || !memcmp(s, "\xFE\xFF", 2))) {
                int le = s[0] == 0xFF;
                size_t i = 2;
                for (; i + 2 <= n; i += 2) {
                    unsigned u = u16(s + i, le), v = i + 4 <= n ? u16(s + i + 2, le) : 0;
                    if (u >= 0xD800 && u <= 0xDBFF && v >= 0xDC00 && v <= 0xDFFF) {
                        fz_append_rune(ctx, conv, (int)(0x10000 + (((u - 0xD800) << 10) | (v - 0xDC00))));
                        i += 2;
                    } else fz_append_rune(ctx, conv, u >= 0xD800 && u <= 0xDFFF ? 0xFFFD : (int)u);
                }
                if (i < n) fz_append_rune(ctx, conv, 0xFFFD);
            } else put_text(conv, s, n, "GB18030");
        } else if (how == CONV_IMAGE) {
            conv = convert_pam(s, n, name);
        } else {
            size_t skip = 0;
            int fine = 1;
            if (n >= 64 && !memcmp(s, FAX_MAGIC, sizeof FAX_MAGIC - 1)) { fine = s[29] != 0; skip = 64; }
            const int stride = (FAX_COLUMNS + 7) / 8;
            mem = fz_open_memory(ctx, s + skip, n - skip);
            fax = fz_open_faxd(ctx, mem, how == CONV_G4 ? -1 : 0, 0, 0, FAX_COLUMNS, 0, 1, 0);
            rows = fz_read_all(ctx, fax, (size_t)stride * 1024);
            unsigned char *bits;
            size_t len = fz_buffer_storage(ctx, rows, &bits);
            int h = (int)(len / (size_t)stride);
            if (h > FAX_MAX_ROWS) h = FAX_MAX_ROWS;
            if (h == 0) fz_throw(ctx, FZ_ERROR_FORMAT, "no fax lines decoded");
            int yres = fine ? 196 : 98, sh = (h * 204 + yres / 2) / yres;
            pix = fz_new_pixmap(ctx, fz_device_gray(ctx), FAX_COLUMNS, sh, NULL, 0);
            pix->xres = pix->yres = 204;
            for (int y = 0; y < sh; y++) {
                const unsigned char *row = bits + (size_t)(y * yres / 204) * stride;
                for (int x = 0; x < FAX_COLUMNS; x++) pix->samples[(size_t)y * pix->stride + x] = row[x / 8] & (0x80 >> (x % 8)) ? 255 : 0;
            }
            conv = fz_new_buffer_from_pixmap_as_png(ctx, pix, fz_default_color_params);
        }
    }
    fz_always(ctx) {
        fz_drop_pixmap(ctx, pix); fz_drop_buffer(ctx, rows); fz_drop_stream(ctx, fax); fz_drop_stream(ctx, mem);
        fz_drop_buffer(ctx, raw);
    }
    fz_catch(ctx) { fz_drop_buffer(ctx, conv); fz_rethrow(ctx); }
    open_buffer(magic[how], conv);
    snprintf(format, sizeof format, "%s", names[how]); has_text = how == CONV_TEXT;
}

/* A zip's entry (name, else the first ending in .ext) opened as magic:
 * FictionBook in a zip (Okular: application/x-zip-compressed-fb2,
 * *.fb2.zip), and OpenRaster's and Krita's merged image (kimageformats' ora
 * and kra plugins). */
static void open_entry(const char *path, const char *name, const char *ext, const char *magic, const char *missing)
{
    fz_archive *zip = fz_open_archive(ctx, path);
    fz_buffer *b = NULL;
    fz_var(b);
    fz_try(ctx) {
        b = name ? fz_try_read_archive_entry(ctx, zip, name) : NULL;
        for (int i = 0, n = ext ? fz_count_archive_entries(ctx, zip) : 0; i < n && !b; i++) {
            const char *entry = fz_list_archive_entry(ctx, zip, i);
            if (entry && !strcasecmp(extension(entry), ext)) b = fz_read_archive_entry(ctx, zip, entry);
        }
        if (!b) fz_throw(ctx, FZ_ERROR_FORMAT, "%s", missing);
    }
    fz_always(ctx) fz_drop_archive(ctx, zip);
    fz_catch(ctx) { fz_drop_buffer(ctx, b); fz_rethrow(ctx); }
    open_buffer(magic, b);
}

/* OpenDocument text, which Okular's ooo generator read (to Okular 19.12),
 * and its flat XML (.fodt): the text of content.xml made XHTML, reflowed
 * by MuPDF as an EPUB is. The styles (styles.xml's and the automatic ones)
 * are each element's inline CSS, their parents' first; font sizes are made
 * relative to the default paragraph's, so the text grows with the layout's
 * size; headings are h1 to h6 (the outline); lists, tables, links,
 * bookmarks, the pictures the zip holds (or the flat file's base64 ones),
 * and the footnotes at the end. Annotations and deleted changes are not
 * shown, as in Okular. */
#define ODT_TYPE "application/vnd.oasis.opendocument.text"

struct odt_style {
    const char *family, *name, *parent; /* in the XML, kept while converting */
    char css[480];
    float pt, pct;     /* fo:font-size in points, or a fraction of the parent's (0: not set) */
    char num[10];      /* a list style's levels: their number format ('1', 'a', ...), 0 for bullets */
};

static struct {
    struct odt_style *s;
    int count, cap;
    float base;        /* the default paragraph's font size, in points */
} odt;

/* The XHTML being made: where it goes, and the font size and list here. */
struct odt_walk {
    fz_buffer *out, *notes;
    fz_archive *zip;
    float size;        /* a factor of the default size */
    const char *list;
    int level, depth;
};

/* Append escaped text, optionally surrounded by literal markup. */
static void put_quoted(fz_buffer *b, const char *before, const char *s, const char *after)
{
    if (before) fz_append_string(ctx, b, before);
    for (; s && *s; s++) {
        if (*s == '&') fz_append_string(ctx, b, "&amp;");
        else if (*s == '<') fz_append_string(ctx, b, "&lt;");
        else if (*s == '>') fz_append_string(ctx, b, "&gt;");
        else if (*s == '"') fz_append_string(ctx, b, "&quot;");
        else if ((unsigned char)*s >= 0x20 || *s == '\t' || *s == '\n' || *s == '\r') fz_append_byte(ctx, b, *s);
    }
    if (after) fz_append_string(ctx, b, after);
}

/* "prop:value;" appended to css, the value as CSS has it; values of other
 * characters than lengths, colours and names have are left out. */
static void odt_css(char *css, size_t size, const char *prop, const char *v)
{
    if (!v || !*v) return;
    for (const char *s = v; *s; s++) if (!isalnum((unsigned char)*s) && !strchr(" .,%#+-()", *s)) return;
    if (!strcmp(prop, "text-align")) v = !strcmp(v, "start") ? "left" : !strcmp(v, "end") ? "right" : v;
    if (!strncmp(prop, "page-break-", 11)) {
        if (strcmp(v, "page")) return;
        v = "always";
    }
    size_t n = strlen(css);
    if (n + strlen(prop) + strlen(v) + 3 <= size) snprintf(css + n, size - n, "%s:%s;", prop, v);
}

/* The last one of that name: content.xml's are after styles.xml's. */
static const struct odt_style *odt_find(const char *family, const char *name)
{
    for (int i = odt.count - 1; name && i >= 0; i--)
        if (!strcmp(odt.s[i].name, name) && !strcmp(odt.s[i].family, family)) return &odt.s[i];
    return NULL;
}

static void odt_walk(const struct odt_walk *parent, fz_xml *x);

/* <name atts style="...">its children</name>: extra, then the element's style
 * of family (none: NULL; named by its text:style-name, a table's by
 * table:style-name); empty: what it holds when it has no children. */
static void odt_element(struct odt_walk *w, fz_xml *x, const char *name, const char *atts, const char *family,
                        const char *extra, const char *empty)
{
    const char *att = !family ? NULL : strncmp(family, "table", 5) ? "text:style-name" : "table:style-name";
    const struct odt_style *st = att ? odt_find(family, fz_xml_att(x, att)) : NULL;
    float size = w->size;
    fz_append_printf(ctx, w->out, "<%s%s", name, atts);
    if (st || extra) {
        fz_append_printf(ctx, w->out, " style=\"%s", extra ? extra : "");
        const struct odt_style *chain[17];
        int n = 0, absolute = 0;
        float f = 1;
        for (; st && n < 17; st = odt_find(st->family, st->parent)) chain[n++] = st;
        while (n) {
            st = chain[--n];
            fz_append_string(ctx, w->out, st->css);
            if (st->pt > 0) { absolute = 1; f = st->pt / odt.base; }
            else if (st->pct > 0) f *= st->pct;
        }
        float em = absolute ? f / w->size : f;
        size = absolute ? f : w->size * f;
        if (fabsf(em - 1) > 0.001f && em > 0.01f && em < 100) {
            char v[32];
            snprintf(v, sizeof v, "font-size:%.3fem;", em);
            fz_append_string(ctx, w->out, v);
        }
        fz_append_byte(ctx, w->out, '"');
    }
    fz_append_byte(ctx, w->out, '>');
    fz_xml *child = fz_xml_down(x);
    if (empty && !child) fz_append_string(ctx, w->out, empty);
    struct odt_walk in = *w;
    in.size = size;
    odt_walk(&in, child);
    fz_append_printf(ctx, w->out, "</%s>", name);
}

static void odt_walk(const struct odt_walk *parent, fz_xml *x)
{
    struct odt_walk in = *parent, *w = &in;
    if (w->depth > 200) return;
    w->depth++;
    for (; x; x = fz_xml_next(x)) {
        const char *tag = fz_xml_tag(x), *v;
        fz_buffer *out = w->out;
        if (!tag) { put_quoted(out, NULL, fz_xml_text(x), NULL); continue; }
        size_t len = strlen(tag);
        if (!strcmp(tag, "p") || !strcmp(tag, "h")) {
            char name[4] = "p";
            if (tag[0] == 'h') {
                int level = (v = fz_xml_att(x, "text:outline-level")) ? atoi(v) : 1;
                snprintf(name, sizeof name, "h%d", level < 1 ? 1 : level > 6 ? 6 : level);
            }
            odt_element(w, x, name, "", "paragraph", NULL, "&#160;"); /* an empty paragraph keeps its line */
        } else if (!strcmp(tag, "span")) odt_element(w, x, "span", "", "text", NULL, NULL);
        else if (!strcmp(tag, "a") && (v = fz_xml_att(x, "xlink:href"))) {
            put_quoted(out, "<a href=\"", v, "\">"); odt_walk(w, fz_xml_down(x)); fz_append_string(ctx, out, "</a>");
        } else if (!strcmp(tag, "s")) {
            int n = (v = fz_xml_att(x, "text:c")) ? atoi(v) : 1;
            for (int i = 0; i < (n < 1 ? 1 : n > 1000 ? 1000 : n); i++) fz_append_string(ctx, out, "&#160;");
        } else if (!strcmp(tag, "tab")) fz_append_string(ctx, out, "&#160;&#160;&#160;&#160;"); /* as Okular */
        else if (!strcmp(tag, "line-break")) fz_append_string(ctx, out, "<br/>");
        else if ((!strcmp(tag, "bookmark") || !strcmp(tag, "bookmark-start")) && (v = fz_xml_att(x, "text:name")))
            put_quoted(out, "<a id=\"", v, "\"></a>");
        else if (!strcmp(tag, "list")) {
            struct odt_walk in = *w;
            in.list = (v = fz_xml_att(x, "text:style-name")) ? v : w->list;
            in.level = w->level + 1;
            const struct odt_style *st = odt_find("list", in.list);
            char f = st && in.level <= 10 ? st->num[in.level - 1] : 0;
            if (f) fz_append_printf(ctx, out, "<ol style=\"list-style-type:%s\">", f == 'a' ? "lower-alpha" : f == 'A' ? "upper-alpha" :
                                    f == 'i' ? "lower-roman" : f == 'I' ? "upper-roman" : "decimal");
            else fz_append_string(ctx, out, "<ul>");
            for (fz_xml *c = fz_xml_down(x); c; c = fz_xml_next(c)) {
                int item = fz_xml_is_tag(c, "list-item"), header = fz_xml_is_tag(c, "list-header");
                if (!item && !header) continue;
                fz_append_string(ctx, out, header ? "<li style=\"list-style-type:none\">" : "<li>");
                odt_walk(&in, fz_xml_down(c));
                fz_append_string(ctx, out, "</li>");
            }
            fz_append_string(ctx, out, f ? "</ol>" : "</ul>");
        } else if (!strcmp(tag, "table")) odt_element(w, x, "table", "", "table", "border-collapse:collapse;", NULL);
        else if (!strcmp(tag, "table-row")) odt_element(w, x, "tr", "", NULL, NULL, NULL);
        else if (!strcmp(tag, "table-cell")) {
            char span[48] = "";
            int cols = (v = fz_xml_att(x, "table:number-columns-spanned")) ? atoi(v) : 1;
            int rows = (v = fz_xml_att(x, "table:number-rows-spanned")) ? atoi(v) : 1;
            if (cols > 1 && cols < 1000) snprintf(span, sizeof span, " colspan=\"%d\"", cols);
            if (rows > 1 && rows < 1000) snprintf(span + strlen(span), sizeof span - strlen(span), " rowspan=\"%d\"", rows);
            odt_element(w, x, "td", span, "table-cell", NULL, NULL);
        } else if (!strcmp(tag, "frame")) {
            char css[160] = "";
            odt_css(css, sizeof css, "width", fz_xml_att(x, "svg:width"));
            odt_css(css, sizeof css, "height", fz_xml_att(x, "svg:height"));
            for (fz_xml *c = fz_xml_down(x); c; c = fz_xml_next(c)) {
                if (fz_xml_is_tag(c, "text-box")) {
                    fz_append_string(ctx, out, "<div>"); odt_walk(w, fz_xml_down(c)); fz_append_string(ctx, out, "</div>");
                    break;
                }
                if (!fz_xml_is_tag(c, "image")) continue;
                fz_xml *binary = fz_xml_find_down(c, "binary-data");
                if (binary) binary = fz_xml_down(binary);
                const char *href = fz_xml_att(c, "xlink:href"), *data = binary ? fz_xml_text(binary) : NULL;
                if (href && w->zip && ext_is(extension(href), "png jpg jpeg jpe gif bmp tif tiff jp2 jpx jxr svg") &&
                    fz_has_archive_entry(ctx, w->zip, href)) {
                    put_quoted(out, "<img alt=\"\" src=\"", href, "");
                } else if (data) {
                    char head[16];
                    int n = 0;
                    for (const char *s = data; *s && n < (int)sizeof head; s++) if (!isspace((unsigned char)*s)) head[n++] = *s;
                    fz_buffer *b = fz_new_buffer_from_base64(ctx, head, (size_t)n);
                    unsigned char *p;
                    size_t blen = fz_buffer_storage(ctx, b, &p);
                    int svg = blen >= 4 && (!memcmp(p, "<?xm", 4) || !memcmp(p, "<svg", 4));
                    int image = blen >= 8 && fz_recognize_image_format(ctx, p) != FZ_IMAGE_UNKNOWN;
                    fz_drop_buffer(ctx, b);
                    if (!svg && !image) continue;
                    fz_append_printf(ctx, out, "<img alt=\"\" src=\"data:image/%s;base64,", svg ? "svg+xml" : "png");
                    for (const char *s = data; *s; s++) if (isalnum((unsigned char)*s) || *s == '+' || *s == '/' || *s == '=') fz_append_byte(ctx, out, *s);
                } else continue;
                fz_append_printf(ctx, out, "\" style=\"%s\"/>", css);
                break;
            }
        } else if (!strcmp(tag, "note")) {
            fz_xml *citation = fz_xml_find_down(x, "note-citation");
            if (citation) citation = fz_xml_down(citation);
            const char *cit = citation ? fz_xml_text(citation) : NULL;
            put_quoted(out, "<sup>", cit ? cit : "*", "</sup>");
            if (w->notes) {
                struct odt_walk in = *w;
                in.out = w->notes; in.notes = NULL; in.size = 1;
                put_quoted(w->notes, "<div><sup>", cit ? cit : "*", "</sup>");
                fz_xml *body = fz_xml_find_down(x, "note-body");
                if (body) odt_walk(&in, fz_xml_down(body));
                fz_append_string(ctx, w->notes, "</div>");
            }
        } else if (!strcmp(tag, "annotation") || !strcmp(tag, "tracked-changes") || !strcmp(tag, "forms") ||
                   !strcmp(tag, "table-columns") || !strcmp(tag, "table-column") || !strcmp(tag, "covered-table-cell") ||
                   (len > 6 && !strcmp(tag + len - 6, "-decls")) || (len > 7 && !strcmp(tag + len - 7, "-source"))) {
            /* Not shown: annotations, deleted text, declarations, an index's template. */
        } else odt_walk(w, fz_xml_down(x)); /* sections, fields, shapes, indexes: their text */
    }
}

static void open_odt(const char *path, int flat)
{
    fz_archive *zip = NULL;
    fz_xml *content = NULL, *styles = NULL, *meta = NULL;
    fz_buffer *raw = NULL, *html = NULL, *notes = NULL;
    fz_stream *stm = NULL;
    fz_var(zip); fz_var(content); fz_var(styles); fz_var(meta); fz_var(raw); fz_var(html); fz_var(notes); fz_var(stm);
    odt.base = 12; odt.count = 0;
    fz_try(ctx) {
        if (flat) {
            raw = fz_read_file(ctx, path);
            content = fz_parse_xml(ctx, raw, 1);
        } else {
            zip = fz_open_archive(ctx, path);
            raw = fz_try_read_archive_entry(ctx, zip, "META-INF/manifest.xml");
            unsigned char *s;
            size_t n = raw ? fz_buffer_storage(ctx, raw, &s) : 0;
            if (n && memmem(s, n, "encryption-data", 15)) fz_throw(ctx, FZ_ERROR_UNSUPPORTED, "Encrypted OpenDocument files cannot be read");
            content = fz_parse_xml_archive_entry(ctx, zip, "content.xml", 1);
            styles = fz_try_parse_xml_archive_entry(ctx, zip, "styles.xml", 1);
            meta = fz_try_parse_xml_archive_entry(ctx, zip, "meta.xml", 1);
        }
        fz_xml *root = fz_xml_root(content), *sroot = styles ? fz_xml_root(styles) : NULL, *mroot = meta ? fz_xml_root(meta) : root;
        html = fz_new_buffer(ctx, 65536);
        notes = fz_new_buffer(ctx, 1024);
        fz_xml *stylesets[] = { sroot ? fz_xml_find_down(sroot, "styles") : NULL,
                                root ? fz_xml_find_down(root, "styles") : NULL, root ? fz_xml_find_down(root, "automatic-styles") : NULL };
        static const char *const odt_props[][2] = {
            { "fo:font-weight", "font-weight" }, { "fo:font-style", "font-style" }, { "fo:font-variant", "font-variant" },
            { "fo:text-transform", "text-transform" }, { "fo:color", "color" }, { "fo:background-color", "background-color" },
            { "fo:text-align", "text-align" }, { "fo:text-indent", "text-indent" }, { "fo:line-height", "line-height" },
            { "fo:margin", "margin" }, { "fo:margin-top", "margin-top" }, { "fo:margin-bottom", "margin-bottom" },
            { "fo:margin-left", "margin-left" }, { "fo:margin-right", "margin-right" }, { "fo:padding", "padding" },
            { "fo:padding-top", "padding-top" }, { "fo:padding-bottom", "padding-bottom" }, { "fo:padding-left", "padding-left" },
            { "fo:padding-right", "padding-right" }, { "fo:border", "border" }, { "fo:border-top", "border-top" },
            { "fo:border-bottom", "border-bottom" }, { "fo:border-left", "border-left" }, { "fo:border-right", "border-right" },
            { "fo:break-before", "page-break-before" }, { "fo:break-after", "page-break-after" },
        };
        /* Named styles in precedence order; the default paragraph style supplies the base size. */
        for (size_t k = 0; k < sizeof stylesets / sizeof *stylesets; k++)
            for (fz_xml *x = stylesets[k] ? fz_xml_down(stylesets[k]) : NULL; x; x = fz_xml_next(x)) {
                const char *family;
                int defaults = fz_xml_is_tag(x, "default-style");
                if (fz_xml_is_tag(x, "style")) family = fz_xml_att(x, "style:family");
                else if (fz_xml_is_tag(x, "list-style")) family = "list";
                else if (defaults && fz_xml_att_eq(x, "style:family", "paragraph")) family = "paragraph";
                else continue;
                struct odt_style *st = NULL;
                if (!defaults) {
                    const char *name = fz_xml_att(x, "style:name");
                    if (!name) continue;
                    void *items = odt.s;
                    fz_grow(ctx, &items, &odt.cap, odt.count, sizeof *odt.s);
                    odt.s = items;
                    st = &odt.s[odt.count++];
                    *st = (struct odt_style){ .family = family ? family : "", .name = name, .parent = fz_xml_att(x, "style:parent-style-name") };
                }
                for (fz_xml *p = defaults ? fz_xml_find_down(x, "text-properties") : fz_xml_down(x); p; p = fz_xml_next(p)) {
                    const char *size = fz_xml_att(p, "fo:font-size");
                    float pt = 0;
                    if (size) {
                        char *unit;
                        float f = strtof(size, &unit);
                        if (f > 0 && isfinite(f))
                            pt = !strcmp(unit, "pt") ? f : !strcmp(unit, "in") ? f * 72 : !strcmp(unit, "cm") ? f * 72 / 2.54f :
                                 !strcmp(unit, "mm") ? f * 72 / 25.4f : !strcmp(unit, "pc") ? f * 12 : !strcmp(unit, "px") ? f * 0.75f : 0;
                    }
                    if (defaults) { if (pt > 0) odt.base = pt; break; }
                    const char *tag = fz_xml_tag(p);
                    if (!tag) continue;
                    if (!strcmp(st->family, "list")) {
                        const char *l = fz_xml_att(p, "text:level"), *f = fz_xml_att(p, "style:num-format");
                        int level = l ? atoi(l) : 0;
                        if (level >= 1 && level <= 10 && !strcmp(tag, "list-level-style-number")) st->num[level - 1] = f && *f ? f[0] : '1';
                        continue;
                    }
                    if (!strstr(tag, "-properties")) continue;
                    for (size_t i = 0; i < sizeof odt_props / sizeof *odt_props; i++) {
                        odt_css(st->css, sizeof st->css, odt_props[i][1], fz_xml_att(p, odt_props[i][0]));
                    }
                    const char *u = fz_xml_att(p, "style:text-underline-style"), *l = fz_xml_att(p, "style:text-line-through-style");
                    int under = u && strcmp(u, "none"), through = l && strcmp(l, "none");
                    if (under || through) {
                        odt_css(st->css, sizeof st->css, "text-decoration", under && through ? "underline line-through" : under ? "underline" : "line-through");
                    }
                    const char *pos = fz_xml_att(p, "style:text-position");
                    if (pos) {
                        odt_css(st->css, sizeof st->css, "vertical-align", !strncmp(pos, "sub", 3) || pos[0] == '-' ? "sub" :
                                !strncmp(pos, "0%", 2) || !strcmp(pos, "0") ? "baseline" : "super");
                    }
                    if (size && strchr(size, '%')) st->pct = strtof(size, NULL) / 100;
                    else if (size) st->pt = pt;
                }
            }
        fz_xml *body = root ? fz_xml_find_down(root, "body") : NULL, *text = body ? fz_xml_find_down(body, "text") : NULL;
        if (!text) fz_throw(ctx, FZ_ERROR_FORMAT, "no text in this OpenDocument file");
        fz_xml *metadata = mroot ? fz_xml_find_down(mroot, "meta") : NULL, *title = metadata ? fz_xml_find_down(metadata, "title") : NULL;
        if (title) title = fz_xml_down(title);
        put_quoted(html, "<html xmlns=\"http://www.w3.org/1999/xhtml\"><head><title>",
                   title ? fz_xml_text(title) : NULL, "</title></head><body>");
        struct odt_walk w = { html, notes, zip, 1, NULL, 0, 0 };
        odt_walk(&w, fz_xml_down(text));
        unsigned char *ns;
        size_t nn = fz_buffer_storage(ctx, notes, &ns);
        if (nn) { fz_append_string(ctx, html, "<hr/>"); fz_append_data(ctx, html, ns, nn); }
        fz_append_string(ctx, html, "</body></html>");
        stm = fz_open_buffer(ctx, html);
        /* Its pictures are read from the zip as the pages are laid out. */
        doc = fz_open_document_with_stream_and_dir(ctx, "application/xhtml+xml", stm, zip);
    }
    fz_always(ctx) {
        fz_drop_stream(ctx, stm); fz_drop_buffer(ctx, html); fz_drop_buffer(ctx, notes); fz_drop_buffer(ctx, raw);
        fz_free(ctx, odt.s); odt.s = NULL; odt.count = odt.cap = 0;
        fz_drop_xml(ctx, meta); fz_drop_xml(ctx, styles); fz_drop_xml(ctx, content); fz_drop_archive(ctx, zip);
    }
    fz_catch(ctx) fz_rethrow(ctx);
    snprintf(format, sizeof format, "%s", "OpenDocument text"); has_text = 1;
}

/* CHM, as Okular's chm generator shows it (generator_chm.cpp, ebook_chm.cpp):
 * its HTML pages in the order of the table of contents (the binary one,
 * #TOCIDX, where there is one, else the .hhc sitemap), then the archive's
 * other pages, the home page first; the table of contents is the outline,
 * the title #SYSTEM's. Here the pages are an EPUB's chapters, reflowed by
 * MuPDF: chmlib's files are an archive of MuPDF's, with a package file and
 * an NCX made for them. A page that is not UTF-8 and says no encoding is
 * read in the code page of the file's language (its LCID), as Okular
 * guesses it; the table of contents and the title too. */
#define CHM_OPF "view-chm.opf"
#define CHM_NCX "view-chm.ncx"

typedef struct {
    fz_archive super;
    struct chmFile *chm;
    const char *cp;
} chm_archive;

struct chm_entry {
    int level;
    char *name;            /* XML text */
    char *path, *frag;     /* the page (NULL: none) and the place on it */
};

struct chm_book {
    const char *cp;
    struct chm_entry *toc;
    int ntoc, tcap;
    char **files;          /* the archive's, as chmlib lists them ("/dir/name") */
    int nfiles, fcap;
    int steps;             /* left for the binary table of contents */
};

/* name ("dir/file", or "/dir/file") in the CHM: its unit in *ui. */
static int chm_find(struct chmFile *h, const char *name, struct chmUnitInfo *ui)
{
    char path[CHM_MAX_PATHLEN + 1];
    return snprintf(path, sizeof path, "/%s", name + (name[0] == '/')) < (int)sizeof path &&
           chm_resolve_object(h, path, ui) == CHM_RESOLVE_SUCCESS;
}

/* A file of the CHM, or NULL if it has none. */
static fz_buffer *chm_read(struct chmFile *h, const char *name)
{
    struct chmUnitInfo ui;
    if (!chm_find(h, name, &ui)) return NULL;
    if (ui.length > MAX_UNPACKED) fz_throw(ctx, FZ_ERROR_LIMIT, "%s is too large", name);
    fz_buffer *b = fz_new_buffer(ctx, (size_t)ui.length + 1);
    if (ui.length && chm_retrieve_object(h, &ui, b->data, 0, (LONGINT64)ui.length) != (LONGINT64)ui.length) {
        fz_drop_buffer(ctx, b);
        fz_throw(ctx, FZ_ERROR_FORMAT, "cannot read %s of this CHM file", name);
    }
    b->len = (size_t)ui.length;
    return b;
}

static int chm_has_entry(fz_context *c, fz_archive *a, const char *name)
{
    (void)c;
    struct chmUnitInfo ui;
    return chm_find(((chm_archive *)a)->chm, name, &ui);
}

static fz_buffer *chm_read_entry(fz_context *c, fz_archive *a, const char *name)
{
    chm_archive *arch = (chm_archive *)a;
    fz_buffer *b = chm_read(arch->chm, name);
    if (!b) fz_throw(c, FZ_ERROR_FORMAT, "cannot find entry %s", name);
    if (!ext_is(extension(name), "htm html")) return b;
    /* The BOM wins; otherwise read the XML encoding or first meta charset.
     * After conversion, neutralize declarations so MuPDF won't re-convert. */
    fz_buffer *u = NULL;
    fz_var(u);
    fz_try(ctx) {
        for (int pass = 0; pass < 2; pass++) {
            fz_buffer *src = pass ? u : b;
            unsigned char *s;
            char *start = (char *)fz_string_from_buffer(ctx, src), *at = NULL;
            size_t n = fz_buffer_storage(ctx, src, &s);
            char *tag = strstr(start, "<?xml");
            if (tag && tag >= start + strcspn(start, ">")) tag = NULL;
            const char *key = "encoding=";
            for (int xml = 1;; xml = 0, key = "charset=") {
                if (!xml) tag = strcasestr(start, "<meta");
                while (tag) {
                    size_t n = strcspn(tag, ">"), len = strlen(key);
                    for (char *match = tag; n >= len; match++, n--) {
                        if (strncasecmp(match, key, len)) continue;
                        if (!pass) { at = match + len; break; }
                        match[len - 1] = ' ';
                        match += len - 1; n -= len - 1;
                    }
                    if (at || xml) break;
                    tag = strcasestr(tag + 5, "<meta");
                }
                if (at || !xml) break;
            }
            if (pass) break;
            char enc[64] = "";
            if (n >= 2 && (!memcmp(s, "\xFF\xFE", 2) || !memcmp(s, "\xFE\xFF", 2))) snprintf(enc, sizeof enc, "UTF-16");
            else if (n >= 3 && !memcmp(s, "\xEF\xBB\xBF", 3)) snprintf(enc, sizeof enc, "UTF-8");
            else if (at) {
                at += strspn(at, "\"' ");
                size_t k = 0;
                while (k + 1 < sizeof enc && at[k] && (isalnum((unsigned char)at[k]) || strchr("-_.:", at[k]))) k++;
                memcpy(enc, at, k);
            }
            if (!enc[0] && base_utf8_valid(s, n)) break;
            u = fz_new_buffer(ctx, n * 2 + 16);
            if (enc[0] && convert(u, enc, s, n) == 0) continue;
            fz_clear_buffer(ctx, u);
            put_text(u, s, n, arch->cp);
        }
    }
    fz_catch(ctx) { fz_drop_buffer(ctx, u); fz_drop_buffer(ctx, b); fz_rethrow(ctx); }
    if (!u) return b;
    fz_drop_buffer(ctx, b);
    return u;
}

static void chm_drop_archive(fz_context *c, fz_archive *a)
{
    (void)c;
    if (((chm_archive *)a)->chm) chm_close(((chm_archive *)a)->chm);
}

/* An entry of the table of contents (name: with its entities if it is
 * HTML's; one that is empty is none). Its URL is a page as Okular's
 * pathToUrl takes it: the fragment apart, percent-decoded, from the root;
 * a web address is none. */
static void chm_add(struct chm_book *bk, int level, const char *name, int html, const char *url)
{
    while (isspace((unsigned char)*name)) name++;
    size_t len = strlen(name);
    while (len && isspace((unsigned char)name[len - 1])) len--;
    if (!len) return;
    void *items = bk->toc;
    fz_grow(ctx, &items, &bk->tcap, bk->ntoc, sizeof *bk->toc);
    bk->toc = items;
    struct chm_entry *e = &bk->toc[bk->ntoc++];
    memset(e, 0, sizeof *e);
    e->level = level;
    char *x = e->name = fz_malloc(ctx, len * 5 + 1);
    for (size_t i = 0; i < len; i++) {
        const char *v = name[i] == '<' ? "&lt;" : name[i] == '>' ? "&gt;" : name[i] == '&' && !html ? "&amp;" : NULL;
        if (v) x = stpcpy(x, v);
        else if ((unsigned char)name[i] >= 0x20 || name[i] == '\t') *x++ = name[i];
    }
    *x = '\0';
    while (url && *url == '/') url++;
    if (url && *url && !strstr(url, "://") && strncasecmp(url, "mailto:", 7) && strncasecmp(url, "javascript:", 11)) {
        const char *hash = strchr(url, '#');
        size_t n = hash ? (size_t)(hash - url) : strlen(url);
        if (n) {
            e->path = fz_malloc(ctx, n + 1);
            memcpy(e->path, url, n);
            e->path[n] = '\0';
            fz_cleanname(fz_urldecode(e->path));
        }
        if (hash && hash[1]) e->frag = fz_strdup(ctx, hash + 1);
    }
}

static void chm_drop_toc(struct chm_book *bk)
{
    while (bk->ntoc) {
        struct chm_entry *e = &bk->toc[--bk->ntoc];
        fz_free(ctx, e->name); fz_free(ctx, e->path); fz_free(ctx, e->frag);
    }
}

enum { CHM_TOCIDX, CHM_TOPICS, CHM_URLTBL, CHM_URLSTR, CHM_STRINGS };

/* The binary table of contents from off on, as Okular's RecurseLoadBTOC
 * reads it (a book by its name, a topic by #TOPICS' name and URL): 0 if it
 * is broken. */
static int chm_btoc(struct chm_book *bk, fz_buffer **t, fz_buffer **scratch, uint32_t off, int level)
{
    unsigned char *idx, *top, *tbl, *strings, *urls;
    size_t ni = fz_buffer_storage(ctx, t[CHM_TOCIDX], &idx), nt = fz_buffer_storage(ctx, t[CHM_TOPICS], &top);
    size_t nu = fz_buffer_storage(ctx, t[CHM_URLTBL], &tbl);
    size_t ns = fz_buffer_storage(ctx, t[CHM_STRINGS], &strings), nl = fz_buffer_storage(ctx, t[CHM_URLSTR], &urls);
    for (; off; off = u32(idx + off + 16, 1)) {
        if ((uint64_t)off + 20 > ni) return 1;
        if (--bk->steps < 0 || level > 64) return 0;
        uint32_t flags = u32(idx + off + 4, 1), index = u32(idx + off + 8, 1);
        if (flags & 0x0C) {
            uint32_t title_off = index;
            const char *url = NULL;
            if (flags & 8) {
                if ((uint64_t)index * 16 + 12 > nt) return 0;
                title_off = u32(top + (size_t)index * 16 + 4, 1);
                uint32_t u = u32(top + (size_t)index * 16 + 8, 1);
                if ((uint64_t)u + 12 > nu) return 0;
                uint64_t off = (uint64_t)u32(tbl + u + 8, 1) + 8;
                if (off >= nl || !memchr(urls + off, 0, nl - off)) return 0;
                url = (const char *)urls + off;
            }
            const char *name;
            if ((flags & 8) && title_off == UINT32_MAX) name = "";
            else {
                if (title_off >= ns || !memchr(strings + title_off, 0, ns - title_off)) return 0;
                name = (const char *)strings + title_off;
            }
            fz_clear_buffer(ctx, scratch[0]);
            put_text(scratch[0], (const unsigned char *)name, strlen(name), bk->cp);
            if (url) {
                fz_clear_buffer(ctx, scratch[1]);
                put_text(scratch[1], (const unsigned char *)url, strlen(url), bk->cp);
                url = fz_string_from_buffer(ctx, scratch[1]);
            }
            chm_add(bk, level, fz_string_from_buffer(ctx, scratch[0]), 0, url);
        }
        if (flags & 4) {
            if ((uint64_t)off + 24 > ni) return 0;
            uint32_t child = u32(idx + off + 20, 1);
            if (child && !chm_btoc(bk, t, scratch, child, level + 1)) return 0;
        }
    }
    return 1;
}

static int chm_list(struct chmFile *h, struct chmUnitInfo *ui, void *opaque)
{
    (void)h;
    struct chm_book *bk = opaque;
    fz_try(ctx) {
        void *items = bk->files;
        fz_grow(ctx, &items, &bk->fcap, bk->nfiles, sizeof *bk->files);
        bk->files = items;
        bk->files[bk->nfiles] = fz_strdup(ctx, ui->path);
        bk->nfiles++;
    }
    fz_catch(ctx) {
        fz_report_error(ctx);
        return CHM_ENUMERATOR_FAILURE;
    }
    return CHM_ENUMERATOR_CONTINUE;
}

static void open_chm(const char *path)
{
    static const char container[] = "<?xml version=\"1.0\"?><container version=\"1.0\" "
        "xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\"><rootfiles><rootfile full-path=\"" CHM_OPF "\" "
        "media-type=\"application/oebps-package+xml\"/></rootfiles></container>";
    static const char *const tables[] = { "#TOCIDX", "#TOPICS", "#URLTBL", "#URLSTR", "#STRINGS" };
    struct chm_book bk = { 0 };
    fz_archive *chm = NULL, *made = NULL, *multi = NULL;
    fz_buffer *b = NULL, *scratch[2] = {0}, *opf = NULL, *ncx = NULL, *t[5] = {0};
    fz_tree *seen = NULL;
    const char **pages = NULL;
    fz_var(bk); fz_var(chm); fz_var(made); fz_var(multi); fz_var(b); fz_var(scratch);
    fz_var(opf); fz_var(ncx); fz_var(t); fz_var(seen); fz_var(pages);
    fz_try(ctx) {
        chm = &fz_new_derived_archive(ctx, NULL, chm_archive)->super;
        chm->format = "chm"; chm->has_entry = chm_has_entry; chm->read_entry = chm_read_entry; chm->drop_archive = chm_drop_archive;
        struct chmFile *h = ((chm_archive *)chm)->chm = chm_open(path);
        if (!h) fz_throw(ctx, FZ_ERROR_FORMAT, "not a CHM file");

        /* #SYSTEM: the table of contents' file, the home page, the title,
         * the language, the name of the files it was made of. */
        char topics[CHM_MAX_PATHLEN + 1] = "", home[CHM_MAX_PATHLEN + 1] = "", chm_title[512] = "", hhc[CHM_MAX_PATHLEN + 1] = "";
        unsigned lcid = 0;
        unsigned char *s = NULL;
        size_t n = (b = chm_read(h, "#SYSTEM")) ? fz_buffer_storage(ctx, b, &s) : 0;
        for (size_t i = 4; i + 4 <= n;) {
            unsigned code = u16(s + i, 1), len = u16(s + i + 2, 1);
            const char *v = (const char *)s + i + 4;
            if (len > n - i - 4) break;
            int vlen = (int)strnlen(v, len);
            if (code == 0 && !topics[0]) snprintf(topics, sizeof topics, "%.*s", vlen, v);
            else if (code == 2) snprintf(home, sizeof home, "%.*s", vlen, v);
            else if (code == 3) snprintf(chm_title, sizeof chm_title, "%.*s", vlen, v);
            else if (code == 4 && len >= 2) lcid = u16(s + i + 4, 1);
            else if (code == 6) snprintf(hhc, sizeof hhc, "%.*s.hhc", vlen, v);
            i += 4 + len;
        }
        /* Windows code pages from ebook_chm_encoding.cpp: exact LCID overrides first. */
        static const struct { uint16_t id; const char *cp; } codepages[] = {
            { 0x0804, "GB18030" }, { 0x1004, "GB18030" }, { 0x0404, "BIG5" }, { 0x1404, "BIG5" }, { 0x0C04, "BIG5-HKSCS" },
            { 0x0C1A, "CP1251" }, { 0x082C, "CP1251" }, { 0x0843, "CP1251" }, { 0x042C, "CP1254" }, { 0x0443, "CP1254" },
            { 0x01, "CP1256" }, { 0x20, "CP1256" }, { 0x29, "CP1256" }, { 0x25, "CP1257" }, { 0x26, "CP1257" }, { 0x27, "CP1257" },
            { 0x05, "CP1250" }, { 0x0E, "CP1250" }, { 0x15, "CP1250" }, { 0x18, "CP1250" },
            { 0x1A, "CP1250" }, { 0x1B, "CP1250" }, { 0x1C, "CP1250" }, { 0x24, "CP1250" },
            { 0x02, "CP1251" }, { 0x19, "CP1251" }, { 0x22, "CP1251" }, { 0x23, "CP1251" }, { 0x2F, "CP1251" }, { 0x44, "CP1251" },
            { 0x08, "CP1253" }, { 0x0D, "CP1255" }, { 0x11, "CP932" }, { 0x12, "CP949" }, { 0x1E, "CP874" },
            { 0x1F, "CP1254" }, { 0x2A, "CP1258" }, { 0x49, "TSCII" },
        };
        const char *cp = "CP1252";
        for (size_t i = 0; i < sizeof codepages / sizeof *codepages; i++) {
            unsigned id = codepages[i].id;
            if (id == (id > 0x3FF ? lcid : lcid & 0x3FF)) { cp = codepages[i].cp; break; }
        }
        bk.cp = ((chm_archive *)chm)->cp = cp;
        if (!chm_enumerate(h, CHM_ENUMERATE_NORMAL | CHM_ENUMERATE_FILES, chm_list, &bk))
            fz_throw(ctx, FZ_ERROR_FORMAT, "cannot list the files of this CHM file");
        /* As Okular looks for the sitemap; then the first there is. */
        struct chmUnitInfo ui;
        if (!topics[0] && hhc[0] && chm_find(h, hhc, &ui)) memcpy(topics, hhc, sizeof topics);
        if (!topics[0] && chm_find(h, "toc.hhc", &ui)) snprintf(topics, sizeof topics, "toc.hhc");
        for (int i = 0; !topics[0] && i < bk.nfiles; i++)
            if (ext_is(extension(bk.files[i]), "hhc")) snprintf(topics, sizeof topics, "%s", bk.files[i]);

        fz_drop_buffer(ctx, b); b = NULL;
        int all = 1;
        for (size_t i = 0; i < sizeof tables / sizeof *tables; i++) all &= (t[i] = chm_read(h, tables[i])) != NULL;
        scratch[0] = fz_new_buffer(ctx, 256);
        if (all && (n = fz_buffer_storage(ctx, t[CHM_TOCIDX], &s)) >= 4) {
            bk.steps = (int)(n / 20 + 1);
            scratch[1] = fz_new_buffer(ctx, 256);
            if (!chm_btoc(&bk, t, scratch, u32(s, 1), 0)) chm_drop_toc(&bk);
        }
        if (!bk.ntoc && topics[0] && (b = chm_read(h, topics))) {
            n = fz_buffer_storage(ctx, b, &s);
            fz_clear_buffer(ctx, scratch[0]);
            put_text(scratch[0], s, n, bk.cp);
            /* Parse .hhc sitemap (Okular's parseFileAndFillArray). */
            char name[1024] = "", url[1024] = "";
            int depth = 0, root = -1, in = 0;
            for (const char *p = fz_string_from_buffer(ctx, scratch[0]); (p = strchr(p, '<')) != NULL;) {
                const char *tag = ++p, *end = p;
                while (*end && *end != '>') {
                    if (*end == '"' || *end == '\'') {
                        const char *q = strchr(end + 1, *end);
                        if (!q) q = strchr(end + 1, '>');
                        if (!q) q = end + strlen(end);
                        end = q;
                        if (*end != '"' && *end != '\'') break;
                    }
                    end++;
                }
                size_t len = (size_t)(end - tag), w = 0;
                while (w < len && (isalnum((unsigned char)tag[w]) || tag[w] == '/')) w++;
                if (w == 6 && !strncasecmp(tag, "object", 6)) {
                    const size_t type_len = sizeof "text/sitemap" - 1;
                    in = 0;
                    for (size_t j = 0; !in && j + type_len <= len; j++) in = !strncasecmp(tag + j, "text/sitemap", type_len);
                    name[0] = url[0] = '\0';
                } else if (w == 7 && !strncasecmp(tag, "/object", 7) && in) {
                    if (name[0] || url[0]) {
                        if (root < 0) root = depth;
                        chm_add(&bk, depth - root, name[0] ? name : url, 1, url);
                    }
                    in = 0;
                } else if (w == 5 && !strncasecmp(tag, "param", 5) && in) {
                    char param[32] = "", value[1024] = "";
                    char *dst[] = { param, value };
                    const size_t cap[] = { sizeof param, sizeof value };
                    const char *const attr[] = { "name", "value" };
                    int found = 0;
                    for (int a = 0; a < 2; a++) {
                        size_t n = strlen(attr[a]);
                        for (size_t j = 1; j + n < len; j++) {
                            if (strncasecmp(tag + j, attr[a], n) || tag[j + n] != '=' || isalnum((unsigned char)tag[j - 1])) continue;
                            const char *s = tag + j + n + 1;
                            char quote = s < end && (*s == '"' || *s == '\'') ? *s++ : 0;
                            size_t k = 0;
                            for (; s < end && (quote ? *s != quote : !isspace((unsigned char)*s)) && k + 1 < cap[a]; s++) dst[a][k++] = *s;
                            dst[a][k] = '\0'; found++;
                            break;
                        }
                        if (found != a + 1) break;
                    }
                    if (found == 2) {
                        if ((!strcasecmp(param, "name") || !strcasecmp(param, "keyword")) && value[0]) snprintf(name, sizeof name, "%s", value);
                        else if (!strcasecmp(param, "local") && !url[0]) snprintf(url, sizeof url, "%s", value);
                    }
                } else if (w == 2 && !strncasecmp(tag, "ul", 2)) {
                    if (depth < 256) depth++;
                } else if (w == 3 && !strncasecmp(tag, "/ul", 3)) {
                    if (--depth < (root < 0 ? 0 : root)) depth = root < 0 ? 0 : root;
                }
                if (!*end) break;
                p = end + 1;
            }
        }

        /* The pages: those of the table of contents, once each; the home page; the other HTML files. */
        char *hp = home + strspn(home, "/");
        hp[strcspn(hp, "#")] = '\0';
        int ntoc = bk.ntoc;
        size_t candidates = (size_t)ntoc + 1 + (size_t)bk.nfiles;
        pages = fz_malloc_array(ctx, candidates, const char *);
        int chm_pages = 0;
        for (size_t i = 0; i < candidates; i++) {
            const char *p = i < (size_t)ntoc ? bk.toc[i].path : i == (size_t)ntoc ? hp : bk.files[i - ntoc - 1] + 1;
            if (!p || (i >= (size_t)ntoc && !ext_is(extension(p), "htm html")) || (i <= (size_t)ntoc && !chm_find(h, p, &ui))) continue;
            char key[CHM_MAX_PATHLEN + 1];
            size_t j = 0;
            for (; p[j] && j + 1 < sizeof key; j++) key[j] = (char)tolower((unsigned char)p[j]);
            key[j] = '\0';
            if (!key[0] || fz_tree_lookup(ctx, seen, key)) continue;
            seen = fz_tree_insert(ctx, seen, key, &bk); /* any non-NULL value */
            pages[chm_pages++] = p;
        }
        if (!chm_pages) fz_throw(ctx, FZ_ERROR_FORMAT, "no pages in this CHM file");

        opf = fz_new_buffer(ctx, 1024 + (size_t)chm_pages * 128);
        fz_append_string(ctx, opf, "<?xml version=\"1.0\" encoding=\"UTF-8\"?><package xmlns=\"http://www.idpf.org/2007/opf\" "
                         "version=\"2.0\"><metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">");
        if (chm_title[0]) {
            fz_clear_buffer(ctx, scratch[0]);
            put_text(scratch[0], (const unsigned char *)chm_title, strlen(chm_title), bk.cp);
            put_quoted(opf, "<dc:title>", fz_string_from_buffer(ctx, scratch[0]), "</dc:title>");
        }
        fz_append_string(ctx, opf, "</metadata><manifest><item id=\"ncx\" href=\"" CHM_NCX "\" media-type=\"application/x-dtbncx+xml\"/>");
        ncx = fz_new_buffer(ctx, 1024 + (size_t)ntoc * 128);
        fz_append_string(ctx, ncx, "<?xml version=\"1.0\" encoding=\"UTF-8\"?><ncx xmlns=\"http://www.daisy.org/z3986/2005/ncx/\" "
                         "version=\"2005-1\"><navMap>");
        int open = 0;
        /* Write the hrefs of both documents with the same escaping and fragment rules. */
        for (size_t i = 0; i < (size_t)chm_pages + (size_t)ntoc; i++) {
            fz_buffer *out = opf;
            const char *parts[2] = { NULL, NULL }, *suffix = "\" media-type=\"application/xhtml+xml\"/>";
            if (i < (size_t)chm_pages) {
                fz_append_printf(ctx, opf, "<item id=\"p%d\" href=\"", (int)i);
                parts[0] = pages[i];
            } else {
                struct chm_entry *entry = &bk.toc[i - chm_pages];
                int level = entry->level < open ? entry->level : open;
                for (; open > level; open--) fz_append_string(ctx, ncx, "</navPoint>");
                fz_append_printf(ctx, ncx, "<navPoint><navLabel><text>%s</text></navLabel><content src=\"", entry->name);
                out = ncx; suffix = "\"/>";
                parts[0] = entry->path; parts[1] = entry->frag;
                open++;
            }
            for (int j = 0; j < 2 && parts[j]; j++) {
                if (j) fz_append_byte(ctx, out, '#');
                /* Paths fit a CHM unit; fragments can occupy an entire CHM table. */
                for (const char *s = parts[j]; *s;) {
                    char chunk[256], encoded[3 * (sizeof chunk - 1) + 1];
                    size_t n = strnlen(s, sizeof chunk - 1);
                    memcpy(chunk, s, n); chunk[n] = '\0';
                    (void)base_percent_path_encode(chunk, encoded, sizeof encoded);
                    fz_append_string(ctx, out, encoded);
                    s += n;
                }
            }
            fz_append_string(ctx, out, suffix);
        }
        fz_append_string(ctx, opf, "</manifest><spine toc=\"ncx\">");
        for (int i = 0; i < chm_pages; i++) fz_append_printf(ctx, opf, "<itemref idref=\"p%d\"/>", i);
        fz_append_string(ctx, opf, "</spine></package>");
        for (; open > 0; open--) fz_append_string(ctx, ncx, "</navPoint>");
        fz_append_string(ctx, ncx, "</navMap></ncx>");

        made = fz_new_tree_archive(ctx, NULL);
        fz_tree_archive_add_data(ctx, made, "META-INF/container.xml", container, sizeof container - 1);
        fz_tree_archive_add_buffer(ctx, made, CHM_OPF, opf);
        fz_tree_archive_add_buffer(ctx, made, CHM_NCX, ncx);
        multi = fz_new_multi_archive(ctx);
        fz_mount_multi_archive(ctx, multi, chm, NULL);
        fz_mount_multi_archive(ctx, multi, made, NULL); /* the last mounted is looked in first */
        doc = epub_document_handler.open(ctx, &epub_document_handler, NULL, NULL, multi, NULL);
    }
    fz_always(ctx) {
        fz_drop_archive(ctx, multi); fz_drop_archive(ctx, made); fz_drop_archive(ctx, chm);
        fz_drop_buffer(ctx, b); fz_drop_buffer(ctx, opf); fz_drop_buffer(ctx, ncx);
        fz_drop_buffer(ctx, scratch[0]); fz_drop_buffer(ctx, scratch[1]);
        for (int i = 0; i < 5; i++) fz_drop_buffer(ctx, t[i]);
        fz_drop_tree(ctx, seen, NULL); fz_free(ctx, pages);
        chm_drop_toc(&bk); fz_free(ctx, bk.toc);
        for (int i = 0; i < bk.nfiles; i++) fz_free(ctx, bk.files[i]);
        fz_free(ctx, bk.files);
    }
    fz_catch(ctx) fz_rethrow(ctx);
    snprintf(format, sizeof format, "%s", "CHM"); has_text = 1;
}

/* The rest of OPEN, once the document is readable: the reply. */
static void finish_open(struct view_reply *r)
{
    char v[512];
    if (kind == MUPDF && fz_is_document_reflowable(ctx, doc)) {
        static char css[MAX_CSS + 1];
        struct base_user user;
        char path[PATH_MAX];
        const char *ucss = base_user(getuid(), &user) == 0 && base_path_join(path, sizeof path, user.home, VIEW_USER_CSS) == 0 &&
                           base_read_text(path, css, sizeof css) >= 0 ? css : NULL;
        fz_style_document(ctx, doc, 1, ucss);
        if (open_w > 0 && open_h > 0 && open_em > 0) fz_layout_document(ctx, doc, open_w, open_h, open_em);
        r->flags |= VIEW_REFLOWABLE;
    }
    if (kind == MUPDF) {
        npages = fz_count_pages(ctx, doc);
        if (fz_lookup_metadata(ctx, doc, FZ_META_INFO_TITLE, v, sizeof v) > 0 && v[0]) copy_text(title, sizeof title, v, 1);
        fz_outline *ol = fz_load_outline(ctx, doc);
        if (ol) r->flags |= VIEW_HAS_OUTLINE;
        fz_drop_outline(ctx, ol);
        int count = 0;
        embedded(-1, &count, NULL);
        if (count) r->flags |= VIEW_HAS_EMBEDDED;
    } else if (kind == DJVU) {
        miniexp_t e;
        while ((e = ddjvu_document_get_outline(djvu_doc)) == miniexp_dummy) djvu_messages(1);
        if (miniexp_consp(e) && miniexp_consp(miniexp_cdr(e))) r->flags |= VIEW_HAS_OUTLINE;
        ddjvu_miniexp_release(djvu_doc, e);
    } else if (kind == PS) {
        const char *t = spectre_document_get_title(ps);
        if (t && *t) copy_text(title, sizeof title, t, 1);
    }
    if (npages <= 0) fz_throw(ctx, FZ_ERROR_FORMAT, "no pages");
    if (has_text) r->flags |= VIEW_HAS_TEXT;
    if (comic) r->flags |= VIEW_HAS_NAMES;
    else if (!strcmp(format, "Image") || !strcmp(format, "TIFF")) r->flags |= VIEW_IS_IMAGE;
    r->pages = npages;
    snprintf(r->text, sizeof r->text, "%s\t%s", format, title);
}

static void op_open(const struct view_request *q, struct view_reply *r, struct out *o)
{
    char name[PATH_MAX], fdpath[64];
    unsigned char m[4096];
    struct stat st;
    const char *path = q->text;
    fz_var(path);
    close_document();
    open_w = q->ax; open_h = q->ay; open_em = q->bx;
    snprintf(name, sizeof name, "%s", path);
    snprintf(open_path, sizeof open_path, "%s", path);
    copy_text(title, sizeof title, basename(path), 1);
    /* Not blocking on a FIFO someone named. */
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
    if (fd < 0 || fstat(fd, &st) < 0) { fail(r, errno, "Cannot open %s: %s", path, strerror(errno)); if (fd >= 0) close(fd); return; }
    ssize_t n = S_ISREG(st.st_mode) ? pread(fd, m, sizeof m, 0) : 0;
    close(fd);
    if (n < 0) { fail(r, errno, "Cannot read %s: %s", path, strerror(errno)); return; }
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) { fail(r, EINVAL, "%s is not a file", path); return; }
    if ((n >= 2 && m[0] == 0x1F && m[1] == 0x8B) || (n >= 3 && !memcmp(m, "BZh", 3))) {
        /* gzip or bzip2 unpacked into a memfd. */
        struct archive *a = archive_read_new();
        struct archive_entry *ae;
        int ufd = -1;
        uint64_t total = 0;
        char chunk[65536];
        archive_read_support_filter_gzip(a);
        archive_read_support_filter_bzip2(a);
        archive_read_support_format_raw(a);
        int ok = archive_read_open_filename(a, path, sizeof chunk) == ARCHIVE_OK &&
                 archive_read_next_header(a, &ae) == ARCHIVE_OK &&
                 (ufd = memfd_create("view-render-data", MFD_CLOEXEC)) >= 0;
        while (ok) {
            la_ssize_t got = archive_read_data(a, chunk, sizeof chunk);
            if (got == 0) break;
            if (got < 0 || (total += (uint64_t)got) > MAX_UNPACKED || write(ufd, chunk, (size_t)got) != got) ok = 0;
        }
        if (!ok) {
            say("cannot unpack %s: %s", path, archive_error_string(a) ? archive_error_string(a) : total > MAX_UNPACKED ? "too large" : strerror(errno));
            if (ufd >= 0) close(ufd);
            archive_read_free(a);
            fail(r, EINVAL, "Cannot unpack %s", path);
            return;
        }
        archive_read_free(a);
        data_fd = ufd;
        snprintf(fdpath, sizeof fdpath, "/proc/self/fd/%d", data_fd);
        path = fdpath;
        char *dot = strrchr(name, '.');
        if (dot && ext_is(dot + 1, "gz bz2 bz gzip")) *dot = '\0';
        if ((n = pread(data_fd, m, sizeof m, 0)) < 0) n = 0;
    }

    /* Pick a generator by the file's type, as Okular does. */
    size_t un = (size_t)n;
    const char *e = extension(name);
    /* OpenDocument, OpenRaster and Krita identify themselves by a stored
     * first entry named mimetype, immediately followed by the next header. */
    enum { ZIP_OTHER, ZIP_ODT, ZIP_IMAGE } zip_type = ZIP_OTHER;
    if (un >= 40 && !memcmp(m, "PK\003\004", 4) && !m[8] && !m[9] && m[26] == 8 && !m[27] && !m[28] && !m[29] &&
        !memcmp(m + 30, "mimetype", 8)) {
        const char *const types[] = { ODT_TYPE, "image/openraster", "application/x-krita" };
        uint32_t size = u32(m + 22, 1);
        for (size_t i = 0; i < sizeof types / sizeof *types; i++) {
            size_t len = strlen(types[i]);
            if (un >= 40 + len && (size == len || (m[6] & 8)) &&
                !memcmp(m + 38, types[i], len) && !memcmp(m + 38 + len, "PK", 2)) {
                zip_type = i == 0 ? ZIP_ODT : ZIP_IMAGE;
                break;
            }
        }
    }
    kind = MUPDF;
    if (S_ISDIR(st.st_mode)) {
        open_comic(path, COMIC_DIR, q->mode);
    } else if (un >= 8 && !memcmp(m, "AT&TFORM", 8)) {
        open_special(path, r, DJVU);
    } else if ((un >= 2 && !memcmp(m, "%!", 2)) || (un >= 4 && !memcmp(m, "\xC5\xD0\xD3\xC6", 4))) {
        open_special(path, r, PS);
    } else if (un >= 2 && m[0] == 0xF7 && m[1] == 0x02) {
        open_special(path, r, MUPDF);
    } else if ((un >= 6 && !memcmp(m, "Rar!\x1A\x07", 6)) || (un >= 6 && !memcmp(m, "7z\xBC\xAF\x27\x1C", 6))) {
        open_comic(path, COMIC_LIBARCHIVE, q->mode);
    } else if (zip_type == ZIP_IMAGE || ext_is(e, "ora kra krz")) {
        open_entry(path, "mergedimage.png", NULL, "png", "no merged image (mergedimage.png) in this file");
        snprintf(format, sizeof format, "%s", "Image"); has_text = 0;
    } else if (zip_type == ZIP_ODT || ext_is(e, "odt")) {
        open_odt(path, 0);
    } else if (ext_is(e, "fodt") || (un >= 5 && !memcmp(m, "<?xml", 5) && memmem(m, un, "office:mimetype=\"" ODT_TYPE "\"", sizeof "office:mimetype=\"" ODT_TYPE "\"" - 1))) {
        open_odt(path, 1);
    } else if ((un >= 4 && !memcmp(m, "ITSF", 4)) || ext_is(e, "chm")) {
        open_chm(path);
    } else if (image_type(m, un, name) != IMAGE_OTHER || magick_coder_content(m, un)) {
        open_converted(path, name, CONV_IMAGE);
    } else if ((un >= 64 && !memcmp(m, FAX_MAGIC, sizeof FAX_MAGIC - 1)) || ext_is(e, "g3 fax")) {
        open_converted(path, name, ext_is(e, "g3") ? CONV_G3 : CONV_G4);
    } else if (ext_is(e, "txt")) {
        open_converted(path, name, CONV_TEXT);
    } else if (strlen(name) > 8 && !strcasecmp(name + strlen(name) - 8, ".fb2.zip")) {
        open_entry(path, NULL, "fb2", "fb2", "no .fb2 file in this zip");
        snprintf(format, sizeof format, "%s", "FictionBook"); has_text = 1;
    } else {
        /* Markdown by its names (text/markdown's), not by MuPDF's guess from '#'. */
        int md = ext_is(e, "md markdown mkd mdown mkdn");
        fz_stream *stm = fz_open_file(ctx, path);
        fz_archive *dir = NULL;
        const fz_document_handler *h = NULL;
        fz_var(h);
        fz_var(dir);
        fz_try(ctx) {
            h = md ? &md_document_handler : fz_recognize_document_stream_content(ctx, stm, name);
            if (h == &md_document_handler && !md) h = &txt_document_handler;
            if (md && data_fd < 0) {
                char folder[PATH_MAX];
                snprintf(folder, sizeof folder, "%s", path);
                char *slash = strrchr(folder, '/');
                if (slash) *slash = '\0';
                dir = fz_open_directory(ctx, slash ? (*folder ? folder : "/") : ".");
                doc = fz_open_document_with_stream_and_dir(ctx, "text/markdown", stm, dir);
            } else if (h && h != &cbz_document_handler && h != &txt_document_handler) {
                doc = data_fd < 0 ? fz_open_document(ctx, path) : fz_open_document_with_stream(ctx, md ? "text/markdown" : name, stm);
            }
            if (doc) {
                static const struct { const fz_document_handler *h; const char *name; } handlers[] = {
                    { &pdf_document_handler, "PDF" }, { &xps_document_handler, "XPS" }, { &epub_document_handler, "EPUB" },
                    { &mobi_document_handler, "Mobipocket" }, { &fb2_document_handler, "FictionBook" },
                    { &md_document_handler, "Markdown" }, { &html_document_handler, "HTML" }, { &xhtml_document_handler, "HTML" },
                    { &svg_document_handler, "SVG" },
                };
                char v[64];
                const char *label = NULL;
                has_text = h != &img_document_handler;
                for (size_t i = 0; i < sizeof handlers / sizeof *handlers; i++)
                    if (h == handlers[i].h) { label = handlers[i].name; break; }
                if (!label) {
                    int found = fz_lookup_metadata(ctx, doc, FZ_META_FORMAT, v, sizeof v) > 0;
                    label = has_text ? (found ? v : "Document") : (found && !strcmp(v, "TIFF") ? "TIFF" : "Image");
                }
                snprintf(format, sizeof format, "%s", label);
            }
        }
        fz_always(ctx) { fz_drop_archive(ctx, dir); fz_drop_stream(ctx, stm); }
        fz_catch(ctx) fz_rethrow(ctx);
        if (doc) {
            /* MuPDF's own. */
        } else if (h == &cbz_document_handler) open_comic(path, COMIC_MUPDF, q->mode);
        else if (h == &txt_document_handler) open_converted(path, name, CONV_TEXT);
        else if (ext_is(e, "ps eps")) open_special(path, r, PS);
        else if (ext_is(e, "djvu djv")) open_special(path, r, DJVU);
        else if (ext_is(e, "dvi")) open_special(path, r, MUPDF);
        else if (ext_is(e, VIEW_ARCHIVE_EXTS)) open_comic(path, COMIC_LIBARCHIVE, q->mode);
        else if (magick_coder_name(name)) open_converted(path, name, CONV_IMAGE);
        else if ((un >= 2 && (!memcmp(m, "\xFF\xFE", 2) || !memcmp(m, "\xFE\xFF", 2))) || (un > 0 && !memchr(m, 0, un)))
            open_converted(path, name, CONV_TEXT);
        else fail(r, ENOTSUP, "Unknown file type");
    }
    if (kind == MUPDF && !doc && !r->status) fail(r, EINVAL, "Cannot open this file");
    if (kind == MUPDF && doc && fz_needs_password(ctx, doc)) {
        locked = 1;
        r->flags |= VIEW_NEEDS_PASSWORD;
        fail(r, EACCES, "This document needs a password");
    }
    if (!r->status) finish_open(r);
    /* A comic book's pages' names, in their order. */
    if (!r->status && comic) {
        o->buf = fz_new_buffer(ctx, 4096);
        for (int i = 0; i < comic->count; i++) fz_append_data(ctx, o->buf, comic->names[i], strlen(comic->names[i]) + 1);
    }
}

static SpectrePage *page_size(int n, float *pw, float *ph, int keep)
{
    if (kind == DJVU) {
        ddjvu_pageinfo_t info = djvu_info(n);
        *pw = info.width * 72.0f / info.dpi;
        *ph = info.height * 72.0f / info.dpi;
    } else if (kind == PS) {
        SpectrePage *p = n >= 0 && n < npages ? spectre_document_get_page(ps, (unsigned)n) : NULL;
        if (!p) fz_throw(ctx, FZ_ERROR_ARGUMENT, "no page %d", n);
        int w = 0, h = 0;
        spectre_page_get_size(p, &w, &h);
        *pw = w > 0 ? (float)w : 612;
        *ph = h > 0 ? (float)h : 792;
        if (keep) return p;
        spectre_page_free(p);
    } else {
        load_page(n);
        *pw = page_box.x1 - page_box.x0; *ph = page_box.y1 - page_box.y0;
    }
    return NULL;
}

/* RENDER and BBOX use the same page size, clip and writable pixel buffer. */
static void render_page(const struct view_request *q, struct view_reply *r, struct out *o)
{
    float pw, ph;
    SpectrePage *p = page_size(q->page, &pw, &ph, 1);
    int W = 0, H = 0, turned = q->rotate % 180 != 0;
    fz_irect a = { 0 };
    if (!(q->zoom > 0) || !isfinite(q->zoom) || pw * q->zoom > 1e6f || ph * q->zoom > 1e6f)
        fail(r, EINVAL, "Bad zoom");
    else if (q->rotate % 90 || q->rotate < 0 || q->rotate >= 360)
        fail(r, EINVAL, "Bad rotation");
    else {
        int w = (int)(pw * q->zoom + 0.5f), h = (int)(ph * q->zoom + 0.5f);
        if (w < 1) w = 1;
        if (h < 1) h = 1;
        W = turned ? h : w; H = turned ? w : h;
        if (q->w == 0) a = (fz_irect){ 0, 0, W, H };
        else if (q->x < 0 || q->y < 0 || q->w < 0 || q->h <= 0 || q->x >= W || q->y >= H)
            fail(r, EINVAL, "The area is outside the page");
        else a = (fz_irect){ q->x, q->y, q->x + (q->w < W - q->x ? q->w : W - q->x), q->y + (q->h < H - q->y ? q->h : H - q->y) };
        if ((uint64_t)(a.x1 - a.x0) * (uint64_t)(a.y1 - a.y0) > VIEW_MAX_PIXELS)
            fail(r, EFBIG, "More than %u pixels", VIEW_MAX_PIXELS);
    }
    if (r->status) { if (p) spectre_page_free(p); return; }
    r->w = a.x1 - a.x0; r->h = a.y1 - a.y0;
    o->size = (size_t)r->w * (size_t)r->h * 4;
    const char *error = "memfd";
    o->fd = memfd_create("view-render", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (o->fd >= 0 && ftruncate(o->fd, (off_t)o->size) == 0) {
        o->map = mmap(NULL, o->size, PROT_READ | PROT_WRITE, MAP_SHARED, o->fd, 0);
        if (o->map == MAP_FAILED) { o->map = NULL; error = "mmap"; }
        else error = NULL;
    }
    if (error) {
        int err = errno;
        if (p) spectre_page_free(p);
        throw_errno(err, error);
    }
    uint32_t *px = o->map;
    if (kind == DJVU) {
        ddjvu_page_t *pg = ddjvu_page_create_by_pageno(djvu_doc, q->page);
        if (!pg) fz_throw(ctx, FZ_ERROR_LIBRARY, "cannot decode DjVu page %d", q->page + 1);
        while (!ddjvu_page_decoding_done(pg) && !cookie.abort) djvu_messages(1);
        if (cookie.abort) { ddjvu_job_stop(ddjvu_page_job(pg)); ddjvu_page_release(pg); fail(r, ECANCELED, "Cancelled"); return; }
        if (ddjvu_page_decoding_error(pg)) { ddjvu_page_release(pg); fz_throw(ctx, FZ_ERROR_FORMAT, "broken DjVu page %d", q->page + 1); }
        /* djvulibre turns counter-clockwise, from the page's initial rotation. */
        int turn = ((int)ddjvu_page_get_initial_rotation(pg) + 4 - q->rotate / 90) % 4;
        ddjvu_page_set_rotation(pg, (ddjvu_page_rotation_t)turn);
        unsigned masks[3] = { 0xFF0000, 0x00FF00, 0x0000FF };
        ddjvu_format_t *fmt = ddjvu_format_create(DDJVU_FORMAT_RGBMASK32, 3, masks);
        ddjvu_format_set_row_order(fmt, 1);
        ddjvu_format_set_y_direction(fmt, 1);
        ddjvu_rect_t prect = { 0, 0, (unsigned)W, (unsigned)H }, rrect = { a.x0, a.y0, (unsigned)r->w, (unsigned)r->h };
        if (!ddjvu_page_render(pg, DDJVU_RENDER_COLOR, &prect, &rrect, fmt, (unsigned long)r->w * 4, (char *)px))
            memset(px, 0xFF, o->size); /* nothing to draw: a white page */
        ddjvu_format_release(fmt); ddjvu_page_release(pg);
        for (size_t i = 0; i < o->size / 4; i++) px[i] &= 0xFFFFFF;
    } else if (kind == PS) {
        /* libspectre draws the unturned slice; turn its pixels here. */
        int uw = turned ? H : W, uh = turned ? W : H, stride = 0;
        fz_irect u;
        switch (q->rotate) {
        case 90: u = (fz_irect){ a.y0, uh - a.x1, a.y1, uh - a.x0 }; break;
        case 180: u = (fz_irect){ uw - a.x1, uh - a.y1, uw - a.x0, uh - a.y0 }; break;
        case 270: u = (fz_irect){ uw - a.y1, a.x0, uw - a.y0, a.x1 }; break;
        default: u = a;
        }
        SpectreRenderContext *rc = spectre_render_context_new();
        unsigned char *data = NULL;
        spectre_render_context_set_scale(rc, uw / pw, uh / ph);
        spectre_page_render_slice(p, rc, u.x0, u.y0, u.x1 - u.x0, u.y1 - u.y0, &data, &stride);
        SpectreStatus s = spectre_page_status(p);
        spectre_render_context_free(rc);
        spectre_page_free(p);
        if (s != SPECTRE_STATUS_SUCCESS || !data || stride < (u.x1 - u.x0) * 4) {
            free(data);
            fz_throw(ctx, FZ_ERROR_LIBRARY, "PostScript: %s", s ? spectre_status_to_string(s) : "nothing drawn");
        }
        for (int Y = a.y0; Y < a.y1; Y++)
            for (int X = a.x0; X < a.x1; X++) {
                int x = q->rotate == 90 ? Y : q->rotate == 180 ? uw - 1 - X : q->rotate == 270 ? uw - 1 - Y : X;
                int y = q->rotate == 90 ? uh - 1 - X : q->rotate == 180 ? uh - 1 - Y : q->rotate == 270 ? X : Y;
                const uint32_t *row = (const uint32_t *)(data + (size_t)(y - u.y0) * (size_t)stride);
                px[(size_t)(Y - a.y0) * r->w + (X - a.x0)] = row[x - u.x0] & 0xFFFFFF;
            }
        free(data);
    } else {
        /* Page to pixels: scaled, turned clockwise, its top left at (0, 0). */
        fz_matrix scale = fz_scale(q->zoom, q->zoom), rotate = fz_rotate((float)q->rotate);
        fz_rect bounds = fz_transform_rect(fz_transform_rect(fz_make_rect(0, 0, pw, ph), scale), rotate);
        fz_matrix m = fz_concat(fz_concat(fz_translate(-page_box.x0, -page_box.y0), scale), rotate);
        m = fz_concat(m, fz_translate(-bounds.x0, -bounds.y0));
        unsigned char *bgra = o->map;
        fz_pixmap *pix = fz_new_pixmap_with_bbox_and_data(ctx, fz_device_bgr(ctx), a, NULL, 1, bgra);
        fz_device *dev = NULL;
        fz_var(dev);
        fz_try(ctx) {
            fz_clear_pixmap_with_value(ctx, pix, 0xFF);
            if (q->paper & VIEW_PAPER) {
                /* Okular's paper colour: the page drawn on it (poppler's setPaperColor). */
                for (size_t i = 0; i + 3 < o->size; i += 4) {
                    bgra[i] = (unsigned char)q->paper; bgra[i + 1] = (unsigned char)(q->paper >> 8); bgra[i + 2] = (unsigned char)(q->paper >> 16);
                }
            }
            dev = fz_new_draw_device(ctx, fz_identity, pix);
            fz_run_page(ctx, page, dev, m, &cookie);
            fz_close_device(ctx, dev);
        }
        fz_always(ctx) { fz_drop_device(ctx, dev); fz_drop_pixmap(ctx, pix); }
        fz_catch(ctx) fz_rethrow(ctx);
        if (cookie.abort) { fail(r, ECANCELED, "Cancelled"); return; }
        /* BGRA bytes are 0xAARRGGBB words: clear the A. */
        for (size_t i = 3; i < o->size; i += 4) bgra[i] = 0;
    }
}

/* Document-level operations shared across kinds: PAGE, BBOX, INFO, META,
 * EXPORT, EMBEDDED, SAVE, LAYOUT, MARK, FIND_MARK, RESOLVE. */
static void op_misc(const struct view_request *q, struct view_reply *r, struct out *o)
{
    switch (q->op) {
    case VIEW_INFO: {
        float pw, ph;
        o->buf = fz_new_buffer(ctx, 1024);
        put_info(o->buf, "Format", format);
        if (kind == MUPDF) {
            static const char *const keys[][2] = {
                { "Title", FZ_META_INFO_TITLE }, { "Author", FZ_META_INFO_AUTHOR }, { "Subject", FZ_META_INFO_SUBJECT },
                { "Keywords", FZ_META_INFO_KEYWORDS }, { "Creator", FZ_META_INFO_CREATOR }, { "Producer", FZ_META_INFO_PRODUCER },
                { "Created", FZ_META_INFO_CREATIONDATE }, { "Modified", FZ_META_INFO_MODIFICATIONDATE },
                { "Encryption", FZ_META_ENCRYPTION },
            };
            char v[1024], d[64];
            for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) {
                if (fz_lookup_metadata(ctx, doc, keys[i][1], v, sizeof v) <= 0 || !v[0]) continue;
                if (!strcmp(keys[i][0], "Created") || !strcmp(keys[i][0], "Modified")) {
                    format_pdf_date(d, sizeof d, v);
                    put_info(o->buf, keys[i][0], d);
                } else put_info(o->buf, keys[i][0], v);
            }
            if (fz_lookup_metadata(ctx, doc, FZ_META_FORMAT, v, sizeof v) > 0 && strcmp(v, format)) put_info(o->buf, "Version", v);
        } else if (kind == DJVU) {
            static const char *const keys[][2] = {
                { "title", "Title" }, { "author", "Author" }, { "subject", "Subject" }, { "keywords", "Keywords" },
                { "creator", "Creator" }, { "producer", "Producer" }, { "creationdate", "Created" }, { "moddate", "Modified" },
            };
            miniexp_t anno;
            while ((anno = ddjvu_document_get_anno(djvu_doc, 1)) == miniexp_dummy) djvu_messages(1);
            miniexp_t *names = ddjvu_anno_get_metadata_keys(anno);
            for (size_t k = 0; k < sizeof keys / sizeof *keys; k++)
                for (int i = 0; names && names[i]; i++)
                    if (!strcasecmp(miniexp_to_name(names[i]), keys[k][0])) put_info(o->buf, keys[k][1], ddjvu_anno_get_metadata(anno, names[i]));
            free(names);
            ddjvu_miniexp_release(djvu_doc, anno);
            fz_append_printf(ctx, o->buf, "Resolution\t%d dpi\n", djvu_info(0).dpi);
        } else if (kind == PS) {
            put_info(o->buf, "Title", spectre_document_get_title(ps));
            put_info(o->buf, "Author", spectre_document_get_for(ps));
            put_info(o->buf, "Creator", spectre_document_get_creator(ps));
            put_info(o->buf, "Created", spectre_document_get_creation_date(ps));
            put_info(o->buf, "Document type", spectre_document_get_format(ps));
            if (spectre_document_get_language_level(ps) > 0)
                fz_append_printf(ctx, o->buf, "Language level\t%d\n", spectre_document_get_language_level(ps));
        }
        fz_append_printf(ctx, o->buf, "Pages\t%d\n", npages);
        page_size(0, &pw, &ph, 0);
        fz_append_printf(ctx, o->buf, "Page size\t%.0f x %.0f points (%.0f x %.0f mm)\n", pw, ph, pw * 25.4f / 72, ph * 25.4f / 72);
        pdf_document *pdf = kind == MUPDF ? pdf_specifics(ctx, doc) : NULL;
        if (pdf) {
            struct seen s = { 0 };
            fz_var(s);
            fz_try(ctx) {
                for (int i = 0; i < npages; i++) {
                    pdf_obj *p = pdf_lookup_page_obj(ctx, pdf, i);
                    pdf_obj *res = pdf_dict_get_inheritable(ctx, p, PDF_NAME(Resources));
                    if (!seen_before(&s, res)) scan_resources(o->buf, res, &s, 0);
                }
            }
            fz_always(ctx) fz_free(ctx, s.num);
            fz_catch(ctx) fz_rethrow(ctx);
        }
        r->count = 0;
        break;
    }
    case VIEW_META: {
        if (kind != MUPDF || (!comic && strcmp(format, "Image") && strcmp(format, "TIFF"))) { fail(r, ENOTSUP, "%s is not an image", format); break; }
        struct page_info info;
        const char *name = comic ? comic->names[q->page] : open_path;
        char v[256];
        image_info(comic, q->page, open_path, comic || data_fd < 0, &info);
        int w = info.w, h = info.h;
        exif_time(v, sizeof v, info.mtime);
        char *dates[] = { v, info.x.date, info.x.date_file };
        for (size_t i = 0; i < sizeof dates / sizeof *dates; i++) {
            char *d = dates[i];
            if (strlen(d) >= 10 && d[4] == ':' && d[7] == ':') d[4] = d[7] = '-';
        }
        o->buf = fz_new_buffer(ctx, 512);
        put_info(o->buf, "Name", basename(name));
        if (info.size >= 0) fz_append_printf(ctx, o->buf, "File Size\t%lld\n", (long long)info.size);
        put_info(o->buf, "Date Modified", v);
        if (!w) {
            fz_try(ctx) {
                load_page(q->page);
                w = (int)lroundf((page_box.x1 - page_box.x0) * 96 / 72);
                h = (int)lroundf((page_box.y1 - page_box.y0) * 96 / 72);
            }
            fz_catch(ctx) fz_report_error(ctx);
        }
        if (comic && page && page_no == q->page && ((comic_page *)page)->image) {
            fz_image *image = ((comic_page *)page)->image;
            uint8_t turn = fz_image_orientation(ctx, image);
            w = turn > 4 ? image->h : image->w; h = turn > 4 ? image->w : image->h;
        }
        if (w > 0 && h > 0) fz_append_printf(ctx, o->buf, "Image Size\t%dx%d\n", w, h);
        put_info(o->buf, "Exif.Photo.DateTimeOriginal", info.x.date);
        put_info(o->buf, "Exif.Image.DateTime", info.x.date_file);
        put_info(o->buf, "Exif.Image.Make", info.x.make);
        put_info(o->buf, "Exif.Image.Model", info.x.model);
        if (info.x.exposure > 0) {
            if (info.x.exposure < 1) snprintf(v, sizeof v, "1/%.0f s", 1 / info.x.exposure);
            else snprintf(v, sizeof v, "%.1f s", info.x.exposure);
            put_info(o->buf, "Exif.Photo.ExposureTime", v);
        }
        if (info.x.fnumber > 0) { snprintf(v, sizeof v, "F%.1f", info.x.fnumber); put_info(o->buf, "Exif.Photo.FNumber", v); }
        if (info.x.iso > 0) fz_append_printf(ctx, o->buf, "Exif.Photo.ISOSpeedRatings\t%d\n", info.x.iso);
        if (info.x.focal > 0) fz_append_printf(ctx, o->buf, "Exif.Photo.FocalLength\t%.1f mm\n", info.x.focal);
        if (info.x.flash >= 0) fz_append_printf(ctx, o->buf, "Exif.Photo.Flash\t%d\n", info.x.flash);
        break;
    }
    case VIEW_PAGE:
        r->page = q->page;
        page_size(q->page, &r->pw, &r->ph, 0);
        if (kind == DJVU) {
            djvu_text(q->page);
            if (dtext.count) r->flags |= VIEW_HAS_TEXT;
        } else if (kind == MUPDF && has_text) {
            fz_stext_page *t = load_text(q->page);
            int found = 0;
            for (fz_stext_block *b = t->first_block; b && !found; b = b->next)
                if (b->type == FZ_STEXT_BLOCK_TEXT)
                    for (fz_stext_line *l = b->u.t.first_line; l && !found; l = l->next)
                        if (l->first_char) found = 1;
            if (found) r->flags |= VIEW_HAS_TEXT;
        }
        break;
    case VIEW_BBOX: {
        /* Raster content bounds, including images and vector marks, excluding white paint. */
        struct view_request a = { .op = VIEW_RENDER, .page = q->page, .zoom = isfinite(q->zoom) && q->zoom > 0 ? q->zoom : 1 };
        struct view_reply rep = { 0 };
        struct out image = { .fd = -1 };
        fz_var(image);
        fz_try(ctx) {
            render_page(&a, &rep, &image);
            if (rep.status) fail(r, rep.status, "%s", rep.text);
            else {
                int x0 = rep.w, y0 = rep.h, x1 = 0, y1 = 0;
                const uint32_t *px = (const uint32_t *)image.map;
                for (int y = 0; y < rep.h; y++) for (int x = 0; x < rep.w; x++) {
                    /* Okular Utils::imageBoundingBox compares exact paper RGB; near-white marks are content. */
                    if ((px[(size_t)y * rep.w + x] & 0xFFFFFF) == 0xFFFFFF) continue;
                    if (x < x0) x0 = x;
                    if (y < y0) y0 = y;
                    if (x + 1 > x1) x1 = x + 1;
                    if (y + 1 > y1) y1 = y + 1;
                }
                if (x1 > x0 && y1 > y0) {
                    struct view_rect b = { x0 / (float)rep.w, y0 / (float)rep.h, (x1 - 1) / (float)rep.w, (y1 - 1) / (float)rep.h, 0 };
                    o->buf = fz_new_buffer(ctx, sizeof b);
                    fz_append_data(ctx, o->buf, &b, sizeof b);
                    r->count = 1;
                }
            }
        }
        fz_always(ctx) {
            if (image.map) munmap(image.map, image.size);
            if (image.fd >= 0) close(image.fd);
            fz_drop_buffer(ctx, image.buf);
        }
        fz_catch(ctx) fz_rethrow(ctx);
        break;
    }
    case VIEW_EXPORT:
        o->buf = fz_new_buffer(ctx, 4096);
        for (int i = 0; i < npages; i++) {
            if (i > 0) fz_append_byte(ctx, o->buf, '\f');
            if (kind == DJVU) {
                djvu_text(i);
                djvu_join(o->buf, 0, dtext.count - 1);
                if (dtext.count) fz_append_byte(ctx, o->buf, '\n');
            } else if (kind == MUPDF && has_text) {
                fz_buffer *b = fz_new_buffer_from_stext_page(ctx, load_text(i));
                unsigned char *s;
                size_t n = fz_buffer_storage(ctx, b, &s);
                fz_try(ctx) fz_append_data(ctx, o->buf, s, n);
                fz_always(ctx) fz_drop_buffer(ctx, b);
                fz_catch(ctx) fz_rethrow(ctx);
            }
        }
        break;
    case VIEW_EMBEDDED:
        o->buf = fz_new_buffer(ctx, 256);
        embedded(-1, &r->count, o->buf);
        break;
    case VIEW_SAVE: {
        int count;
        pdf_obj *fs = embedded(q->page, &count, NULL);
        if (!fs) { fail(r, ENOENT, "No embedded file %d", q->page); break; }
        fz_buffer *c = NULL;
        fz_var(c);
        fz_try(ctx) {
            c = pdf_load_embedded_file_contents(ctx, fs);
            unsigned char *data;
            size_t n = fz_buffer_storage(ctx, c, &data);
            int fd = open(q->text, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0666);
            if (fd < 0) throw_errno(errno, q->text);
            if (base_write_all(fd, data, n, 0) < 0) {
                int err = errno;
                close(fd);
                throw_errno(err, q->text);
            }
            if (close(fd) < 0) throw_errno(errno, q->text);
            r->size = 0;
        }
        fz_always(ctx) { fz_drop_buffer(ctx, c); pdf_drop_obj(ctx, fs); }
        fz_catch(ctx) fz_rethrow(ctx);
        break;
    }
    case VIEW_LAYOUT: {
        if (kind != MUPDF || !fz_is_document_reflowable(ctx, doc)) { fail(r, EINVAL, "This document is not reflowable"); break; }
        if (!(q->ax > 0 && q->ay > 0 && q->bx > 0) || !isfinite(q->ax) || !isfinite(q->ay) || !isfinite(q->bx)) { fail(r, EINVAL, "Bad layout"); break; }
        int n = q->page < 0 ? 0 : q->page >= npages ? npages - 1 : q->page;
        fz_bookmark mark = fz_make_bookmark(ctx, doc, fz_location_from_page_number(ctx, doc, n));
        drop_page();
        fz_layout_document(ctx, doc, q->ax, q->ay, q->bx);
        npages = fz_count_pages(ctx, doc);
        open_w = q->ax; open_h = q->ay; open_em = q->bx;
        r->pages = npages;
        r->page = fz_page_number_from_location(ctx, doc, fz_lookup_bookmark(ctx, doc, mark));
        if (r->page < 0 || r->page >= npages) r->page = 0;
        break;
    }
    case VIEW_MARK:
    case VIEW_FIND_MARK: {
        if (kind != MUPDF || !fz_is_document_reflowable(ctx, doc)) { fail(r, EINVAL, "This document is not reflowable"); break; }
        if (q->op == VIEW_MARK) {
            fz_bookmark mark = fz_make_bookmark(ctx, doc, fz_location_from_page_number(ctx, doc, q->page));
            snprintf(r->text, sizeof r->text, "%lld", (long long)mark);
            r->page = q->page;
            break;
        }
        char *end;
        errno = 0;
        long long mark = strtoll(q->text, &end, 10);
        if (errno || end == q->text || *end) { fail(r, EINVAL, "Bad bookmark"); break; }
        r->page = fz_page_number_from_location(ctx, doc, fz_lookup_bookmark(ctx, doc, (fz_bookmark)mark));
        if (r->page < 0 || r->page >= npages) fail(r, ENOENT, "The bookmark is not in the document");
        break;
    }
    case VIEW_RESOLVE:
        r->page = -1; r->x = r->y = -1;
        if (kind == MUPDF) r->page = resolve(q->text, NULL, &r->x, &r->y);
        else if (kind == DJVU) { r->page = djvu_target(q->text, 0); r->x = r->y = 0; }
        if (r->page < 0) r->x = r->y = -1;
        break;
    }
}

/* Requests after OPEN and AUTH: the handler and its page, text and
 * cancellation requirements. Backend differences stay in the handler. */
typedef void handler(const struct view_request *q, struct view_reply *r, struct out *o);
static const struct op {
    handler *fn;
    unsigned char page, text, cancel;
} ops[] = {
    [VIEW_PAGE] = { op_misc, 1, 0, 0 },
    [VIEW_RENDER] = { render_page, 1, 0, 1 },
    [VIEW_BBOX] = { op_misc, 1, 0, 1 },
    [VIEW_SEARCH] = { query_page, 1, 1, 1 },
    [VIEW_SELECT] = { query_page, 1, 1, 0 },
    [VIEW_WORDS] = { query_page, 1, 1, 0 },
    [VIEW_LINKS] = { query_page, 1, 0, 0 },
    [VIEW_OUTLINE] = { query_page, 0, 0, 0 },
    [VIEW_MARK] = { op_misc, 1, 0, 0 },
    [VIEW_FIND_MARK] = { op_misc, 0, 0, 0 },
    [VIEW_INFO] = { op_misc, 0, 0, 0 },
    [VIEW_META] = { op_misc, 1, 0, 0 },
    [VIEW_EXPORT] = { op_misc, 0, 1, 0 },
    [VIEW_EMBEDDED] = { op_misc, 0, 0, 0 },
    [VIEW_SAVE] = { op_misc, 0, 0, 0 },
    [VIEW_LAYOUT] = { op_misc, 0, 0, 0 },
    [VIEW_RESOLVE] = { op_misc, 0, 0, 0 },
};

static const uint16_t pdf_page_mask =
    (1u << (VIEW_PDF_ANNOTS - VIEW_PDF_STATUS)) | (1u << (VIEW_PDF_CREATE - VIEW_PDF_STATUS)) |
    (1u << (VIEW_PDF_UPDATE - VIEW_PDF_STATUS)) | (1u << (VIEW_PDF_MOVE - VIEW_PDF_STATUS)) |
    (1u << (VIEW_PDF_DELETE - VIEW_PDF_STATUS)) | (1u << (VIEW_PDF_FIELDS - VIEW_PDF_STATUS)) |
    (1u << (VIEW_PDF_SET - VIEW_PDF_STATUS));

int main(int argc, char **argv)
{
    /* The desktop entry's MimeType line (make.sh writes it from this). */
    if (argc == 2 && !strcmp(argv[1], "--mimetypes")) { puts(VIEW_MIMETYPES); return 0; }
    /* Fail closed: never parse documents as root, with privileges to gain, or with a network to reach. */
    if (getuid() == 0 || geteuid() == 0) { say("refusing to run as root"); return 1; }
    if (prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1) { say("refusing to run without no_new_privs"); return 1; }
    struct if_nameindex *ifs = if_nameindex();
    if (!ifs) { say("refusing to run: cannot list network interfaces: %s", strerror(errno)); return 1; }
    int net_ok = 1;
    for (struct if_nameindex *i = ifs; i->if_index; i++)
        if (strcmp(i->if_name, "lo") != 0) { say("refusing to run with network interface %s", i->if_name); net_ok = 0; }
    if_freenameindex(ifs);
    if (!net_ok) return 1;

    struct sigaction sa = { .sa_handler = on_usr1, .sa_flags = SA_RESTART };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);
    sigset_t usr1;
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    sigprocmask(SIG_UNBLOCK, &usr1, NULL);
    signal(SIGPIPE, SIG_IGN);

    ctx = fz_new_context(NULL, NULL, FZ_STORE_DEFAULT);
    if (!ctx) { say("cannot start MuPDF"); return 1; }
    fz_register_document_handlers(ctx);

    static struct view_request q;
    static struct view_reply r;
    for (;;) {
        ssize_t n = base_packet_recv(VIEW_RENDER_FD, &q, sizeof q, NULL, 0, NULL, 0);
        if (n == 0) break;
        if (n != (ssize_t)sizeof q) {
            say(n < 0 ? "cannot read requests: %s" : "a garbled request%s", n < 0 ? strerror(errno) : "");
            break;
        }
        q.text[VIEW_TEXT - 1] = '\0';
        memset(&r, 0, sizeof r);
        r.op = q.op; r.serial = q.serial;
        struct out o = { NULL, -1, NULL, 0 };
        fz_var(o);
        sys_errno = 0;
        if (q.op == VIEW_OPEN) open_empty = 0;
        fz_try(ctx) {
            if (q.op == VIEW_OPEN) op_open(&q, &r, &o);
            else if (q.op == VIEW_AUTH) {
                if (kind == NONE) fail(&r, EINVAL, "No document");
                else if (locked && !fz_authenticate_password(ctx, doc, q.text)) {
                    r.flags |= VIEW_NEEDS_PASSWORD;
                    fail(&r, EACCES, "Wrong password");
                } else {
                    locked = 0;
                    finish_open(&r);
                }
            } else if (kind == NONE) fail(&r, EINVAL, "No document");
            else if (locked) { r.flags |= VIEW_NEEDS_PASSWORD; fail(&r, EACCES, "This document needs a password"); }
            else {
                struct op op = { 0 };
                if (q.op >= VIEW_PDF_STATUS && q.op <= VIEW_PDF_WRITE)
                    op = (struct op){ .fn = vp_request, .page = (pdf_page_mask >> (q.op - VIEW_PDF_STATUS)) & 1u };
                else if (q.op < sizeof ops / sizeof *ops) op = ops[q.op];
                if (!op.fn) fail(&r, EINVAL, "Unknown request %u", q.op);
                else if (op.page && (q.page < 0 || q.page >= npages)) fail(&r, EINVAL, "No page %d", q.page);
                else if (op.text && !has_text) fail(&r, ENOTSUP, "%s has no text", format);
                else {
                    if (op.cancel) memset(&cookie, 0, sizeof cookie);
                    op.fn(&q, &r, &o);
                }
            }
        }
        fz_catch(ctx) {
            int code = fz_caught(ctx);
            int st = code == FZ_ERROR_ABORT ? ECANCELED : code == FZ_ERROR_SYSTEM ? (sys_errno ? sys_errno : EIO) :
                     code == FZ_ERROR_LIMIT ? EFBIG : code == FZ_ERROR_UNSUPPORTED ? ENOTSUP : EINVAL;
            fail(&r, st, "%s", fz_caught_message(ctx));
            if (code != FZ_ERROR_ABORT) fz_report_error(ctx);
            else fz_ignore_error(ctx);
        }
        if (q.op == VIEW_OPEN && r.status && open_empty) r.flags |= VIEW_EMPTY_GALLERY;
        if (r.status && (q.op == VIEW_OPEN || q.op == VIEW_AUTH) && !locked) close_document();
        if (r.status && q.op == VIEW_LAYOUT) drop_page();

        /* Package any bulk result into a sealed memfd for the reply. */
        int fd = -1;
        if (o.map) munmap(o.map, o.size);
        if (!r.status && o.fd >= 0) {
            if (fcntl(o.fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL) == 0) {
                fd = o.fd; r.size = o.size; o.fd = -1;
            } else fail(&r, errno, "Cannot seal the pixels: %s", strerror(errno));
        } else if (!r.status && o.buf) {
            unsigned char *data;
            size_t bn = fz_buffer_storage(ctx, o.buf, &data);
            if (bn && (fd = base_memfd_sealed("view-render", bn, data)) < 0)
                fail(&r, errno, "Cannot pass the result: %s", strerror(errno));
            else r.size = bn;
        }
        if (o.fd >= 0) close(o.fd);
        fz_drop_buffer(ctx, o.buf);
        if (r.status) r.size = r.count = 0;
        int sent = base_packet_send(VIEW_RENDER_FD, &r, sizeof r, &fd, fd >= 0, 0);
        if (fd >= 0) close(fd);
        if (sent < 0) break;
    }
    close_document();
    fz_drop_context(ctx);
    return 0;
}
