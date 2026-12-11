/*
 * mixer: native PipeWire audio mixer for LOCachy.
 * Outputs, Inputs, Playback, Recording, and Profiles backed by ui_app_run()
 * and libpipewire-0.3: route-aware cubic volume/mute, default sink/source,
 * stream routing, device profiles, L->R speaker test, and live peak metering.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "base.h"
#include "file-io.h"
#include "tty-backend.h"
#include "ui-app.h"

#ifndef MIXER_NO_PW
#include <json-c/json.h>
#include <pipewire/extensions/metadata.h>
#include <pipewire/pipewire.h>
#include <spa/param/audio/raw-utils.h>
#include <spa/param/profile.h>
#include <spa/param/props.h>
#include <spa/param/route.h>
#include <spa/pod/builder.h>
#include <spa/pod/iter.h>
#include <spa/pod/parser.h>
#include <spa/utils/json.h>
#include <spa/utils/result.h>
#include "json-helpers.h"
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define FG          theme_rgb(THEME_FG, 0xD0D0D0)
#define BG          theme_rgb(THEME_BG, 0x101820)
#define ACCENT      theme_rgb(THEME_ACCENT, 0x80C0FF)
#define ACCENT_TEXT theme_rgb(THEME_ACCENT_TEXT, 0x80C0FF)
#define ON_ACCENT   theme_rgb(THEME_ON_ACCENT, 0x101820)
#define DIM         theme_rgb(THEME_DIM, 0x9BAAB8)
#define ERROR       theme_rgb(THEME_ERROR, 0xFF9090)
#define WARN        theme_rgb(THEME_WARNING, 0xFFD17A)
#define OK          theme_rgb(THEME_SUCCESS, 0x81D697)
#define BAR_BG      theme_rgb(THEME_SURFACE, 0x1C2836)
#define SEL_BG      theme_rgb(THEME_SELECTION, 0x203448)

#define MIXER_MAX_NODES    128
#define MIXER_MAX_DEVICES   32
#define MIXER_MAX_PROFILES  32
#define MIXER_MAX_ROUTES    32
#define MIXER_MAX_LINKS    256
#define MIXER_MAX_CH        16
#define MIXER_VOL_MAX      150
#define HIT_MUTE           UI_APP_HIT_USER
#define HIT_BAR            (UI_APP_HIT_USER + 256)

enum mixer_tab { TAB_OUTPUTS = 0, TAB_INPUTS, TAB_PLAYBACK, TAB_RECORDING, TAB_PROFILES, NTABS };
enum mixer_node_kind { NODE_NONE = 0, NODE_SINK, NODE_SOURCE, NODE_PLAYBACK, NODE_RECORDING };
enum mixer_dir { MIXER_DIR_INPUT = 0, MIXER_DIR_OUTPUT = 1 };
enum mixer_node_state { STATE_SUSPENDED = 0, STATE_IDLE = 1, STATE_RUNNING = 2 };
enum mixer_test_stage { TEST_IDLE = 0, TEST_LEFT = 1, TEST_GAP = 2, TEST_RIGHT = 3 };
enum mixer_btn { BTN_DEFAULT = 1, BTN_MUTE, BTN_TEST, BTN_ROUTE, BTN_PROFILE, BTN_RECONNECT, BTN_HELP };

#ifndef MIXER_NO_PW
struct mixer_pw_bind {
    uint32_t id;
    struct pw_proxy *proxy;
    struct spa_hook proxy_listener, obj_listener;
    int has_proxy_hook, has_obj_hook;
};
#else
struct mixer_pw_bind { int unused; };
#endif

struct mixer_node {
    uint32_t id, serial, device_id;
    int32_t card_profile_device;
    enum mixer_node_kind kind;
    int state, muted, has_props, n_channels;
    char name[128], label[160], app[96], media[128];
    float ch_vols[MIXER_MAX_CH], volume, peak;
    struct mixer_pw_bind *pw;
};

struct mixer_profile { int32_t index, priority; int available; char name[96], desc[160]; };
struct mixer_route {
    int32_t index, device;
    int direction, has_props, muted, n_channels;
    char desc[128];
    float ch_vols[MIXER_MAX_CH], volume;
};
struct mixer_device {
    uint32_t id;
    int32_t active_profile;
    int nprofiles, nroutes;
    char name[128], label[160];
    struct mixer_profile profiles[MIXER_MAX_PROFILES];
    struct mixer_route routes[MIXER_MAX_ROUTES];
    struct mixer_pw_bind *pw;
};
struct mixer_link { uint32_t id, out_node, in_node; };
struct mixer_meta_target { uint32_t subject; char target[128]; };
struct mixer_test {
    enum mixer_test_stage stage;
    uint32_t target_id, sample_rate;
    uint64_t frames_done;
    double phase;
    char target_name[128], target_label[160];
};
struct mixer_ops {
    int (*connect)(void);
    void (*disconnect)(void);
    int (*poll_fd)(void);
    void (*iterate)(void);
    int (*set_prop)(uint32_t node_id, int is_mute, int val);
    int (*set_default)(enum mixer_node_kind kind, const char *node_name);
    int (*set_route)(uint32_t stream_id, const char *target_serial_or_name);
    int (*set_profile)(uint32_t dev_id, int32_t profile_idx);
    int (*stream_start)(int is_monitor, uint32_t node_id, const char *node_name, int capture_sink, int passive);
    void (*stream_stop)(int is_monitor);
};
struct mixer_cols { int badge_x, badge_w, name_x, name_w, target_x, target_w, vol_x, vol_w, bar_x, bar_w, stat_x, stat_w; };

static const enum mixer_node_kind tab_kinds[NTABS] = {
    [TAB_OUTPUTS] = NODE_SINK, [TAB_INPUTS] = NODE_SOURCE,
    [TAB_PLAYBACK] = NODE_PLAYBACK, [TAB_RECORDING] = NODE_RECORDING, [TAB_PROFILES] = NODE_NONE,
};
static struct mixer_node nodes[MIXER_MAX_NODES];
static struct mixer_device devices[MIXER_MAX_DEVICES];
static struct mixer_link links[MIXER_MAX_LINKS];
static struct mixer_meta_target meta_targets[MIXER_MAX_NODES];
static int nnodes, ndevices, nlinks, nmeta_targets, connected, graph_dirty;
static char def_audio_sink[128], def_cfg_sink[128], def_audio_source[128], def_cfg_source[128], conn_err[160];

static enum mixer_tab cur_tab = TAB_OUTPUTS;
static int tab_items[MIXER_MAX_NODES], tab_count, tab_sel[NTABS], tab_top[NTABS];
static uint32_t tab_sel_id[NTABS];

static struct mixer_test test_state;
static int test_done_pending, mon_is_mic_test, mic_test_active;
static uint32_t mon_node_id, mic_test_id;
static int64_t test_started_ms, mic_test_until_ms, last_tick_ms;
static float mon_peak;
static char test_err[128];

static int drag_row = -1, quit_asked, notice_role = THEME_ACCENT_TEXT;
static char notice[320];
static struct pollfd pw_pfd;
static struct ui_app mixer_app;

static const struct ui_help_line mixer_keys[] = {
    { "Tab, Shift+Tab, 1-5", N_("Switch section: Outputs, Inputs, Playback, Recording, Profiles") },
    { "Up, Down, PgUp, PgDn", N_("Select device, stream, or profile") },
    { "Left, Right, -, +", N_("Adjust volume by 5% (Shift: 1%); on Profiles: cycle profile") },
    { "m, Space", N_("Toggle mute on selected output, input, or stream") },
    { "Enter", N_("Set default output/input, pick stream route, or pick device profile") },
    { "t", N_("Outputs: test Left/Right speakers; Inputs: live microphone level check") },
    { "r, F5", N_("Reconnect to audio service or refresh") },
    { "Esc", N_("Stop active speaker test or microphone check") },
    { NULL, NULL },
};

/* --- Pure math, lookup, and stereo test synthesis --- */

__attribute__((format(printf, 2, 3)))
static void say_notice(int role, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(notice, sizeof notice, fmt, ap);
    va_end(ap);
    notice_role = role;
}

static int linear_to_pct(float linear)
{
    return linear <= 0.0f ? 0 : base_clamp((int)lround(cbrt((double)linear) * 100.0), 0, MIXER_VOL_MAX);
}

static float pct_to_linear(int pct)
{
    double v = (double)base_clamp(pct, 0, MIXER_VOL_MAX) / 100.0;
    return (float)(v * v * v);
}

static void scale_channel_vols(float *ch, int nc, float target_lin)
{
    float mx = 0.0f;
    for (int i = 0; i < nc; i++) if (ch[i] > mx) mx = ch[i];
    for (int i = 0; i < nc; i++) ch[i] = mx > 1e-6f ? ch[i] * (target_lin / mx) : target_lin;
}

static int mixer_test_fill_frames(struct mixer_test *t, float *out, uint32_t nframes)
{
    if (!t || !out || nframes == 0) return (t && t->stage != TEST_IDLE) ? 1 : 0;
    uint32_t sr = t->sample_rate ? t->sample_rate : 48000u;
    uint64_t dur = (uint64_t)llround(0.55 * (double)sr), gap = (uint64_t)llround(0.15 * (double)sr);
    uint64_t fade = (uint64_t)llround(0.015 * (double)sr), t_right = dur + gap, t_end = t_right + dur;
    for (uint32_t i = 0; i < nframes; i++) {
        uint64_t pos = t->frames_done;
        if (t->stage == TEST_IDLE || pos >= t_end) {
            out[2 * i] = out[2 * i + 1] = 0.0f; t->stage = TEST_IDLE; continue;
        }
        enum mixer_test_stage st = pos < dur ? TEST_LEFT : pos < t_right ? TEST_GAP : TEST_RIGHT;
        if (st != t->stage) { t->stage = st; t->phase = 0.0; }
        if (st == TEST_GAP) {
            out[2 * i] = out[2 * i + 1] = 0.0f;
        } else {
            uint64_t loc = st == TEST_LEFT ? pos : pos - t_right;
            double env = 1.0;
            if (fade > 0 && loc < fade) env = 0.5 * (1.0 - cos(M_PI * (double)loc / (double)fade));
            else if (fade > 0 && dur > fade && loc >= dur - fade)
                env = 0.5 * (1.0 - cos(M_PI * (double)(dur - 1 - loc) / (double)fade));
            float s = (float)(0.22 * env * sin(t->phase));
            out[2 * i] = st == TEST_LEFT ? s : 0.0f;
            out[2 * i + 1] = st == TEST_RIGHT ? s : 0.0f;
            t->phase += 2.0 * M_PI * (st == TEST_LEFT ? 440.0 : 554.37) / (double)sr;
            if (t->phase >= 2.0 * M_PI) t->phase -= 2.0 * M_PI;
        }
        t->frames_done++;
    }
    if (t->frames_done >= t_end) { t->stage = TEST_IDLE; return 0; }
    return 1;
}

static struct mixer_node *find_node(uint32_t id)
{
    for (int i = 0; i < nnodes; i++) if (nodes[i].id == id) return &nodes[i];
    return NULL;
}

static struct mixer_device *find_device(uint32_t id)
{
    for (int i = 0; i < ndevices; i++) if (devices[i].id == id) return &devices[i];
    return NULL;
}

