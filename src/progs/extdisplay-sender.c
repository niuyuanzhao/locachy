/* The Linux extended-display sender: one paired TLS stream, one output. */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <linux/input-event-codes.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <openssl/err.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "base.h"
#include "exec.h"
#include "extdisplay-broker-protocol.h"
#include "extdisplay-encode.h"
#include "file-io.h"
#include "json-helpers.h"
#include "monitor-layout.h"
#include "periph.h"
#include "wl-capture.h"
#include "wl-client.h"
#include "wl-output.h"
#include "ext-image-capture-source-v1-client-protocol.h"
#include "ext-image-copy-capture-v1-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "wlr-output-management-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include "../pkgbuilds/labwc-locachy/locachy-vout.h"

#define TAG "locachy-extdisplay-send"
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define PERIPH "/usr/local/bin/locachy-periph"

enum { HELLO_MS = 5000, PING_MS = 2000, IDLE_MS = 8000, OUTPUT_MS = 3000,
       QUEUE_MAX = 32, POINTER_EXTENT = 65535 };
enum phase { WAIT_HELLO, STARTING, STREAMING };
enum close_reason { RUNNING, PEER_CLOSING, TLS_EOF, FRAME_LIMIT };
/* What the receiver still lacks, cleared once an access unit is encoded: nothing,
 * the newest capture (wl.latest), or a keyframe ("kf"). */
enum owed { OWE_NONE, OWE_LATEST, OWE_KEYFRAME };
enum input_type { POINTER, BUTTON, SCROLL, TOUCH, KEY, CANCEL, INPUT_COUNT };
static const char *const input_names[INPUT_COUNT] = { "pointer", "button", "scroll", "touch", "key", "cancel" };

struct options {
    char host[NI_MAXHOST];
    char port[6];
    char *peer, *code, *output, *gamepad;
    const char *peers;
    enum extdisplay_codec codec;
    int sw, synthetic;
    unsigned frames;
};

struct credentials {
    char identity[PSK_MAX_IDENTITY_LEN + 1];
    unsigned char psk[EXTDISPLAY_BROKER_KEY_BYTES];
};

struct out_frame {
    struct out_frame *next;
    size_t size, sent;
    int video;
    unsigned char bytes[];
};

struct output {
    struct wl_output_watch watch;
    struct output *next;
};

struct desktop {
    struct wl_display *display;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct ext_output_image_capture_source_manager_v1 *sources;
    struct ext_image_copy_capture_manager_v1 *copier;
    struct zwlr_virtual_pointer_manager_v1 *pointer_manager;
    struct zwp_virtual_keyboard_manager_v1 *keyboard_manager;
    struct zwlr_virtual_pointer_v1 *pointer;
    struct zwp_virtual_keyboard_v1 *keyboard;
    struct xkb_state *keysym_state;
    xkb_mod_mask_t mod_masks[5];
    struct wl_heads heads;
    struct output *outputs, *target;
    struct wl_capture capture;
    struct wl_image image, scaled;
    const struct wl_image *latest;
    char virtual_name[LOCACHY_VOUT_NAME_MAX + 1];
    int failed;
};

struct sender {
    struct options options;
    struct credentials credentials;
    enum phase phase;
    enum close_reason closing;
    int fd, sig, stop;
    SSL *ssl;
    struct extdisplay_parser parser;
    struct out_frame *first, *last;
    unsigned queued;
    int video_pending;
    short read_wait, write_wait;
    int64_t last_rx, next_ping, next_frame, capture_until;
    uint32_t caps, codecs;
    struct extdisplay_encode_cfg config;
    double scale;
    struct extdisplay_encoder *encoder;
    enum owed owed;
    unsigned frames;
    struct desktop wl;
    struct { uint32_t device, code, injected; } keys[32];
    size_t nkeys;
    unsigned buttons, scroll_axes;
    uint32_t pointer_x, pointer_y, scroll_source;
    int touch, positioned;
    unsigned inputs[INPUT_COUNT];
    struct base_child gamepad;
    unsigned gamepad_slot;
    char gamepad_out[64], gamepad_err[256];
};

static int error(const char *reason) { fprintf(stderr, TAG ": %s\n", reason); return -1; }

static int tls_error(const char *operation)
{
    unsigned long code = ERR_peek_last_error();
    char detail[192];
    if (code) ERR_error_string_n(code, detail, sizeof detail);
    else snprintf(detail, sizeof detail, "%s", errno ? strerror(errno) : "connection closed");
    fprintf(stderr, TAG ": %s: %s\n", operation, detail);
    return -1;
}

static int unsigned_arg(const char *text, unsigned min, unsigned max, unsigned *out)
{
    if (!text[0] || text[strspn(text, "0123456789")]) return -1;
    errno = 0;
    unsigned long n = strtoul(text, NULL, 10);
    if (errno || n < min || n > max) return -1;
    *out = (unsigned)n;
    return 0;
}

/* Deadline-based waits also notice stop requests before the main loop starts. */
static int wait_fds(struct sender *s, struct pollfd *fds, nfds_t n, int timeout)
{
    int r = poll(fds, n, timeout);
    if (r < 0 && errno == EINTR) return 0;
    if (r > 0 && fds[0].revents) {
        if (base_signalfd_drain(s->sig, NULL, NULL) < 0) return -1;
        s->stop = 1;
    }
    return r;
}

static int wait_socket(struct sender *s, int fd, short events, const struct base_deadline *deadline)
{
    for (;;) {
        int timeout = base_deadline_left_ms(deadline);
        if (timeout <= 0) { errno = ETIMEDOUT; return -1; }
        struct pollfd fds[] = {{ s->sig, POLLIN, 0 }, { fd, events, 0 }};
        if (wait_fds(s, fds, COUNT(fds), timeout) < 0) return -1;
        if (s->stop) { errno = EINTR; return -1; }
        if (fds[1].revents) return 0;
    }
}

static unsigned int psk_client(SSL *ssl, const char *hint, char *identity, unsigned int identity_max,
                               unsigned char *psk, unsigned int psk_max)
{
    (void)hint;
    const struct credentials *cred = SSL_get_app_data(ssl);
    size_t n = strlen(cred->identity) + 1;
    if (n > identity_max || sizeof cred->psk > psk_max) return 0;
    memcpy(identity, cred->identity, n);
    memcpy(psk, cred->psk, sizeof cred->psk);
    return sizeof cred->psk;
}

