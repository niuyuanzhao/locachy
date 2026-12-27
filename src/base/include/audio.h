#ifndef LOCACHY_AUDIO_H
#define LOCACHY_AUDIO_H

#include <stddef.h>
#include <stdint.h>

#define AUDIO_MAX_NODES    128
#define AUDIO_MAX_DEVICES   32
#define AUDIO_MAX_PROFILES  32
#define AUDIO_MAX_ROUTES    32
#define AUDIO_MAX_LINKS    256
#define AUDIO_MAX_CH        16
#define AUDIO_VOL_MAX      150

enum audio_node_kind { AUDIO_NODE_NONE = 0, AUDIO_NODE_SINK, AUDIO_NODE_SOURCE, AUDIO_NODE_PLAYBACK, AUDIO_NODE_RECORDING };
enum audio_dir { AUDIO_DIR_INPUT = 0, AUDIO_DIR_OUTPUT = 1 };
enum audio_node_state { AUDIO_STATE_SUSPENDED = 0, AUDIO_STATE_IDLE = 1, AUDIO_STATE_RUNNING = 2 };
enum audio_test_stage { AUDIO_TEST_IDLE = 0, AUDIO_TEST_LEFT = 1, AUDIO_TEST_GAP = 2, AUDIO_TEST_RIGHT = 3 };

struct audio_pw_bind;
struct audio_pw;
struct audio_state;
struct pw_core;

struct audio_node {
    uint32_t id, serial, device_id;
    int32_t card_profile_device;
    enum audio_node_kind kind;
    int state, muted, has_props, n_channels;
    char name[128], label[160], app[96], media[128];
    float ch_vols[AUDIO_MAX_CH], volume, peak;
    struct audio_pw_bind *pw;
};

struct audio_profile { int32_t index, priority; int available; char name[96], desc[160]; };
struct audio_route {
    int32_t index, device;
    int direction, available, has_props, muted, n_channels;
    char desc[128];
    float ch_vols[AUDIO_MAX_CH], volume;
};
struct audio_device {
    uint32_t id;
    int32_t active_profile;
    int nprofiles, nroutes;
    char name[128], label[160];
    struct audio_profile profiles[AUDIO_MAX_PROFILES];
    struct audio_route routes[AUDIO_MAX_ROUTES];
    struct audio_pw_bind *pw;
};
struct audio_link { uint32_t id, out_node, in_node; };
struct audio_meta_target { uint32_t subject; char target[128]; };
struct audio_test {
    enum audio_test_stage stage;
    uint32_t target_id, sample_rate;
    uint64_t frames_done;
    double phase;
    char target_name[128], target_label[160];
};

struct audio_ops {
    int (*connect)(struct audio_state *st);
    void (*disconnect)(struct audio_state *st);
    int (*poll_fd)(const struct audio_state *st);
    int (*iterate)(struct audio_state *st);
    int (*set_prop)(struct audio_state *st, uint32_t node_id, int is_mute, int val);
    int (*set_default)(struct audio_state *st, enum audio_node_kind kind, const char *node_name);
    int (*set_route)(struct audio_state *st, uint32_t stream_id, const char *target_serial_or_name);
    int (*set_profile)(struct audio_state *st, uint32_t dev_id, int32_t profile_idx);
    int (*stream_start)(struct audio_state *st, int is_monitor, uint32_t node_id, const char *node_name,
                        int capture_sink, int passive);
    void (*stream_stop)(struct audio_state *st, int is_monitor);
};

struct audio_state {
    struct audio_node nodes[AUDIO_MAX_NODES];
    struct audio_device devices[AUDIO_MAX_DEVICES];
    struct audio_link links[AUDIO_MAX_LINKS];
    struct audio_meta_target meta_targets[AUDIO_MAX_NODES];
    int nnodes, ndevices, nlinks, nmeta_targets;
    int connected, dirty, sync_done;
    int sync_seq;
    char def_audio_sink[128], def_cfg_sink[128], def_audio_source[128], def_cfg_source[128];
    char conn_err[160];
    struct audio_test test;
    int test_done_pending;
    int64_t test_started_ms;
    char test_err[128];
    float mon_peak;
    struct audio_pw *pw;
    const struct audio_ops *ops; /* NULL -> default PipeWire backend */
};

