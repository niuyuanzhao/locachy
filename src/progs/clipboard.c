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
#include <sys/socket.h>
#include <sys/stat.h>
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
#define MAX_SENDS 32
#define MAX_TRANSFER_MS 120000 /* safety cap even for a continuously draining peer */
static size_t limit = CLIPBOARD_DEFAULT_LIMIT;
static int transfer_ms = 2000;
static uint64_t generation;
static struct wl_display *display;
static struct wl_registry *registry;
static struct wl_seat *seat;
static struct ext_data_control_manager_v1 *manager;
static struct ext_data_control_device_v1 *device;
static int disconnected;
static struct {
    int64_t at;
    int fd, delay;
    char dir[PATH_MAX], name[256];
} retry = { .fd = -1, .delay = RETRY_FIRST_MS };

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
    struct offer *pending_next;
};
static struct offer *pending_offers;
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
    int initial, failed, publish_pending, present;
    int64_t takeover_at;
    uint64_t revision, published_revision; /* revision sent, while published is in flight */
    struct wl_callback *published;
};
static struct selection selections[CLIPBOARD_SELECTIONS];
static struct source *sources;
struct sending {
    int fd;
    size_t offset;
    struct blob *blob;
    int64_t until; /* stall deadline: last progress plus transfer_ms */
    int64_t hard_until;
    struct sending *next;
};
static struct sending *sends;
static size_t send_count;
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
    if (b && --b->refs == 0) { close(b->fd); free(b); }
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

static int contents_replace(struct contents *c, const struct contents *src)
{
    for (size_t i = 0; i < c->count; i++) {
        free(c->formats[i].mime);
        blob_drop(c->formats[i].blob);
    }
    free(c->formats);
    *c = (struct contents){0};
    for (size_t i = 0; src && i < src->count; i++)
        if (add_format(c, src->formats[i].mime, src->formats[i].blob) < 0) return -1;
    return 0;
}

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

static void pending_offer_unlink(struct offer *o)
{
    struct offer **slot = &pending_offers;
    while (*slot && *slot != o) slot = &(*slot)->pending_next;
    if (*slot) *slot = o->pending_next;
    o->pending_next = NULL;
}

/* Drop or replace an offer. A failed transfer preserves the previous saved bytes. */
static void offer_replace(struct offer **slot, struct offer *next)
{
    struct offer *o = *slot;
    *slot = next;
    if (!o) return;
    pending_offer_unlink(o);
    if (o->pipe >= 0) close(o->pipe);
    if (o->data_fd >= 0) close(o->data_fd);
    if (o->object) ext_data_control_offer_v1_destroy(o->object);
    contents_replace(&o->data, NULL);
    free(o);
}

static void source_drop(void *data, struct ext_data_control_source_v1 *object)
{
    struct source *s = data;
    if (selections[s->selection].source == s) selections[s->selection].source = NULL;
    struct source **p = &sources;
    while (*p && *p != s) p = &(*p)->next;
    if (*p) *p = s->next;
    ext_data_control_source_v1_destroy(object);
    contents_replace(&s->data, NULL);
    free(s);
}

static void source_send(void *data, struct ext_data_control_source_v1 *object, const char *mime, int fd)
{
    (void)object;
    struct source *s = data;
    struct blob *b = send_count < MAX_SENDS ? find_format(&s->data, mime) : NULL;
    struct sending *send = b ? calloc(1, sizeof *send) : NULL;
    if (!send || fcntl(fd, F_SETFL, O_NONBLOCK) < 0) { free(send); close(fd); return; }
    b->refs++;
    int64_t now = base_monotonic_ms();
    *send = (struct sending){ .fd = fd, .blob = b, .until = now + transfer_ms,
                              .hard_until = now + MAX_TRANSFER_MS, .next = sends };
    sends = send;
    send_count++;
}

static const struct ext_data_control_source_v1_listener source_listener = {
    .send = source_send, .cancelled = source_drop,
};

static int add_file_uri_format(struct contents *c, const struct blob *gnome)
{
    const char *data = base_memfd_map_sealed(gnome->fd, gnome->size, F_SEAL_WRITE, 0);
    if (!data) return -1;
    size_t size;
    char *uris = clipboard_gnome_to_uris(data, gnome->size, &size);
    munmap((void *)data, gnome->size);
    int fd = uris && size <= limit - gnome->size ? base_memfd_sealed("clipboard-uris", size, uris) : -1;
    free(uris);
    if (fd < 0) return -1;
    struct blob *b = malloc(sizeof *b);
    if (!b) { close(fd); return -1; }
    *b = (struct blob){ .fd = fd, .size = size, .refs = 1 };
    int status = add_format(c, CLIPBOARD_MIME_URI, b);
    blob_drop(b);
    return status;
}