static int connect_tls(struct sender *s)
{
    /* ALPN is a length-prefixed vector. Derive the length from the broker name. */
    unsigned char alpn[] = "\0" EXTDISPLAY_BROKER_ALPN;
    alpn[0] = sizeof alpn - 2;
    if (OPENSSL_init_ssl(OPENSSL_INIT_NO_LOAD_CONFIG, NULL) != 1) return tls_error("initialize TLS");
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) return tls_error("initialize TLS");
    SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET | SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION);
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_security_level(ctx, 2);
    if (!SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) ||
        !SSL_CTX_set_max_proto_version(ctx, TLS1_2_VERSION) || !SSL_CTX_set_ciphersuites(ctx, "") ||
        !SSL_CTX_set_cipher_list(ctx, EXTDISPLAY_BROKER_CIPHER) || SSL_CTX_set_alpn_protos(ctx, alpn, sizeof alpn - 1)) {
        SSL_CTX_free(ctx);
        return tls_error("configure TLS 1.2 PSK");
    }
    SSL_CTX_set_psk_client_callback(ctx, psk_client);
    struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + HELLO_MS };
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_NUMERICSERV }, *list;
    int r = getaddrinfo(s->options.host, s->options.port, &hints, &list);
    if (r) { SSL_CTX_free(ctx); return error(gai_strerror(r)); }
    int saved = ECONNREFUSED;
    for (struct addrinfo *a = list; a && !s->stop && base_deadline_left_ms(&deadline) > 0; a = a->ai_next) {
        int fd = socket(a->ai_family, a->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, a->ai_protocol);
        if (fd < 0) { saved = errno; continue; }
        r = connect(fd, a->ai_addr, a->ai_addrlen);
        if (r < 0 && errno == EINPROGRESS && wait_socket(s, fd, POLLOUT, &deadline) == 0) {
            int status;
            socklen_t len = sizeof status;
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &status, &len) == 0) { errno = status; r = status ? -1 : 0; }
        }
        if (!r) { s->fd = fd; break; }
        saved = errno;
        close(fd);
    }
    freeaddrinfo(list);
    if (s->fd >= 0) s->ssl = SSL_new(ctx);
    SSL_CTX_free(ctx);
    if (s->fd < 0) {
        if (!s->stop) fprintf(stderr, TAG ": cannot connect to %s: %s\n", s->options.host, strerror(saved));
        return -1;
    }
    if (!s->ssl || !SSL_set_fd(s->ssl, s->fd) || !SSL_set_app_data(s->ssl, &s->credentials)) return tls_error("set up TLS connection");
    for (;;) {
        ERR_clear_error();
        errno = 0;
        r = SSL_connect(s->ssl);
        if (r == 1) break;
        int e = SSL_get_error(s->ssl, r);
        short wanted = e == SSL_ERROR_WANT_READ ? POLLIN : e == SSL_ERROR_WANT_WRITE ? POLLOUT : 0;
        if (!wanted || wait_socket(s, s->fd, wanted, &deadline) < 0)
            return s->stop ? -1 : tls_error("TLS handshake");
    }
    const SSL_CIPHER *cipher = SSL_get_current_cipher(s->ssl);
    const unsigned char *selected = NULL;
    unsigned n = 0;
    SSL_get0_alpn_selected(s->ssl, &selected, &n);
    if (SSL_version(s->ssl) != TLS1_2_VERSION || !cipher || SSL_session_reused(s->ssl) ||
        strcmp(SSL_CIPHER_get_name(cipher), EXTDISPLAY_BROKER_CIPHER) || !selected ||
        n != alpn[0] || memcmp(selected, alpn + 1, n)) return error("Receiver did not negotiate the extended-display TLS profile");
    s->read_wait = POLLIN;
    s->write_wait = POLLOUT;
    return 0;
}

static int queue_frame(struct sender *s, const void *data, size_t len, int video)
{
    if (!video) len = strlen(data);
    if (!len || len > (video ? EXTDISPLAY_WIRE_MAX : EXTDISPLAY_CONTROL_MAX) || s->queued >= QUEUE_MAX)
        return error("Invalid or backed-up outgoing frame queue");
    struct out_frame *f = malloc(sizeof *f + 4 + len);
    if (!f) return error("Cannot allocate outgoing frame");
    *f = (struct out_frame){ .size = 4 + len, .video = video };
    periph_put_be(f->bytes, 4, len);
    memcpy(f->bytes + 4, data, len);
    if (s->last) s->last->next = f;
    else s->first = f;
    s->last = f;
    s->queued++;
    s->video_pending |= video;
    return 0;
}

static int queue_time(struct sender *s, const char *type, int64_t t)
{
    char text[96];
    snprintf(text, sizeof text, "{\"type\":\"%s\",\"t\":%" PRId64 "}", type, t);
    return queue_frame(s, text, 0, 0);
}

static void remove_frame(struct sender *s)
{
    struct out_frame *f = s->first;
    if (f->video) s->video_pending = 0;
    if (!(s->first = f->next)) s->last = NULL;
    s->queued--;
    free(f);
}

static int write_tls(struct sender *s)
{
    while (s->first) {
        struct out_frame *f = s->first;
        size_t len = 0;
        ERR_clear_error();
        errno = 0;
        int r = SSL_write_ex(s->ssl, f->bytes + f->sent, f->size - f->sent, &len);
        s->write_wait = POLLOUT;
        if (r != 1) {
            int e = SSL_get_error(s->ssl, r);
            s->write_wait = e == SSL_ERROR_WANT_READ ? POLLIN : e == SSL_ERROR_WANT_WRITE ? POLLOUT : 0;
            return s->write_wait ? 0 : tls_error("send extended-display frame");
        }
        if ((f->sent += len) == f->size) remove_frame(s);
    }
    return 0;
}

static int number(struct json_object *j, const char *name, double min, double max, double *out)
{
    struct json_object *v = jobj_get(j, name);
    if (!json_object_is_type(v, json_type_double) && !json_object_is_type(v, json_type_int)) return -1;
    double n = json_object_get_double(v);
    if (!(n >= min && n <= max)) return -1;
    *out = n;
    return 0;
}

static int encode(struct sender *s, const struct wl_image *image)
{
    const unsigned char *data;
    size_t len;
    int r = extdisplay_encode_frame(s->encoder, image->px, image->w, s->owed == OWE_KEYFRAME, &data, &len);
    if (r <= 0) return r ? error("Video encoding failed") : 0;
    s->owed = OWE_NONE;
    if (queue_frame(s, data, len, 1) < 0) return -1;
    if (s->options.synthetic) s->frames++;
    return 0;
}

static void global_add(void *data, struct wl_registry *r, uint32_t id, const char *iface, uint32_t version)
{
    struct desktop *w = data;
    const struct { const struct wl_interface *interface; void *slot; uint32_t min, max; } globals[] = {
        { &wl_shm_interface, &w->shm, 1, 1 }, { &wl_seat_interface, &w->seat, 1, 1 },
        { &ext_output_image_capture_source_manager_v1_interface, &w->sources, 1, 1 },
        { &ext_image_copy_capture_manager_v1_interface, &w->copier, 1, 1 },
        { &zwlr_virtual_pointer_manager_v1_interface, &w->pointer_manager, 2, 2 },
        { &zwp_virtual_keyboard_manager_v1_interface, &w->keyboard_manager, 1, 1 },
    };
    for (size_t i = 0; i < COUNT(globals); i++)
        if (version >= globals[i].min && wl_bind_once(r, id, iface, version, globals[i].interface,
                                                    globals[i].max, globals[i].slot, NULL, NULL)) return;
    if (wl_heads_bind(&w->heads, r, id, iface, version) || strcmp(iface, wl_output_interface.name) || version < 4) return;
    struct output *o = calloc(1, sizeof *o);
    if (!o || wl_output_watch(&o->watch, r, id, version, NULL, NULL) < 0) {
        w->failed = 1;
        free(o);
        return;
    }
    o->next = w->outputs;
    w->outputs = o;
}

static void global_remove(void *data, struct wl_registry *r, uint32_t id)
{
    struct desktop *w = data;
    (void)r;
    for (struct output **p = &w->outputs; *p; p = &(*p)->next) {
        struct output *o = *p;
        if (o->watch.snapshot.global != id) continue;
        if (w->target == o) { w->target = NULL; w->failed = 1; }
        *p = o->next;
        wl_output_unwatch(&o->watch);
        free(o);
        break;
    }
}

static int virtual_request(const char *operation, const char *name)
{
    char path[sizeof ((struct sockaddr_un *)0)->sun_path], request[64], reply[192];
    int n = snprintf(request, sizeof request, "%s %s", operation, name);
    if (base_runtime_socket("locachy-control.sock", path, sizeof path) < 0 ||
        base_unix_exchange(path, request, (size_t)n, reply, sizeof reply, 1000) <= 0) {
        fprintf(stderr, TAG ": %s: %s\n", operation, strerror(errno));
        return -1;
    }
    if (!strcmp(reply, "ok") || !strncmp(reply, "ok ", 3)) return 0;
    fprintf(stderr, TAG ": %s: %s\n", operation, reply);
    return -1;
}

