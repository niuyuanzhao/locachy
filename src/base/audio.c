/*
 * Shared PipeWire audio graph, cubic volume/mute, stream routing, device
 * profiles, L->R speaker test synthesis, peak metering, and desktop event
 * sounds (base/audio.c). All connection and graph state lives per struct
 * audio_state instance so multiple callers in one process (e.g. mixer and
 * Control Center) do not share mutable state. Compiles with or without
 * CONFIG_PIPEWIRE / CONFIG_JSONC / CONFIG_CANBERRA.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "audio.h"
#include "base.h"
#include "file-io.h"

#ifdef CONFIG_PIPEWIRE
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
#ifdef CONFIG_JSONC
#include <json-c/json.h>
#include "json-helpers.h"
#endif
#endif
#ifdef CONFIG_CANBERRA
#include <canberra.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* --- Pure math, synthesis & graph lookup helpers --- */

int audio_linear_to_pct(float linear)
{
    return linear <= 0.0f ? 0 : base_clamp((int)lround(cbrt((double)linear) * 100.0), 0, AUDIO_VOL_MAX);
}

float audio_pct_to_linear(int pct)
{
    double v = (double)base_clamp(pct, 0, AUDIO_VOL_MAX) / 100.0;
    return (float)(v * v * v);
}

void audio_scale_channels(float *ch, int nc, float target_lin)
{
    if (!ch || nc <= 0) return;
    float mx = 0.0f;
    for (int i = 0; i < nc; i++) if (ch[i] > mx) mx = ch[i];
    for (int i = 0; i < nc; i++) ch[i] = mx > 1e-6f ? ch[i] * (target_lin / mx) : target_lin;
}

int audio_test_fill_frames(struct audio_test *t, float *out, uint32_t nframes)
{
    if (!t || !out || nframes == 0) return (t && t->stage != AUDIO_TEST_IDLE) ? 1 : 0;
    uint32_t sr = t->sample_rate ? t->sample_rate : 48000u;
    uint64_t dur = (uint64_t)llround(0.55 * (double)sr), gap = (uint64_t)llround(0.15 * (double)sr);
    uint64_t fade = (uint64_t)llround(0.015 * (double)sr), t_right = dur + gap, t_end = t_right + dur;
    for (uint32_t i = 0; i < nframes; i++) {
        uint64_t pos = t->frames_done;
        if (t->stage == AUDIO_TEST_IDLE || pos >= t_end) {
            out[2 * i] = out[2 * i + 1] = 0.0f;
            t->stage = AUDIO_TEST_IDLE;
            continue;
        }
        enum audio_test_stage st = pos < dur ? AUDIO_TEST_LEFT : pos < t_right ? AUDIO_TEST_GAP : AUDIO_TEST_RIGHT;
        if (st != t->stage) { t->stage = st; t->phase = 0.0; }
        if (st == AUDIO_TEST_GAP) {
            out[2 * i] = out[2 * i + 1] = 0.0f;
        } else {
            uint64_t loc = st == AUDIO_TEST_LEFT ? pos : pos - t_right;
            double env = 1.0;
            if (fade > 0 && loc < fade) env = 0.5 * (1.0 - cos(M_PI * (double)loc / (double)fade));
            else if (fade > 0 && dur > fade && loc >= dur - fade)
                env = 0.5 * (1.0 - cos(M_PI * (double)(dur - 1 - loc) / (double)fade));
            float s = (float)(0.22 * env * sin(t->phase));
            out[2 * i] = st == AUDIO_TEST_LEFT ? s : 0.0f;
            out[2 * i + 1] = st == AUDIO_TEST_RIGHT ? s : 0.0f;
            t->phase += 2.0 * M_PI * (st == AUDIO_TEST_LEFT ? 440.0 : 554.37) / (double)sr;
            if (t->phase >= 2.0 * M_PI) t->phase -= 2.0 * M_PI;
        }
        t->frames_done++;
    }
    if (t->frames_done >= t_end) { t->stage = AUDIO_TEST_IDLE; return 0; }
    return 1;
}

struct audio_node *audio_find_node(struct audio_state *st, uint32_t id)
{
    if (!st) return NULL;
    for (int i = 0; i < st->nnodes; i++) if (st->nodes[i].id == id) return &st->nodes[i];
    return NULL;
}

struct audio_device *audio_find_device(struct audio_state *st, uint32_t id)
{
    if (!st) return NULL;
    for (int i = 0; i < st->ndevices; i++) if (st->devices[i].id == id) return &st->devices[i];
    return NULL;
}

struct audio_route *audio_find_route(struct audio_state *st, const struct audio_node *n, struct audio_device **dev_out)
{
    if (dev_out) *dev_out = NULL;
    if (!st || !n || !n->device_id || n->card_profile_device < 0 ||
        (n->kind != AUDIO_NODE_SINK && n->kind != AUDIO_NODE_SOURCE))
        return NULL;
    struct audio_device *d = audio_find_device(st, n->device_id);
    if (!d) return NULL;
    int want = n->kind == AUDIO_NODE_SINK ? AUDIO_DIR_OUTPUT : AUDIO_DIR_INPUT;
    for (int i = 0; i < d->nroutes; i++)
        if (d->routes[i].device == n->card_profile_device && d->routes[i].direction == want) {
            if (dev_out) *dev_out = d;
            return &d->routes[i];
        }
    return NULL;
}

int audio_node_volume_pct(struct audio_state *st, const struct audio_node *n)
{
    if (!n) return 0;
    const struct audio_route *r = audio_find_route(st, n, NULL);
    const float *ch = (r && r->has_props) ? r->ch_vols : n->ch_vols;
    int nc = (r && r->has_props) ? r->n_channels : n->n_channels;
    float mx = (r && r->has_props) ? r->volume : n->volume;
    if (nc > 0) {
        if (nc > AUDIO_MAX_CH) nc = AUDIO_MAX_CH;
        mx = 0.0f;
        for (int i = 0; i < nc; i++) if (ch[i] > mx) mx = ch[i];
    }
    return audio_linear_to_pct(mx);
}

int audio_node_is_muted(struct audio_state *st, const struct audio_node *n)
{
    if (!n) return 0;
    const struct audio_route *r = audio_find_route(st, n, NULL);
    return (r && r->has_props) ? r->muted : n->muted;
}

const char *audio_default_name(const struct audio_state *st, enum audio_node_kind kind)
{
    if (!st) return "";
    if (kind == AUDIO_NODE_SINK) return st->def_audio_sink[0] ? st->def_audio_sink : st->def_cfg_sink;
    if (kind == AUDIO_NODE_SOURCE) return st->def_audio_source[0] ? st->def_audio_source : st->def_cfg_source;
    return "";
}

/* A device node's name, port first: "Port (Card)", as GNOME's output menu
 * ("description – origin", status/volume.js) and plasma-pa put the part that
 * tells a card's outputs apart in front. WirePlumber names a card's node
 * "<device.description> <profile description>" (alsa.lua buildNodeDescription),
 * so a node whose name starts with its card's is renamed: its active port's
 * description, or the rest of the name, then the card. */
void audio_format_label(struct audio_state *st, const struct audio_node *n, char *out, size_t size)
{
    if (!n) { base_copy_z(out, size, ""); return; }
    struct audio_device *d = NULL;
    const struct audio_route *r = audio_find_route(st, n, &d);
    if (!d && n->device_id) d = audio_find_device(st, n->device_id);
    size_t dl = d && d->label[0] ? strlen(d->label) : 0;
    const char *rest = dl && !strncmp(n->label, d->label, dl) && n->label[dl] == ' ' && n->label[dl + 1] ?
                       n->label + dl + 1 : NULL;
    if (rest) snprintf(out, size, "%s (%s)", r && r->desc[0] ? r->desc : rest, d->label);
    else if (r && r->desc[0] && !strstr(n->label, r->desc)) snprintf(out, size, "%s (%s)", n->label, r->desc);
    else base_copy_z(out, size, n->label);
}