static void publish(int which, int force);

static void sync_done(void *data, struct wl_callback *callback, uint32_t serial)
{
    (void)serial;
    struct wl_callback **slot = data;
    wl_callback_destroy(callback);
    *slot = NULL;
    for (int i = 0; i < CLIPBOARD_SELECTIONS; i++)
        if (slot == &selections[i].published) publish(i, 0);
}

static const struct wl_callback_listener sync_listener = { .done = sync_done };

static void publish(int which, int force)
{
    struct selection *sel = &selections[which];
    if (force) { sel->takeover_at = 0; sel->publish_pending = 1; }
    if (!device || !sel->publish_pending || sel->published) return;
    sel->publish_pending = 0;
    sel->takeover_at = 0;
    struct ext_data_control_source_v1 *obj = NULL;
    if (sel->present) {
        struct source *s = calloc(1, sizeof *s);
        uint64_t nonce[2];
        if (!s || contents_replace(&s->data, &sel->saved) < 0 ||
            base_read_bytes("/dev/urandom", nonce, sizeof nonce) != (ssize_t)sizeof nonce) {
            if (s) { contents_replace(&s->data, NULL); free(s); }
            sel->failed = 1;
            return;
        }
        s->selection = which;
        snprintf(s->marker, sizeof s->marker, "application/x-locachy-clipboard-%016" PRIx64 "%016" PRIx64,
                 nonce[0], nonce[1]);
        s->object = ext_data_control_manager_v1_create_data_source(manager);
        if (!s->object) {
            contents_replace(&s->data, NULL);
            free(s);
            sel->failed = disconnected = 1;
            return;
        }
        ext_data_control_source_v1_add_listener(s->object, &source_listener, s);
        for (size_t i = 0; i < s->data.count; i++)
            ext_data_control_source_v1_offer(s->object, s->data.formats[i].mime);
        ext_data_control_source_v1_offer(s->object, s->marker);
        s->next = sources;
        sources = s;
        sel->source = s;
        obj = s->object;
    }
    if (which == CLIPBOARD_PRIMARY) ext_data_control_device_v1_set_primary_selection(device, obj);
    else ext_data_control_device_v1_set_selection(device, obj);
    sel->published_revision = sel->revision;
    sel->published = wl_display_sync(display);
    if (sel->published) wl_callback_add_listener(sel->published, &sync_listener, &sel->published);
    else sel->failed = disconnected = 1;
}

enum selection_change { SELECTION_LOCAL, SELECTION_OFFER, SELECTION_REMOTE_CLEAR };

/* Move a completed snapshot into storage; a live source owns its own refs
 * until the compositor cancels it, independently of saved or held contents. */
static void selection_commit(int which, struct contents *next, int present, enum selection_change change)
{
    struct selection *sel = &selections[which];
    contents_replace(&sel->saved, NULL);
    if (next) {
        sel->saved = *next;
        *next = (struct contents){ 0 };
    }
    offer_replace(&sel->offer, NULL);
    sel->present = present;
    sel->failed = 0;
    sel->takeover_at = 0;
    sel->revision++;
    if (change != SELECTION_OFFER) generation++; /* An offer counts when it starts. */
    /* Do not steal primary during a drag, and defer regular takeover briefly so
     * live clients finish confirmation probes or same-gesture writes before
     * seat->selection_serial advances; sync/freeze still takes over at once. */
    if (change == SELECTION_LOCAL) {
        publish(which, 1);
    } else if (change == SELECTION_OFFER && which == CLIPBOARD_REGULAR && device) {
        sel->takeover_at = base_monotonic_ms() + TAKEOVER_DELAY_MS;
    }
}