static int wayland_dispatch(struct sender *s, const struct base_deadline *deadline)
{
    struct wl_display *d = s->wl.display;
    if (wl_display_dispatch_pending(d) < 0) return -1;
    struct pollfd fds[] = {{ s->sig, POLLIN, 0 }, { 0, 0, 0 }};
    int prep = wl_poll_prepare(d, &fds[1]);
    if (prep) return prep < 0 ? -1 : wl_display_dispatch_pending(d);
    int timeout = base_deadline_left_ms(deadline);
    int r = timeout > 0 ? wait_fds(s, fds, COUNT(fds), timeout) : 0;
    if (wl_poll_finish(d, fds[1].revents, r) < 0 || s->stop) return -1;
    return wl_display_dispatch_pending(d);
}

static void sync_done(void *data, struct wl_callback *cb, uint32_t serial) { (void)cb; (void)serial; *(int *)data = 1; }
static void config_succeeded(void *data, struct zwlr_output_configuration_v1 *cfg) { (void)cfg; *(int *)data = 1; }
static void config_failed(void *data, struct zwlr_output_configuration_v1 *cfg) { (void)cfg; *(int *)data = -1; }

static void capture_ready(struct wl_capture *c, int resized)
{
    struct sender *s = c->ctx;
    (void)resized;
    s->capture_until = 0;
    if (s->phase != STREAMING) return;
    struct wl_image *im = c->into;
    int width = (int)s->config.width, height = (int)s->config.height;
    if (im->w != width || im->h != height) {
        const struct wl_blit blit = { .sw = im->w, .sh = im->h, .dw = width, .dh = height,
                                      .filter = WL_IMAGE_BILINEAR, .alpha = 255, .flags = WL_BLIT_OPAQUE };
        struct wl_image *scaled = &s->wl.scaled;
        if (!scaled->px) *scaled = (struct wl_image){ malloc((size_t)width * height * 4), width, height };
        if (!scaled->px || wl_image_blit(im, scaled->px, width, height, width, &blit) < 0) {
            s->wl.failed = 1;
            return;
        }
        im = scaled;
    }
    s->wl.latest = im;
    /* One video frame is written at a time: a capture arriving during a write stays owed. */
    if (s->owed == OWE_NONE) s->owed = OWE_LATEST;
    if (!s->video_pending && encode(s, im) < 0) s->wl.failed = 1;
}

static void capture_failed(struct wl_capture *c) { ((struct sender *)c->ctx)->wl.failed = 1; }

static int open_desktop(struct sender *s)
{
    static const struct wl_registry_listener listener = { global_add, global_remove };
    struct desktop *w = &s->wl;
    w->display = wl_display_connect(NULL);
    if (!w->display) return error("Cannot connect to the host Wayland display");
    struct base_deadline d = { CLOCK_MONOTONIC, base_monotonic_ms() + OUTPUT_MS };
    struct wl_registry *registry = wl_display_get_registry(w->display);
    if (!registry || wl_registry_add_listener(registry, &listener, w) < 0) return error("Cannot watch host Wayland globals");
    static const struct wl_callback_listener synced = { sync_done };
    int done = 0;
    struct wl_callback *cb = wl_display_sync(w->display);
    if (!cb) return error("Cannot synchronize with the host Wayland display");
    wl_callback_add_listener(cb, &synced, &done);
    while (!done && base_deadline_left_ms(&d) > 0 && wayland_dispatch(s, &d) >= 0) {}
    wl_callback_destroy(cb);
    if (!done || !w->shm || !w->seat || !w->sources || !w->copier ||
        !w->pointer_manager || !w->keyboard_manager || !w->heads.manager)
        return error("Host Wayland display lacks output management, output capture, or pinned virtual input");
    const char *name = s->options.output;
    if (!name) {
        snprintf(w->virtual_name, sizeof w->virtual_name, LOCACHY_VOUT_PREFIX "%x", (unsigned)getpid());
        if (virtual_request("virtual-add", w->virtual_name) < 0) {
            w->virtual_name[0] = 0;
            return error("Cannot create a virtual output; use --output NAME for an existing output");
        }
        name = w->virtual_name;
    }
    d.at_ms = base_monotonic_ms() + OUTPUT_MS;
    for (;;) {
        struct wl_head *head = w->heads.first;
        while (head && strcmp(head->name, name)) head = head->next;
        struct output *out = w->outputs;
        while (out && (!out->watch.snapshot.valid || strcmp(out->watch.snapshot.name, name))) out = out->next;
        if (w->failed) return error("Cannot observe host Wayland outputs");
        if (out && (s->options.output || (head && !w->heads.changed))) {
            w->target = out;
            if (*w->virtual_name) {
                static const struct zwlr_output_configuration_v1_listener cfg_listener = {
                    config_succeeded, config_failed, config_failed
                };
                int x = 0, y = 0, have = 0, cfg_done = 0;
                for (struct wl_head *h = w->heads.first; h; h = h->next) {
                    /* EXTD outputs are session-owned virtual heads, not placement anchors. */
                    if (h == head || !h->enabled || !h->current || !strncmp(h->name, LOCACHY_VOUT_PREFIX, LOCACHY_VOUT_PREFIX_LEN)) continue;
                    int width, height;
                    monitor_logical_size(h->current->width, h->current->height, h->scale, h->transform & 3, &width, &height);
                    if ((int64_t)h->x + width > INT_MAX) return error("Output layout exceeds compositor coordinates");
                    if (!have || h->x + width > x) { x = h->x + width; y = h->y; have = 1; }
                }
                struct zwlr_output_configuration_v1 *cfg = zwlr_output_manager_v1_create_configuration(w->heads.manager, w->heads.serial);
                if (!cfg) return error("Cannot create output configuration");
                zwlr_output_configuration_v1_add_listener(cfg, &cfg_listener, &cfg_done);
                for (struct wl_head *h = w->heads.first; h; h = h->next) {
                    if (!h->enabled && h != head) { zwlr_output_configuration_v1_disable_head(cfg, h->head); continue; }
                    struct zwlr_output_configuration_head_v1 *ch = zwlr_output_configuration_v1_enable_head(cfg, h->head);
                    if (!ch) { cfg_done = -1; break; }
                    /* The protocol requires accounting for every head; unspecified properties stay as they are. */
                    if (h != head) continue;
                    struct wl_head_mode *mode = h->modes;
                    int refresh = (int)s->config.fps * 1000;
                    while (mode && ((uint32_t)mode->width != s->config.width || (uint32_t)mode->height != s->config.height ||
                                    mode->refresh != refresh)) mode = mode->next;
                    if (mode) zwlr_output_configuration_head_v1_set_mode(ch, mode->mode);
                    else zwlr_output_configuration_head_v1_set_custom_mode(ch, (int)s->config.width, (int)s->config.height, refresh);
                    zwlr_output_configuration_head_v1_set_position(ch, x, y);
                    zwlr_output_configuration_head_v1_set_transform(ch, WL_OUTPUT_TRANSFORM_NORMAL);
                    zwlr_output_configuration_head_v1_set_scale(ch, wl_fixed_from_double(s->scale));
                }
                if (!cfg_done) zwlr_output_configuration_v1_apply(cfg);
                while (!cfg_done && base_deadline_left_ms(&d) > 0 && wayland_dispatch(s, &d) >= 0) {}
                zwlr_output_configuration_v1_destroy(cfg);
                if (cfg_done != 1) return error("Compositor did not apply the virtual output configuration");
            }
            break;
        }
        if (base_deadline_left_ms(&d) <= 0 || wayland_dispatch(s, &d) < 0) {
            fprintf(stderr, TAG ": Wayland output %s did not become available\n", name);
            return -1;
        }
    }
    if (!w->target) return error("Capture output was removed");
    struct wl_output *output = w->target->watch.snapshot.output;
    w->pointer = zwlr_virtual_pointer_manager_v1_create_virtual_pointer_with_output(w->pointer_manager, w->seat, output);
    if (!w->pointer) return error("Cannot create an output-pinned virtual pointer");
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_keymap *map = ctx ? xkb_keymap_new_from_names(ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS) : NULL;
    if (!map && ctx) {
        const struct xkb_rule_names us = { .layout = "us" };
        map = xkb_keymap_new_from_names(ctx, &us, XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (map) fprintf(stderr, TAG ": default XKB map unavailable; using US layout\n");
    }
    char *text = map ? xkb_keymap_get_as_string(map, XKB_KEYMAP_FORMAT_TEXT_V1) : NULL;
    size_t size = text ? strlen(text) + 1 : 0;
    int fd = size && size <= UINT32_MAX ? base_memfd_sealed(TAG "-keymap", size, text) : -1;
    static const char *const mod_names[] = { XKB_MOD_NAME_SHIFT, XKB_MOD_NAME_CTRL, XKB_MOD_NAME_ALT, XKB_MOD_NAME_LOGO, "Mod5" };
    if (fd >= 0) {
        w->keysym_state = xkb_state_new(map);
        for (size_t i = 0; i < COUNT(mod_names); i++) {
            xkb_mod_index_t mod = xkb_keymap_mod_get_index(map, mod_names[i]);
            if (mod < 8 * sizeof(xkb_mod_mask_t)) w->mod_masks[i] = (xkb_mod_mask_t)1 << mod;
        }
        if (w->keysym_state) w->keyboard = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(w->keyboard_manager, w->seat);
        if (w->keyboard) zwp_virtual_keyboard_v1_keymap(w->keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)size);
        close(fd);
    }
    free(text);
    xkb_keymap_unref(map);
    xkb_context_unref(ctx);
    if (!w->keyboard) return error("Cannot set up virtual keyboard and XKB keymap");
    static const struct wl_capture_ops ops = { TAG, capture_ready, capture_failed };
    wl_capture_start(&w->capture, w->copier, w->shm,
        ext_output_image_capture_source_manager_v1_create_source(w->sources, output), &w->image, 1, s, &ops);
    s->capture_until = base_monotonic_ms() + OUTPUT_MS;
    return w->capture.session ? 0 : error("Cannot start host output capture");
}

