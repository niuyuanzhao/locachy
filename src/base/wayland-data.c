/* Standard Wayland clipboard, primary selection and drag source for windows
 * of the shared software canvas (LOCACHY_BACKEND=wayland): ordinary
 * wl_data_device and primary-selection transfers, no host clipboard socket
 * and no compositor-private protocol. Writes to requesters are nonblocking
 * with a deadline; a read returns a sealed memfd with the exact size, as the
 * host clipboard service does. Direct and static builds compile stubs. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define WL_DATA_IMPLEMENTATION
#include "clipboard.h"
#include "file-io.h"
#include "internal.h"
#include "include/wayland-backend.h"
#include "include/wayland-data.h"

#ifdef CONFIG_WAYLAND
#include <wayland-client.h>
#include "wl-client.h"
#include "primary-selection-unstable-v1-client-protocol.h"

#define WRITES_MAX 16
#define WRITE_TIMEOUT_MS 3000

/* Text is one kind under every name of clipboard_text_mimes (matched by
 * clipboard_text_mime_rank, as the host service matches it); the other
 * types are matched exactly. */
enum { M_TEXT = 1, M_PNG = 2, M_URI = 4, M_TRANSFER = 8, M_FILES = 16 };
#define M_KEY (M_TRANSFER | M_FILES) /* a document-portal file transfer key */
static const struct { const char *name; unsigned bit; } mime_names[] = {
    { "image/png", M_PNG }, { "text/uri-list", M_URI },
    { "application/vnd.portal.filetransfer", M_TRANSFER }, { "application/vnd.portal.files", M_FILES },
};
#define NMIMES (sizeof mime_names / sizeof mime_names[0])

static unsigned mime_bit(const char *mime)
{
    if (clipboard_text_mime_rank(mime) >= 0) return M_TEXT;
    for (size_t i = 0; mime && i < NMIMES; i++) {
        if (!strcmp(mime, mime_names[i].name)) return mime_names[i].bit;
    }
    return 0;
}

/* What another client's offer has: the kinds of its types, and its best
 * text type spelled as the offerer spelled it (the receive asks for that
 * exact name). A ranked name is as long as its clipboard_text_mimes entry. */
struct offer_types {
    unsigned kinds;
    int rank;
    char text[32];
};

static void offer_type(struct offer_types *t, const char *mime)
{
    int rank = clipboard_text_mime_rank(mime);
    if (!t || !mime) return;
    if (rank < 0) {
        t->kinds |= mime_bit(mime);
    } else if ((!(t->kinds & M_TEXT) || rank < t->rank) && strlen(mime) < sizeof t->text) {
        t->kinds |= M_TEXT;
        t->rank = rank;
        memcpy(t->text, mime, strlen(mime) + 1);
    }
}

/* Bytes shared by an offered selection and its writes in progress. */
struct blob {
    size_t refs, size;
    char data[];
};

static struct blob *blob_new(const void *data, size_t size)
{
    if (size > CLIPBOARD_DEFAULT_LIMIT) return NULL;
    struct blob *b = malloc(sizeof *b + size + 1);
    if (!b) return NULL;
    b->refs = 1;
    b->size = size;
    if (size) memcpy(b->data, data, size);
    b->data[size] = '\0';
    return b;
}

static void blob_put(struct blob *b)
{
    if (b && --b->refs == 0) free(b);
}

/* What this client offers: a selection (regular, primary) or a drag. */
struct offered {
    void *source; /* wl_data_source, or zwp_primary_selection_source_v1 */
    struct blob *blob, *key; /* key: what M_KEY types get (a drag with one) */
    unsigned kind;
    int primary;
};

/* Tracks our in-flight set_selection: either an external reader (such as the
 * host clipboard service taking over) reads our source, or our self-receive
 * probe hands this exact pipe back to our own source. Kept on the caller's
 * stack so offered_clear() on cancellation cannot erase served/matched. */
struct selection_probe {
    struct offered *source;
    struct stat pipe;
    int has_pipe;
    int matched;
    int served;
};

struct pending {
    int fd;
    struct blob *blob;
    size_t done;
    int64_t until;
};

