/* Check the scoped remote, then read a real compositor frame through the
 * exact FD returned by OpenPipeWireRemote. No direct connection fallback. */
#include "file-io.h"
#include <assert.h>
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct capture {
    struct pw_main_loop *loop;
    struct pw_stream *stream;
    struct spa_video_info_raw format;
    unsigned colors, frames;
};

static void format(void *arg, uint32_t id, const struct spa_pod *param)
{
    struct capture *c = arg;
    if (id != SPA_PARAM_Format || !param) return;
    assert(spa_format_video_raw_parse(param, &c->format) >= 0); /* the number of fields */
    fprintf(stderr, "format %u, %ux%u\n", c->format.format, c->format.size.width, c->format.size.height);
    uint8_t storage[256];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage, sizeof storage);
    const struct spa_pod *params[] = { spa_pod_builder_add_object(&builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_MemPtr | 1 << SPA_DATA_MemFd)) };
    pw_stream_update_params(c->stream, params, 1);
}

static void frame(void *arg)
{
    struct capture *c = arg;
    struct pw_buffer *b = pw_stream_dequeue_buffer(c->stream);
    if (!b) return;
    const struct spa_data *d = &b->buffer->datas[0];
    if (!c->frames++) fprintf(stderr, "first buffer: type %u, %u bytes, mapped %d\n", d->type, d->chunk ? d->chunk->size : 0, d->data != NULL);
    size_t offset = d->chunk ? d->chunk->offset : 0;
    if (d->data && d->chunk && offset < d->maxsize) {
        const uint8_t *p = (const uint8_t *)d->data + offset;
        size_t end = SPA_MIN(d->maxsize - offset, d->chunk->size);
        bool rgb = c->format.format == SPA_VIDEO_FORMAT_RGBx || c->format.format == SPA_VIDEO_FORMAT_RGBA;
        for (size_t i = 0; i + 4 <= end; i += 4) {
            uint32_t r = p[i + (rgb ? 0 : 2)], g = p[i + 1], b_val = p[i + (rgb ? 2 : 0)];
            switch (r << 16 | g << 8 | b_val) {
            case 0xe02020: c->colors |= 1; break;
            case 0x20c040: c->colors |= 2; break;
            case 0x2060e0: c->colors |= 4; break;
            case 0xe0c020: c->colors |= 8; break;
            }
        }
    }
    pw_stream_queue_buffer(c->stream, b);
    if (c->colors == 15) pw_main_loop_quit(c->loop);
}

static void stream_state(void *arg, enum pw_stream_state old, enum pw_stream_state state, const char *message)
{
    (void)old;
    if (state == PW_STREAM_STATE_ERROR) {
        fprintf(stderr, "FAIL PipeWire consumer: %s\n", message);
        pw_main_loop_quit(((struct capture *)arg)->loop);
    }
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    int fd = atoi(argv[1]);
    uint32_t node = (uint32_t)strtoul(argv[2], NULL, 10);
    pw_init(NULL, NULL);
    struct capture c = { .loop = pw_main_loop_new(NULL) };
    assert(c.loop);
    struct pw_context *ctx = pw_context_new(pw_main_loop_get_loop(c.loop), pw_properties_new("module.rt", "false", NULL), 0);
    assert(ctx);
    struct pw_core *core = pw_context_connect_fd(ctx, fd, NULL, 0);
    assert(core);
    c.stream = pw_stream_new(core, "Screen verification", pw_properties_new(PW_KEY_MEDIA_TYPE, "Video",
        PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Screen", NULL));
    assert(c.stream);
    static const struct pw_stream_events ev = { PW_VERSION_STREAM_EVENTS,
        .param_changed = format, .process = frame, .state_changed = stream_state };
    struct spa_hook hook;
    pw_stream_add_listener(c.stream, &hook, &ev, &c);
    uint8_t storage[512];
    struct spa_pod_builder builder = SPA_POD_BUILDER_INIT(storage, sizeof storage);
    const struct spa_pod *params[] = { spa_pod_builder_add_object(&builder,
        SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_BGRx,
            SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA),
        SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&SPA_RECTANGLE(1280, 720),
            &SPA_RECTANGLE(1, 1), &SPA_RECTANGLE(8192, 8192)),
        SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&SPA_FRACTION(0, 1)), /* as they come */
        SPA_FORMAT_VIDEO_maxFramerate, SPA_POD_CHOICE_RANGE_Fraction(&SPA_FRACTION(60, 1),
            &SPA_FRACTION(1, 1), &SPA_FRACTION(240, 1))) };
    assert(!pw_stream_connect(c.stream, PW_DIRECTION_INPUT, node,
        PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS, params, 1));
    pw_main_loop_run(c.loop);
    pw_stream_destroy(c.stream);
    pw_context_destroy(ctx);
    pw_main_loop_destroy(c.loop);
    pw_deinit();
    if (c.colors != 15) return 1;
    puts("PASS OpenPipeWireRemote descriptor returned all four compositor window colors");
    return 0;
}