static int position(struct json_object *j, uint32_t *x, uint32_t *y)
{
    double dx, dy;
    if (number(j, "x", 0, 1, &dx) || number(j, "y", 0, 1, &dy)) return -1;
    *x = dx == 1 ? POINTER_EXTENT - 1 : (uint32_t)(dx * POINTER_EXTENT);
    *y = dy == 1 ? POINTER_EXTENT - 1 : (uint32_t)(dy * POINTER_EXTENT);
    return 0;
}

static void motion(struct sender *s, uint32_t t, uint32_t x, uint32_t y)
{
    s->pointer_x = x;
    s->pointer_y = y;
    s->positioned = 1;
    if (s->wl.pointer) zwlr_virtual_pointer_v1_motion_absolute(s->wl.pointer, t, x, y, POINTER_EXTENT, POINTER_EXTENT);
}

/* Touch and the physical left button may share one virtual BTN_LEFT. */
static unsigned held_buttons(const struct sender *s) { return s->buttons | (s->touch >= 0 ? 1u : 0u); }

static void apply_buttons(struct sender *s, uint32_t t, unsigned before)
{
    unsigned after = held_buttons(s);
    if (s->wl.pointer) for (unsigned i = 0; i <= BTN_MIDDLE - BTN_LEFT; i++)
        if ((before ^ after) & (1u << i)) zwlr_virtual_pointer_v1_button(s->wl.pointer, t, BTN_LEFT + i, (after >> i) & 1u);
}

static void scroll_stop(struct sender *s, uint32_t t)
{
    if (s->wl.pointer && s->scroll_axes) {
        zwlr_virtual_pointer_v1_axis_source(s->wl.pointer, s->scroll_source);
        for (unsigned axis = 0; axis < 2; axis++)
            if (s->scroll_axes & (1u << axis)) zwlr_virtual_pointer_v1_axis_stop(s->wl.pointer, t, axis);
    }
    s->scroll_axes = 0;
}

static void release_input(struct sender *s, uint32_t t)
{
    unsigned before = held_buttons(s);
    s->buttons = 0;
    s->touch = -1;
    if ((before || s->scroll_axes) && s->positioned) motion(s, t, s->pointer_x, s->pointer_y);
    apply_buttons(s, t, before);
    scroll_stop(s, t);
    if (s->wl.pointer) zwlr_virtual_pointer_v1_frame(s->wl.pointer);
    if (s->wl.keyboard) {
        for (size_t i = 0; i < s->nkeys; i++) {
            size_t k = 0;
            while (k < i && s->keys[k].injected != s->keys[i].injected) k++;
            if (k == i) zwp_virtual_keyboard_v1_key(s->wl.keyboard, t, s->keys[i].injected, 0);
        }
        zwp_virtual_keyboard_v1_modifiers(s->wl.keyboard, 0, 0, 0, 0);
    }
    s->nkeys = 0;
}

