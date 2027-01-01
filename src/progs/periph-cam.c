/* Local V4L2 capture and remote PipeWire camera sources. */
#include "base.h"
#include "exec.h"
#include "file-io.h"
#include "periph-internal.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <linux/videodev2.h>

#ifdef CONFIG_PERIPH_PIPEWIRE
#include <pipewire/pipewire.h>
#include <pthread.h>
#include <spa/param/buffers.h>
#include <spa/param/video/raw-utils.h>
#ifdef CONFIG_PERIPH_FFMPEG
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#endif
#endif

#define CAM_CAPTURE V4L2_BUF_TYPE_VIDEO_CAPTURE
#define CAM_BUFFERS 4u
#define CAM_DATA_MAX (PERIPH_FRAME_MAX - PERIPH_CAM_FRAME_HDR_LEN)
#define NS_PER_SEC INT64_C(1000000000)

struct camera_format {
    uint32_t v4l2;
    const char *name;
    unsigned stride, half_plane, independent; /* wire bytes per pixel, extra chroma plane, keyframe */
};

static const struct camera_format cam_formats[] = {
    [PERIPH_CAM_FMT_MJPEG] = { V4L2_PIX_FMT_MJPEG, "mjpeg", 0, 0, 1 },
    [PERIPH_CAM_FMT_YUYV] = { V4L2_PIX_FMT_YUYV, "yuyv", 2, 0, 1 },
    [PERIPH_CAM_FMT_NV12] = { V4L2_PIX_FMT_NV12, "nv12", 1, 1, 1 },
    [PERIPH_CAM_FMT_H264] = { V4L2_PIX_FMT_H264, "h264", 0, 0, 0 },
    [PERIPH_CAM_FMT_HEVC] = { V4L2_PIX_FMT_HEVC, "hevc", 0, 0, 0 },
};

static int camera_ioctl(int fd, unsigned long request, void *arg)
{
    int r;
    do r = ioctl(fd, request, arg); while (r < 0 && errno == EINTR);
    return r;
}

static uint64_t frame_bytes(const struct camera_format *format, uint32_t w, uint32_t h, unsigned stride)
{
    if (format->stride && ((w | (format->half_plane ? h : 0)) & 1u)) return UINT64_MAX;
    uint64_t bytes = (uint64_t)stride * h;
    return bytes + (format->half_plane ? bytes / 2 : 0);
}

static void add_mode(int fd, struct periph_cam_dev *dev, uint8_t wire, uint32_t w, uint32_t h, int discrete)
{
    if (!w || !h || w > UINT16_MAX || h > UINT16_MAX) return;
    const struct camera_format *format = &cam_formats[wire];
    if (frame_bytes(format, w, h, w * format->stride) > CAM_DATA_MAX) return;
    uint16_t fps = 30;
    if (discrete) {
        struct v4l2_frmivalenum interval = { .pixel_format = cam_formats[wire].v4l2, .width = w, .height = h };
        if (camera_ioctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &interval) == 0 &&
            interval.type == V4L2_FRMIVAL_TYPE_DISCRETE && interval.discrete.numerator) {
            uint32_t num = interval.discrete.numerator;
            uint64_t rate = ((uint64_t)interval.discrete.denominator + num / 2) / num;
            if (rate && rate <= UINT16_MAX) fps = (uint16_t)rate;
        }
    }
    dev->modes[dev->nmodes++] = (struct periph_cam_mode){ wire, w, h, fps };
}