static struct mixer_route *find_node_route(const struct mixer_node *n, struct mixer_device **dev_out)
{
    if (dev_out) *dev_out = NULL;
    if (!n || !n->device_id || n->card_profile_device < 0 || (n->kind != NODE_SINK && n->kind != NODE_SOURCE)) return NULL;
    struct mixer_device *d = find_device(n->device_id);
    if (!d) return NULL;
    int want = n->kind == NODE_SINK ? MIXER_DIR_OUTPUT : MIXER_DIR_INPUT;
    for (int i = 0; i < d->nroutes; i++)
        if (d->routes[i].device == n->card_profile_device && d->routes[i].direction == want) {
            if (dev_out) *dev_out = d;
            return &d->routes[i];
        }
    return NULL;
}

static int node_volume_pct(const struct mixer_node *n)
{
    if (!n) return 0;
    const struct mixer_route *r = find_node_route(n, NULL);
    const float *ch = (r && r->has_props) ? r->ch_vols : n->ch_vols;
    int nc = (r && r->has_props) ? r->n_channels : n->n_channels;
    float mx = (r && r->has_props) ? r->volume : n->volume;
    if (nc > 0) { mx = 0.0f; for (int i = 0; i < nc; i++) if (ch[i] > mx) mx = ch[i]; }
    return linear_to_pct(mx);
}

static int node_is_muted(const struct mixer_node *n)
{
    const struct mixer_route *r = n ? find_node_route(n, NULL) : NULL;
    return !n ? 0 : (r && r->has_props) ? r->muted : n->muted;
}

static const char *effective_default_name(enum mixer_node_kind kind)
{
    if (kind == NODE_SINK) return def_audio_sink[0] ? def_audio_sink : def_cfg_sink;
    if (kind == NODE_SOURCE) return def_audio_source[0] ? def_audio_source : def_cfg_source;
    return "";
}

static void format_node_label(const struct mixer_node *n, char *out, size_t size)
{
    if (!n) { base_copy_z(out, size, ""); return; }
    const struct mixer_route *r = find_node_route(n, NULL);
    if (r && r->desc[0] && !strstr(n->label, r->desc)) snprintf(out, size, "%s (%s)", n->label, r->desc);
    else base_copy_z(out, size, n->label);
}

static const struct mixer_node *find_node_by_ref(const char *ref, enum mixer_node_kind kind)
{
    if (!ref || !ref[0]) return NULL;
    char *end = NULL;
    unsigned long num = strtoul(ref, &end, 10);
    int is_num = end && *end == '\0';
    for (int i = 0; i < nnodes; i++) {
        if (kind != NODE_NONE && nodes[i].kind != kind) continue;
        if (strcmp(nodes[i].name, ref) == 0) return &nodes[i];
        if (is_num && ((nodes[i].serial && nodes[i].serial == (uint32_t)num) || nodes[i].id == (uint32_t)num)) return &nodes[i];
    }
    return NULL;
}

static const char *find_meta_target(uint32_t subject)
{
    for (int i = 0; i < nmeta_targets; i++)
        if (meta_targets[i].subject == subject) return meta_targets[i].target;
    return "";
}

static void set_meta_target(uint32_t subject, const char *target)
{
    for (int i = 0; i < nmeta_targets; i++) {
        if (meta_targets[i].subject != subject) continue;
        if (!target || !target[0]) {
            if (i + 1 < nmeta_targets)
                memmove(&meta_targets[i], &meta_targets[i + 1], (size_t)(nmeta_targets - i - 1) * sizeof meta_targets[0]);
            nmeta_targets--;
        } else {
            base_copy_z(meta_targets[i].target, sizeof meta_targets[i].target, target);
        }
        return;
    }
    if (target && target[0] && nmeta_targets < MIXER_MAX_NODES) {
        meta_targets[nmeta_targets].subject = subject;
        base_copy_z(meta_targets[nmeta_targets].target, sizeof meta_targets[nmeta_targets].target, target);
        nmeta_targets++;
    }
}

static const struct mixer_node *resolve_stream_target(const struct mixer_node *s, char *fallback, size_t fsize)
{
    if (fallback && fsize) fallback[0] = '\0';
    if (!s || (s->kind != NODE_PLAYBACK && s->kind != NODE_RECORDING)) return NULL;
    enum mixer_node_kind want = s->kind == NODE_PLAYBACK ? NODE_SINK : NODE_SOURCE;
    for (int k = 0; k < nlinks; k++) {
        uint32_t pid = (s->kind == NODE_PLAYBACK && links[k].out_node == s->id) ? links[k].in_node :
                       (s->kind == NODE_RECORDING && links[k].in_node == s->id) ? links[k].out_node : 0;
        const struct mixer_node *peer = pid ? find_node(pid) : NULL;
        if (peer && (peer->kind == want || (s->kind == NODE_RECORDING && peer->kind == NODE_SINK))) return peer;
    }
    const char *ov = find_meta_target(s->id);
    if (ov[0]) {
        const struct mixer_node *peer = find_node_by_ref(ov, want);
        if (peer) return peer;
        if (fallback && fsize) base_copy_z(fallback, fsize, ov);
    }
    return NULL;
}

/* --- PipeWire backend --- */

#ifndef MIXER_NO_PW

static int pw_inited, pw_loop_entered, pw_disconnected;
static struct pw_loop *pw_loop;
static struct pw_context *pw_ctx;
static struct pw_core *pw_core;
static struct pw_registry *pw_registry;
static struct spa_hook pw_core_listener, pw_reg_listener, pw_test_listener, pw_mon_listener;
static struct mixer_pw_bind *pw_meta_bind;
static uint32_t pw_meta_id;
static struct pw_stream *pw_test_stream, *pw_mon_stream;

static void destroy_pw_bind(struct mixer_pw_bind **bp)
{
    if (!bp || !*bp) return;
    struct mixer_pw_bind *b = *bp;
    *bp = NULL;
    if (b->has_obj_hook) { spa_hook_remove(&b->obj_listener); b->has_obj_hook = 0; }
    if (b->has_proxy_hook) { spa_hook_remove(&b->proxy_listener); b->has_proxy_hook = 0; }
    if (b->proxy) { struct pw_proxy *p = b->proxy; b->proxy = NULL; pw_proxy_destroy(p); }
    free(b);
}

static void on_proxy_destroy(void *data)
{
    struct mixer_pw_bind *b = data;
    if (b->has_obj_hook) { spa_hook_remove(&b->obj_listener); b->has_obj_hook = 0; }
    if (b->has_proxy_hook) { spa_hook_remove(&b->proxy_listener); b->has_proxy_hook = 0; }
    b->proxy = NULL;
}

static const struct pw_proxy_events pw_proxy_cbs = { .version = PW_VERSION_PROXY_EVENTS, .destroy = on_proxy_destroy };

static void parse_props_pod(const struct spa_pod *pod, int *has_props, int *muted,
                            int *n_channels, float ch_vols[MIXER_MAX_CH], float *volume)
{
    if (!pod || !spa_pod_is_object(pod)) return;
    const struct spa_pod_object *obj = (const struct spa_pod_object *)pod;
    struct spa_pod_prop *prop;
    SPA_POD_OBJECT_FOREACH(obj, prop) {
        if (prop->key == SPA_PROP_mute) {
            bool b = false;
            if (spa_pod_get_bool(&prop->value, &b) == 0) { *muted = b ? 1 : 0; *has_props = 1; }
        } else if (prop->key == SPA_PROP_volume) {
            float v = 1.0f;
            if (spa_pod_get_float(&prop->value, &v) == 0) { *volume = v; *has_props = 1; }
        } else if (prop->key == SPA_PROP_channelVolumes && spa_pod_is_array(&prop->value)) {
            const struct spa_pod_array *arr = (const struct spa_pod_array *)&prop->value;
            uint32_t n = 0;
            const float *vals = (arr->body.child.type == SPA_TYPE_Float && arr->body.child.size == sizeof(float))
                                ? spa_pod_get_array(&prop->value, &n) : NULL;
            if (vals) {
                int cnt = n > (uint32_t)MIXER_MAX_CH ? MIXER_MAX_CH : (int)n;
                for (int i = 0; i < cnt; i++) ch_vols[i] = vals[i];
                *n_channels = cnt; *has_props = 1;
            }
        }
    }
}

static void update_node_props(struct mixer_node *n, const struct spa_dict *props)
{
    if (!n || !props) return;
    const char *s;
    if ((s = spa_dict_lookup(props, PW_KEY_NODE_NAME))) base_copy_z(n->name, sizeof n->name, s);
    if ((s = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL))) n->serial = (uint32_t)strtoul(s, NULL, 10);
    if ((s = spa_dict_lookup(props, PW_KEY_DEVICE_ID))) n->device_id = (uint32_t)strtoul(s, NULL, 10);
    if ((s = spa_dict_lookup(props, "card.profile.device"))) n->card_profile_device = (int32_t)strtol(s, NULL, 10);
    if ((s = spa_dict_lookup(props, PW_KEY_APP_NAME))) base_copy_z(n->app, sizeof n->app, s);
    if ((s = spa_dict_lookup(props, PW_KEY_MEDIA_NAME))) base_copy_z(n->media, sizeof n->media, s);
    const char *desc = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION), *nick = spa_dict_lookup(props, PW_KEY_NODE_NICK);
    if (n->kind == NODE_PLAYBACK || n->kind == NODE_RECORDING) {
        if (n->app[0] && n->media[0] && strcmp(n->app, n->media) != 0)
            snprintf(n->label, sizeof n->label, "%.60s: %.90s", n->app, n->media);
        else base_copy_z(n->label, sizeof n->label, n->app[0] ? n->app : (desc && desc[0]) ? desc : n->media[0] ? n->media : n->name);
    } else {
        base_copy_z(n->label, sizeof n->label, (desc && desc[0]) ? desc : (nick && nick[0]) ? nick : n->name);
    }
    if (!n->label[0]) snprintf(n->label, sizeof n->label, "Node #%u", n->id);
}

static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
    (void)data; (void)seq;
    if (id == PW_ID_CORE && (res == -EPIPE || res == -ECONNRESET || res == -EIO || res == -ESHUTDOWN || res == -ENOENT)) {
        pw_disconnected = 1; connected = 0; graph_dirty = 1;
        base_copy_z(conn_err, sizeof conn_err, message && message[0] ? message : spa_strerror(res));
    }
}
static const struct pw_core_events pw_core_cbs = { .version = PW_VERSION_CORE_EVENTS, .error = on_core_error };

static void on_node_info(void *data, const struct pw_node_info *info)
{
    struct mixer_pw_bind *b = data;
    struct mixer_node *n = find_node(b->id);
    if (!n || !info) return;
    if (info->change_mask & PW_NODE_CHANGE_MASK_STATE) {
        n->state = info->state == PW_NODE_STATE_RUNNING ? STATE_RUNNING :
                   info->state == PW_NODE_STATE_IDLE ? STATE_IDLE : STATE_SUSPENDED;
        graph_dirty = 1;
    }
    if ((info->change_mask & PW_NODE_CHANGE_MASK_PROPS) && info->props) { update_node_props(n, info->props); graph_dirty = 1; }
    if ((info->change_mask & PW_NODE_CHANGE_MASK_PARAMS) && !n->has_props && b->proxy) {
        for (uint32_t i = 0; i < info->n_params; i++)
            if (info->params[i].id == SPA_PARAM_Props && (info->params[i].flags & SPA_PARAM_INFO_READ)) {
                pw_node_enum_params((struct pw_node *)b->proxy, 0, SPA_PARAM_Props, 0, UINT32_MAX, NULL); break;
            }
    }
}