static struct {
    struct wl_display *display;
    struct wl_seat *seat;
    struct wl_surface *surface;
    struct wl_data_device_manager *manager;
    struct zwp_primary_selection_device_manager_v1 *primary_manager;
    struct wl_data_device *device;
    struct zwp_primary_selection_device_v1 *primary_device;
    /* Received: the regular and primary selections, and a drag over us. */
    struct wl_data_offer *offer, *dnd_offer;
    struct zwp_primary_selection_offer_v1 *primary_offer;
    struct offered slots[CLIPBOARD_SELECTIONS][2], *own[CLIPBOARD_SELECTIONS], drag;
    struct selection_probe *probe;
    unsigned observed_focus[CLIPBOARD_SELECTIONS], observed_revision[CLIPBOARD_SELECTIONS];
    int observed[CLIPBOARD_SELECTIONS], selection_busy;
    int drag_active, drag_dropped, drag_finished;
    /* Told once when a drag with a key ends: finished 1 when a target read
     * it, 0 when it was cancelled (or the data device went). */
    void (*drag_ended)(int finished, void *data);
    void *drag_ended_data;
    struct pending writes[WRITES_MAX];
    size_t nwrites;
} ds;

static void queue_write(int fd, struct blob *b)
{
    int flags = fcntl(fd, F_GETFL);
    if (!b || ds.nwrites == WRITES_MAX || flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        return;
    }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    b->refs++;
    ds.writes[ds.nwrites++] = (struct pending){ .fd = fd, .blob = b, .until = base_monotonic_ms() + WRITE_TIMEOUT_MS };
}

static void write_end(size_t i)
{
    close(ds.writes[i].fd);
    blob_put(ds.writes[i].blob);
    ds.writes[i] = ds.writes[--ds.nwrites];
}

/* The end of a drag with a key, told once. */
static void drag_end(int finished)
{
    void (*ended)(int, void *) = ds.drag_ended;
    void *data = ds.drag_ended_data;
    ds.drag_ended = NULL;
    ds.drag_ended_data = NULL;
    if (ended) ended(finished, data);
}

static void offered_clear(struct offered *o)
{
    for (int i = 0; i < CLIPBOARD_SELECTIONS; i++) {
        if (ds.own[i] == o) ds.own[i] = NULL;
    }
    if (o->source) {
        if (o->primary) zwp_primary_selection_source_v1_destroy(o->source);
        else wl_data_source_destroy(o->source);
    }
    blob_put(o->blob);
    blob_put(o->key);
    memset(o, 0, sizeof *o);
    if (o == &ds.drag) {
        ds.drag_active = ds.drag_dropped = 0;
        if (ds.drag_ended) drag_end(0); /* gone without a finish: cancelled */
    }
}

static void offer_drop(int primary, void **slot)
{
    if (!*slot) return;
    if (primary) {
        free(zwp_primary_selection_offer_v1_get_user_data(*slot));
        zwp_primary_selection_offer_v1_destroy(*slot);
    } else {
        free(wl_data_offer_get_user_data(*slot));
        wl_data_offer_destroy(*slot);
    }
    *slot = NULL;
}

static void selection_observed(int which)
{
    ds.observed[which] = wl_backend_keyboard_focused();
    ds.observed_focus[which] = wl_backend_keyboard_focus_generation();
    ds.observed_revision[which]++;
}

/* --- What we offer --- */

static void source_send(void *data, struct wl_data_source *src, const char *mime, int32_t fd)
{
    struct offered *o = data;
    unsigned bit = mime_bit(mime);
    if (o->source == src && (bit & o->kind)) {
        struct selection_probe *probe = ds.probe;
        struct stat st;
        if (probe && probe->source == o) {
            if (probe->has_pipe && fstat(fd, &st) == 0 && S_ISFIFO(st.st_mode) &&
                st.st_dev == probe->pipe.st_dev && st.st_ino == probe->pipe.st_ino) {
                probe->matched = 1;
                close(fd); /* Ownership was proved; no payload needs to cross the pipe. */
                return;
            }
            probe->served = 1;
        }
        queue_write(fd, !o->primary && (bit & M_KEY) ? o->key : o->blob);
        /* Before version 3 nothing else says a drop was read (a drag with a
         * key needs version 3: receivers ask for it on entering). */
        if (!o->primary && o == &ds.drag && !o->key && wl_proxy_get_version((struct wl_proxy *)src) < 3) {
            ds.drag_active = 0;
            ds.drag_finished = 1;
        }
    } else {
        close(fd);
    }
}