int periph_cam_scan(const char *dev_root, const struct periph_cam_dev *fixture, struct periph_cam_dev *out, int max)
{
    if (!out || max <= 0) return 0;
    if (fixture) { out[0] = *fixture; return 1; }
    const char *root = dev_root ? dev_root : "/dev";
    char ordinary[32768], face[PATH_MAX] = { 0 }, reserved[PATH_MAX];
    /* Use container camera reservations on the host, never for a fixture tree. */
    const char *allowed = NULL;
    if (!dev_root) {
        char helper[] = "/usr/local/bin/locachy-face-camera";
        int r = access(helper, X_OK);
        if (!r) {
            char *argv[] = { helper, "ordinary", NULL };
            r = base_run_capture(argv, ordinary, sizeof ordinary, NULL, 0, 2000);
            if (r > 0) errno = EIO;
            if (!r) allowed = ordinary;
        } else if (errno == ENOENT) r = 0;
        if (r) { say("periph-cam: cannot check reserved cameras: %s", strerror(errno)); return 0; }
    }
    if (!rc_get("face_camera", face, sizeof face)) face[0] = 0;
    const char *face_real = face[0] ? realpath(face, reserved) : NULL;
    struct dirent **entries = NULL;
    int count = periph_scan_nodes(root, "video", &entries);
    if (count < 0) return -1;
    int n = 0;
    for (int i = 0; i < count; i++) {
        struct dirent *entry = entries[i];
        if (n == max) goto next;
        struct periph_cam_dev dev = { 0 };
        if (base_path_join(dev.path, sizeof dev.path, root, entry->d_name) < 0) goto next;
        if (allowed) {
            size_t len = strlen(dev.path);
            const char *p = allowed;
            while ((p = strstr(p, dev.path)) && ((p != allowed && p[-1] != '\n') || p[len] != '\n')) p += len;
            if (!p) goto next;
        }
        char real[PATH_MAX];
        if (!strcmp(face, dev.path) || (face_real && realpath(dev.path, real) && !strcmp(real, face_real))) goto next;
        int len = snprintf(dev.id, sizeof dev.id, "cam-%s", entry->d_name + 5);
        if (len <= 0 || (size_t)len >= sizeof dev.id) goto next;
        int fd = open(dev.path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) goto next;
        struct v4l2_capability cap = { 0 };
        uint32_t need = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
        if (camera_ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0 && (cap.device_caps & need) == need) {
            char driver[sizeof cap.driver + 1] = { 0 }, name[sizeof cap.card + 1] = { 0 };
            memcpy(driver, cap.driver, sizeof cap.driver);
            memcpy(name, cap.card, sizeof cap.card);
            if (!strcasestr(driver, "loopback") && !strcasestr(name, "IR ") &&
                !strcasestr(name, " IR") && !strcasestr(name, "Infrared")) {
                struct v4l2_fmtdesc fmt = { .type = CAM_CAPTURE };
                unsigned found = 0;
                int color = 0;
                for (; camera_ioctl(fd, VIDIOC_ENUM_FMT, &fmt) == 0; fmt.index++) {
                    uint32_t pix = fmt.pixelformat;
                    for (uint8_t k = PERIPH_CAM_FMT_MJPEG; k <= PERIPH_CAM_FMT_HEVC; k++)
                        if (pix == cam_formats[k].v4l2) found |= 1u << k;
                    if (pix == V4L2_PIX_FMT_UYVY || pix == V4L2_PIX_FMT_RGB24 || pix == V4L2_PIX_FMT_BGR24) color = 1;
                }
                if (color || (found & ~(1u << PERIPH_CAM_FMT_HEVC))) { /* Monochrome, depth and unknown-only nodes fail closed. */
                    base_copy_z(dev.name, sizeof dev.name, name);
                    for (uint8_t fi = PERIPH_CAM_FMT_MJPEG; fi <= PERIPH_CAM_FMT_HEVC && dev.nmodes < PERIPH_MAX_CAM_MODES; fi++) {
                        if (!(found & (1u << fi))) continue;
                        struct v4l2_frmsizeenum size = { .pixel_format = cam_formats[fi].v4l2 };
                        for (; dev.nmodes < PERIPH_MAX_CAM_MODES && camera_ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &size) == 0; size.index++) {
                            if (size.type == V4L2_FRMSIZE_TYPE_DISCRETE) { add_mode(fd, &dev, fi, size.discrete.width, size.discrete.height, 1); continue; }
                            if (size.type != V4L2_FRMSIZE_TYPE_STEPWISE && size.type != V4L2_FRMSIZE_TYPE_CONTINUOUS) break;
                            static const uint32_t common[][2] = { { 1280, 720 }, { 640, 480 } };
                            const struct v4l2_frmsize_stepwise *s = &size.stepwise;
                            int before = dev.nmodes;
                            for (size_t k = 0; k < sizeof common / sizeof common[0] && dev.nmodes < PERIPH_MAX_CAM_MODES; k++) {
                                uint32_t w = common[k][0], h = common[k][1];
                                if (w >= s->min_width && w <= s->max_width && h >= s->min_height && h <= s->max_height &&
                                    (!s->step_width || (w - s->min_width) % s->step_width == 0) &&
                                    (!s->step_height || (h - s->min_height) % s->step_height == 0))
                                    add_mode(fd, &dev, fi, w, h, 0);
                            }
                            if (dev.nmodes == before) add_mode(fd, &dev, fi, s->min_width, s->min_height, 0);
                            break;
                        }
                    }
                    if (dev.nmodes > 0) out[n++] = dev;
                }
            }
        }
        close(fd);
next:
        free(entry);
    }
    free(entries);
    return n;
}

