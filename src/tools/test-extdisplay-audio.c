/*
 * The sound of a view (progs/extdisplay-audio.c):
 *   its messages: header, positions, pieces, silence, what is dropped;
 *   and on a PipeWire and WirePlumber of its own, with two outputs that go
 *   nowhere: a tone that another program plays arrives sample by sample, in
 *   both ways; the speakers go on, or are silent and come back, also after
 *   kill -9; nothing about it is stored.
 *
 *   test-extdisplay-audio [player | view]
 *   (it starts itself: a program that plays the tone; a view with only, to be killed)
 */
#include "../progs/extdisplay-audio.c"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

static char dir[256]; /* of the live part: configuration, sockets, stored state, logs */
static pid_t children[8];
static size_t nchildren;

static void stop(pid_t pid, int sig)
{
    for (size_t i = 0; i < nchildren; i++) {
        if (children[i] != pid) continue;
        children[i] = children[--nchildren];
        kill(pid, sig);
        waitpid(pid, NULL, 0);
        return;
    }
}

static _Noreturn void fail(int line, const char *what)
{
    printf("FAIL extdisplay-audio:%d: %s%s%s\n", line, what, dir[0] ? "; its logs: " : "", dir);
    fflush(stdout);
    while (nchildren) stop(children[nchildren - 1], SIGKILL);
    _exit(1);
}
#define CHECK(expr) do { if (!(expr)) fail(__LINE__, #expr); } while (0)

/* --- The messages --- */

static void check_message(struct sound *s, uint32_t position, const unsigned char *pcm, uint32_t frames)
{
    unsigned char out[EXTDISPLAY_AUDIO_MAX];
    const unsigned char header[] = { 'L', 'A', 'U', '1', position >> 24 & 255, position >> 16 & 255, position >> 8 & 255, position & 255 };
    CHECK(sound_take(s, out) == sizeof header + frames * 4);
    CHECK(memcmp(out, header, sizeof header) == 0 && memcmp(out + sizeof header, pcm, frames * 4) == 0);
}

static void test_messages(void)
{
    static struct sound s;
    static unsigned char pcm[300 * 4], out[EXTDISPLAY_AUDIO_MAX];
    for (size_t i = 0; i < sizeof pcm; i++) pcm[i] = (unsigned char)(i * 7 + i / 256);
    CHECK(sound_take(&s, out) == 0 && !sound_waits(&s));

    sound_put(&s, pcm, 300, 0);
    CHECK(sound_waits(&s));
    check_message(&s, 0, pcm, 128);
    check_message(&s, 128, pcm + 128 * 4, 128);
    check_message(&s, 256, pcm + 256 * 4, 44);
    CHECK(sound_take(&s, out) == 0 && !sound_waits(&s));

    /* A second later; then a clock that is behind the samples changes nothing. */
    sound_put(&s, pcm, 10, 48000);
    sound_put(&s, pcm, 10, 48000);
    check_message(&s, 48000, pcm, 10);
    check_message(&s, 48010, pcm, 10);

    s.position = (UINT64_C(1) << 32) - 64;
    sound_put(&s, pcm, 200, 0);
    check_message(&s, UINT32_MAX - 63, pcm, 128);
    check_message(&s, 64, pcm + 128 * 4, 72);

    /* Nobody took it: the newest stay, once within the ring and once far beyond it. */
    for (uint32_t blocks = SOUND_WAITS + 8; blocks < 1000; blocks = 999) {
        uint32_t first = (uint32_t)s.position;
        for (uint32_t i = 0; i < blocks; i++) sound_put(&s, pcm + i % 100, 128, 0);
        for (uint32_t i = blocks - SOUND_WAITS; i < blocks; i++) check_message(&s, first + i * 128, pcm + i % 100, 128);
        CHECK(sound_take(&s, out) == 0);
        if (blocks == 999) break;
    }
    puts("PASS extdisplay-audio: messages (header, positions, silence, the oldest dropped)");
}

