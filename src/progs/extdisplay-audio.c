/* The sound of a view: a PipeWire stream on base/audio.c's connection, and the
 * messages it becomes. PipeWire's data thread writes them into a ring of fixed
 * size; the program's own thread takes them out. */
#include "extdisplay-audio.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "audio.h"
#include "base.h"
#include "extdisplay-protocol.h"
#include "file-io.h"

#ifdef CONFIG_PIPEWIRE
#include <pipewire/pipewire.h>
#include <spa/param/audio/raw-utils.h>
#endif

#define TAG "locachy-extdisplay-send: sound: "
#define NODE "locachy-view-sound" /* its PipeWire node, in both ways */

/* 85 ms may wait for the program: two cycles of the longest usual length
 * (default.clock.max-quantum, 2048 frames). What is older is dropped. The ring
 * is four times that, so that the writer, which waits for nobody, meets a
 * block being read only when the program was stopped in the middle of it. */
enum { SOUND_WAITS = 32, SOUND_BLOCKS = 4 * SOUND_WAITS };

struct sound {
    struct sound_block {
        uint32_t position, frames;
        unsigned char pcm[EXTDISPLAY_AUDIO_FRAMES * EXTDISPLAY_AUDIO_FRAME];
    } block[SOUND_BLOCKS];
    _Atomic uint32_t put; /* blocks written */
    uint32_t taken;       /* blocks read or dropped */
    uint64_t position;    /* the writer's: its next frame's */
};
_Static_assert(UINT32_MAX % SOUND_BLOCKS == SOUND_BLOCKS - 1, "a block keeps its place when put wraps");

/* The writer: frames of sound, in blocks. clock: where the clock of the
 * positions is, 0 when they follow what came before. */
static inline void sound_put(struct sound *s, const unsigned char *pcm, uint32_t frames, uint64_t clock)
{
    uint32_t put = atomic_load_explicit(&s->put, memory_order_relaxed);
    if (clock > s->position) s->position = clock;
    while (frames) {
        struct sound_block *b = &s->block[put % SOUND_BLOCKS];
        uint32_t n = frames < EXTDISPLAY_AUDIO_FRAMES ? frames : EXTDISPLAY_AUDIO_FRAMES;
        /* A reader that meets these bytes also sees put: that it was overtaken
         * (a sequence lock's order, as in view-screen.h). */
        atomic_thread_fence(memory_order_release);
        b->position = (uint32_t)s->position;
        b->frames = n;
        memcpy(b->pcm, pcm, n * EXTDISPLAY_AUDIO_FRAME);
        atomic_store_explicit(&s->put, ++put, memory_order_release);
        s->position += n;
        pcm += n * EXTDISPLAY_AUDIO_FRAME;
        frames -= n;
    }
}

/* The reader: the oldest block that may still wait, as a message; its length, 0 without one. */
static size_t sound_take(struct sound *s, unsigned char *out)
{
    for (;;) {
        uint32_t put = atomic_load_explicit(&s->put, memory_order_acquire);
        if (put - s->taken > SOUND_WAITS) s->taken = put - SOUND_WAITS;
        if (put == s->taken) return 0;
        const struct sound_block *b = &s->block[s->taken % SOUND_BLOCKS];
        const uint32_t position = htonl(b->position);
        const size_t size = b->frames * EXTDISPLAY_AUDIO_FRAME;
        memcpy(out, EXTDISPLAY_SOUND_MAGIC, 4);
        memcpy(out + 4, &position, 4);
        memcpy(out + EXTDISPLAY_AUDIO_HEADER, b->pcm, size);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&s->put, memory_order_relaxed) - s->taken++ < SOUND_BLOCKS)
            return EXTDISPLAY_AUDIO_HEADER + size;
    }
}

static int sound_waits(const struct sound *s)
{
    return atomic_load_explicit(&s->put, memory_order_relaxed) != s->taken;
}

struct extdisplay_audio {
    struct audio_state st;
    int only, ended;
    int64_t opened_ms;
    struct sound sound;
#ifdef CONFIG_PIPEWIRE
    struct pw_loop *loop;       /* the connection's */
    struct spa_source *wake;    /* on it: sound waits */
    struct pw_stream *stream;   /* the connection's too: it goes with it (pw_core_disconnect) */
    struct spa_hook listener;
    atomic_int started;         /* the stream runs again: the clock went on meanwhile */
#endif
};

static void wake_reader(struct extdisplay_audio *a)
{
#ifdef CONFIG_PIPEWIRE
    pw_loop_signal_event(a->loop, a->wake);
#else
    (void)a;
#endif
}

#ifdef CONFIG_PIPEWIRE
static void on_wake(void *data, uint64_t count) { (void)data; (void)count; } /* take looks at the ring itself */

/* PipeWire's data thread. */
static void on_process(void *data)
{
    struct extdisplay_audio *a = data;
    struct pw_buffer *b;
    while ((b = pw_stream_dequeue_buffer(a->stream))) {
        const struct spa_data *d = &b->buffer->datas[0];
        if (d->data && d->chunk) {
            uint32_t offset = SPA_MIN(d->chunk->offset, d->maxsize), size = SPA_MIN(d->chunk->size, d->maxsize - offset);
            uint64_t clock = atomic_exchange(&a->started, 0) ?
                             (uint64_t)(base_monotonic_ms() - a->opened_ms) * (EXTDISPLAY_AUDIO_RATE / 1000) : 0;
            sound_put(&a->sound, (const unsigned char *)d->data + offset, size / EXTDISPLAY_AUDIO_FRAME, clock);
        }
        pw_stream_queue_buffer(a->stream, b);
    }
    wake_reader(a);
}

/* An error of the session manager's (no output there yet, a link that failed)
 * is announced as a state but is not the stream's state (stream.c,
 * proxy_error): the sound goes on with the next link. */