struct periph_cam_session {
    enum { CAM_EXPORT, CAM_IMPORT } direction;
    uint16_t slot;
    struct periph_cam_mode mode;
    union {
        struct {
            int fd, streaming;
            struct cam_map { void *ptr; size_t len; } maps[VIDEO_MAX_FRAME];
            uint32_t mapped;
            uint8_t *packet;
            size_t packet_size;
            periph_send_fn send;
            void *send_ctx;
        } capture;
        struct {
            char peer[PERIPH_NAME_MAX], camera[PERIPH_ID_MAX], meta_path[PATH_MAX];
#ifdef CONFIG_PERIPH_PIPEWIRE
            struct pw_thread_loop *loop;
            struct pw_stream *stream;
            int stride, frame_size;
#ifdef CONFIG_PERIPH_FFMPEG
            AVCodecContext *decoder;
            AVPacket *packet;
            AVFrame *frame;
            struct SwsContext *sws;
#endif
#endif
        } source;
    };
};

static int mode_valid(const struct periph_cam_mode *m)
{
    return m && m->fmt >= PERIPH_CAM_FMT_MJPEG && m->fmt <= PERIPH_CAM_FMT_HEVC && m->width && m->height && m->fps;
}

struct periph_cam_session *periph_cam_export_open(const struct periph_cam_dev *dev,
                                                  const struct periph_cam_mode *mode,
                                                  uint16_t slot,
                                                  int *poll_fd, periph_send_fn send_cb, void *send_ctx)
{
    if (!dev || !mode_valid(mode) || !poll_fd || !send_cb) {
        errno = EINVAL;
        return NULL;
    }
    struct periph_cam_session *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->direction = CAM_EXPORT;
    e->slot = slot;
    e->mode = *mode;
    e->capture.send = send_cb;
    e->capture.send_ctx = send_ctx;
    if ((e->capture.fd = open(dev->path, O_RDWR | O_NONBLOCK | O_CLOEXEC)) < 0) goto fail;

    const struct camera_format *format = &cam_formats[mode->fmt];
    uint32_t pix = format->v4l2;
    struct v4l2_format fmt = {
        .type = CAM_CAPTURE,
        .fmt.pix = { .width = mode->width, .height = mode->height, .pixelformat = pix, .field = V4L2_FIELD_ANY },
    };
    if (camera_ioctl(e->capture.fd, VIDIOC_S_FMT, &fmt) < 0) goto fail;
    /* Raw frames on the wire have no row-stride field. */
    uint32_t stride = mode->width * format->stride;
    if (fmt.fmt.pix.pixelformat != pix || fmt.fmt.pix.width != mode->width || fmt.fmt.pix.height != mode->height ||
        (stride && fmt.fmt.pix.bytesperline != stride)) { errno = ENOTSUP; goto fail; }
    struct v4l2_streamparm parm = {
        .type = CAM_CAPTURE, .parm.capture.timeperframe = { .numerator = 1, .denominator = mode->fps },
    };
    if (camera_ioctl(e->capture.fd, VIDIOC_S_PARM, &parm) < 0) {
        if (errno != EINVAL && errno != ENOTTY) goto fail;
        say("periph-cam: %s cannot set frame interval; using the driver's interval", dev->path);
    }

    struct v4l2_requestbuffers req = { .count = CAM_BUFFERS, .type = CAM_CAPTURE, .memory = V4L2_MEMORY_MMAP };
    if (camera_ioctl(e->capture.fd, VIDIOC_REQBUFS, &req) < 0) goto fail;
    if (!req.count || req.count > VIDEO_MAX_FRAME) { errno = ENOTSUP; goto fail; }
    for (uint32_t i = 0; i < req.count; i++) {
        struct v4l2_buffer buf = { .type = CAM_CAPTURE, .memory = V4L2_MEMORY_MMAP, .index = i };
        if (camera_ioctl(e->capture.fd, VIDIOC_QUERYBUF, &buf) < 0) goto fail;
        void *ptr = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, e->capture.fd, buf.m.offset);
        if (ptr == MAP_FAILED) goto fail;
        e->capture.maps[e->capture.mapped++] = (struct cam_map){ ptr, buf.length };
        if (camera_ioctl(e->capture.fd, VIDIOC_QBUF, &buf) < 0) goto fail;
    }
    enum v4l2_buf_type type = CAM_CAPTURE;
    if (camera_ioctl(e->capture.fd, VIDIOC_STREAMON, &type) < 0) goto fail;
    e->capture.streaming = 1;
    *poll_fd = e->capture.fd;
    return e;