const struct audio_node *audio_find_by_ref(const struct audio_state *st, const char *ref, enum audio_node_kind kind)
{
    if (!st || !ref || !ref[0]) return NULL;
    char *end = NULL;
    unsigned long num = strtoul(ref, &end, 10);
    int is_num = end && *end == '\0';
    for (int i = 0; i < st->nnodes; i++) {
        if (kind != AUDIO_NODE_NONE && st->nodes[i].kind != kind) continue;
        if (strcmp(st->nodes[i].name, ref) == 0) return &st->nodes[i];
        if (is_num && ((st->nodes[i].serial && st->nodes[i].serial == (uint32_t)num) ||
                       st->nodes[i].id == (uint32_t)num))
            return &st->nodes[i];
    }
    return NULL;
}

const char *audio_meta_target_get(const struct audio_state *st, uint32_t subject)
{
    if (!st) return "";
    for (int i = 0; i < st->nmeta_targets; i++)
        if (st->meta_targets[i].subject == subject) return st->meta_targets[i].target;
    return "";
}

void audio_meta_target_set(struct audio_state *st, uint32_t subject, const char *target)
{
    if (!st) return;
    for (int i = 0; i < st->nmeta_targets; i++) {
        if (st->meta_targets[i].subject != subject) continue;
        if (!target || !target[0]) {
            if (i + 1 < st->nmeta_targets)
                memmove(&st->meta_targets[i], &st->meta_targets[i + 1],
                        (size_t)(st->nmeta_targets - i - 1) * sizeof st->meta_targets[0]);
            st->nmeta_targets--;
        } else {
            base_copy_z(st->meta_targets[i].target, sizeof st->meta_targets[i].target, target);
        }
        return;
    }
    if (target && target[0] && st->nmeta_targets < AUDIO_MAX_NODES) {
        st->meta_targets[st->nmeta_targets].subject = subject;
        base_copy_z(st->meta_targets[st->nmeta_targets].target,
                    sizeof st->meta_targets[st->nmeta_targets].target, target);
        st->nmeta_targets++;
    }
}

const struct audio_node *audio_resolve_stream_target(struct audio_state *st, const struct audio_node *s,
                                                     char *fallback, size_t fsize)
{
    if (fallback && fsize) fallback[0] = '\0';
    if (!st || !s || (s->kind != AUDIO_NODE_PLAYBACK && s->kind != AUDIO_NODE_RECORDING)) return NULL;
    enum audio_node_kind want = s->kind == AUDIO_NODE_PLAYBACK ? AUDIO_NODE_SINK : AUDIO_NODE_SOURCE;
    for (int k = 0; k < st->nlinks; k++) {
        uint32_t pid = (s->kind == AUDIO_NODE_PLAYBACK && st->links[k].out_node == s->id) ? st->links[k].in_node :
                       (s->kind == AUDIO_NODE_RECORDING && st->links[k].in_node == s->id) ? st->links[k].out_node : 0;
        const struct audio_node *peer = pid ? audio_find_node(st, pid) : NULL;
        if (peer && (peer->kind == want || (s->kind == AUDIO_NODE_RECORDING && peer->kind == AUDIO_NODE_SINK)))
            return peer;
    }
    const char *ov = audio_meta_target_get(st, s->id);
    if (ov[0]) {
        const struct audio_node *peer = audio_find_by_ref(st, ov, want);
        if (peer) return peer;
        if (fallback && fsize) base_copy_z(fallback, fsize, ov);
    }
    return NULL;
}

/* --- PipeWire backend --- */

#ifdef CONFIG_PIPEWIRE

struct audio_pw_bind {
    struct audio_state *st;
    uint32_t id;
    struct pw_proxy *proxy;
    struct spa_hook proxy_listener, obj_listener;
    int has_proxy_hook, has_obj_hook;
};

struct audio_pw {
    int loop_entered, disconnected;
    struct pw_loop *loop;
    struct pw_context *ctx;
    struct pw_core *core;
    struct pw_registry *registry;
    struct spa_hook core_listener, reg_listener, test_listener, mon_listener;
    struct audio_pw_bind *meta_bind;
    uint32_t meta_id;
    struct pw_stream *test_stream, *mon_stream;
};

static int pw_global_inited, pw_active_conns;

static void destroy_pw_bind(struct audio_pw_bind **bp)
{
    if (!bp || !*bp) return;
    struct audio_pw_bind *b = *bp;
    *bp = NULL;
    if (b->has_obj_hook) { spa_hook_remove(&b->obj_listener); b->has_obj_hook = 0; }
    if (b->has_proxy_hook) { spa_hook_remove(&b->proxy_listener); b->has_proxy_hook = 0; }
    if (b->proxy) { struct pw_proxy *p = b->proxy; b->proxy = NULL; pw_proxy_destroy(p); }
    free(b);
}

static void on_proxy_destroy(void *data)
{
    struct audio_pw_bind *b = data;
    if (b->has_obj_hook) { spa_hook_remove(&b->obj_listener); b->has_obj_hook = 0; }
    if (b->has_proxy_hook) { spa_hook_remove(&b->proxy_listener); b->has_proxy_hook = 0; }
    b->proxy = NULL;
}

static const struct pw_proxy_events pw_proxy_cbs = {
    .version = PW_VERSION_PROXY_EVENTS,
    .destroy = on_proxy_destroy,
};

static void parse_props_pod(const struct spa_pod *pod, int *has_props, int *muted,
                            int *n_channels, float ch_vols[AUDIO_MAX_CH], float *volume)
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
                int cnt = n > (uint32_t)AUDIO_MAX_CH ? AUDIO_MAX_CH : (int)n;
                for (int i = 0; i < cnt; i++) ch_vols[i] = vals[i];
                *n_channels = cnt; *has_props = 1;
            }
        }
    }
}

static void update_node_props(struct audio_node *n, const struct spa_dict *props)
{
    if (!n || !props) return;
    const char *s;
    if ((s = spa_dict_lookup(props, PW_KEY_NODE_NAME))) base_copy_z(n->name, sizeof n->name, s);
    if ((s = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL))) n->serial = (uint32_t)strtoul(s, NULL, 10);
    if ((s = spa_dict_lookup(props, PW_KEY_DEVICE_ID))) n->device_id = (uint32_t)strtoul(s, NULL, 10);
    if ((s = spa_dict_lookup(props, "card.profile.device"))) n->card_profile_device = (int32_t)strtol(s, NULL, 10);
    if ((s = spa_dict_lookup(props, PW_KEY_APP_NAME))) base_copy_z(n->app, sizeof n->app, s);
    if ((s = spa_dict_lookup(props, PW_KEY_MEDIA_NAME))) base_copy_z(n->media, sizeof n->media, s);
    const char *desc = spa_dict_lookup(props, PW_KEY_NODE_DESCRIPTION);
    const char *nick = spa_dict_lookup(props, PW_KEY_NODE_NICK);
    if (n->kind == AUDIO_NODE_PLAYBACK || n->kind == AUDIO_NODE_RECORDING) {
        if (n->app[0] && n->media[0] && strcmp(n->app, n->media) != 0)
            snprintf(n->label, sizeof n->label, "%.60s: %.90s", n->app, n->media);
        else
            base_copy_z(n->label, sizeof n->label,
                        n->app[0] ? n->app : (desc && desc[0]) ? desc : n->media[0] ? n->media : n->name);
    } else {
        base_copy_z(n->label, sizeof n->label, (desc && desc[0]) ? desc : (nick && nick[0]) ? nick : n->name);
    }
    if (!n->label[0]) snprintf(n->label, sizeof n->label, "Node #%u", n->id);
}

