/* The sender protocol (extdisplay-protocol.h). Runs in extdisplay-worker for anything
 * the peer sent; the receiver itself only formats its own messages. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* memmem */
#endif
#include "extdisplay-protocol.h"
#include "base.h"
#include "file-io.h"
#include "json-helpers.h"
#include <arpa/inet.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int extdisplay_dimensions(uint32_t w, uint32_t h, size_t *bytes)
{
    if (!w || !h || w > EXTDISPLAY_DIM_MAX || h > EXTDISPLAY_DIM_MAX || (uint64_t)w * h > EXTDISPLAY_PIXELS_MAX) return -1;
    if (bytes) *bytes = (size_t)w * h * 4;
    return 0;
}

size_t extdisplay_annex_b_next(const unsigned char *s, size_t n, size_t *end)
{
    for (size_t i = *end + 2; i < n; i++) {
        if (s[i] != 1 || s[i - 1] || s[i - 2]) continue;
        *end = i + 1;
        return i - (i >= 3 && !s[i - 3] ? 3 : 2);
    }
    *end = n;
    return n;
}

int extdisplay_annex_b(const unsigned char *s, size_t n)
{
    if (!s || n < 5 || n > EXTDISPLAY_WIRE_MAX || memcmp(s, "\0\0\0\1", 4) != 0) return -1;
    /* Emulation prevention leaves 00 00 01 only in start codes: each must be long. */
    size_t end = 4;
    for (size_t start; (start = extdisplay_annex_b_next(s, n, &end)) < n;)
        if (end - start != 4) return -1;
    return 0;
}

void extdisplay_parser_clear(struct extdisplay_parser *p)
{
    free(p->payload);
    memset(p, 0, sizeof *p);
}

int extdisplay_parser_feed(struct extdisplay_parser *p, const void *buffer, size_t n, extdisplay_frame_fn receive, void *opaque)
{
    const unsigned char *s = buffer;
    size_t max = p->limit && p->limit < EXTDISPLAY_WIRE_MAX ? p->limit : EXTDISPLAY_WIRE_MAX;
    if (p->failed || (!buffer && n) || !receive) return -1;
    while (n) {
        struct base_be_framer *f = &p->frame;
        size_t want = base_be_frame_want(f), take = want < n ? want : n;
        /* Only a payload split across feeds needs owned storage. */
        const unsigned char *payload = s;
        if (!f->size) memcpy(p->header + f->used, s, take);
        else if (p->payload || take < want) {
            if (!p->payload && !(p->payload = malloc(f->size - sizeof p->header))) goto fail;
            memcpy(p->payload + (f->used - sizeof p->header), s, take);
            payload = p->payload;
        }
        int done = base_be_frame_take(f, p->header, take, 1, max);
        if (done < 0) goto fail;
        s += take;
        n -= take;
        if (done) {
            int r = receive(opaque, payload, f->size - sizeof p->header);
            free(p->payload);
            p->payload = NULL;
            *f = (struct base_be_framer){0};
            if (r < 0) goto fail;
            if (r > 0) return r;
        }
    }
    return 0;
fail:
    free(p->payload);
    p->payload = NULL;
    p->failed = 1;
    return -1;
}

ssize_t extdisplay_frame_printf(void *out, size_t size, const char *format, ...)
{
    unsigned char *frame = out;
    va_list ap;
    if (size <= sizeof(uint32_t)) return -1;
    va_start(ap, format);
    int n = vsnprintf((char *)frame + sizeof(uint32_t), size - sizeof(uint32_t), format, ap);
    va_end(ap);
    if (n <= 0 || (size_t)n >= size - sizeof(uint32_t) || (size_t)n > EXTDISPLAY_WIRE_MAX) return -1;
    const uint32_t header = htonl((uint32_t)n);
    memcpy(frame, &header, sizeof header);
    return (ssize_t)(sizeof header + (size_t)n);
}

int extdisplay_tx_push(struct base_tx_queue *q, const void *data, size_t len, size_t max, unsigned tag)
{
    if (!len || len > max || len > EXTDISPLAY_WIRE_MAX) { errno = EMSGSIZE; return -1; }
    const uint32_t header = htonl((uint32_t)len);
    return base_tx_push(q, &header, sizeof header, data, len, tag);
}