/* Finish, advance, or abort the offer without replacing saved bytes on error. */
static void advance_offer(int which, const char *failure)
{
    struct selection *sel = &selections[which];
    struct offer *o = sel->offer;
    if (!o) return;
    if (!failure) {
        if (o->index == o->data.count) {
            selection_commit(which, &o->data, 1, SELECTION_OFFER);
            return;
        }
        int pipefd[2];
        o->data_fd = memfd_create("clipboard-format", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        if (o->data_fd >= 0 && pipe2(pipefd, O_CLOEXEC) == 0) {
            /* Only our read end is nonblocking; the source owns the writer. */
            o->pipe = pipefd[0];
            int ready = fcntl(o->pipe, F_SETFL, O_NONBLOCK) == 0;
            if (ready) ext_data_control_offer_v1_receive(o->object, o->data.formats[o->index].mime, pipefd[1]);
            close(pipefd[1]);
            if (ready) return;
        }
        failure = "cannot allocate a selection transfer";
    }
    offer_replace(&sel->offer, NULL);
    sel->takeover_at = 0;
    sel->failed = 1;
    fprintf(stderr, "clipboard: %s\n", failure);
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

/* The ext_data_control_device_v1 events, in protocol order. */
static int device_event(const void *impl, void *target, uint32_t opcode,
                        const struct wl_message *msg, union wl_argument *args)
{
    (void)impl; (void)target; (void)msg;
    enum { DEVICE_OFFER, DEVICE_SELECTION, DEVICE_FINISHED, DEVICE_PRIMARY };
    if (opcode == DEVICE_FINISHED) disconnected = 1;
    else if (opcode == DEVICE_SELECTION || opcode == DEVICE_PRIMARY) {
        int which = opcode == DEVICE_SELECTION ? CLIPBOARD_REGULAR : CLIPBOARD_PRIMARY;
        struct ext_data_control_offer_v1 *object = (struct ext_data_control_offer_v1 *)args[0].o;
        struct selection *sel = &selections[which];
        struct offer *o = object ? ext_data_control_offer_v1_get_user_data(object) : NULL;
        if (o) pending_offer_unlink(o);
        int initial = sel->initial;
        sel->initial = 0;
        for (size_t i = 0; o && sel->source && i < o->data.count; i++) {
            if (strcmp(o->data.formats[i].mime, sel->source->marker)) continue;
            offer_replace(&o, NULL);
            return 0;
        }
        /* A local update while Wayland was frozen wins over the stale initial
         * selection. No Wayland response is needed for the local SET reply. */
        if (initial && sel->publish_pending) { offer_replace(&o, NULL); publish(which, 0); return 0; }
        if (!o && initial && sel->present) { publish(which, 1); return 0; }
        if (sel->publish_pending && sel->published && sel->revision != sel->published_revision) { offer_replace(&o, NULL); return 0; }
        if (!o) { selection_commit(which, NULL, 0, SELECTION_REMOTE_CLEAR); return 0; }
        offer_replace(&sel->offer, o);
        sel->takeover_at = 0;
        sel->failed = 0;
        generation++;
        sel->revision++;
        o->until = o->until == 0 ? 0 : base_monotonic_ms() + transfer_ms;
        advance_offer(which, NULL);
    }
    else if (opcode == DEVICE_OFFER) {
        struct ext_data_control_offer_v1 *object = (struct ext_data_control_offer_v1 *)args[0].o;
        struct offer *o = calloc(1, sizeof *o);
        if (!o) {
            if (object) ext_data_control_offer_v1_destroy(object);
            disconnected = 1;
        } else {
            *o = (struct offer){ .object = object, .pipe = -1, .data_fd = -1,
                .until = base_monotonic_ms() + transfer_ms, .pending_next = pending_offers };
            pending_offers = o;
            ext_data_control_offer_v1_add_listener(object, &offer_listener, o);
        }
    }
    return 0;
}

static int registry_event(const void *impl, void *target, uint32_t opcode,
                          const struct wl_message *msg, union wl_argument *args)
{
    (void)impl; (void)msg;
    if (opcode != 0) return 0;
    static const struct wl_binding globals[] = {
        { .type = &wl_seat_interface, .max = 1, .slot = &seat },
        { .type = &ext_data_control_manager_v1_interface, .max = 1, .slot = &manager },
    };
    if (wl_bind_table(target, args[0].u, args[1].s, args[2].u, globals, sizeof globals / sizeof *globals, 0) &&
        seat && manager && !device) {
        for (int i = 0; i < CLIPBOARD_SELECTIONS; i++) selections[i].initial = 1;
        device = ext_data_control_manager_v1_get_data_device(manager, seat);
        if (!device || wl_proxy_add_dispatcher((struct wl_proxy *)device, device_event, NULL, NULL) < 0)
            disconnected = 1;
    }
    return 0;
}

/* Resolve the socket used by connect and keep its parent watch while offline. */
static int display_watch(char *sock, size_t size)
{
    if (!sock) {
        if (retry.fd >= 0) close(retry.fd);
        retry.fd = -1;
        return 0;
    }
    const char *runtime = getenv("XDG_RUNTIME_DIR"), *name = getenv("WAYLAND_DISPLAY");
    if (!name || !*name) name = "wayland-0";
    if (*name == '/' ? strlen(name) >= size :
        !runtime || !*runtime || base_path_join(sock, size, runtime, name) < 0) return -1;
    if (*name == '/') strcpy(sock, name);
    const char *slash = strrchr(sock, '/');
    char dir[PATH_MAX];
    if (!slash || !slash[1] || strlen(slash + 1) >= sizeof retry.name ||
        base_path_parent(sock, dir, sizeof dir) < 0) return -1;
    if (retry.fd < 0 || strcmp(retry.dir, dir)) {
        if (retry.fd >= 0) close(retry.fd);
        const struct base_watch_spec spec = { dir, IN_CREATE | IN_MOVED_TO | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF };
        retry.fd = base_inotify_open(&spec, 1, NULL);
        strcpy(retry.dir, dir);
    }
    strcpy(retry.name, slash + 1);
    return 0;
}

enum { WATCH_DISPLAY_MATCH = 1, WATCH_DISPLAY_LOST = 2 };

static void display_watch_event(const struct inotify_event *ev, void *arg)
{
    int *flags = arg;
    if (ev->mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF)) *flags |= WATCH_DISPLAY_LOST;
    else if ((ev->mask & IN_Q_OVERFLOW) || (ev->len && !strcmp(ev->name, retry.name)))
        *flags |= WATCH_DISPLAY_MATCH;
}

static void drop_display(void)
{
    for (struct client *c = clients; c; c = c->next) {
        if (c->callback) { wl_callback_destroy(c->callback); c->callback = NULL; c->phase = BARRIER_INTERRUPTED; }
        else if (c->phase == BARRIER_CAPTURE) c->phase = BARRIER_FINISH;
    }
    while (pending_offers) {
        struct offer *o = pending_offers;
        offer_replace(&o, NULL);
    }
    for (int i = 0; i < CLIPBOARD_SELECTIONS; i++) {
        if (selections[i].offer) selections[i].failed = 1;
        offer_replace(&selections[i].offer, NULL);
        if (selections[i].published) wl_callback_destroy(selections[i].published);
        selections[i].published = NULL;
        selections[i].takeover_at = 0;
    }
    while (sources) source_drop(sources, sources->object);
    if (device) ext_data_control_device_v1_destroy(device);
    if (manager) ext_data_control_manager_v1_destroy(manager);
    if (seat) wl_seat_destroy(seat);
    if (registry) wl_registry_destroy(registry);
    if (display) wl_display_disconnect(display);
    display = NULL; registry = NULL; seat = NULL; manager = NULL; device = NULL;
    disconnected = 0;
    char sock[PATH_MAX];
    (void)display_watch(sock, sizeof sock);
    retry.at = base_monotonic_ms() + RETRY_FIRST_MS;
    retry.delay = RETRY_FIRST_MS;
}

static int pending(void)
{
    for (int i = 0; i < CLIPBOARD_SELECTIONS; i++) {
        if (selections[i].failed) return CLIPBOARD_FAILED;
        if (selections[i].offer || selections[i].published || (device && selections[i].publish_pending)) return CLIPBOARD_BUSY;
    }
    return CLIPBOARD_OK;
}

static void client_reply(struct client *c, int status, int data)
{
    c->message.status = (uint32_t)status;
    c->message.version = CLIPBOARD_VERSION;
    base_packet_send(c->fd, &c->message, sizeof c->message, &data, data >= 0, MSG_DONTWAIT);
    close(c->fd);
    c->fd = -1;
}

/* Recent snapshots left by sync (blob references, no second copy of bytes)
 * kept in a small ring for a RESTORE of that sync's generation: a freeze asks
 * for it after its freezer write, when a copy that came in between, or one the
 * freeze cut short, would otherwise stand, without unrelated syncs clobbering
 * an in-flight freeze snapshot. Dropped after HOLD_MS. */
#define HOLD_MS 10000
#define HOLD_SLOTS 8
struct held_slot {
    struct {
        struct contents saved;
        int present;
        uint64_t revision;
    } sel[CLIPBOARD_SELECTIONS];
    uint64_t generation;
    int64_t until;
};
static struct held_slot held_ring[HOLD_SLOTS];
static size_t held_next;

static void hold_slot_clear(struct held_slot *slot)
{
    for (int i = 0; i < CLIPBOARD_SELECTIONS; i++)
        contents_replace(&slot->sel[i].saved, NULL);
    slot->generation = 0;
    slot->until = 0;
}

static void barrier_step(struct client *c)
{
    if (c->fd < 0 || c->callback || c->phase == BARRIER_INTERRUPTED) return;
    if (c->phase == CLIENT_REQUEST) {
        c->phase = display ? BARRIER_CAPTURE : BARRIER_FINISH;
    } else {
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
            struct held_slot snapshot = { .generation = generation };
            int held_status = CLIPBOARD_OK;
            for (int i = 0; i < CLIPBOARD_SELECTIONS; i++) {
                const struct selection *sel = &selections[i];
                if (contents_replace(&snapshot.sel[i].saved, &sel->saved) < 0) {
                    hold_slot_clear(&snapshot);
                    held_status = CLIPBOARD_FAILED;
                    break;
                }
                snapshot.sel[i].present = sel->present;
                snapshot.sel[i].revision = sel->revision;
            }
            if (held_status == CLIPBOARD_OK) {
                struct held_slot *slot = NULL;
                for (size_t i = 0; i < HOLD_SLOTS; i++) {
                    struct held_slot *entry = &held_ring[i];
                    if (entry->until && entry->generation == generation) { slot = entry; break; }
                    if (!entry->until && !slot) slot = entry;
                }
                if (!slot) slot = &held_ring[held_next++ % HOLD_SLOTS];
                hold_slot_clear(slot);
                snapshot.until = base_monotonic_ms() + HOLD_MS;
                *slot = snapshot;
            }
            client_reply(c, held_status, -1);
            return;
        }
        /* Take over any prefetched selection immediately before sync/freeze finishes. */
        for (int i = 0; i < CLIPBOARD_SELECTIONS; i++)
            if (selections[i].present && !selections[i].source) publish(i, 1);
        c->phase = BARRIER_FINISH;
    }
    c->snapshot = generation;
    if (!display) return;
    c->callback = wl_display_sync(display);
    if (c->callback) wl_callback_add_listener(c->callback, &sync_listener, &c->callback);
    else { c->phase = BARRIER_INTERRUPTED; disconnected = 1; }
}