fail:;
    int saved = errno;
    periph_cam_close(e);
    errno = saved;
    return NULL;
}

int periph_cam_export_poll(struct periph_cam_session *e, uint32_t clock_unc_us)
{
    if (!e || e->direction != CAM_EXPORT) { errno = EINVAL; return -1; }
    struct v4l2_buffer buf = { .type = CAM_CAPTURE, .memory = V4L2_MEMORY_MMAP };
    if (camera_ioctl(e->capture.fd, VIDIOC_DQBUF, &buf) < 0) return errno == EAGAIN ? 0 : -1;
    int r = 0;
    if (buf.index >= e->capture.mapped || buf.bytesused > e->capture.maps[buf.index].len || buf.bytesused > CAM_DATA_MAX) {
        errno = EMSGSIZE;
        r = -1;
    } else if (buf.bytesused && !(buf.flags & V4L2_BUF_FLAG_ERROR)) {
        struct periph_cam_frame_hdr h = {
            .slot = e->slot, .seq = buf.sequence, .clock_unc_us = clock_unc_us,
            .width = e->mode.width, .height = e->mode.height, .fmt = e->mode.fmt, .data_len = buf.bytesused,
        };
        int64_t delta = 0;
        if ((buf.flags & V4L2_BUF_FLAG_TIMESTAMP_MASK) == V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC) {
            struct timespec mono, realtime;
            if (clock_gettime(CLOCK_MONOTONIC, &mono) < 0 || clock_gettime(CLOCK_REALTIME, &realtime) < 0) r = -1;
            else delta = ((int64_t)realtime.tv_sec - mono.tv_sec) * NS_PER_SEC + realtime.tv_nsec - mono.tv_nsec;
        }
        if (r == 0 && (__builtin_mul_overflow(buf.timestamp.tv_sec, NS_PER_SEC, &h.capture_ns_utc) ||
            __builtin_add_overflow(h.capture_ns_utc, (int64_t)buf.timestamp.tv_usec * 1000, &h.capture_ns_utc) ||
            __builtin_add_overflow(h.capture_ns_utc, delta, &h.capture_ns_utc))) {
            errno = EOVERFLOW;
            r = -1;
        }
        if (r == 0) {
            if ((buf.flags & V4L2_BUF_FLAG_TSTAMP_SRC_MASK) == V4L2_BUF_FLAG_TSTAMP_SRC_SOE) h.flags |= PERIPH_CAM_FLAG_SOE;
            if ((buf.flags & V4L2_BUF_FLAG_KEYFRAME) || cam_formats[h.fmt].independent) h.flags |= PERIPH_CAM_FLAG_KEYFRAME;
            uint32_t total = PERIPH_CAM_FRAME_HDR_LEN + h.data_len;
            if (total > e->capture.packet_size) {
                uint8_t *p = realloc(e->capture.packet, total);
                if (!p) r = -1;
                else { e->capture.packet = p; e->capture.packet_size = total; }
            }
            if (r == 0) {
                periph_cam_hdr_pack(e->capture.packet, &h);
                memcpy(e->capture.packet + PERIPH_CAM_FRAME_HDR_LEN, e->capture.maps[buf.index].ptr, h.data_len);
                r = e->capture.send(e->capture.send_ctx, PERIPH_MSG_CAM_FRAME, e->capture.packet, total);
            }
        }
    }
    int saved = errno;
    buf = (struct v4l2_buffer){ .type = CAM_CAPTURE, .memory = V4L2_MEMORY_MMAP, .index = buf.index };
    if (camera_ioctl(e->capture.fd, VIDIOC_QBUF, &buf) < 0) return -1;
    if (r < 0) errno = saved;
    return r;
}