static void on_core_done(void *data, uint32_t id, int seq)
{
    struct audio_state *st = data;
    if (st && id == PW_ID_CORE && seq == st->sync_seq) st->sync_done = 1;
}

static void on_core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
    struct audio_state *st = data;
    (void)seq;
    if (!st || !st->pw) return;
    if (id == PW_ID_CORE &&
        (res == -EPIPE || res == -ECONNRESET || res == -EIO || res == -ESHUTDOWN || res == -ENOENT)) {
        st->pw->disconnected = 1;
        st->connected = 0;
        st->dirty = 1;
        base_copy_z(st->conn_err, sizeof st->conn_err, message && message[0] ? message : spa_strerror(res));
    }
}

static const struct pw_core_events pw_core_cbs = {
    .version = PW_VERSION_CORE_EVENTS,
    .done = on_core_done,
    .error = on_core_error,
};

static void on_node_info(void *data, const struct pw_node_info *info)
{
    struct audio_pw_bind *b = data;
    struct audio_state *st = b ? b->st : NULL;
    struct audio_node *n = audio_find_node(st, b ? b->id : 0);
    if (!n || !info) return;
    if (info->change_mask & PW_NODE_CHANGE_MASK_STATE) {
        n->state = info->state == PW_NODE_STATE_RUNNING ? AUDIO_STATE_RUNNING :
                   info->state == PW_NODE_STATE_IDLE ? AUDIO_STATE_IDLE : AUDIO_STATE_SUSPENDED;
        st->dirty = 1;
    }
    /* Props come from the subscription alone (bind_pw_object's caller):
     * pw_node_subscribe_params enumerates the current value at once and sends
     * every change (impl-node.c node_subscribe_params). A second enumeration
     * here would answer after the connection's sync and overwrite a volume
     * set in between with the old one. */
    if ((info->change_mask & PW_NODE_CHANGE_MASK_PROPS) && info->props) {
        update_node_props(n, info->props);
        st->dirty = 1;
    }
}

static void on_node_param(void *data, int seq, uint32_t id, uint32_t index, uint32_t next, const struct spa_pod *param)
{
    (void)seq; (void)index; (void)next;
    struct audio_pw_bind *b = data;
    struct audio_state *st = b ? b->st : NULL;
    struct audio_node *n = audio_find_node(st, b ? b->id : 0);
    if (!n || id != SPA_PARAM_Props || !param) return;
    parse_props_pod(param, &n->has_props, &n->muted, &n->n_channels, n->ch_vols, &n->volume);
    st->dirty = 1;
}

static const struct pw_node_events pw_node_cbs = {
    .version = PW_VERSION_NODE_EVENTS,
    .info = on_node_info,
    .param = on_node_param,
};

static void on_device_info(void *data, const struct pw_device_info *info)
{
    struct audio_pw_bind *b = data;
    struct audio_state *st = b ? b->st : NULL;
    struct audio_device *d = audio_find_device(st, b ? b->id : 0);
    if (!d || !info || !(info->change_mask & PW_DEVICE_CHANGE_MASK_PROPS) || !info->props) return;
    const char *name = spa_dict_lookup(info->props, PW_KEY_DEVICE_NAME);
    const char *desc = spa_dict_lookup(info->props, PW_KEY_DEVICE_DESCRIPTION);
    const char *nick = spa_dict_lookup(info->props, PW_KEY_DEVICE_NICK);
    if (name && name[0]) base_copy_z(d->name, sizeof d->name, name);
    base_copy_z(d->label, sizeof d->label, (desc && desc[0]) ? desc : (nick && nick[0]) ? nick : d->name);
    if (!d->label[0]) snprintf(d->label, sizeof d->label, "Device #%u", d->id);
    st->dirty = 1;
}

static void on_device_param(void *data, int seq, uint32_t id, uint32_t index, uint32_t next, const struct spa_pod *param)
{
    (void)seq; (void)next;
    struct audio_pw_bind *b = data;
    struct audio_state *st = b ? b->st : NULL;
    struct audio_device *d = audio_find_device(st, b ? b->id : 0);
    if (!d || !param || !spa_pod_is_object(param)) return;
    const struct spa_pod_object *obj = (const struct spa_pod_object *)param;
    struct spa_pod_prop *prop;
    if (id == SPA_PARAM_EnumProfile) {
        if (index == 0) d->nprofiles = 0;
        struct audio_profile p = { .index = -1 };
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
            if (d->profiles[i].index == p.index) { d->profiles[i] = p; st->dirty = 1; return; }
        if (d->nprofiles < AUDIO_MAX_PROFILES) { d->profiles[d->nprofiles++] = p; st->dirty = 1; }
    } else if (id == SPA_PARAM_Profile) {
        int32_t idx = -1;
        SPA_POD_OBJECT_FOREACH(obj, prop) if (prop->key == SPA_PARAM_PROFILE_index) spa_pod_get_int(&prop->value, &idx);
        if (idx >= 0) { d->active_profile = idx; st->dirty = 1; }
    } else if (id == SPA_PARAM_Route) {
        if (index == 0) d->nroutes = 0;
        struct audio_route r = { .index = -1, .device = -1, .volume = 1.0f };
        const char *rname = NULL, *rdesc = NULL;
        uint32_t dir = SPA_DIRECTION_OUTPUT, avail = 0;
        SPA_POD_OBJECT_FOREACH(obj, prop) {
            if (prop->key == SPA_PARAM_ROUTE_index) spa_pod_get_int(&prop->value, &r.index);
            else if (prop->key == SPA_PARAM_ROUTE_device) spa_pod_get_int(&prop->value, &r.device);
            else if (prop->key == SPA_PARAM_ROUTE_direction) spa_pod_get_id(&prop->value, &dir);
            else if (prop->key == SPA_PARAM_ROUTE_name) spa_pod_get_string(&prop->value, &rname);
            else if (prop->key == SPA_PARAM_ROUTE_description) spa_pod_get_string(&prop->value, &rdesc);
            else if (prop->key == SPA_PARAM_ROUTE_available && spa_pod_get_id(&prop->value, &avail) == 0)
                r.available = avail == SPA_PARAM_AVAILABILITY_yes ? 2 : avail == SPA_PARAM_AVAILABILITY_no ? 1 : 0;
            else if (prop->key == SPA_PARAM_ROUTE_props)
                parse_props_pod(&prop->value, &r.has_props, &r.muted, &r.n_channels, r.ch_vols, &r.volume);
        }
        if (r.index < 0 || r.device < 0) return;
        r.direction = dir == SPA_DIRECTION_INPUT ? AUDIO_DIR_INPUT : AUDIO_DIR_OUTPUT;
        base_copy_z(r.desc, sizeof r.desc, (rdesc && rdesc[0]) ? rdesc : (rname ? rname : ""));
        for (int i = 0; i < d->nroutes; i++)
            if (d->routes[i].index == r.index && d->routes[i].device == r.device) {
                d->routes[i] = r; st->dirty = 1; return;
            }
        if (d->nroutes < AUDIO_MAX_ROUTES) { d->routes[d->nroutes++] = r; st->dirty = 1; }
    }
}