int extdisplay_parser_eof(const struct extdisplay_parser *p)
{
    return !p->failed && !p->frame.used ? 0 : -1;
}

/* Required capabilities come first; the others carry negotiated bits. */
static const struct { const char *name; uint32_t bit; } inputs[] = {
    { "key", 0 }, { "button", 0 }, { "cancel", 0 }, { "pointer", 0 }, { "scroll", 0 },
    { EXTDISPLAY_CAP_TOUCH_NAME, EXTDISPLAY_INPUT_TOUCH },
    { EXTDISPLAY_CAP_TABLET_NAME, EXTDISPLAY_INPUT_TABLET },
    { EXTDISPLAY_CAP_CAPS_LOCK_NAME, EXTDISPLAY_INPUT_CAPS_LOCK },
    { EXTDISPLAY_CAP_SCREEN_STATE_NAME, EXTDISPLAY_INPUT_SCREEN_STATE },
    { EXTDISPLAY_CAP_MOTION_NAME, EXTDISPLAY_INPUT_MOTION },
    { EXTDISPLAY_CAP_GAMEPAD_NAME, EXTDISPLAY_INPUT_GAMEPAD },
    { EXTDISPLAY_CAP_POINTER_LOCK_NAME, EXTDISPLAY_INPUT_POINTER_LOCK },
    { EXTDISPLAY_CAP_GESTURE_NAME, EXTDISPLAY_INPUT_GESTURE },
};

int extdisplay_input_caps(struct json_object *o, uint32_t *caps_out)
{
    struct json_object *v = jobj_arr(o, "input");
    if (!v || json_object_array_length(v) > 16) return -1;
    unsigned seen = 0;
    uint32_t extra = 0;
    for (size_t i = 0; i < json_object_array_length(v); i++) {
        const char *name = jobj_str_strict(json_object_array_get_idx(v, i), NULL);
        if (!name) return -1;
        for (size_t k = 0; k < sizeof inputs / sizeof inputs[0]; k++) {
            if (strcmp(name, inputs[k].name)) continue;
            seen |= 1u << k;
            extra |= inputs[k].bit;
            break;
        }
    }
    for (size_t k = 0; k < sizeof inputs / sizeof inputs[0]; k++)
        if (!inputs[k].bit && !(seen & (1u << k))) return -1;
    *caps_out = extra;
    return 0;
}

struct json_object *extdisplay_json_control(const void *data, size_t n)
{
    const char *s = data;
    return s && n && n <= EXTDISPLAY_CONTROL_MAX && s[0] == '{' && !memchr(s, 0, n) ? jobj_parse_strict(s, n, 16, 1) : NULL;
}

int extdisplay_hello_input_caps(const char *s, size_t n, uint32_t *caps)
{
    struct json_object *o = extdisplay_json_control(s, n);
    if (!o) return -1;
    const char *type = jobj_str_strict(o, "type");
    int r = type && strcmp(type, "hello") == 0 ? extdisplay_input_caps(o, caps) : -1;
    json_object_put(o);
    return r;
}

/* Decoder requirements per wire profile and mode. Automatic mode offers
 * software H.264 even with VA-API, but no software HEVC profiles in that
 * case. Legacy "hevc" may result in 4:4:4, never offered to 4:2:0-only GPUs. */
enum video_mode { AUTO_SW, AUTO_HW, ONLY_SW, ONLY_HW };
static const struct {
    const char *name;
    enum extdisplay_codec codec;
    uint32_t bit, need[4]; /* Worker bits: software H.264/HEVC, hardware H.264/HEVC420/HEVC444. */
} codecs[] = {
    { "h264",    EXTDISPLAY_CODEC_H264, EXTDISPLAY_VCAP_H264,    { 1, 1,     1, 1 | 4 } },
    { "hevc",    EXTDISPLAY_CODEC_HEVC, EXTDISPLAY_VCAP_HEVC,    { 0, 2 | 16, 2, 2 | 16 } },
    { "hevc420", EXTDISPLAY_CODEC_HEVC, EXTDISPLAY_VCAP_HEVC420, { 2, 2 | 8,  2, 2 | 8 } },
    { "hevc444", EXTDISPLAY_CODEC_HEVC, EXTDISPLAY_VCAP_HEVC444, { 0, 2 | 16, 2, 2 | 16 } },
};