#ifdef CONFIG_PERIPH_PIPEWIRE
static pthread_once_t pipewire_once = PTHREAD_ONCE_INIT;

static void pipewire_init(void)
{
    pw_init(NULL, NULL);
}

static void pipewire_close(struct periph_cam_session *im)
{
    if (im->source.loop) pw_thread_loop_stop(im->source.loop);
    if (im->source.stream) pw_stream_destroy(im->source.stream);
    if (im->source.loop) pw_thread_loop_destroy(im->source.loop);
    im->source.stream = NULL;
    im->source.loop = NULL;
#ifdef CONFIG_PERIPH_FFMPEG
    avcodec_free_context(&im->source.decoder);
    av_packet_free(&im->source.packet);
    av_frame_free(&im->source.frame);
    sws_freeContext(im->source.sws);
    im->source.sws = NULL;
#endif
}

static void pipewire_state(void *data, enum pw_stream_state old, enum pw_stream_state state, const char *error)
{
    struct periph_cam_session *im = data;
    (void)old;
    if (state == PW_STREAM_STATE_ERROR)
        say("periph-cam: %s / %s: %s; continuing with metadata only", im->source.peer, im->source.camera,
            error ? error : "PipeWire stream error");
}

static void pipewire_params(void *data, uint32_t id, const struct spa_pod *param)
{
    struct periph_cam_session *im = data;
    if (id != SPA_PARAM_Format || !param) return;
    uint8_t pod[256];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod, sizeof pod);
    const struct spa_pod *params[] = {
        spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
            SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
            SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
            SPA_PARAM_BUFFERS_size, SPA_POD_Int(im->source.frame_size),
            SPA_PARAM_BUFFERS_stride, SPA_POD_Int(im->source.stride),
            SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((1u << SPA_DATA_MemPtr) | (1u << SPA_DATA_MemFd))),
    };
    int r = pw_stream_update_params(im->source.stream, params, 1);
    if (r < 0) pw_stream_set_error(im->source.stream, r, "Cannot negotiate video buffers: %s", strerror(-r));
}
#endif