static const struct pw_device_events pw_device_cbs = {
    .version = PW_VERSION_DEVICE_EVENTS,
    .info = on_device_info,
    .param = on_device_param,
};

static void parse_meta_json_name(const char *value, char *dst, size_t size)
{
    dst[0] = '\0';
    if (!value || !value[0]) return;
#ifdef CONFIG_JSONC
    struct json_object *o = jobj_parse_strict(value, strlen(value), 4, 0);
    if (o) {
        base_copy_z(dst, size, jobj_str(o, "name", ""));
        json_object_put(o);
        return;
    }
#endif
    struct spa_json it[2];
    char k[32], v[128];
    spa_json_init(&it[0], value, strlen(value));
    if (spa_json_enter_object(&it[0], &it[1]) > 0) {
        while (spa_json_get_string(&it[1], k, (int)sizeof k) > 0) {
            if (strcmp(k, "name") == 0 && spa_json_get_string(&it[1], v, (int)sizeof v) > 0) {
                base_copy_z(dst, size, v);
                break;
            }
            const char *skip = NULL;
            if (spa_json_next(&it[1], &skip) <= 0) break;
        }
    }
}

static int on_meta_property(void *data, uint32_t subject, const char *key, const char *type, const char *value)
{
    struct audio_pw_bind *b = data;
    struct audio_state *st = b ? b->st : NULL;
    (void)type;
    if (!st) return 0;
    if (subject == PW_ID_CORE) {
        if (!key) {
            st->def_audio_sink[0] = st->def_cfg_sink[0] = '\0';
            st->def_audio_source[0] = st->def_cfg_source[0] = '\0';
        } else {
            char *dst = strcmp(key, "default.audio.sink") == 0 ? st->def_audio_sink :
                        strcmp(key, "default.configured.audio.sink") == 0 ? st->def_cfg_sink :
                        strcmp(key, "default.audio.source") == 0 ? st->def_audio_source :
                        strcmp(key, "default.configured.audio.source") == 0 ? st->def_cfg_source : NULL;
            if (dst) parse_meta_json_name(value, dst, 128);
        }
        st->dirty = 1;
        return 0;
    }
    if (!key) {
        audio_meta_target_set(st, subject, NULL);
        st->dirty = 1;
    } else if (strcmp(key, "target.object") == 0 || strcmp(key, "target.node") == 0) {
        audio_meta_target_set(st, subject, value);
        st->dirty = 1;
    }
    return 0;
}

static const struct pw_metadata_events pw_meta_cbs = {
    .version = PW_VERSION_METADATA_EVENTS,
    .property = on_meta_property,
};

static struct audio_pw_bind *bind_pw_object(struct audio_state *st, uint32_t id,
                                            const char *type, uint32_t ver, const void *events)
{
    if (!st || !st->pw || !st->pw->registry) return NULL;
    struct audio_pw_bind *b = calloc(1, sizeof *b);
    if (!b) return NULL;
    b->st = st;
    b->id = id;
    if (!(b->proxy = pw_registry_bind(st->pw->registry, id, type, ver, 0))) { free(b); return NULL; }
    pw_proxy_add_listener(b->proxy, &b->proxy_listener, &pw_proxy_cbs, b);
    pw_proxy_add_object_listener(b->proxy, &b->obj_listener, events, b);
    b->has_proxy_hook = b->has_obj_hook = 1;
    return b;
}

static void on_registry_global(void *data, uint32_t id, uint32_t permissions,
                               const char *type, uint32_t version, const struct spa_dict *props)
{
    struct audio_state *st = data;
    (void)permissions; (void)version;
    if (!st || !st->pw || !type || !props) return;
    if (strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
        const char *name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
        const char *mc = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        if (!mc || (name && (!strcmp(name, "locachy-mixer-test") || !strcmp(name, "locachy-mixer-peak")))) return;
        enum audio_node_kind kind =
            (!strcmp(mc, "Audio/Sink") || !strcmp(mc, "Audio/Duplex")) ? AUDIO_NODE_SINK :
            (!strcmp(mc, "Audio/Source") || !strcmp(mc, "Audio/Source/Virtual")) ? AUDIO_NODE_SOURCE :
            !strcmp(mc, "Stream/Output/Audio") ? AUDIO_NODE_PLAYBACK :
            !strcmp(mc, "Stream/Input/Audio") ? AUDIO_NODE_RECORDING : AUDIO_NODE_NONE;
        if (kind == AUDIO_NODE_NONE || st->nnodes >= AUDIO_MAX_NODES || audio_find_node(st, id)) return;
        struct audio_node *n = &st->nodes[st->nnodes++];
        *n = (struct audio_node){ .id = id, .card_profile_device = -1, .kind = kind, .volume = 1.0f };
        update_node_props(n, props);
        n->pw = bind_pw_object(st, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, &pw_node_cbs);
        if (n->pw && n->pw->proxy) {
            uint32_t sub[1] = { SPA_PARAM_Props };
            pw_node_subscribe_params((struct pw_node *)n->pw->proxy, sub, 1);
        }
        st->dirty = 1;
    } else if (strcmp(type, PW_TYPE_INTERFACE_Device) == 0) {
        const char *mc = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
        if (!mc || strncmp(mc, "Audio/Device", 12) != 0 ||
            st->ndevices >= AUDIO_MAX_DEVICES || audio_find_device(st, id))
            return;
        struct audio_device *d = &st->devices[st->ndevices++];
        *d = (struct audio_device){ .id = id, .active_profile = -1 };
        const char *name = spa_dict_lookup(props, PW_KEY_DEVICE_NAME);
        const char *desc = spa_dict_lookup(props, PW_KEY_DEVICE_DESCRIPTION);
        const char *nick = spa_dict_lookup(props, PW_KEY_DEVICE_NICK);
        base_copy_z(d->name, sizeof d->name, name ? name : "");
        base_copy_z(d->label, sizeof d->label, (desc && desc[0]) ? desc : (nick && nick[0]) ? nick : d->name);
        if (!d->label[0]) snprintf(d->label, sizeof d->label, "Device #%u", id);
        d->pw = bind_pw_object(st, id, PW_TYPE_INTERFACE_Device, PW_VERSION_DEVICE, &pw_device_cbs);
        if (d->pw && d->pw->proxy) {
            uint32_t sub[3] = { SPA_PARAM_EnumProfile, SPA_PARAM_Profile, SPA_PARAM_Route };
            pw_device_subscribe_params((struct pw_device *)d->pw->proxy, sub, 3);
        }
        st->dirty = 1;
    } else if (strcmp(type, PW_TYPE_INTERFACE_Link) == 0) {
        const char *os = spa_dict_lookup(props, PW_KEY_LINK_OUTPUT_NODE);
        const char *is = spa_dict_lookup(props, PW_KEY_LINK_INPUT_NODE);
        if (!os || !is || st->nlinks >= AUDIO_MAX_LINKS) return;
        st->links[st->nlinks++] = (struct audio_link){ id, (uint32_t)strtoul(os, NULL, 10),
                                                       (uint32_t)strtoul(is, NULL, 10) };
        st->dirty = 1;
    } else if (strcmp(type, PW_TYPE_INTERFACE_Metadata) == 0) {
        const char *mn = spa_dict_lookup(props, "metadata.name");
        if (!mn || strcmp(mn, "default") != 0) return;
        destroy_pw_bind(&st->pw->meta_bind);
        st->pw->meta_id = id;
        st->pw->meta_bind = bind_pw_object(st, id, PW_TYPE_INTERFACE_Metadata, PW_VERSION_METADATA, &pw_meta_cbs);
    }
}