static int receive(void *data, const unsigned char *payload, size_t len)
{
    struct sender *s = data;
    if (s->closing) return 0;
    if (!len || len > EXTDISPLAY_CONTROL_MAX || *payload != '{' || memchr(payload, 0, len)) return -1;
    struct json_object *j = jobj_parse_strict((const char *)payload, len, 16, 1);
    if (!j) return -1;
    const char *type = jobj_str_strict(j, "type");
    int r = 0;
    s->last_rx = base_monotonic_ms();
    if (!type) r = -1;
    else if (s->phase == WAIT_HELLO) {
        int64_t width, height, fps;
        struct json_object *codecs = jobj_arr(j, "videoCaps");
        if (jobj_int_range(j, "pv", 3, 3, NULL) ||
            jobj_int_range(j, "locachy", EXTDISPLAY_SENDER_VERSION, EXTDISPLAY_SENDER_VERSION, NULL) ||
            jobj_int_range(j, "pixelsWide", 1, UINT32_MAX, &width) || jobj_int_range(j, "pixelsHigh", 1, UINT32_MAX, &height) ||
            jobj_int_range(j, "displayMaxFrameRate", 1, UINT32_MAX, &fps) || number(j, "scale", 0.5, 4, &s->scale) ||
            !codecs || extdisplay_hello_input_caps((const char *)payload, len, &s->caps) < 0)
            r = error("Invalid extended-display hello");
        else {
            for (size_t i = 0; i < json_object_array_length(codecs); i++) {
                struct json_object *v = json_object_array_get_idx(codecs, i);
                const char *cname = jobj_str_strict(v, json_object_is_type(v, json_type_object) ? "codec" : NULL);
                if (!cname) { r = error("Invalid codec in receiver hello"); break; }
                if (!strcmp(cname, "h264")) s->codecs |= EXTDISPLAY_VCAP_H264;
                else if (!strcmp(cname, "hevc") || !strcmp(cname, "hevc420") || !strcmp(cname, "hevc444"))
                    s->codecs |= EXTDISPLAY_VCAP_HEVC;
            }
            if (!r) {
                s->config = (struct extdisplay_encode_cfg){
                    .width = (uint32_t)(width > EXTDISPLAY_DIM_MAX ? EXTDISPLAY_DIM_MAX : width < 64 ? 64 : width) & ~1u,
                    .height = (uint32_t)(height > EXTDISPLAY_DIM_MAX ? EXTDISPLAY_DIM_MAX : height < 64 ? 64 : height) & ~1u,
                    .fps = (uint32_t)(fps > EXTDISPLAY_FPS_MAX ? EXTDISPLAY_FPS_MAX : fps), .software_only = s->options.sw,
                };
                if (extdisplay_dimensions(s->config.width, s->config.height, NULL) < 0)
                    r = error("Invalid negotiated frame dimensions");
                else s->phase = STARTING;
            }
        }
    } else if (!strcmp(type, "closing")) s->closing = PEER_CLOSING;
    else if (!strcmp(type, "kf")) s->owed = OWE_KEYFRAME;
    else if (!strcmp(type, "ping") || !strcmp(type, "pong")) {
        int64_t t = 0;
        if (json_object_object_get_ex(j, "t", NULL)) r = jobj_int_range(j, "t", 0, INT64_MAX, &t);
        if (!r && !strcmp(type, "ping")) r = queue_time(s, "pong", t);
    } else if (!strcmp(type, "hello")) r = -1;
    else if (s->phase == STREAMING) for (size_t i = 0; i < COUNT(input_names); i++) {
        if (strcmp(type, input_names[i])) continue;
        uint32_t t = (uint32_t)s->last_rx;
        switch (i) {
        case KEY: {
            int64_t dev, code, state, sym, mods;
            const char *mapping = jobj_str_strict(j, "mapping");
            if (jobj_int_range(j, "device", 1, UINT32_MAX, &dev) || jobj_int_range(j, "code", 1, KEY_MAX, &code) ||
                jobj_int_range(j, "state", 0, 2, &state) || jobj_int_range(j, "keysym", 0, UINT32_MAX, &sym) ||
                jobj_int_range(j, "modifiers", 0, 127, &mods) || jobj_int_range(j, "locks", 0, 3, NULL) ||
                !mapping || strcmp(mapping, "logical")) { r = -1; break; }
            if (state == 2) break;
            size_t ki = 0;
            while (ki < s->nkeys && (s->keys[ki].device != (uint32_t)dev || s->keys[ki].code != (uint32_t)code)) ki++;
            if ((!state && ki == s->nkeys) || (state && (ki < s->nkeys || s->nkeys == COUNT(s->keys)))) break;
            uint32_t inject = (uint32_t)code;
            if (s->wl.keyboard) {
                xkb_mod_mask_t mask = 0;
                for (size_t k = 0; k < COUNT(s->wl.mod_masks); k++) if (mods & (1u << k)) mask |= s->wl.mod_masks[k];
                /* The receiver's lock bits aren't the host's. Only depressed modifiers travel. */
                xkb_state_update_mask(s->wl.keysym_state, mask, 0, 0, 0, 0, 0);
                if (state && sym && xkb_state_key_get_one_sym(s->wl.keysym_state, inject + 8) != (xkb_keysym_t)sym) {
                    struct xkb_keymap *map = xkb_state_get_keymap(s->wl.keysym_state);
                    xkb_keycode_t lo = xkb_keymap_min_keycode(map), hi = xkb_keymap_max_keycode(map);
                    for (xkb_keycode_t k = lo < 9 ? 9 : lo; k <= hi && k <= KEY_MAX + 8; k++) {
                        if (xkb_state_key_get_one_sym(s->wl.keysym_state, k) != (xkb_keysym_t)sym) continue;
                        inject = k - 8;
                        break;
                    }
                }
                zwp_virtual_keyboard_v1_modifiers(s->wl.keyboard, mask, 0, 0, 0);
            }
            if (state) {
                s->keys[ki].device = (uint32_t)dev;
                s->keys[ki].code = (uint32_t)code;
                s->keys[ki].injected = inject;
                s->nkeys++;
            } else {
                inject = s->keys[ki].injected;
                s->keys[ki] = s->keys[--s->nkeys];
            }
            r = 1;
            if (s->wl.keyboard) {
                int dup = 0;
                for (size_t k = 0; k < s->nkeys; k++)
                    if ((!state || k != ki) && s->keys[k].injected == inject) { dup = 1; break; }
                if (!dup) zwp_virtual_keyboard_v1_key(s->wl.keyboard, t, inject, (uint32_t)state);
            }
            break;
        }
        case TOUCH: {
            if (!(s->caps & EXTDISPLAY_INPUT_TOUCH)) break;
            const char *phase = jobj_str_strict(j, "phase");
            struct json_object *points = jobj_arr(j, "points");
            size_t count = points ? json_object_array_length(points) : 0;
            if (!phase || strcmp(phase, "frame") || !count || count > EXTDISPLAY_TOUCH_POINTS_MAX) { r = -1; break; }
            struct { int id, state; uint32_t x, y; } p[EXTDISPLAY_TOUCH_POINTS_MAX];
            static const char *const states[] = { "down", "move", "up", "cancel" };
            for (size_t pi = 0; pi < count; pi++) {
                struct json_object *pt = json_object_array_get_idx(points, pi);
                const char *state = jobj_str_strict(pt, "state");
                int64_t id;
                if (!state || jobj_int_range(pt, "id", 0, EXTDISPLAY_TOUCH_POINTS_MAX - 1, &id) || position(pt, &p[pi].x, &p[pi].y)) { r = -1; break; }
                size_t k = 0;
                while (k < COUNT(states) && strcmp(state, states[k])) k++;
                if (k == COUNT(states)) { r = -1; break; }
                p[pi].id = (int)id;
                p[pi].state = (int)k;
            }
            if (r < 0) break;
            for (size_t pi = 0; pi < count; pi++) {
                int down = p[pi].state == EXTDISPLAY_TOUCH_DOWN;
                if (down ? s->touch >= 0 : s->touch != p[pi].id) continue;
                unsigned before = held_buttons(s);
                if (p[pi].state != EXTDISPLAY_TOUCH_CANCEL) motion(s, t, p[pi].x, p[pi].y);
                if (down) s->touch = p[pi].id;
                else if (p[pi].state != EXTDISPLAY_TOUCH_MOVE) s->touch = -1;
                apply_buttons(s, t, before);
                if (s->wl.pointer) zwlr_virtual_pointer_v1_frame(s->wl.pointer);
            }
            r = 1;
            break;
        }
        case CANCEL: {
            const char *scope = jobj_str_strict(j, "scope");
            if (!scope || strcmp(scope, "all")) r = -1;
            else { release_input(s, t); r = 1; }
            break;
        }
        default: {
            if (i == SCROLL) {
                double dx, dy;
                int64_t phase, source;
                if (number(j, "dx", -100000, 100000, &dx) || number(j, "dy", -100000, 100000, &dy) ||
                    jobj_int_range(j, "phase", EXTDISPLAY_PHASE_NONE, EXTDISPLAY_PHASE_CANCEL, &phase) ||
                    jobj_int_range(j, "source", EXTDISPLAY_SOURCE_NONE, EXTDISPLAY_SOURCE_TOUCH, &source)) { r = -1; break; }
                if (s->wl.pointer && s->touch < 0) {
                    /* A local pointer can move the shared seat between remote events. */
                    motion(s, t, s->positioned ? s->pointer_x : POINTER_EXTENT / 2,
                                 s->positioned ? s->pointer_y : POINTER_EXTENT / 2);
                    uint32_t axis_source = source == EXTDISPLAY_SOURCE_WHEEL ? WL_POINTER_AXIS_SOURCE_WHEEL :
                        (source == EXTDISPLAY_SOURCE_FINGER || source == EXTDISPLAY_SOURCE_TOUCH) ? WL_POINTER_AXIS_SOURCE_FINGER :
                        WL_POINTER_AXIS_SOURCE_CONTINUOUS;
                    if (phase == EXTDISPLAY_PHASE_END || phase == EXTDISPLAY_PHASE_CANCEL) scroll_stop(s, t);
                    else if (dx || dy) {
                        if (s->scroll_axes && s->scroll_source != axis_source) {
                            scroll_stop(s, t);
                            zwlr_virtual_pointer_v1_frame(s->wl.pointer);
                        }
                        zwlr_virtual_pointer_v1_axis_source(s->wl.pointer, axis_source);
                        s->scroll_source = axis_source;
                        const double delta[] = { [WL_POINTER_AXIS_VERTICAL_SCROLL] = dy, [WL_POINTER_AXIS_HORIZONTAL_SCROLL] = dx };
                        for (unsigned ax = 0; ax < COUNT(delta); ax++) if (delta[ax]) {
                            zwlr_virtual_pointer_v1_axis(s->wl.pointer, t, ax, wl_fixed_from_double(delta[ax]));
                            if (axis_source != WL_POINTER_AXIS_SOURCE_WHEEL) s->scroll_axes |= 1u << ax;
                        }
                    }
                }
            } else {
                uint32_t x, y;
                int64_t button, state;
                if (position(j, &x, &y) || (i == BUTTON && (jobj_int_range(j, "button", BTN_LEFT, BTN_MIDDLE, &button) ||
                                                            jobj_int_range(j, "state", 0, 1, &state)))) { r = -1; break; }
                if (s->touch < 0) motion(s, t, x, y);
                if (i == BUTTON) {
                    unsigned before = held_buttons(s), bit = 1u << (button - BTN_LEFT);
                    if (state) s->buttons |= bit;
                    else s->buttons &= ~bit;
                    apply_buttons(s, t, before);
                }
            }
            if (s->wl.pointer) zwlr_virtual_pointer_v1_frame(s->wl.pointer);
            r = 1;
            break;
        }
        }
        if (r > 0 && s->options.synthetic) s->inputs[i]++;
        break;
    }
    json_object_put(j);
    return r < 0 ? -1 : 0;
}