static int64_t sweep(void)
{
    int64_t t = base_monotonic_ms();
    int64_t next = INT64_MAX;
    for (size_t i = 0; i < HOLD_SLOTS; i++) {
        struct held_slot *slot = &held_ring[i];
        if (slot->until && t >= slot->until) hold_slot_clear(slot);
        if (slot->until && slot->until < next) next = slot->until;
    }
    for (int i = 0; i < CLIPBOARD_SELECTIONS; i++) {
        struct selection *sel = &selections[i];
        if (sel->offer && t >= sel->offer->until)
            advance_offer(i, "selection transfer timed out");
        if (device && sel->takeover_at && t >= sel->takeover_at) {
            sel->takeover_at = 0;
            if (sel->present && !sel->source && !sel->offer && !sel->failed) publish(i, 1);
        }
    }
    for (struct sending **p = &sends; *p;) {
        struct sending *s = *p;
        int done = t >= s->until || (s->hard_until > 0 && t >= s->hard_until);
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
                    int64_t last_progress_ms = base_monotonic_ms();
                    s->until = last_progress_ms + transfer_ms;
                    if (s->offset >= s->blob->size) done = 1;
                } else if (w < 0 && errno != EINTR && errno != EAGAIN) done = 1;
            }
        }
        if (done) { *p = s->next; if (send_count) send_count--; close(s->fd); blob_drop(s->blob); free(s); }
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
    return next;
}