/* Pure math, synthesis & graph lookup helpers. */
int audio_linear_to_pct(float linear);
float audio_pct_to_linear(int pct);
void audio_scale_channels(float *ch, int nc, float target_lin);
int audio_test_fill_frames(struct audio_test *t, float *out, uint32_t nframes);
struct audio_node *audio_find_node(struct audio_state *st, uint32_t id);
struct audio_route *audio_find_route(struct audio_state *st, const struct audio_node *n, struct audio_device **dev_out);
int audio_node_volume_pct(struct audio_state *st, const struct audio_node *n);
int audio_node_is_muted(struct audio_state *st, const struct audio_node *n);
const char *audio_default_name(const struct audio_state *st, enum audio_node_kind kind);
void audio_format_label(struct audio_state *st, const struct audio_node *n, char *out, size_t size);
const struct audio_node *audio_find_by_ref(const struct audio_state *st, const char *ref, enum audio_node_kind kind);
const char *audio_meta_target_get(const struct audio_state *st, uint32_t subject);
void audio_meta_target_set(struct audio_state *st, uint32_t subject, const char *target);
const struct audio_node *audio_resolve_stream_target(struct audio_state *st, const struct audio_node *s,
                                                     char *fallback, size_t fsize);

/* Backend lifecycle & mutations (default to PipeWire when st->ops == NULL). */
void audio_init(struct audio_state *st);
int audio_connect(struct audio_state *st);
void audio_disconnect(struct audio_state *st);
int audio_poll_fd(const struct audio_state *st);
int audio_iterate(struct audio_state *st);
int audio_sync_wait(struct audio_state *st, int timeout_ms);
/* Wait up to timeout_ms per phase: graph sync, then the sink notification. */
int audio_wait_default_sink(struct audio_state *st, int timeout_ms, const char *sink);
int audio_set_prop(struct audio_state *st, uint32_t node_id, int is_mute, int val);
int audio_set_default(struct audio_state *st, enum audio_node_kind kind, const char *node_name);
/* The default output from now on, until the session manager chooses again: what
 * it chose itself is overwritten, and nothing is stored (audio_set_default is
 * a person's choice, which is). */
int audio_set_current_sink(struct audio_state *st, const char *node_name);
/* The connection, for a program with streams of its own on it (NULL without
 * one). Its loop is st's: audio_iterate runs them, and they end with it. */
struct pw_core *audio_pw_core(const struct audio_state *st);
int audio_set_route(struct audio_state *st, uint32_t stream_id, const char *target);
int audio_set_profile(struct audio_state *st, uint32_t dev_id, int32_t profile_idx);
int audio_stream_start(struct audio_state *st, int is_monitor, uint32_t node_id, const char *node_name,
                       int capture_sink, int passive);
void audio_stream_stop(struct audio_state *st, int is_monitor);
int audio_test_begin(struct audio_state *st, uint32_t sink_id, const char *sink_name, const char *sink_label);
int audio_test_end(struct audio_state *st);
int audio_test_tick(struct audio_state *st, int64_t now_ms);
void audio_deinit_global(void);

/* Desktop event sounds (XDG sound theme and naming specifications) through
 * libcanberra's pulse driver, one context per process. audio_event_sound
 * plays EVENT_ID (e.g. "audio-volume-change") on the sink SINK_NAME (the
 * default sink when NULL or ""): 0, or -1 when it could not be played or the
 * base was built without libcanberra. audio_event_sound_idle drops the
 * context once nothing plays on it (a no-op without libcanberra). */
int audio_event_sound(const char *event_id, const char *sink_name);
void audio_event_sound_idle(void);

#endif