static void on_node_param(void *data, int seq, uint32_t id, uint32_t index, uint32_t next, const struct spa_pod *param)
{
    (void)seq; (void)index; (void)next;
    struct mixer_node *n = find_node(((struct mixer_pw_bind *)data)->id);
    if (!n || id != SPA_PARAM_Props || !param) return;
    parse_props_pod(param, &n->has_props, &n->muted, &n->n_channels, n->ch_vols, &n->volume);
    graph_dirty = 1;
}
static const struct pw_node_events pw_node_cbs = { .version = PW_VERSION_NODE_EVENTS, .info = on_node_info, .param = on_node_param };

static void on_device_info(void *data, const struct pw_device_info *info)
{
    struct mixer_device *d = find_device(((struct mixer_pw_bind *)data)->id);
    if (!d || !info || !(info->change_mask & PW_DEVICE_CHANGE_MASK_PROPS) || !info->props) return;
    const char *name = spa_dict_lookup(info->props, PW_KEY_DEVICE_NAME);
    const char *desc = spa_dict_lookup(info->props, PW_KEY_DEVICE_DESCRIPTION);
    const char *nick = spa_dict_lookup(info->props, PW_KEY_DEVICE_NICK);
    if (name && name[0]) base_copy_z(d->name, sizeof d->name, name);
    base_copy_z(d->label, sizeof d->label, (desc && desc[0]) ? desc : (nick && nick[0]) ? nick : d->name);
    if (!d->label[0]) snprintf(d->label, sizeof d->label, "Device #%u", d->id);
    graph_dirty = 1;
}

static void on_device_param(void *data, int seq, uint32_t id, uint32_t index, uint32_t next, const struct spa_pod *param)
{
    (void)seq; (void)next;
    struct mixer_device *d = find_device(((struct mixer_pw_bind *)data)->id);
    if (!d || !param || !spa_pod_is_object(param)) return;
    const struct spa_pod_object *obj = (const struct spa_pod_object *)param;
    struct spa_pod_prop *prop;
    if (id == SPA_PARAM_EnumProfile) {
        if (index == 0) d->nprofiles = 0;
        struct mixer_profile p = { .index = -1 };
        const char *pname = NULL, *pdesc = NULL;
        uint32_t avail = 0;
        SPA_POD_OBJECT_FOREACH(obj, prop) {
            if (prop->key == SPA_PARAM_PROFILE_index) spa_pod_get_int(&prop->value, &p.index);
            else if (prop->key == SPA_PARAM_PROFILE_name) spa_pod_get_string(&prop->value, &pname);
            else if (prop->key == SPA_PARAM_PROFILE_description) spa_pod_get_string(&prop->value, &pdesc);
            else if (prop->key == SPA_PARAM_PROFILE_priority) spa_pod_get_int(&prop->value, &p.priority);
            else if (prop->key == SPA_PARAM_PROFILE_available && spa_pod_get_id(&prop->value, &avail) == 0)
                p.available = avail == SPA_PARAM_AVAILABILITY_yes ? 2 : avail == SPA_PARAM_AVAILABILITY_no ? 1 : 0;
        }
        if (p.index < 0) return;
        base_copy_z(p.name, sizeof p.name, pname ? pname : "");
        base_copy_z(p.desc, sizeof p.desc, (pdesc && pdesc[0]) ? pdesc : p.name);
        for (int i = 0; i < d->nprofiles; i++)
            if (d->profiles[i].index == p.index) { d->profiles[i] = p; graph_dirty = 1; return; }
        if (d->nprofiles < MIXER_MAX_PROFILES) { d->profiles[d->nprofiles++] = p; graph_dirty = 1; }
    } else if (id == SPA_PARAM_Profile) {
        int32_t idx = -1;
        SPA_POD_OBJECT_FOREACH(obj, prop) if (prop->key == SPA_PARAM_PROFILE_index) spa_pod_get_int(&prop->value, &idx);
        if (idx >= 0) { d->active_profile = idx; graph_dirty = 1; }
    } else if (id == SPA_PARAM_Route) {
        if (index == 0) d->nroutes = 0;
        struct mixer_route r = { .index = -1, .device = -1, .volume = 1.0f };
        const char *rname = NULL, *rdesc = NULL;
        uint32_t dir = SPA_DIRECTION_OUTPUT;
        SPA_POD_OBJECT_FOREACH(obj, prop) {
            if (prop->key == SPA_PARAM_ROUTE_index) spa_pod_get_int(&prop->value, &r.index);
            else if (prop->key == SPA_PARAM_ROUTE_device) spa_pod_get_int(&prop->value, &r.device);
            else if (prop->key == SPA_PARAM_ROUTE_direction) spa_pod_get_id(&prop->value, &dir);
            else if (prop->key == SPA_PARAM_ROUTE_name) spa_pod_get_string(&prop->value, &rname);
            else if (prop->key == SPA_PARAM_ROUTE_description) spa_pod_get_string(&prop->value, &rdesc);
            else if (prop->key == SPA_PARAM_ROUTE_props)
                parse_props_pod(&prop->value, &r.has_props, &r.muted, &r.n_channels, r.ch_vols, &r.volume);
        }
        if (r.index < 0 || r.device < 0) return;
        r.direction = dir == SPA_DIRECTION_INPUT ? MIXER_DIR_INPUT : MIXER_DIR_OUTPUT;
        base_copy_z(r.desc, sizeof r.desc, (rdesc && rdesc[0]) ? rdesc : (rname ? rname : ""));
        for (int i = 0; i < d->nroutes; i++)
            if (d->routes[i].index == r.index && d->routes[i].device == r.device) { d->routes[i] = r; graph_dirty = 1; return; }
        if (d->nroutes < MIXER_MAX_ROUTES) { d->routes[d->nroutes++] = r; graph_dirty = 1; }
    }
}
static const struct pw_device_events pw_device_cbs = { .version = PW_VERSION_DEVICE_EVENTS, .info = on_device_info, .param = on_device_param };

static int on_meta_property(void *data, uint32_t subject, const char *key, const char *type, const char *value)
{
    (void)data; (void)type;
    if (subject == PW_ID_CORE) {
        if (!key) { def_audio_sink[0] = def_cfg_sink[0] = def_audio_source[0] = def_cfg_source[0] = '\0'; }
        else {
            char *dst = strcmp(key, "default.audio.sink") == 0 ? def_audio_sink :
                        strcmp(key, "default.configured.audio.sink") == 0 ? def_cfg_sink :
                        strcmp(key, "default.audio.source") == 0 ? def_audio_source :
                        strcmp(key, "default.configured.audio.source") == 0 ? def_cfg_source : NULL;
            if (dst) {
                dst[0] = '\0';
                struct json_object *o = (value && value[0]) ? jobj_parse_strict(value, strlen(value), 4, 0) : NULL;
                if (o) {
                    base_copy_z(dst, 128, jobj_str(o, "name", ""));
                    json_object_put(o);
                } else if (value && value[0]) {
                    struct spa_json it[2];
                    char k[32], v[128];
                    spa_json_init(&it[0], value, strlen(value));
                    if (spa_json_enter_object(&it[0], &it[1]) > 0) {
                        while (spa_json_get_string(&it[1], k, (int)sizeof k) > 0) {
                            if (strcmp(k, "name") == 0 && spa_json_get_string(&it[1], v, (int)sizeof v) > 0) {
                                base_copy_z(dst, 128, v);
                                break;
                            }
                            const char *skip = NULL;
                            if (spa_json_next(&it[1], &skip) <= 0) break;
                        }
                    }
                }
            }
        }
        graph_dirty = 1;
        return 0;
    }
    if (!key) { set_meta_target(subject, NULL); graph_dirty = 1; }
    else if (strcmp(key, "target.object") == 0 || strcmp(key, "target.node") == 0) {
        set_meta_target(subject, value);
        graph_dirty = 1;
    }
    return 0;
}
static const struct pw_metadata_events pw_meta_cbs = { .version = PW_VERSION_METADATA_EVENTS, .property = on_meta_property };

static struct mixer_pw_bind *bind_pw_object(uint32_t id, const char *type, uint32_t ver, const void *events)
{
    struct mixer_pw_bind *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    b->id = id;
    if (!(b->proxy = pw_registry_bind(pw_registry, id, type, ver, 0))) { free(b); return NULL; }
    pw_proxy_add_listener(b->proxy, &b->proxy_listener, &pw_proxy_cbs, b);
    pw_proxy_add_object_listener(b->proxy, &b->obj_listener, events, b);
    b->has_proxy_hook = b->has_obj_hook = 1;
    return b;
}

static void on_registry_global(void *data, uint32_t id, uint32_t permissions,
                               const char *type, uint32_t version, const struct spa_dict *props)
{
    (void)data; (void)permissions; (void)version;
    if (!type || !props) return;
    if (strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
        const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME), *mc = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        if (!mc || (name && (!strcmp(name, "locachy-mixer-test") || !strcmp(name, "locachy-mixer-peak")))) return;
        enum mixer_node_kind kind =
            (!strcmp(mc, "Audio/Sink") || !strcmp(mc, "Audio/Duplex")) ? NODE_SINK :
            (!strcmp(mc, "Audio/Source") || !strcmp(mc, "Audio/Source/Virtual")) ? NODE_SOURCE :
            !strcmp(mc, "Stream/Output/Audio") ? NODE_PLAYBACK : !strcmp(mc, "Stream/Input/Audio") ? NODE_RECORDING : NODE_NONE;
        if (kind == NODE_NONE || nnodes >= MIXER_MAX_NODES || find_node(id)) return;
        struct mixer_node *n = &nodes[nnodes++];
        *n = (struct mixer_node){ .id = id, .card_profile_device = -1, .kind = kind, .volume = 1.0f };
        update_node_props(n, props);
        n->pw = bind_pw_object(id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, &pw_node_cbs);
        if (n->pw && n->pw->proxy) {
            uint32_t sub[1] = { SPA_PARAM_Props };
            pw_node_subscribe_params((struct pw_node *)n->pw->proxy, sub, 1);
        }
        graph_dirty = 1;
    } else if (strcmp(type, PW_TYPE_INTERFACE_Device) == 0) {
        const char *mc = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        if (!mc || strncmp(mc, "Audio/Device", 12) != 0 || ndevices >= MIXER_MAX_DEVICES || find_device(id)) return;
        struct mixer_device *d = &devices[ndevices++];
        *d = (struct mixer_device){ .id = id, .active_profile = -1 };
        const char *name = spa_dict_lookup(props, PW_KEY_DEVICE_NAME);
        const char *desc = spa_dict_lookup(props, PW_KEY_DEVICE_DESCRIPTION), *nick = spa_dict_lookup(props, PW_KEY_DEVICE_NICK);
        base_copy_z(d->name, sizeof d->name, name ? name : "");
        base_copy_z(d->label, sizeof d->label, (desc && desc[0]) ? desc : (nick && nick[0]) ? nick : d->name);
        if (!d->label[0]) snprintf(d->label, sizeof d->label, "Device #%u", id);
        d->pw = bind_pw_object(id, PW_TYPE_INTERFACE_Device, PW_VERSION_DEVICE, &pw_device_cbs);
        if (d->pw && d->pw->proxy) {
            uint32_t sub[3] = { SPA_PARAM_EnumProfile, SPA_PARAM_Profile, SPA_PARAM_Route };
            pw_device_subscribe_params((struct pw_device *)d->pw->proxy, sub, 3);
        }
        graph_dirty = 1;
    } else if (strcmp(type, PW_TYPE_INTERFACE_Link) == 0) {
        const char *os = spa_dict_lookup(props, PW_KEY_LINK_OUTPUT_NODE), *is = spa_dict_lookup(props, PW_KEY_LINK_INPUT_NODE);
        if (!os || !is || nlinks >= MIXER_MAX_LINKS) return;
        links[nlinks++] = (struct mixer_link){ id, (uint32_t)strtoul(os, NULL, 10), (uint32_t)strtoul(is, NULL, 10) };
        graph_dirty = 1;
    } else if (strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0) {
        const char *mn = spa_dict_lookup(props, "metadata.name");
        if (!mn || strcmp(mn, "default") != 0) return;
        destroy_pw_bind(&pw_meta_bind);
        pw_meta_id = id;
        pw_meta_bind = bind_pw_object(id, PW_TYPE_INTERFACE_Metadata, PW_VERSION_METADATA, &pw_meta_cbs);
    }
}

