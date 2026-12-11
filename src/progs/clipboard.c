/* The host clipboard: one current selection and one primary selection in
 * RAM, outside every app and display cgroup. Wayland may go away; the local
 * socket continues to serve term. No history, no content files or logs.
 *
 * clipboard [--serve] [--limit BYTES] [--timeout MS]
 * clipboard get|set|clear [--primary]
 * clipboard get|set --png        an image (image/png) in the regular selection
 * clipboard sync | check GENERATION | freeze CGROUP | status
 * LOCACHY_CLIPBOARD_SOCKET and WAYLAND_DISPLAY select private test instances.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "base.h"
#include "clipboard.h"
#include "file-io.h"
#include "wl-client.h"
#include "ext-data-control-v1-client-protocol.h"

#define RETRY_FIRST_MS 200
#define RETRY_EXISTS_MAX_MS 1000
#define RETRY_MAX_MS 5000
#define TAKEOVER_DELAY_MS 200
static size_t limit = CLIPBOARD_DEFAULT_LIMIT;
static int transfer_ms = 2000;
static volatile sig_atomic_t stopping;
static uint64_t generation;
static int64_t retry_at;
static struct wl_display *display;
static struct wl_registry *registry;
static struct wl_seat *seat;
static struct ext_data_control_manager_v1 *manager;
static struct ext_data_control_device_v1 *device;
static int disconnected;
static int watch_fd = -1;
static int retry_delay_ms = RETRY_FIRST_MS;
static char watch_dir[PATH_MAX], watch_name[256];

struct blob {
    int fd;
    size_t size, refs;
};
struct format {
    char *mime;
    struct blob *blob;
};
struct contents {
    struct format *formats;
    size_t count;
};
struct offer {
    struct ext_data_control_offer_v1 *object;
    struct contents data;
    size_t index, total;
    int pipe, data_fd;
    int64_t until;
};
struct source {
    struct ext_data_control_source_v1 *object;
    struct contents data;
    char marker[96];
    int selection;
    struct source *next;
};
struct selection {
    struct contents saved;
    struct offer *offer;
    struct source *source;
    int initial, failed, needs_publish, present, publishing;
    int64_t takeover_at;
    uint64_t revision, sent_revision;
    struct wl_callback *published;
};
static struct selection selections[CLIPBOARD_SELECTIONS];
static struct source *sources;
struct sending {
    int fd;
    size_t offset;
    struct blob *blob;
    int64_t until;
    struct sending *next;
};
static struct sending *sends;
enum barrier_phase {
    CLIENT_REQUEST, BARRIER_CAPTURE, BARRIER_FINISH, BARRIER_INTERRUPTED
};
struct client {
    int fd;
    enum barrier_phase phase;
    int64_t until;
    uint64_t snapshot;
    struct clipboard_message message;
    struct wl_callback *callback;
    struct client *next;
};
static struct client *clients;

static void blob_drop(struct blob *b)
{
    if (b && --b->refs == 0) {
        close(b->fd);
        free(b);
    }
}

static void contents_drop(struct contents *c)
{
    for (size_t i = 0; i < c->count; i++) {
        free(c->formats[i].mime);
        blob_drop(c->formats[i].blob);
    }
    free(c->formats);
    memset(c, 0, sizeof *c);
}

static int add_format(struct contents *c, const char *mime, struct blob *b)
{
    if (c->count >= SIZE_MAX / sizeof *c->formats) return -1;
    char *name = strdup(mime);
    struct format *p = name ? realloc(c->formats, (c->count + 1) * sizeof *p) : NULL;
    if (!p) { free(name); return -1; }
    c->formats = p;
    c->formats[c->count++] = (struct format){ name, b };
    if (b) b->refs++;
    return 0;
}

static int copy_contents(struct contents *dst, const struct contents *src)
{
    for (size_t i = 0; i < src->count; i++) {
        if (add_format(dst, src->formats[i].mime, src->formats[i].blob) < 0) {
            contents_drop(dst);
            return -1;
        }
    }
    return 0;
}

/* When mime != NULL, prefer an exact MIME match and fall back to RFC 2045/2046
 * case-insensitive matching (e.g. text/plain;charset=UTF-8 vs utf-8); when
 * mime == NULL, find the best-ranked text blob via clipboard_text_mime_rank(). */
static struct blob *find_format(const struct contents *c, const char *mime)
{
    struct blob *best = NULL;
    int best_rank = -1;
    for (size_t i = 0; i < c->count; i++) {
        if (mime) {
            if (strcmp(c->formats[i].mime, mime) == 0) return c->formats[i].blob;
            if (!best && strcasecmp(c->formats[i].mime, mime) == 0) best = c->formats[i].blob;
        } else {
            int rank = clipboard_text_mime_rank(c->formats[i].mime);
            if (rank >= 0 && c->formats[i].blob && (!best || rank < best_rank)) {
                best = c->formats[i].blob;
                best_rank = rank;
            }
        }
    }
    return best;
}

static void offer_drop(struct offer *o)
{
    if (!o) return;
    if (o->pipe >= 0) close(o->pipe);
    if (o->data_fd >= 0) close(o->data_fd);
    if (o->object) ext_data_control_offer_v1_destroy(o->object);
    contents_drop(&o->data);
    free(o);
}