static void source_cancelled(void *data, struct wl_data_source *src)
{
    struct offered *o = data;
    if (o->source != src) return;
    if (o == &ds.drag) ds.drag_active = 0; /* refused, or dropped where nothing takes it */
    offered_clear(o);
}

static void source_drop_performed(void *data, struct wl_data_source *src)
{
    struct offered *o = data;
    if (o == &ds.drag && o->source == src) ds.drag_dropped = 1;
}

static void source_finished(void *data, struct wl_data_source *src)
{
    struct offered *o = data;
    if (o != &ds.drag || o->source != src) return;
    ds.drag_active = 0;
    ds.drag_finished = 1;
    drag_end(1);
    offered_clear(o); /* writes in progress keep their own reference */
}

static void source_target(void *data, struct wl_data_source *src, const char *mime) { (void)data; (void)src; (void)mime; }
static void source_action(void *data, struct wl_data_source *src, uint32_t action) { (void)data; (void)src; (void)action; }

static const struct wl_data_source_listener data_source_listener = {
    .target = source_target,
    .send = source_send,
    .cancelled = source_cancelled,
    .dnd_drop_performed = source_drop_performed,
    .dnd_finished = source_finished,
    .action = source_action,
};

static void primary_send(void *data, struct zwp_primary_selection_source_v1 *src, const char *mime, int32_t fd)
{
    source_send(data, (struct wl_data_source *)src, mime, fd);
}

static void primary_cancelled(void *data, struct zwp_primary_selection_source_v1 *src)
{
    source_cancelled(data, (struct wl_data_source *)src);
}

static const struct zwp_primary_selection_source_v1_listener primary_source_listener = {
    .send = primary_send,
    .cancelled = primary_cancelled,
};

/* --- What others offer: each offer keeps its offer_types --- */

static void offer_mime(void *data, struct wl_data_offer *offer, const char *mime)
{
    (void)offer;
    offer_type(data, mime);
}

static void offer_u32_noop(void *data, struct wl_data_offer *offer, uint32_t v) { (void)data; (void)offer; (void)v; }

static const struct wl_data_offer_listener data_offer_listener = {
    .offer = offer_mime,
    .source_actions = offer_u32_noop,
    .action = offer_u32_noop,
};

static void dd_data_offer(void *data, struct wl_data_device *dev, struct wl_data_offer *id)
{
    (void)data; (void)dev;
    wl_data_offer_add_listener(id, &data_offer_listener, calloc(1, sizeof(struct offer_types)));
}

/* These windows are not drop targets yet: a drag over them is refused, so
 * dropping there (also our own drag brought back) cancels it. */
static void dd_enter(void *data, struct wl_data_device *dev, uint32_t serial,
                     struct wl_surface *surface, wl_fixed_t x, wl_fixed_t y, struct wl_data_offer *id)
{
    (void)data; (void)dev; (void)surface; (void)x; (void)y;
    if (ds.dnd_offer != id) offer_drop(0, (void **)&ds.dnd_offer);
    ds.dnd_offer = id;
    if (id) wl_data_offer_accept(id, serial, NULL);
}

static void dd_dnd_end(void *data, struct wl_data_device *dev)
{
    (void)data; (void)dev;
    offer_drop(0, (void **)&ds.dnd_offer);
}

static void dd_motion(void *data, struct wl_data_device *dev, uint32_t time, wl_fixed_t x, wl_fixed_t y)
{
    (void)data; (void)dev; (void)time; (void)x; (void)y;
}

static void dd_selection(void *data, struct wl_data_device *dev, struct wl_data_offer *id)
{
    (void)data; (void)dev;
    if (ds.offer != id) offer_drop(0, (void **)&ds.offer);
    ds.offer = id;
    selection_observed(CLIPBOARD_REGULAR);
}

static const struct wl_data_device_listener data_device_listener = {
    .data_offer = dd_data_offer,
    .enter = dd_enter,
    .leave = dd_dnd_end,
    .motion = dd_motion,
    .drop = dd_dnd_end,
    .selection = dd_selection,
};

static void primary_offer_mime(void *data, struct zwp_primary_selection_offer_v1 *offer, const char *mime)
{
    (void)offer;
    offer_type(data, mime);
}