int extdisplay_control_parse(const unsigned char *s, size_t n, struct extdisplay_control *out)
{
    memset(out, 0, sizeof *out);
    if (!s || !n || n > EXTDISPLAY_WIRE_MAX) return -1;
    /* OpenDisplay's demux (its section 4), kept in this one place. */
    if (s[0] != '{' || n > EXTDISPLAY_CONTROL_MAX || memchr(s, 0, n)) {
        /* OpenDisplay's optional telemetry ({"cap":..,"snd":..}) before the first
         * start code: printable ASCII, skipped, never parsed. */
        size_t i = 0;
        if (s[0] == '{') {
            while (i < n && i < EXTDISPLAY_PREFIX_MAX && s[i] != 0) {
                if (s[i] < 0x20 || s[i] > 0x7e) return -1;
                i++;
            }
            if (i == 0 || i >= n || s[i - 1] != '}') return -1;
        }
        if (extdisplay_annex_b(s + i, n - i) < 0) return -1;
        out->video_offset = i;
        out->type = EXTDISPLAY_MSG_VIDEO;
        return 0;
    }
    struct json_object *o = jobj_parse_strict((const char *)s, n, 16, 1);
    if (!o) return -1;
    int r = -1;
    const char *name = jobj_str_strict(o, "type");
    if (!name) goto done;
    static const char *const names[] = {
        [EXTDISPLAY_MSG_WELCOME] = "welcome", [EXTDISPLAY_MSG_CONFIG] = "streamConfig",
        [EXTDISPLAY_MSG_PING] = "ping", [EXTDISPLAY_MSG_PONG] = "pong",
        [EXTDISPLAY_MSG_CLOSING] = "closing", [EXTDISPLAY_MSG_CAPS_LOCK_STATE] = "capsLockState",
        [EXTDISPLAY_MSG_CAPS_LOCK_TOGGLE] = "capsLockToggle", [EXTDISPLAY_MSG_SCREEN_STATE] = "screenState",
        [EXTDISPLAY_MSG_POINTER_LOCK] = EXTDISPLAY_CAP_POINTER_LOCK_NAME,
        [EXTDISPLAY_MSG_RELEASE] = "release", [EXTDISPLAY_MSG_FRAME_SHOWN] = "frameShown",
    };
    enum extdisplay_message type = EXTDISPLAY_MSG_UNKNOWN;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (names[i] && !strcmp(name, names[i])) { type = (enum extdisplay_message)i; break; }
    switch (type) {
    case EXTDISPLAY_MSG_WELCOME: {
        struct json_object *v = jobj_get(o, "extended");
        if (jobj_int_range(o, "locachy", EXTDISPLAY_SENDER_VERSION, EXTDISPLAY_SENDER_VERSION, NULL) < 0 ||
            !json_object_is_type(v, json_type_boolean) || !json_object_get_boolean(v) ||
            extdisplay_input_caps(o, &out->input_caps) < 0) goto done;
        break;
    }
    case EXTDISPLAY_MSG_CONFIG: {
        int64_t w, h, fps;
        if (jobj_int_range(o, "width", 1, EXTDISPLAY_DIM_MAX, &w) < 0 || jobj_int_range(o, "height", 1, EXTDISPLAY_DIM_MAX, &h) < 0 ||
            jobj_int_range(o, "framesPerSecond", 1, EXTDISPLAY_FPS_MAX, &fps) < 0 ||
            extdisplay_dimensions((uint32_t)w, (uint32_t)h, NULL) < 0 || !(name = jobj_str_strict(o, "codec")))
            goto done;
        for (size_t i = 0; i < sizeof codecs / sizeof codecs[0]; i++)
            if (!strcmp(name, codecs[i].name)) { out->codec = codecs[i].codec; break; }
        if (out->codec == EXTDISPLAY_CODEC_NONE) goto done;
        out->width = (uint32_t)w;
        out->height = (uint32_t)h;
        out->fps = (uint32_t)fps;
        break;
    }
    case EXTDISPLAY_MSG_PING: case EXTDISPLAY_MSG_PONG:
        /* Present (a JSON null too): an integer. */
        if (json_object_object_get_ex(o, "t", NULL) && jobj_int_range(o, "t", 0, INT64_MAX, &out->timestamp) < 0) goto done;
        break;
    case EXTDISPLAY_MSG_CAPS_LOCK_STATE: case EXTDISPLAY_MSG_SCREEN_STATE: case EXTDISPLAY_MSG_POINTER_LOCK: {
        /* Two keys: the type and one absolute boolean. */
        const char *field = type == EXTDISPLAY_MSG_SCREEN_STATE ? "on" :
                            type == EXTDISPLAY_MSG_POINTER_LOCK ? "locked" : "caps";
        struct json_object *v = jobj_get(o, field);
        if (!json_object_is_type(v, json_type_boolean) || json_object_object_length(o) != 2) goto done;
        *(type == EXTDISPLAY_MSG_SCREEN_STATE ? &out->screen_on :
          type == EXTDISPLAY_MSG_POINTER_LOCK ? &out->pointer_locked : &out->caps_lock) = json_object_get_boolean(v);
        break;
    }
    case EXTDISPLAY_MSG_CAPS_LOCK_TOGGLE: case EXTDISPLAY_MSG_RELEASE: case EXTDISPLAY_MSG_FRAME_SHOWN:
        if (json_object_object_length(o) != 1) goto done;
        break;
    default:
        break;
    }
    out->type = type;
    r = 0;
done:
    json_object_put(o);
    return r;
}