static void source_drop(struct source *s)
{
    if (!s) return;
    if (selections[s->selection].source == s) selections[s->selection].source = NULL;
    struct source **p = &sources;
    while (*p && *p != s) p = &(*p)->next;
    if (*p) *p = s->next;
    ext_data_control_source_v1_destroy(s->object);
    contents_drop(&s->data);
    free(s);
}

static void source_send(void *data, struct ext_data_control_source_v1 *object, const char *mime, int fd)
{
    (void)object;
    struct source *s = data;
    struct blob *b = find_format(&s->data, mime);
    struct sending *send = b ? calloc(1, sizeof *send) : NULL;
    if (!send || fcntl(fd, F_SETFL, O_NONBLOCK) < 0) {
        free(send);
        close(fd);
        return;
    }
    b->refs++;
    *send = (struct sending){ .fd = fd, .blob = b, .until = base_monotonic_ms() + transfer_ms, .next = sends };
    sends = send;
}

static void source_cancelled(void *data, struct ext_data_control_source_v1 *object)
{
    (void)object;
    source_drop(data);
}

static const struct ext_data_control_source_v1_listener source_listener = {
    .send = source_send, .cancelled = source_cancelled,
};

static void publish(int which);

static void published_done(void *data, struct wl_callback *callback, uint32_t serial)
{
    (void)serial;
    struct selection *sel = data;
    wl_callback_destroy(callback);
    sel->published = NULL;
    sel->publishing = 0;
    if (sel->needs_publish) publish((int)(sel - selections));
}
static const struct wl_callback_listener published_listener = { .done = published_done };

static void publish(int which)
{
    struct selection *sel = &selections[which];
    if (!device || !sel->needs_publish || sel->publishing) return;
    sel->needs_publish = 0;
    sel->takeover_at = 0;
    sel->publishing = 1;
    sel->sent_revision = sel->revision;
    struct ext_data_control_source_v1 *obj = NULL;
    if (sel->present) {
        struct source *s = calloc(1, sizeof *s);
        uint64_t nonce[2];
        if (!s || copy_contents(&s->data, &sel->saved) < 0 ||
            base_read_bytes("/dev/urandom", nonce, sizeof nonce) != (ssize_t)sizeof nonce) {
            if (s) { contents_drop(&s->data); free(s); }
            sel->failed = 1;
            sel->publishing = 0;
            return;
        }
        s->selection = which;
        snprintf(s->marker, sizeof s->marker, "application/x-locachy-clipboard-%016" PRIx64 "%016" PRIx64,
                 nonce[0], nonce[1]);
        s->object = ext_data_control_manager_v1_create_data_source(manager);
        ext_data_control_source_v1_add_listener(s->object, &source_listener, s);
        for (size_t i = 0; i < s->data.count; i++)
            ext_data_control_source_v1_offer(s->object, s->data.formats[i].mime);
        /* Only an offer from our still-live source with this random marker is
         * ours: a different client replaying an old marker cannot hide its offer. */
        ext_data_control_source_v1_offer(s->object, s->marker);
        s->next = sources;
        sources = s;
        sel->source = s;
        obj = s->object;
    }
    if (which == CLIPBOARD_PRIMARY) ext_data_control_device_v1_set_primary_selection(device, obj);
    else ext_data_control_device_v1_set_selection(device, obj);
    sel->published = wl_display_sync(display);
    wl_callback_add_listener(sel->published, &published_listener, sel);
}

enum selection_change { SELECTION_LOCAL, SELECTION_OFFER, SELECTION_REMOTE_CLEAR };

/* Move a completed snapshot into storage; a live source owns its own refs
 * until the compositor cancels it, independently of saved or held contents. */
static void selection_commit(int which, struct contents *next, int present, enum selection_change change)
{
    struct selection *sel = &selections[which];
    contents_drop(&sel->saved);
    if (next) {
        sel->saved = *next;
        *next = (struct contents){ 0 };
    }
    offer_drop(sel->offer);
    sel->offer = NULL;
    sel->present = present;
    sel->failed = 0;
    sel->takeover_at = 0;
    sel->revision++;
    if (change != SELECTION_OFFER) generation++; /* An offer counts when it starts. */
    /* Do not steal primary during a drag, and defer regular takeover briefly so
     * live clients finish confirmation probes or same-gesture writes before
     * seat->selection_serial advances; sync/freeze still takes over at once. */
    if (change == SELECTION_LOCAL) {
        sel->needs_publish = 1;
        publish(which);
    } else if (change == SELECTION_OFFER && which == CLIPBOARD_REGULAR && device) {
        sel->takeover_at = base_monotonic_ms() + TAKEOVER_DELAY_MS;
    }
}

static void offer_fail(struct selection *sel, const char *msg)
{
    offer_drop(sel->offer);
    sel->offer = NULL;
    sel->takeover_at = 0;
    sel->failed = 1;
    fprintf(stderr, "clipboard: %s\n", msg);
}

static void receive_next(int which)
{
    struct selection *sel = &selections[which];
    struct offer *o = sel->offer;
    if (!o) return;
    if (o->index == o->data.count) {
        selection_commit(which, &o->data, 1, SELECTION_OFFER);
        return;
    }
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC | O_NONBLOCK) < 0) {
        offer_fail(sel, "cannot allocate a selection transfer");
        return;
    }
    o->data_fd = memfd_create("clipboard-format", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (o->data_fd < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        offer_fail(sel, "cannot allocate a selection transfer");
        return;
    }
    o->pipe = pipefd[0];
    /* The source owns the write end; leave its ordinary blocking semantics
     * intact. Our read end is nonblocking. */
    fcntl(pipefd[1], F_SETFL, fcntl(pipefd[1], F_GETFL) & ~O_NONBLOCK);
    ext_data_control_offer_v1_receive(o->object, o->data.formats[o->index].mime, pipefd[1]);
    close(pipefd[1]);
}