static void on_registry_remove(void *data, uint32_t id)
{
    (void)data;
    if (test_state.stage != TEST_IDLE && test_state.target_id == id) test_done_pending = 1;
    for (int i = 0; i < nnodes; i++) if (nodes[i].id == id) {
        destroy_pw_bind(&nodes[i].pw);
        set_meta_target(id, NULL);
        if (i + 1 < nnodes) memmove(&nodes[i], &nodes[i + 1], (size_t)(nnodes - i - 1) * sizeof nodes[0]);
        nnodes--; graph_dirty = 1; return;
    }
    for (int i = 0; i < ndevices; i++) if (devices[i].id == id) {
        destroy_pw_bind(&devices[i].pw);
        if (i + 1 < ndevices) memmove(&devices[i], &devices[i + 1], (size_t)(ndevices - i - 1) * sizeof devices[0]);
        ndevices--; graph_dirty = 1; return;
    }
    for (int i = 0; i < nlinks; i++) if (links[i].id == id) {
        if (i + 1 < nlinks) memmove(&links[i], &links[i + 1], (size_t)(nlinks - i - 1) * sizeof links[0]);
        nlinks--; graph_dirty = 1; return;
    }
    if (pw_meta_id && id == pw_meta_id) {
        destroy_pw_bind(&pw_meta_bind); pw_meta_id = 0; nmeta_targets = 0;
        def_audio_sink[0] = def_cfg_sink[0] = def_audio_source[0] = def_cfg_source[0] = '\0';
        graph_dirty = 1;
    }
}
static const struct pw_registry_events pw_reg_cbs = {
    .version = PW_VERSION_REGISTRY_EVENTS, .global = on_registry_global, .global_remove = on_registry_remove,
};

static void on_test_state(void *data, enum pw_stream_state old, enum pw_stream_state state, const char *error)
{
    (void)data; (void)old;
    if (state == PW_STREAM_STATE_ERROR) {
        base_copy_z(test_err, sizeof test_err, error && error[0] ? error : _("Speaker test stream error"));
        test_state.stage = TEST_IDLE; test_done_pending = 1;
    }
}

static void on_test_process(void *data)
{
    (void)data;
    struct pw_buffer *b = pw_test_stream ? pw_stream_dequeue_buffer(pw_test_stream) : NULL;
    if (!b) return;
    struct spa_buffer *buf = b->buffer;
    float *dst = buf->datas[0].data;
    if (dst && buf->datas[0].chunk) {
        uint32_t stride = 2u * (uint32_t)sizeof(float), max_f = buf->datas[0].maxsize / stride;
        uint32_t nf = (b->requested > 0 && b->requested < (uint64_t)max_f) ? (uint32_t)b->requested :
                      (b->requested == 0 && max_f > 1024u) ? 1024u : max_f;
        if (!mixer_test_fill_frames(&test_state, dst, nf)) test_done_pending = 1;
        buf->datas[0].chunk->offset = 0;
        buf->datas[0].chunk->stride = (int32_t)stride;
        buf->datas[0].chunk->size = nf * stride;
    }
    pw_stream_queue_buffer(pw_test_stream, b);
}

static void on_mon_process(void *data)
{
    (void)data;
    struct pw_buffer *b = pw_mon_stream ? pw_stream_dequeue_buffer(pw_mon_stream) : NULL;
    if (!b) return;
    struct spa_buffer *buf = b->buffer;
    const uint8_t *raw = buf->datas[0].data;
    if (raw && buf->datas[0].chunk && buf->datas[0].chunk->offset < buf->datas[0].maxsize) {
        uint32_t off = buf->datas[0].chunk->offset, sz = buf->datas[0].chunk->size;
        uint32_t avail = buf->datas[0].maxsize - off;
        if (sz > avail) sz = avail;
        const float *p = (const float *)(raw + off);
        uint32_t n = sz / (uint32_t)sizeof(float);
        float pk = 0.0f;
        for (uint32_t i = 0; i < n; i++) { float a = fabsf(p[i]); if (a > pk) pk = a; }
        if (pk > 1.0f) pk = 1.0f;
        if (pk > mon_peak) mon_peak = pk;
    }
    pw_stream_queue_buffer(pw_mon_stream, b);
}

static const struct pw_stream_events pw_test_cbs = { .version = PW_VERSION_STREAM_EVENTS, .state_changed = on_test_state, .process = on_test_process };
static const struct pw_stream_events pw_mon_cbs = { .version = PW_VERSION_STREAM_EVENTS, .process = on_mon_process };

static void pw_stream_stop(int is_monitor)
{
    struct pw_stream **sp = is_monitor ? &pw_mon_stream : &pw_test_stream;
    struct spa_hook *hook = is_monitor ? &pw_mon_listener : &pw_test_listener;
    if (*sp) { spa_hook_remove(hook); pw_stream_destroy(*sp); *sp = NULL; }
}

static int pw_stream_start(int is_monitor, uint32_t node_id, const char *node_name, int capture_sink, int passive)
{
    (void)node_id;
    if (!pw_core || !node_name || !node_name[0]) return -1;
    pw_stream_stop(is_monitor);
    struct pw_stream **sp = is_monitor ? &pw_mon_stream : &pw_test_stream;
    struct spa_hook *hook = is_monitor ? &pw_mon_listener : &pw_test_listener;
    const struct pw_stream_events *cbs = is_monitor ? &pw_mon_cbs : &pw_test_cbs;
    const char *name = is_monitor ? "locachy-mixer-peak" : "locachy-mixer-test";
    struct pw_properties *p;
    if (is_monitor) {
        mon_peak = 0.0f;
        p = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture",
            PW_KEY_APP_NAME, "LOCachy Mixer", PW_KEY_NODE_NAME, name,
            PW_KEY_STREAM_MONITOR, "true", PW_KEY_NODE_PASSIVE, passive ? "true" : "false",
            PW_KEY_STREAM_CAPTURE_SINK, capture_sink ? "true" : "false", PW_KEY_TARGET_OBJECT, node_name, NULL);
    } else {
        test_err[0] = '\0'; test_done_pending = 0;
        p = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback", PW_KEY_MEDIA_ROLE, "Test",
            PW_KEY_APP_NAME, "LOCachy Mixer", PW_KEY_NODE_NAME, name,
            PW_KEY_NODE_DESCRIPTION, "Speaker Test", PW_KEY_TARGET_OBJECT, node_name, NULL);
    }
    if (!(*sp = pw_stream_new(pw_core, name, p))) return -1;
    pw_stream_add_listener(*sp, hook, cbs, NULL);
    uint8_t buf[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
    struct spa_audio_info_raw info = SPA_AUDIO_INFO_RAW_INIT(
        .format = SPA_AUDIO_FORMAT_F32, .channels = is_monitor ? 1u : 2u, .rate = is_monitor ? 8000u : 48000u);
    if (is_monitor) info.position[0] = SPA_AUDIO_CHANNEL_MONO;
    else { info.position[0] = SPA_AUDIO_CHANNEL_FL; info.position[1] = SPA_AUDIO_CHANNEL_FR; }
    const struct spa_pod *params[1] = { spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info) };
    enum pw_stream_flags flags = PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_DONT_RECONNECT;
    if (pw_stream_connect(*sp, is_monitor ? PW_DIRECTION_INPUT : PW_DIRECTION_OUTPUT, PW_ID_ANY, flags, params, 1) < 0) {
        pw_stream_stop(is_monitor); return -1;
    }
    pw_loop_iterate(pw_loop, 0);
    return 0;
}

static int pw_set_prop(uint32_t node_id, int is_mute, int val)
{
    struct mixer_node *n = find_node(node_id);
    if (!n || !pw_loop || pw_disconnected) return -1;
    struct mixer_device *dev = NULL;
    struct mixer_route *route = find_node_route(n, &dev);
    int use_route = route && route->has_props && dev && dev->pw && dev->pw->proxy;
    if (!use_route && (!n->pw || !n->pw->proxy)) return -1;

    float lin = pct_to_linear(val), vols[MIXER_MAX_CH];
    int n_ch = 0;
    if (!is_mute) {
        const float *src = use_route ? route->ch_vols : n->ch_vols;
        n_ch = use_route ? route->n_channels : n->n_channels;
        if (n_ch > MIXER_MAX_CH) n_ch = MIXER_MAX_CH;
        for (int i = 0; i < n_ch; i++) vols[i] = src[i];
        if (n_ch > 0) scale_channel_vols(vols, n_ch, lin);
    }

    uint8_t buf[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
    struct spa_pod_frame f1 = {0}, f2 = {0};
    if (use_route) {
        spa_pod_builder_push_object(&b, &f1, SPA_TYPE_OBJECT_ParamRoute, SPA_PARAM_Route);
        spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_index, 0); spa_pod_builder_int(&b, route->index);
        spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_device, 0); spa_pod_builder_int(&b, route->device);
        spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_props, 0);
    }
    spa_pod_builder_push_object(&b, &f2, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props);
    if (is_mute) { spa_pod_builder_prop(&b, SPA_PROP_mute, 0); spa_pod_builder_bool(&b, val ? true : false); }
    else if (n_ch > 0) { spa_pod_builder_prop(&b, SPA_PROP_channelVolumes, 0); spa_pod_builder_array(&b, sizeof(float), SPA_TYPE_Float, (uint32_t)n_ch, vols); }
    else { spa_pod_builder_prop(&b, SPA_PROP_volume, 0); spa_pod_builder_float(&b, lin); }
    struct spa_pod *pod = spa_pod_builder_pop(&b, &f2);
    int r;
    if (use_route) {
        spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_save, 0); spa_pod_builder_bool(&b, true);
        pod = spa_pod_builder_pop(&b, &f1);
        r = pw_device_set_param((struct pw_device *)dev->pw->proxy, SPA_PARAM_Route, 0, pod);
    } else {
        r = pw_node_set_param((struct pw_node *)n->pw->proxy, SPA_PARAM_Props, 0, pod);
    }
    if (r < 0) return -1;
    pw_loop_iterate(pw_loop, 0);
    return 0;
}