static int __attribute__((format(printf, 3, 4))) format_json(char *s, size_t size, const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    int n = vsnprintf(s, size, format, ap);
    va_end(ap);
    return n >= 0 && (size_t)n < size ? n : -1;
}

static int within(double value, double min, double max) { return value >= min && value <= max; }

uint32_t extdisplay_select_video_caps(uint32_t worker_caps, const char *decode_mode)
{
    enum video_mode mode = decode_mode && !strcmp(decode_mode, "sw") ? ONLY_SW :
                           decode_mode && !strcmp(decode_mode, "hw") ? ONLY_HW :
                           worker_caps & (4u | 8u | 16u) ? AUTO_HW : AUTO_SW;
    uint32_t out = 0;
    for (size_t i = 0; i < sizeof codecs / sizeof codecs[0]; i++) {
        uint32_t need = codecs[i].need[mode];
        if (need && (worker_caps & need) == need) out |= codecs[i].bit;
    }
    if (mode == AUTO_HW && (worker_caps & 4u)) out |= EXTDISPLAY_VCAP_H264;
    return out;
}

static size_t extdisplay_label(const char *text, char *out, size_t size)
{
    size_t used = 0;
    if (!out || !size) return 0;
    for (const unsigned char *p = (const unsigned char *)text; p && *p && used + 1 < size; p++) {
        if (*p < 0x20 || *p > 0x7e || *p == '"' || *p == '\\') continue;
        if (*p != ' ' || (used && out[used - 1] != ' ')) out[used++] = (char)*p;
    }
    if (used && out[used - 1] == ' ') used--;
    out[used] = '\0';
    return used;
}

size_t extdisplay_host_name(char *out, size_t size)
{
    char host[EXTDISPLAY_HOST_NAME_MAX + 1] = "";
    if (gethostname(host, sizeof host) == 0) host[sizeof host - 1] = '\0';
    if (!host[0] || !strcmp(host, "(none)") || !strcmp(host, "localhost"))
        base_read_attr("/etc", NULL, "hostname", host, sizeof host);
    return extdisplay_label(host, out, size);
}