static const struct zwp_primary_selection_offer_v1_listener primary_offer_listener = {
    .offer = primary_offer_mime,
};

static void psd_data_offer(void *data, struct zwp_primary_selection_device_v1 *dev,
                           struct zwp_primary_selection_offer_v1 *offer)
{
    (void)data; (void)dev;
    zwp_primary_selection_offer_v1_add_listener(offer, &primary_offer_listener, calloc(1, sizeof(struct offer_types)));
}

static void psd_selection(void *data, struct zwp_primary_selection_device_v1 *dev,
                          struct zwp_primary_selection_offer_v1 *offer)
{
    (void)data; (void)dev;
    if (ds.primary_offer != offer) offer_drop(1, (void **)&ds.primary_offer);
    ds.primary_offer = offer;
    selection_observed(CLIPBOARD_PRIMARY);
}

static const struct zwp_primary_selection_device_v1_listener primary_device_listener = {
    .data_offer = psd_data_offer,
    .selection = psd_selection,
};

/* --- Public Module Functions --- */

void wl_data_global(struct wl_registry *registry, uint32_t name, const char *interface, uint32_t version)
{
    if (!wl_bind_once(registry, name, interface, version, &wl_data_device_manager_interface, 3, &ds.manager, NULL, NULL))
        wl_bind_once(registry, name, interface, version, &zwp_primary_selection_device_manager_v1_interface, 1,
                     &ds.primary_manager, NULL, NULL);
}

static void devices_release(void)
{
    offer_drop(0, (void **)&ds.offer);
    offer_drop(0, (void **)&ds.dnd_offer);
    offer_drop(1, (void **)&ds.primary_offer);
    for (int i = 0; i < CLIPBOARD_SELECTIONS; i++) {
        offered_clear(&ds.slots[i][0]);
        offered_clear(&ds.slots[i][1]);
        ds.observed[i] = 0;
        ds.observed_revision[i]++;
    }
    offered_clear(&ds.drag);
    ds.drag_active = 0;
    if (ds.device) {
        if (wl_proxy_get_version((struct wl_proxy *)ds.device) >= 2) wl_data_device_release(ds.device);
        else wl_data_device_destroy(ds.device);
        ds.device = NULL;
    }
    if (ds.primary_device) {
        zwp_primary_selection_device_v1_destroy(ds.primary_device);
        ds.primary_device = NULL;
    }
}

void wl_data_init(struct wl_display *display, struct wl_seat *seat, struct wl_surface *surface)
{
    if (ds.seat && ds.seat != seat) devices_release(); /* another seat: new devices */
    ds.display = display;
    ds.seat = seat;
    ds.surface = surface;
    if (ds.manager && seat && !ds.device) {
        ds.device = wl_data_device_manager_get_data_device(ds.manager, seat);
        wl_data_device_add_listener(ds.device, &data_device_listener, NULL);
    }
    if (ds.primary_manager && seat && !ds.primary_device) {
        ds.primary_device = zwp_primary_selection_device_manager_v1_get_device(ds.primary_manager, seat);
        zwp_primary_selection_device_v1_add_listener(ds.primary_device, &primary_device_listener, NULL);
    }
}

void wl_data_close(void)
{
    while (ds.nwrites > 0) write_end(0);
    devices_release();
    if (ds.manager) wl_data_device_manager_destroy(ds.manager);
    if (ds.primary_manager) zwp_primary_selection_device_manager_v1_destroy(ds.primary_manager);
    memset(&ds, 0, sizeof ds);
}

int wl_data_active(void) { return ds.display && ds.device; }

int wl_data_poll(struct pollfd *out, size_t max)
{
    size_t n = 0;
    for (; n < ds.nwrites && n < max; n++) {
        out[n] = (struct pollfd){ .fd = ds.writes[n].fd, .events = POLLOUT };
    }
    return (int)n;
}