struct periph_cam_session *periph_cam_import_open(const char *peer_name,
                                                  const char *camera_id,
                                                  const struct periph_cam_mode *mode,
                                                  uint16_t slot,
                                                  const char *meta_dir)
{
    if (!mode_valid(mode)) {
        errno = EINVAL;
        return NULL;
    }
    struct periph_cam_session *im = calloc(1, sizeof *im);
    if (!im) return NULL;
    im->direction = CAM_IMPORT;
    char file[sizeof "periph-cam-65535.meta"];
    snprintf(file, sizeof file, "periph-cam-%u.meta", (unsigned)slot);
    if (base_path_join(im->source.meta_path, sizeof im->source.meta_path, meta_dir ? meta_dir : "/run/locachy", file) < 0) {
        free(im); /* keeps errno */
        return NULL;
    }
    const struct { char *out; size_t cap; const char *in; } labels[] = {
        { im->source.peer, sizeof im->source.peer, peer_name }, { im->source.camera, sizeof im->source.camera, camera_id },
    };
    for (size_t i = 0; i < sizeof labels / sizeof *labels; i++) {
        base_copy_z(labels[i].out, labels[i].cap, labels[i].in);
        for (char *p = labels[i].out; *p; p++)
            if (!strchr("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 -_.", *p)) *p = '_';
    }
    im->mode = *mode;
    im->slot = slot;
#ifdef CONFIG_PERIPH_PIPEWIRE
    static const struct pw_stream_events events = {
        .version = PW_VERSION_STREAM_EVENTS, .state_changed = pipewire_state, .param_changed = pipewire_params,
    };
    struct spa_video_info_raw info = SPA_VIDEO_INFO_RAW_INIT(
        .size = SPA_RECTANGLE(im->mode.width, im->mode.height), .framerate = SPA_FRACTION(im->mode.fps, 1));
    const struct camera_format *format = &cam_formats[im->mode.fmt];
    static const enum spa_video_format decoded[sizeof cam_formats / sizeof *cam_formats] = {
        [PERIPH_CAM_FMT_YUYV] = SPA_VIDEO_FORMAT_YUY2,
        [PERIPH_CAM_FMT_NV12] = SPA_VIDEO_FORMAT_NV12,
#ifdef CONFIG_PERIPH_FFMPEG
        [PERIPH_CAM_FMT_MJPEG] = SPA_VIDEO_FORMAT_BGRx,
#endif
    };
    info.format = decoded[im->mode.fmt];
    if (info.format == SPA_VIDEO_FORMAT_UNKNOWN) {
        say("periph-cam: %s / %s: format %u has no video backend; using metadata only",
            im->source.peer, im->source.camera, (unsigned)im->mode.fmt);
        return im;
    }
    unsigned stride = im->mode.width * (format->stride ? format->stride : 4);
    uint64_t bytes = frame_bytes(format, im->mode.width, im->mode.height, stride);
    if (bytes == UINT64_MAX) return im;
    /* Bound the decoded buffer allocation independently of compressed size. */
    if (bytes > (info.format == SPA_VIDEO_FORMAT_BGRx ? (uint64_t)PERIPH_FRAME_MAX * 16 : CAM_DATA_MAX)) {
        say("periph-cam: %s / %s: video buffer too large; using metadata only", im->source.peer, im->source.camera);
        return im;
    }
    im->source.stride = stride;
    im->source.frame_size = (int)bytes;
    pthread_once(&pipewire_once, pipewire_init);
    int r = -ENOMEM;
    im->source.loop = pw_thread_loop_new("periph-cam", NULL);
    if (!im->source.loop) goto pw_fail;
    char label[PERIPH_NAME_MAX + PERIPH_ID_MAX + 3];
    snprintf(label, sizeof label, "%s / %s", im->source.peer, im->source.camera);
    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_CLASS, "Video/Source", PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Source",
        PW_KEY_MEDIA_ROLE, "Camera", PW_KEY_NODE_DESCRIPTION, label, NULL);
    if (!props) goto pw_fail;
    im->source.stream = pw_stream_new_simple(pw_thread_loop_get_loop(im->source.loop), "periph-cam", props, &events, im);
    if (!im->source.stream) { r = errno ? -errno : -EIO; goto pw_fail; }
    uint8_t pod[256];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(pod, sizeof pod);
    const struct spa_pod *params[] = { spa_format_video_raw_build(&b, SPA_PARAM_EnumFormat, &info) };
    r = pw_stream_connect(im->source.stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                          PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_MAP_BUFFERS, params, 1);
    if (r >= 0 && (r = pw_thread_loop_start(im->source.loop)) >= 0) return im;
pw_fail:
    say("periph-cam: %s / %s: PipeWire unavailable: %s; using metadata only", im->source.peer, im->source.camera, strerror(-r));
    pipewire_close(im);
#endif
    return im;
}