int extdisplay_input_names(char *out, size_t size, uint32_t caps)
{
    size_t used = 0;
    for (size_t i = 0; i < sizeof inputs / sizeof *inputs; i++) {
        if (inputs[i].bit && !(caps & inputs[i].bit)) continue;
        int n = format_json(out + used, size - used, "%s\"%s\"", used ? "," : "", inputs[i].name);
        if (n < 0) return -1;
        used += (size_t)n;
    }
    return (int)used;
}

int extdisplay_hello_full(char *s, size_t size, uint32_t w, uint32_t h, double scale, uint32_t fps,
                    uint32_t video_caps, const char *host, const char *model, uint32_t input_caps)
{
    if (extdisplay_dimensions(w, h, NULL) < 0 || !within(scale, 0.5, 4) || !fps || fps > EXTDISPLAY_FPS_MAX ||
        !video_caps) return -1;
    char extra[192] = "", input[192] = "", vcaps[512] = "";
    const struct { const char *key, *value; } labels[] = { { "host", host }, { "model", model } };
    size_t epos = 0;
    for (size_t i = 0; i < sizeof labels / sizeof labels[0]; i++) {
        char safe[EXTDISPLAY_HOST_NAME_MAX];
        if (!extdisplay_label(labels[i].value, safe, sizeof safe)) continue;
        int n = format_json(extra + epos, sizeof extra - epos, ",\"%s\":\"%s\"", labels[i].key, safe);
        if (n < 0) return -1;
        epos += (size_t)n;
    }
    size_t vpos = 0;
    for (size_t i = 0; i < sizeof codecs / sizeof codecs[0]; i++) {
        if (!(video_caps & codecs[i].bit)) continue;
        int added = format_json(vcaps + vpos, sizeof vcaps - vpos,
            "%s{\"codec\":\"%s\",\"maxWidth\":%u,\"maxHeight\":%u,\"maxFrameRate\":%u}",
            vpos ? "," : "", codecs[i].name, EXTDISPLAY_DIM_MAX, EXTDISPLAY_DIM_MAX, fps);
        if (added < 0) return -1;
        vpos += (size_t)added;
    }
    if (!vpos) return -1;
    if (extdisplay_input_names(input, sizeof input, input_caps) < 0) return -1;
    return format_json(s, size,
        "{\"type\":\"hello\",\"pv\":3,\"locachy\":%d,\"device\":\"LOCachy\",\"extendedOnly\":true,\"frameAck\":true%s,"
        "\"pixelsWide\":%u,\"pixelsHigh\":%u,\"scale\":%.3f,"
        "\"panel\":{\"pixelsWide\":%u,\"pixelsHigh\":%u,\"scale\":%.3f},"
        "\"displayMaxFrameRate\":%u,\"maxEncodeWide\":%u,\"maxEncodeHigh\":%u,"
        "\"videoCaps\":[%s],\"input\":[%s]}",
        EXTDISPLAY_SENDER_VERSION, extra, w, h, scale, w, h, scale, fps, EXTDISPLAY_DIM_MAX, EXTDISPLAY_DIM_MAX,
        vcaps, input);
}

int extdisplay_touch_frame_add(struct extdisplay_touch_frame *f, int32_t id, enum extdisplay_touch_state state,
                               double x, double y, double xmm, double ymm)
{
    if (!f || f->count >= EXTDISPLAY_TOUCH_POINTS_MAX) return -1;
    f->points[f->count++] = (struct extdisplay_touch_point){ .id = id, .state = state, .x = x, .y = y, .xmm = xmm, .ymm = ymm };
    return 0;
}