static int pw_set_default(enum mixer_node_kind kind, const char *node_name)
{
    if (!pw_meta_bind || !pw_meta_bind->proxy || !node_name || !node_name[0]) return -1;
    const char *key = kind == NODE_SINK ? "default.configured.audio.sink" :
                      kind == NODE_SOURCE ? "default.configured.audio.source" : NULL;
    struct json_object *o = key ? json_object_new_object() : NULL;
    struct json_object *v = o ? json_object_new_string(node_name) : NULL;
    if (!o || !v) { json_object_put(o); json_object_put(v); return -1; }
    json_object_object_add(o, "name", v);
    int r = pw_metadata_set_property((struct pw_metadata *)pw_meta_bind->proxy, PW_ID_CORE, key,
                                     "Spa:String:JSON", json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN));
    json_object_put(o);
    if (r < 0) return -1;
    pw_loop_iterate(pw_loop, 0);
    return 0;
}

static int pw_set_route(uint32_t stream_id, const char *target)
{
    if (!pw_meta_bind || !pw_meta_bind->proxy) return -1;
    struct pw_metadata *meta = (struct pw_metadata *)pw_meta_bind->proxy;
    int r = pw_metadata_set_property(meta, stream_id, "target.object", target ? "" : NULL, target);
    pw_metadata_set_property(meta, stream_id, "target.node", NULL, NULL);
    if (r < 0) return -1;
    pw_loop_iterate(pw_loop, 0);
    return 0;
}

static int pw_set_profile(uint32_t dev_id, int32_t profile_idx)
{
    struct mixer_device *d = find_device(dev_id);
    if (!d || !d->pw || !d->pw->proxy || !pw_loop) return -1;
    uint8_t buf[256];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
    struct spa_pod_frame f;
    spa_pod_builder_push_object(&b, &f, SPA_TYPE_OBJECT_ParamProfile, SPA_PARAM_Profile);
    spa_pod_builder_prop(&b, SPA_PARAM_PROFILE_index, 0); spa_pod_builder_int(&b, profile_idx);
    spa_pod_builder_prop(&b, SPA_PARAM_PROFILE_save, 0); spa_pod_builder_bool(&b, true);
    int r = pw_device_set_param((struct pw_device *)d->pw->proxy, SPA_PARAM_Profile, 0, spa_pod_builder_pop(&b, &f));
    if (r < 0) return -1;
    pw_loop_iterate(pw_loop, 0);
    return 0;
}

static void pw_disconnect(void)
{
    pw_stream_stop(0); pw_stream_stop(1);
    for (int i = 0; i < nnodes; i++) destroy_pw_bind(&nodes[i].pw);
    for (int i = 0; i < ndevices; i++) destroy_pw_bind(&devices[i].pw);
    destroy_pw_bind(&pw_meta_bind); pw_meta_id = 0;
    if (pw_registry) { spa_hook_remove(&pw_reg_listener); pw_proxy_destroy((struct pw_proxy *)pw_registry); pw_registry = NULL; }
    if (pw_core) { spa_hook_remove(&pw_core_listener); pw_core_disconnect(pw_core); pw_core = NULL; }
    if (pw_ctx) { pw_context_destroy(pw_ctx); pw_ctx = NULL; }
    if (pw_loop) { if (pw_loop_entered) { pw_loop_leave(pw_loop); pw_loop_entered = 0; } pw_loop_destroy(pw_loop); pw_loop = NULL; }
    nnodes = ndevices = nlinks = nmeta_targets = connected = pw_disconnected = mon_is_mic_test = 0; mon_node_id = 0;
    def_audio_sink[0] = def_cfg_sink[0] = def_audio_source[0] = def_cfg_source[0] = '\0';
}

static int pw_connect(void)
{
    pw_disconnect(); conn_err[0] = '\0';
    if (!pw_inited) { pw_init(NULL, NULL); pw_inited = 1; }
    if (geteuid() == 0 && !getenv("PIPEWIRE_REMOTE") && !getenv("PIPEWIRE_RUNTIME_DIR")) {
        const char *xdg = getenv("XDG_RUNTIME_DIR");
        char sock[256];
        int has_xdg = xdg && xdg[0] && (snprintf(sock, sizeof sock, "%s/pipewire-0", xdg) > 0) && access(sock, F_OK) == 0;
        if (!has_xdg) {
            if (access("/run/user/0/pipewire-0", F_OK) == 0) setenv("XDG_RUNTIME_DIR", "/run/user/0", 1);
            else if (access("/run/pipewire/pipewire-0", F_OK) == 0) setenv("PIPEWIRE_RUNTIME_DIR", "/run/pipewire", 1);
        }
    }
    if (!(pw_loop = pw_loop_new(NULL))) { base_copy_z(conn_err, sizeof conn_err, strerror(errno)); return -1; }
    pw_loop_enter(pw_loop); pw_loop_entered = 1;
    if (!(pw_ctx = pw_context_new(pw_loop, NULL, 0))) { base_copy_z(conn_err, sizeof conn_err, strerror(errno)); pw_disconnect(); return -1; }
    if (!(pw_core = pw_context_connect(pw_ctx, NULL, 0))) {
        base_copy_z(conn_err, sizeof conn_err, errno ? strerror(errno) : _("Audio service is not running"));
        pw_disconnect(); return -1;
    }
    pw_core_add_listener(pw_core, &pw_core_listener, &pw_core_cbs, NULL);
    if (!(pw_registry = pw_core_get_registry(pw_core, PW_VERSION_REGISTRY, 0))) {
        base_copy_z(conn_err, sizeof conn_err, _("Cannot bind PipeWire registry")); pw_disconnect(); return -1;
    }
    pw_registry_add_listener(pw_registry, &pw_reg_listener, &pw_reg_cbs, NULL);
    pw_core_sync(pw_core, PW_ID_CORE, 0);
    connected = graph_dirty = 1;
    pw_loop_iterate(pw_loop, 0);
    return 0;
}

static int pw_poll_fd(void) { return pw_loop && !pw_disconnected ? pw_loop_get_fd(pw_loop) : -1; }

static void pw_iterate(void)
{
    if (!pw_loop || pw_disconnected) return;
    for (int i = 0; i < 64 && pw_loop_iterate(pw_loop, 0) > 0; i++) {}
    if (pw_disconnected) {
        char saved[160];
        base_copy_z(saved, sizeof saved, conn_err);
        pw_disconnect();
        base_copy_z(conn_err, sizeof conn_err, saved[0] ? saved : _("Audio service disconnected"));
        graph_dirty = 1;
    }
}

static const struct mixer_ops pw_ops = {
    pw_connect, pw_disconnect, pw_poll_fd, pw_iterate,
    pw_set_prop, pw_set_default, pw_set_route, pw_set_profile,
    pw_stream_start, pw_stream_stop,
};
#else
static const struct mixer_ops pw_ops;
#endif

static const struct mixer_ops *ops = &pw_ops;

/* --- State, tests, and user actions --- */

static void rebuild_tab(void)
{
    tab_count = 0;
    if (cur_tab == TAB_PROFILES) {
        for (int i = 0; i < ndevices && tab_count < MIXER_MAX_NODES; i++) tab_items[tab_count++] = i;
    } else {
        for (int i = 0; i < nnodes && tab_count < MIXER_MAX_NODES; i++)
            if (nodes[i].kind == tab_kinds[cur_tab]) tab_items[tab_count++] = i;
    }
    int matched = -1;
    for (int i = 0; tab_sel_id[cur_tab] && i < tab_count; i++) {
        uint32_t id = cur_tab == TAB_PROFILES ? devices[tab_items[i]].id : nodes[tab_items[i]].id;
        if (id == tab_sel_id[cur_tab]) { matched = i; break; }
    }
    tab_sel[cur_tab] = matched >= 0 ? matched : base_clamp(tab_sel[cur_tab], 0, tab_count > 0 ? tab_count - 1 : 0);
    tab_sel_id[cur_tab] = tab_count > 0 ?
        (cur_tab == TAB_PROFILES ? devices[tab_items[tab_sel[cur_tab]]].id : nodes[tab_items[tab_sel[cur_tab]]].id) : 0;
    if (drag_row >= tab_count) drag_row = -1;
}

static struct mixer_node *selected_node(void)
{
    return (cur_tab != TAB_PROFILES && tab_count > 0 && tab_sel[cur_tab] >= 0 && tab_sel[cur_tab] < tab_count)
           ? &nodes[tab_items[tab_sel[cur_tab]]] : NULL;
}

static void stop_tests(int sound, int mic, int show_done)
{
    if (sound) {
        int was = test_state.stage != TEST_IDLE || test_done_pending;
        if (ops->stream_stop) ops->stream_stop(0);
        test_state.stage = TEST_IDLE; test_state.frames_done = 0; test_done_pending = 0;
        if (test_err[0]) { say_notice(THEME_ERROR, _("Speaker test failed: %s"), test_err); test_err[0] = '\0'; }
        else if (was && show_done) say_notice(THEME_ACCENT_TEXT, "%s", _("Speaker test finished."));
    }
    if (mic) {
        int was = mic_test_active;
        mic_test_active = 0; mic_test_id = 0; mic_test_until_ms = 0;
        if (mon_is_mic_test) { if (ops->stream_stop) ops->stream_stop(1); mon_node_id = 0; mon_is_mic_test = 0; }
        if (was && show_done) say_notice(THEME_ACCENT_TEXT, "%s", _("Microphone check stopped."));
    }
}

static void sync_monitor(void)
{
    if (!connected || !ops->stream_start || !ops->stream_stop) {
        if (mon_node_id) { if (ops->stream_stop) ops->stream_stop(1); mon_node_id = 0; mon_is_mic_test = 0; }
        mic_test_active = 0; return;
    }
    struct mixer_node *n = selected_node();
    if (mic_test_active) {
        if (cur_tab != TAB_INPUTS || !n || n->id != mic_test_id || base_monotonic_ms() >= mic_test_until_ms) {
            stop_tests(0, 1, 1);
        } else {
            if (mon_node_id != n->id || !mon_is_mic_test) {
                if (ops->stream_start(1, n->id, n->name, 0, 0) == 0) { mon_node_id = n->id; mon_is_mic_test = 1; }
                else { mic_test_active = 0; say_notice(THEME_ERROR, _("Cannot start microphone check on %s."), n->label); }
            }
            return;
        }
    }
    if (n && n->state == STATE_RUNNING && n->name[0]) {
        if ((mon_node_id != n->id || mon_is_mic_test) &&
            ops->stream_start(1, n->id, n->name, n->kind == NODE_SINK ? 1 : 0, 1) == 0) {
            mon_node_id = n->id; mon_is_mic_test = 0;
        }
    } else if (mon_node_id) {
        ops->stream_stop(1); mon_node_id = 0; mon_is_mic_test = 0;
    }
}