int periph_cam_import_on_frame(struct periph_cam_session *im,
                               const uint8_t *payload, uint32_t len)
{
    struct periph_cam_frame_hdr h;
    if (!im || im->direction != CAM_IMPORT || !payload || len < PERIPH_CAM_FRAME_HDR_LEN || len > PERIPH_FRAME_MAX ||
        periph_cam_hdr_unpack(payload, &h) < 0 || h.data_len != len - PERIPH_CAM_FRAME_HDR_LEN ||
        h.slot != im->slot || h.width != im->mode.width || h.height != im->mode.height || h.fmt != im->mode.fmt) {
        errno = EPROTO;
        return -1;
    }
    char meta[PERIPH_NAME_MAX + PERIPH_ID_MAX + 192];
    int n = snprintf(meta, sizeof meta,
                     "peer=\"%s\"\ncamera_id=\"%s\"\nseq=\"%" PRIu32 "\"\ncapture_ns_utc=\"%" PRId64
                     "\"\nclock_unc_us=\"%" PRIu32 "\"\nwidth=\"%u\"\nheight=\"%u\"\nfmt=\"%s\"\nflags=\"%u\"\n",
                     im->source.peer, im->source.camera, h.seq, h.capture_ns_utc, h.clock_unc_us,
                     (unsigned)h.width, (unsigned)h.height, cam_formats[h.fmt].name, (unsigned)h.flags);
    if (n < 0 || (size_t)n >= sizeof meta) { errno = EOVERFLOW; return -1; }
    /* Atomic per-frame sidecar write without fsync overhead; refuses symlinks. */
    char dir[PATH_MAX], tmp[sizeof ".periph-cam.tmp." + 16];
    if (base_path_parent(im->source.meta_path, dir, sizeof dir) < 0) return -1;
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (dfd < 0) return -1;
    int tfd = base_temp_open(dfd, ".periph-cam.tmp.", tmp, sizeof tmp, O_WRONLY, 0644);
    int error = tfd < 0 ? errno : 0;
    if (tfd >= 0) {
        if (fchmod(tfd, 0644) < 0 || base_write_all(tfd, meta, (size_t)n, 0) < 0) error = errno;
        if (close(tfd) < 0 && !error) error = errno;
        if (!error && renameat(dfd, tmp, dfd, base_path_name(im->source.meta_path)) < 0) error = errno;
        if (error) unlinkat(dfd, tmp, 0);
    }
    close(dfd);
    if (error) { errno = error; return -1; }
#ifdef CONFIG_PERIPH_PIPEWIRE
    if (!im->source.stream) return 0;
    const uint8_t *data = payload + PERIPH_CAM_FRAME_HDR_LEN;
    uint32_t dlen = h.data_len;
    int mjpeg = im->mode.fmt == PERIPH_CAM_FMT_MJPEG;
    if (!mjpeg && dlen != (uint32_t)im->source.frame_size) return 0;
    pw_thread_loop_lock(im->source.loop);
#ifdef CONFIG_PERIPH_FFMPEG
    if (mjpeg) {
        int active = pw_stream_get_state(im->source.stream, NULL) == PW_STREAM_STATE_STREAMING;
        pw_thread_loop_unlock(im->source.loop);
        if (!active) return 0;
        /* Strict JPEG framing check: SOI (0xFF 0xD8) and EOI (0xFF 0xD9), bounded size. */
        if (dlen < 4 || dlen > CAM_DATA_MAX || data[0] != 0xff || data[1] != 0xd8 ||
            data[dlen - 2] != 0xff || data[dlen - 1] != 0xd9) return 0;
        if (!im->source.decoder) {
            const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_MJPEG);
            AVCodecContext *ctx = codec ? avcodec_alloc_context3(codec) : NULL;
            if (!ctx) return 0;
            ctx->thread_count = 1;
#ifdef AV_CODEC_FLAG_TRUNCATED
            ctx->flags &= ~AV_CODEC_FLAG_TRUNCATED;
#endif
            ctx->err_recognition = AV_EF_CAREFUL;
            ctx->max_pixels = ((im->mode.width + 63) & ~INT64_C(63)) * ((im->mode.height + 63) & ~INT64_C(63));
            if (avcodec_open2(ctx, codec, NULL) < 0) { avcodec_free_context(&ctx); return 0; }
            im->source.decoder = ctx;
        }
        if (!im->source.packet) im->source.packet = av_packet_alloc();
        if (!im->source.frame) im->source.frame = av_frame_alloc();
        if (!im->source.packet || !im->source.frame || av_new_packet(im->source.packet, (int)dlen) < 0) return 0;
        /* av_new_packet also provides FFmpeg's required zeroed input padding. */
        memcpy(im->source.packet->data, data, dlen);
        int dr = avcodec_send_packet(im->source.decoder, im->source.packet);
        av_packet_unref(im->source.packet);
        if (dr < 0 || avcodec_receive_frame(im->source.decoder, im->source.frame) < 0 ||
            im->source.frame->width != im->mode.width || im->source.frame->height != im->mode.height) return 0;
        im->source.sws = sws_getCachedContext(im->source.sws, im->source.frame->width, im->source.frame->height, im->source.frame->format,
                                       im->mode.width, im->mode.height, AV_PIX_FMT_BGRA, SWS_BILINEAR, NULL, NULL, NULL);
        if (!im->source.sws) return 0;
        pw_thread_loop_lock(im->source.loop);
    }