static void on_registry_remove(void *data, uint32_t id)
{
    struct audio_state *st = data;
    if (!st || !st->pw) return;
    if (st->test.stage != AUDIO_TEST_IDLE && st->test.target_id == id) st->test_done_pending = 1;
    for (int i = 0; i < st->nnodes; i++) if (st->nodes[i].id == id) {
        destroy_pw_bind(&st->nodes[i].pw);
        audio_meta_target_set(st, id, NULL);
        if (i + 1 < st->nnodes)
            memmove(&st->nodes[i], &st->nodes[i + 1], (size_t)(st->nnodes - i - 1) * sizeof st->nodes[0]);
        st->nnodes--;
        st->dirty = 1;
        return;
    }
    for (int i = 0; i < st->ndevices; i++) if (st->devices[i].id == id) {
        destroy_pw_bind(&st->devices[i].pw);
        if (i + 1 < st->ndevices)
            memmove(&st->devices[i], &st->devices[i + 1], (size_t)(st->ndevices - i - 1) * sizeof st->devices[0]);
        st->ndevices--;
        st->dirty = 1;
        return;
    }
    for (int i = 0; i < st->nlinks; i++) if (st->links[i].id == id) {
        if (i + 1 < st->nlinks)
            memmove(&st->links[i], &st->links[i + 1], (size_t)(st->nlinks - i - 1) * sizeof st->links[0]);
        st->nlinks--;
        st->dirty = 1;
        return;
    }
    if (st->pw->meta_id && id == st->pw->meta_id) {
        destroy_pw_bind(&st->pw->meta_bind);
        st->pw->meta_id = 0;
        st->nmeta_targets = 0;
        st->def_audio_sink[0] = st->def_cfg_sink[0] = '\0';
        st->def_audio_source[0] = st->def_cfg_source[0] = '\0';
        st->dirty = 1;
    }
}

static const struct pw_registry_events pw_reg_cbs = {
    .version = PW_VERSION_REGISTRY_EVENTS,
    .global = on_registry_global,
    .global_remove = on_registry_remove,
};

static void on_test_state(void *data, enum pw_stream_state old, enum pw_stream_state state, const char *error)
{
    struct audio_state *st = data;
    (void)old;
    if (!st) return;
    if (state == PW_STREAM_STATE_ERROR) {
        base_copy_z(st->test_err, sizeof st->test_err, error && error[0] ? error : _("Speaker test stream error"));
        st->test.stage = AUDIO_TEST_IDLE;
        st->test_done_pending = 1;
    }
}

static void on_test_process(void *data)
{
    struct audio_state *st = data;
    if (!st || !st->pw || !st->pw->test_stream) return;
    struct pw_buffer *b = pw_stream_dequeue_buffer(st->pw->test_stream);
    if (!b) return;
    struct spa_buffer *buf = b->buffer;
    float *dst = buf->datas[0].data;
    if (dst && buf->datas[0].chunk) {
        uint32_t stride = 2u * (uint32_t)sizeof(float), max_f = buf->datas[0].maxsize / stride;
        uint32_t nf = (b->requested > 0 && b->requested < (uint64_t)max_f) ? (uint32_t)b->requested :
                      (b->requested == 0 && max_f > 1024u) ? 1024u : max_f;
        if (!audio_test_fill_frames(&st->test, dst, nf)) st->test_done_pending = 1;
        buf->datas[0].chunk->offset = 0;
        buf->datas[0].chunk->stride = (int32_t)stride;
        buf->datas[0].chunk->size = nf * stride;
    }
    pw_stream_queue_buffer(st->pw->test_stream, b);
}

static void on_mon_process(void *data)
{
    struct audio_state *st = data;
    if (!st || !st->pw || !st->pw->mon_stream) return;
    struct pw_buffer *b = pw_stream_dequeue_buffer(st->pw->mon_stream);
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
        if (pk > st->mon_peak) st->mon_peak = pk;
    }
    pw_stream_queue_buffer(st->pw->mon_stream, b);
}

static const struct pw_stream_events pw_test_cbs = {
    .version = PW_VERSION_STREAM_EVENTS,
    .state_changed = on_test_state,
    .process = on_test_process,
};

static const struct pw_stream_events pw_mon_cbs = {
    .version = PW_VERSION_STREAM_EVENTS,
    .process = on_mon_process,
};

static void pw_stream_stop_impl(struct audio_state *st, int is_monitor)
{
    if (!st || !st->pw) return;
    struct pw_stream **sp = is_monitor ? &st->pw->mon_stream : &st->pw->test_stream;
    struct spa_hook *hook = is_monitor ? &st->pw->mon_listener : &st->pw->test_listener;
    if (*sp) { spa_hook_remove(hook); pw_stream_destroy(*sp); *sp = NULL; }
}

static int pw_stream_start_impl(struct audio_state *st, int is_monitor, uint32_t node_id,
                                const char *node_name, int capture_sink, int passive)
{
    (void)node_id;
    if (!st || !st->pw || !st->pw->core || !node_name || !node_name[0]) return -1;
    pw_stream_stop_impl(st, is_monitor);
    struct pw_stream **sp = is_monitor ? &st->pw->mon_stream : &st->pw->test_stream;
    struct spa_hook *hook = is_monitor ? &st->pw->mon_listener : &st->pw->test_listener;
    const struct pw_stream_events *cbs = is_monitor ? &pw_mon_cbs : &pw_test_cbs;
    const char *name = is_monitor ? "locachy-mixer-peak" : "locachy-mixer-test";
    struct pw_properties *p;
    if (is_monitor) {
        st->mon_peak = 0.0f;
        p = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture",
            PW_KEY_APP_NAME, "LOCachy Mixer", PW_KEY_NODE_NAME, name,
            PW_KEY_STREAM_MONITOR, "true", PW_KEY_NODE_PASSIVE, passive ? "true" : "false",
            PW_KEY_STREAM_CAPTURE_SINK, capture_sink ? "true" : "false", PW_KEY_TARGET_OBJECT, node_name, NULL);
    } else {
        st->test_err[0] = '\0';
        st->test_done_pending = 0;
        p = pw_properties_new(
            PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback", PW_KEY_MEDIA_ROLE, "Test",
            PW_KEY_APP_NAME, "LOCachy Mixer", PW_KEY_NODE_NAME, name,
            PW_KEY_NODE_DESCRIPTION, "Speaker Test", PW_KEY_TARGET_OBJECT, node_name, NULL);
    }
    if (!(*sp = pw_stream_new(st->pw->core, name, p))) return -1;
    pw_stream_add_listener(*sp, hook, cbs, st);
    uint8_t buf[512];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
    struct spa_audio_info_raw info = SPA_AUDIO_INFO_RAW_INIT(
        .format = SPA_AUDIO_FORMAT_F32, .channels = is_monitor ? 1u : 2u, .rate = is_monitor ? 8000u : 48000u);
    if (is_monitor) info.position[0] = SPA_AUDIO_CHANNEL_MONO;
    else { info.position[0] = SPA_AUDIO_CHANNEL_FL; info.position[1] = SPA_AUDIO_CHANNEL_FR; }
    const struct spa_pod *params[1] = { spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info) };
    enum pw_stream_flags flags = PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_DONT_RECONNECT;
    if (pw_stream_connect(*sp, is_monitor ? PW_DIRECTION_INPUT : PW_DIRECTION_OUTPUT, PW_ID_ANY, flags, params, 1) < 0) {
        pw_stream_stop_impl(st, is_monitor);
        return -1;
    }
    pw_loop_iterate(st->pw->loop, 0);
    return 0;
}