static void offer_mime(void *data, struct ext_data_control_offer_v1 *object, const char *mime)
{
    (void)object;
    struct offer *o = data;
    if (strcmp(mime, "SAVE_TARGETS") == 0) return;
    for (size_t i = 0; i < o->data.count; i++) {
        if (strcmp(mime, o->data.formats[i].mime) == 0) return;
    }
    size_t cost = strlen(mime) + 1 + sizeof(struct format);
    if (cost > limit - o->total || add_format(&o->data, mime, NULL) < 0) o->until = 0;
    else o->total += cost;
}

static const struct ext_data_control_offer_v1_listener offer_listener = { .offer = offer_mime };

static void device_offer(void *data, struct ext_data_control_device_v1 *d, struct ext_data_control_offer_v1 *object)
{
    (void)data; (void)d;
    struct offer *o = calloc(1, sizeof *o);
    if (!o) { disconnected = 1; return; }
    o->object = object;
    o->pipe = o->data_fd = -1;
    o->until = base_monotonic_ms() + transfer_ms;
    ext_data_control_offer_v1_add_listener(object, &offer_listener, o);
}

static void new_selection(int which, struct ext_data_control_offer_v1 *object)
{
    struct selection *sel = &selections[which];
    struct offer *o = object ? ext_data_control_offer_v1_get_user_data(object) : NULL;
    int initial = sel->initial;
    sel->initial = 0;
    if (o && sel->source) {
        for (size_t i = 0; i < o->data.count; i++) {
            if (strcmp(o->data.formats[i].mime, sel->source->marker) == 0) {
                offer_drop(o);
                return;
            }
        }
    }
    /* A local update while Wayland was frozen wins over the stale initial
     * selection. No Wayland response is needed for the local SET reply. */
    if (initial && sel->needs_publish) {
        offer_drop(o);
        publish(which);
        return;
    }
    if (!o && initial && sel->present) {
        sel->needs_publish = 1;
        publish(which);
        return;
    }
    if (sel->needs_publish && sel->publishing && sel->revision != sel->sent_revision) {
        offer_drop(o);
        return;
    }
    if (!o) {
        selection_commit(which, NULL, 0, SELECTION_REMOTE_CLEAR);
        return;
    }
    offer_drop(sel->offer);
    sel->takeover_at = 0;
    sel->failed = 0;
    generation++;
    sel->revision++;
    sel->offer = o;
    o->until = o->until == 0 ? 0 : base_monotonic_ms() + transfer_ms;
    receive_next(which);
}

static void device_selection(void *data, struct ext_data_control_device_v1 *d, struct ext_data_control_offer_v1 *o)
{ (void)data; (void)d; new_selection(CLIPBOARD_REGULAR, o); }
static void device_primary(void *data, struct ext_data_control_device_v1 *d, struct ext_data_control_offer_v1 *o)
{ (void)data; (void)d; new_selection(CLIPBOARD_PRIMARY, o); }
static void device_finished(void *data, struct ext_data_control_device_v1 *d)
{ (void)data; (void)d; disconnected = 1; }
static const struct ext_data_control_device_v1_listener device_listener = {
    .data_offer = device_offer, .selection = device_selection, .finished = device_finished,
    .primary_selection = device_primary,
};

static void global(void *data, struct wl_registry *r, uint32_t name, const char *interface, uint32_t version)
{
    (void)data;
    wl_bind_once(r, name, interface, version, &wl_seat_interface, 1, &seat, NULL, NULL);
    wl_bind_once(r, name, interface, version, &ext_data_control_manager_v1_interface, 1, &manager, NULL, NULL);
    if (seat && manager && !device) {
        for (int i = 0; i < CLIPBOARD_SELECTIONS; i++) selections[i].initial = 1;
        device = ext_data_control_manager_v1_get_data_device(manager, seat);
        ext_data_control_device_v1_add_listener(device, &device_listener, NULL);
    }
}
static void global_remove(void *data, struct wl_registry *r, uint32_t name) { (void)data; (void)r; (void)name; }
static const struct wl_registry_listener registry_listener = { global, global_remove };

static void retry_set(int64_t at) { retry_at = at; retry_delay_ms = RETRY_FIRST_MS; }

static void close_display_watch(void)
{
    if (watch_fd >= 0) close(watch_fd);
    watch_fd = -1;
    watch_dir[0] = watch_name[0] = '\0';
}

/* Resolve the Wayland socket path, plus the directory and filename to watch. */
static int display_socket_path(char *sock, size_t sock_size,
                               char *dir, size_t dir_size,
                               char *base, size_t base_size)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR"), *name = getenv("WAYLAND_DISPLAY");
    if (!name || !name[0]) name = "wayland-0";
    if (name[0] == '/') {
        if ((size_t)snprintf(sock, sock_size, "%s", name) >= sock_size) return -1;
    } else if (!runtime || !runtime[0] || base_path_join(sock, sock_size, runtime, name) < 0) {
        return -1;
    }
    const char *slash = strrchr(sock, '/');
    if (!slash || !slash[1] || base_path_parent(sock, dir, dir_size) < 0 ||
        strlen(slash + 1) >= base_size) return -1;
    strcpy(base, slash + 1);
    return 0;
}