#ifdef CONFIG_PIPEWIRE
/* --- The tone: a saw of 10 Hz, every sample of a period different, never 0;
 * the right channel half of the left --- */

enum { PERIOD = 4800, STEP = 6, LOW = -14397 };

struct player { struct pw_stream *stream; uint32_t at; };

static void play(void *data)
{
    struct player *p = data;
    struct pw_buffer *b = pw_stream_dequeue_buffer(p->stream);
    if (!b) return;
    struct spa_data *d = &b->buffer->datas[0];
    int16_t *out = d->data;
    uint32_t n = d->maxsize / 4;
    if (b->requested && b->requested < n) n = (uint32_t)b->requested;
    for (uint32_t i = 0; i < n; i++, p->at = (p->at + 1) % PERIOD) {
        out[2 * i] = (int16_t)(LOW + STEP * (int)p->at);
        out[2 * i + 1] = out[2 * i] / 2;
    }
    d->chunk->offset = 0;
    d->chunk->stride = 4;
    d->chunk->size = n * 4;
    pw_stream_queue_buffer(p->stream, b);
}

static int player(void)
{
    static const struct pw_stream_events events = { .version = PW_VERSION_STREAM_EVENTS, .process = play };
    struct player p = { 0 };
    pw_init(NULL, NULL);
    struct pw_main_loop *loop = pw_main_loop_new(NULL);
    if (!loop) return 1;
    p.stream = pw_stream_new_simple(pw_main_loop_get_loop(loop), "tone", pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback", PW_KEY_APP_NAME, "tone",
        PW_KEY_NODE_LATENCY, "256/48000", NULL), &events, &p);
    uint8_t buf[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
    struct spa_audio_info_raw info = SPA_AUDIO_INFO_RAW_INIT(.format = SPA_AUDIO_FORMAT_S16, .rate = 48000, .channels = 2,
        .position = { SPA_AUDIO_CHANNEL_FL, SPA_AUDIO_CHANNEL_FR });
    const struct spa_pod *params[] = { spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info) };
    if (!p.stream || pw_stream_connect(p.stream, PW_DIRECTION_OUTPUT, PW_ID_ANY,
            PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS, params, 1) < 0) return 1;
    return pw_main_loop_run(loop);
}

static int view_until_killed(void)
{
    unsigned char m[EXTDISPLAY_AUDIO_MAX];
    struct extdisplay_audio *a = extdisplay_audio_open(1);
    ssize_t n = a ? 0 : -1;
    while (n >= 0) {
        struct pollfd p = { extdisplay_audio_fd(a), POLLIN, 0 };
        if (poll(&p, 1, -1) < 0) return 1;
        while ((n = extdisplay_audio_take(a, m, sizeof m)) > 0) {}
    }
    return 1;
}

/* --- The live part --- */

static struct extdisplay_audio *view;
static struct audio_state seen; /* the graph as another program sees it, with a meter on one output */
static const char *want;
/* What arrived: frames of the tone in a row, each where its position says;
 * silent ones in a row; messages that did not follow the one before. */
static struct { uint32_t next, phase, tone, silent, jumps, messages; } heard;

static void hear(void)
{
    unsigned char m[EXTDISPLAY_AUDIO_MAX];
    ssize_t size;
    while ((size = extdisplay_audio_take(view, m, sizeof m)) > 0) {
        CHECK(size > EXTDISPLAY_AUDIO_HEADER && size % 4 == 0 && size <= 8 + 240 * 4 && memcmp(m, "LAU1", 4) == 0);
        uint32_t position, frames = (uint32_t)(size - EXTDISPLAY_AUDIO_HEADER) / 4;
        memcpy(&position, m + 4, 4);
        position = ntohl(position);
        if (heard.messages++ && position != heard.next) heard.jumps++;
        for (uint32_t i = 0; i < frames; i++) {
            const unsigned char *f = m + EXTDISPLAY_AUDIO_HEADER + 4 * i;
            int l = (int16_t)(f[0] | f[1] << 8), r = (int16_t)(f[2] | f[3] << 8);
            if (!l && !r) { heard.silent++; heard.tone = 0; continue; }
            heard.silent = 0;
            uint32_t phase = (position + i + PERIOD - (uint32_t)((l - LOW + STEP / 2) / STEP)) % PERIOD;
            if (phase == heard.phase && abs(r - l / 2) <= 2) heard.tone++;
            else heard.phase = phase, heard.tone = 0;
        }
        heard.next = position + frames;
    }
    CHECK(size == 0);
}