static int pw_set_prop_impl(struct audio_state *st, uint32_t node_id, int is_mute, int val)
{
    struct audio_node *n = audio_find_node(st, node_id);
    if (!n || !st->pw || !st->pw->loop || st->pw->disconnected) return -1;
    struct audio_device *dev = NULL;
    struct audio_route *route = audio_find_route(st, n, &dev);
    int use_route = route && route->has_props && dev && dev->pw && dev->pw->proxy;
    if (!use_route && (!n->pw || !n->pw->proxy)) return -1;

    float lin = audio_pct_to_linear(val), vols[AUDIO_MAX_CH];
    int n_ch = 0;
    if (!is_mute) {
        const float *src = use_route ? route->ch_vols : n->ch_vols;
        n_ch = use_route ? route->n_channels : n->n_channels;
        if (n_ch > AUDIO_MAX_CH) n_ch = AUDIO_MAX_CH;
        for (int i = 0; i < n_ch; i++) vols[i] = src[i];
        if (n_ch > 0) audio_scale_channels(vols, n_ch, lin);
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
    if (is_mute) {
        spa_pod_builder_prop(&b, SPA_PROP_mute, 0);
        spa_pod_builder_bool(&b, val ? true : false);
    } else if (n_ch > 0) {
        spa_pod_builder_prop(&b, SPA_PROP_channelVolumes, 0);
        spa_pod_builder_array(&b, sizeof(float), SPA_TYPE_Float, (uint32_t)n_ch, vols);
    } else {
        spa_pod_builder_prop(&b, SPA_PROP_volume, 0);
        spa_pod_builder_float(&b, lin);
    }
    struct spa_pod *pod = spa_pod_builder_pop(&b, &f2);
    int r;
    if (use_route) {
        spa_pod_builder_prop(&b, SPA_PARAM_ROUTE_save, 0);
        spa_pod_builder_bool(&b, true);
        pod = spa_pod_builder_pop(&b, &f1);
        r = pw_device_set_param((struct pw_device *)dev->pw->proxy, SPA_PARAM_Route, 0, pod);
    } else {
        r = pw_node_set_param((struct pw_node *)n->pw->proxy, SPA_PARAM_Props, 0, pod);
    }
    if (r < 0) return -1;
    pw_loop_iterate(st->pw->loop, 0);
    return 0;
}

static int pw_set_default_impl(struct audio_state *st, enum audio_node_kind kind, const char *node_name)
{
    if (!st || !st->pw || !st->pw->meta_bind || !st->pw->meta_bind->proxy || !node_name || !node_name[0]) return -1;
    const char *key = kind == AUDIO_NODE_SINK ? "default.configured.audio.sink" :
                      kind == AUDIO_NODE_SOURCE ? "default.configured.audio.source" : NULL;
    if (!key) return -1;
    int r = -1;
#ifdef CONFIG_JSONC
    struct json_object *o = json_object_new_object();
    struct json_object *v = o ? json_object_new_string(node_name) : NULL;
    if (!o || !v) { json_object_put(o); json_object_put(v); return -1; }
    json_object_object_add(o, "name", v);
    r = pw_metadata_set_property((struct pw_metadata *)st->pw->meta_bind->proxy, PW_ID_CORE, key,
                                 "Spa:String:JSON", json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN));
    json_object_put(o);
#else
    char json[320];
    size_t pos = base_copy_z(json, sizeof json, "{\"name\":\"");
    for (const char *p = node_name; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            if (pos + 2 >= sizeof json) return -1;
            json[pos++] = '\\';
            json[pos++] = (char)c;
        } else if (c < 0x20) {
            int n = snprintf(json + pos, sizeof json - pos, "\\u%04x", c);
            if (n < 0 || pos + (size_t)n >= sizeof json) return -1;
            pos += (size_t)n;
        } else {
            if (pos + 1 >= sizeof json) return -1;
            json[pos++] = (char)c;
        }
    }
    if (pos + 3 > sizeof json) return -1;
    json[pos++] = '"';
    json[pos++] = '}';
    json[pos] = '\0';
    r = pw_metadata_set_property((struct pw_metadata *)st->pw->meta_bind->proxy, PW_ID_CORE, key,
                                 "Spa:String:JSON", json);
#endif
    if (r < 0) return -1;
    pw_loop_iterate(st->pw->loop, 0);
    return 0;
}

static int pw_set_route_impl(struct audio_state *st, uint32_t stream_id, const char *target)
{
    if (!st || !st->pw || !st->pw->meta_bind || !st->pw->meta_bind->proxy) return -1;
    struct pw_metadata *meta = (struct pw_metadata *)st->pw->meta_bind->proxy;
    int r = pw_metadata_set_property(meta, stream_id, "target.object", target ? "" : NULL, target);
    pw_metadata_set_property(meta, stream_id, "target.node", NULL, NULL);
    if (r < 0) return -1;
    pw_loop_iterate(st->pw->loop, 0);
    return 0;
}

static int pw_set_profile_impl(struct audio_state *st, uint32_t dev_id, int32_t profile_idx)
{
    struct audio_device *d = audio_find_device(st, dev_id);
    if (!d || !d->pw || !d->pw->proxy || !st->pw || !st->pw->loop) return -1;
    uint8_t buf[256];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
    struct spa_pod_frame f;
    spa_pod_builder_push_object(&b, &f, SPA_TYPE_OBJECT_ParamProfile, SPA_PARAM_Profile);
    spa_pod_builder_prop(&b, SPA_PARAM_PROFILE_index, 0); spa_pod_builder_int(&b, profile_idx);
    spa_pod_builder_prop(&b, SPA_PARAM_PROFILE_save, 0); spa_pod_builder_bool(&b, true);
    int r = pw_device_set_param((struct pw_device *)d->pw->proxy, SPA_PARAM_Profile, 0,
                                spa_pod_builder_pop(&b, &f));
    if (r < 0) return -1;
    pw_loop_iterate(st->pw->loop, 0);
    return 0;
}

static void pw_disconnect_impl(struct audio_state *st)
{
    if (!st) return;
    struct audio_pw *pw = st->pw;
    if (pw) {
        pw_stream_stop_impl(st, 0);
        pw_stream_stop_impl(st, 1);
    }
    for (int i = 0; i < st->nnodes; i++) destroy_pw_bind(&st->nodes[i].pw);
    for (int i = 0; i < st->ndevices; i++) destroy_pw_bind(&st->devices[i].pw);
    if (pw) {
        destroy_pw_bind(&pw->meta_bind);
        pw->meta_id = 0;
        if (pw->registry) {
            spa_hook_remove(&pw->reg_listener);
            pw_proxy_destroy((struct pw_proxy *)pw->registry);
            pw->registry = NULL;
        }
        if (pw->core) {
            spa_hook_remove(&pw->core_listener);
            pw_core_disconnect(pw->core);
            pw->core = NULL;
        }
        if (pw->ctx) { pw_context_destroy(pw->ctx); pw->ctx = NULL; }
        if (pw->loop) {
            if (pw->loop_entered) { pw_loop_leave(pw->loop); pw->loop_entered = 0; }
            pw_loop_destroy(pw->loop);
            pw->loop = NULL;
        }
        free(pw);
        st->pw = NULL;
        if (pw_active_conns > 0) pw_active_conns--;
    }
    st->nnodes = st->ndevices = st->nlinks = st->nmeta_targets = 0;
    st->connected = st->sync_done = 0;
    st->sync_seq = 0;
    st->mon_peak = 0.0f;
    st->def_audio_sink[0] = st->def_cfg_sink[0] = '\0';
    st->def_audio_source[0] = st->def_cfg_source[0] = '\0';
}