static void toggle_test_action(void)
{
    if (!connected) { say_notice(THEME_ERROR, "%s", _("Audio service is not connected.")); return; }
    struct mixer_node *n = selected_node();
    if (cur_tab == TAB_OUTPUTS) {
        if (test_state.stage != TEST_IDLE) { stop_tests(1, 0, 0); say_notice(THEME_ACCENT_TEXT, "%s", _("Speaker test stopped.")); return; }
        if (!n) { say_notice(THEME_ERROR, "%s", _("No output device selected.")); return; }
        stop_tests(0, 1, 0);
        test_state = (struct mixer_test){ .stage = TEST_LEFT, .target_id = n->id, .sample_rate = 48000u };
        test_started_ms = base_monotonic_ms();
        base_copy_z(test_state.target_name, sizeof test_state.target_name, n->name);
        format_node_label(n, test_state.target_label, sizeof test_state.target_label);
        if (!ops->stream_start || ops->stream_start(0, n->id, n->name, 0, 0) < 0) {
            test_state.stage = TEST_IDLE;
            say_notice(THEME_ERROR, _("Cannot start speaker test on %s."), test_state.target_label);
        }
    } else if (cur_tab == TAB_INPUTS) {
        if (mic_test_active) { stop_tests(0, 1, 1); return; }
        if (!n) { say_notice(THEME_ERROR, "%s", _("No input device selected.")); return; }
        stop_tests(1, 0, 0);
        mic_test_active = 1; mic_test_id = n->id; mic_test_until_ms = base_monotonic_ms() + 10000;
        sync_monitor();
    } else {
        say_notice(THEME_ACCENT_TEXT, "%s", _("Switch to Outputs to test speakers or Inputs to check a microphone."));
    }
}

static void apply_node_prop(struct mixer_node *n, int set_mute, int val)
{
    if (!n) return;
    int v = set_mute ? !node_is_muted(n) : base_clamp(val, 0, MIXER_VOL_MAX);
    int r = ops->set_prop ? ops->set_prop(n->id, set_mute, v) : -1;
    if (r < 0) {
        say_notice(THEME_ERROR, set_mute ? _("Could not change mute for %s.") : _("Could not change volume for %s."), n->label);
        return;
    }
    struct mixer_route *rt = find_node_route(n, NULL);
    int use_r = rt && rt->has_props;
    if (set_mute) {
        if (use_r) rt->muted = v; else { n->muted = v; n->has_props = 1; }
    } else {
        float lin = pct_to_linear(v), *ch = use_r ? rt->ch_vols : n->ch_vols;
        int nc = use_r ? rt->n_channels : n->n_channels;
        if (nc > 0) scale_channel_vols(ch, nc, lin);
        else if (use_r) rt->volume = lin;
        else { n->volume = lin; n->has_props = 1; }
    }
}

static void set_selected_default(void)
{
    struct mixer_node *n = selected_node();
    if (!n || (n->kind != NODE_SINK && n->kind != NODE_SOURCE)) return;
    if (!ops->set_default || ops->set_default(n->kind, n->name) < 0) {
        say_notice(THEME_ERROR, _("Could not set default %s."), n->kind == NODE_SINK ? _("output") : _("input"));
        return;
    }
    char lbl[192];
    format_node_label(n, lbl, sizeof lbl);
    say_notice(THEME_ACCENT_TEXT, n->kind == NODE_SINK ? _("Default output set to %s.") : _("Default input set to %s."), lbl);
}

static void pick_route(struct ui_app *app)
{
    struct mixer_node *s = selected_node();
    if (!s || (s->kind != NODE_PLAYBACK && s->kind != NODE_RECORDING)) return;
    enum mixer_node_kind want = s->kind == NODE_PLAYBACK ? NODE_SINK : NODE_SOURCE;
    const struct mixer_node *cur = resolve_stream_target(s, NULL, 0);
    const char *ov = find_meta_target(s->id);
    const char *items[MIXER_MAX_NODES + 2];
    char labels[MIXER_MAX_NODES + 1][224];
    int target_idx[MIXER_MAX_NODES], n = 0;
    snprintf(labels[0], sizeof labels[0], "%s%s", _("Default (automatic)"), !ov[0] ? _(" (current)") : "");
    items[n++] = labels[0];
    for (int i = 0; i < nnodes && n < MIXER_MAX_NODES + 1; i++)
        if (nodes[i].kind == want) {
            char nl[192];
            format_node_label(&nodes[i], nl, sizeof nl);
            int is_cur = ov[0] && cur && cur->id == nodes[i].id;
            snprintf(labels[n], sizeof labels[n], "%s%s", nl, is_cur ? _(" (current)") : "");
            target_idx[n - 1] = i; items[n] = labels[n]; n++;
        }
    items[n] = NULL;
    int ch = ui_menu(app->layout.body.col + 4, app->layout.body.row + tab_sel[cur_tab] - app->list_top, items);
    if (ch == UI_MENU_QUIT) { quit_asked = 1; return; }
    if (ch < 0) return;
    const char *target = ch == 0 ? NULL : nodes[target_idx[ch - 1]].name;
    if (!ops->set_route || ops->set_route(s->id, target) < 0) say_notice(THEME_ERROR, _("Could not route %s."), s->label);
    else { set_meta_target(s->id, target); say_notice(THEME_ACCENT_TEXT, _("Routed %s to %s."), s->label, labels[ch]); }
}

static void change_profile(struct ui_app *app, int dir)
{
    if (cur_tab != TAB_PROFILES || tab_count <= 0 || tab_sel[cur_tab] < 0 || tab_sel[cur_tab] >= tab_count) return;
    struct mixer_device *d = &devices[tab_items[tab_sel[cur_tab]]];
    if (d->nprofiles <= 0) { if (!dir) say_notice(THEME_ACCENT_TEXT, "%s", _("No profiles reported for this device.")); return; }
    int ch = -1;
    if (dir == 0) {
        const char *items[MIXER_MAX_PROFILES + 1];
        char labels[MIXER_MAX_PROFILES][208];
        for (int i = 0; i < d->nprofiles; i++) {
            const struct mixer_profile *p = &d->profiles[i];
            snprintf(labels[i], sizeof labels[i], "%s%s%s", p->desc,
                     p->index == d->active_profile ? _(" (current)") : "", p->available == 1 ? _(" [unavailable]") : "");
            items[i] = labels[i];
        }
        items[d->nprofiles] = NULL;
        ch = ui_menu(app->layout.body.col + 4, app->layout.body.row + tab_sel[cur_tab] - app->list_top, items);
        if (ch == UI_MENU_QUIT) { quit_asked = 1; return; }
    } else if (d->nprofiles > 1) {
        int cur = -1, any = 0;
        for (int i = 0; i < d->nprofiles; i++) {
            if (d->profiles[i].index == d->active_profile) cur = i;
            if (d->profiles[i].available != 1) any = 1;
        }
        int next = cur < 0 ? 0 : cur;
        for (int s = 0; s < d->nprofiles; s++) {
            next = (next + (dir < 0 ? d->nprofiles - 1 : 1)) % d->nprofiles;
            if (!any || d->profiles[next].available != 1) break;
        }
        if (next != cur) ch = next;
    }
    if (ch < 0 || ch >= d->nprofiles) return;
    const struct mixer_profile *p = &d->profiles[ch];
    if (!ops->set_profile || ops->set_profile(d->id, p->index) < 0) say_notice(THEME_ERROR, _("Could not set profile on %s."), d->label);
    else { d->active_profile = p->index; say_notice(THEME_ACCENT_TEXT, _("Profile for %s set to %s."), d->label, p->desc); }
}

static void do_reconnect(void)
{
    stop_tests(1, 1, 0);
    if (ops->connect && ops->connect() == 0) {
        if (ops->iterate) ops->iterate();
        say_notice(THEME_ACCENT_TEXT, "%s", _("Connected to audio service."));
    } else {
        say_notice(THEME_ERROR, _("Audio service unavailable: %s"), conn_err[0] ? conn_err : _("not running"));
    }
}

/* --- Layout & rendering --- */

static struct mixer_cols calc_cols(enum mixer_tab t, int total_cols)
{
    struct mixer_cols c = {0};
    if (t == TAB_PROFILES) {
        int cw = total_cols >= 56 ? 15 : 0, avail = total_cols - 4 - (cw ? cw + 1 : 0);
        c.name_x = 3; c.name_w = base_clamp((avail > 12 ? avail : 12) * 42 / 100, 12, 36);
        c.target_x = c.name_x + c.name_w + 2;
        c.target_w = total_cols - c.target_x - (cw ? cw + 1 : 1);
        if (c.target_w < 8) c.target_w = 8;
        c.stat_x = total_cols - cw - 1; c.stat_w = cw;
        return c;
    }
    int sw = total_cols >= 48 ? 6 : 0, bw = total_cols >= 54 ? base_clamp((total_cols - 38) / 3, 10, 24) : 0;
    int vw = 7, right = vw + (bw ? bw + 2 : 0) + (sw ? sw + 2 : 0) + 1;
    if (t == TAB_OUTPUTS || t == TAB_INPUTS) {
        int dl = ui_cells(_("[DEFAULT]"));
        c.badge_x = 3; c.badge_w = dl > 9 ? dl : 9;
        c.name_x = c.badge_x + c.badge_w + 1;
        c.name_w = total_cols - c.name_x - right - 1;
    } else {
        int left = total_cols - 4 - right;
        if (left < 14) left = 14;
        c.name_x = 3;
        c.target_w = left >= 26 ? base_clamp(left * 42 / 100, 12, 34) : 0;
        c.name_w = left - (c.target_w ? c.target_w + 2 : 0);
        c.target_x = c.name_x + c.name_w + 2;
    }
    if (c.name_w < 8) c.name_w = 8;
    int rx = total_cols - right;
    c.vol_x = rx; c.vol_w = vw;
    if (bw) { c.bar_x = rx + vw + 1; c.bar_w = bw; }
    if (sw) { c.stat_x = bw ? c.bar_x + bw + 2 : rx + vw + 1; c.stat_w = sw; }
    return c;
}

static const char *tab_label_cb(int i, char *buf, size_t size, void *arg)
{
    (void)buf; (void)size; (void)arg;
    static const char *const names[NTABS] = { N_("Outputs"), N_("Inputs"), N_("Playback"), N_("Recording"), N_("Profiles") };
    return i >= 0 && i < NTABS ? _(names[i]) : "";
}