/* The events of both programs until PRED, at most MS. */
static int wait_for(int (*pred)(void), int ms)
{
    const int64_t end = base_monotonic_ms() + ms;
    while (!pred()) {
        int64_t left = end - base_monotonic_ms();
        if (left <= 0) return 0;
        struct pollfd p[] = {{ audio_poll_fd(&seen), POLLIN, 0 }, { view ? extdisplay_audio_fd(view) : -1, POLLIN, 0 }};
        CHECK(poll(p, 2, (int)left) >= 0 || errno == EINTR);
        (void)audio_iterate(&seen);
        if (p[1].revents) hear();
    }
    return 1;
}

static int never(void) { return 0; }
static int is_default(void) { return strcmp(seen.def_audio_sink, want) == 0; }
static int is_chosen(void) { return strcmp(seen.def_cfg_sink, want) == 0; }
static int has_default(void) { return seen.def_audio_sink[0] != '\0'; }
static int tone(void) { return heard.tone >= 24000; }
static int silence(void) { return heard.silent >= 4800; }
static int loud(void) { return seen.mon_peak > 0.1f; }

static void default_becomes(const char *name)
{
    want = name;
    CHECK(wait_for(is_default, 10000));
}

static void choose(const char *name)
{
    want = name;
    CHECK(audio_set_default(&seen, AUDIO_NODE_SINK, name) == 0 && wait_for(is_chosen, 10000));
}

static void meter(const char *speaker) /* it keeps the output running: silence is measured, not missing */
{
    const struct audio_node *n = audio_find_by_ref(&seen, speaker, AUDIO_NODE_SINK);
    CHECK(n && audio_stream_start(&seen, 1, n->id, speaker, 1, 0) == 0);
}

static void speaker_plays(void)
{
    seen.mon_peak = 0;
    CHECK(wait_for(loud, 10000));
}

static void speaker_is_silent(void)
{
    seen.mon_peak = 0;
    (void)wait_for(never, 300);
    CHECK(seen.mon_peak == 0);
}

static void tone_arrives(void)
{
    heard.tone = 0;
    CHECK(wait_for(tone, 20000));
}

static void open_view(int only)
{
    memset(&heard, 0, sizeof heard);
    view = extdisplay_audio_open(only);
    CHECK(view != NULL && extdisplay_audio_fd(view) >= 0);
    default_becomes(only ? NODE : seen.def_cfg_sink);
}

static void close_view(void)
{
    extdisplay_audio_close(view);
    view = NULL;
    default_becomes(seen.def_cfg_sink);
}

static pid_t start(const char *name, char *const argv[])
{
    char log[sizeof dir + 32];
    snprintf(log, sizeof log, "%s/%s.log", dir, name);
    fflush(NULL);
    CHECK(nchildren < sizeof children / sizeof children[0]);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        int null = open("/dev/null", O_RDONLY | O_CLOEXEC), fd = open(log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || null < 0 || fd < 0 || dup2(null, 0) < 0 || dup2(fd, 1) < 0 ||
            dup2(fd, 2) < 0) _exit(126);
        execv(argv[0], argv);
        _exit(127);
    }
    return children[nchildren++] = pid;
}

static pid_t start_self(char *what) { return start(what, (char *const[]){ "/proc/self/exe", what, NULL }); }

