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
#include <dlfcn.h>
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
#include <stddef.h>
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
enum {
    ARCHIVE_ENTRIES = 32768, ARCHIVE_NAMES = 16 << 20,
    COMIC_ENTRY_MAX = 64 << 20, COMIC_TOTAL_MAX = 256 << 20,
    BOOK_ENTRY_MAX = 32 << 20, BOOK_TABLES_MAX = 64 << 20, BOOK_OUTPUT_MAX = 64 << 20,
    BOOK_WORK_MAX = 256 << 20, BOOK_LIVE_MAX = 256 << 20
};
#ifdef VIEW_TEST_PAPER_LSAN
/* The VM's libpaper may lack the lifecycle fix shipped in the product. */
const char *__lsan_default_suppressions(void) { return "leak:^paperinit$\n"; }
#endif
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
    errno = err;
    fz_throw(ctx, FZ_ERROR_SYSTEM, "%s: %s", what, strerror(err));
}

/* Account for the actual capacity before growing, not just the payload. */
static void append_bounded(fz_context *c, fz_buffer *b, size_t limit, const void *data, size_t n)
{
    if (b->len > limit || n > limit - b->len) fz_throw(c, FZ_ERROR_LIMIT, "Decoded data exceeds %u bytes", (unsigned)limit);
    size_t need = b->len + n;
    if (need > b->cap) {
        size_t cap = b->cap + b->cap / 2;
        fz_resize_buffer(c, b, cap < need ? need : cap > limit ? limit : cap);
    }
    if (n) memcpy(b->data + b->len, data, n);
    b->len = need;
}

/* Exactly one source and one sink. Archive entries are decompressed in
 * chunks; zip sizes and other untrusted size hints never size allocations. */
static void unpack(fz_context *c, fz_stream *stream, struct archive *archive, size_t limit, fz_buffer *buffer, int fd)
{
    unsigned char chunk[32768];
    size_t total = 0;
    for (;;) {
        size_t want = limit - total < sizeof chunk ? limit - total + 1 : sizeof chunk;
        ssize_t n = stream ? (ssize_t)fz_read(c, stream, chunk, want) : archive_read_data(archive, chunk, want);
        if (n < 0 || (stream && stream->error))
            fz_throw(c, FZ_ERROR_FORMAT, "Cannot read compressed data: %s", stream ? "stream error" : archive_error_string(archive));
        if (!n) break;
        if ((size_t)n > limit - total) fz_throw(c, FZ_ERROR_LIMIT, "Decoded data exceeds %u bytes", (unsigned)limit);
        if (buffer) append_bounded(c, buffer, limit, chunk, (size_t)n);
        else if (base_write_all(fd, chunk, (size_t)n, 0) < 0) throw_errno(errno, "write decoded data");
        total += (size_t)n;
    }
}

/* Takes ownership of the stream, even on failure. */
static fz_buffer *read_bounded(fz_context *c, fz_stream *stream, size_t limit)
{
    if (!stream) return NULL;
    fz_buffer *b = NULL;
    fz_var(b);
    fz_try(c) {
        if (limit < 16) fz_throw(c, FZ_ERROR_LIMIT, "Decode capacity exhausted");
        b = fz_new_buffer(c, 16);
        unpack(c, stream, NULL, limit, b, -1);
    }
    fz_always(c) fz_drop_stream(c, stream);
    fz_catch(c) { fz_drop_buffer(c, b); fz_rethrow(c); }
    return b;
}

/* Decoding work belongs to one request (or one rollback attempt). A
 * separate accounting reference tracks archive buffers MuPDF actually keeps,
 * including image input that is not billed to its HTML store's DOM size. */
static struct {
    fz_buffer **items;
    size_t work_left, live;
    int count, cap, exhausted;
} book_budget;

static void book_prune(int all)
{
    for (int i = 0; i < book_budget.count;) {
        fz_buffer *b = book_budget.items[i];
        if (!all && b->refs > 1) { ++i; continue; }
        fz_drop_buffer(ctx, b);
        book_budget.items[i] = book_budget.items[--book_budget.count];
    }
    book_budget.live = 0;
    for (int i = 0; i < book_budget.count; i++) book_budget.live += book_budget.items[i]->cap;
    if (all) { free(book_budget.items); book_budget.items = NULL; book_budget.cap = 0; }
}

static size_t book_room(size_t temporary)
{
    size_t wish = book_budget.work_left < BOOK_ENTRY_MAX ? book_budget.work_left : BOOK_ENTRY_MAX;
    if (wish + temporary > BOOK_LIVE_MAX - book_budget.live || book_budget.count == ARCHIVE_ENTRIES) {
        book_prune(0);
        if (wish + temporary > BOOK_LIVE_MAX - book_budget.live || book_budget.count == ARCHIVE_ENTRIES) {
            fz_empty_store(ctx); /* release evictable chapters before refusing their replacement */
            book_prune(0);
        }
    }
    size_t room = BOOK_LIVE_MAX - book_budget.live;
    size_t limit = temporary >= room ? 0 : room - temporary;
    return limit < wish ? limit : wish;
}

static void book_keep(fz_buffer *b)
{
    if (!b) return;
    if (book_budget.count == ARCHIVE_ENTRIES || b->cap > BOOK_LIVE_MAX - book_budget.live)
        fz_throw(ctx, FZ_ERROR_LIMIT, "Book resources exceed the decoding limit");
    if (!base_grow(&book_budget.items, &book_budget.cap, (size_t)book_budget.count + 1, sizeof *book_budget.items))
        throw_errno(errno, "track book resources");
    book_budget.items[book_budget.count++] = fz_keep_buffer(ctx, b);
    book_budget.live += b->cap;
}

/* HTML can catch a resource failure as a missing image. Report it at the
 * request boundary and prevent a partial chapter from serving later requests. */
static void book_check(void)
{
    if (book_budget.exhausted) fz_throw(ctx, FZ_ERROR_LIMIT, "Book resources exceed the decoding limit");
}

static void book_reset(void)
{
    book_budget.work_left = BOOK_WORK_MAX;
    if (!book_budget.exhausted) return;
    book_budget.exhausted = 0;
    if (doc) {
        doc->did_style = FZ_STYLE_NEEDS_UPDATE;
        doc->did_layout = FZ_LAYOUT_NEEDS_UPDATE;
    }
    fz_empty_store(ctx);
    book_prune(0);
}

typedef struct { fz_archive super; fz_archive *source; } book_archive;

static fz_buffer *book_read(fz_context *c, fz_archive *a, const char *name)
{
    book_archive *book = (book_archive *)a;
    fz_buffer *b = NULL;
    fz_var(b);
    fz_try(c) {
        size_t limit = book_room(0);
        b = read_bounded(c, fz_try_open_archive_entry(c, book->source, name), limit ? limit - 1 : 0);
        if (b) {
            if (b->len == b->cap) fz_resize_buffer(c, b, b->len + 1);
            book_budget.work_left -= b->len;
            book_keep(b);
        }
    }
    fz_catch(c) {
        if (fz_caught(c) == FZ_ERROR_LIMIT) book_budget.exhausted = 1;
        fz_drop_buffer(c, b);
        fz_rethrow(c);
    }
    return b;
}

static int book_has(fz_context *c, fz_archive *a, const char *name)
{
    return fz_has_archive_entry(c, ((book_archive *)a)->source, name);
}

static void book_drop(fz_context *c, fz_archive *a)
{
    fz_drop_archive(c, ((book_archive *)a)->source);
}

static void on_usr1(int sig) { (void)sig; cookie.abort = 1; }

/* src into dst of size bytes, NUL ended and cut between UTF-8 characters;
 * flat: tabs and line endings made spaces. 1 if it was cut. */
static int vp_copy_text(char *dst, size_t size, const char *src, int flat)
{
    size_t n = src ? strlen(src) : 0, k = n < size - 1 ? n : size - 1;
    if (k < n) while (k > 0 && ((unsigned char)src[k] & 0xC0) == 0x80) k--;
    base_copy_z(dst, k + 1, src);
    if (flat) for (size_t i = 0; i < k; i++) if (dst[i] == '\t' || dst[i] == '\n' || dst[i] == '\r') dst[i] = ' ';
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
    vp_copy_text(field, n + 1, field, 1);
    data[end - 1] = '\n';
}

static const char *extension(const char *name)
{
    const char *slash = strrchr(name, '/'), *dot = strrchr(name, '.');
    return dot && (!slash || dot > slash) ? dot + 1 : "";
}

static int ext_is(const char *e, const char *list)
{
    size_t elen = strlen(e);
    for (const char *s = list; *s;) {
        size_t n = strcspn(s, " ");
        if (n == elen && !strncasecmp(s, e, n)) return 1;
        s += n + (s[n] == ' ');
    }
    return 0;
}

/* The 16- and 32-bit numbers at p, little endian when le, else big endian
 * (UTF-16, TIFF/EXIF, image boxes and CHM tables). */
static uint32_t uget(const unsigned char *p, int n, int le)
{
    uint32_t v = 0;
    for (int i = 0; i < n; i++) v |= (uint32_t)p[le ? i : n - 1 - i] << (8 * i);
    return v;
}

static void put_rune(fz_buffer *out, size_t limit, unsigned rune)
{
    char bytes[4];
    int n = base_utf8_encode(rune, bytes);
    append_bounded(ctx, out, limit, bytes, (size_t)n);
}

/* Plain text uses the shared decoder. Its permissive recovery is specific
 * to viewing: preserve a UTF-8 BOM's bytes and replace broken UTF-16 units.
 * CHM can declare any encoding and falls back to its language's code page. */