static int pw_connect_impl(struct audio_state *st)
{
    if (!st) return -1;
    pw_disconnect_impl(st);
    st->conn_err[0] = '\0';
    if (!pw_global_inited) { pw_init(NULL, NULL); pw_global_inited = 1; }
    if (geteuid() == 0 && !getenv("PIPEWIRE_REMOTE") && !getenv("PIPEWIRE_RUNTIME_DIR")) {
        const char *xdg = getenv("XDG_RUNTIME_DIR");
        char sock[256];
        int has_xdg = xdg && xdg[0] && (snprintf(sock, sizeof sock, "%s/pipewire-0", xdg) > 0) &&
                      access(sock, F_OK) == 0;
        if (!has_xdg) {
            if (access("/run/user/0/pipewire-0", F_OK) == 0) setenv("XDG_RUNTIME_DIR", "/run/user/0", 1);
            else if (access("/run/pipewire/pipewire-0", F_OK) == 0) setenv("PIPEWIRE_RUNTIME_DIR", "/run/pipewire", 1);
        }
    }
    struct audio_pw *pw = calloc(1, sizeof *pw);
    if (!pw) { base_copy_z(st->conn_err, sizeof st->conn_err, strerror(errno)); return -1; }
    st->pw = pw;
    pw_active_conns++;
    if (!(pw->loop = pw_loop_new(NULL))) {
        base_copy_z(st->conn_err, sizeof st->conn_err, strerror(errno));
        pw_disconnect_impl(st);
        return -1;
    }
    pw_loop_enter(pw->loop);
    pw->loop_entered = 1;
    if (!(pw->ctx = pw_context_new(pw->loop, NULL, 0))) {
        base_copy_z(st->conn_err, sizeof st->conn_err, strerror(errno));
        pw_disconnect_impl(st);
        return -1;
    }
    if (!(pw->core = pw_context_connect(pw->ctx, NULL, 0))) {
        base_copy_z(st->conn_err, sizeof st->conn_err, errno ? strerror(errno) : _("Audio service is not running"));
        pw_disconnect_impl(st);
        return -1;
    }
    pw_core_add_listener(pw->core, &pw->core_listener, &pw_core_cbs, st);
    if (!(pw->registry = pw_core_get_registry(pw->core, PW_VERSION_REGISTRY, 0))) {
        base_copy_z(st->conn_err, sizeof st->conn_err, _("Cannot bind PipeWire registry"));
        pw_disconnect_impl(st);
        return -1;
    }
    pw_registry_add_listener(pw->registry, &pw->reg_listener, &pw_reg_cbs, st);
    st->sync_done = 0;
    st->sync_seq = pw_core_sync(pw->core, PW_ID_CORE, 0);
    st->connected = st->dirty = 1;
    pw_loop_iterate(pw->loop, 0);
    return 0;
}

static int pw_poll_fd_impl(const struct audio_state *st)
{
    if (!st || !st->pw || !st->pw->loop || st->pw->disconnected) return -1;
    return pw_loop_get_fd(st->pw->loop);
}

static int pw_iterate_impl(struct audio_state *st)
{
    if (!st || !st->pw || !st->pw->loop || st->pw->disconnected) return 0;
    for (int i = 0; i < 64 && pw_loop_iterate(st->pw->loop, 0) > 0; i++) {}
    if (st->pw && st->pw->disconnected) {
        char saved[160];
        base_copy_z(saved, sizeof saved, st->conn_err);
        pw_disconnect_impl(st);
        base_copy_z(st->conn_err, sizeof st->conn_err, saved[0] ? saved : _("Audio service disconnected"));
        st->dirty = 1;
    }
    return 0;
}

static const struct audio_ops default_pw_ops = {
    .connect = pw_connect_impl,
    .disconnect = pw_disconnect_impl,
    .poll_fd = pw_poll_fd_impl,
    .iterate = pw_iterate_impl,
    .set_prop = pw_set_prop_impl,
    .set_default = pw_set_default_impl,
    .set_route = pw_set_route_impl,
    .set_profile = pw_set_profile_impl,
    .stream_start = pw_stream_start_impl,
    .stream_stop = pw_stream_stop_impl,
};

#else

static int nop_connect(struct audio_state *st)
{
    if (st) {
        st->connected = 0;
        base_copy_z(st->conn_err, sizeof st->conn_err, _("PipeWire support is not built"));
    }
    return -1;
}

static void nop_disconnect(struct audio_state *st)
{
    if (!st) return;
    st->nnodes = st->ndevices = st->nlinks = st->nmeta_targets = 0;
    st->connected = st->sync_done = 0;
    st->sync_seq = 0;
    st->mon_peak = 0.0f;
    st->def_audio_sink[0] = st->def_cfg_sink[0] = '\0';
    st->def_audio_source[0] = st->def_cfg_source[0] = '\0';
}

static const struct audio_ops default_pw_ops = {
    .connect = nop_connect,
    .disconnect = nop_disconnect,
};

#endif

static const struct audio_ops *active_ops(const struct audio_state *st)
{
    return (st && st->ops) ? st->ops : &default_pw_ops;
}

/* --- Public backend lifecycle & mutation API --- */

void audio_init(struct audio_state *st)
{
    if (!st) return;
    memset(st, 0, sizeof *st);
}

int audio_connect(struct audio_state *st)
{
    if (!st) return -1;
    const struct audio_ops *ops = active_ops(st);
    return ops->connect ? ops->connect(st) : -1;
}

void audio_disconnect(struct audio_state *st)
{
    if (!st) return;
    const struct audio_ops *ops = active_ops(st);
    if (ops->disconnect) ops->disconnect(st);
}

int audio_poll_fd(const struct audio_state *st)
{
    if (!st) return -1;
    const struct audio_ops *ops = active_ops(st);
    return ops->poll_fd ? ops->poll_fd(st) : -1;
}

int audio_iterate(struct audio_state *st)
{
    if (!st) return 0;
    const struct audio_ops *ops = active_ops(st);
    if (ops->iterate) ops->iterate(st);
    int ch = st->dirty;
    st->dirty = 0;
    return ch;
}

int audio_sync_wait(struct audio_state *st, int timeout_ms)
{
    if (!st || !st->connected) return -1;
    int64_t deadline = timeout_ms > 0 ? base_monotonic_ms() + timeout_ms : base_monotonic_ms();
    int second_sync = 0;
    for (;;) {
        (void)audio_iterate(st);
        if (!st->connected) return -1;
        if (st->sync_done) {
#ifdef CONFIG_PIPEWIRE
            if (!second_sync && !st->ops && st->pw && st->pw->core && (st->nnodes + st->ndevices > 0)) {
                second_sync = 1;
                st->sync_done = 0;
                st->sync_seq = pw_core_sync(st->pw->core, PW_ID_CORE, 0);
                pw_loop_iterate(st->pw->loop, 0);
                continue;
            }
#else
            (void)second_sync;
#endif
            return 0;
        }
        int64_t left = deadline - base_monotonic_ms();
        if (left <= 0) return -1;
        int fd = audio_poll_fd(st);
        if (fd < 0) return -1;
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int wait_ms = left > 1000 ? 1000 : (int)left;
        int r = poll(&pfd, 1, wait_ms);
        if (r < 0 && errno != EINTR) return -1;
    }
}