static void write_conf(const char *where, const char *text)
{
    char path[sizeof dir + 64];
    snprintf(path, sizeof path, "%s/cfg/%s", dir, where);
    CHECK(base_mkdir_p(path, 0700) == 0);
    strcat(path, "/90-test.conf");
    FILE *f = fopen(path, "w");
    CHECK(f && fputs(text, f) >= 0 && fclose(f) == 0);
}

static void set_env(const char *name, const char *sub)
{
    char path[sizeof dir + 16];
    snprintf(path, sizeof path, "%s/%s", dir, sub);
    CHECK(base_mkdir_p(path, 0700) == 0 && setenv(name, path, 1) == 0);
}

/* WirePlumber's stored state has TEXT. */
static int stored(const char *text)
{
    char command[sizeof dir + 96];
    snprintf(command, sizeof command, "grep -rqF -- '%s' '%s/state'", text, dir);
    int status = system(command);
    CHECK(status != -1 && WIFEXITED(status) && WEXITSTATUS(status) < 2);
    return WEXITSTATUS(status) == 0;
}

static void test_live(void)
{
    if (access("/usr/bin/pipewire", X_OK) != 0 || access("/usr/bin/wireplumber", X_OK) != 0) {
        puts("SKIP extdisplay-audio: pipewire or wireplumber is not installed; only the messages were checked");
        return;
    }
    const char *tmpdir = getenv("TMPDIR");
    CHECK(snprintf(dir, sizeof dir, "%s/snd.XXXXXX", tmpdir && tmpdir[0] ? tmpdir : "/tmp") < 90); /* sockets are in it */
    CHECK(mkdtemp(dir) != NULL);
    static const char *const others[] = { "PIPEWIRE_REMOTE", "PIPEWIRE_NODE", "PIPEWIRE_PROPS", "PIPEWIRE_LATENCY", "PIPEWIRE_QUANTUM" };
    for (size_t i = 0; i < sizeof others / sizeof others[0]; i++) unsetenv(others[i]);
    set_env("PIPEWIRE_RUNTIME_DIR", "run");
    set_env("XDG_RUNTIME_DIR", "run");
    set_env("XDG_CONFIG_HOME", "cfg");
    set_env("XDG_STATE_HOME", "state");
    set_env("HOME", "home");
    CHECK(setenv("GIO_USE_VFS", "local", 1) == 0);
    write_conf("pipewire/pipewire.conf.d",
        "context.objects = [\n"
        "  { factory = adapter args = { factory.name = support.null-audio-sink node.name = speaker-a\n"
        "      media.class = Audio/Sink audio.position = [ FL FR ] } }\n"
        "  { factory = adapter args = { factory.name = support.null-audio-sink node.name = speaker-b\n"
        "      media.class = Audio/Sink audio.position = [ FL FR ] } }\n"
        "]\n");
    write_conf("wireplumber/wireplumber.conf.d",
        "wireplumber.profiles = { main = {\n"
        "  monitor.alsa = disabled monitor.alsa-midi = disabled monitor.bluez = disabled\n"
        "  monitor.bluez-midi = disabled monitor.v4l2 = disabled monitor.libcamera = disabled\n"
        "} }\n");

    char sock[sizeof dir + 16];
    snprintf(sock, sizeof sock, "%s/run/pipewire-0", dir);
    pid_t server = start("pipewire", (char *const[]){ "/usr/bin/pipewire", NULL });
    for (int i = 0; access(sock, F_OK) != 0 && i < 1000; i++) usleep(10000);
    audio_init(&seen);
    CHECK(audio_connect(&seen) == 0);
    start("wireplumber", (char *const[]){ "/usr/bin/wireplumber", "-p", "main-systemwide", NULL });
    CHECK(wait_for(has_default, 20000));
    choose("speaker-a");
    default_becomes("speaker-a");
    pid_t playing = start_self("player");
    meter("speaker-a");
    speaker_plays();

    /* Both hear it. */
    open_view(0);
    tone_arrives();
    CHECK(is_default());
    speaker_plays();
    int dropped = 0;
    for (int i = 0; i < 5 && !dropped; i++) { /* again when a cycle was lost in between: a machine under load */
        tone_arrives();
        const uint32_t phase = heard.phase, jumps = heard.jumps, messages = heard.messages;
        usleep(500000); /* nobody takes the sound for longer than the ring holds */
        hear();
        CHECK(heard.messages - messages <= 2 * SOUND_WAITS);
        dropped = heard.jumps == jumps + 1 && heard.phase == phase;
    }
    CHECK(dropped);
    choose("speaker-b");
    default_becomes("speaker-b");
    meter("speaker-b");
    speaker_plays();
    tone_arrives();
    close_view();
    speaker_plays();
    puts("PASS extdisplay-audio: both: the tone arrives, through another default output too, and the speakers play on");

    /* Only the viewer hears it, whatever output is chosen meanwhile; its volume is its own. */
    open_view(1);
    tone_arrives();
    speaker_is_silent();
    choose("speaker-a");
    (void)wait_for(never, 500); /* WirePlumber's own choice, and the answer to it */
    default_becomes(NODE);
    meter("speaker-a");
    tone_arrives();
    speaker_is_silent();
    const struct audio_node *own = audio_find_by_ref(&seen, NODE, AUDIO_NODE_SINK);
    CHECK(own && audio_set_prop(&seen, own->id, 1, 1) == 0);
    CHECK(wait_for(silence, 10000));
    close_view();
    speaker_plays();
    open_view(1);
    tone_arrives(); /* not muted: that was the last view's */

    /* The positions' clock goes on while nothing plays. */
    const uint32_t before = heard.next, jumps = heard.jumps;
    const int64_t since = base_monotonic_ms();
    stop(playing, SIGTERM);
    (void)wait_for(never, 500);
    playing = start_self("player");
    tone_arrives();
    const uint32_t gone = heard.next - before, real = (uint32_t)(base_monotonic_ms() - since) * 48;
    CHECK(heard.jumps > jumps && gone >= 500 * 48 + 24000 - 4800 && gone <= real + 48000);
    close_view();
    speaker_plays();
    puts("PASS extdisplay-audio: only: the tone arrives, the speakers are silent and play again when it is closed");

    pid_t killed = start_self("view");
    default_becomes(NODE);
    (void)wait_for(never, 500);
    speaker_is_silent();
    stop(killed, SIGKILL);
    default_becomes("speaker-a");
    speaker_plays();
    (void)wait_for(never, 1500); /* WirePlumber writes its state 1 s after a change (lib/wp/state.c) */
    CHECK(stored("speaker-a") && !stored(NODE) && !stored(":LOCachy="));
    puts("PASS extdisplay-audio: only, killed: the speakers play again, and nothing is stored");

    /* The service ends: so does the sound. */
    open_view(0);
    audio_disconnect(&seen);
    stop(server, SIGTERM);
    unsigned char m[EXTDISPLAY_AUDIO_MAX];
    ssize_t n = 0;
    while (n >= 0) {
        struct pollfd p = { extdisplay_audio_fd(view), POLLIN, 0 };
        CHECK(poll(&p, 1, 10000) == 1);
        while ((n = extdisplay_audio_take(view, m, sizeof m)) > 0) {}
    }
    extdisplay_audio_close(view);
    CHECK(extdisplay_audio_open(1) == NULL && errno != 0);
    puts("PASS extdisplay-audio: the end of the sound service is the end of the sound");

    while (nchildren) stop(children[nchildren - 1], SIGTERM);
    CHECK(base_remove_tree(dir) == 0);
}
#endif

int main(int argc, char **argv)
{
#ifdef CONFIG_PIPEWIRE
    if (argc > 1) return strcmp(argv[1], "player") == 0 ? player() : view_until_killed();
#else
    (void)argc, (void)argv;
#endif
    setvbuf(stdout, NULL, _IOLBF, 0);
    test_messages();
#ifdef CONFIG_PIPEWIRE
    test_live();
#else
    puts("SKIP extdisplay-audio: built without libpipewire-0.3; only the messages were checked");
#endif
    return 0;
}