static void put_text(fz_buffer *out, const unsigned char *s, size_t n, const char *enc, const char *cp, size_t limit)
{
    size_t at = out->len, len;
    char *decoded;
    unsigned bom = n >= 2 && enc ? uget(s, 2, 0) : 0;
    if (!cp) {
        if (n >= 3 && !memcmp(s, "\xEF\xBB\xBF", 3)) { append_bounded(ctx, out, limit, s + 3, n - 3); return; }
        if (base_decode_text(s, n, &decoded, &len, NULL, NULL) == 0) {
            fz_try(ctx) append_bounded(ctx, out, limit, decoded, len);
            fz_always(ctx) free(decoded);
            fz_catch(ctx) fz_rethrow(ctx);
            return;
        }
        if (errno != EILSEQ) throw_errno(errno, "decode text");
    }
    if (bom == 0xFFFE || bom == 0xFEFF) {
        int le = bom == 0xFFFE;
        size_t i = 2;
        for (; n - i >= 2; i += 2) {
            unsigned u = uget(s + i, 2, le), v = n - i >= 4 ? uget(s + i + 2, 2, le) : 0;
            if (u >= 0xD800 && u <= 0xDBFF && v >= 0xDC00 && v <= 0xDFFF) {
                u = 0x10000 + (((u - 0xD800) << 10) | (v - 0xDC00)); i += 2;
            } else if (u >= 0xD800 && u <= 0xDFFF) {
                if (cp) break;
                u = 0xFFFD;
            }
            put_rune(out, limit, u);
        }
        if (i == n) return;
        if (!cp) { put_rune(out, limit, 0xFFFD); return; }
        out->len = at;
        enc = NULL;
    } else if (bom == 0xEFBB && n >= 3 && s[2] == 0xBF) enc = "UTF-8";
    const char *tries[] = { enc && *enc ? enc : NULL, cp };
    for (int t = 0; t < 2 && cp; t++) {
        if (t == 1 && base_utf8_valid(s, n)) { append_bounded(ctx, out, limit, s, n); return; }
        if (!tries[t]) continue;
        iconv_t cd = iconv_open("UTF-8", tries[t]);
        if (cd == (iconv_t)-1) continue;
        size_t left = n;
        fz_var(left);
        fz_try(ctx) {
            char chunk[16384], *src = (char *)s;
            while (left > 0) {
                char *dst = chunk;
                size_t room = sizeof chunk, r = iconv(cd, &src, &left, &dst, &room);
                if (r == (size_t)-1 && errno != E2BIG) { out->len = at; break; }
                append_bounded(ctx, out, limit, chunk, sizeof chunk - room);
            }
        }
        fz_always(ctx) iconv_close(cd);
        fz_catch(ctx) fz_rethrow(ctx);
        if (!left) return;
    }
    for (size_t i = 0; i < n; i++) put_rune(out, limit, s[i]);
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

static void check_image_dims(fz_context *c, int64_t w, int64_t h, const char *what)
{
    if (w <= 0 || h <= 0 || (uint64_t)w > VIEW_MAX_PIXELS / (uint64_t)h)
        fz_throw(c, FZ_ERROR_LIMIT, "%s exceeds %u pixels", what, VIEW_MAX_PIXELS);
}

/* Decode the first/primary image as Okular's Qt plugins do, then give MuPDF
 * a PAM. Keep borrowed pixels alive until the rows have been copied. */
static fz_buffer *convert_pam(const unsigned char *data, size_t n, const char *name)
{
    static const char *const tuple[] = { NULL, "GRAYSCALE", NULL, "RGB", "RGB_ALPHA" };
    enum image_type type = image_type(data, n, name);
    fz_buffer *b = NULL;
    libraw_data_t *lr = NULL; libraw_processed_image_t *raw = NULL;
    WebPAnimDecoder *webp = NULL; uint8_t *rgba = NULL;
    struct heif_context *hc = NULL; struct heif_image_handle *handle = NULL; struct heif_image *heif = NULL;
    JxlDecoder *jxl = NULL; unsigned char *owned = NULL;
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
            if (e == LIBRAW_SUCCESS) check_image_dims(ctx, lr->sizes.width, lr->sizes.height, "RAW image");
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
            check_image_dims(ctx, f.width, f.height, "WebP image");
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
                if (!webp || !WebPAnimDecoderGetInfo(webp, &info))
                    fz_throw(ctx, FZ_ERROR_FORMAT, "broken animated WebP image");
                check_image_dims(ctx, info.canvas_width, info.canvas_height, "animated WebP image");
                if (!WebPAnimDecoderGetNext(webp, &frame, &ts))
                    fz_throw(ctx, FZ_ERROR_FORMAT, "broken animated WebP image");
                px = frame; w = (int)info.canvas_width; h = (int)info.canvas_height;
            }
        } else if (type == IMAGE_HEIF) {
            struct heif_error e = heif_open_primary(data, n, &hc, &handle);
            if (!e.code) {
                check_image_dims(ctx, heif_image_handle_get_width(handle), heif_image_handle_get_height(handle), "HEIF/AVIF image");
                e = heif_decode_image(handle, &heif, heif_colorspace_RGB, heif_chroma_interleaved_RGBA, NULL);
            }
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
                JxlDecoderSetInput(jxl, data, n) != JXL_DEC_SUCCESS)
                fz_throw(ctx, FZ_ERROR_LIBRARY, "cannot start the JPEG XL decoder");
            JxlDecoderCloseInput(jxl);
            while (!done) {
                JxlDecoderStatus s = JxlDecoderProcessInput(jxl);
                if (s == JXL_DEC_BASIC_INFO && JxlDecoderGetBasicInfo(jxl, &info) == JXL_DEC_SUCCESS) {
                    /* Pixels come out oriented; the size is before that. */
                    check_image_dims(ctx, info.xsize, info.ysize, "JPEG XL image");
                    w = (int)(info.orientation > 4 ? info.ysize : info.xsize);
                    h = (int)(info.orientation > 4 ? info.xsize : info.ysize);
                } else if (s == JXL_DEC_NEED_IMAGE_OUT_BUFFER && !owned) {
                    if (JxlDecoderImageOutBufferSize(jxl, &fmt, &size) != JXL_DEC_SUCCESS || size != (size_t)w * (size_t)h * 4 ||
                        !(owned = malloc(size)) || JxlDecoderSetImageOutBuffer(jxl, &fmt, owned, size) != JXL_DEC_SUCCESS) break;
                } else if (s == JXL_DEC_FULL_IMAGE && owned) done = 1;
                else break;
            }
            if (!done) fz_throw(ctx, FZ_ERROR_FORMAT, "broken or too large JPEG XL image");
            px = owned;
        } else {
            const char *coder = magick_coder(data, n, name ? extension(name) : NULL);
            if (!coder) fz_throw(ctx, FZ_ERROR_UNSUPPORTED, "unknown image type");
            char why[256];
            px = owned = magick_rgba(data, n, coder, VIEW_MAX_PIXELS, &w, &h, why, sizeof why);
            if (!px) fz_throw(ctx, FZ_ERROR_FORMAT, "%s image: %s", coder, why);
        }
        check_image_dims(ctx, w, h, "image");
        size_t row = (size_t)w * (size_t)c;
        if (!stride) stride = row;
        b = fz_new_buffer(ctx, row * (size_t)h + 80);
        fz_append_printf(ctx, b, "P7\nWIDTH %d\nHEIGHT %d\nDEPTH %d\nMAXVAL 255\nTUPLTYPE %s\nENDHDR\n", w, h, c, tuple[c]);
        for (int y = 0; y < h; y++) fz_append_data(ctx, b, px + (size_t)y * stride, row);
    }
    fz_always(ctx) {
        if (raw) { libraw_dcraw_clear_mem(raw); } if (lr) { libraw_close(lr); }
        if (webp) { WebPAnimDecoderDelete(webp); } if (rgba) { WebPFree(rgba); }
        if (heif) { heif_image_release(heif); } if (handle) { heif_image_handle_release(handle); } if (hc) { heif_context_free(hc); }
        if (jxl) { JxlDecoderDestroy(jxl); } free(owned);
    }
    fz_catch(ctx) {
        fz_drop_buffer(ctx, b);
        if (type == IMAGE_HEIF) {
            char why[256];
            int code;
            base_copy_z(why, sizeof why, fz_convert_error(ctx, &code));
            fz_throw(ctx, code, "HEIF/AVIF image: %s", why);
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

/* The TIFF header and IFD at off (0: the main IFD), plus its Exif IFD. */
static void exif_tiff(const unsigned char *t, size_t n, struct exif *x, uint32_t off, int le)
{
    static const unsigned char sizes[] = { 0, 1, 1, 2, 4, 8, 1, 1, 2, 4, 8, 4, 8 };
    static const struct { unsigned tag, width; size_t offset; } fields[] = {
        { 0x010F, sizeof x->make, offsetof(struct exif, make) }, { 0x0110, sizeof x->model, offsetof(struct exif, model) },
        { 0x0132, sizeof x->date_file, offsetof(struct exif, date_file) }, { 0x9003, sizeof x->date, offsetof(struct exif, date) },
        { 0x9004, sizeof x->digitized, offsetof(struct exif, digitized) },
        { 0x829A, 8, offsetof(struct exif, exposure) }, { 0x829D, 8, offsetof(struct exif, fnumber) },
        { 0x920A, 8, offsetof(struct exif, focal) }, { 0x8827, 0, offsetof(struct exif, iso) },
        { 0x9209, 0, offsetof(struct exif, flash) },
    };
    int root = !off;
    if (root) {
        if (n >= 6 && !memcmp(t, "Exif\0\0", 6)) { t += 6; n -= 6; }
        if (n < 8 || ((le = !memcmp(t, "II", 2)) == 0 && memcmp(t, "MM", 2)) || uget(t + 2, 2, le) != 42) return;
        off = uget(t + 4, 4, le);
    }
    if (off < 8 || (uint64_t)off + 2 > n) return;
    unsigned count = uget(t + off, 2, le);
    for (unsigned i = 0; i < count && (uint64_t)off + 2 + 12 * (i + 1) <= n; i++) {
        const unsigned char *e = t + off + 2 + 12 * i;
        unsigned tag = uget(e, 2, le), type = uget(e + 2, 2, le);
        uint32_t cnt = uget(e + 4, 4, le), at = uget(e + 8, 4, le);
        uint64_t size = type < sizeof sizes ? (uint64_t)sizes[type] * cnt : 0;
        const unsigned char *d = size <= 4 ? e + 8 : at + size <= n ? t + at : NULL;
        if (!size || !d) continue;
        if (tag == 0x8769 && type == 4 && root && at >= 8) exif_tiff(t, n, x, at, le);
        for (size_t j = 0; j < sizeof fields / sizeof *fields; j++) {
            if (tag != fields[j].tag) continue;
            char *out = (char *)x + fields[j].offset;
            unsigned width = fields[j].width;
            if (width > 8 && type == 2 && !(tag == 0x9004 && root)) {
                if (tag == 0x9003 && root) out = x->date_image;
                size_t k = 0;
                for (; k < cnt && d[k] && k + 1 < width; k++) out[k] = d[k] < ' ' || d[k] == 0x7F ? ' ' : (char)d[k];
                while (k && out[k - 1] == ' ') k--;
                out[k] = '\0';
            } else if (width == 8) {
                uint32_t den = type == 5 ? uget(d + 4, 4, le) : 0;
                *(double *)out = den ? (double)uget(d, 4, le) / den : 0;
            } else if (!width && (type == 3 || type == 4)) {
                uint32_t v = uget(d, sizes[type], le);
                if (v || tag == 0x9209) *(int *)out = (int)v;
            }
            break;
        }
    }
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
    size_t names_size;
} comic_doc;

static comic_doc *comic;       /* the document, if it is one */
static int open_empty;         /* the last OPEN was a folder or archive without images */

typedef struct {
    fz_page super;
    fz_image *image;
} comic_page;

static void *fz_grow(fz_context *c, void *ptr, int *cap, int count, size_t elem)
{
    if (count < *cap) return ptr;
    int next = *cap ? (*cap > INT_MAX / 2 ? INT_MAX : *cap * 2) : 64;
    if (next <= count || (size_t)next > SIZE_MAX / elem) fz_throw(c, FZ_ERROR_LIMIT, "array too large");
    ptr = fz_realloc(c, ptr, (size_t)next * elem);
    *cap = next;
    return ptr;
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
    fz_image *image = ((comic_page *)page_)->image; /* a page comic_load returns has one */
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
        buf = read_bounded(c, fz_open_archive_entry(c, d->arch, d->names[number]), COMIC_ENTRY_MAX);
        unsigned char *s;
        size_t n = fz_buffer_storage(c, buf, &s);
        /* A camera RAW is LibRaw's, TIFF-based or not. */
        if (n >= 8 && !ext_is(extension(d->names[number]), VIEW_RAW_EXTS) && fz_recognize_image_format(c, s) != FZ_IMAGE_UNKNOWN) {
            p->image = fz_new_image_from_buffer(c, buf);
            check_image_dims(c, p->image->w, p->image->h, "Comic image");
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
        int code;
        base_copy_z(why, sizeof why, fz_convert_error(c, &code));
        fz_drop_page(c, &p->super);
        fz_throw(c, code, "Cannot decode %s: %s", d->names[number], why);
    }
    return &p->super;
}

/* Append the accepted images in the same way for directories and archives. */
static int comic_add(comic_doc *d, const char *name)
{
    if (!name || basename(name)[0] == '.' || !strncmp(name, "__MACOSX/", 9)) return 0;
    const char *ext = extension(name);
    if (!ext_is(ext, VIEW_CORE_IMAGE_EXTS " " VIEW_RAW_EXTS) && !magick_coder(NULL, 0, ext)) return 0;
    size_t n = strlen(name) + 1;
    if (d->count == ARCHIVE_ENTRIES || n > ARCHIVE_NAMES - d->names_size)
        fz_throw(ctx, FZ_ERROR_LIMIT, "Too many comic entries or entry names");
    d->names_size += n;
    d->names = fz_grow(ctx, d->names, &d->cap, d->count, sizeof *d->names);
    d->names[d->count] = fz_strdup(ctx, name); d->count++;
    return 1;
}

/* A folder's images, and those of its folders, as Okular lists them (not
 * hidden ones; down to max levels: one, or none for a gallery). */
static void comic_list_dir(comic_doc *d, const char *dir, const char *prefix, int depth, int max)
{
    char path[PATH_MAX], name[PATH_MAX], full[PATH_MAX];
    DIR *dp = base_path_join(path, sizeof path, dir, prefix) < 0 ? NULL : opendir(path);
    if (!dp) { if (!depth) throw_errno(errno, "cannot read the folder"); return; }
    struct dirent *e;
    fz_try(ctx) {
        while ((e = readdir(dp)) != NULL) {
            struct stat st;
            const char *file = e->d_name;
            if (*file == '.' || (*prefix && base_path_join(name, sizeof name, prefix, file) < 0) ||
                base_path_join(full, sizeof full, path, file) < 0 || stat(full, &st) < 0) continue;
            if (*prefix) file = name;
            if (S_ISDIR(st.st_mode) && depth < max) comic_list_dir(d, dir, file, depth + 1, max);
            else if (S_ISREG(st.st_mode)) comic_add(d, file);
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

/* Standalone images retain their full-file and first-page dimension checks.
 * Comic metadata is best effort, with a bounded probe for loose pages. */
static void image_info(comic_doc *d, int i, const char *path, int stat_file, struct page_info *info)
{
    const char *name = d ? d->names[i] : path;
    char full[PATH_MAX];
    if (d) path = d->dir && base_path_join(full, sizeof full, d->dir, name) == 0 ? full : NULL;
    struct stat st;
    *info = (struct page_info){ .size = -1, .x.flash = -1 };
    if (path && stat_file && stat(path, &st) == 0) { info->size = st.st_size; info->mtime = st.st_mtime; }
    int raw = ext_is(extension(name), VIEW_RAW_EXTS);
    unsigned char *head = NULL, *whole = NULL;
    fz_buffer *b = NULL;
    fz_image *image = NULL;
    fz_var(head); fz_var(whole); fz_var(b); fz_var(image); fz_var(path);
    fz_try(ctx) {
        unsigned char *s = NULL;
        size_t n = 0;
        if (!raw && d && path) {
            int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY | O_NONBLOCK);
            head = fd >= 0 ? malloc(INFO_HEAD) : NULL;
            ssize_t got = head ? base_read_bytes_fd(fd, head, INFO_HEAD) : -1;
            n = got > 0 ? (size_t)got : 0;
            if (n == INFO_HEAD && info->size > INFO_HEAD && info->size <= INFO_MAX) {
                enum image_type type = image_type(head, n, NULL);
                if ((type == IMAGE_WEBP || type == IMAGE_HEIF || type == IMAGE_JXL) && (whole = malloc((size_t)info->size))) {
                    got = lseek(fd, 0, SEEK_SET) < 0 ? -1 : base_read_bytes_fd(fd, whole, (size_t)info->size);
                    n = got > 0 ? (size_t)got : 0;
                }
            }
            if (fd >= 0) close(fd);
            s = whole ? whole : head;
        } else if (!raw || !path) {
            b = d ? read_bounded(ctx, fz_open_archive_entry(ctx, d->arch, name), COMIC_ENTRY_MAX) : fz_read_file(ctx, path);
            n = fz_buffer_storage(ctx, b, &s);
            if (d) info->size = (int64_t)n;
        }
        if (raw) {
            libraw_data_t *lr = libraw_init(0);
            if (lr) {
                if ((path ? libraw_open_file(lr, path) : libraw_open_buffer(lr, s, n)) == LIBRAW_SUCCESS) {
                    struct exif *x = &info->x;
                    exif_time(x->date, sizeof x->date, lr->other.timestamp);
                    base_copy_z(x->make, sizeof x->make, lr->idata.make);
                    base_copy_z(x->model, sizeof x->model, lr->idata.model);
                    x->exposure = lr->other.shutter > 0 ? lr->other.shutter : 0;
                    x->fnumber = lr->other.aperture > 0 ? lr->other.aperture : 0;
                    x->focal = lr->other.focal_len > 0 ? lr->other.focal_len : 0;
                    x->iso = lr->other.iso_speed > 0 ? (int)lroundf(lr->other.iso_speed) : 0;
                }
                libraw_close(lr);
            }
        } else {
            struct exif *x = &info->x;
            if (n >= 4 && (!memcmp(s, "II*\0", 4) || !memcmp(s, "MM\0*", 4))) exif_tiff(s, n, x, 0, 0);
            else if (n >= 4 && s[0] == 0xFF && s[1] == 0xD8) {
                for (size_t i = 2; i + 4 <= n && s[i] == 0xFF && s[i + 1] != 0xDA;) {
                    size_t len = (size_t)s[i + 2] << 8 | s[i + 3];
                    if (s[i + 1] == 0xE1 && len >= 8 && i + 2 + len <= n && !memcmp(s + i + 4, "Exif\0\0", 6)) {
                        exif_tiff(s + i + 4, len - 2, x, 0, 0); break;
                    }
                    i += 2 + len;
                }
            } else if (n >= 8 && !memcmp(s, "\x89PNG\r\n\x1A\n", 8)) {
                for (size_t i = 8; i + 12 <= n;) {
                    uint32_t len = uget(s + i, 4, 0);
                    if ((uint64_t)i + 12 + len > n) break;
                    if (!memcmp(s + i + 4, "eXIf", 4)) { exif_tiff(s + i + 8, len, x, 0, 0); break; }
                    if (!memcmp(s + i + 4, "IDAT", 4) || !memcmp(s + i + 4, "IEND", 4)) break;
                    i += 12 + len;
                }
            } else {
                enum image_type type = image_type(s, n, NULL);
                if (type == IMAGE_WEBP) {
                    WebPData wd = { s, n }; WebPDemuxer *dmux = WebPDemux(&wd); WebPChunkIterator it;
                    if (dmux && WebPDemuxGetChunk(dmux, "EXIF", 1, &it)) {
                        exif_tiff(it.chunk.bytes, it.chunk.size, x, 0, 0); WebPDemuxReleaseChunkIterator(&it);
                    }
                    WebPDemuxDelete(dmux);
                } else if (type == IMAGE_HEIF) {
                    struct heif_context *hc = NULL; struct heif_image_handle *handle = NULL; heif_item_id id;
                    if (!heif_open_primary(s, n, &hc, &handle).code &&
                        heif_image_handle_get_list_of_metadata_block_IDs(handle, "Exif", &id, 1) == 1) {
                        size_t size = heif_image_handle_get_metadata_size(handle, id);
                        unsigned char *d = size >= 4 ? malloc(size) : NULL;
                        /* After a 4-byte offset to the TIFF header (ISO/IEC 23008-12). */
                        if (d && !heif_image_handle_get_metadata(handle, id, d).code) {
                            uint64_t at = 4 + (uint64_t)uget(d, 4, 0);
                            if (at < size) exif_tiff(d + at, size - at, x, 0, 0);
                        }
                        free(d);
                    }
                    if (handle) { heif_image_handle_release(handle); } if (hc) { heif_context_free(hc); }
                } else if (n >= 12 && !memcmp(s, "\0\0\0\x0CJXL \r\n\x87\n", 12)) {
                    for (size_t i = 0; i + 8 <= n;) {
                        uint32_t len = uget(s + i, 4, 0);
                        if (len < 8 || len > n - i) break;
                        if (len >= 12 && !memcmp(s + i + 4, "Exif", 4)) {
                            uint64_t at = 12 + (uint64_t)uget(s + i + 8, 4, 0);
                            if (at < len) { exif_tiff(s + i + at, len - at, x, 0, 0); break; }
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
                if (entries > ARCHIVE_ENTRIES) fz_throw(ctx, FZ_ERROR_LIMIT, "Too many comic entries or entry names");
            } else {
                /* Libarchive images are retained in memory. */
                la = archive_read_new();
                if (!la) fz_throw(ctx, FZ_ERROR_SYSTEM, "Cannot allocate archive reader");
                archive_read_support_filter_all(la);
                archive_read_support_format_all(la);
                if (archive_read_open_filename(la, path, 65536) != ARCHIVE_OK) fz_throw(ctx, FZ_ERROR_FORMAT, "%s", archive_error_string(la));
                d->arch = fz_new_tree_archive(ctx, NULL);
            }
            struct archive_entry *e = NULL;
            size_t retained = 0;
            for (int i = 0; la ? (status = archive_read_next_header(la, &e)) == ARCHIVE_OK : i < entries;) {
                const char *name;
                if (la) {
                    if (++i > ARCHIVE_ENTRIES) fz_throw(ctx, FZ_ERROR_LIMIT, "Too many comic entries or entry names");
                    if (archive_entry_filetype(e) != AE_IFREG) continue;
                    name = archive_entry_pathname_utf8(e);
                    if (!name) name = archive_entry_pathname(e);
                } else name = fz_list_archive_entry(ctx, d->arch, i++);
                if (comic_add(d, name) && la) {
                    size_t room = COMIC_TOTAL_MAX - retained;
                    size_t limit = room < COMIC_ENTRY_MAX ? room : COMIC_ENTRY_MAX;
                    la_int64_t size = archive_entry_size(e);
                    if (limit < 16 || (archive_entry_size_is_set(e) && size > (la_int64_t)limit))
                        fz_throw(ctx, FZ_ERROR_LIMIT, "%s: comic archive entry is too large", name);
                    if (archive_entry_size_is_set(e) && size >= 16 && (size_t)size < limit) limit = (size_t)size;
                    buf = fz_new_buffer(ctx, 16);
                    unpack(ctx, NULL, la, limit, buf, -1);
                    if (archive_entry_size_is_set(e) && size >= 0 && (size_t)size != buf->len)
                        fz_throw(ctx, FZ_ERROR_FORMAT, "%s: comic archive entry size does not match", name);
                    retained += buf->cap;
                    fz_tree_archive_add_buffer(ctx, d->arch, name, buf);
                    fz_drop_buffer(ctx, buf); buf = NULL;
                }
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
                for (size_t j = 0; j < sizeof tags / sizeof *tags; j++) {
                    struct tm tm = { 0 };
                    const char *end = strptime(tags[j], "%Y:%m:%d %H:%M:%S", &tm);
                    if (end && !*end) { base_copy_z(k[i].date, sizeof k[i].date, tags[j]); break; }
                }
                if (!k[i].date[0]) exif_time(k[i].date, sizeof k[i].date, info.mtime);
            }
        }
        sort_mode = mode;
        qsort(k, (size_t)d->count, sizeof *k, comic_cmp);
        for (int i = 0; i < d->count; i++) d->names[i] = k[i].name;
    }
    fz_always(ctx) { fz_free(ctx, k); fz_drop_buffer(ctx, buf); if (la) archive_read_free(la); }
    fz_catch(ctx) { fz_drop_document(ctx, &d->super); fz_rethrow(ctx); }
    comic = d; doc = &d->super;
    base_copy_z(format, sizeof format, "Comic book"); has_text = 0;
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

/* All miniexp queries use the same asynchronous DjVuLibre contract. */
static miniexp_t djvu_expr(enum view_op op, int page)
{
    miniexp_t e;
    do {
        e = op == VIEW_OUTLINE ? ddjvu_document_get_outline(djvu_doc) : op == VIEW_INFO ? ddjvu_document_get_anno(djvu_doc, 1) :
            op == VIEW_LINKS ? ddjvu_document_get_pageanno(djvu_doc, page) : ddjvu_document_get_pagetext(djvu_doc, page, "word");
        if (e == miniexp_dummy) djvu_messages(1);
    } while (e == miniexp_dummy);
    return e;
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

/* Page n's words, kept for consecutive requests. Walk the text tree in
 * reading order, keeping only sibling lists along the current branch. */
static void djvu_text(int n)
{
    if (n >= 0 && dtext.page == n) return;
    ddjvu_pageinfo_t info = n >= 0 ? djvu_info(n) : (ddjvu_pageinfo_t){0};
    for (int i = 0; i < dtext.count; i++) fz_free(ctx, dtext.words[i].text);
    fz_free(ctx, dtext.words);
    memset(&dtext, 0, sizeof dtext);
    dtext.page = -1;
    if (n < 0) return;
    miniexp_t root = djvu_expr(VIEW_WORDS, n);
    fz_try(ctx) {
        miniexp_t next[33] = { miniexp_nil }, e = root;
        int depth = 0, line = 0;
        float scale = 72.0f / info.dpi;
        for (;;) {
            if (miniexp_consp(e)) {
                miniexp_t type = miniexp_car(e), rest = miniexp_cdr(e);
                int c[4], i = 0;
                for (; i < 4 && miniexp_numberp(miniexp_car(rest)); i++, rest = miniexp_cdr(rest))
                    c[i] = miniexp_to_int(miniexp_car(rest));
                if (i == 4) {
                    if (miniexp_symbolp(type) && !strcmp(miniexp_to_name(type), "line")) line++;
                    if (miniexp_stringp(miniexp_car(rest))) {
                        dtext.words = fz_grow(ctx, dtext.words, &dtext.cap, dtext.count, sizeof *dtext.words);
                        fz_rect box = { c[0] * scale, ((int64_t)info.height - c[3]) * scale, c[2] * scale, ((int64_t)info.height - c[1]) * scale };
                        char *text = fz_strdup(ctx, miniexp_to_str(miniexp_car(rest)));
                        dtext.words[dtext.count++] = (struct djvu_word){ box, line, text };
                    } else if (depth < 32) next[++depth] = rest;
                }
            }
            while (!miniexp_consp(next[depth]) && depth) depth--;
            if (!depth) break;
            e = miniexp_car(next[depth]); next[depth] = miniexp_cdr(next[depth]);
        }
        dtext.page = n;
    }
    fz_always(ctx) ddjvu_miniexp_release(djvu_doc, root);
    fz_catch(ctx) fz_rethrow(ctx);
}

/* The page's words as one string (spaces between words, newlines between
 * lines), with each character's word and place in it, for searching. */
struct runes { int *cp, *word, *index, n; };

static void put_rect(fz_context *c, fz_buffer *out, fz_rect box, int hit)
{
    struct view_rect v = { box.x0, box.y0, box.x1, box.y1, hit };
    fz_append_data(c, out, &v, sizeof v);
}

/* The boxes of characters from to to (a word's box divided evenly among
 * its characters), one a line, appended as view_rects of hit. */
static void djvu_boxes(fz_buffer *out, const struct runes *s, int from, int to, int hit)
{
    int cur_line = -1;
    fz_rect cur = fz_empty_rect;
    for (int i = from; i < to; i++) {
        int w = s->word[i];
        if (w < 0) continue;
        const struct djvu_word *wd = &dtext.words[w];
        int len = fz_utflen(wd->text);
        float cw = (wd->box.x1 - wd->box.x0) / (len > 0 ? len : 1);
        fz_rect b = { wd->box.x0 + cw * s->index[i], wd->box.y0, wd->box.x0 + cw * (s->index[i] + 1), wd->box.y1 };
        if (wd->line != cur_line) {
            if (cur_line >= 0) put_rect(ctx, out, cur, hit);
            cur = b;
            cur_line = wd->line;
        } else {
            cur.x0 = fminf(cur.x0, b.x0); cur.y0 = fminf(cur.y0, b.y0);
            cur.x1 = fmaxf(cur.x1, b.x1); cur.y1 = fmaxf(cur.y1, b.y1);
        }
    }
    if (cur_line >= 0) put_rect(ctx, out, cur, hit);
}

/* Words a to b of the page's text appended to out, a space between words and
 * a new line between lines. */
static void djvu_join(fz_buffer *out, int a, int b)
{
    for (int i = a; i <= b; i++) {
        if (i > a) fz_append_byte(ctx, out, dtext.words[i].line != dtext.words[i - 1].line ? '\n' : ' ');
        fz_append_string(ctx, out, dtext.words[i].text);
    }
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
    base_copy_z(format, sizeof format, names[backend]);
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
        .argv = (char *[]){ "dvipdfmx", "-q", "-o", pdf, "--", (char *)path, NULL },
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

/* MuPDF documents. Coordinates are moved so the page's top left is (0, 0).
 * Page n is loaded once for consecutive requests; n < 0 drops the cached page. */
static void load_page(int n)
{
    if (n >= 0 && n == page_no) return;
    if (n >= npages) fz_throw(ctx, FZ_ERROR_ARGUMENT, "no page %d", n);
    fz_drop_stext_page(ctx, page_text); fz_drop_page(ctx, page);
    page_text = NULL; page = NULL; page_no = -1;
    if (n < 0) return;
    page = fz_load_page(ctx, doc, n);
    page_box = fz_bound_page(ctx, page);
    book_check();
    page_no = n;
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

struct hits { fz_buffer *buf; fz_point o; int hit; };

static int on_hit(fz_context *c, void *opaque, int n, fz_quad *quads)
{
    struct hits *h = opaque;
    for (int i = 0; i < n; i++) {
        fz_rect b = fz_rect_from_quad(quads[i]);
        put_rect(c, h->buf, fz_make_rect(b.x0 - h->o.x, b.y0 - h->o.y, b.x1 - h->o.x, b.y1 - h->o.y), h->hit);
    }
    h->hit++;
    return 0;
}

static void outline_walk(fz_buffer *out, const fz_outline *item, miniexp_t items, int level)
{
    for (; level < 64 && (item || miniexp_consp(items)); item = item ? item->next : NULL, items = miniexp_cdr(items)) {
        struct view_outline v = { .level = level, .page = -1 };
        const fz_outline *child = NULL;
        miniexp_t branches = miniexp_nil;
        if (item) {
            vp_copy_text(v.title, sizeof v.title, item->title, 1);
            if (item->uri && !fz_is_external_link(ctx, item->uri)) {
                float x;
                v.page = resolve(item->uri, NULL, &x, &v.y);
            } else if (!item->uri && item->page.chapter >= 0) v.page = resolve(NULL, item, NULL, &v.y);
            child = item->down;
        } else {
            /* DjVu: ("title" "#page" children ...). */
            miniexp_t node = miniexp_car(items);
            if (!miniexp_consp(node) || !miniexp_stringp(miniexp_car(node))) continue;
            miniexp_t url = miniexp_nth(1, node);
            base_copy_z(v.title, sizeof v.title, miniexp_to_str(miniexp_car(node)));
            if (miniexp_stringp(url)) v.page = djvu_target(miniexp_to_str(url), 0);
            branches = miniexp_cddr(node);
        }
        fz_append_data(ctx, out, &v, sizeof v);
        outline_walk(out, child, branches, level + 1);
    }
}

/* WORDS and SELECT have a rectangle prefix and a byte-counted text trailer. */
static void query_trailer(fz_buffer *out, struct view_reply *r, size_t rect_bytes, const void *text, size_t n)
{
    size_t count = rect_bytes / sizeof(struct view_rect);
    if (count > INT_MAX || n > INT_MAX) fz_throw(ctx, FZ_ERROR_LIMIT, "text query result is too large");
    if (text && n) fz_append_data(ctx, out, text, n);
    r->count = (int)count; r->w = (int)n;
}

static int select_text(fz_stext_page *t, const struct view_request *q, int mode, fz_point *a, fz_point *b, fz_quad **quads)
{
    *a = fz_make_point(q->ax + page_box.x0, q->ay + page_box.y0);
    *b = fz_make_point(q->bx + page_box.x0, q->by + page_box.y0);
    fz_quad ends = fz_snap_selection(ctx, t, a, b, mode);
    /* A line's lower corner may belong to the next line: use the middles. */
    *a = fz_make_point((ends.ul.x + ends.ll.x) / 2, (ends.ul.y + ends.ll.y) / 2);
    *b = fz_make_point((ends.ur.x + ends.lr.x) / 2, (ends.ur.y + ends.lr.y) / 2);
    *quads = fz_malloc_array(ctx, MAX_QUADS, fz_quad);
    return fz_highlight_selection(ctx, t, *a, *b, *quads, MAX_QUADS);
}

/* Page queries (SEARCH, SELECT, WORDS, LINKS, OUTLINE): MuPDF and DjVu; PS returns no payload. */
static void query_page(const struct view_request *q, struct view_reply *r, struct out *o)
{
    if (kind == PS) return;
    fz_buffer *texts = NULL, *word = NULL;
    miniexp_t expr = miniexp_nil, *areas = NULL;
    struct runes s = { 0 };
    fz_outline *outline = NULL;
    fz_link *links = NULL;
    fz_quad *quads = NULL;
    char *text = NULL;
    fz_var(texts); fz_var(word); fz_var(expr); fz_var(areas); fz_var(s);
    fz_var(outline); fz_var(links); fz_var(quads); fz_var(text);
    o->buf = fz_new_buffer(ctx, 256);
    fz_try(ctx) {
        if (q->op == VIEW_WORDS) {
            texts = fz_new_buffer(ctx, 256);
            fz_rect clip = { fminf(q->ax, q->bx), fminf(q->ay, q->by), fmaxf(q->ax, q->bx), fmaxf(q->ay, q->by) };
            if (kind == DJVU) {
                djvu_text(q->page);
                for (int i = 0; i < dtext.count; i++) {
                    const struct djvu_word *w = &dtext.words[i];
                    if (!(w->box.x0 < clip.x1 && w->box.x1 > clip.x0 && w->box.y0 < clip.y1 && w->box.y1 > clip.y0)) continue;
                    put_rect(ctx, o->buf, w->box, w->line);
                    fz_append_string(ctx, texts, w->text); fz_append_byte(ctx, texts, 0);
                }
            } else {
                fz_stext_page *t = load_text(q->page);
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
                                if (at.x0 < clip.x1 && at.x1 > clip.x0 && at.y0 < clip.y1 && at.y1 > clip.y0) {
                                    put_rect(ctx, o->buf, at, line);
                                    fz_append_buffer(ctx, texts, word); fz_append_byte(ctx, texts, 0);
                                }
                                fz_clear_buffer(ctx, word); box = fz_empty_rect;
                            }
                            if (!c) break;
                            if (space) continue;
                            box = fz_union_rect(box, fz_rect_from_quad(c->quad));
                            fz_append_rune(ctx, word, c->c);
                        }
                    }
                }
            }
            unsigned char *data;
            size_t n = fz_buffer_storage(ctx, texts, &data);
            query_trailer(o->buf, r, fz_buffer_storage(ctx, o->buf, NULL), data, n);
        } else if (q->op == VIEW_OUTLINE) {
            miniexp_t items = miniexp_nil;
            if (kind != DJVU) outline = fz_load_outline(ctx, doc);
            else {
                expr = djvu_expr(VIEW_OUTLINE, 0);
                if (miniexp_consp(expr) && miniexp_symbolp(miniexp_car(expr)) &&
                    !strcmp(miniexp_to_name(miniexp_car(expr)), "bookmarks")) items = miniexp_cdr(expr);
            }
            outline_walk(o->buf, outline, items, 0);
        } else if (kind == DJVU && q->op == VIEW_LINKS) {
            ddjvu_pageinfo_t info = djvu_info(q->page);
            expr = djvu_expr(VIEW_LINKS, q->page);
            areas = ddjvu_anno_get_hyperlinks(expr);
            for (int i = 0; areas && areas[i]; i++) {
                /* (maparea URL COMMENT AREA ...); URL is "href" or (url "href" "target"). */
                miniexp_t url = miniexp_nth(1, areas[i]), area = miniexp_nth(3, areas[i]);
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
                float scale = 72.0f / info.dpi;
                fz_rect b = { x0 * scale, (info.height - y1) * scale, x1 * scale, (info.height - y0) * scale };
                struct view_link l = { b.x0, b.y0, b.x1, b.y1, -1, 0, 0, "" };
                const char *href = miniexp_to_str(url);
                base_copy_z(l.uri, sizeof l.uri, href);
                if (href[0] == '#' && (l.page = djvu_target(href, q->page)) < 0) continue;
                fz_append_data(ctx, o->buf, &l, sizeof l);
            }
        } else if (kind == DJVU) {
            djvu_text(q->page);
            int needle[VIEW_TEXT], m = 0, a = -1, b = -1, c; /* SEARCH's characters, SELECT's first and last word */
            for (const char *t = q->op == VIEW_SEARCH ? q->text : ""; *t && m < VIEW_TEXT;) {
                t += fz_chartorune(&c, t);
                needle[m++] = c <= UCHAR_MAX && isspace(c) ? ' ' : fz_tolower(c);
            }
            for (int k = 0; q->op == VIEW_SELECT && k < 2; k++) {
                float x = k ? q->bx : q->ax, y = k ? q->by : q->ay, bd = INFINITY;
                int *end = k ? &b : &a;
                for (int i = 0; i < dtext.count; i++) {
                    fz_rect box = dtext.words[i].box;
                    float dx = x < box.x0 ? box.x0 - x : x > box.x1 ? x - box.x1 : 0;
                    float dy = y < box.y0 ? box.y0 - y : y > box.y1 ? y - box.y1 : 0;
                    float d = dx * dx + dy * dy;
                    if (d < bd) { bd = d; *end = i; }
                }
            }
            if (a > b) { int t = a; a = b; b = t; }
            size_t cap = 16;
            for (int i = 0; i < dtext.count; i++) {
                size_t len = strlen(dtext.words[i].text);
                if (len >= (size_t)INT_MAX - cap) fz_throw(ctx, FZ_ERROR_LIMIT, "DjVu text is too large");
                cap += len + 1;
            }
            s.cp = fz_malloc_array(ctx, cap, int); s.word = fz_malloc_array(ctx, cap, int); s.index = fz_malloc_array(ctx, cap, int);
            for (int i = 0; i < dtext.count; i++) {
                if (i > 0) { s.cp[s.n] = ' '; s.word[s.n] = -1; s.index[s.n++] = 0; }
                int k = 0;
                for (const char *t = dtext.words[i].text; *t; k++) {
                    t += fz_chartorune(&c, t);
                    s.cp[s.n] = fz_tolower(c); s.word[s.n] = i; s.index[s.n++] = k;
                }
            }
            for (int i = 0, hit = 0; m && i <= s.n - m; i++) {
                if (memcmp(&s.cp[i], needle, (size_t)m * sizeof *needle)) continue;
                djvu_boxes(o->buf, &s, i, i + m, hit++);
                i += m - 1;
            }
            if (a >= 0) {
                if (q->mode == VIEW_SELECT_LINES) {
                    while (a > 0 && dtext.words[a - 1].line == dtext.words[a].line) a--;
                    while (b + 1 < dtext.count && dtext.words[b + 1].line == dtext.words[b].line) b++;
                }
                int from = 0;
                while (from < s.n && s.word[from] != a) from++;
                int to = from;
                while (to < s.n && s.word[to] <= b) to++;
                djvu_boxes(o->buf, &s, from, to, 0);
                size_t end = fz_buffer_storage(ctx, o->buf, NULL);
                djvu_join(o->buf, a, b);
                query_trailer(o->buf, r, end, NULL, fz_buffer_storage(ctx, o->buf, NULL) - end);
            }
        } else if (q->op == VIEW_LINKS) {
            load_page(q->page);
            links = fz_load_links(ctx, page);
            for (fz_link *l = links; l; l = l->next) {
                if (!l->uri) continue;
                struct view_link v = { l->rect.x0 - page_box.x0, l->rect.y0 - page_box.y0,
                                       l->rect.x1 - page_box.x0, l->rect.y1 - page_box.y0, -1, 0, 0, "" };
                vp_copy_text(v.uri, sizeof v.uri, l->uri, 1);
                if (!fz_is_external_link(ctx, l->uri) && (v.page = resolve(l->uri, NULL, &v.x, &v.y)) < 0) continue;
                fz_append_data(ctx, o->buf, &v, sizeof v);
            }
        } else {
            fz_stext_page *t = load_text(q->page);
            struct hits h = { o->buf, { page_box.x0, page_box.y0 }, 0 };
            if (q->op == VIEW_SEARCH) {
                if (q->text[0]) fz_search_stext_page_cb(ctx, t, q->text, on_hit, &h);
            } else {
                static const int modes[] = { FZ_SELECT_CHARS, FZ_SELECT_WORDS, FZ_SELECT_LINES };
                int mode = q->mode >= 0 && q->mode <= VIEW_SELECT_LINES ? modes[q->mode] : FZ_SELECT_CHARS;
                fz_point a, b;
                int n = select_text(t, q, mode, &a, &b, &quads);
                on_hit(ctx, &h, n, quads);
                text = fz_copy_selection(ctx, t, a, b, 0);
                query_trailer(o->buf, r, (size_t)n * sizeof(struct view_rect), text, strlen(text));
            }
        }
    }
    fz_always(ctx) {
        fz_drop_buffer(ctx, texts); fz_drop_buffer(ctx, word);
        free(areas);
        if (kind == DJVU) ddjvu_miniexp_release(djvu_doc, expr);
        fz_free(ctx, s.cp); fz_free(ctx, s.word); fz_free(ctx, s.index);
        fz_drop_outline(ctx, outline); fz_drop_link(ctx, links);
        fz_free(ctx, quads); fz_free(ctx, text);
    }
    fz_catch(ctx) fz_rethrow(ctx);
}

/* PDF fonts, as Okular's Properties > Fonts lists them (poppler's
 * FontInfoScanner): those of every page's resources and of the forms they
 * use, each once. */
static void scan_resources(fz_buffer *b, pdf_obj *res, pdf_mark_bits *seen, int depth)
{
    if (!res || depth > 8) return;
    pdf_obj *fonts = pdf_dict_get(ctx, res, PDF_NAME(Font));
    for (int i = 0, n = pdf_dict_len(ctx, fonts); i < n; i++) {
        pdf_obj *font = pdf_dict_get_val(ctx, fonts, i);
        if (!pdf_is_dict(ctx, font) || pdf_mark_bits_set(ctx, seen, font)) continue;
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
        if (pdf_name_eq(ctx, pdf_dict_get(ctx, x, PDF_NAME(Subtype)), PDF_NAME(Form)) && !pdf_mark_bits_set(ctx, seen, x))
            scan_resources(b, pdf_dict_get(ctx, x, PDF_NAME(Resources)), seen, depth + 1);
    }
}

/* "D:20240102030405+01'00'" as "2024-01-02 03:04:05 +01:00"; what is not a PDF
 * date (fewer than 8 digits) is copied as it is, without its "D:". */
static void format_pdf_date(char *out, size_t size, const char *d)
{
    if (!strncmp(d, "D:", 2)) d += 2;
    size_t digits = strspn(d, "0123456789");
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
        const char *minutes = z + 3 + (z[3] == '\'');
        if (!isdigit((unsigned char)minutes[0]) || !isdigit((unsigned char)minutes[1])) minutes = "00";
        snprintf(out + l, size - l, " %c%.2s:%.2s", *z, z + 1, minutes);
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
                char name[512];
                vp_copy_text(name, sizeof name, p.filename, 1);
                fz_append_printf(ctx, list, "%d\t%s\t%ld\n", *count, name, (int64_t)size); /* %l: MuPDF's int64_t */
            }
            if (*count == index) found = pdf_keep_obj(ctx, fs);
            (*count)++;
        }
    }
    fz_always(ctx) pdf_drop_obj(ctx, tree);
    fz_catch(ctx) { pdf_drop_obj(ctx, found); fz_rethrow(ctx); }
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

static void vp_request(const struct view_request *q, struct view_reply *r, struct out *o, int save_fd)
{
    if (kind != MUPDF || !doc || locked || strcmp(format, "PDF") != 0 || !pdf_specifics(ctx, doc)) {
        fail(r, ENOTSUP, "%s documents cannot be annotated or filled in", format[0] ? format : "These"); return;
    }
    if (data_fd >= 0) { fail(r, ENOTSUP, "A compressed PDF cannot be annotated or filled in"); return; }
    if (!vp_session) {
        vp_session = view_pdf_attach(ctx, doc);
        fz_try(ctx) vp_signatures = view_pdf_signature_count(vp_session, &vp_signed);
        fz_catch(ctx) { view_pdf_drop(vp_session); vp_session = NULL; vp_signatures = vp_signed = 0; fz_rethrow(ctx); }
    }
    view_pdf *p = vp_session;
    view_pdf_id id = { q->page, q->object, q->generation };
    const int op = q->op;
    const float far = 1e5f, geometry[] = { q->ax, q->ay, q->bx, q->by };
    const unsigned all_fields = VIEW_SET_CONTENTS | VIEW_SET_AUTHOR | VIEW_SET_COLOR | VIEW_SET_OPACITY | VIEW_SET_WIDTH | VIEW_SET_ICON;
    const char *author_end = memchr(q->author, '\0', sizeof q->author);
    int ok = q->object >= 0 && q->generation >= 0 && q->generation <= 65535 && !(q->mask & ~all_fields) &&
             memchr(q->icon, '\0', sizeof q->icon) && author_end &&
             base_utf8_valid((const unsigned char *)q->author, (size_t)(author_end - q->author));
    if (op == VIEW_PDF_CREATE || op == VIEW_PDF_MOVE)
        for (int k = 0; ok && k < 4; k++) ok = geometry[k] >= -far && geometry[k] <= far;
    for (const char *ic = q->icon; ok && *ic; ic++) ok = isalnum((unsigned char)*ic) != 0;
    if (ok && (op == VIEW_PDF_CREATE || (op == VIEW_PDF_UPDATE && (q->mask & VIEW_SET_CONTENTS)))) {
        const char *end = memchr(q->text, '\0', sizeof q->text);
        ok = end && base_utf8_valid((const unsigned char *)q->text, (size_t)(end - q->text));
    }
    if (ok && op == VIEW_PDF_CREATE) {
        ok = q->count >= 0 && q->count <= VIEW_PDF_POINTS && q->strokes >= 0 && q->strokes <= VIEW_PDF_STROKES &&
             (!q->strokes || q->mode == VIEW_ANNOT_INK);
        for (int i = 0; ok && i < 2 * q->count; i++) ok = q->points[i] >= -far && q->points[i] <= far;
    } else if (ok && op == VIEW_PDF_UPDATE) ok = q->mask != 0;
    else if (ok && op == VIEW_PDF_SET) ok = q->count >= 0 && q->count <= 64;
    else if (ok && op == VIEW_PDF_WRITE) ok = !(q->mode & ~(VIEW_PDF_INVALIDATE_SIGNATURES | VIEW_PDF_PREVIOUS_PUBLISHED));
    if (!ok) { fail(r, EINVAL, "A malformed PDF request"); return; }

    int edits = op == VIEW_PDF_CREATE || op == VIEW_PDF_UPDATE || op == VIEW_PDF_MOVE ||
                op == VIEW_PDF_DELETE || op == VIEW_PDF_UNDO || op == VIEW_PDF_REDO || op == VIEW_PDF_SET;
    fz_buffer *options = NULL; fz_quad *quads = NULL; fz_point *points = NULL;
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
                if (!fields && (type == PDF_ANNOT_POPUP || type == PDF_ANNOT_LINK || type == PDF_ANNOT_WIDGET)) continue;
                if (r->count == VIEW_PDF_ITEMS) { r->flags |= VIEW_PDF_MORE; break; }
                pdf_obj *obj = pdf_annot_obj(ctx, a);
                fz_rect rect = fields ? pdf_bound_widget(ctx, a) : pdf_annot_has_rect(ctx, a) ? pdf_annot_rect(ctx, a) : pdf_bound_annot(ctx, a);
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
                    f.truncated = vp_copy_text(f.name, sizeof f.name, name, 0); fz_free(ctx, name);
                    f.truncated |= vp_copy_text(f.value, sizeof f.value, pdf_annot_field_value(ctx, a), 0);
                    if (f.type == VIEW_FIELD_CHECKBOX || f.type == VIEW_FIELD_RADIO)
                        f.truncated |= vp_copy_text(f.on_value, sizeof f.on_value, pdf_to_name(ctx, pdf_button_field_on_state(ctx, obj)), 0);
                    f.first_option = r->w;
                    if (f.type == VIEW_FIELD_COMBO || f.type == VIEW_FIELD_LIST) {
                        f.multiselect = pdf_choice_widget_is_multiselect(ctx, a);
                        f.editable_choice = f.type == VIEW_FIELD_COMBO && (f.flags & PDF_CH_FIELD_IS_EDIT);
                        int n = pdf_choice_field_option_count(ctx, obj);
                        pdf_obj *sel_v = pdf_dict_get_inheritable(ctx, obj, PDF_NAME(V));
                        int arr = pdf_is_array(ctx, sel_v), nv = arr ? pdf_array_len(ctx, sel_v) : (pdf_is_string(ctx, sel_v) ? 1 : 0);
                        for (int k = 0; k < n; k++) {
                            if (r->w == VIEW_PDF_OPTIONS) { f.truncated = 1; r->flags |= VIEW_PDF_MORE; break; }
                            struct view_option v = { 0 };
                            const char *val = pdf_choice_field_option(ctx, obj, 1, k);
                            v.truncated = vp_copy_text(v.label, sizeof v.label, pdf_choice_field_option(ctx, obj, 0, k), 0) | vp_copy_text(v.value, sizeof v.value, val, 0);
                            for (int si = 0; si < nv && !v.selected; si++) {
                                const char *chosen = pdf_to_text_string(ctx, arr ? pdf_array_get(ctx, sel_v, si) : sel_v);
                                v.selected = !strcmp(chosen ? chosen : "", val ? val : "");
                            }
                            fz_append_data(ctx, options, &v, sizeof v); f.options++; r->w++;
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
                    v.opacity = pdf_annot_opacity(ctx, a); if (!isfinite(v.opacity)) v.opacity = 0;
                    if (pdf_annot_has_border(ctx, a)) v.width = pdf_annot_border_width(ctx, a);
                    if (!isfinite(v.width)) v.width = 0;
                    v.editable = v.type != VIEW_ANNOT_OTHER;
                    vp_copy_text(v.subtype, sizeof v.subtype, pdf_string_from_annot_type(ctx, type), 0);
                    if (pdf_annot_has_icon_name(ctx, a)) vp_copy_text(v.icon, sizeof v.icon, pdf_annot_icon_name(ctx, a), 0);
                    if (pdf_annot_has_author(ctx, a)) v.truncated = vp_copy_text(v.author, sizeof v.author, pdf_annot_author(ctx, a), 0);
                    v.truncated |= vp_copy_text(v.contents, sizeof v.contents, pdf_annot_contents(ctx, a), 0);
                    fz_append_data(ctx, o->buf, &v, sizeof v);
                }
                r->count++;
            }
            fz_append_buffer(ctx, o->buf, options);
            break;
        }
        case VIEW_PDF_SIGNATURES: {
            sigs = view_pdf_list_signatures(p);
            o->buf = fz_new_buffer(ctx, 1024);
            if (sigs.more) r->flags |= VIEW_PDF_MORE;
            for (int i = 0; i < sigs.count; i++) {
                const view_pdf_signature *sg = &sigs.items[i];
                int st[2] = { sg->digest_status, sg->certificate_status };
                for (int k = 0; k < 2; k++)
                    st[k] = st[k] == VIEW_PDF_SIGNATURE_UNAVAILABLE ? VIEW_SIG_UNAVAILABLE :
                            st[k] == PDF_SIGNATURE_ERROR_NOT_SIGNED ? VIEW_SIG_NOT_SIGNED : VIEW_SIG_UNKNOWN;
                struct view_signature v = { .page = sg->id.page, .is_signed = sg->signed_value != 0, .digest = st[0],
                    .certificate = st[1], .changes = sg->change_status >= -2 ? sg->change_status : -2, .modified = sg->document_modified };
                char date[64];
                format_pdf_date(date, sizeof date, sg->date ? sg->date : "");
                vp_copy_text(v.field, sizeof v.field, sg->field, 0); vp_copy_text(v.name, sizeof v.name, sg->name, 0);
                vp_copy_text(v.reason, sizeof v.reason, sg->reason, 0); vp_copy_text(v.location, sizeof v.location, sg->location, 0);
                vp_copy_text(v.date, sizeof v.date, date, 0); vp_copy_text(v.error, sizeof v.error, sg->error, 0);
                fz_append_data(ctx, o->buf, &v, sizeof v); r->count++;
            }
            break;
        }
        case VIEW_PDF_CREATE: case VIEW_PDF_UPDATE: case VIEW_PDF_MOVE: {
            int create = op == VIEW_PDF_CREATE, view_type = q->mode, n = q->count;
            enum pdf_annot_type type = create ? view_pdf_annotation_mupdf(view_type) : (enum pdf_annot_type)0;
            if (type == (enum pdf_annot_type)-1) { fail(r, EINVAL, "No such annotation type %d", view_type); break; }
            fz_point at = {0}; fz_rect rect = {0};
            if (op != VIEW_PDF_UPDATE) {
                load_page(q->page);
                at = (fz_point){ page_box.x0, page_box.y0 };
                rect = (fz_rect){ fminf(q->ax, q->bx) + at.x, fminf(q->ay, q->by) + at.y, fmaxf(q->ax, q->bx) + at.x, fmaxf(q->ay, q->by) + at.y };
                if (op == VIEW_PDF_MOVE) { view_pdf_edit(p, VIEW_PDF_EDIT_TRANSFORM, id, (union view_pdf_edit_args){ .target = rect }); break; }
            }
            view_pdf_annotation_spec sp = {0};
            if (create) {
                sp = view_pdf_default_annotation(type, rect);
                points = fz_malloc_array(ctx, n, fz_point);
                for (int i = 0; i < n; i++) points[i] = fz_make_point(q->points[2 * i] + at.x, q->points[2 * i + 1] + at.y);
                if (view_type >= VIEW_ANNOT_HIGHLIGHT && view_type <= VIEW_ANNOT_STRIKE_OUT) {
                    memset(&cookie, 0, sizeof cookie);
                    fz_point a, b;
                    int found = select_text(load_text(q->page), q, FZ_SELECT_CHARS, &a, &b, &quads);
                    fz_rect span = fz_expand_rect(rect, 2);
                    for (int i = 0; i < found; i++)
                        if (!fz_is_empty_rect(fz_intersect_rect(fz_rect_from_quad(quads[i]), span))) quads[sp.quad_count++] = quads[i];
                    if (sp.quad_count < 1) fz_throw(ctx, FZ_ERROR_ARGUMENT, "There is no text there to mark");
                    sp.quads = quads; sp.rect = fz_empty_rect;
                    for (int i = 0; i < sp.quad_count; i++) sp.rect = fz_union_rect(sp.rect, fz_rect_from_quad(quads[i]));
                } else if (view_type == VIEW_ANNOT_LINE || view_type == VIEW_ANNOT_POLYGON || view_type == VIEW_ANNOT_POLY_LINE || view_type == VIEW_ANNOT_INK) {
                    if (!n || (view_type == VIEW_ANNOT_LINE && n != 2)) fz_throw(ctx, FZ_ERROR_ARGUMENT, "Too few points");
                    sp.rect = fz_make_rect(points[0].x, points[0].y, points[0].x, points[0].y);
                    for (int i = 1; i < n; i++) sp.rect = fz_include_point_in_rect(sp.rect, points[i]);
                    sp.rect = fz_expand_rect(sp.rect, q->width / 2 + 1);
                    if (view_type == VIEW_ANNOT_LINE) { sp.line[0] = points[0]; sp.line[1] = points[1]; }
                    else if (view_type == VIEW_ANNOT_INK) { sp.stroke_count = q->strokes ? q->strokes : 1; sp.stroke_sizes = q->strokes ? q->stroke : &n; sp.point_count = n; sp.points = points; }
                    else { sp.vertex_count = n; sp.vertices = points; }
                }
                if (view_type == VIEW_ANNOT_FREE_TEXT) sp.font_size = 10;
            }
            static const struct { unsigned wire, backend; } fields[] = {
                { VIEW_SET_CONTENTS, VIEW_PDF_CONTENTS }, { VIEW_SET_AUTHOR, VIEW_PDF_AUTHOR },
                { VIEW_SET_COLOR, VIEW_PDF_COLOR }, { VIEW_SET_OPACITY, VIEW_PDF_OPACITY },
                { VIEW_SET_WIDTH, VIEW_PDF_WIDTH }, { VIEW_SET_ICON, VIEW_PDF_ICON },
            };
            unsigned mask = 0;
            for (size_t i = 0; i < sizeof fields / sizeof *fields; i++)
                if (q->mask & fields[i].wire) mask |= fields[i].backend;
            sp.contents = q->text; sp.author = q->author;
            sp.color_n = q->color_n; memcpy(sp.color, q->color, sizeof sp.color);
            sp.opacity = q->opacity; sp.width = q->width;
            if (*q->icon) sp.icon = q->icon;
            else if (!create && (mask & VIEW_PDF_ICON)) fz_throw(ctx, FZ_ERROR_ARGUMENT, "No icon given");
            if (create) {
                view_pdf_id created = view_pdf_edit(p, VIEW_PDF_EDIT_CREATE, (view_pdf_id){ .page = q->page }, (union view_pdf_edit_args){ .spec = &sp });
                r->w = created.object; r->h = created.generation;
            } else view_pdf_edit(p, VIEW_PDF_EDIT_UPDATE, id, (union view_pdf_edit_args){ .spec = &sp, .mask = mask });
            break;
        }
        case VIEW_PDF_DELETE: view_pdf_edit(p, VIEW_PDF_EDIT_DELETE, id, (union view_pdf_edit_args){0}); break;
        case VIEW_PDF_UNDO: case VIEW_PDF_REDO: {
            int redo = op == VIEW_PDF_REDO;
            pdf_document *pdf = pdf_specifics(ctx, doc);
            if (!(redo ? pdf_can_redo(ctx, pdf) : pdf_can_undo(ctx, pdf)))
                fz_throw(ctx, FZ_ERROR_ARGUMENT, "There is nothing to %s", redo ? "redo" : "undo");
            view_pdf_journal_step(p, redo);
            break;
        }
        case VIEW_PDF_SET: {
            const char *values[64];
            size_t at = 0;
            for (int i = 0; i < q->count; i++) {
                const char *end = at < VIEW_TEXT ? memchr(q->text + at, '\0', VIEW_TEXT - at) : NULL;
                if (!end || !base_utf8_valid((const unsigned char *)q->text + at, (size_t)(end - (q->text + at))))
                    fz_throw(ctx, FZ_ERROR_ARGUMENT, "A malformed field value");
                values[i] = q->text + at; at = (size_t)(end - q->text) + 1;
            }
            view_pdf_edit(p, VIEW_PDF_EDIT_FORM, id, (union view_pdf_edit_args){ .count = q->count, .values = values });
            break;
        }
        case VIEW_PDF_WRITE: {
            int consent = 0;
            fz_var(consent);
            fz_try(ctx) view_pdf_save(p, save_fd, q->mode);
            fz_catch(ctx) {
                if (fz_caught(ctx) != FZ_ERROR_SYSTEM || fz_caught_errno(ctx) != EPERM) fz_rethrow(ctx);
                consent = 1; fz_ignore_error(ctx);
            }
            if (consent) fail(r, EPERM, "Saving the changes would invalidate the document's signatures");
            break;
        }
        }
    }
    fz_always(ctx) { fz_drop_buffer(ctx, options); fz_free(ctx, quads); fz_free(ctx, points); view_pdf_drop_signatures(ctx, &sigs); if (edits) load_page(-1); }
    fz_catch(ctx) fz_rethrow(ctx);
    if (!r->status) {
        view_pdf_status st = view_pdf_get_status(p);
        pdf_document *pdf = pdf_specifics(ctx, doc);
        r->flags |= (st.dirty ? VIEW_PDF_DIRTY : 0) | (st.can_undo ? VIEW_PDF_CAN_UNDO : 0) | (st.can_redo ? VIEW_PDF_CAN_REDO : 0) |
                    (st.can_annotate ? VIEW_PDF_CAN_ANNOTATE : 0) | (st.can_fill_forms ? VIEW_PDF_CAN_FILL : 0) |
                    (st.has_xfa ? VIEW_PDF_HAS_XFA : 0) | (vp_signed ? VIEW_PDF_HAS_SIGNED : 0);
        if (pdf_array_len(ctx, pdf_dict_getp(ctx, pdf_trailer(ctx, pdf), "Root/AcroForm/Fields")) > 0) r->flags |= VIEW_PDF_HAS_FORMS;
        r->revision = st.revision;
    }
}

/* Opening. */
static float open_w, open_h, open_em; /* OPEN's layout, for after AUTH */
static char open_path[PATH_MAX];      /* the document's file */

static void close_document(void)
{
    view_pdf_drop(vp_session); vp_session = NULL; vp_signatures = vp_signed = 0; load_page(-1); fz_drop_document(ctx, doc);
    doc = NULL; comic = NULL;
    book_prune(1); book_budget.exhausted = 0;
    djvu_text(-1);
    if (djvu_doc) ddjvu_document_release(djvu_doc);
    if (djvu_ctx) ddjvu_context_release(djvu_ctx);
    djvu_doc = NULL; djvu_ctx = NULL;
    if (ps) spectre_document_free(ps);
    ps = NULL;
    if (data_fd >= 0) close(data_fd);
    data_fd = -1; kind = NONE; locked = npages = has_text = 0; format[0] = title[0] = '\0';
}

/* Plain text (in UTF-8), an image MuPDF cannot read (PAM) and a fax (PNG):
 * the file made what MuPDF reads. */
enum { CONV_TEXT, CONV_IMAGE, CONV_G3, CONV_G4 };

static void open_converted(const char *path, const char *name, int how)
{
    static const char *const magic[] = { "txt", "pam", "png", "png" }, *const names[] = { "Plain text", "Image", "Fax", "Fax" };
    fz_buffer *raw = how == CONV_IMAGE ? fz_read_file(ctx, path) : read_bounded(ctx, fz_open_file(ctx, path), BOOK_ENTRY_MAX);
    fz_buffer *conv = NULL, *rows = NULL;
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
            put_text(conv, s, n, "", NULL, BOOK_OUTPUT_MAX);
        } else if (how == CONV_IMAGE) {
            conv = convert_pam(s, n, name);
        } else {
            size_t skip = 0;
            int fine = 1;
            if (n >= 64 && !memcmp(s, FAX_MAGIC, sizeof FAX_MAGIC - 1)) { fine = s[29] != 0; skip = 64; }
            const int stride = (FAX_COLUMNS + 7) / 8;
            mem = fz_open_memory(ctx, s + skip, n - skip);
            fax = fz_open_faxd(ctx, mem, how == CONV_G4 ? -1 : 0, 0, 0, FAX_COLUMNS, 0, 1, 0);
            int yres = fine ? 196 : 98;
            unsigned max_rows = (VIEW_MAX_PIXELS / FAX_COLUMNS * yres + yres / 2 - 1) / 204;
            if (max_rows > FAX_MAX_ROWS) max_rows = FAX_MAX_ROWS;
            rows = read_bounded(ctx, fz_keep_stream(ctx, fax), (size_t)stride * max_rows);
            unsigned char *bits = rows->data;
            int h = (int)(rows->len / (size_t)stride);
            if (h == 0 || rows->len % (size_t)stride) fz_throw(ctx, FZ_ERROR_FORMAT, "Invalid fax rows");
            int sh = (h * 204 + yres / 2) / yres;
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
    fz_try(ctx) doc = fz_open_document_with_buffer(ctx, magic[how], conv);
    fz_always(ctx) fz_drop_buffer(ctx, conv);
    fz_catch(ctx) fz_rethrow(ctx);
    base_copy_z(format, sizeof format, names[how]); has_text = how == CONV_TEXT;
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

enum odt_family { ODT_NO_STYLE, ODT_PARAGRAPH, ODT_TEXT, ODT_TABLE, ODT_CELL, ODT_LIST };
static const char *const odt_families[] = { [ODT_PARAGRAPH] = "paragraph", [ODT_TEXT] = "text",
    [ODT_TABLE] = "table", [ODT_CELL] = "table-cell", [ODT_LIST] = "list" };

struct odt_style {
    const char *parent; /* in the XML, kept while converting */
    char css[480];
    float pt, pct;     /* fo:font-size in points, or a fraction of the parent's (0: not set) */
    char num[10];      /* a list style's levels: their number format ('1', 'a', ...), 0 for bullets */
};

struct odt_styles {
    fz_tree *family[sizeof odt_families / sizeof *odt_families];
    float base;        /* the default paragraph's font size, in points */
};

/* The XHTML being made: where it goes, and the font size and list here. */
struct odt_walk {
    fz_output *out, *notes;
    fz_archive *zip;
    const struct odt_styles *styles;
    float size;        /* a factor of the default size */
    const char *list;
    int level, depth;
};

/* Append escaped XML, or a CHM label (sitemap labels keep existing entities). */
enum quote_mode { QUOTE_XML, QUOTE_CHM_TEXT, QUOTE_CHM_HTML };

static void book_write(fz_context *c, void *opaque, const void *data, size_t len)
{
    append_bounded(c, opaque, BOOK_OUTPUT_MAX, data, len);
}

static void put_quoted(fz_output *b, const char *before, const char *s, const char *after, enum quote_mode mode)
{
    size_t n = s ? strlen(s) : 0;
    if (mode != QUOTE_XML) while (n && isspace((unsigned char)s[n - 1])) n--;
    if (before) fz_write_string(ctx, b, before);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '&' && mode != QUOTE_CHM_HTML) fz_write_string(ctx, b, "&amp;");
        else if (c == '<') fz_write_string(ctx, b, "&lt;");
        else if (c == '>') fz_write_string(ctx, b, "&gt;");
        else if (c == '"' && mode == QUOTE_XML) fz_write_string(ctx, b, "&quot;");
        else if (c >= 0x20 || c == '\t' || (mode == QUOTE_XML && (c == '\n' || c == '\r'))) fz_write_byte(ctx, b, c);
    }
    if (after) fz_write_string(ctx, b, after);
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

static void odt_walk(const struct odt_walk *parent, fz_xml *x);

/* <name atts style="...">its children</name>: extra, then the element's style
 * of family (none: NULL; named by its text:style-name, a table's by
 * table:style-name); empty: what it holds when it has no children. */
static void odt_element(struct odt_walk *w, fz_xml *x, const char *name, const char *atts, enum odt_family family,
                        const char *extra, const char *empty)
{
    fz_tree *styles = w->styles->family[family];
    const char *style = styles ? fz_xml_att(x, family >= ODT_TABLE ? "table:style-name" : "text:style-name") : NULL;
    const struct odt_style *st = style ? fz_tree_lookup(ctx, styles, style) : NULL;
    float size = w->size;
    fz_write_printf(ctx, w->out, "<%s%s", name, atts);
    if (st || extra) {
        fz_write_printf(ctx, w->out, " style=\"%s", extra ? extra : "");
        const struct odt_style *chain[17];
        int n = 0, absolute = 0;
        float f = 1;
        for (; st && n < 17; st = st->parent ? fz_tree_lookup(ctx, styles, st->parent) : NULL) chain[n++] = st;
        while (n) {
            st = chain[--n];
            fz_write_string(ctx, w->out, st->css);
            if (st->pt > 0) { absolute = 1; f = st->pt / w->styles->base; }
            else if (st->pct > 0) f *= st->pct;
        }
        float em = absolute ? f / w->size : f;
        size = absolute ? f : w->size * f;
        if (fabsf(em - 1) > 0.001f && em > 0.01f && em < 100) {
            char v[32];
            snprintf(v, sizeof v, "font-size:%.3fem;", em);
            fz_write_string(ctx, w->out, v);
        }
        fz_write_byte(ctx, w->out, '"');
    }
    fz_write_byte(ctx, w->out, '>');
    fz_xml *child = fz_xml_down(x);
    if (empty && !child) fz_write_string(ctx, w->out, empty);
    struct odt_walk in = *w;
    in.size = size;
    odt_walk(&in, child);
    fz_write_printf(ctx, w->out, "</%s>", name);
}

static void odt_walk(const struct odt_walk *parent, fz_xml *x)
{
    struct odt_walk in = *parent, *w = &in;
    if (x && w->depth > 200) fz_throw(ctx, FZ_ERROR_LIMIT, "OpenDocument nesting is too deep");
    w->depth++;
    static const struct { const char *xml, *html; enum odt_family family; const char *extra, *empty; } tags[] = {
        { "p", "p", ODT_PARAGRAPH, NULL, "&#160;" }, /* empty paragraph keeps its line */
        { "span", "span", ODT_TEXT, NULL, NULL },
        { "table", "table", ODT_TABLE, "border-collapse:collapse;", NULL },
        { "table-row", "tr", ODT_NO_STYLE, NULL, NULL },
    };
    for (; x; x = fz_xml_next(x)) {
        const char *tag = fz_xml_tag(x), *v;
        fz_output *out = w->out;
        if (!tag) { put_quoted(out, NULL, fz_xml_text(x), NULL, QUOTE_XML); continue; }
        size_t len = strlen(tag);
        size_t k = 0;
        for (; k < sizeof tags / sizeof *tags && strcmp(tags[k].xml, tag); k++) {}
        if (k < sizeof tags / sizeof *tags) odt_element(w, x, tags[k].html, "", tags[k].family, tags[k].extra, tags[k].empty);
        else if (!strcmp(tag, "h")) {
            char name[4];
            long level = (v = fz_xml_att(x, "text:outline-level")) ? strtol(v, NULL, 10) : 1;
            snprintf(name, sizeof name, "h%d", level < 1 ? 1 : level > 6 ? 6 : (int)level);
            odt_element(w, x, name, "", ODT_PARAGRAPH, NULL, "&#160;");
        }
        else if (!strcmp(tag, "a") && (v = fz_xml_att(x, "xlink:href"))) {
            put_quoted(out, "<a href=\"", v, "\">", QUOTE_XML); odt_walk(w, fz_xml_down(x)); fz_write_string(ctx, out, "</a>");
        } else if (!strcmp(tag, "s")) {
            long n = (v = fz_xml_att(x, "text:c")) ? strtol(v, NULL, 10) : 1;
            for (int i = 0; i < (n < 1 ? 1 : n > 1000 ? 1000 : n); i++) fz_write_string(ctx, out, "&#160;");
        } else if (!strcmp(tag, "tab")) fz_write_string(ctx, out, "&#160;&#160;&#160;&#160;"); /* as Okular */
        else if (!strcmp(tag, "line-break")) fz_write_string(ctx, out, "<br/>");
        else if ((!strcmp(tag, "bookmark") || !strcmp(tag, "bookmark-start")) && (v = fz_xml_att(x, "text:name")))
            put_quoted(out, "<a id=\"", v, "\"></a>", QUOTE_XML);
        else if (!strcmp(tag, "list")) {
            struct odt_walk in = *w;
            in.list = (v = fz_xml_att(x, "text:style-name")) ? v : w->list;
            in.level = w->level + 1;
            const struct odt_style *st = in.list ? fz_tree_lookup(ctx, w->styles->family[ODT_LIST], in.list) : NULL;
            char f = st && in.level <= 10 ? st->num[in.level - 1] : 0;
            if (f) fz_write_printf(ctx, out, "<ol style=\"list-style-type:%s\">", f == 'a' ? "lower-alpha" : f == 'A' ? "upper-alpha" :
                                    f == 'i' ? "lower-roman" : f == 'I' ? "upper-roman" : "decimal");
            else fz_write_string(ctx, out, "<ul>");
            for (fz_xml *c = fz_xml_down(x); c; c = fz_xml_next(c)) {
                int item = fz_xml_is_tag(c, "list-item"), header = fz_xml_is_tag(c, "list-header");
                if (!item && !header) continue;
                fz_write_string(ctx, out, header ? "<li style=\"list-style-type:none\">" : "<li>");
                odt_walk(&in, fz_xml_down(c));
                fz_write_string(ctx, out, "</li>");
            }
            fz_write_string(ctx, out, f ? "</ol>" : "</ul>");
        } else if (!strcmp(tag, "table-cell")) {
            char span[48] = "";
            long cols = (v = fz_xml_att(x, "table:number-columns-spanned")) ? strtol(v, NULL, 10) : 1;
            long rows = (v = fz_xml_att(x, "table:number-rows-spanned")) ? strtol(v, NULL, 10) : 1;
            if (cols > 1 && cols < 1000) snprintf(span, sizeof span, " colspan=\"%ld\"", cols);
            if (rows > 1 && rows < 1000) snprintf(span + strlen(span), sizeof span - strlen(span), " rowspan=\"%ld\"", rows);
            odt_element(w, x, "td", span, ODT_CELL, NULL, NULL);
        } else if (!strcmp(tag, "frame")) {
            char css[160] = "";
            odt_css(css, sizeof css, "width", fz_xml_att(x, "svg:width"));
            odt_css(css, sizeof css, "height", fz_xml_att(x, "svg:height"));
            for (fz_xml *c = fz_xml_down(x); c; c = fz_xml_next(c)) {
                if (fz_xml_is_tag(c, "text-box")) {
                    fz_write_string(ctx, out, "<div>"); odt_walk(w, fz_xml_down(c)); fz_write_string(ctx, out, "</div>");
                    break;
                }
                if (!fz_xml_is_tag(c, "image")) continue;
                fz_xml *binary = fz_xml_find_down(c, "binary-data");
                if (binary) binary = fz_xml_down(binary);
                const char *href = fz_xml_att(c, "xlink:href"), *data = binary ? fz_xml_text(binary) : NULL;
                if (href && w->zip && ext_is(extension(href), "png jpg jpeg jpe gif bmp tif tiff jp2 jpx jxr svg") &&
                    fz_has_archive_entry(ctx, w->zip, href)) {
                    put_quoted(out, "<img alt=\"\" src=\"", href, "", QUOTE_XML);
                } else if (data) {
                    char head[16];
                    int n = 0;
                    for (const char *s = data; *s && n < (int)sizeof head; s++) if (!isspace((unsigned char)*s)) head[n++] = *s;
                    if (!n) continue;
                    fz_buffer *b = fz_new_buffer_from_base64(ctx, head, (size_t)n);
                    unsigned char *p;
                    size_t blen = fz_buffer_storage(ctx, b, &p);
                    int svg = blen >= 4 && (!memcmp(p, "<?xm", 4) || !memcmp(p, "<svg", 4));
                    int image = blen >= 8 && fz_recognize_image_format(ctx, p) != FZ_IMAGE_UNKNOWN;
                    fz_drop_buffer(ctx, b);
                    if (!svg && !image) continue;
                    fz_write_printf(ctx, out, "<img alt=\"\" src=\"data:image/%s;base64,", svg ? "svg+xml" : "png");
                    size_t encoded = 0;
                    for (const char *s = data; *s; s++) if (isalnum((unsigned char)*s) || *s == '+' || *s == '/' || *s == '=') {
                        if (++encoded > BOOK_ENTRY_MAX) fz_throw(ctx, FZ_ERROR_LIMIT, "OpenDocument inline image is too large");
                        fz_write_byte(ctx, out, *s);
                    }
                } else continue;
                fz_write_printf(ctx, out, "\" style=\"%s\"/>", css);
                break;
            }
        } else if (!strcmp(tag, "note")) {
            fz_xml *citation = fz_xml_find_down(x, "note-citation");
            if (citation) citation = fz_xml_down(citation);
            const char *cit = citation ? fz_xml_text(citation) : NULL;
            put_quoted(out, "<sup>", cit ? cit : "*", "</sup>", QUOTE_XML);
            if (w->notes) {
                struct odt_walk in = *w;
                in.out = w->notes; in.notes = NULL; in.size = 1;
                put_quoted(w->notes, "<div><sup>", cit ? cit : "*", "</sup>", QUOTE_XML);
                fz_xml *body = fz_xml_find_down(x, "note-body");
                if (body) odt_walk(&in, fz_xml_down(body));
                fz_write_string(ctx, w->notes, "</div>");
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
    fz_archive *zip = NULL, *bounded_zip = NULL;
    fz_xml *content = NULL, *styles = NULL, *meta = NULL;
    fz_buffer *raw = NULL, *html = NULL, *notes = NULL;
    fz_stream *stm = NULL;
    fz_output *body_out = NULL, *note_out = NULL;
    struct odt_styles odt = { .base = 12 };
    fz_var(zip); fz_var(bounded_zip); fz_var(body_out); fz_var(note_out); fz_var(content); fz_var(styles); fz_var(meta); fz_var(raw); fz_var(html); fz_var(notes); fz_var(stm); fz_var(odt);
    fz_try(ctx) {
        if (flat) {
            raw = read_bounded(ctx, fz_open_file(ctx, path), BOOK_ENTRY_MAX - 1);
            if (raw->len == raw->cap) fz_resize_buffer(ctx, raw, raw->len + 1);
            content = fz_parse_xml(ctx, raw, 1);
        } else {
            zip = fz_open_archive(ctx, path);
            if (fz_count_archive_entries(ctx, zip) > ARCHIVE_ENTRIES) fz_throw(ctx, FZ_ERROR_LIMIT, "Too many book archive entries");
            size_t left = BOOK_TABLES_MAX;
            const char *const entries[] = { "META-INF/manifest.xml", "content.xml", "styles.xml", "meta.xml" };
            fz_xml **xml[] = { NULL, &content, &styles, &meta };
            for (size_t i = 0; i < sizeof entries / sizeof *entries; i++) {
                fz_stream *entry = i == 1 ? fz_open_archive_entry(ctx, zip, entries[i]) : fz_try_open_archive_entry(ctx, zip, entries[i]);
                raw = read_bounded(ctx, entry, (left < BOOK_ENTRY_MAX ? left : BOOK_ENTRY_MAX) - (left != 0));
                if (!raw) continue;
                if (raw->cap >= left) fz_throw(ctx, FZ_ERROR_LIMIT, "Book XML exceeds the decoding limit");
                if (xml[i]) {
                    if (raw->len == raw->cap) fz_resize_buffer(ctx, raw, raw->len + 1);
                    *xml[i] = fz_parse_xml(ctx, raw, 1);
                } else if (memmem(raw->data, raw->len, "encryption-data", 15))
                    fz_throw(ctx, FZ_ERROR_UNSUPPORTED, "Encrypted OpenDocument files cannot be read");
                left -= raw->cap;
                fz_drop_buffer(ctx, raw); raw = NULL;
            }
            book_archive *arch = fz_new_derived_archive(ctx, NULL, book_archive);
            bounded_zip = &arch->super;
            arch->super.has_entry = book_has;
            arch->super.read_entry = book_read;
            arch->super.drop_archive = book_drop;
            arch->source = fz_keep_archive(ctx, zip);
        }
        fz_xml *root = fz_xml_root(content), *sroot = styles ? fz_xml_root(styles) : NULL, *mroot = meta ? fz_xml_root(meta) : root;
        html = fz_new_buffer(ctx, 65536);
        notes = fz_new_buffer(ctx, 1024);
        body_out = fz_new_output(ctx, 8192, html, book_write, NULL, NULL);
        note_out = fz_new_output(ctx, 8192, notes, book_write, NULL, NULL);
        fz_xml *stylesets[] = { sroot ? fz_xml_find_down(sroot, "styles") : NULL,
                                root ? fz_xml_find_down(root, "styles") : NULL, root ? fz_xml_find_down(root, "automatic-styles") : NULL };
        static const char *const odt_props[] = {
            "fo:font-weight", "fo:font-style", "fo:font-variant", "fo:text-transform", "fo:color", "fo:background-color",
            "fo:text-align", "fo:text-indent", "fo:line-height", "fo:margin", "fo:margin-top", "fo:margin-bottom",
            "fo:margin-left", "fo:margin-right", "fo:padding", "fo:padding-top", "fo:padding-bottom", "fo:padding-left",
            "fo:padding-right", "fo:border", "fo:border-top", "fo:border-bottom", "fo:border-left", "fo:border-right",
        };
        /* Named styles in precedence order; the default paragraph style supplies the base size. */
        for (size_t k = 0; k < sizeof stylesets / sizeof *stylesets; k++)
            for (fz_xml *x = stylesets[k] ? fz_xml_down(stylesets[k]) : NULL; x; x = fz_xml_next(x)) {
                enum odt_family family = ODT_NO_STYLE;
                int defaults = fz_xml_is_tag(x, "default-style");
                if (fz_xml_is_tag(x, "style")) {
                    const char *name = fz_xml_att(x, "style:family");
                    for (size_t j = 1; name && j < sizeof odt_families / sizeof *odt_families; j++)
                        if (!strcmp(name, odt_families[j])) { family = j; break; }
                } else if (fz_xml_is_tag(x, "list-style")) family = ODT_LIST;
                else if (defaults && fz_xml_att_eq(x, "style:family", "paragraph")) family = ODT_PARAGRAPH;
                if (!family) continue;
                struct odt_style *st = NULL;
                if (!defaults) {
                    const char *name = fz_xml_att(x, "style:name");
                    if (!name) continue;
                    fz_tree **root = &odt.family[family];
                    st = fz_tree_lookup(ctx, *root, name);
                    if (!st) {
                        st = fz_malloc_struct(ctx, struct odt_style);
                        fz_try(ctx) *root = fz_tree_insert(ctx, *root, name, st);
                        fz_catch(ctx) { fz_free(ctx, st); fz_rethrow(ctx); }
                    }
                    *st = (struct odt_style){ .parent = fz_xml_att(x, "style:parent-style-name") };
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
                    if (family == ODT_LIST) {
                        const char *l = fz_xml_att(p, "text:level"), *f = fz_xml_att(p, "style:num-format");
                        long level = l ? strtol(l, NULL, 10) : 0;
                        if (level >= 1 && level <= 10 && !strcmp(tag, "list-level-style-number")) st->num[level - 1] = f && *f ? f[0] : '1';
                        continue;
                    }
                    if (!strstr(tag, "-properties")) continue;
                    for (size_t i = 0; i < sizeof odt_props / sizeof *odt_props; i++)
                        odt_css(st->css, sizeof st->css, odt_props[i] + 3, fz_xml_att(p, odt_props[i]));
                    odt_css(st->css, sizeof st->css, "page-break-before", fz_xml_att(p, "fo:break-before"));
                    odt_css(st->css, sizeof st->css, "page-break-after", fz_xml_att(p, "fo:break-after"));
                    const char *u = fz_xml_att(p, "style:text-underline-style"), *l = fz_xml_att(p, "style:text-line-through-style");
                    int under = u && strcmp(u, "none"), through = l && strcmp(l, "none");
                    if (under || through)
                        odt_css(st->css, sizeof st->css, "text-decoration", under && through ? "underline line-through" : under ? "underline" : "line-through");
                    const char *pos = fz_xml_att(p, "style:text-position");
                    if (pos)
                        odt_css(st->css, sizeof st->css, "vertical-align", !strncmp(pos, "sub", 3) || pos[0] == '-' ? "sub" :
                                !strncmp(pos, "0%", 2) || !strcmp(pos, "0") ? "baseline" : "super");
                    if (size && strchr(size, '%')) st->pct = strtof(size, NULL) / 100;
                    else if (size) st->pt = pt;
                }
            }
        fz_xml *body = root ? fz_xml_find_down(root, "body") : NULL, *text = body ? fz_xml_find_down(body, "text") : NULL;
        if (!text) fz_throw(ctx, FZ_ERROR_FORMAT, "no text in this OpenDocument file");
        fz_xml *metadata = mroot ? fz_xml_find_down(mroot, "meta") : NULL, *title = metadata ? fz_xml_find_down(metadata, "title") : NULL;
        if (title) title = fz_xml_down(title);
        put_quoted(body_out, "<html xmlns=\"http://www.w3.org/1999/xhtml\"><head><title>",
                   title ? fz_xml_text(title) : NULL, "</title></head><body>", QUOTE_XML);
        struct odt_walk w = { body_out, note_out, bounded_zip, &odt, 1, NULL, 0, 0 };
        odt_walk(&w, fz_xml_down(text));
        fz_close_output(ctx, note_out);
        if (notes->len) { fz_write_string(ctx, body_out, "<hr/>"); fz_write_buffer(ctx, body_out, notes); }
        fz_write_string(ctx, body_out, "</body></html>");
        fz_close_output(ctx, body_out);
        stm = fz_open_buffer(ctx, html);
        /* Its pictures are read from the zip as the pages are laid out. */
        doc = fz_open_document_with_stream_and_dir(ctx, "application/xhtml+xml", stm, bounded_zip);
    }
    fz_always(ctx) {
        fz_drop_output(ctx, note_out); fz_drop_output(ctx, body_out); fz_drop_archive(ctx, bounded_zip);
        fz_drop_stream(ctx, stm); fz_drop_buffer(ctx, html); fz_drop_buffer(ctx, notes); fz_drop_buffer(ctx, raw);
        for (size_t i = 1; i < sizeof odt_families / sizeof *odt_families; i++) fz_drop_tree(ctx, odt.family[i], fz_free);
        fz_drop_xml(ctx, meta); fz_drop_xml(ctx, styles); fz_drop_xml(ctx, content); fz_drop_archive(ctx, zip);
    }
    fz_catch(ctx) fz_rethrow(ctx);
    base_copy_z(format, sizeof format, "OpenDocument text"); has_text = 1;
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
    int level, html;
    char *name;            /* raw label, with entities if html */
    char *path, *frag;     /* the page (NULL: none) and the place on it */
};

struct chm_book {
    const char *cp;
    struct chm_entry *toc;
    int ntoc, tcap;
    char **files;          /* the archive's, as chmlib lists them ("/dir/name") */
    int nfiles, fcap;
    int steps, list_error; /* traversal budget and enumeration failure */
    size_t names_size;
};

/* name ("dir/file", or "/dir/file") in the CHM: its unit in *ui. */
static int chm_find(struct chmFile *h, const char *name, struct chmUnitInfo *ui)
{
    struct chmUnitInfo unused;
    char path[CHM_MAX_PATHLEN + 1];
    return snprintf(path, sizeof path, "/%s", name + (name[0] == '/')) < (int)sizeof path &&
           chm_resolve_object(h, path, ui ? ui : &unused) == CHM_RESOLVE_SUCCESS;
}

static fz_buffer *chm_read(struct chmFile *h, const char *name, size_t *left)
{
    struct chmUnitInfo ui;
    if (!chm_find(h, name, &ui)) return NULL;
    if (*left < 16 || ui.length > BOOK_ENTRY_MAX - 2 || ui.length > *left - 2)
        fz_throw(ctx, FZ_ERROR_LIMIT, "%s: CHM entry or table budget exceeded", name);
    fz_buffer *b = fz_new_buffer(ctx, (size_t)ui.length + 2);
    *left -= b->cap;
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
    return chm_find(((chm_archive *)a)->chm, name, NULL);
}

static fz_buffer *chm_read_entry(fz_context *c, fz_archive *a, const char *name)
{
    chm_archive *arch = (chm_archive *)a;
    fz_buffer *b = NULL;
    /* The BOM wins; otherwise read the XML encoding or first meta charset.
     * After conversion, neutralize declarations so MuPDF won't re-convert. */
    fz_buffer *u = NULL;
    fz_var(b); fz_var(u);
    fz_try(c) {
        size_t left = book_room(0);
        b = chm_read(arch->chm, name, &left);
        if (b) book_budget.work_left -= b->len;
        for (int pass = 0; b && ext_is(extension(name), "htm html") && pass < 2; pass++) {
            fz_buffer *src = pass ? u : b;
            unsigned char *s;
            char *start = (char *)fz_string_from_buffer(c, src), *at = NULL;
            size_t n = fz_buffer_storage(c, src, &s);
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
            if (at) {
                at += strspn(at, "\"' ");
                size_t k = 0;
                while (k + 1 < sizeof enc && at[k] && (isalnum((unsigned char)at[k]) || strchr("-_.:", at[k]))) k++;
                memcpy(enc, at, k);
            }
            if (!enc[0] && !(n >= 3 && !memcmp(s, "\xEF\xBB\xBF", 3)) && base_utf8_valid(s, n)) break;
            size_t limit = book_room(b->cap);
            if (limit < 16) fz_throw(c, FZ_ERROR_LIMIT, "Book resources exceed the decoding limit");
            u = fz_new_buffer(c, 16);
            put_text(u, s, n, enc, arch->cp, limit - 1);
            if (u->len == u->cap) fz_resize_buffer(c, u, u->len + 1);
            book_budget.work_left -= u->len;
        }
        book_keep(u ? u : b);
    }
    fz_catch(c) {
        if (fz_caught(c) == FZ_ERROR_LIMIT) book_budget.exhausted = 1;
        fz_drop_buffer(c, u); fz_drop_buffer(c, b); fz_rethrow(c);
    }
    if (!u) return b;
    fz_drop_buffer(c, b);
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
    if (!*name) return;
    size_t n = strlen(name) + 1 + (url ? strlen(url) + 2 : 0);
    if (bk->ntoc == ARCHIVE_ENTRIES || n > ARCHIVE_NAMES - bk->names_size)
        fz_throw(ctx, FZ_ERROR_LIMIT, "Too many CHM contents entries or names");
    bk->names_size += n;
    bk->toc = fz_grow(ctx, bk->toc, &bk->tcap, bk->ntoc, sizeof *bk->toc);
    struct chm_entry *e = &bk->toc[bk->ntoc++];
    memset(e, 0, sizeof *e);
    e->level = level; e->html = html;
    e->name = fz_strdup(ctx, name);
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
    for (; off; off = uget(idx + off + 16, 4, 1)) {
        if ((uint64_t)off + 20 > ni) return 1;
        if (--bk->steps < 0 || level > 64) return 0;
        uint32_t flags = uget(idx + off + 4, 4, 1), index = uget(idx + off + 8, 4, 1);
        if (flags & 0x0C) {
            uint32_t title_off = index;
            const char *url = NULL;
            if (flags & 8) {
                if ((uint64_t)index * 16 + 12 > nt) return 0;
                title_off = uget(top + (size_t)index * 16 + 4, 4, 1);
                uint32_t u = uget(top + (size_t)index * 16 + 8, 4, 1);
                if ((uint64_t)u + 12 > nu) return 0;
                uint64_t off = (uint64_t)uget(tbl + u + 8, 4, 1) + 8;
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
            put_text(scratch[0], (const unsigned char *)name, strlen(name), NULL, bk->cp, BOOK_ENTRY_MAX - 1);
            if (url) {
                fz_clear_buffer(ctx, scratch[1]);
                put_text(scratch[1], (const unsigned char *)url, strlen(url), NULL, bk->cp, BOOK_ENTRY_MAX - 1);
                url = fz_string_from_buffer(ctx, scratch[1]);
            }
            chm_add(bk, level, fz_string_from_buffer(ctx, scratch[0]), 0, url);
        }
        if (flags & 4) {
            if ((uint64_t)off + 24 > ni) return 0;
            uint32_t child = uget(idx + off + 20, 4, 1);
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
        size_t n = strlen(ui->path) + 1;
        if (bk->nfiles == ARCHIVE_ENTRIES || n > ARCHIVE_NAMES - bk->names_size)
            fz_throw(ctx, FZ_ERROR_LIMIT, "Too many CHM file entries or names");
        bk->names_size += n;
        bk->files = fz_grow(ctx, bk->files, &bk->fcap, bk->nfiles, sizeof *bk->files);
        bk->files[bk->nfiles] = fz_strdup(ctx, ui->path);
        bk->nfiles++;
    }
    fz_catch(ctx) {
        bk->list_error = fz_caught(ctx);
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
    fz_output *opf_out = NULL, *ncx_out = NULL;
    fz_var(opf_out); fz_var(ncx_out);
    fz_buffer *b = NULL, *scratch[2] = {0}, *opf = NULL, *ncx = NULL, *t[5] = {0};
    fz_tree *seen = NULL;
    const char **pages = NULL;
    fz_var(bk); fz_var(chm); fz_var(made); fz_var(multi); fz_var(b); fz_var(scratch);
    fz_var(opf); fz_var(ncx); fz_var(t); fz_var(seen); fz_var(pages);
    fz_try(ctx) {
        chm = &fz_new_derived_archive(ctx, NULL, chm_archive)->super;
        chm->format = "chm"; chm->has_entry = chm_has_entry; chm->read_entry = chm_read_entry; chm->drop_archive = chm_drop_archive;
        chm_archive *arch = (chm_archive *)chm;
        struct chmFile *h = arch->chm = chm_open(path);
        if (!h) fz_throw(ctx, FZ_ERROR_FORMAT, "not a CHM file");
        char topics[CHM_MAX_PATHLEN + 1] = "", home[CHM_MAX_PATHLEN + 1] = "", chm_title[512] = "", hhc[CHM_MAX_PATHLEN + 1] = "";
        unsigned lcid = 0;
        unsigned char *s = NULL;
        size_t left = BOOK_TABLES_MAX;
        size_t n = (b = chm_read(h, "#SYSTEM", &left)) ? fz_buffer_storage(ctx, b, &s) : 0;
        for (size_t i = 4; i + 4 <= n;) {
            unsigned code = uget(s + i, 2, 1), len = uget(s + i + 2, 2, 1);
            const char *v = (const char *)s + i + 4;
            if (len > n - i - 4) break;
            int vlen = (int)strnlen(v, len);
            if (code == 0 && !topics[0]) snprintf(topics, sizeof topics, "%.*s", vlen, v);
            else if (code == 2) snprintf(home, sizeof home, "%.*s", vlen, v);
            else if (code == 3) snprintf(chm_title, sizeof chm_title, "%.*s", vlen, v);
            else if (code == 4 && len >= 2) lcid = uget(s + i + 4, 2, 1);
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
        for (size_t i = 0; i < sizeof codepages / sizeof *codepages; i++)
            if (codepages[i].id == (codepages[i].id > 0x3FF ? lcid : lcid & 0x3FF)) { cp = codepages[i].cp; break; }
        bk.cp = ((chm_archive *)chm)->cp = cp;
        if (!chm_enumerate(h, CHM_ENUMERATE_NORMAL | CHM_ENUMERATE_FILES, chm_list, &bk))
            fz_throw(ctx, bk.list_error == FZ_ERROR_LIMIT ? FZ_ERROR_LIMIT : FZ_ERROR_FORMAT, "Cannot list CHM files within the entry budget");
        if (!topics[0] && hhc[0] && chm_find(h, hhc, NULL)) base_copy_z(topics, sizeof topics, hhc);
        if (!topics[0] && chm_find(h, "toc.hhc", NULL)) base_copy_z(topics, sizeof topics, "toc.hhc");
        for (int i = 0; !topics[0] && i < bk.nfiles; i++)
            if (ext_is(extension(bk.files[i]), "hhc")) base_copy_z(topics, sizeof topics, bk.files[i]);
        fz_drop_buffer(ctx, b); b = NULL;
        int all = 1;
        for (size_t i = 0; i < 5; i++) all &= (t[i] = chm_read(h, tables[i], &left)) != NULL;
        scratch[0] = fz_new_buffer(ctx, 256);
        if (all && (n = fz_buffer_storage(ctx, t[CHM_TOCIDX], &s)) >= 4) {
            bk.steps = (int)(n / 20 + 1);
            if (bk.steps > ARCHIVE_ENTRIES) bk.steps = ARCHIVE_ENTRIES;
            scratch[1] = fz_new_buffer(ctx, 256);
            if (!chm_btoc(&bk, t, scratch, uget(s, 4, 1), 0))
                while (bk.ntoc) { struct chm_entry *e = &bk.toc[--bk.ntoc]; fz_free(ctx, e->name); fz_free(ctx, e->path); fz_free(ctx, e->frag); }
        }
        for (size_t i = 0; i < sizeof t / sizeof *t; i++) { fz_drop_buffer(ctx, t[i]); t[i] = NULL; }
        if (!bk.ntoc && topics[0] && (b = chm_read(h, topics, &left))) {
            n = fz_buffer_storage(ctx, b, &s);
            fz_clear_buffer(ctx, scratch[0]); put_text(scratch[0], s, n, NULL, bk.cp, BOOK_ENTRY_MAX - 1);
            char name[1024] = "", url[1024] = "";
            int depth = 0, root = -1, in = 0;
            for (const char *p = fz_string_from_buffer(ctx, scratch[0]); (p = strchr(p, '<')) != NULL;) {
                const char *tag = ++p, *end = p;
                while (*end && *end != '>') {
                    if (*end == '"' || *end == '\'') {
                        const char *q = strchr(end + 1, *end);
                        if (!q) q = strchr(end + 1, '>');
                        end = q ? q : end + strlen(end);
                        if (*end != '"' && *end != '\'') break;
                    }
                    end++;
                }
                size_t len = (size_t)(end - tag), w = 0;
                while (w < len && (isalnum((unsigned char)tag[w]) || tag[w] == '/')) w++;
                if (w == 6 && !strncasecmp(tag, "object", 6)) {
                    const size_t type_len = sizeof "text/sitemap" - 1;
                    in = 0; name[0] = url[0] = '\0';
                    for (size_t j = 0; !in && j + type_len <= len; j++) in = !strncasecmp(tag + j, "text/sitemap", type_len);
                } else if (w == 7 && !strncasecmp(tag, "/object", 7) && in) {
                    if (name[0] || url[0]) { if (root < 0) root = depth; chm_add(&bk, depth - root, name[0] ? name : url, 1, url); }
                    in = 0;
                } else if (w == 5 && !strncasecmp(tag, "param", 5) && in) {
                    char param[32] = "", value[1024] = "", *dst[] = { param, value };
                    const size_t cap[] = { sizeof param, sizeof value };
                    const char *const attr[] = { "name", "value" };
                    int found = 0;
                    for (int a = 0; a < 2; a++) {
                        size_t an = strlen(attr[a]);
                        for (size_t j = 1; j + an < len; j++) {
                            if (strncasecmp(tag + j, attr[a], an) || tag[j + an] != '=' || isalnum((unsigned char)tag[j - 1])) continue;
                            const char *sv = tag + j + an + 1;
                            char quote = sv < end && (*sv == '"' || *sv == '\'') ? *sv++ : 0;
                            size_t k = 0;
                            for (; sv < end && (quote ? *sv != quote : !isspace((unsigned char)*sv)) && k + 1 < cap[a]; sv++) dst[a][k++] = *sv;
                            dst[a][k] = '\0'; found++; break;
                        }
                        if (found != a + 1) break;
                    }
                    if (found == 2) {
                        if ((!strcasecmp(param, "name") || !strcasecmp(param, "keyword")) && value[0]) base_copy_z(name, sizeof name, value);
                        else if (!strcasecmp(param, "local") && !url[0]) base_copy_z(url, sizeof url, value);
                    }
                } else if (w == 2 && !strncasecmp(tag, "ul", 2)) { if (depth < 256) depth++; }
                else if (w == 3 && !strncasecmp(tag, "/ul", 3)) { if (--depth < (root < 0 ? 0 : root)) depth = root < 0 ? 0 : root; }
                if (!*end) break;
                p = end + 1;
            }
        }
        char *hp = home + strspn(home, "/"); hp[strcspn(hp, "#")] = '\0';
        int ntoc = bk.ntoc, chm_pages = 0;
        size_t candidates = (size_t)ntoc + 1 + (size_t)bk.nfiles;
        pages = fz_malloc_array(ctx, candidates, const char *);
        for (size_t i = 0; i < candidates; i++) {
            const char *p = i < (size_t)ntoc ? bk.toc[i].path : i == (size_t)ntoc ? hp : bk.files[i - ntoc - 1] + 1;
            if (!p || (i >= (size_t)ntoc && !ext_is(extension(p), "htm html")) || (i <= (size_t)ntoc && !chm_find(h, p, NULL))) continue;
            char key[CHM_MAX_PATHLEN + 1];
            size_t j = 0;
            for (; p[j] && j + 1 < sizeof key; j++) key[j] = (char)tolower((unsigned char)p[j]);
            key[j] = '\0';
            if (!key[0] || fz_tree_lookup(ctx, seen, key)) continue;
            seen = fz_tree_insert(ctx, seen, key, &bk);
            pages[chm_pages++] = p;
        }
        if (!chm_pages) fz_throw(ctx, FZ_ERROR_FORMAT, "no pages in this CHM file");
        opf = fz_new_buffer(ctx, 1024);
        ncx = fz_new_buffer(ctx, 1024);
        opf_out = fz_new_output(ctx, 8192, opf, book_write, NULL, NULL);
        ncx_out = fz_new_output(ctx, 8192, ncx, book_write, NULL, NULL);
        fz_write_string(ctx, opf_out, "<?xml version=\"1.0\" encoding=\"UTF-8\"?><package xmlns=\"http://www.idpf.org/2007/opf\" "
                         "version=\"2.0\"><metadata xmlns:dc=\"http://purl.org/dc/elements/1.1/\">");
        if (chm_title[0]) {
            fz_clear_buffer(ctx, scratch[0]); put_text(scratch[0], (const unsigned char *)chm_title, strlen(chm_title), NULL, bk.cp, BOOK_ENTRY_MAX - 1);
            put_quoted(opf_out, "<dc:title>", fz_string_from_buffer(ctx, scratch[0]), "</dc:title>", QUOTE_XML);
        }
        fz_write_string(ctx, opf_out, "</metadata><manifest><item id=\"ncx\" href=\"" CHM_NCX "\" media-type=\"application/x-dtbncx+xml\"/>");
        fz_write_string(ctx, ncx_out, "<?xml version=\"1.0\" encoding=\"UTF-8\"?><ncx xmlns=\"http://www.daisy.org/z3986/2005/ncx/\" version=\"2005-1\"><navMap>");
        int open = 0;
        for (size_t i = 0; i < (size_t)chm_pages + (size_t)ntoc; i++) {
            fz_output *out = opf_out;
            const char *parts[2] = { NULL, NULL }, *suffix = "\" media-type=\"application/xhtml+xml\"/>";
            if (i < (size_t)chm_pages) { fz_write_printf(ctx, opf_out, "<item id=\"p%d\" href=\"", (int)i); parts[0] = pages[i]; }
            else {
                struct chm_entry *entry = &bk.toc[i - chm_pages];
                int level = entry->level < open ? entry->level : open;
                for (; open > level; open--) fz_write_string(ctx, ncx_out, "</navPoint>");
                put_quoted(ncx_out, "<navPoint><navLabel><text>", entry->name, "</text></navLabel><content src=\"",
                           entry->html ? QUOTE_CHM_HTML : QUOTE_CHM_TEXT);
                out = ncx_out; suffix = "\"/>"; parts[0] = entry->path; parts[1] = entry->frag; open++;
            }
            for (int j = 0; j < 2 && parts[j]; j++) {
                if (j) fz_write_byte(ctx, out, '#');
                for (const char *pt = parts[j]; *pt;) {
                    char chunk[256], encoded[3 * (sizeof chunk - 1) + 1];
                    size_t cn = strnlen(pt, sizeof chunk - 1);
                    memcpy(chunk, pt, cn); chunk[cn] = '\0';
                    (void)base_percent_path_encode(chunk, encoded, sizeof encoded);
                    fz_write_string(ctx, out, encoded); pt += cn;
                }
            }
            fz_write_string(ctx, out, suffix);
        }
        fz_write_string(ctx, opf_out, "</manifest><spine toc=\"ncx\">");
        for (int i = 0; i < chm_pages; i++) fz_write_printf(ctx, opf_out, "<itemref idref=\"p%d\"/>", i);
        fz_write_string(ctx, opf_out, "</spine></package>");
        for (; open > 0; open--) fz_write_string(ctx, ncx_out, "</navPoint>");
        fz_write_string(ctx, ncx_out, "</navMap></ncx>");
        fz_close_output(ctx, opf_out); fz_close_output(ctx, ncx_out);
        made = fz_new_tree_archive(ctx, NULL);
        fz_tree_archive_add_data(ctx, made, "META-INF/container.xml", container, sizeof container - 1);
        fz_tree_archive_add_buffer(ctx, made, CHM_OPF, opf); fz_tree_archive_add_buffer(ctx, made, CHM_NCX, ncx);
        multi = fz_new_multi_archive(ctx);
        fz_mount_multi_archive(ctx, multi, chm, NULL); fz_mount_multi_archive(ctx, multi, made, NULL);
        doc = epub_document_handler.open(ctx, &epub_document_handler, NULL, NULL, multi, NULL);
    }
    fz_always(ctx) {
        fz_drop_output(ctx, opf_out); fz_drop_output(ctx, ncx_out);
        fz_drop_archive(ctx, multi); fz_drop_archive(ctx, made); fz_drop_archive(ctx, chm);
        fz_drop_buffer(ctx, b); fz_drop_buffer(ctx, opf); fz_drop_buffer(ctx, ncx);
        fz_drop_buffer(ctx, scratch[0]); fz_drop_buffer(ctx, scratch[1]);
        for (int i = 0; i < 5; i++) fz_drop_buffer(ctx, t[i]);
        fz_drop_tree(ctx, seen, NULL); fz_free(ctx, pages);
        while (bk.ntoc) { struct chm_entry *e = &bk.toc[--bk.ntoc]; fz_free(ctx, e->name); fz_free(ctx, e->path); fz_free(ctx, e->frag); }
        fz_free(ctx, bk.toc);
        for (int i = 0; i < bk.nfiles; i++) fz_free(ctx, bk.files[i]);
        fz_free(ctx, bk.files);
    }
    fz_catch(ctx) fz_rethrow(ctx);
    base_copy_z(format, sizeof format, "CHM"); has_text = 1;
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
        book_check();
        if (npages > VIEW_MAX_PAGES) fz_throw(ctx, FZ_ERROR_LIMIT, "More than %d pages", VIEW_MAX_PAGES);
        if (fz_lookup_metadata(ctx, doc, FZ_META_INFO_TITLE, v, sizeof v) > 0 && v[0]) vp_copy_text(title, sizeof title, v, 1);
        fz_outline *ol = fz_load_outline(ctx, doc);
        if (ol) r->flags |= VIEW_HAS_OUTLINE;
        fz_drop_outline(ctx, ol);
        int count = 0;
        embedded(-1, &count, NULL);
        if (count) r->flags |= VIEW_HAS_EMBEDDED;
    } else if (kind == DJVU) {
        miniexp_t e = djvu_expr(VIEW_OUTLINE, 0);
        if (miniexp_consp(e) && miniexp_consp(miniexp_cdr(e))) r->flags |= VIEW_HAS_OUTLINE;
        ddjvu_miniexp_release(djvu_doc, e);
    } else if (kind == PS) {
        const char *t = spectre_document_get_title(ps);
        if (t && *t) vp_copy_text(title, sizeof title, t, 1);
    }
    if (npages <= 0) fz_throw(ctx, FZ_ERROR_FORMAT, "no pages");
    if (npages > VIEW_MAX_PAGES) fz_throw(ctx, FZ_ERROR_LIMIT, "More than %d pages", VIEW_MAX_PAGES);
    if (has_text) r->flags |= VIEW_HAS_TEXT;
    if (comic) r->flags |= VIEW_HAS_NAMES;
    else if (!strcmp(format, "Image") || !strcmp(format, "TIFF")) r->flags |= VIEW_IS_IMAGE;
    r->pages = npages;
    snprintf(r->text, sizeof r->text, "%s\t%s", format, title);
}

static int markdown_available(void)
{
    static int available = -1;
    if (available < 0) {
        void (*register_extensions)(void) = dlsym(RTLD_DEFAULT, "cmark_gfm_core_extensions_ensure_registered");
        void *(*find_extension)(const char *) = dlsym(RTLD_DEFAULT, "cmark_find_syntax_extension");
        if (register_extensions && find_extension) {
            register_extensions();
            available = find_extension("autoheaderid") != NULL;
        } else available = 1;
    }
    return available;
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
    base_copy_z(open_path, sizeof open_path, path);
    base_copy_z(name, sizeof name, open_path);
    vp_copy_text(title, sizeof title, basename(path), 1);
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
        if (!a) fz_throw(ctx, FZ_ERROR_SYSTEM, "Cannot allocate archive reader");
        fz_try(ctx) {
            struct archive_entry *ae;
            archive_read_support_filter_gzip(a);
            archive_read_support_filter_bzip2(a);
            archive_read_support_format_raw(a);
            if (archive_read_open_filename(a, path, 32768) != ARCHIVE_OK || archive_read_next_header(a, &ae) != ARCHIVE_OK)
                fz_throw(ctx, FZ_ERROR_FORMAT, "Cannot unpack %s: %s", path, archive_error_string(a));
            data_fd = memfd_create("view-render-data", MFD_CLOEXEC);
            if (data_fd < 0) throw_errno(errno, "create unpacked file");
            unpack(ctx, NULL, a, MAX_UNPACKED, NULL, data_fd);
        }
        fz_always(ctx) archive_read_free(a);
        fz_catch(ctx) fz_rethrow(ctx);
        snprintf(fdpath, sizeof fdpath, "/proc/self/fd/%d", data_fd);
        path = fdpath;
        char *dot = strrchr(name, '.');
        if (dot && ext_is(dot + 1, "gz bz2 bz gzip")) *dot = '\0';
        if ((n = pread(data_fd, m, sizeof m, 0)) < 0) n = 0;
    }

    /* Pick a generator by the file's type, as Okular does. */
    size_t un = (size_t)n;
    const char *e = extension(name);
    int fb2 = strlen(name) > 8 && !strcasecmp(name + strlen(name) - 8, ".fb2.zip");
    /* OpenDocument, OpenRaster and Krita identify themselves by a stored
     * first entry named mimetype, immediately followed by the next header. */
    enum { ZIP_OTHER, ZIP_ODT, ZIP_IMAGE } zip_type = ZIP_OTHER;
    if (un >= 40 && !memcmp(m, "PK\003\004", 4) && !m[8] && !m[9] && m[26] == 8 && !m[27] && !m[28] && !m[29] &&
        !memcmp(m + 30, "mimetype", 8)) {
        const char *const types[] = { ODT_TYPE, "image/openraster", "application/x-krita" };
        uint32_t size = uget(m + 22, 4, 1);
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
    if (S_ISDIR(st.st_mode)) open_comic(path, COMIC_DIR, q->mode);
    else if (un >= 8 && !memcmp(m, "AT&TFORM", 8)) open_special(path, r, DJVU);
    else if ((un >= 2 && !memcmp(m, "%!", 2)) || (un >= 4 && !memcmp(m, "\xC5\xD0\xD3\xC6", 4))) open_special(path, r, PS);
    else if (un >= 2 && m[0] == 0xF7 && m[1] == 0x02) open_special(path, r, MUPDF);
    else if ((un >= 6 && !memcmp(m, "Rar!\x1A\x07", 6)) || (un >= 6 && !memcmp(m, "7z\xBC\xAF\x27\x1C", 6)))
        open_comic(path, COMIC_LIBARCHIVE, q->mode);
    else if (zip_type == ZIP_IMAGE || ext_is(e, "ora kra krz") || (zip_type == ZIP_OTHER && fb2)) {
        fb2 = zip_type != ZIP_IMAGE && fb2;
        fz_archive *zip = fz_open_archive(ctx, path);
        fz_buffer *b = NULL;
        fz_var(b);
        fz_try(ctx) {
            if (!fb2) b = fz_try_read_archive_entry(ctx, zip, "mergedimage.png");
            else for (int i = 0, ne = fz_count_archive_entries(ctx, zip); i < ne && !b; i++) {
                const char *entry = fz_list_archive_entry(ctx, zip, i);
                if (entry && !strcasecmp(extension(entry), "fb2")) b = fz_read_archive_entry(ctx, zip, entry);
            }
            if (!b) fz_throw(ctx, FZ_ERROR_FORMAT, "%s", fb2 ? "no .fb2 file in this zip" : "no merged image (mergedimage.png) in this file");
            doc = fz_open_document_with_buffer(ctx, fb2 ? "fb2" : "png", b);
        }
        fz_always(ctx) { fz_drop_buffer(ctx, b); fz_drop_archive(ctx, zip); }
        fz_catch(ctx) fz_rethrow(ctx);
        base_copy_z(format, sizeof format, fb2 ? "FictionBook" : "Image"); has_text = fb2;
    } else if (zip_type == ZIP_ODT || ext_is(e, "odt")) open_odt(path, 0);
    else if (ext_is(e, "fodt") || (un >= 5 && !memcmp(m, "<?xml", 5) && memmem(m, un, "office:mimetype=\"" ODT_TYPE "\"", sizeof "office:mimetype=\"" ODT_TYPE "\"" - 1)))
        open_odt(path, 1);
    else if ((un >= 4 && !memcmp(m, "ITSF", 4)) || ext_is(e, "chm")) open_chm(path);
    else if (image_type(m, un, name) != IMAGE_OTHER || magick_coder(m, un, NULL)) open_converted(path, name, CONV_IMAGE);
    else if ((un >= 64 && !memcmp(m, FAX_MAGIC, sizeof FAX_MAGIC - 1)) || ext_is(e, "g3 fax"))
        open_converted(path, name, ext_is(e, "g3") ? CONV_G3 : CONV_G4);
    else if (ext_is(e, "txt")) open_converted(path, name, CONV_TEXT);
    else {
        /* Markdown by its names (text/markdown's), not by MuPDF's guess from '#'. */
        int md = ext_is(e, "md markdown mkd mdown mkdn");
        fz_stream *stm = fz_open_file(ctx, path);
        fz_archive *dir = NULL;
        const fz_document_handler *h = NULL;
        fz_var(h);
        fz_var(dir);
        fz_try(ctx) {
            h = md ? markdown_available() ? &md_document_handler : &txt_document_handler
                   : fz_recognize_document_stream_content(ctx, stm, name);
            if (md && h == &txt_document_handler) r->flags |= VIEW_MARKDOWN_FALLBACK;
            if (h == &md_document_handler && !md) h = &txt_document_handler;
            if (h == &md_document_handler && data_fd < 0) {
                char folder[PATH_MAX];
                if (base_path_parent(path, folder, sizeof folder) < 0) throw_errno(errno, "cannot resolve the Markdown directory");
                dir = fz_open_directory(ctx, folder);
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
                base_copy_z(format, sizeof format, label);
            }
        }
        fz_always(ctx) { fz_drop_archive(ctx, dir); fz_drop_stream(ctx, stm); }
        fz_catch(ctx) {
            if (!md || fz_caught(ctx) != FZ_ERROR_LIBRARY || strcmp(fz_caught_message(ctx), "cmark autoheaderid extension not found")) fz_rethrow(ctx);
            (void)fz_convert_error(ctx, NULL);
            h = &txt_document_handler;
            r->flags |= VIEW_MARKDOWN_FALLBACK;
        }
        if (!doc) {
            if (h == &cbz_document_handler) open_comic(path, COMIC_MUPDF, q->mode);
            else if (h == &txt_document_handler) open_converted(path, name, CONV_TEXT);
            else if (ext_is(e, "ps eps")) open_special(path, r, PS);
            else if (ext_is(e, "djvu djv")) open_special(path, r, DJVU);
            else if (ext_is(e, "dvi")) open_special(path, r, MUPDF);
            else if (ext_is(e, VIEW_ARCHIVE_EXTS)) open_comic(path, COMIC_LIBARCHIVE, q->mode);
            else if (magick_coder(NULL, 0, e)) open_converted(path, name, CONV_IMAGE);
            else if ((un >= 2 && (uget(m, 2, 0) == 0xFFFE || uget(m, 2, 0) == 0xFEFF)) || (un > 0 && !memchr(m, 0, un)))
                open_converted(path, name, CONV_TEXT);
            else fail(r, ENOTSUP, "Unknown file type");
        }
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
    struct view_request bbox;
    int bounds_only = q->op == VIEW_BBOX;
    if (bounds_only) {
        bbox = (struct view_request){ .page = q->page, .zoom = isfinite(q->zoom) && q->zoom > 0 ? q->zoom : 1 };
        q = &bbox;
    }
    fz_var(q);
    float pw, ph;
    SpectrePage *p = page_size(q->page, &pw, &ph, 1);
    int W = 0, H = 0, turned = q->rotate % 180 != 0;
    fz_irect a = { 0 };
    if (!(q->zoom > 0 && pw > 0 && ph > 0) || !isfinite(q->zoom) || pw * q->zoom > 1e6f || ph * q->zoom > 1e6f)
        fail(r, EINVAL, "Bad zoom");
    else if (q->rotate % 90 || q->rotate < 0 || q->rotate >= 360)
        fail(r, EINVAL, "Bad rotation");
    else {
        int w = (int)(pw * q->zoom + 0.5f), h = (int)(ph * q->zoom + 0.5f);
        if (w < 1) { w = 1; } if (h < 1) { h = 1; }
        W = turned ? h : w; H = turned ? w : h;
        if (q->w == 0) a = (fz_irect){ 0, 0, W, H };
        else if (q->x < 0 || q->y < 0 || q->w < 0 || q->h <= 0 || q->x >= W || q->y >= H)
            fail(r, EINVAL, "The area is outside the page");
        else a = (fz_irect){ q->x, q->y, q->x + (q->w < W - q->x ? q->w : W - q->x), q->y + (q->h < H - q->y ? q->h : H - q->y) };
        if ((uint64_t)(a.x1 - a.x0) * (uint64_t)(a.y1 - a.y0) > VIEW_MAX_PIXELS)
            fail(r, EFBIG, "More than %u pixels", VIEW_MAX_PIXELS);
    }
    if (r->status) { if (p) spectre_page_free(p); return; }
    int width = a.x1 - a.x0, height = a.y1 - a.y0;
    if (!bounds_only) { r->w = width; r->h = height; }
    o->size = (size_t)width * height * 4;
    o->fd = base_memfd_create_mapped("view-render", o->size, &o->map);
    if (o->fd < 0) {
        int err = errno;
        if (p) spectre_page_free(p);
        throw_errno(err, "create pixel buffer");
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
        ddjvu_rect_t prect = { 0, 0, (unsigned)W, (unsigned)H }, rrect = { a.x0, a.y0, (unsigned)width, (unsigned)height };
        if (!ddjvu_page_render(pg, DDJVU_RENDER_COLOR, &prect, &rrect, fmt, (unsigned long)width * 4, (char *)px))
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
                px[(size_t)(Y - a.y0) * width + (X - a.x0)] = row[x - u.x0] & 0xFFFFFF;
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
    if (bounds_only) {
        fz_irect b = {width, height, 0, 0};
        for (int y = 0; y < height; y++) for (int x = 0; x < width; x++) {
            if ((px[(size_t)y * width + x] & 0xFFFFFF) == 0xFFFFFF) continue;
            if (x < b.x0) b.x0 = x;
            if (y < b.y0) b.y0 = y;
            if (x >= b.x1) b.x1 = x + 1;
            if (y >= b.y1) b.y1 = y + 1;
        }
        munmap(o->map, o->size); close(o->fd); *o = (struct out){ .fd = -1 };
        if (b.x1 > b.x0 && b.y1 > b.y0) {
            struct view_rect rect = { b.x0 / (float)width, b.y0 / (float)height,
                (b.x1 - 1) / (float)width, (b.y1 - 1) / (float)height, 0 };
            o->buf = fz_new_buffer(ctx, sizeof rect); fz_append_data(ctx, o->buf, &rect, sizeof rect);
        }
    }
}

static void save_attachment(int index, int fd, struct view_reply *r)
{
    int count;
    pdf_obj *fs = embedded(index, &count, NULL);
    if (!fs) { fail(r, ENOENT, "No embedded file %d", index); return; }
    fz_buffer *b = NULL;
    fz_var(b);
    fz_try(ctx) {
        b = pdf_load_embedded_file_contents(ctx, fs);
        if (base_write_all(fd, b->data, b->len, 0) < 0) throw_errno(errno, "write attachment");
    }
    fz_always(ctx) { fz_drop_buffer(ctx, b); pdf_drop_obj(ctx, fs); }
    fz_catch(ctx) fz_rethrow(ctx);
}

/* Document-level operations shared across kinds: PAGE, BBOX, INFO, META,
 * EXPORT, EMBEDDED, SAVE, LAYOUT, MARK, FIND_MARK, RESOLVE. */
static void op_misc(const struct view_request *q, struct view_reply *r, struct out *o)
{
    switch (q->op) {
    case VIEW_INFO: {
        o->buf = fz_new_buffer(ctx, 1024);
        put_info(o->buf, "Format", format);
        static const struct { const char *label, *pdf, *djvu; const char *(*ps)(SpectreDocument *); int date; } keys[] = {
            { "Title", FZ_META_INFO_TITLE, "title", spectre_document_get_title, 0 },
            { "Author", FZ_META_INFO_AUTHOR, "author", spectre_document_get_for, 0 },
            { "Subject", FZ_META_INFO_SUBJECT, "subject", NULL, 0 },
            { "Keywords", FZ_META_INFO_KEYWORDS, "keywords", NULL, 0 },
            { "Creator", FZ_META_INFO_CREATOR, "creator", spectre_document_get_creator, 0 },
            { "Producer", FZ_META_INFO_PRODUCER, "producer", NULL, 0 },
            { "Created", FZ_META_INFO_CREATIONDATE, "creationdate", spectre_document_get_creation_date, 1 },
            { "Modified", FZ_META_INFO_MODIFICATIONDATE, "moddate", NULL, 1 },
            { "Encryption", FZ_META_ENCRYPTION, NULL, NULL, 0 },
            { "Document type", NULL, NULL, spectre_document_get_format, 0 },
        };
        miniexp_t anno = kind == DJVU ? djvu_expr(VIEW_INFO, 0) : miniexp_nil;
        miniexp_t *names = kind == DJVU ? ddjvu_anno_get_metadata_keys(anno) : NULL;
        char v[1024], date[64];
        fz_try(ctx) {
            for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) {
                if (kind == MUPDF && keys[i].pdf && fz_lookup_metadata(ctx, doc, keys[i].pdf, v, sizeof v) > 0) {
                    if (keys[i].date && v[0]) format_pdf_date(date, sizeof date, v);
                    put_info(o->buf, keys[i].label, keys[i].date && v[0] ? date : v);
                } else if (kind == DJVU && keys[i].djvu) {
                    for (int k = 0; names && names[k]; k++)
                        if (!strcasecmp(miniexp_to_name(names[k]), keys[i].djvu)) put_info(o->buf, keys[i].label, ddjvu_anno_get_metadata(anno, names[k]));
                } else if (kind == PS && keys[i].ps) put_info(o->buf, keys[i].label, keys[i].ps(ps));
            }
        }
        fz_always(ctx) { free(names); if (kind == DJVU) ddjvu_miniexp_release(djvu_doc, anno); }
        fz_catch(ctx) fz_rethrow(ctx);
        if (kind == MUPDF && fz_lookup_metadata(ctx, doc, FZ_META_FORMAT, v, sizeof v) > 0 && strcmp(v, format)) put_info(o->buf, "Version", v);
        if (kind == DJVU) fz_append_printf(ctx, o->buf, "Resolution\t%d dpi\n", djvu_info(0).dpi);
        int level = kind == PS ? spectre_document_get_language_level(ps) : 0;
        if (level > 0) fz_append_printf(ctx, o->buf, "Language level\t%d\n", level);
        fz_append_printf(ctx, o->buf, "Pages\t%d\n", npages);
        float pw, ph;
        page_size(0, &pw, &ph, 0);
        fz_append_printf(ctx, o->buf, "Page size\t%.0f x %.0f points (%.0f x %.0f mm)\n", pw, ph, pw * 25.4f / 72, ph * 25.4f / 72);
        pdf_document *pdf = kind == MUPDF ? pdf_specifics(ctx, doc) : NULL;
        if (pdf) {
            pdf_mark_bits *seen = pdf_new_mark_bits(ctx, pdf);
            fz_try(ctx) {
                for (int i = 0; i < npages; i++) {
                    pdf_obj *res = pdf_dict_get_inheritable(ctx, pdf_lookup_page_obj(ctx, pdf, i), PDF_NAME(Resources));
                    if (!pdf_mark_bits_set(ctx, seen, res)) scan_resources(o->buf, res, seen, 0);
                }
            }
            fz_always(ctx) pdf_drop_mark_bits(ctx, seen);
            fz_catch(ctx) fz_rethrow(ctx);
        }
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
        for (size_t i = 0; i < 3; i++) if (strlen(dates[i]) >= 10 && dates[i][4] == ':' && dates[i][7] == ':') dates[i][4] = dates[i][7] = '-';
        o->buf = fz_new_buffer(ctx, 512);
        put_info(o->buf, "Name", basename(name));
        if (info.size >= 0) fz_append_printf(ctx, o->buf, "File Size\t%lld\n", (long long)info.size);
        put_info(o->buf, "Date Modified", v);
        if (!w) {
            fz_try(ctx) { load_page(q->page); w = (int)lroundf((page_box.x1 - page_box.x0) * 96 / 72); h = (int)lroundf((page_box.y1 - page_box.y0) * 96 / 72); }
            fz_catch(ctx) fz_report_error(ctx);
        }
        if (comic && page && page_no == q->page) {
            fz_image *image = ((comic_page *)page)->image;
            uint8_t turn = fz_image_orientation(ctx, image);
            w = turn > 4 ? image->h : image->w; h = turn > 4 ? image->w : image->h;
        }
        if (w > 0 && h > 0) fz_append_printf(ctx, o->buf, "Image Size\t%dx%d\n", w, h);
        put_info(o->buf, "Exif.Photo.DateTimeOriginal", info.x.date); put_info(o->buf, "Exif.Image.DateTime", info.x.date_file);
        put_info(o->buf, "Exif.Image.Make", info.x.make); put_info(o->buf, "Exif.Image.Model", info.x.model);
        if (info.x.exposure > 0) {
            if (info.x.exposure < 1) snprintf(v, sizeof v, "1/%.0f s", 1 / info.x.exposure); else snprintf(v, sizeof v, "%.1f s", info.x.exposure);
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
        if (kind == DJVU) { djvu_text(q->page); if (dtext.count) r->flags |= VIEW_HAS_TEXT; }
        else if (kind == MUPDF && has_text) {
            fz_stext_page *t = load_text(q->page);
            for (fz_stext_block *b = t->first_block; b && !(r->flags & VIEW_HAS_TEXT); b = b->next)
                if (b->type == FZ_STEXT_BLOCK_TEXT)
                    for (fz_stext_line *l = b->u.t.first_line; l; l = l->next)
                        if (l->first_char) { r->flags |= VIEW_HAS_TEXT; break; }
        }
        break;
    case VIEW_EXPORT:
        o->buf = fz_new_buffer(ctx, 4096);
        for (int i = 0; i < npages; i++) {
            if (i > 0) fz_append_byte(ctx, o->buf, '\f');
            if (kind == DJVU) { djvu_text(i); djvu_join(o->buf, 0, dtext.count - 1); if (dtext.count) fz_append_byte(ctx, o->buf, '\n'); }
            else if (kind == MUPDF && has_text) {
                fz_buffer *b = fz_new_buffer_from_stext_page(ctx, load_text(i));
                fz_try(ctx) fz_append_buffer(ctx, o->buf, b);
                fz_always(ctx) fz_drop_buffer(ctx, b);
                fz_catch(ctx) fz_rethrow(ctx);
            }
        }
        break;
    case VIEW_EMBEDDED: o->buf = fz_new_buffer(ctx, 256); embedded(-1, &r->count, o->buf); break;
    case VIEW_LAYOUT: case VIEW_MARK: case VIEW_FIND_MARK: {
        if (kind != MUPDF || !fz_is_document_reflowable(ctx, doc)) { fail(r, EINVAL, "This document is not reflowable"); break; }
        if (q->op == VIEW_LAYOUT) {
            float w = doc->layout_w, h = doc->layout_h, em = doc->layout_em;
            int pages = 0;
            fz_var(pages);
            fz_try(ctx) {
                if (!(q->ax > 0 && q->ay > 0 && q->bx > 0) || !isfinite(q->ax) || !isfinite(q->ay) || !isfinite(q->bx))
                    fz_throw(ctx, FZ_ERROR_ARGUMENT, "Bad layout");
                int n = q->page < 0 ? 0 : q->page >= npages ? npages - 1 : q->page;
                fz_bookmark mark = fz_make_bookmark(ctx, doc, fz_location_from_page_number(ctx, doc, n));
                load_page(-1);
#ifdef VIEW_RENDER_TEST
                if (q->mode > 0 && q->mode < BOOK_WORK_MAX) {
                    book_budget.exhausted = 1; /* discard the old cached chapters */
                    book_reset();
                    book_budget.work_left = (size_t)q->mode;
                }
#endif
                fz_layout_document(ctx, doc, q->ax, q->ay, q->bx);
                pages = fz_count_pages(ctx, doc);
                book_check();
                if (pages < 1) fz_throw(ctx, FZ_ERROR_FORMAT, "no pages");
                if (pages > VIEW_MAX_PAGES) fz_throw(ctx, FZ_ERROR_LIMIT, "More than %d pages", VIEW_MAX_PAGES);
                r->page = fz_page_number_from_location(ctx, doc, fz_lookup_bookmark(ctx, doc, mark));
                book_check();
            }
            fz_catch(ctx) {
                char why[VIEW_TEXT];
                base_copy_z(why, sizeof why, fz_convert_error(ctx, NULL));
                book_reset();
                fz_try(ctx) {
                    load_page(-1);
                    fz_layout_document(ctx, doc, w, h, em);
                    if (fz_count_pages(ctx, doc) != npages) fz_throw(ctx, FZ_ERROR_FORMAT, "page count changed");
                    book_check();
                }
                fz_catch(ctx) {
                    fz_report_error(ctx);
                    close_document();
                    fz_throw(ctx, FZ_ERROR_FORMAT, "Cannot restore the previous layout: %s", why);
                }
                fail(r, VIEW_LAYOUT_RESTORED, "%s", why);
                break;
            }
            r->pages = npages = pages;
            open_w = q->ax; open_h = q->ay; open_em = q->bx;
            if (r->page < 0 || r->page >= npages) r->page = 0;
        } else if (q->op == VIEW_MARK) {
            fz_bookmark mark = fz_make_bookmark(ctx, doc, fz_location_from_page_number(ctx, doc, q->page));
            snprintf(r->text, sizeof r->text, "%lld", (long long)mark); r->page = q->page;
        } else {
            char *end; errno = 0;
            long long mark = strtoll(q->text, &end, 10);
            if (errno || end == q->text || *end) { fail(r, EINVAL, "Bad bookmark"); break; }
            r->page = fz_page_number_from_location(ctx, doc, fz_lookup_bookmark(ctx, doc, (fz_bookmark)mark));
            if (r->page < 0 || r->page >= npages) fail(r, ENOENT, "The bookmark is not in the document");
        }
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
    size_t record_size;
} ops[] = {
    [VIEW_PAGE] = { op_misc, 1, 0, 0, 0 },
    [VIEW_RENDER] = { render_page, 1, 0, 1, 0 },
    [VIEW_BBOX] = { render_page, 1, 0, 1, sizeof(struct view_rect) },
    [VIEW_SEARCH] = { query_page, 1, 1, 1, sizeof(struct view_rect) },
    [VIEW_SELECT] = { query_page, 1, 1, 0, 0 },
    [VIEW_WORDS] = { query_page, 1, 1, 0, 0 },
    [VIEW_LINKS] = { query_page, 1, 0, 0, sizeof(struct view_link) },
    [VIEW_OUTLINE] = { query_page, 0, 0, 0, sizeof(struct view_outline) },
    [VIEW_MARK] = { op_misc, 1, 0, 0, 0 },
    [VIEW_FIND_MARK] = { op_misc, 0, 0, 0, 0 },
    [VIEW_INFO] = { op_misc, 0, 0, 0, 0 },
    [VIEW_META] = { op_misc, 1, 0, 0, 0 },
    [VIEW_EXPORT] = { op_misc, 0, 1, 0, 0 },
    [VIEW_EMBEDDED] = { op_misc, 0, 0, 0, 0 },
    [VIEW_LAYOUT] = { op_misc, 0, 0, 0, 0 },
    [VIEW_RESOLVE] = { op_misc, 0, 0, 0, 0 },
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
        int in_fd = -1;
        size_t nfds;
        ssize_t n = base_packet_recv(VIEW_RENDER_FD, &q, sizeof q, &in_fd, 1, &nfds, 0);
        if (!nfds) in_fd = -1; /* failed receive closes any passed descriptor */
        if (n == 0) { base_close(in_fd); break; }
        if (n != (ssize_t)sizeof q) {
            say(n < 0 ? "cannot read requests: %s" : "a garbled request%s", n < 0 ? strerror(errno) : "");
            base_close(in_fd);
            break;
        }
        q.text[VIEW_TEXT - 1] = '\0';
        memset(&r, 0, sizeof r);
        r.op = q.op; r.serial = q.serial;
        struct out o = { NULL, -1, NULL, 0 };
        fz_var(o);
        book_reset();
#ifdef VIEW_RENDER_TEST
        /* Exercise a multi-resource operation crossing its work limit
         * without baking hundreds of megabytes into a regression fixture. */
        if (q.op == VIEW_EXPORT && q.mode > 0 && q.mode < BOOK_WORK_MAX && doc) {
            book_budget.exhausted = 1; /* start with a cold chapter cache */
            book_reset();
            load_page(-1);
            book_budget.work_left = (size_t)q.mode;
        }
#endif
        if (q.op == VIEW_OPEN) open_empty = 0;
        fz_try(ctx) {
            int saving = q.op == VIEW_SAVE || q.op == VIEW_PDF_WRITE;
            if ((in_fd >= 0) != saving) fail(&r, EINVAL, "Wrong number of request descriptors");
            else if (saving && view_save_fd_check(in_fd) < 0) fail(&r, EINVAL, "Expected an empty read/write regular file for saving");
            else if (q.op == VIEW_OPEN) op_open(&q, &r, &o);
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
                    op.page = (pdf_page_mask >> (q.op - VIEW_PDF_STATUS)) & 1u;
                else if (q.op < sizeof ops / sizeof *ops) op = ops[q.op];
                if (op.page && (q.page < 0 || q.page >= npages)) fail(&r, EINVAL, "No page %d", q.page);
                else if (op.text && !has_text) fail(&r, ENOTSUP, "%s has no text", format);
                else if (q.op == VIEW_SAVE) save_attachment(q.page, in_fd, &r);
                else if (q.op >= VIEW_PDF_STATUS && q.op <= VIEW_PDF_WRITE) vp_request(&q, &r, &o, in_fd);
                else if (op.fn) {
                    if (op.cancel) memset(&cookie, 0, sizeof cookie);
#ifdef VIEW_RENDER_TEST
                    if (op.cancel && q.mode == INT_MAX) {
                        sigset_t before;
                        sigprocmask(SIG_BLOCK, &usr1, &before);
                        if (base_packet_send(VIEW_RENDER_FD, "R", 1, NULL, 0, 0) == 0)
                            while (!cookie.abort) sigsuspend(&before);
                        sigprocmask(SIG_SETMASK, &before, NULL);
                    }
#endif
                    op.fn(&q, &r, &o);
                    if (op.cancel && cookie.abort && !r.status) fail(&r, ECANCELED, "Cancelled");
                } else fail(&r, EINVAL, "Unknown request %u", q.op);
            }
            if (!r.status) book_check();
        }
        fz_catch(ctx) {
            int code = fz_caught(ctx);
            int err = code == FZ_ERROR_SYSTEM ? fz_caught_errno(ctx) : 0;
            int st = code == FZ_ERROR_ABORT ? ECANCELED : code == FZ_ERROR_SYSTEM ? (err ? err : EIO) :
                     code == FZ_ERROR_LIMIT ? EFBIG : code == FZ_ERROR_UNSUPPORTED ? ENOTSUP : EINVAL;
            if (q.op == VIEW_LAYOUT && st == VIEW_LAYOUT_RESTORED) st = EIO;
            fail(&r, st, "%s", fz_caught_message(ctx));
            if (code != FZ_ERROR_ABORT) fz_report_error(ctx);
            else fz_ignore_error(ctx);
        }
        if (in_fd >= 0 && close(in_fd) < 0 && !r.status) fail(&r, errno, "Cannot close the save file: %s", strerror(errno));
        if (q.op == VIEW_OPEN && r.status && open_empty) r.flags |= VIEW_EMPTY_GALLERY;
        if (r.status && (((q.op == VIEW_OPEN || q.op == VIEW_AUTH) && !locked) ||
                         (q.op == VIEW_LAYOUT && r.status != VIEW_LAYOUT_RESTORED))) close_document();
        else if (book_budget.exhausted) load_page(-1);
        book_prune(0);

        /* Package any bulk result into a sealed memfd for the reply. */
        int fd = -1;
        if (r.status && o.map) munmap(o.map, o.size);
        if (!r.status && o.fd >= 0) {
            if (base_memfd_finish_sealed(o.fd, o.map, o.size) == 0) {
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
        else if (q.op < sizeof ops / sizeof *ops && ops[q.op].record_size)
            r.count = (int)(r.size / ops[q.op].record_size);
        int sent = base_packet_send(VIEW_RENDER_FD, &r, sizeof r, &fd, fd >= 0, 0);
        if (fd >= 0) close(fd);
        if (sent < 0) break;
    }
    close_document();
    fz_drop_context(ctx);
    return 0;
}