int extdisplay_input_json(char *s, size_t size, enum extdisplay_ipc_op *op, const struct extdisplay_input_event *e)
{
    if (!s || !size || !e) return -1;
    int n, motion = 0;
    switch (e->kind) {
    case EXTDISPLAY_INPUT_EVENT_KEY: {
        uint32_t device = e->key.device, code = e->key.code, sym = e->key.sym, mods = e->key.mods, locks = e->key.locks;
        int state = e->key.state;
        if (!device || code > 767 || state < 0 || state > 2 || mods > 127 || locks > 3) return -1;
        n = format_json(s, size,
            "{\"type\":\"key\",\"device\":%u,\"code\":%u,\"keysym\":%u,\"modifiers\":%u,\"locks\":%u,"
            "\"state\":%d,\"mapping\":\"logical\"}", device, code, sym, mods, locks, state);
        break;
    }
    case EXTDISPLAY_INPUT_EVENT_BUTTON: case EXTDISPLAY_INPUT_EVENT_POINTER: {
        motion = e->kind == EXTDISPLAY_INPUT_EVENT_POINTER;
        double x = motion ? e->pointer.x : e->button.x, y = motion ? e->pointer.y : e->button.y;
        if (!within(x, 0, 1) || !within(y, 0, 1)) return -1;
        if (!motion) {
            if (e->button.code < 272 || e->button.code > 279 || (unsigned)e->button.pressed > 1) return -1;
            n = format_json(s, size, "{\"type\":\"button\",\"button\":%u,\"state\":%d,\"x\":%.6f,\"y\":%.6f}",
                            e->button.code, e->button.pressed, x, y);
        } else if (e->pointer.delta) {
            double dx = e->pointer.dx, dy = e->pointer.dy;
            if (!within(dx, -16384, 16384) || !within(dy, -16384, 16384)) return -1;
            n = format_json(s, size, "{\"type\":\"pointer\",\"x\":%.6f,\"y\":%.6f,\"dx\":%.4f,\"dy\":%.4f}", x, y, dx, dy);
        } else n = format_json(s, size, "{\"type\":\"pointer\",\"x\":%.6f,\"y\":%.6f}", x, y);
        break;
    }
    case EXTDISPLAY_INPUT_EVENT_SCROLL: {
        double dx = e->scroll.dx, dy = e->scroll.dy;
        int phase = e->scroll.phase, source = e->scroll.source, edge = e->scroll.edge;
        _Static_assert((int)EXTDISPLAY_EDGE_NONE == (int)POINTER_EDGE_NONE &&
                       (int)EXTDISPLAY_EDGE_BOTTOM == (int)POINTER_EDGE_BOTTOM,
                       "scroll edge enum must match base.h");
        static const char *const edge_fields[] = {
            [EXTDISPLAY_EDGE_NONE] = "", [EXTDISPLAY_EDGE_LEFT] = ",\"edge\":\"left\"", [EXTDISPLAY_EDGE_RIGHT] = ",\"edge\":\"right\"",
            [EXTDISPLAY_EDGE_TOP] = ",\"edge\":\"top\"", [EXTDISPLAY_EDGE_BOTTOM] = ",\"edge\":\"bottom\"",
        };
        if (!within(dx, -100000, 100000) || !within(dy, -100000, 100000) ||
            phase < EXTDISPLAY_PHASE_NONE || phase > EXTDISPLAY_PHASE_CANCEL ||
            source < EXTDISPLAY_SOURCE_NONE || source > EXTDISPLAY_SOURCE_TOUCH ||
            edge < EXTDISPLAY_EDGE_NONE || edge > EXTDISPLAY_EDGE_BOTTOM) return -1;
        if (edge != EXTDISPLAY_EDGE_NONE && (phase != EXTDISPLAY_PHASE_BEGIN || source != EXTDISPLAY_SOURCE_FINGER || dx || dy)) return -1;
        motion = phase == EXTDISPLAY_PHASE_UPDATE;
        n = format_json(s, size, "{\"type\":\"scroll\",\"dx\":%.4f,\"dy\":%.4f,\"phase\":%d,\"source\":%d%s}",
                           dx == 0 ? 0.0 : dx, dy == 0 ? 0.0 : dy, phase, source, edge_fields[edge]);
        break;
    }
    case EXTDISPLAY_INPUT_EVENT_TABLET: {
        const struct pointer_raw_event *event = e->tablet.event;
        double x = e->tablet.x, y = e->tablet.y;
        static const char *const tools[] = {
            [POINTER_TOOL_OTHER] = "other", [POINTER_TOOL_PEN] = "pen", [POINTER_TOOL_ERASER] = "eraser",
            [POINTER_TOOL_BRUSH] = "brush", [POINTER_TOOL_PENCIL] = "pencil", [POINTER_TOOL_AIRBRUSH] = "airbrush",
            [POINTER_TOOL_LENS] = "lens", [POINTER_TOOL_MOUSE] = "mouse",
        };
        if (!event || !within(x, 0, 1) || !within(y, 0, 1)) return -1;
        if (x == 0) x = 0.0;
        if (y == 0) y = 0.0;
        uint32_t buttons = event->buttons, button = event->button;
        double pressure = event->pressure == 0 ? 0.0 : event->pressure;
        switch (event->kind) {
        case POINTER_RAW_TABLET_PROXIMITY:
            if ((unsigned)event->tool >= sizeof tools / sizeof *tools || !tools[event->tool]) return -1;
            n = format_json(s, size, "{\"type\":\"tablet\",\"event\":\"proximity\",\"in\":%s,\"tool\":\"%s\",\"id\":%llu,\"caps\":%u,"
                            "\"x\":%.6f,\"y\":%.6f}", event->proximity_in ? "true" : "false", tools[event->tool],
                            (unsigned long long)(event->serial ? event->serial : event->tool_id), event->caps, x, y);
            break;
        case POINTER_RAW_TABLET_AXIS: {
            double tx = event->tilt_x, ty = event->tilt_y, d = event->distance, r = event->rotation;
            if (!within(pressure, 0, 1) || !within(d, 0, 1) || !within(tx, -90, 90) ||
                !within(ty, -90, 90) || !within(r, -360, 360) || buttons > 0xffu) return -1;
            n = format_json(s, size, "{\"type\":\"tablet\",\"event\":\"axis\",\"x\":%.6f,\"y\":%.6f,\"pressure\":%.4f,"
                            "\"tiltX\":%.1f,\"tiltY\":%.1f,\"distance\":%.4f,\"rotation\":%.1f,\"buttons\":%u}",
                            x, y, pressure, tx == 0 ? 0.0 : tx, ty == 0 ? 0.0 : ty,
                            d == 0 ? 0.0 : d, r == 0 ? 0.0 : r, buttons);
            break;
        }
        case POINTER_RAW_TABLET_TIP:
            if ((unsigned)event->tip_down > 1 || !within(pressure, 0, 1) || buttons > 0xffu) return -1;
            n = format_json(s, size, "{\"type\":\"tablet\",\"event\":\"tip\",\"down\":%s,"
                            "\"x\":%.6f,\"y\":%.6f,\"pressure\":%.4f,\"buttons\":%u}",
                            event->tip_down ? "true" : "false", x, y, pressure, buttons);
            break;
        case POINTER_RAW_TABLET_BUTTON:
            if (button < 0x100 || button > 0x2ff || (unsigned)event->button_state > 1 || buttons > 0xffu) return -1;
            n = format_json(s, size, "{\"type\":\"tablet\",\"event\":\"button\",\"button\":%u,\"state\":%d,"
                            "\"x\":%.6f,\"y\":%.6f,\"buttons\":%u}", button, event->button_state, x, y, buttons);
            break;
        default:
            return -1;
        }
        motion = event->kind == POINTER_RAW_TABLET_AXIS;
        break;
    }
    case EXTDISPLAY_INPUT_EVENT_TOUCH: {
        const struct extdisplay_touch_point *points = e->touch.points;
        size_t count = e->touch.count;
        static const char *const state_names[] = { "down", "move", "up", "cancel" };
        if (!points || !count || count > EXTDISPLAY_TOUCH_POINTS_MAX) return -1;
        n = format_json(s, size, "{\"type\":\"touch\",\"phase\":\"frame\",\"points\":[");
        if (n < 0) return -1;
        size_t used = (size_t)n;
        int all_move = 1;
        for (size_t i = 0; i < count; i++) {
            const struct extdisplay_touch_point *p = &points[i];
            if (p->id < 0 || p->id >= (int32_t)EXTDISPLAY_TOUCH_POINTS_MAX || (unsigned)p->state > EXTDISPLAY_TOUCH_CANCEL ||
                !within(p->x, 0, 1) || !within(p->y, 0, 1) || !within(p->xmm, -10000, 10000) || !within(p->ymm, -10000, 10000)) return -1;
            all_move &= p->state == EXTDISPLAY_TOUCH_MOVE;
            n = format_json(s + used, size - used,
                "%s{\"id\":%d,\"state\":\"%s\",\"x\":%.6f,\"y\":%.6f,\"xmm\":%.1f,\"ymm\":%.1f}",
                i ? "," : "", (int)p->id, state_names[p->state], (p->x == 0 ? 0.0 : p->x), (p->y == 0 ? 0.0 : p->y),
                (p->xmm == 0 ? 0.0 : p->xmm), (p->ymm == 0 ? 0.0 : p->ymm));
            if (n < 0) return -1;
            used += (size_t)n;
        }
        n = format_json(s + used, size - used, "]}");
        if (n < 0) return -1;
        motion = all_move;
        n += (int)used;
        break;
    }
    case EXTDISPLAY_INPUT_EVENT_GESTURE: {
        const struct pointer_raw_event *gesture = e->gesture;
        if (!gesture) return -1;
        int f = gesture->gesture_fingers, p = gesture->gesture_phase;
        double dx = gesture->dx == 0 ? 0.0 : gesture->dx, dy = gesture->dy == 0 ? 0.0 : gesture->dy;
        double angle = gesture->angle == 0 ? 0.0 : gesture->angle, scale = gesture->scale;
        int pinch = gesture->kind == POINTER_RAW_GESTURE_PINCH;
        int moving = pinch || gesture->kind == POINTER_RAW_GESTURE_SWIPE;
        if (f > 5 || (moving && (f < (pinch ? 2 : 3) || p < EXTDISPLAY_PHASE_BEGIN || p > EXTDISPLAY_PHASE_CANCEL ||
                                !within(dx, -16384, 16384) || !within(dy, -16384, 16384) ||
                                (p != EXTDISPLAY_PHASE_UPDATE && (dx || dy))))) return -1;
        if (moving) {
            if (pinch) {
                if (!within(scale, 0.01, 100.0) || !within(angle, -360.0, 360.0) ||
                    (p == EXTDISPLAY_PHASE_BEGIN && !within(scale, 0.999999, 1.000001)) ||
                    (p != EXTDISPLAY_PHASE_UPDATE && angle)) return -1;
                n = format_json(s, size, "{\"type\":\"gesture\",\"kind\":\"pinch\",\"fingers\":%d,\"phase\":%d,"
                               "\"scale\":%.4f,\"angle\":%.3f,\"dx\":%.4f,\"dy\":%.4f}", f, p, scale, angle, dx, dy);
            } else n = format_json(s, size, "{\"type\":\"gesture\",\"kind\":\"swipe\",\"fingers\":%d,\"phase\":%d,"
                                   "\"dx\":%.4f,\"dy\":%.4f}", f, p, dx, dy);
        } else {
            static const struct { const char *kind, *field; int fingers, min, max; } steps[] = {
                { "hold", "phase", 1, EXTDISPLAY_PHASE_BEGIN, EXTDISPLAY_PHASE_CANCEL },
                { "tap", "count", 2, 1, 3 }, { "press", "state", 3, 0, 1 },
            };
            unsigned k = (unsigned)gesture->kind - POINTER_RAW_GESTURE_HOLD;
            int value = k ? gesture->gesture_count : p;
            if (k >= sizeof steps / sizeof *steps || f < steps[k].fingers || value < steps[k].min ||
                value > steps[k].max || (!k && p == EXTDISPLAY_PHASE_UPDATE)) return -1;
            n = format_json(s, size, "{\"type\":\"gesture\",\"kind\":\"%s\",\"fingers\":%d,\"%s\":%d}",
                            steps[k].kind, f, steps[k].field, value);
        }
        motion = moving && p == EXTDISPLAY_PHASE_UPDATE;
        break;
    }
    default: return -1;
    }
    if (n >= 0 && op) *op = motion ? EXTDISPLAY_IPC_INPUT_MOTION : EXTDISPLAY_IPC_INPUT;
    return n;
}