#endif
    if (pw_stream_get_state(im->source.stream, NULL) == PW_STREAM_STATE_STREAMING) {
        struct pw_buffer *buf = pw_stream_dequeue_buffer(im->source.stream);
        if (buf) {
            struct spa_data *d = buf->buffer->n_datas ? &buf->buffer->datas[0] : NULL;
            int filled = 0;
            if (d && d->chunk && d->data && d->maxsize >= (uint32_t)im->source.frame_size) {
#ifdef CONFIG_PERIPH_FFMPEG
                if (mjpeg) {
                    uint8_t *dst[] = { d->data, NULL, NULL, NULL };
                    int lines[] = { im->source.stride, 0, 0, 0 };
                    filled = sws_scale(im->source.sws, (const uint8_t *const *)im->source.frame->data, im->source.frame->linesize,
                                       0, im->source.frame->height, dst, lines) == im->mode.height;
                } else
#endif
                { memcpy(d->data, data, dlen); filled = 1; }
            }
            if (d && d->chunk) {
                d->chunk->offset = 0;
                d->chunk->stride = im->source.stride;
                d->chunk->size = filled ? (uint32_t)im->source.frame_size : 0;
                d->chunk->flags = filled ? 0 : SPA_CHUNK_FLAG_CORRUPTED;
            }
            buf->size = filled;
            int r = pw_stream_queue_buffer(im->source.stream, buf);
            if (r >= 0) r = pw_stream_trigger_process(im->source.stream);
            if (r < 0) pw_stream_set_error(im->source.stream, r, "Cannot queue video frame: %s", strerror(-r));
        }
    }
    pw_thread_loop_unlock(im->source.loop);
#endif
    return 0;
}

void periph_cam_close(struct periph_cam_session *cam)
{
    if (!cam) return;
    if (cam->direction == CAM_IMPORT) {
#ifdef CONFIG_PERIPH_PIPEWIRE
        pipewire_close(cam);
#endif
        if (unlink(cam->source.meta_path) < 0 && errno != ENOENT)
            say("periph-cam: cannot remove %s: %s", cam->source.meta_path, strerror(errno));
        char lock_path[PATH_MAX + sizeof ".lock"];
        if (snprintf(lock_path, sizeof lock_path, "%s.lock", cam->source.meta_path) < (int)sizeof lock_path)
            (void)unlink(lock_path);
    } else {
        enum v4l2_buf_type type = CAM_CAPTURE;
        if (cam->capture.streaming) camera_ioctl(cam->capture.fd, VIDIOC_STREAMOFF, &type);
        for (uint32_t i = 0; i < cam->capture.mapped; i++) munmap(cam->capture.maps[i].ptr, cam->capture.maps[i].len);
        base_close(cam->capture.fd);
        free(cam->capture.packet);
    }
    free(cam);
}