static void open_display_watch(void)
{
    char sock[PATH_MAX], dir[PATH_MAX], base[256];
    if (display_socket_path(sock, sizeof sock, dir, sizeof dir, base, sizeof base) < 0) return;
    if (watch_fd >= 0 && strcmp(watch_dir, dir) == 0) {
        snprintf(watch_name, sizeof watch_name, "%s", base);
        return;
    }
    close_display_watch();
    const struct base_watch_spec spec = { dir, IN_CREATE | IN_MOVED_TO | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF };
    watch_fd = base_inotify_open(&spec, 1, NULL);
    if (watch_fd < 0) return;
    snprintf(watch_dir, sizeof watch_dir, "%s", dir);
    snprintf(watch_name, sizeof watch_name, "%s", base);
}

enum { WATCH_DISPLAY_MATCH = 1, WATCH_DISPLAY_LOST = 2 };

static void display_watch_event(const struct inotify_event *ev, void *arg)
{
    int *flags = arg;
    if (ev->mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF)) *flags |= WATCH_DISPLAY_LOST;
    else if ((ev->mask & IN_Q_OVERFLOW) || (ev->len && !strcmp(ev->name, watch_name)))
        *flags |= WATCH_DISPLAY_MATCH;
}

static void drop_display(void)
{
    for (struct client *c = clients; c; c = c->next) {
        if (c->callback) {
            wl_callback_destroy(c->callback);
            c->callback = NULL;
            c->phase = BARRIER_INTERRUPTED;
        } else if (c->phase == BARRIER_CAPTURE) {
            c->phase = BARRIER_FINISH;
        }
    }
    for (int i = 0; i < CLIPBOARD_SELECTIONS; i++) {
        if (selections[i].offer) selections[i].failed = 1;
        offer_drop(selections[i].offer);
        selections[i].offer = NULL;
        if (selections[i].published) wl_callback_destroy(selections[i].published);
        selections[i].published = NULL;
        selections[i].publishing = 0;
        selections[i].takeover_at = 0;
    }
    while (sources) source_drop(sources);
    if (device) ext_data_control_device_v1_destroy(device);
    if (manager) ext_data_control_manager_v1_destroy(manager);
    if (seat) wl_seat_destroy(seat);
    if (registry) wl_registry_destroy(registry);
    if (display) wl_display_disconnect(display);
    display = NULL; registry = NULL; seat = NULL; manager = NULL; device = NULL;
    disconnected = 0;
    open_display_watch();
    retry_set(base_monotonic_ms() + RETRY_FIRST_MS);
}

static int pending(void)
{
    for (int i = 0; i < CLIPBOARD_SELECTIONS; i++) {
        if (selections[i].failed) return CLIPBOARD_FAILED;
        if (selections[i].offer || selections[i].publishing || (device && selections[i].needs_publish)) return CLIPBOARD_BUSY;
    }
    return CLIPBOARD_OK;
}

static void callback_done(void *data, struct wl_callback *object, uint32_t serial)
{
    (void)serial;
    struct client *c = data;
    wl_callback_destroy(object);
    c->callback = NULL;
}
static const struct wl_callback_listener callback_listener = { .done = callback_done };

static void client_reply(struct client *c, int status, int data)
{
    c->message.status = (uint32_t)status;
    c->message.version = CLIPBOARD_VERSION;
    /* One small reply; an unread client never stalls the event loop. */
    const struct iovec iov = { &c->message, sizeof c->message };
    const struct base_packet_spec spec = { .max_bytes = sizeof c->message, .max_fds = data >= 0,
                                          .flags = BP_NONBLOCK };
    base_packet_sendv(c->fd, &iov, 1, &data, data >= 0, &spec);
    close(c->fd);
    c->fd = -1;
}

/* The selections as a sync left them, kept (blob references, no second copy
 * of the bytes) for a RESTORE of that sync's generation: a freeze asks for
 * it after its freezer write, when a copy that came in between, or one the
 * freeze cut short, would otherwise stand. Dropped after HOLD_MS. */
#define HOLD_MS 10000
static struct held {
    struct contents saved;
    int present;
    uint64_t revision;
} held[CLIPBOARD_SELECTIONS];
static uint64_t held_generation;
static int64_t held_until;
static int holding;

static void hold_release(void)
{
    for (int i = 0; i < CLIPBOARD_SELECTIONS; i++) contents_drop(&held[i].saved);
    holding = 0;
}