void wl_data_dispatch(const struct pollfd *fds, size_t count)
{
    int64_t now = base_monotonic_ms();
    for (size_t i = 0; i < ds.nwrites;) {
        struct pending *w = &ds.writes[i];
        short ready = 0;
        for (size_t j = 0; j < count; j++) {
            if (fds[j].fd == w->fd) ready |= fds[j].revents;
        }
        int end = now >= w->until || (ready & (POLLERR | POLLNVAL));
        while (!end && (ready & POLLOUT) && w->done < w->blob->size) {
            ssize_t n = base_write_no_sigpipe(w->fd, w->blob->data + w->done, w->blob->size - w->done);
            if (n > 0) w->done += (size_t)n;
            else if (n < 0 && errno == EINTR) continue;
            else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
            else end = 1;
        }
        if (w->done >= w->blob->size) end = 1;
        if (end) write_end(i); /* the last one moves into i */
        else i++;
    }
}

int wl_data_timeout(void)
{
    if (ds.nwrites == 0) return -1;
    int64_t now = base_monotonic_ms(), soonest = INT64_MAX;
    for (size_t i = 0; i < ds.nwrites; i++) {
        if (ds.writes[i].until < soonest) soonest = ds.writes[i].until;
    }
    return soonest <= now ? 0 : soonest - now > INT_MAX ? INT_MAX : (int)(soonest - now);
}

static unsigned kind_of(const char *mime) { return mime ? mime_bit(mime) : M_TEXT; }

static void sync_done(void *data, struct wl_callback *cb, uint32_t serial)
{
    (void)cb; (void)serial;
    *(int *)data = 1;
}

/* Sync orders the replies; it does not acknowledge set_selection. Dispatch
 * while waiting so clipboard readers and our own source can make progress. */
static int selection_sync_until(struct wl_display *display, int64_t until)
{
    static const struct wl_callback_listener listener = { .done = sync_done };
    struct wl_callback *cb = wl_display_sync(display);
    if (!cb) return CLIPBOARD_FAILED;
    int done = 0, status = CLIPBOARD_FAILED;
    wl_callback_add_listener(cb, &listener, &done);
    while (!done) {
        if (wl_display_dispatch_pending(display) < 0) break;
        if (done) break;
        int64_t left = until - base_monotonic_ms();
        if (left <= 0) { status = CLIPBOARD_BUSY; break; }
        struct pollfd fds[1 + WRITES_MAX];
        int prepared = wl_poll_prepare(display, fds);
        if (prepared < 0) break;
        if (prepared > 0) continue;
        int n = wl_data_poll(fds + 1, WRITES_MAX);
        int r = poll(fds, (nfds_t)(1 + n), (int)left);
        if (wl_poll_finish(display, fds[0].revents, r) < 0) {
            if (r < 0 && errno == EINTR) continue;
            break;
        }
        if (fds[0].revents & (POLLERR | POLLHUP)) break;
        if (!r) { status = CLIPBOARD_BUSY; break; }
        wl_data_dispatch(fds + 1, (size_t)n);
    }
    wl_callback_destroy(cb);
    return done ? CLIPBOARD_OK : status;
}

static int selection_ready(int which, unsigned focus)
{
    return wl_backend_keyboard_focused() && wl_backend_keyboard_focus_generation() == focus &&
           (which == CLIPBOARD_PRIMARY ? ds.primary_device != NULL : ds.device != NULL);
}

static void *selection_offer(int which)
{
    return which == CLIPBOARD_PRIMARY ? (void *)ds.primary_offer : ds.offer;
}

static const char *selection_mime(int which, void *offer, unsigned want)
{
    if (!offer) return NULL;
    const struct offer_types *t = which == CLIPBOARD_PRIMARY ? zwp_primary_selection_offer_v1_get_user_data(offer) :
                                                             wl_data_offer_get_user_data(offer);
    if (!t) return NULL;
    if (want & t->kinds & M_TEXT) return t->text;
    for (size_t i = 0; i < NMIMES; i++) {
        if (mime_names[i].bit & want & t->kinds) return mime_names[i].name;
    }
    return NULL;
}

static void selection_receive(int which, void *offer, const char *name, int fd)
{
    if (which == CLIPBOARD_PRIMARY) zwp_primary_selection_offer_v1_receive(offer, name, fd);
    else wl_data_offer_receive(offer, name, fd);
}