static void on_state(void *data, enum pw_stream_state old, enum pw_stream_state state, const char *error)
{
    struct extdisplay_audio *a = data;
    (void)old;
    if (error) fprintf(stderr, TAG "%s\n", error);
    if (state == PW_STREAM_STATE_STREAMING) atomic_store(&a->started, 1);
    if (state == PW_STREAM_STATE_UNCONNECTED || pw_stream_get_state(a->stream, NULL) == PW_STREAM_STATE_ERROR) a->ended = 1;
}

static const struct pw_stream_events stream_events = {
    .version = PW_VERSION_STREAM_EVENTS, .state_changed = on_state, .process = on_process,
};

/* What makes the stream one or the other, for PipeWire and WirePlumber. */
static const char *const stream_kinds[] = {
    /* A recording of the default output, whatever it becomes. It keeps no
     * output running that has nothing to play (passive), and waits when there
     * is none (linger; linking/prepare-link.lua). */
    "stream.capture.sink = true node.passive = true node.linger = true",
    /* An output. As a smart filter without a target it also gets, from
     * linking/get-filter-from-target.lua, every stream that has no output of
     * its own, whatever the default output is just then: nothing is heard here
     * while keep_output waits for its answer. */
    "media.class = Audio/Sink node.link-group = " NODE " filter.smart = true",
};

/* 0, or -1 with errno. */
static int start_stream(struct extdisplay_audio *a)
{
    struct pw_core *core = audio_pw_core(&a->st);
    if (!core) { errno = EPIPE; return -1; }
    a->loop = pw_context_get_main_loop(pw_core_get_context(core));
    if (!(a->wake = pw_loop_add_event(a->loop, on_wake, a))) return -1;
    const char *label = _("Viewing computer"), *kind = stream_kinds[a->only];
    /* The latency asks for cycles of 5.3 ms, two messages each. WirePlumber
     * keeps no volume for it from one time to the next (node/state-stream.lua). */
    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_APP_NAME, "LOCachy",
        PW_KEY_MEDIA_NAME, label, PW_KEY_NODE_NAME, NODE, PW_KEY_NODE_DESCRIPTION, label,
        PW_KEY_NODE_LATENCY, "256/48000", "state.restore-props", "false", "state.restore-target", "false", NULL);
    if (!props) return -1;
    pw_properties_update_string(props, kind, strlen(kind));
    if (!(a->stream = pw_stream_new(core, NODE, props))) return -1;
    pw_stream_add_listener(a->stream, &a->listener, &stream_events, a);
    uint8_t buf[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
    struct spa_audio_info_raw info = SPA_AUDIO_INFO_RAW_INIT(
        .format = SPA_AUDIO_FORMAT_S16_LE, .rate = EXTDISPLAY_AUDIO_RATE, .channels = 2,
        .position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR });
    const struct spa_pod *params[] = { spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info) };
    int r = pw_stream_connect(a->stream, PW_DIRECTION_INPUT, PW_ID_ANY,
                              PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS, params, 1);
    if (r < 0) { errno = -r; return -1; }
    return 0;
}
#else
static int start_stream(struct extdisplay_audio *a)
{
    (void)a;
    errno = ENOSYS;
    return -1;
}
#endif

struct extdisplay_audio *extdisplay_audio_open(int only)
{
    struct extdisplay_audio *a = calloc(1, sizeof *a);
    if (!a) {
        fprintf(stderr, TAG "%s\n", strerror(errno));
        return NULL;
    }
    audio_init(&a->st);
    a->only = only != 0;
    a->opened_ms = base_monotonic_ms();
    int connected = audio_connect(&a->st) == 0;
    if (connected && start_stream(a) == 0) return a;
    int failed = connected ? errno : ENOTCONN;
    fprintf(stderr, TAG "%s\n", connected ? strerror(failed) : a->st.conn_err);
    extdisplay_audio_close(a);
    errno = failed;
    return NULL;
}

int extdisplay_audio_fd(struct extdisplay_audio *a)
{
    return audio_poll_fd(&a->st);
}

/* With only: the default output is this one's. default.audio.sink is where
 * WirePlumber says which it chose; a person's choice is another key
 * (default.configured.audio.sink), and only that one is stored
 * (default-nodes/state-default-nodes.lua). WirePlumber chooses again when an
 * output comes, goes or is chosen; it is told again then. */
static void keep_output(struct extdisplay_audio *a)
{
    if (a->only && strcmp(a->st.def_audio_sink, NODE) != 0 && audio_find_by_ref(&a->st, NODE, AUDIO_NODE_SINK))
        (void)audio_set_current_sink(&a->st, NODE); /* no metadata yet: it comes with an event */
}

ssize_t extdisplay_audio_take(struct extdisplay_audio *a, unsigned char *out, size_t size)
{
    if (size < EXTDISPLAY_AUDIO_MAX) { errno = EINVAL; return -1; }
    size_t n = a->ended ? 0 : sound_take(&a->sound, out);
    if (n) return (ssize_t)n; /* the event that told of it is still there for the next */
    while (audio_iterate(&a->st)) keep_output(a);
    if (a->ended || !a->st.connected) {
        a->ended = 1;
        fprintf(stderr, TAG "it has ended: %s\n", a->st.conn_err[0] ? a->st.conn_err : "PipeWire removed its node");
        return -1;
    }
    n = sound_take(&a->sound, out);
    if (n && sound_waits(&a->sound)) wake_reader(a);
    return (ssize_t)n;
}

void extdisplay_audio_close(struct extdisplay_audio *a)
{
    if (!a) return;
    audio_disconnect(&a->st); /* the stream too, as when the program is killed: its node goes, and WirePlumber sees that */
    free(a);
}