static void barrier_step(struct client *c)
{
    if (c->fd < 0 || c->callback || c->phase == BARRIER_INTERRUPTED) return;
    if (c->phase != CLIENT_REQUEST) {
        int status = pending();
        if (c->message.operation == CLIPBOARD_CHECK) {
            if (status == CLIPBOARD_OK && c->message.generation != generation) status = CLIPBOARD_BUSY;
            client_reply(c, status, -1);
            return;
        }
        if (status == CLIPBOARD_BUSY) return;
        if (status != CLIPBOARD_OK) { client_reply(c, status, -1); return; }
        if (!device || c->phase != BARRIER_CAPTURE) {
            if (c->snapshot != generation) {
                c->phase = display ? BARRIER_CAPTURE : BARRIER_FINISH;
                c->snapshot = generation;
                return;
            }
            c->message.generation = generation;
            hold_release();
            int held_ok = 1;
            for (int i = 0; i < CLIPBOARD_SELECTIONS; i++) {
                struct selection *sel = &selections[i];
                if (copy_contents(&held[i].saved, &sel->saved) < 0) {
                    hold_release();
                    held_ok = 0;
                    break;
                }
                held[i].present = sel->present;
                held[i].revision = sel->revision;
            }
            if (held_ok) {
                held_generation = generation;
                held_until = base_monotonic_ms() + HOLD_MS;
                holding = 1;
            }
            client_reply(c, CLIPBOARD_OK, -1);
            return;
        }
        /* Take over any prefetched selection immediately before sync/freeze finishes. */
        for (int i = 0; i < CLIPBOARD_SELECTIONS; i++) {
            if (selections[i].present && !selections[i].source) {
                selections[i].takeover_at = 0;
                selections[i].needs_publish = 1;
                publish(i);
            }
        }
        c->phase = BARRIER_FINISH;
    } else {
        c->phase = display ? BARRIER_CAPTURE : BARRIER_FINISH;
    }
    c->snapshot = generation;
    if (!display) return;
    c->callback = wl_display_sync(display);
    wl_callback_add_listener(c->callback, &callback_listener, c);
}

static void sweep(void)
{
    int64_t t = base_monotonic_ms();
    if (holding && t >= held_until) hold_release();
    for (int i = 0; i < CLIPBOARD_SELECTIONS; i++) {
        struct selection *sel = &selections[i];
        if (sel->offer && t >= sel->offer->until)
            offer_fail(sel, "selection transfer timed out");
        if (device && sel->takeover_at && t >= sel->takeover_at) {
            sel->takeover_at = 0;
            if (sel->present && !sel->source && !sel->offer && !sel->failed) {
                sel->needs_publish = 1;
                publish(i);
            }
        }
    }
    for (struct sending **p = &sends; *p;) {
        struct sending *s = *p;
        int done = t >= s->until;
        if (!done) {
            char buf[65536];
            size_t left = s->blob->size - s->offset;
            ssize_t n = left ? pread(s->blob->fd, buf, left < sizeof buf ? left : sizeof buf, (off_t)s->offset) : 0;
            if (n == 0) done = 1;
            else if (n < 0) done = errno != EINTR;
            else {
                ssize_t w = write(s->fd, buf, (size_t)n);
                if (w > 0) {
                    s->offset += (size_t)w;
                    s->until = t + transfer_ms; /* no-progress deadline, not a payload-size deadline */
                    if (s->offset >= s->blob->size) done = 1;
                } else if (w < 0 && errno != EINTR && errno != EAGAIN) done = 1;
            }
        }
        if (done) { *p = s->next; close(s->fd); blob_drop(s->blob); free(s); }
        else p = &s->next;
    }
    for (struct client **p = &clients; *p;) {
        struct client *c = *p;
        if (c->fd >= 0 && t >= c->until) client_reply(c, CLIPBOARD_FAILED, -1);
        if (c->fd < 0) {
            *p = c->next;
            if (c->callback) wl_callback_destroy(c->callback);
            free(c);
        } else p = &c->next;
    }
}

static void stop(int sig) { (void)sig; stopping = 1; }

static void install_signal_handlers(void)
{
    struct sigaction sa = { .sa_handler = stop };
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
}