static int selection_change(int which, unsigned kind, const void *data, size_t size)
{
    unsigned focus = wl_backend_keyboard_focus_generation();
    /* The later of the last keyboard and pointer serials: set_selection refuses any other. */
    uint32_t k = wl_backend_keyboard_serial(), b = wl_backend_button_serial();
    uint32_t serial = (!k || !b) ? (k ? k : b) : ((int32_t)(k - b) > 0 ? k : b);
    if (!ds.display || !serial || !selection_ready(which, focus)) return CLIPBOARD_FAILED;
    if (ds.selection_busy) return CLIPBOARD_BUSY;
    ds.selection_busy = 1;
    int64_t until = base_monotonic_ms() + CLIPBOARD_TIMEOUT_MS;
    int status = selection_sync_until(ds.display, until);
    struct offered *o = NULL;
    if (status != CLIPBOARD_OK) goto out;
    status = CLIPBOARD_FAILED;
    if (!selection_ready(which, focus)) goto out;
    if (!kind && ds.observed[which] && ds.observed_focus[which] == focus && !selection_offer(which)) {
        status = CLIPBOARD_OK; /* Already empty while focused. */
        goto out;
    }
    if (kind) {
        o = &ds.slots[which][ds.own[which] == &ds.slots[which][0]];
        o->blob = blob_new(data, size);
        o->kind = kind;
        o->primary = which == CLIPBOARD_PRIMARY;
        if (!o->blob) goto out;
        if (o->primary) {
            o->source = zwp_primary_selection_device_manager_v1_create_source(ds.primary_manager);
            if (!o->source) goto out;
            zwp_primary_selection_source_v1_add_listener(o->source, &primary_source_listener, o);
        } else {
            o->source = wl_data_device_manager_create_data_source(ds.manager);
            if (!o->source) goto out;
            wl_data_source_add_listener(o->source, &data_source_listener, o);
        }
        for (size_t i = 0; (o->kind & M_TEXT) && clipboard_text_mimes[i]; i++) {
            if (o->primary) zwp_primary_selection_source_v1_offer(o->source, clipboard_text_mimes[i]);
            else wl_data_source_offer(o->source, clipboard_text_mimes[i]);
        }
        for (size_t i = 0; i < NMIMES; i++) {
            if (!(mime_names[i].bit & o->kind)) continue;
            if (o->primary) zwp_primary_selection_source_v1_offer(o->source, mime_names[i].name);
            else wl_data_source_offer(o->source, mime_names[i].name);
        }
    }
    struct selection_probe probe = { .source = o };
    if (o) ds.probe = &probe;
    unsigned revision = ds.observed_revision[which];
    if (which == CLIPBOARD_PRIMARY)
        zwp_primary_selection_device_v1_set_selection(ds.primary_device, o ? o->source : NULL, serial);
    else
        wl_data_device_set_selection(ds.device, o ? o->source : NULL, serial);
    status = selection_sync_until(ds.display, until);
    if (status != CLIPBOARD_OK) goto out;
    status = CLIPBOARD_FAILED;
    if (!selection_ready(which, focus) || !ds.observed[which] || ds.observed_focus[which] != focus ||
        revision == ds.observed_revision[which])
        goto out;
    if (o) {
        if (!o->source) {
            /* A clipboard manager already read our offer and took over before
             * the roundtrip finished. The selection succeeded; we no longer own it. */
            if (probe.served && selection_mime(which, selection_offer(which), kind)) {
                if (ds.own[which]) offered_clear(ds.own[which]);
                o = NULL;
                status = CLIPBOARD_OK;
            }
            goto out;
        }
        void *offer = selection_offer(which);
        const char *name = selection_mime(which, offer, o->kind);
        int fds[2];
        if (!name || pipe2(fds, O_CLOEXEC | O_NONBLOCK) < 0) goto out;
        if (fstat(fds[1], &probe.pipe) == 0) {
            unsigned probe_rev = ds.observed_revision[which];
            probe.has_pipe = 1;
            selection_receive(which, offer, name, fds[1]);
            status = selection_sync_until(ds.display, until);
            probe.has_pipe = 0;
            if (status == CLIPBOARD_OK) {
                if (o->source && probe.matched && probe_rev == ds.observed_revision[which]) {
                    /* Still ours. */
                } else if (!o->source && (probe.matched || probe.served) &&
                           selection_mime(which, selection_offer(which), kind)) {
                    /* Taken over by a clipboard manager after reading our offer. */
                    if (ds.own[which]) offered_clear(ds.own[which]);
                    o = NULL;
                } else {
                    status = CLIPBOARD_FAILED;
                }
            }
        }
        close(fds[1]);
        close(fds[0]);
        if (status != CLIPBOARD_OK) goto out;
        if (!selection_ready(which, focus)) { status = CLIPBOARD_FAILED; goto out; }
        /* The compositor cancelled the old source when it accepted the new one. */
        if (o) {
            if (ds.own[which]) offered_clear(ds.own[which]);
            ds.own[which] = o;
            o = NULL;
        }
    } else if (!selection_offer(which)) {
        if (ds.own[which]) offered_clear(ds.own[which]);
        status = CLIPBOARD_OK;
    }

out:
    ds.probe = NULL;
    if (o) offered_clear(o);
    ds.selection_busy = 0;
    return status;
}