static int start_stream(struct sender *s)
{
    static const struct { enum extdisplay_codec codec; uint32_t bit; } order[] = {
        { EXTDISPLAY_CODEC_HEVC, EXTDISPLAY_VCAP_HEVC }, { EXTDISPLAY_CODEC_H264, EXTDISPLAY_VCAP_H264 },
    };
    for (size_t i = 0; i < COUNT(order); i++) {
        if (!(s->codecs & order[i].bit) || (s->options.codec && s->options.codec != order[i].codec)) continue;
        s->config.codec = order[i].codec;
        char why[256] = "encoder unavailable";
        if (!extdisplay_encode_open(&s->config, &s->encoder, why, sizeof why)) break;
        fprintf(stderr, TAG ": %s encoder: %s\n", i == 0 ? "HEVC" : "H.264", why);
    }
    if (!s->encoder) return error("No usable encoder for the receiver's codec offer");
    if (!s->options.synthetic) {
        if (open_desktop(s) < 0) return -1;
    } else {
        size_t n;
        if (extdisplay_dimensions(s->config.width, s->config.height, &n) < 0 || !(s->wl.image.px = malloc(n)))
            return error("Cannot allocate synthetic frames");
        s->wl.image.w = (int)s->config.width;
        s->wl.image.h = (int)s->config.height;
    }
    char text[192];
    snprintf(text, sizeof text, "{\"type\":\"welcome\",\"locachy\":%d,\"extended\":true,"
             "\"input\":[\"key\",\"button\",\"cancel\",\"pointer\",\"scroll\"%s]}", EXTDISPLAY_SENDER_VERSION,
             s->caps & EXTDISPLAY_INPUT_TOUCH ? ",\"touch\"" : "");
    if (queue_frame(s, text, 0, 0) < 0) return -1;
    snprintf(text, sizeof text, "{\"type\":\"streamConfig\",\"codec\":\"%s\",\"width\":%u,\"height\":%u,\"framesPerSecond\":%u}",
             s->config.codec == EXTDISPLAY_CODEC_HEVC ? "hevc" : "h264", s->config.width, s->config.height, s->config.fps);
    if (queue_frame(s, text, 0, 0) < 0) return -1;
    s->phase = STREAMING;
    s->next_frame = base_monotonic_ms();
    s->next_ping = s->next_frame + PING_MS;
    if (s->options.gamepad) {
        char address[NI_MAXHOST + 10];
        snprintf(address, sizeof address, strchr(s->options.host, ':') ? "[%s]:%d" : "%s:%d",
                 s->options.host, LOCACHY_PERIPH_DEFAULT_PORT);
        char *argv[] = { PERIPH, "attach", s->options.peer, address, "hid", s->options.gamepad, NULL };
        const struct base_deadline d = { CLOCK_MONOTONIC, base_monotonic_ms() + 7000 };
        sigset_t mask;
        sigemptyset(&mask);
        struct base_child_spec child = {
            .argv = argv, .flags = BASE_CHILD_DEFAULT_NULL, .deadline = &d, .mask = &mask,
            .out = { .buf = s->gamepad_out, .cap = sizeof s->gamepad_out },
            .err = { .buf = s->gamepad_err, .cap = sizeof s->gamepad_err },
        };
        if (base_child_start(&s->gamepad, &child) < 0) fprintf(stderr, TAG ": warning: cannot start gamepad attach: %s; video continues\n", strerror(errno));
    }
    return 0;
}

static void gamepad_step(struct sender *s, struct pollfd *fds, size_t n)
{
    if (s->gamepad.phase == BC_DONE) return;
    int r = base_child_step(&s->gamepad, fds, n);
    if (!r) return;
    s->gamepad_out[strcspn(s->gamepad_out, "\r\n")] = '\0';
    if (r < 0 || !WIFEXITED(s->gamepad.status) || WEXITSTATUS(s->gamepad.status) ||
        unsigned_arg(s->gamepad_out, 1, UINT16_MAX, &s->gamepad_slot)) {
        const char *reason = *s->gamepad_err ? s->gamepad_err : r < 0 ? strerror(errno) : "no attachment slot received";
        fprintf(stderr, TAG ": warning: cannot attach gamepad (is periphd running?): %s; video continues\n", reason);
    }
    base_child_close(&s->gamepad);
}

