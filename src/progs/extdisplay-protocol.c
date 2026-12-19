/* The sender protocol (extdisplay-protocol.h). Runs in extdisplay-worker for anything
 * the peer sent; the receiver itself only formats its own messages. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* memmem */
#endif
#include "extdisplay-protocol.h"
#include "file-io.h"
#include "json-helpers.h"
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

int extdisplay_annex_b(const unsigned char *s, size_t n)
{
    if (!s || n < 5 || n > EXTDISPLAY_WIRE_MAX || memcmp(s, "\0\0\0\1", 4) != 0) return -1;
    /* Emulation prevention leaves 00 00 01 only in start codes: each must
     * be the long form. */
    for (size_t i = 4; i + 2 < n; i++) {
        if (s[i] == 0 && s[i + 1] == 0 && s[i + 2] == 1 && s[i - 1] != 0) return -1;
    }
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
    if (p->failed || (!buffer && n) || !receive) return -1;
    while (n) {
        if (p->header_used < 4) {
            p->header[p->header_used++] = *s++;
            n--;
            if (p->header_used < 4) continue;
            p->size = (uint32_t)p->header[0] << 24 | (uint32_t)p->header[1] << 16 |
                      (uint32_t)p->header[2] << 8 | p->header[3];
            if (!p->size || p->size > EXTDISPLAY_WIRE_MAX || !(p->payload = malloc(p->size))) goto fail;
        }
        size_t take = p->size - p->used;
        if (take > n) take = n;
        memcpy(p->payload + p->used, s, take);
        p->used += take;
        s += take;
        n -= take;
        if (p->used == p->size) {
            int r = receive(opaque, p->payload, p->size);
            free(p->payload);
            p->payload = NULL;
            p->size = 0;
            p->used = p->header_used = 0;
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

int extdisplay_parser_eof(const struct extdisplay_parser *p)
{
    return !p->failed && !p->header_used && !p->used ? 0 : -1;
}

/* Required capabilities come first; the others carry negotiated bits. */
static const struct { const char *name; uint32_t bit; } inputs[] = {
    { "key", 0 }, { "button", 0 }, { "cancel", 0 }, { "pointer", 0 }, { "scroll", 0 },
    { EXTDISPLAY_CAP_TOUCH_NAME, EXTDISPLAY_INPUT_TOUCH },
    { EXTDISPLAY_CAP_TABLET_NAME, EXTDISPLAY_INPUT_TABLET },
    { EXTDISPLAY_CAP_CAPS_LOCK_NAME, EXTDISPLAY_INPUT_CAPS_LOCK },
    { EXTDISPLAY_CAP_SCREEN_STATE_NAME, EXTDISPLAY_INPUT_SCREEN_STATE },
};

static int input_capabilities(struct json_object *o, uint32_t *caps_out)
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

int extdisplay_hello_input_caps(const char *s, size_t n, uint32_t *caps)
{
    if (!s || !n || n > EXTDISPLAY_CONTROL_MAX || s[0] != '{' || memchr(s, 0, n)) return -1;
    struct json_object *o = jobj_parse_strict(s, n, 16, 1);
    if (!o) return -1;
    const char *type = jobj_str_strict(o, "type");
    int r = type && strcmp(type, "hello") == 0 ? input_capabilities(o, caps) : -1;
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
    struct json_object *v;
    if (!name) goto done;
    static const char *const names[] = {
        [EXTDISPLAY_MSG_WELCOME] = "welcome", [EXTDISPLAY_MSG_CONFIG] = "streamConfig",
        [EXTDISPLAY_MSG_PING] = "ping", [EXTDISPLAY_MSG_PONG] = "pong",
        [EXTDISPLAY_MSG_CLOSING] = "closing", [EXTDISPLAY_MSG_CAPS_LOCK_STATE] = "capsLockState",
        [EXTDISPLAY_MSG_CAPS_LOCK_TOGGLE] = "capsLockToggle", [EXTDISPLAY_MSG_SCREEN_STATE] = "screenState",
        [EXTDISPLAY_MSG_RELEASE] = "release", [EXTDISPLAY_MSG_FRAME_SHOWN] = "frameShown",
    };
    enum extdisplay_message type = EXTDISPLAY_MSG_UNKNOWN;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (names[i] && !strcmp(name, names[i])) { type = (enum extdisplay_message)i; break; }
    switch (type) {
    case EXTDISPLAY_MSG_WELCOME: {
        v = jobj_get(o, "extended");
        if (jobj_int_range(o, "locachy", EXTDISPLAY_SENDER_VERSION, EXTDISPLAY_SENDER_VERSION, NULL) < 0 ||
            !json_object_is_type(v, json_type_boolean) || !json_object_get_boolean(v) ||
            input_capabilities(o, &out->input_caps) < 0) goto done;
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
    case EXTDISPLAY_MSG_CAPS_LOCK_STATE: case EXTDISPLAY_MSG_SCREEN_STATE: {
        /* Two keys: the type and one absolute boolean. */
        int screen = type == EXTDISPLAY_MSG_SCREEN_STATE;
        if (!json_object_is_type(v = jobj_get(o, screen ? "on" : "caps"), json_type_boolean) ||
            json_object_object_length(o) != 2) goto done;
        *(screen ? &out->screen_on : &out->caps_lock) = json_object_get_boolean(v);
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

size_t extdisplay_label(const char *text, char *out, size_t size)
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

int extdisplay_hello_full(char *s, size_t size, uint32_t w, uint32_t h, double scale,
                    uint32_t video_caps, const char *host, const char *model, uint32_t input_caps)
{
    if (extdisplay_dimensions(w, h, NULL) < 0 || !within(scale, 0.5, 4) ||
        !video_caps) return -1;
    char extra[192] = "", input[160] = "", vcaps[512] = "";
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
            "%s{\"codec\":\"%s\",\"maxWidth\":%u,\"maxHeight\":%u,\"maxFrameRate\":%d}",
            vpos ? "," : "", codecs[i].name, EXTDISPLAY_DIM_MAX, EXTDISPLAY_DIM_MAX, EXTDISPLAY_FPS_MAX);
        if (added < 0) return -1;
        vpos += (size_t)added;
    }
    if (!vpos) return -1;
    size_t ipos = 0;
    for (size_t i = 0; i < sizeof inputs / sizeof inputs[0]; i++) {
        if (inputs[i].bit && !(input_caps & inputs[i].bit)) continue;
        int n = format_json(input + ipos, sizeof input - ipos, "%s\"%s\"", ipos ? "," : "", inputs[i].name);
        if (n < 0) return -1;
        ipos += (size_t)n;
    }
    return format_json(s, size,
        "{\"type\":\"hello\",\"pv\":3,\"locachy\":%d,\"device\":\"LOCachy\",\"extendedOnly\":true,\"frameAck\":true%s,"
        "\"pixelsWide\":%u,\"pixelsHigh\":%u,\"scale\":%.3f,"
        "\"panel\":{\"pixelsWide\":%u,\"pixelsHigh\":%u,\"scale\":%.3f},"
        "\"displayMaxFrameRate\":%d,\"maxEncodeWide\":%u,\"maxEncodeHigh\":%u,"
        "\"videoCaps\":[%s],\"input\":[%s]}",
        EXTDISPLAY_SENDER_VERSION, extra, w, h, scale, w, h, scale, EXTDISPLAY_FPS_MAX, EXTDISPLAY_DIM_MAX, EXTDISPLAY_DIM_MAX,
        vcaps, input);
}

int extdisplay_caps_lock_toggle_json(char *s, size_t size)
{
    return format_json(s, size, "{\"type\":\"capsLockToggle\"}");
}

int extdisplay_key_json(char *s, size_t size, uint32_t device, uint32_t code, uint32_t sym, uint32_t mods,
                 uint32_t locks, int state)
{
    if (!device || code > 767 || state < 0 || state > 2 || mods > 127 || locks > 3) return -1;
    return format_json(s, size,
        "{\"type\":\"key\",\"device\":%u,\"code\":%u,\"keysym\":%u,\"modifiers\":%u,\"locks\":%u,"
        "\"state\":%d,\"mapping\":\"logical\"}", device, code, sym, mods, locks, state);
}

int extdisplay_button_json(char *s, size_t size, uint32_t button, int pressed, double x, double y)
{
    if (button < 272 || button > 274 || (pressed != 0 && pressed != 1) || !within(x, 0, 1) || !within(y, 0, 1)) return -1;
    return format_json(s, size, "{\"type\":\"button\",\"button\":%u,\"state\":%d,\"x\":%.6f,\"y\":%.6f}",
                         button, pressed, x, y);
}

int extdisplay_pointer_input_json(char *s, size_t size, enum extdisplay_ipc_op *op,
                                  double x, double y, int delta, double dx, double dy)
{
    if (!within(x, 0, 1) || !within(y, 0, 1) ||
        (delta && (!within(dx, -16384, 16384) || !within(dy, -16384, 16384)))) return -1;
    if (op) *op = EXTDISPLAY_IPC_INPUT_MOTION;
    return delta ? format_json(s, size, "{\"type\":\"pointer\",\"x\":%.6f,\"y\":%.6f,\"dx\":%.4f,\"dy\":%.4f}", x, y, dx, dy)
                 : format_json(s, size, "{\"type\":\"pointer\",\"x\":%.6f,\"y\":%.6f}", x, y);
}

int extdisplay_pointer_json(char *s, size_t size, double x, double y)
{
    return extdisplay_pointer_input_json(s, size, NULL, x, y, 0, 0, 0);
}

int extdisplay_scroll_json(char *s, size_t size, enum extdisplay_ipc_op *op,
                           double dx, double dy, int phase, int source)
{
    if (!within(dx, -100000, 100000) || !within(dy, -100000, 100000) ||
        phase < EXTDISPLAY_PHASE_NONE || phase > EXTDISPLAY_PHASE_CANCEL || source < EXTDISPLAY_SOURCE_NONE || source > EXTDISPLAY_SOURCE_TOUCH) return -1;
    if (op) *op = phase == EXTDISPLAY_PHASE_UPDATE ? EXTDISPLAY_IPC_INPUT_MOTION : EXTDISPLAY_IPC_INPUT;
    return format_json(s, size, "{\"type\":\"scroll\",\"dx\":%.4f,\"dy\":%.4f,\"phase\":%d,\"source\":%d}",
                         dx, dy, phase, source);
}

int extdisplay_cancel_json(char *s, size_t size)
{
    return format_json(s, size, "{\"type\":\"cancel\",\"scope\":\"all\"}");
}

/* ---- tablet tools and multi-touch (peer capabilities "tablet" and "touch") ---- */

const char *extdisplay_tablet_tool_name(enum extdisplay_tablet_tool tool)
{
    static const char *const names[] = { "other", "pen", "eraser", "brush", "pencil", "airbrush", "lens", "mouse" };
    return (unsigned)tool < sizeof names / sizeof names[0] ? names[tool] : "other";
}

int extdisplay_tablet_proximity_json(char *s, size_t size, enum extdisplay_ipc_op *op,
                                     int in, enum extdisplay_tablet_tool tool,
                                     uint64_t id, uint32_t caps, double x, double y)
{
    if (!within(x, 0, 1) || !within(y, 0, 1) || (unsigned)tool > EXTDISPLAY_TOOL_MOUSE) return -1;
    if (op) *op = EXTDISPLAY_IPC_INPUT;
    return format_json(s, size,
        "{\"type\":\"tablet\",\"event\":\"proximity\",\"in\":%s,\"tool\":\"%s\",\"id\":%llu,\"caps\":%u,"
        "\"x\":%.6f,\"y\":%.6f}",
        in ? "true" : "false", extdisplay_tablet_tool_name(tool), (unsigned long long)id, caps,
        (x == 0 ? 0.0 : x), (y == 0 ? 0.0 : y));
}

int extdisplay_tablet_axis_json(char *s, size_t size, enum extdisplay_ipc_op *op,
                                double x, double y, double pressure,
                                double tilt_x, double tilt_y, double distance, double rotation,
                                uint32_t buttons)
{
    if (!within(x, 0, 1) || !within(y, 0, 1) || !within(pressure, 0, 1) || !within(distance, 0, 1) || !within(tilt_x, -90, 90) ||
        !within(tilt_y, -90, 90) || !within(rotation, -360, 360) || buttons > 0xffu) return -1;
    if (op) *op = EXTDISPLAY_IPC_INPUT_MOTION;
    return format_json(s, size,
        "{\"type\":\"tablet\",\"event\":\"axis\",\"x\":%.6f,\"y\":%.6f,\"pressure\":%.4f,"
        "\"tiltX\":%.1f,\"tiltY\":%.1f,\"distance\":%.4f,\"rotation\":%.1f,\"buttons\":%u}",
        (x == 0 ? 0.0 : x), (y == 0 ? 0.0 : y), (pressure == 0 ? 0.0 : pressure), (tilt_x == 0 ? 0.0 : tilt_x), (tilt_y == 0 ? 0.0 : tilt_y),
        (distance == 0 ? 0.0 : distance), (rotation == 0 ? 0.0 : rotation), buttons);
}

static int format_tablet_xy(char *s, size_t size, enum extdisplay_ipc_op *op,
                            const char *head, double x, double y, double pressure,
                            int has_pressure, uint32_t buttons)
{
    if (!within(x, 0, 1) || !within(y, 0, 1) || (has_pressure && !within(pressure, 0, 1)) || buttons > 0xffu)
        return -1;
    if (op) *op = EXTDISPLAY_IPC_INPUT;
    return has_pressure
        ? format_json(s, size, "%s,\"x\":%.6f,\"y\":%.6f,\"pressure\":%.4f,\"buttons\":%u}",
            head, (x == 0 ? 0.0 : x), (y == 0 ? 0.0 : y), (pressure == 0 ? 0.0 : pressure), buttons)
        : format_json(s, size, "%s,\"x\":%.6f,\"y\":%.6f,\"buttons\":%u}",
            head, (x == 0 ? 0.0 : x), (y == 0 ? 0.0 : y), buttons);
}

int extdisplay_tablet_tip_json(char *s, size_t size, enum extdisplay_ipc_op *op,
                               int down, double x, double y, double pressure,
                               uint32_t buttons)
{
    if (down != 0 && down != 1) return -1;
    return format_tablet_xy(s, size, op,
        down ? "{\"type\":\"tablet\",\"event\":\"tip\",\"down\":true"
             : "{\"type\":\"tablet\",\"event\":\"tip\",\"down\":false",
        x, y, pressure, 1, buttons);
}

int extdisplay_tablet_button_json(char *s, size_t size, enum extdisplay_ipc_op *op,
                                  uint32_t button, int state, double x, double y,
                                  uint32_t buttons)
{
    if (button < 0x100 || button > 0x2ff || (state != 0 && state != 1)) return -1;
    char head[96];
    snprintf(head, sizeof head, "{\"type\":\"tablet\",\"event\":\"button\",\"button\":%u,\"state\":%d", button, state);
    return format_tablet_xy(s, size, op, head, x, y, 0.0, 0, buttons);
}

int extdisplay_touch_frame_add(struct extdisplay_touch_frame *f, int32_t id, enum extdisplay_touch_state state,
                               double x, double y, double xmm, double ymm)
{
    if (!f || f->count >= EXTDISPLAY_TOUCH_POINTS_MAX) return -1;
    f->points[f->count++] = (struct extdisplay_touch_point){ .id = id, .state = state, .x = x, .y = y, .xmm = xmm, .ymm = ymm };
    return 0;
}

int extdisplay_touch_input_json(char *s, size_t size, enum extdisplay_ipc_op *op,
                                const struct extdisplay_touch_point *points, size_t count)
{
    static const char *const state_names[] = { "down", "move", "up", "cancel" };
    if (!points || !count || count > EXTDISPLAY_TOUCH_POINTS_MAX || !size) return -1;
    int n = format_json(s, size, "{\"type\":\"touch\",\"phase\":\"frame\",\"points\":[");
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
    if (op) *op = all_move ? EXTDISPLAY_IPC_INPUT_MOTION : EXTDISPLAY_IPC_INPUT;
    return (int)(used + (size_t)n);
}

int extdisplay_touch_frame_json(char *s, size_t size, const struct extdisplay_touch_point *points, size_t count)
{ return extdisplay_touch_input_json(s, size, NULL, points, count); }