int wl_data_clipboard_set(int primary, const char *mime, const void *data, size_t size)
{
    unsigned kind = kind_of(mime);
    return kind ? selection_change(primary ? CLIPBOARD_PRIMARY : CLIPBOARD_REGULAR, kind, data, size) : CLIPBOARD_FAILED;
}

int wl_data_clipboard_clear(int primary)
{
    return selection_change(primary ? CLIPBOARD_PRIMARY : CLIPBOARD_REGULAR, 0, NULL, 0);
}

int wl_data_clipboard_get(int primary, const char *mime, int *out_fd, size_t *out_size)
{
    *out_fd = -1;
    *out_size = 0;
    unsigned want = kind_of(mime);
    int which = primary ? CLIPBOARD_PRIMARY : CLIPBOARD_REGULAR;
    if (!ds.display || !want || (primary ? !ds.primary_device : !ds.device)) return CLIPBOARD_FAILED;
    /* Our own selection is read here: asking the compositor for it would
     * wait for this very loop to answer. */
    struct offered *o = ds.own[which];
    if (o) {
        if (!(o->kind & want)) return CLIPBOARD_NO_TEXT;
        *out_fd = base_memfd_sealed("clipboard-data", o->blob->size, o->blob->data);
        if (*out_fd < 0) return CLIPBOARD_FAILED;
        *out_size = o->blob->size;
        return CLIPBOARD_OK;
    }
    void *offer = selection_offer(which);
    if (!offer) return CLIPBOARD_EMPTY;
    const char *name = selection_mime(which, offer, want);
    if (!name) return CLIPBOARD_NO_TEXT;
    int p[2];
    if (pipe2(p, O_CLOEXEC) < 0) return CLIPBOARD_FAILED;
    selection_receive(which, offer, name, p[1]);
    close(p[1]);
    wl_display_flush(ds.display);
    /* Another client's bytes through a pipe it writes itself: bounded by the
     * host service's deadline and size limit, never waiting for our own loop. */
    size_t cap = 0, len = 0;
    char *buf = NULL;
    int64_t until = base_monotonic_ms() + CLIPBOARD_TIMEOUT_MS;
    int status = CLIPBOARD_OK;
    for (;;) {
        int64_t left = until - base_monotonic_ms();
        struct pollfd pf = { .fd = p[0], .events = POLLIN };
        int r = left > 0 ? poll(&pf, 1, (int)left) : 0;
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { status = r == 0 ? CLIPBOARD_BUSY : CLIPBOARD_FAILED; break; }
        if (len == cap) {
            size_t next = cap ? cap * 2 : 65536;
            char *grown = next <= CLIPBOARD_DEFAULT_LIMIT + 1 ? realloc(buf, next) : NULL;
            if (!grown) { status = CLIPBOARD_FAILED; break; }
            buf = grown;
            cap = next;
        }
        ssize_t n = read(p[0], buf + len, cap - len);
        if (n > 0) {
            len += (size_t)n;
            if (len > CLIPBOARD_DEFAULT_LIMIT) { status = CLIPBOARD_FAILED; break; }
        } else if (n == 0) {
            break;
        } else if (errno != EINTR && errno != EAGAIN) {
            status = CLIPBOARD_FAILED;
            break;
        }
    }
    close(p[0]);
    if (status == CLIPBOARD_OK) {
        *out_fd = base_memfd_sealed("clipboard-data", len, buf ? buf : "");
        if (*out_fd >= 0) *out_size = len;
        else status = CLIPBOARD_FAILED;
    }
    free(buf);
    return status;
}