static void draw_header_cb(struct ui_rect area, void *arg)
{
    (void)arg;
    char line[384], fit[384];
    screen_fill(area.col, area.row, area.cols, 1, BAR_BG);
    if (!connected) {
        if (conn_err[0]) snprintf(line, sizeof line, _(" Audio service unavailable (%s) — press r to reconnect"), conn_err);
        else snprintf(line, sizeof line, "%s", _(" Audio service unavailable — press r to reconnect"));
        ui_fit(fit, sizeof fit, line, area.cols, 0);
        screen_text(area.col, area.row, fit, ERROR, BAR_BG);
    } else {
        const struct mixer_node *ds = find_node_by_ref(effective_default_name(NODE_SINK), NODE_SINK);
        const struct mixer_node *di = find_node_by_ref(effective_default_name(NODE_SOURCE), NODE_SOURCE);
        char slbl[160], ilbl[160], svol[24] = "", ivol[24] = "";
        if (ds) {
            format_node_label(ds, slbl, sizeof slbl);
            if (node_is_muted(ds)) snprintf(svol, sizeof svol, " %s", _("[MUTE]"));
            else snprintf(svol, sizeof svol, " [%d%%]", node_volume_pct(ds));
        } else base_copy_z(slbl, sizeof slbl, _("none"));
        if (di) {
            format_node_label(di, ilbl, sizeof ilbl);
            if (node_is_muted(di)) snprintf(ivol, sizeof ivol, " %s", _("[MUTE]"));
            else snprintf(ivol, sizeof ivol, " [%d%%]", node_volume_pct(di));
        } else base_copy_z(ilbl, sizeof ilbl, _("none"));
        snprintf(line, sizeof line, _(" Default out: %s%s   Default in: %s%s"), slbl, svol, ilbl, ivol);
        ui_fit(fit, sizeof fit, line, area.cols, 0);
        screen_text(area.col, area.row, fit, ACCENT_TEXT, BAR_BG);
    }
    if (area.rows > 1) {
        int r1 = area.row + 1;
        screen_fill(area.col, r1, area.cols, 1, BG);
        struct mixer_cols c = calc_cols(cur_tab, area.cols);
        static const char *const hdrs[NTABS] = { N_("Output Device"), N_("Input Device"), N_("Playback Stream"), N_("Recording Stream"), N_("Device") };
        ui_fit(fit, sizeof fit, _(hdrs[cur_tab]), c.name_w, 0);
        screen_text(area.col + c.name_x, r1, fit, DIM, BG);
        if (c.target_w) {
            ui_fit(fit, sizeof fit, cur_tab == TAB_PROFILES ? _("Active Profile") : cur_tab == TAB_PLAYBACK ? _("Output") : _("Input"), c.target_w, 0);
            screen_text(area.col + c.target_x, r1, fit, DIM, BG);
        }
        if (cur_tab != TAB_PROFILES) screen_text(area.col + c.vol_x, r1, _("Volume"), DIM, BG);
        if (c.stat_w) screen_text(area.col + c.stat_x, r1, cur_tab == TAB_PROFILES ? _("Profiles") : _("Level"), DIM, BG);
    }
    if (tab_count == 0 && mixer_app.layout.body.rows > 0) {
        static const char *const empties[NTABS] = {
            N_("No output devices found."), N_("No input devices found."),
            N_("No active playback streams."), N_("No active recording streams."), N_("No audio devices found."),
        };
        ui_fit(fit, sizeof fit, !connected ? _("Audio service is not connected. Press r to reconnect.") : _(empties[cur_tab]),
               area.cols > 4 ? area.cols - 4 : 1, 0);
        screen_text(area.col + 2, mixer_app.layout.body.row + (mixer_app.layout.body.rows > 1 ? 1 : 0), fit, connected ? DIM : ERROR, BG);
    }
}

static void draw_row_cb(int i, struct ui_rect area, int selected, int focused, void *arg)
{
    (void)focused; (void)arg;
    if (i < 0 || i >= tab_count) return;
    uint32_t row_bg = selected ? SEL_BG : BG;
    screen_fill(area.col, area.row, area.cols, 1, row_bg);
    if (selected) screen_text(area.col + 1, area.row, "\xe2\x96\xb8", ACCENT_TEXT, row_bg);
    struct mixer_cols c = calc_cols(cur_tab, area.cols);
    char txt[256], fit[256];

    if (cur_tab == TAB_PROFILES) {
        const struct mixer_device *d = &devices[tab_items[i]];
        ui_fit(fit, sizeof fit, d->label, c.name_w, 0);
        screen_text(area.col + c.name_x, area.row, fit, FG, row_bg);
        const char *pdesc = _("Off / unknown");
        for (int k = 0; k < d->nprofiles; k++) if (d->profiles[k].index == d->active_profile) { pdesc = d->profiles[k].desc; break; }
        snprintf(txt, sizeof txt, "[%s]", pdesc);
        ui_fit(fit, sizeof fit, txt, c.target_w, 0);
        screen_text(area.col + c.target_x, area.row, fit, ACCENT_TEXT, row_bg);
        if (c.stat_w) {
            snprintf(txt, sizeof txt, _("(%d profiles)"), d->nprofiles);
            ui_fit(fit, sizeof fit, txt, c.stat_w, 0);
            screen_text(area.col + c.stat_x, area.row, fit, DIM, row_bg);
        }
        return;
    }

    const struct mixer_node *n = &nodes[tab_items[i]];
    int vis_row = i - mixer_app.list_top;
    if (c.badge_w) {
        const char *def = effective_default_name(n->kind);
        if (def[0] && strcmp(n->name, def) == 0) {
            ui_fit(fit, sizeof fit, _("[DEFAULT]"), c.badge_w, 0);
            screen_text(area.col + c.badge_x, area.row, fit, ON_ACCENT, ACCENT);
        }
    }
    format_node_label(n, txt, sizeof txt);
    ui_fit(fit, sizeof fit, txt, c.name_w, 0);
    screen_text(area.col + c.name_x, area.row, fit, FG, row_bg);

    if (c.target_w) {
        char tgt[192] = "";
        const struct mixer_node *peer = resolve_stream_target(n, tgt, sizeof tgt);
        if (peer) format_node_label(peer, tgt, sizeof tgt);
        snprintf(txt, sizeof txt, "\xe2\x86\x92 %s", tgt[0] ? tgt : _("Default"));
        ui_fit(fit, sizeof fit, txt, c.target_w, 0);
        screen_text(area.col + c.target_x, area.row, fit, DIM, row_bg);
    }

    int muted = node_is_muted(n), pct = node_volume_pct(n);
    if (muted) base_copy_z(txt, sizeof txt, _("[MUTE]")); else snprintf(txt, sizeof txt, "[%3d%%]", pct);
    ui_fit(fit, sizeof fit, txt, c.vol_w, 0);
    screen_text(area.col + c.vol_x, area.row, fit, muted ? ERROR : (pct > 100 ? WARN : FG), row_bg);
    ui_hit(area.col + c.vol_x, area.row, c.vol_w, 1, HIT_MUTE + vis_row);

    if (c.bar_w > 0) {
        int filled = base_clamp((pct * c.bar_w + MIXER_VOL_MAX / 2) / MIXER_VOL_MAX, 0, c.bar_w);
        int notch = c.bar_w >= 12 ? (100 * c.bar_w) / MIXER_VOL_MAX : -1;
        for (int k = 0; k < c.bar_w; k++) {
            const char *g = k == notch ? "\xe2\x94\x82" : k < filled ? "\xe2\x94\x81" : "\xe2\x94\x80";
            uint32_t fg = muted ? DIM : k == notch ? (k < filled ? WARN : DIM) :
                          k < filled ? (notch > 0 && k >= notch ? WARN : ACCENT_TEXT) : DIM;
            screen_text(area.col + c.bar_x + k, area.row, g, fg, row_bg);
        }
        ui_hit(area.col + c.bar_x, area.row, c.bar_w, 1, HIT_BAR + vis_row);
    }

    if (c.stat_w > 0) {
        float pk = (test_state.stage != TEST_IDLE && test_state.target_id == n->id)
                   ? (test_state.stage == TEST_GAP ? 0.05f : 0.72f) : n->peak;
        if (pk > 0.01f) {
            static const char *const bars[5] = { "\xe2\x96\x82", "\xe2\x96\x83", "\xe2\x96\x85", "\xe2\x96\x86", "\xe2\x96\x88" };
            int cells = c.stat_w > 5 ? 5 : c.stat_w, lit = base_clamp((int)lround((double)pk * (double)cells), 1, cells);
            for (int k = 0; k < cells; k++)
                screen_text(area.col + c.stat_x + k, area.row, k < lit ? bars[k] : "\xc2\xb7",
                            k >= lit ? DIM : k >= 4 ? ERROR : k >= 3 ? WARN : OK, row_bg);
        } else if (n->state != STATE_SUSPENDED) {
            ui_fit(fit, sizeof fit, n->state == STATE_RUNNING ? _("Active") : _("Idle"), c.stat_w, 0);
            screen_text(area.col + c.stat_x, area.row, fit, n->state == STATE_RUNNING ? OK : DIM, row_bg);
        }
    }
}

static void sync_app(struct ui_app *app)
{
    if (app->tab_sel == (int)cur_tab && app->list_top >= 0) tab_top[cur_tab] = app->list_top;
    rebuild_tab();
    sync_monitor();

    if (test_state.stage != TEST_IDLE) {
        const struct mixer_node *n = find_node(test_state.target_id);
        int muted = n ? node_is_muted(n) : 0, pct = n ? node_volume_pct(n) : 100;
        const char *warn = muted ? _(" (muted — press m)") : pct == 0 ? _(" (0% — press Right)") : "";
        if (test_state.stage == TEST_LEFT)
            say_notice(THEME_ACCENT_TEXT, _("Testing Left channel on %s  [L \xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88] [R \xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7]%s"),
                       test_state.target_label, warn);
        else if (test_state.stage == TEST_RIGHT)
            say_notice(THEME_ACCENT_TEXT, _("Testing Right channel on %s  [L \xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7] [R \xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88]%s"),
                       test_state.target_label, warn);
        else
            say_notice(THEME_ACCENT_TEXT, _("Testing speakers on %s  [L \xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7] [R \xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7\xc2\xb7]%s"),
                       test_state.target_label, warn);
    } else if (mic_test_active) {
        const struct mixer_node *n = find_node(mic_test_id);
        int lit = base_clamp((int)lround((double)(n ? n->peak : 0.0f) * 10.0), 0, 10);
        char meter[48]; size_t pos = 0;
        for (int i = 0; i < 10 && pos + 4 < sizeof meter; i++) {
            const char *g = i < lit ? "\xe2\x96\x88" : "\xc2\xb7";
            size_t gl = strlen(g); memcpy(meter + pos, g, gl); pos += gl;
        }
        meter[pos] = '\0';
        say_notice(THEME_SUCCESS, _("Listening to %s  [%s]  (press t or Esc to stop)"), n ? n->label : _("microphone"), meter);
    }

    app->tab_sel = (int)cur_tab; app->list_count = tab_count;
    app->list_sel = tab_sel[cur_tab]; app->list_top = tab_top[cur_tab];
    app->notice = notice; app->notice_role = notice_role;
    int fd = ops->poll_fd ? ops->poll_fd() : -1;
    if (fd >= 0) { pw_pfd = (struct pollfd){ .fd = fd, .events = POLLIN }; app->extra_fds = &pw_pfd; app->nextra_fds = 1; }
    else { app->extra_fds = NULL; app->nextra_fds = 0; }
    int any_peak = 0;
    for (int i = 0; i < nnodes; i++) if (nodes[i].peak > 0.0f) { any_peak = 1; break; }
    app->timeout_ms = (test_state.stage != TEST_IDLE || mic_test_active || any_peak) ? 50 : -1;

    static struct ui_app_button btns[6];
    int nb = 0;
    if (!connected) {
        btns[nb++] = (struct ui_app_button){ BTN_RECONNECT, _("r: reconnect"), 1 };
    } else if (cur_tab == TAB_OUTPUTS || cur_tab == TAB_INPUTS) {
        btns[nb++] = (struct ui_app_button){ BTN_DEFAULT, _("Enter: default"), 1 };
        btns[nb++] = (struct ui_app_button){ BTN_MUTE, _("m: mute"), 1 };
        btns[nb++] = (struct ui_app_button){ BTN_TEST, cur_tab == TAB_OUTPUTS
            ? (test_state.stage != TEST_IDLE ? _("t: stop test") : _("t: test L/R"))
            : (mic_test_active ? _("t: stop check") : _("t: mic check")), 1 };
    } else if (cur_tab == TAB_PLAYBACK || cur_tab == TAB_RECORDING) {
        btns[nb++] = (struct ui_app_button){ BTN_ROUTE, _("Enter: route"), 1 };
        btns[nb++] = (struct ui_app_button){ BTN_MUTE, _("m: mute"), 1 };
    } else {
        btns[nb++] = (struct ui_app_button){ BTN_PROFILE, _("Enter: profile"), 1 };
    }
    btns[nb++] = (struct ui_app_button){ BTN_HELP, _("F1: help"), 1 };
    app->buttons = btns; app->nbuttons = nb;
    app->footer = cur_tab == TAB_PROFILES ? _("Tab: section  Left/Right: profile  Ctrl+Q: quit")
                                          : _("Tab: section  Left/Right: volume  Ctrl+Q: quit");
}