int audio_set_prop(struct audio_state *st, uint32_t node_id, int is_mute, int val)
{
    if (!st) return -1;
    struct audio_node *n = audio_find_node(st, node_id);
    if (!n) return -1;
    int v = is_mute ? (val ? 1 : 0) : base_clamp(val, 0, AUDIO_VOL_MAX);
    const struct audio_ops *ops = active_ops(st);
    if (!ops->set_prop || ops->set_prop(st, node_id, is_mute, v) < 0) return -1;
    struct audio_route *rt = audio_find_route(st, n, NULL);
    int use_r = rt && rt->has_props;
    if (is_mute) {
        if (use_r) rt->muted = v;
        else { n->muted = v; n->has_props = 1; }
    } else {
        float lin = audio_pct_to_linear(v);
        float *ch = use_r ? rt->ch_vols : n->ch_vols;
        int nc = use_r ? rt->n_channels : n->n_channels;
        if (nc > AUDIO_MAX_CH) nc = AUDIO_MAX_CH;
        if (nc > 0) audio_scale_channels(ch, nc, lin);
        else if (use_r) rt->volume = lin;
        else { n->volume = lin; n->has_props = 1; }
    }
    st->dirty = 1;
    return 0;
}

int audio_set_default(struct audio_state *st, enum audio_node_kind kind, const char *node_name)
{
    if (!st || !node_name || !node_name[0]) return -1;
    const struct audio_ops *ops = active_ops(st);
    if (!ops->set_default || ops->set_default(st, kind, node_name) < 0) return -1;
    st->dirty = 1;
    return 0;
}

int audio_set_route(struct audio_state *st, uint32_t stream_id, const char *target)
{
    if (!st) return -1;
    const struct audio_ops *ops = active_ops(st);
    if (!ops->set_route || ops->set_route(st, stream_id, target) < 0) return -1;
    audio_meta_target_set(st, stream_id, target);
    st->dirty = 1;
    return 0;
}

int audio_set_profile(struct audio_state *st, uint32_t dev_id, int32_t profile_idx)
{
    if (!st) return -1;
    const struct audio_ops *ops = active_ops(st);
    if (!ops->set_profile || ops->set_profile(st, dev_id, profile_idx) < 0) return -1;
    struct audio_device *d = audio_find_device(st, dev_id);
    if (d) d->active_profile = profile_idx;
    st->dirty = 1;
    return 0;
}

int audio_stream_start(struct audio_state *st, int is_monitor, uint32_t node_id, const char *node_name,
                       int capture_sink, int passive)
{
    if (!st) return -1;
    const struct audio_ops *ops = active_ops(st);
    return ops->stream_start ? ops->stream_start(st, is_monitor, node_id, node_name, capture_sink, passive) : -1;
}

void audio_stream_stop(struct audio_state *st, int is_monitor)
{
    if (!st) return;
    const struct audio_ops *ops = active_ops(st);
    if (ops->stream_stop) ops->stream_stop(st, is_monitor);
}

int audio_test_begin(struct audio_state *st, uint32_t sink_id, const char *sink_name, const char *sink_label)
{
    if (!st || !sink_name || !sink_name[0]) return -1;
    st->test = (struct audio_test){
        .stage = AUDIO_TEST_LEFT,
        .target_id = sink_id,
        .sample_rate = 48000u,
    };
    base_copy_z(st->test.target_name, sizeof st->test.target_name, sink_name);
    base_copy_z(st->test.target_label, sizeof st->test.target_label,
                (sink_label && sink_label[0]) ? sink_label : sink_name);
    st->test_started_ms = base_monotonic_ms();
    st->test_done_pending = 0;
    st->test_err[0] = '\0';
    if (audio_stream_start(st, 0, sink_id, sink_name, 0, 0) < 0) {
        st->test.stage = AUDIO_TEST_IDLE;
        return -1;
    }
    return 0;
}

int audio_test_end(struct audio_state *st)
{
    if (!st) return 0;
    int was = st->test.stage != AUDIO_TEST_IDLE || st->test_done_pending;
    audio_stream_stop(st, 0);
    st->test.stage = AUDIO_TEST_IDLE;
    st->test.frames_done = 0;
    st->test_done_pending = 0;
    return was ? 1 : 0;
}

int audio_test_tick(struct audio_state *st, int64_t now_ms)
{
    if (!st) return 0;
    if (st->test_done_pending) {
        (void)audio_test_end(st);
        return 1;
    }
    if (st->test.stage != AUDIO_TEST_IDLE && st->test.frames_done == 0 &&
        st->test_started_ms > 0 && now_ms - st->test_started_ms >= 3000) {
        snprintf(st->test_err, sizeof st->test_err, "%s", _("output stream did not connect in time"));
        (void)audio_test_end(st);
        return 1;
    }
    return 0;
}

int audio_test_stream_active(const struct audio_state *st)
{
#ifdef CONFIG_PIPEWIRE
    if (st && !st->ops) return st->pw && st->pw->test_stream != NULL;
#endif
    return st && st->test.stage != AUDIO_TEST_IDLE;
}

void audio_deinit_global(void)
{
#ifdef CONFIG_PIPEWIRE
    if (pw_global_inited && pw_active_conns == 0) {
        pw_deinit();
        pw_global_inited = 0;
    }
#endif
}

/* --- Desktop event sounds, played as KDE plays its volume feedback
 * (plasma-pa src/volumefeedback.cpp): one libcanberra context on the pulse
 * driver, the sink set as the device for one play only. No theme name is
 * given, so libcanberra uses the XDG default theme. --- */

#ifdef CONFIG_CANBERRA
static ca_context *event_ctx;
static const uint32_t event_play_id = 2; /* plasma-pa's id; any fixed id */
#endif

int audio_event_sound(const char *event_id, const char *sink_name)
{
#ifdef CONFIG_CANBERRA
    if (!event_id || !event_id[0]) return -1;
    if (!event_ctx) {
        if (ca_context_create(&event_ctx) != CA_SUCCESS) {
            event_ctx = NULL;
            return -1;
        }
        if (ca_context_set_driver(event_ctx, "pulse") != CA_SUCCESS ||
            ca_context_change_props(event_ctx, CA_PROP_APPLICATION_NAME, "LOCachy", NULL) != CA_SUCCESS) {
            ca_context_destroy(event_ctx);
            event_ctx = NULL;
            return -1;
        }
    }
    int rc = ca_context_change_device(event_ctx, sink_name && sink_name[0] ? sink_name : NULL);
    /* The role plasma-pa caches the sound with: a role-based mute of
     * notification sounds does not silence it. */
    if (rc == CA_SUCCESS)
        rc = ca_context_play(event_ctx, event_play_id, CA_PROP_EVENT_ID, event_id, CA_PROP_MEDIA_ROLE, "alert",
                             CA_PROP_CANBERRA_CACHE_CONTROL, "permanent", NULL);
    (void)ca_context_change_device(event_ctx, NULL);
    if (rc != CA_SUCCESS) { /* a failed connection is not reused: the next play connects again */
        ca_context_destroy(event_ctx);
        event_ctx = NULL;
    }
    return rc == CA_SUCCESS ? 0 : -1;
#else
    (void)event_id;
    (void)sink_name;
    return -1;
#endif
}

void audio_event_sound_idle(void)
{
#ifdef CONFIG_CANBERRA
    int playing = 0;
    if (event_ctx && (ca_context_playing(event_ctx, event_play_id, &playing) != CA_SUCCESS || !playing)) {
        ca_context_destroy(event_ctx);
        event_ctx = NULL;
    }
#endif
}