uint32_t wl_data_press_serial(void) { return wl_backend_press_serial(); }

void wl_data_pointer_pressed(void)
{
    if (ds.drag_active && !ds.drag_dropped) {
        offered_clear(&ds.drag);
        ds.drag_finished = 0;
    }
}

static int drag_start(const char *uris, size_t size, const char *key, uint32_t press_serial,
                      void (*ended)(int finished, void *data), void *data)
{
    if (!ds.display || !ds.manager || !ds.device || !ds.surface || ds.drag_active) return -1;
    if (!press_serial || !uris || size == 0) return -1;
    /* The end of a drag with a key must be known: version 3 tells it. */
    if (key && wl_proxy_get_version((struct wl_proxy *)ds.manager) < 3) return -1;
    struct blob *b = blob_new(uris, size), *k = key ? blob_new(key, strlen(key) + 1) : NULL;
    if (!b || (key && !k)) {
        blob_put(b);
        blob_put(k);
        return -1;
    }
    offered_clear(&ds.drag);
    struct wl_data_source *src = wl_data_device_manager_create_data_source(ds.manager);
    if (!src) {
        blob_put(b);
        blob_put(k);
        return -1;
    }
    ds.drag = (struct offered){ .source = src, .blob = b, .key = k, .kind = M_URI | (k ? M_KEY : 0) };
    wl_data_source_add_listener(src, &data_source_listener, &ds.drag);
    /* The key first, as GTK offers it: a receiver that knows it prefers it. */
    if (k) {
        wl_data_source_offer(src, "application/vnd.portal.filetransfer");
        wl_data_source_offer(src, "application/vnd.portal.files");
    }
    wl_data_source_offer(src, "text/uri-list");
    /* Copy only: the files stay where they are whatever the target does. */
    if (wl_proxy_get_version((struct wl_proxy *)src) >= 3) {
        wl_data_source_set_actions(src, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
    }
    ds.drag_active = 1;
    ds.drag_finished = 0;
    ds.drag_ended = ended;
    ds.drag_ended_data = data;
    wl_data_device_start_drag(ds.device, src, ds.surface, NULL, press_serial);
    wl_display_flush(ds.display);
    return 0;
}

int wl_data_drag_start(const char *uris, size_t size, uint32_t press_serial)
{
    return drag_start(uris, size, NULL, press_serial, NULL, NULL);
}

int wl_data_drag_start_key(const char *uris, size_t size, const char *key, uint32_t press_serial,
                           void (*ended)(int finished, void *data), void *data)
{
    return key && key[0] ? drag_start(uris, size, key, press_serial, ended, data) : -1;
}

int wl_data_drag_active(void) { return ds.drag_active; }

#else

/* Direct/musl stubs */
void wl_data_global(struct wl_registry *r, uint32_t n, const char *i, uint32_t v) { (void)r;(void)n;(void)i;(void)v; }
void wl_data_init(struct wl_display *d, struct wl_seat *s, struct wl_surface *surf) { (void)d;(void)s;(void)surf; }
void wl_data_close(void) {}
int wl_data_active(void) { return 0; }
int wl_data_poll(struct pollfd *o, size_t m) { (void)o; (void)m; return 0; }
void wl_data_dispatch(const struct pollfd *f, size_t c) { (void)f; (void)c; }
int wl_data_timeout(void) { return -1; }
int wl_data_clipboard_get(int p, const char *m, int *f, size_t *s) { (void)p;(void)m;*f=-1;*s=0; return CLIPBOARD_FAILED; }
int wl_data_clipboard_set(int p, const char *m, const void *d, size_t s) { (void)p;(void)m;(void)d;(void)s; return CLIPBOARD_FAILED; }
int wl_data_clipboard_clear(int p) { (void)p; return CLIPBOARD_FAILED; }
uint32_t wl_data_press_serial(void) { return 0; }
int wl_data_drag_start(const char *u, size_t s, uint32_t ser) { (void)u;(void)s;(void)ser; return -1; }
int wl_data_drag_start_key(const char *u, size_t s, const char *k, uint32_t ser, void (*e)(int, void *), void *d)
{ (void)u;(void)s;(void)k;(void)ser;(void)e;(void)d; return -1; }
int wl_data_drag_active(void) { return 0; }

#endif