/* --- Event handlers --- */

static void help_cb(void *arg) { (void)arg; if (ui_help(_("Mixer keys"), mixer_keys) == ACT_QUIT) quit_asked = 1; }

static int mixer_quit(void *arg)
{
    (void)arg;
    stop_tests(1, 1, 0);
    if (ops->stream_stop) ops->stream_stop(1);
    mon_node_id = 0;
    return 1;
}

static void switch_tab(enum mixer_tab next)
{
    if (next == cur_tab) return;
    tab_top[cur_tab] = mixer_app.list_top;
    stop_tests(1, 1, 0);
    drag_row = -1;
    cur_tab = next;
}

static void set_bar_volume(struct ui_app *app, int row, int col)
{
    if (cur_tab == TAB_PROFILES || row < 0 || row >= tab_count) return;
    struct mixer_cols c = calc_cols(cur_tab, app->layout.body.cols);
    if (c.bar_w <= 1) return;
    int rel = base_clamp(col - (app->layout.body.col + c.bar_x), 0, c.bar_w - 1);
    apply_node_prop(&nodes[tab_items[row]], 0, (rel * MIXER_VOL_MAX + (c.bar_w - 1) / 2) / (c.bar_w - 1));
}

static int mixer_on_input(struct ui_app *app, const struct ui_input *in, void *arg)
{
    (void)arg;
    if (in->key != K_POINTER || !in->pointer.event) return UI_APP_PASS;
    const struct pointer_event *e = in->pointer.event;
    enum ui_pointer_kind pk = in->pointer_kind;
    if (pk == UI_POINTER_CANCEL || pk == UI_POINTER_RELEASE) {
        if (drag_row >= 0) { drag_row = -1; return UI_APP_REDRAW; }
        return UI_APP_PASS;
    }
    if (pk == UI_POINTER_MOTION && drag_row >= 0) {
        if (!(e->buttons & 1)) { drag_row = -1; return UI_APP_PASS; }
        set_bar_volume(app, drag_row, e->col);
        sync_app(app);
        return UI_APP_REDRAW;
    }
    if ((pk == UI_POINTER_CLICK || pk == UI_POINTER_DOUBLE || pk == UI_POINTER_PRESS) && e->button == BTN_LEFT && cur_tab != TAB_PROFILES) {
        int hit = in->pointer.hit, is_bar = hit >= HIT_BAR && hit < HIT_BAR + 256, is_mute = hit >= HIT_MUTE && hit < HIT_MUTE + 256;
        if (is_bar || is_mute) {
            int idx = app->list_top + (hit - (is_bar ? HIT_BAR : HIT_MUTE));
            if (idx >= 0 && idx < tab_count) {
                tab_sel[cur_tab] = app->list_sel = idx;
                tab_sel_id[cur_tab] = nodes[tab_items[idx]].id;
                if (is_bar) { drag_row = idx; set_bar_volume(app, idx, e->col); }
                else apply_node_prop(&nodes[tab_items[idx]], 1, 0);
                sync_app(app); return UI_APP_REDRAW;
            }
        }
    }
    return UI_APP_PASS;
}

static int mixer_on_event(struct ui_app *app, enum ui_app_event ev, int index, int key, int mods,
                          const struct ui_pointer *ptr, void *arg)
{
    (void)ptr; (void)arg;
    tab_sel[cur_tab] = app->list_sel; tab_top[cur_tab] = app->list_top;
    if (tab_sel[cur_tab] >= 0 && tab_sel[cur_tab] < tab_count) {
        int idx = tab_items[tab_sel[cur_tab]];
        tab_sel_id[cur_tab] = cur_tab == TAB_PROFILES ? devices[idx].id : nodes[idx].id;
    }
    switch (ev) {
    case UI_APP_EV_SHOWN: if (ops->iterate) ops->iterate(); sync_app(app); return UI_APP_REDRAW;
    case UI_APP_EV_TAB: if (index >= 0 && index < NTABS) switch_tab((enum mixer_tab)index); sync_app(app); return UI_APP_REDRAW;
    case UI_APP_EV_SELECT:
        tab_sel[cur_tab] = index;
        if (index >= 0 && index < tab_count) {
            int idx = tab_items[index];
            tab_sel_id[cur_tab] = cur_tab == TAB_PROFILES ? devices[idx].id : nodes[idx].id;
        }
        sync_app(app); return UI_APP_REDRAW;
    case UI_APP_EV_ACTIVATE:
        if (cur_tab == TAB_OUTPUTS || cur_tab == TAB_INPUTS) set_selected_default();
        else if (cur_tab == TAB_PLAYBACK || cur_tab == TAB_RECORDING) pick_route(app);
        else change_profile(app, 0);
        if (quit_asked) return UI_APP_QUIT;
        sync_app(app); return UI_APP_REDRAW;
    case UI_APP_EV_BUTTON:
        if (index == BTN_DEFAULT) set_selected_default();
        else if (index == BTN_MUTE) apply_node_prop(selected_node(), 1, 0);
        else if (index == BTN_TEST) toggle_test_action();
        else if (index == BTN_ROUTE) pick_route(app);
        else if (index == BTN_PROFILE) change_profile(app, 0);
        else if (index == BTN_RECONNECT) do_reconnect();
        else if (index == BTN_HELP) help_cb(NULL);
        if (quit_asked) return UI_APP_QUIT;
        sync_app(app); return UI_APP_REDRAW;
    case UI_APP_EV_CANCEL:
        if (test_state.stage != TEST_IDLE || mic_test_active) {
            stop_tests(1, 1, 0); say_notice(THEME_ACCENT_TEXT, "%s", _("Stopped."));
            sync_app(app); return UI_APP_REDRAW;
        }
        return UI_APP_CONT;
    case UI_APP_EV_KEY: {
        int act = key_list_action(key, mods), step = (mods & KEYS_SHIFT) ? 1 : 5;
        if (act == ACT_HELP) { help_cb(NULL); return quit_asked ? UI_APP_QUIT : UI_APP_REDRAW; }
        if (act == ACT_NEXT_TAB || act == ACT_NEXT_FIELD || act == ACT_PREV_TAB || act == ACT_PREV_FIELD)
            switch_tab((enum mixer_tab)((cur_tab + ((act == ACT_NEXT_TAB || act == ACT_NEXT_FIELD) ? 1 : NTABS - 1)) % NTABS));
        else if (act == ACT_RELOAD) do_reconnect();
        else if (mods & (KEYS_ALT | KEYS_META | KEYS_CTRL)) return UI_APP_CONT;
        else if (key >= '1' && key <= '5') switch_tab((enum mixer_tab)(key - '1'));
        else if (key == 'r') do_reconnect();
        else if (key == 't') toggle_test_action();
        else if (key == K_LEFT || key == '-' || key == '_') {
            if (cur_tab == TAB_PROFILES) change_profile(app, -1);
            else { struct mixer_node *n = selected_node(); if (n) apply_node_prop(n, 0, node_volume_pct(n) - step); }
        } else if (key == K_RIGHT || key == '+' || key == '=') {
            if (cur_tab == TAB_PROFILES) change_profile(app, 1);
            else { struct mixer_node *n = selected_node(); if (n) apply_node_prop(n, 0, node_volume_pct(n) + step); }
        } else if (key == 'm' || key == ' ') {
            if (cur_tab != TAB_PROFILES) apply_node_prop(selected_node(), 1, 0);
        } else return UI_APP_CONT;
        sync_app(app); return UI_APP_REDRAW;
    }
    default: return UI_APP_CONT;
    }
}

static int mixer_on_wake(struct ui_app *app, enum ui_wake_reason why, const struct pollfd *fds, size_t nfds, void *arg)
{
    (void)fds; (void)nfds; (void)arg;
    if (why == UI_WAKE_FD && ops->iterate) ops->iterate();
    if (graph_dirty) { graph_dirty = 0; sync_app(app); return UI_APP_REDRAW; }
    return UI_APP_CONT;
}

static int mixer_on_tick(struct ui_app *app, void *arg)
{
    (void)arg;
    if (quit_asked) return UI_APP_QUIT;
    int dirty = graph_dirty; graph_dirty = 0;
    if (test_done_pending) { stop_tests(1, 0, 1); dirty = 1; }
    int64_t now = base_monotonic_ms(), dt = last_tick_ms ? now - last_tick_ms : 0;
    if (dt < 0) dt = 0;
    last_tick_ms = now;
    if (test_state.stage != TEST_IDLE && test_state.frames_done == 0 && test_started_ms > 0 && now - test_started_ms >= 3000) {
        snprintf(test_err, sizeof test_err, "%s", _("output stream did not connect in time"));
        stop_tests(1, 0, 1);
        dirty = 1;
    }
    if (mic_test_active && now >= mic_test_until_ms) { stop_tests(0, 1, 1); dirty = 1; }
    if (mon_node_id && mon_peak > 0.0f) {
        struct mixer_node *mn = find_node(mon_node_id);
        if (mn && mon_peak > mn->peak) { mn->peak = mon_peak; dirty = 1; }
        mon_peak = 0.0f;
    }
    float decay = (float)dt * 0.0018f;
    for (int i = 0; i < nnodes; i++)
        if (nodes[i].peak > 0.0f && decay > 0.0f) {
            nodes[i].peak -= decay;
            if (nodes[i].peak < 0.005f) nodes[i].peak = 0.0f;
            dirty = 1;
        }
    if (test_state.stage != TEST_IDLE || mic_test_active) dirty = 1;
    sync_app(app);
    if (dirty) app->dirty = 1;
    return UI_APP_CONT;
}

int main(int argc, char **argv)
{
    tty_backend_maybe_sudo(argc, argv);
    quit_asked = 0; last_tick_ms = base_monotonic_ms();
    screen_open(BASE_FONT); keys_open();
    if (ops->connect && ops->connect() < 0)
        say_notice(THEME_ERROR, _("Audio service unavailable: %s"), conn_err[0] ? conn_err : _("not running"));
    mixer_app = (struct ui_app){
        .bar_title = _("mixer"), .tab_count = NTABS, .tab_label = tab_label_cb,
        .header_rows = 2, .draw_header = draw_header_cb, .draw_row = draw_row_cb,
        .wheel_moves_sel = 1, .focus = UI_FOCUS_LIST, .timeout_ms = -1,
        .on_tick = mixer_on_tick, .on_wake = mixer_on_wake, .on_input = mixer_on_input,
        .on_event = mixer_on_event, .on_help = help_cb, .on_quit = mixer_quit,
    };
    sync_app(&mixer_app);
    ui_app_run(&mixer_app);
    stop_tests(1, 1, 0);
    if (ops->disconnect) ops->disconnect();
#ifndef MIXER_NO_PW
    if (pw_inited) { pw_deinit(); pw_inited = 0; }
#endif
    return 0;
}