int main(int argc, char **argv)
{
    if (argc > 1 && argv[1][0] != '-') {
        int primary = argc > 2 && strcmp(argv[2], "--primary") == 0, status;
        int png = argc > 2 && strcmp(argv[2], "--png") == 0;
        if (strcmp(argv[1], "set") == 0) {
            char *data = NULL;
            size_t size = 0;
            for (;;) {
                char buf[65536];
                ssize_t n = base_read_bytes_fd(STDIN_FILENO, buf, sizeof buf);
                if (!n) break;
                char *next = n > 0 && (size_t)n <= limit - size ? realloc(data, size + (size_t)n) : NULL;
                if (!next) { free(data); return 1; }
                data = next;
                memcpy(data + size, buf, (size_t)n);
                size += (size_t)n;
            }
            status = png ? clipboard_set_png(data, size) : clipboard_set(primary, data, size);
            free(data);
        } else if (strcmp(argv[1], "get") == 0) {
            int fd;
            size_t size;
            status = png ? clipboard_get_png(&fd, &size) : clipboard_get(primary, &fd, &size);
            if (status == CLIPBOARD_OK) {
                int input = size && base_memfd_check(fd, size, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE, 0) == 0
                          ? base_memfd_open_ro(fd, size) : -1;
                close(fd);
                if (size && input < 0) return 1;
                char buf[65536];
                int failed = 0;
                while (size && !failed) {
                    size_t chunk = size < sizeof buf ? size : sizeof buf;
                    failed = base_read_bytes_fd(input, buf, chunk) != (ssize_t)chunk ||
                             base_write_all(STDOUT_FILENO, buf, chunk, 0) < 0;
                    size -= chunk;
                }
                if (input >= 0) close(input);
                if (failed) return 1;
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
    const int signals[] = { SIGTERM, SIGINT };
    int sigfd = base_signalfd_open(signals, sizeof signals / sizeof *signals, 1, NULL);
    if (sigfd < 0) { perror("clipboard: signalfd"); return 1; }
    mkdir("/run/locachy", 0755);
    int listener = base_unix_listen(path, SOCK_SEQPACKET | SOCK_NONBLOCK, 0600);
    if (listener < 0) { perror("clipboard: listen"); close(sigfd); return 1; }
    signal(SIGPIPE, SIG_IGN);
    struct pollfd *p = NULL;
    size_t p_cap = 0;
    int status = 0;
    for (;;) {
        if (!display) {
            char sock[PATH_MAX];
            int64_t t = retry.at >= 0 ? base_monotonic_ms() : -1;
            int due = retry.at >= 0 && t >= retry.at;
            int watch_ok = !due && retry.fd >= 0 ? 0 : display_watch(sock, sizeof sock);
            if (due) {
                int dfd = watch_ok < 0 ? -1 : base_unix_connect(sock, SOCK_STREAM | SOCK_NONBLOCK, NULL);
                if (watch_ok < 0 || (dfd < 0 && errno == ENAMETOOLONG)) {
                    retry.at = -1;
                } else if (dfd < 0) {
                    int err = errno;
                    int exists = err == ECONNREFUSED || err == EAGAIN || err == EINPROGRESS;
                    if (err == EMFILE || err == ENFILE || err == ENOMEM || err == ENOBUFS) {
                        retry.at = t + 1000;
                    } else if (retry.fd >= 0 && (err == ENOENT || (!exists && retry.delay >= RETRY_MAX_MS))) {
                        retry.at = -1; retry.delay = RETRY_FIRST_MS;
                    } else {
                        int cap = retry.fd >= 0 && exists ? RETRY_EXISTS_MAX_MS : RETRY_MAX_MS;
                        retry.at = t + base_clamp(retry.delay, 0, cap);
                        retry.delay = retry.delay < RETRY_EXISTS_MAX_MS ? RETRY_EXISTS_MAX_MS : cap;
                    }
                } else if (!(display = wl_display_connect_to_fd(dfd))) {
                    retry.at = t + RETRY_FIRST_MS; /* Wayland owns the fd even on failure. */
                } else {
                    display_watch(NULL, 0);
                    retry.at = -1; retry.delay = RETRY_FIRST_MS;
                    registry = wl_display_get_registry(display);
                    if (!registry || wl_proxy_add_dispatcher((struct wl_proxy *)registry, registry_event, NULL, NULL) < 0)
                        drop_display();
                }
            }
        }
        struct pollfd display_poll = { .fd = -1 };
        int64_t next;
        do {
            if (display && (wl_display_dispatch_pending(display) < 0 || disconnected)) drop_display();
            for (struct client *c = clients; c; c = c->next)
                if (c->phase != CLIENT_REQUEST) barrier_step(c);
            next = sweep();
            if (!display) break;
            int rc = wl_poll_prepare(display, &display_poll);
            if (!rc) break;
            if (rc < 0) drop_display();
        } while (display);
        size_t n = 4 + CLIPBOARD_SELECTIONS;
        for (struct client *c = clients; c; c = c->next) n++;
        for (struct sending *s = sends; s; s = s->next) n++;
        if (n > p_cap) {
            struct pollfd *more = reallocarray(p, n, sizeof *p);
            if (!more) { if (display) wl_poll_finish(display, 0, 0); break; }
            p = more; p_cap = n;
        }
        p[0] = (struct pollfd){ .fd = listener, .events = POLLIN };
        p[1] = display ? display_poll : (struct pollfd){ .fd = -1 };
        p[2] = (struct pollfd){ .fd = !display ? retry.fd : -1, .events = POLLIN };
        p[3] = (struct pollfd){ .fd = sigfd, .events = POLLIN };
        if (!display && retry.at >= 0 && retry.at < next) next = retry.at;
        for (int i = 0; i < CLIPBOARD_SELECTIONS; i++) {
            struct selection *sel = &selections[i];
            p[4 + i] = (struct pollfd){ .fd = sel->offer ? sel->offer->pipe : -1, .events = POLLIN };
            if (sel->offer && sel->offer->until < next) next = sel->offer->until;
            if (device && sel->takeover_at && sel->takeover_at < next) next = sel->takeover_at;
        }
        size_t i = 4 + CLIPBOARD_SELECTIONS;
        for (struct client *c = clients; c; c = c->next) {
            p[i++] = (struct pollfd){ .fd = c->fd, .events = c->phase == CLIENT_REQUEST ? POLLIN : 0 };
            if (c->until < next) next = c->until;
        }
        for (struct sending *s = sends; s; s = s->next) {
            p[i++] = (struct pollfd){ .fd = s->fd, .events = POLLOUT };
            if (s->until < next) next = s->until;
            if (s->hard_until > 0 && s->hard_until < next) next = s->hard_until;
        }
        const struct base_deadline deadline = { CLOCK_MONOTONIC, next };
        int timeout = next == INT64_MAX ? -1 : base_deadline_left_ms(&deadline);
        int ready = poll(p, (nfds_t)n, timeout);
        if (display) {
            int rc = wl_poll_finish(display, p[1].revents, ready);
            if ((rc < 0 && !(ready < 0 && errno == EINTR)) ||
                (ready > 0 && ((p[1].revents & POLLIN)
                    ? (wl_display_dispatch_pending(display) < 0 || disconnected)
                    : (p[1].revents & (POLLHUP | POLLERR))))) drop_display();
        }
        if (ready > 0 && p[3].revents) {
            if (!(p[3].revents & POLLIN) || base_signalfd_drain(sigfd, NULL, NULL) < 0) {
                fprintf(stderr, "clipboard: cannot read termination signals\n");
                status = 1;
            }
            break;
        }
        if (ready > 0) {
            if (p[2].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                display_watch(NULL, 0);
                retry.at = 0; retry.delay = RETRY_FIRST_MS;
            } else if ((p[2].revents & POLLIN) && retry.fd >= 0) {
                int flags = 0, rc = base_inotify_drain(retry.fd, 8, display_watch_event, &flags);
                if (rc < 0 || (flags & WATCH_DISPLAY_LOST)) display_watch(NULL, 0);
                if (rc < 0 || flags) { retry.at = 0; retry.delay = RETRY_FIRST_MS; }
            }
            for (int j = 0; j < CLIPBOARD_SELECTIONS; j++) {
                struct selection *sel = &selections[j];
                struct offer *o = sel->offer;
                if (!o || o->pipe < 0) continue;
                char buf[65536];
                /* A busy source must not starve IPC or the other selection. */
                for (int step = 0; step < 16; step++) {
                    ssize_t nr = read(o->pipe, buf, sizeof buf);
                    if (nr > 0 && (size_t)nr <= limit - o->total &&
                        base_write_all(o->data_fd, buf, (size_t)nr, 0) == 0) {
                        o->total += (size_t)nr;
                        continue;
                    }
                    if (nr < 0 && errno == EINTR) continue;
                    if (nr < 0 && errno == EAGAIN) break;
                    if (!nr) {
                        off_t size = lseek(o->data_fd, 0, SEEK_END);
                        struct blob *b = size >= 0 ? calloc(1, sizeof *b) : NULL;
                        if (b && fcntl(o->data_fd, F_ADD_SEALS,
                                       F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE | F_SEAL_SEAL) == 0) {
                            *b = (struct blob){ .fd = o->data_fd, .size = (size_t)size, .refs = 1 };
                            o->data_fd = -1;
                            o->data.formats[o->index++].blob = b;
                            close(o->pipe);
                            o->pipe = -1;
                            advance_offer(j, NULL);
                            break;
                        }
                        free(b);
                    }
                    advance_offer(j, "selection transfer failed or exceeded its memory budget");
                    break;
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
                uint32_t op = c->message.operation;
                int png = op == CLIPBOARD_GET_PNG || op == CLIPBOARD_SET_PNG;
                int files = op == CLIPBOARD_SET_FILES || op == CLIPBOARD_GET_FILES || op == CLIPBOARD_HAS_FILES;
                if (png) op = op == CLIPBOARD_GET_PNG ? CLIPBOARD_GET : CLIPBOARD_SET;
                else if (files && op != CLIPBOARD_HAS_FILES) op = op == CLIPBOARD_GET_FILES ? CLIPBOARD_GET : CLIPBOARD_SET;
                int status = CLIPBOARD_OK, replied = 0, response_fd = -1;
                if (files && c->message.selection != CLIPBOARD_REGULAR) op = UINT32_MAX;
                switch (op) {
                case CLIPBOARD_HAS_FILES:
                case CLIPBOARD_GET:
                    if (files) c->message.generation = sel->revision;
                    if (sel->offer) status = CLIPBOARD_BUSY;
                    else if (sel->failed) status = CLIPBOARD_FAILED;
                    else if (!sel->present) status = CLIPBOARD_EMPTY;
                    else {
                        struct blob *b = find_format(&sel->saved, files ? CLIPBOARD_MIME_GNOME : png ? "image/png" : NULL);
                        if (files) {
                            c->message.selection = b ? CLIPBOARD_FILE_GNOME : CLIPBOARD_FILE_URIS;
                            if (!b) b = find_format(&sel->saved, CLIPBOARD_MIME_URI);
                        }
                        if (!b) status = CLIPBOARD_NO_TEXT;
                        else if (op == CLIPBOARD_GET) {
                            response_fd = base_memfd_open_ro(b->fd, b->size);
                            if (response_fd < 0) status = CLIPBOARD_FAILED;
                            else c->message.length = b->size;
                        }
                    }
                    break;
                case CLIPBOARD_SET: {
                    if (data < 0 || c->message.length > limit ||
                        base_memfd_check(data, (size_t)c->message.length,
                                         F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL, 0) < 0) {
                        status = CLIPBOARD_FAILED;
                        break;
                    }
                    struct blob *b = calloc(1, sizeof *b);
                    struct contents next_c = { 0 };
                    if (!b) { status = CLIPBOARD_FAILED; break; }
                    *b = (struct blob){ .fd = data, .size = (size_t)c->message.length, .refs = 1 };
                    data = -1;
                    const char *const one_mime[] = { files ? CLIPBOARD_MIME_GNOME : "image/png", NULL };
                    const char *const *mimes = png || files ? one_mime : clipboard_text_mimes;
                    int added = 0;
                    for (; *mimes && added == 0; mimes++) added = add_format(&next_c, *mimes, b);
                    if (files && added == 0) added = add_file_uri_format(&next_c, b);
                    blob_drop(b); /* each format holds its own reference */
                    if (added < 0) { contents_replace(&next_c, NULL); status = CLIPBOARD_FAILED; break; }
                    selection_commit((int)c->message.selection, &next_c, 1, SELECTION_LOCAL);
                    if (files) c->message.generation = sel->revision;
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
                case CLIPBOARD_RESTORE: {
                    int64_t now = base_monotonic_ms();
                    status = CLIPBOARD_FAILED;
                    for (size_t j = 0; j < HOLD_SLOTS; j++) {
                        struct held_slot *slot = &held_ring[j];
                        if (!slot->until || slot->until <= now || slot->generation != c->message.generation) continue;
                        for (int k = 0; k < CLIPBOARD_SELECTIONS; k++) {
                            struct selection *hsel = &selections[k];
                            if (hsel->revision == slot->sel[k].revision && !hsel->offer && !hsel->failed) continue;
                            selection_commit(k, &slot->sel[k].saved, slot->sel[k].present, SELECTION_LOCAL);
                        }
                        hold_slot_clear(slot);
                        status = CLIPBOARD_OK;
                        break;
                    }
                    break;
                }
                case CLIPBOARD_STATUS:
                    c->message.generation = generation;
                    c->message.length = display && device ? 1 : 0;
                    status = pending();
                    break;
                default: status = CLIPBOARD_FAILED; break;
                }
                if (!replied) client_reply(c, status, response_fd);
                base_close(response_fd);
                base_close(data);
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
                        if (!display) { retry.at = 0; retry.delay = RETRY_FIRST_MS; }
                    }
                }
            }
        }
    }
    free(p);
    drop_display();
    display_watch(NULL, 0);
    while (clients) { struct client *c = clients; clients = c->next; if (c->fd >= 0) close(c->fd); free(c); }
    while (sends) { struct sending *s = sends; sends = s->next; close(s->fd); blob_drop(s->blob); free(s); }
    send_count = 0;
    for (size_t i = 0; i < HOLD_SLOTS; i++) hold_slot_clear(&held_ring[i]);
    for (int i = 0; i < CLIPBOARD_SELECTIONS; i++) contents_replace(&selections[i].saved, NULL);
    close(listener); unlink(path); close(sigfd);
    return status;
}