static int session_loop(struct sender *s)
{
    int64_t hello_until = base_monotonic_ms() + HELLO_MS;
    while (!s->closing && !s->stop) {
        enum { SIGNAL, TLS, WAYLAND, CHILD };
        struct pollfd fds[CHILD + BASE_CHILD_POLL_MAX] = {
            [SIGNAL] = { s->sig, POLLIN, 0 }, [TLS] = { s->fd, 0, 0 }, [WAYLAND] = { -1, 0, 0 },
        };
        struct wl_display *display = s->wl.display;
        if (display && wl_display_dispatch_pending(display) < 0) return error("Host Wayland connection failed");
        if (s->wl.failed || (display && !s->wl.capture.session)) return error("Host output capture or output was lost");
        if (s->phase == STARTING) {
            if (start_stream(s) < 0) return -1;
            continue;
        }
        int64_t now = base_monotonic_ms(), wake = hello_until;
        int frame_due = 0;
        if (s->phase == WAIT_HELLO) {
            if (now >= hello_until) return error("Timed out waiting for receiver hello");
        } else {
            int at_limit = s->options.frames && s->frames == s->options.frames;
            if (at_limit && !s->first) { s->closing = FRAME_LIMIT; break; }
            wake = s->last_rx + IDLE_MS;
            if (now >= wake) return error("No traffic from the receiver for 8 seconds");
            if (s->capture_until && now >= s->capture_until) return error("Timed out waiting for first Wayland frame");
            if (s->capture_until && s->capture_until < wake) wake = s->capture_until;
            if (now >= s->next_ping) {
                if (queue_time(s, "ping", now) < 0) return -1;
                s->next_ping = now + PING_MS;
            }
            if (s->next_ping < wake) wake = s->next_ping;
            int can_capture = s->options.synthetic || !s->wl.capture.frame || (s->owed && s->wl.latest);
            if (!s->video_pending && !at_limit && can_capture) {
                frame_due = now >= s->next_frame;
                if (s->next_frame < wake) wake = s->next_frame;
            }
        }
        int timeout = wake > now ? (int)(wake - now) : 0;
        int retry_write = s->first && s->write_wait == POLLIN;
        int retry_read = s->read_wait == POLLOUT;
        fds[TLS].events = retry_write ? POLLIN : retry_read ? POLLOUT : POLLIN | (s->first ? POLLOUT : 0);
        int pending = !retry_read && SSL_pending(s->ssl) > 0;
        if (pending) timeout = 0;
        size_t nchild = 0;
        if (s->gamepad.phase != BC_DONE) {
            int child_timeout;
            nchild = base_child_pollfds(&s->gamepad, fds + CHILD, &child_timeout);
            if (child_timeout >= 0 && child_timeout < timeout) timeout = child_timeout;
        }
        if (display) {
            int prep = wl_poll_prepare(display, &fds[WAYLAND]);
            if (prep > 0) continue;
            if (prep < 0) return error("Cannot prepare host Wayland events");
        }
        int n = wait_fds(s, fds, CHILD + nchild, timeout);
        if (display && wl_poll_finish(display, fds[WAYLAND].revents, n) < 0) return error("Cannot read host Wayland events");
        if (n < 0) return error("Polling extended-display session failed");
        if (s->stop) break;
        gamepad_step(s, fds + CHILD, nchild);
        /* Read first on ordinary readiness so kf/input precede the next frame. */
        short ready = fds[TLS].revents;
        if (ready & POLLNVAL) return error("Extended-display socket was lost");
        if (retry_write && (pending || (ready & (POLLIN | POLLHUP | POLLERR))) && write_tls(s) < 0) return -1;
        if ((!s->first || s->write_wait != POLLIN) &&
            (pending || (ready & (s->read_wait | POLLHUP | POLLERR)))) {
            unsigned char buffer[16384];
            for (int i = 0; i < 16 && !s->closing; i++) {
                size_t got;
                ERR_clear_error();
                errno = 0;
                int r = SSL_read_ex(s->ssl, buffer, sizeof buffer, &got);
                s->read_wait = POLLIN;
                if (r != 1) {
                    int e = SSL_get_error(s->ssl, r);
                    if (e == SSL_ERROR_WANT_READ) break;
                    if (e == SSL_ERROR_WANT_WRITE) { s->read_wait = POLLOUT; break; }
                    if (e == SSL_ERROR_ZERO_RETURN) {
                        s->closing = TLS_EOF;
                        if (s->phase == WAIT_HELLO || extdisplay_parser_eof(&s->parser) < 0)
                            return error("Receiver closed an incomplete session");
                        break;
                    }
                    return tls_error("receive extended-display frame");
                }
                if (extdisplay_parser_feed(&s->parser, buffer, got, receive, s) < 0)
                    return error("Malformed or unserviceable receiver frame");
            }
        }
        if (s->phase != STREAMING || s->closing) continue;
        if (s->first && s->write_wait == POLLOUT && s->read_wait != POLLOUT && (ready & POLLOUT) && write_tls(s) < 0) return -1;
        if (frame_due && !s->video_pending) {
            s->next_frame = base_monotonic_ms() + 1000 / s->config.fps;
            if (!s->options.synthetic) {
                /* What is owed of the newest capture goes out before a newer one is asked for;
                 * on a static screen that newer one may not come at all. */
                if (s->owed && s->wl.latest) {
                    if (encode(s, s->wl.latest) < 0) return -1;
                } else if (!s->wl.capture.frame && !s->capture_until) wl_capture_next_frame(&s->wl.capture);
            } else {
                struct wl_image *im = &s->wl.image;
                unsigned shift = s->frames * 5u;
                for (int y = 0; y < im->h; y++) for (int x = 0; x < im->w; x++)
                    im->px[(size_t)y * im->w + x] = 0xff000000u | (((x + shift) & 255u) << 16) |
                                                    (((y + shift) & 255u) << 8) | ((x ^ y) & 255u);
                if (encode(s, im) < 0) return -1;
            }
        }
    }
    if (s->phase != STREAMING && !s->stop) return error("Receiver closed before the video stream started");
    if (s->closing == TLS_EOF) return 0;

    struct base_deadline d = { CLOCK_MONOTONIC, base_monotonic_ms() + 350 };
    if (queue_frame(s, "{\"type\":\"closing\"}", 0, 0) < 0) return -1;
    /* A latched stop must not prevent the final write. */
    while (s->first) {
        if (write_tls(s) < 0) return s->closing == PEER_CLOSING ? 0 : -1;
        if (!s->first) break;
        struct pollfd p = { s->fd, s->write_wait, 0 };
        int left = base_deadline_left_ms(&d);
        if (left <= 0 || poll(&p, 1, left) <= 0)
            return s->closing == PEER_CLOSING ? 0 : error("Cannot flush closing frame");
    }
    (void)SSL_shutdown(s->ssl);
    return 0;
}