int main(int argc, char **argv)
{
    if (argc > 1 && argv[1][0] != '-') {
        int primary = argc > 2 && strcmp(argv[2], "--primary") == 0, status;
        int png = argc > 2 && strcmp(argv[2], "--png") == 0;
        if (strcmp(argv[1], "set") == 0) {
            char *data = NULL, buf[65536];
            size_t size = 0;
            ssize_t n;
            while ((n = read(STDIN_FILENO, buf, sizeof buf)) != 0) {
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 || (size_t)n > limit - size) { free(data); return 1; }
                char *p = realloc(data, size + (size_t)n);
                if (!p) { free(data); return 1; }
                data = p; memcpy(data + size, buf, (size_t)n); size += (size_t)n;
            }
            status = png ? clipboard_set_png(data, size) : clipboard_set(primary, data, size);
            free(data);
        } else if (strcmp(argv[1], "get") == 0) {
            int fd;
            size_t size;
            status = png ? clipboard_get_png(&fd, &size) : clipboard_get(primary, &fd, &size);
            if (status == CLIPBOARD_OK) {
                char buf[65536];
                for (size_t offset = 0; offset < size;) {
                    ssize_t n = pread(fd, buf, size - offset < sizeof buf ? size - offset : sizeof buf, (off_t)offset);
                    if (n <= 0 || base_write_all(STDOUT_FILENO, buf, (size_t)n, 0) < 0) { close(fd); return 1; }
                    offset += (size_t)n;
                }
                close(fd);
            }
        } else if (strcmp(argv[1], "clear") == 0) {
            status = clipboard_clear(primary);
        } else if (strcmp(argv[1], "sync") == 0) {
            uint64_t token;
            status = clipboard_sync(&token);
            if (status == CLIPBOARD_OK) printf("%" PRIu64 "\n", token);
        } else if (strcmp(argv[1], "check") == 0 && argc == 3) {
            char *end;
            uint64_t token = strtoull(argv[2], &end, 10);
            if (!argv[2][0] || *end) return 1;
            status = clipboard_check(token);
        } else if (strcmp(argv[1], "freeze") == 0 && argc == 3) {
            status = clipboard_freeze(argv[2]);
        } else if (strcmp(argv[1], "status") == 0) {
            struct clipboard_message m = { .version = CLIPBOARD_VERSION, .operation = CLIPBOARD_STATUS };
            int fd = -1;
            status = clipboard_request(&m, &fd, CLIPBOARD_TIMEOUT_MS);
            if (fd >= 0) close(fd);
            printf("generation=%" PRIu64 " wayland=%s state=%s\n", m.generation, m.length ? "connected" : "disconnected",
                   clipboard_error(status));
        } else {
            return 2;
        }
        if (status == CLIPBOARD_NO_TEXT && png) fprintf(stderr, "clipboard: clipboard has no image\n");
        else if (status != CLIPBOARD_OK) fprintf(stderr, "clipboard: %s\n", clipboard_error(status));
        return status == CLIPBOARD_OK ? 0 : status;
    }

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--serve") == 0) continue;
        char *end;
        if (++i >= argc) return 2;
        unsigned long long n = strtoull(argv[i], &end, 10);
        if (!argv[i][0] || *end || !n) return 2;
        if (strcmp(argv[i - 1], "--limit") == 0 && n <= SIZE_MAX) limit = (size_t)n;
        else if (strcmp(argv[i - 1], "--timeout") == 0 && n < CLIPBOARD_TIMEOUT_MS - 100) transfer_ms = (int)n;
        else return 2;
    }

    const char *path = getenv("LOCACHY_CLIPBOARD_SOCKET");
    if (!path) path = CLIPBOARD_SOCKET;
    if (path[0] != '/') return 1;
    mkdir("/run/locachy", 0755);
    int listener = base_unix_listen(path, SOCK_SEQPACKET | SOCK_NONBLOCK, 0600);
    if (listener < 0) { perror("clipboard: listen"); return 1; }
    signal(SIGPIPE, SIG_IGN);
    sigset_t sigmask, oldmask;
    sigemptyset(&sigmask);
    sigaddset(&sigmask, SIGTERM); sigaddset(&sigmask, SIGINT);
    int sigfd = -1;
    if (sigprocmask(SIG_BLOCK, &sigmask, &oldmask) == 0 &&
        (sigfd = signalfd(-1, &sigmask, SFD_NONBLOCK | SFD_CLOEXEC)) < 0)
        sigprocmask(SIG_SETMASK, &oldmask, NULL);
    if (sigfd < 0) install_signal_handlers();
    struct pollfd stack_p[32], *heap_p = NULL;
    size_t heap_cap = 0;
    while (!stopping) {
        if (!display) {
            if (watch_fd < 0) open_display_watch();
            int64_t t = retry_at >= 0 ? base_monotonic_ms() : -1;
            if (retry_at >= 0 && t >= retry_at) {
                char sock[PATH_MAX], dir[PATH_MAX], base[256];
                struct sockaddr_un address = { .sun_family = AF_UNIX };
                if (display_socket_path(sock, sizeof sock, dir, sizeof dir, base, sizeof base) < 0 ||
                    strlen(sock) >= sizeof address.sun_path) {
                    retry_at = -1;
                } else {
                    memcpy(address.sun_path, sock, strlen(sock) + 1);
                    int dfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
                    if (dfd < 0) {
                        retry_at = t + 1000;
                    } else if (connect(dfd, (struct sockaddr *)&address, sizeof address) < 0) {
                        int err = errno;
                        close(dfd);
                        if (watch_fd >= 0 && err == ENOENT) {
                            retry_set(-1);
                        } else if (watch_fd >= 0 && (err == ECONNREFUSED || err == EAGAIN || err == EINPROGRESS)) {
                            int delay = retry_delay_ms < RETRY_EXISTS_MAX_MS ? retry_delay_ms : RETRY_EXISTS_MAX_MS;
                            retry_at = t + delay;
                            retry_delay_ms = RETRY_EXISTS_MAX_MS;
                        } else if (watch_fd < 0 || retry_delay_ms < RETRY_MAX_MS) {
                            retry_at = t + retry_delay_ms;
                            retry_delay_ms = retry_delay_ms < 1000 ? 1000 : RETRY_MAX_MS;
                        } else {
                            retry_set(-1);
                        }
                    } else if (!(display = wl_display_connect_to_fd(dfd))) {
                        close(dfd);
                        retry_at = t + RETRY_FIRST_MS;
                    } else {
                        close_display_watch();
                        retry_set(-1);
                        registry = wl_display_get_registry(display);
                        wl_registry_add_listener(registry, &registry_listener, NULL);
                    }
                }
            }
        }
        if (display && (wl_display_dispatch_pending(display) < 0 || disconnected)) drop_display();
        for (struct client *c = clients; c; c = c->next)
            if (c->phase != CLIENT_REQUEST) barrier_step(c);
        sweep();
        struct pollfd display_poll = { .fd = -1 };
        while (display) {
            int rc = wl_poll_prepare(display, &display_poll);
            if (rc == 0) break;
            if (rc < 0 || wl_display_dispatch_pending(display) < 0 || disconnected) { drop_display(); break; }
            for (struct client *c = clients; c; c = c->next)
                if (c->phase != CLIENT_REQUEST) barrier_step(c);
            sweep();
        }
        size_t n = 4 + CLIPBOARD_SELECTIONS;
        for (struct client *c = clients; c; c = c->next) n++;
        for (struct sending *s = sends; s; s = s->next) n++;
        struct pollfd *p = stack_p;
        if (n > sizeof stack_p / sizeof stack_p[0]) {
            if (n > heap_cap) {
                struct pollfd *grown = realloc(heap_p, n * sizeof *grown);
                if (!grown) { if (display) wl_poll_finish(display, 0, 0); break; }
                heap_p = grown; heap_cap = n;
            }
            p = heap_p;
        }
        p[0] = (struct pollfd){ .fd = listener, .events = POLLIN };
        p[1] = display ? display_poll : (struct pollfd){ .fd = -1 };
        p[2] = (struct pollfd){ .fd = !display ? watch_fd : -1, .events = POLLIN };
        p[3] = (struct pollfd){ .fd = sigfd, .events = POLLIN };
        for (int i = 0; i < CLIPBOARD_SELECTIONS; i++)
            p[4 + i] = (struct pollfd){ .fd = selections[i].offer ? selections[i].offer->pipe : -1, .events = POLLIN };
        size_t i = 4 + CLIPBOARD_SELECTIONS;
        for (struct client *c = clients; c; c = c->next)
            p[i++] = (struct pollfd){ .fd = c->fd, .events = c->phase == CLIENT_REQUEST ? POLLIN : 0 };
        for (struct sending *s = sends; s; s = s->next) p[i++] = (struct pollfd){ .fd = s->fd, .events = POLLOUT };
        int64_t next = -1;
        if (!display && retry_at >= 0) next = retry_at;
        if (holding && (next < 0 || held_until < next)) next = held_until;
        for (int j = 0; j < CLIPBOARD_SELECTIONS; j++) {
            if (selections[j].offer && (next < 0 || selections[j].offer->until < next)) next = selections[j].offer->until;
            if (device && selections[j].takeover_at && (next < 0 || selections[j].takeover_at < next)) next = selections[j].takeover_at;
        }
        for (struct sending *s = sends; s; s = s->next)
            if (next < 0 || s->until < next) next = s->until;
        for (struct client *c = clients; c; c = c->next)
            if (next < 0 || c->until < next) next = c->until;
        const struct base_deadline deadline = { CLOCK_MONOTONIC, next };
        int timeout = next < 0 ? -1 : base_deadline_left_ms(&deadline);
        if (sigfd < 0 && (timeout < 0 || timeout > 500)) timeout = 500;
        int ready = poll(p, (nfds_t)n, timeout);
        if (display) {
            int rc = wl_poll_finish(display, p[1].revents, ready);
            if ((rc < 0 && !(ready < 0 && errno == EINTR)) ||
                (ready > 0 && ((p[1].revents & POLLIN)
                    ? (wl_display_dispatch_pending(display) < 0 || disconnected)
                    : (p[1].revents & (POLLHUP | POLLERR))))) drop_display();
        }
        if (ready > 0 && sigfd >= 0) {
            if (p[3].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                close(sigfd); sigfd = -1;
                install_signal_handlers();
                sigprocmask(SIG_SETMASK, &oldmask, NULL);
            } else if (p[3].revents & POLLIN) {
                struct signalfd_siginfo si;
                ssize_t nr;
                while ((nr = read(sigfd, &si, sizeof si)) == (ssize_t)sizeof si || (nr < 0 && errno == EINTR))
                    if (nr == (ssize_t)sizeof si) stopping = 1;
            }
        }
        if (stopping) break;
        if (ready > 0) {
            if (p[2].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                close_display_watch();
                retry_set(0);
            } else if ((p[2].revents & POLLIN) && watch_fd >= 0) {
                int flags = 0, rc = base_inotify_drain(watch_fd, 8, display_watch_event, &flags);
                if (rc < 0 || (flags & WATCH_DISPLAY_LOST)) close_display_watch();
                if (rc < 0 || flags) retry_set(0);
            }
            for (int j = 0; j < CLIPBOARD_SELECTIONS; j++) {
                struct selection *sel = &selections[j];
                struct offer *o = sel->offer;
                if (!o || o->pipe < 0) continue;
                char buf[65536];
                /* A busy source must not starve IPC or the other selection. */
                for (int step = 0; step < 16; step++) {
                    ssize_t nr = read(o->pipe, buf, sizeof buf);
                    if (nr > 0) {
                        if ((size_t)nr > limit - o->total || write(o->data_fd, buf, (size_t)nr) != nr) {
                            offer_fail(sel, "selection transfer failed or exceeded its memory budget");
                            break;
                        }
                        o->total += (size_t)nr;
                    } else if (nr == 0) {
                        off_t size = lseek(o->data_fd, 0, SEEK_END);
                        struct blob *b = size >= 0 ? calloc(1, sizeof *b) : NULL;
                        if (!b || fcntl(o->data_fd, F_ADD_SEALS,
                                        F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL) < 0) {
                            free(b);
                            offer_fail(sel, "selection transfer failed or exceeded its memory budget");
                            break;
                        }
                        *b = (struct blob){ .fd = o->data_fd, .size = (size_t)size, .refs = 1 };
                        o->data_fd = -1;
                        o->data.formats[o->index++].blob = b;
                        close(o->pipe);
                        o->pipe = -1;
                        receive_next(j);
                        break;
                    } else if (errno == EAGAIN) {
                        break;
                    } else if (errno != EINTR) {
                        offer_fail(sel, "selection transfer failed or exceeded its memory budget");
                        break;
                    }
                }
            }
            i = 4 + CLIPBOARD_SELECTIONS;
            for (struct client *c = clients; c; c = c->next, i++) {
                if (c->phase != CLIENT_REQUEST || !p[i].revents) continue;
                int fds[8], data = -1;
                const struct iovec iov = { &c->message, sizeof c->message };
                const struct base_packet_spec spec = { .max_bytes = sizeof c->message, .max_fds = 8,
                                                      .flags = BP_NONBLOCK | BP_STRICT_CMSG };
                struct base_packet_result packet;
                ssize_t nr = base_packet_recvv(c->fd, &iov, 1, fds, &spec, &packet);
                if (nr < 0 && errno == EAGAIN) continue;
                if (packet.nfds > 0) data = fds[0];
                for (size_t k = 1; k < packet.nfds; k++) close(fds[k]);
                if (nr != sizeof c->message || c->message.version != CLIPBOARD_VERSION ||
                    c->message.selection >= CLIPBOARD_SELECTIONS) {
                    if (data >= 0) close(data);
                    client_reply(c, CLIPBOARD_FAILED, -1);
                    continue;
                }
                struct selection *sel = &selections[c->message.selection];
                int status = CLIPBOARD_OK, replied = 0;
                switch (c->message.operation) {
                case CLIPBOARD_GET:
                case CLIPBOARD_GET_PNG:
                    if (sel->offer) status = CLIPBOARD_BUSY;
                    else if (sel->failed) status = CLIPBOARD_FAILED;
                    else if (!sel->present) status = CLIPBOARD_EMPTY;
                    else {
                        struct blob *b = find_format(&sel->saved, c->message.operation == CLIPBOARD_GET_PNG ? "image/png" : NULL);
                        if (!b) status = CLIPBOARD_NO_TEXT;
                        else {
                            c->message.length = b->size;
                            client_reply(c, CLIPBOARD_OK, b->fd);
                            replied = 1;
                        }
                    }
                    break;
                case CLIPBOARD_SET:
                case CLIPBOARD_SET_PNG: {
                    if (data < 0 || c->message.length > limit ||
                        base_memfd_check(data, (size_t)c->message.length,
                                         F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW, 0) < 0) {
                        status = CLIPBOARD_FAILED;
                        break;
                    }
                    struct blob *b = calloc(1, sizeof *b);
                    struct contents next_c = { 0 };
                    if (!b) { status = CLIPBOARD_FAILED; break; }
                    *b = (struct blob){ .fd = data, .size = (size_t)c->message.length, .refs = 1 };
                    data = -1;
                    int added = c->message.operation == CLIPBOARD_SET_PNG ? add_format(&next_c, "image/png", b) : 0;
                    for (int k = 0; c->message.operation != CLIPBOARD_SET_PNG && added == 0 && clipboard_text_mimes[k]; k++)
                        added = add_format(&next_c, clipboard_text_mimes[k], b);
                    if (added < 0) {
                        blob_drop(b); contents_drop(&next_c); status = CLIPBOARD_FAILED; break;
                    }
                    blob_drop(b);
                    selection_commit((int)c->message.selection, &next_c, 1, SELECTION_LOCAL);
                    break;
                }
                case CLIPBOARD_CLEAR:
                    selection_commit((int)c->message.selection, NULL, 0, SELECTION_LOCAL);
                    break;
                case CLIPBOARD_SYNC:
                case CLIPBOARD_CHECK:
                    barrier_step(c);
                    replied = 1;
                    break;
                case CLIPBOARD_RESTORE:
                    if (!holding || held_generation != c->message.generation) {
                        status = CLIPBOARD_FAILED;
                        break;
                    }
                    for (int k = 0; k < CLIPBOARD_SELECTIONS; k++) {
                        struct selection *hsel = &selections[k];
                        if (hsel->revision == held[k].revision && !hsel->offer && !hsel->failed) continue;
                        selection_commit(k, &held[k].saved, held[k].present, SELECTION_LOCAL);
                    }
                    hold_release();
                    break;
                case CLIPBOARD_STATUS:
                    c->message.generation = generation;
                    c->message.length = display && device ? 1 : 0;
                    status = pending();
                    break;
                default: status = CLIPBOARD_FAILED; break;
                }
                if (!replied) client_reply(c, status, -1);
                if (data >= 0) close(data);
            }
            if (p[0].revents & POLLIN) {
                int cfd = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
                if (cfd >= 0) {
                    struct ucred peer;
                    socklen_t psize = sizeof peer;
                    struct client *c = getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &peer, &psize) == 0 &&
                                       peer.uid == geteuid() ? calloc(1, sizeof *c) : NULL;
                    if (!c) close(cfd);
                    else {
                        c->fd = cfd; c->until = base_monotonic_ms() + transfer_ms + 100;
                        c->next = clients; clients = c;
                        if (!display) retry_set(0);
                    }
                }
            }
        }
    }
    if (sigfd >= 0) { close(sigfd); sigprocmask(SIG_SETMASK, &oldmask, NULL); }
    free(heap_p);
    drop_display();
    close_display_watch();
    while (clients) { struct client *c = clients; clients = c->next; if (c->fd >= 0) close(c->fd); free(c); }
    while (sends) { struct sending *s = sends; sends = s->next; close(s->fd); blob_drop(s->blob); free(s); }
    for (int i = 0; i < CLIPBOARD_SELECTIONS; i++) contents_drop(&selections[i].saved);
    close(listener); unlink(path);
    return 0;
}