int main(int argc, char **argv)
{
    struct sender s = { .fd = -1, .sig = -1, .touch = -1, .gamepad.phase = BC_DONE };
    static const struct option opts[] = {
        { "peer", required_argument, NULL, 'p' }, { "code", required_argument, NULL, 'c' },
        { "output", required_argument, NULL, 'o' }, { "codec", required_argument, NULL, 'v' },
        { "sw", no_argument, NULL, 'w' }, { "gamepad", required_argument, NULL, 'g' },
        { "peers-dir", required_argument, NULL, 'd' }, { "synthetic-frames", required_argument, NULL, 'n' },
        { "synthetic", no_argument, NULL, 's' }, { "help", no_argument, NULL, 'h' }, { NULL, 0, NULL, 0 }
    };
    struct options *o = &s.options;
    o->peers = "/etc/locachy/peers";
    int opt, r = 0;
    while ((opt = getopt_long(argc, argv, "", opts, NULL)) != -1) {
        switch (opt) {
        case 'p': o->peer = optarg; break;
        case 'c': o->code = optarg; break;
        case 'o': o->output = optarg; break;
        case 'v':
            if (!strcmp(optarg, "auto")) o->codec = EXTDISPLAY_CODEC_NONE;
            else if (!strcmp(optarg, "h264")) o->codec = EXTDISPLAY_CODEC_H264;
            else if (!strcmp(optarg, "hevc")) o->codec = EXTDISPLAY_CODEC_HEVC;
            else r = -1;
            break;
        case 'w': o->sw = 1; break;
        case 'g': o->gamepad = optarg; break;
        case 'd': o->peers = optarg; break;
        case 'n':
            if (unsigned_arg(optarg, 0, UINT_MAX, &o->frames)) r = -1;
            else o->synthetic = 1;
            break;
        case 's': o->synthetic = 1; break;
        case 'h': r = 1; break;
        default: r = -1; break;
        }
        if (r) break;
    }
    if (!r) {
        if (argc - optind != 1 || !!o->peer == !!o->code || (o->gamepad && !o->peer) ||
            (o->peer && !base_valid_app_name(o->peer, 0)) || (o->output && (!*o->output || o->synthetic))) r = -1;
        else {
            const char *text = argv[optind], *host = text, *end = text + strlen(text), *port = NULL;
            if (*host == '[') {
                end = strchr(++host, ']');
                if (!end || (end[1] && end[1] != ':')) r = -1;
                else if (end[1]) port = end + 2;
            } else {
                const char *colon = strchr(host, ':');
                if (colon && !strchr(colon + 1, ':')) { end = colon; port = colon + 1; }
            }
            size_t n = !r ? (size_t)(end - host) : 0;
            unsigned port_num = EXTDISPLAY_BROKER_PORT;
            if (!r && (!n || n >= sizeof o->host || (port && unsigned_arg(port, 1, UINT16_MAX, &port_num)))) r = -1;
            if (!r) {
                memcpy(o->host, host, n);
                o->host[n] = '\0';
                snprintf(o->port, sizeof o->port, "%u", (unsigned)(uint16_t)port_num);
            }
        }
    }
    if (r) {
        fprintf(r > 0 ? stdout : stderr, "%s\n", _("Usage: locachy-extdisplay-send HOST[:PORT] (--peer PEER_ID | --code BASE32_CODE) "
            "[--output NAME] [--codec auto|h264|hevc] [--sw] [--gamepad HID_DEV_ID] [--peers-dir DIR] "
            "[--synthetic-frames N | --synthetic]"));
        return r > 0 ? 0 : 2;
    }
    if (s.options.peer) {
        char path[PATH_MAX], text[8192];
        /* Only an absent record permits the other layout, not a broken/denied record. */
        int fd = -1;
        const char *const forms[] = { "%s/peers/%s.json", "%s/client/%s/peer.json" };
        for (size_t i = 0; i < COUNT(forms); i++) {
            if ((size_t)snprintf(path, sizeof path, forms[i], s.options.peers, s.options.peer) >= sizeof path) {
                r = error("Peer record path is too long");
                goto done;
            }
            fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
            if (fd >= 0 || errno != ENOENT) break;
        }
        if (fd < 0) {
            fprintf(stderr, TAG ": cannot open peer record %s: %s\n", path, strerror(errno));
            r = -1;
        } else {
            ssize_t n = base_read_regular_fd(fd, text, sizeof text);
            close(fd);
            struct json_object *obj = n > 0 ? jobj_parse_strict(text, (size_t)n, 16, 1) : NULL;
            OPENSSL_cleanse(text, sizeof text);
            if (!obj) r = error("Peer record is not readable JSON");
            else {
                const char *identity = jobj_str_strict(obj, "extdisplay_identity");
                const char *hex = jobj_str_strict(obj, "extdisplay_psk_hex");
                int valid = identity && *identity && strlen(identity) < sizeof s.credentials.identity &&
                    hex && strlen(hex) == 2 * sizeof s.credentials.psk &&
                    base_hex_decode(hex, s.credentials.psk, sizeof s.credentials.psk) == 0;
                if (valid) strcpy(s.credentials.identity, identity);
                if (hex) OPENSSL_cleanse((char *)hex, strlen(hex));
                json_object_put(obj);
                r = valid ? 0 : error("Peer record needs an extended-display identity and a 16-byte hexadecimal PSK");
            }
        }
    } else {
        unsigned bits = 0, value = 0, size = 0, symbols = 0;
        r = -1;
        for (const char *p = s.options.code; *p; p++) {
            unsigned char c = (unsigned char)*p;
            if (c == '-' || c == ' ') continue;
            if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
            if (++symbols > EXTDISPLAY_BROKER_CODE_SYMBOLS) { symbols = 0; break; }
            if (c >= 'A' && c <= 'Z') value = value * 32 + c - 'A';
            else if (c >= '2' && c <= '7') value = value * 32 + c - '2' + 26;
            else { symbols = 0; break; }
            bits += 5;
            if (bits >= 8) {
                bits -= 8;
                s.credentials.psk[size++] = (unsigned char)(value >> bits);
                value &= (1u << bits) - 1;
            }
        }
        if (symbols == EXTDISPLAY_BROKER_CODE_SYMBOLS && size == sizeof s.credentials.psk && value == 0) {
            strcpy(s.credentials.identity, EXTDISPLAY_BROKER_IDENTITY);
            r = 0;
        }
        OPENSSL_cleanse(&value, sizeof value);
        OPENSSL_cleanse(s.options.code, strlen(s.options.code));
        if (r < 0) error("Pairing code must be a 26-symbol Base32 PSK");
    }
    if (r == 0) {
        const int sigs[] = { SIGINT, SIGTERM };
        s.sig = base_signalfd_open(sigs, COUNT(sigs), 1, NULL);
        if (s.sig < 0 || signal(SIGPIPE, SIG_IGN) == SIG_ERR) r = error("Cannot set up signal handling");
        else if (connect_tls(&s) == 0) r = session_loop(&s);
        else r = -1;
    }
done:;
    struct desktop *w = &s.wl;
    release_input(&s, (uint32_t)base_monotonic_ms());
    if (w->display) {
        wl_capture_free(&w->capture);
        if (w->keyboard) zwp_virtual_keyboard_v1_destroy(w->keyboard);
        if (w->pointer) zwlr_virtual_pointer_v1_destroy(w->pointer);
        while (w->outputs) {
            struct output *out = w->outputs;
            w->outputs = out->next;
            wl_output_unwatch(&out->watch);
            free(out);
        }
        (void)wl_display_flush(w->display);
        wl_display_disconnect(w->display);
        while (w->heads.first) {
            struct wl_head *h = w->heads.first;
            w->heads.first = h->next;
            while (h->modes) {
                struct wl_head_mode *mode = h->modes;
                h->modes = mode->next;
                free(mode);
            }
            free(h);
        }
        if (*w->virtual_name) (void)virtual_request("virtual-remove", w->virtual_name);
    }
    xkb_state_unref(w->keysym_state);
    wl_image_free(&w->image);
    wl_image_free(&w->scaled);
    extdisplay_encode_close(s.encoder);
    while (s.first) remove_frame(&s);
    extdisplay_parser_clear(&s.parser);
    SSL_free(s.ssl);
    OPENSSL_cleanse(s.credentials.psk, sizeof s.credentials.psk);
    if (s.fd >= 0) close(s.fd);
    if (s.sig >= 0) close(s.sig);
    /* An attach racing with closing may already have obtained its slot. Let
     * the bounded command finish so that slot can also be detached. */
    while (s.gamepad.phase != BC_DONE) {
        struct pollfd fds[BASE_CHILD_POLL_MAX];
        int timeout;
        size_t n = base_child_pollfds(&s.gamepad, fds, &timeout);
        if (poll(fds, n, timeout) < 0) {
            if (errno == EINTR) continue;
            base_child_close(&s.gamepad);
            fprintf(stderr, TAG ": warning: cannot read pending gamepad attachment: %s\n", strerror(errno));
            break;
        }
        gamepad_step(&s, fds, n);
    }
    if (s.gamepad_slot) {
        char slot[16], err[256];
        snprintf(slot, sizeof slot, "%u", s.gamepad_slot);
        char *gargv[] = { PERIPH, "detach", slot, NULL };
        int dr = base_run_capture(gargv, NULL, 0, err, sizeof err, 2000);
        if (dr) fprintf(stderr, TAG ": warning: gamepad detach: %s\n", *err ? err : dr < 0 ? strerror(errno) : "periphd refused detach");
    }
    if (s.options.synthetic) {
        fprintf(stderr, "synthetic input:");
        for (size_t i = 0; i < COUNT(input_names); i++) fprintf(stderr, " %s=%u", input_names[i], s.inputs[i]);
        fputc('\n', stderr);
    }
    return r < 0 && !s.stop ? 1 : 0;
}
