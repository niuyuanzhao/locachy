/* SPDX-License-Identifier: GPL-2.0-only
 * The compositor is the freeze linearization point, not a client's sync.
 * begin gates one cgroup's ordinary/primary selection requests while its
 * current source still runs to answer the clipboard manager's reads.
 * commit keeps the gate until the cgroup is actually thawed.
 *
 * Root-only SOCK_SEQPACKET, one directory fd with "begin", then "commit".
 * No clipboard contents cross this channel, no app_id guessing, no private
 * wlroots structures. A disconnected/uncommitted transaction is rolled back.
 */
#define _GNU_SOURCE
#include "locachy-clipboard.h"
#include "foreign-toplevel/wlr-foreign.h"
#include "labwc.h"
#include "locachy-window-owner-v1-protocol.h"
#include "output.h"
#include "view.h"
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_security_context_v1.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/util/log.h>
#ifndef SO_PEERPIDFD
#define SO_PEERPIDFD 77
#endif

struct tracked_client {
    pid_t pid;
    int pidfd, cgroup;
    bool attributed; /* had a cgroup at connection time */
    char app[64];
    struct wl_listener destroy;
};
struct guard {
    int client, directory, events, watch;
    enum { GUARD_NEW, GUARD_RESERVED, GUARD_FREEZING, GUARD_FROZEN } phase;
    struct wl_event_source *socket_source, *timer;
    struct wl_event_source *completion;
    struct wl_list link;
};
static struct wl_list guards, owner_resources;
static struct wl_listener created;
static struct wl_protocol_logger *logger;
static struct wl_event_source *listener_source;
static int listener = -1, watches = -1;
static struct wl_event_source *watch_source;
static struct wl_client *sender;
static const char *request_interface, *request_name;
static char socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];

static int read_number(int directory, const char *name)
{
    char text[64];
    int fd = openat(directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    ssize_t n = read(fd, text, sizeof text - 1);
    close(fd);
    if (n <= 0) return -1;
    text[n] = 0;
    return atoi(text);
}

static int same_directory(int a, int b)
{
    struct stat x, y;
    return a >= 0 && b >= 0 && fstat(a, &x) == 0 && fstat(b, &y) == 0 &&
        x.st_dev == y.st_dev && x.st_ino == y.st_ino;
}

static int beneath(int child, int parent)
{
    int fd = fcntl(child, F_DUPFD_CLOEXEC, 0);
    if (fd < 0) return 0;
    for (;;) {
        if (same_directory(fd, parent)) { close(fd); return 1; }
        int up = openat(fd, "..", O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (up < 0 || same_directory(fd, up)) {
            if (up >= 0) close(up);
            close(fd);
            return 0;
        }
        close(fd);
        fd = up;
    }
}

/* Read /proc only while the pinned process is alive. Reject the read if
 * the process exited during it, even if its PID was meanwhile reassigned. */
static int process_cgroup(pid_t pid, int pidfd)
{
    struct pollfd p = { .fd = pidfd, .events = POLLIN };
    if (pidfd < 0 || poll(&p, 1, 0) != 0) return -1;
    char path[64], *line = NULL;
    size_t size = 0;
    snprintf(path, sizeof path, "/proc/%ld/cgroup", (long)pid);
    FILE *f = fopen(path, "re");
    if (!f) return -1;
    int fd = -1;
    while (getline(&line, &size, f) >= 0) {
        if (strncmp(line, "0::/", 4) != 0) continue;
        line[strcspn(line, "\r\n")] = 0;
        char *full;
        if (asprintf(&full, "/sys/fs/cgroup%s", line + 3) >= 0) {
            fd = open(full, O_PATH | O_DIRECTORY | O_CLOEXEC);
            free(full);
        }
        break;
    }
    free(line);
    fclose(f);
    if (fd >= 0 && poll(&p, 1, 0) != 0) { close(fd); return -1; }
    return fd;
}

static bool app_name(int cgroup, char name[64]);

static void client_event(struct wl_listener *l, void *data)
{
    if (l == &created) {
        struct tracked_client *c = calloc(1, sizeof *c);
        if (!c) { wl_client_post_no_memory(data); return; }
        struct wl_client *client = data;
        wl_client_get_credentials(client, &c->pid, NULL, NULL);
        c->pidfd = c->cgroup = -1;
        socklen_t size = sizeof c->pidfd;
        if (getsockopt(wl_client_get_fd(client), SOL_SOCKET, SO_PEERPIDFD, &c->pidfd, &size) == 0) {
            c->cgroup = process_cgroup(c->pid, c->pidfd);
            c->attributed = c->cgroup >= 0;
            app_name(c->cgroup, c->app);
        }
        c->destroy.notify = client_event;
        wl_client_add_destroy_listener(client, &c->destroy);
        return;
    }
    struct tracked_client *c = wl_container_of(l, c, destroy);
    if (sender == data) sender = NULL;
    wl_list_remove(&c->destroy.link);
    if (c->pidfd >= 0) close(c->pidfd);
    if (c->cgroup >= 0) close(c->cgroup);
    free(c);
}

static void protocol_message(void *data, enum wl_protocol_logger_type direction,
    const struct wl_protocol_logger_message *message)
{
    (void)data;
    if (direction == WL_PROTOCOL_LOGGER_EVENT) {
        struct wl_resource *handle = message->resource;
        /* wlroots sends done after publishing the handle, both to existing
         * managers and when a manager binds after the window was mapped. */
        if (wl_list_empty(&owner_resources) || strcmp(message->message->name, "done") ||
                strcmp(wl_resource_get_class(handle), "zwlr_foreign_toplevel_handle_v1")) return;
        struct wlr_foreign_toplevel_handle_v1 *t = wl_resource_get_user_data(handle);
        const struct wlr_foreign_toplevel *view = t ? t->data : NULL;
        const char *name = view ? view->app : NULL;
        if (!name || !name[0]) return;
        struct wl_resource *owner;
        wl_resource_for_each(owner, &owner_resources) {
            if (wl_resource_get_client(owner) == wl_resource_get_client(handle)) {
                locachy_window_owner_v1_send_owner(owner, handle, name);
                break;
            }
        }
        return;
    }
    sender = wl_resource_get_client(message->resource);
    request_interface = wl_resource_get_class(message->resource);
    request_name = message->message->name;
}

static int guard_drop(void *data)
{
    struct guard *g = data;
    /* If the helper died after writing freeze but before commit, do not
     * leave its source frozen behind an aborted transaction. */
    if (g->phase != GUARD_FROZEN && g->directory >= 0) {
        int fd = openat(g->directory, "cgroup.freeze", O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd >= 0) { if (write(fd, "0", 1) < 0) { } close(fd); }
    }
    if (g->socket_source) wl_event_source_remove(g->socket_source);
    if (g->completion) wl_event_source_remove(g->completion);
    if (g->timer) wl_event_source_remove(g->timer);
    if (g->watch >= 0 && watches >= 0) inotify_rm_watch(watches, g->watch);
    if (g->client >= 0) close(g->client);
    if (g->events >= 0) close(g->events);
    if (g->directory >= 0) close(g->directory);
    wl_list_remove(&g->link);
    free(g);
    return 0;
}

static int changed(int fd, uint32_t mask, void *data)
{
    (void)mask; (void)data;
    char events[8192];
    while (read(fd, events, sizeof events) > 0) { }
    struct guard *g, *tmp;
    wl_list_for_each_safe(g, tmp, &guards, link) {
        if (g->phase == GUARD_FROZEN && read_number(g->directory, "cgroup.freeze") != 1) guard_drop(g);
    }
    return 0;
}

static int finish_commit(void *data)
{
    struct guard *g = data;
    char text[256];
    ssize_t n = pread(g->events, text, sizeof text - 1, 0);
    if (n > 0) text[n] = 0;
    const char *s = n > 0 ? strstr(text, "frozen ") : NULL;
    if (!s || atoi(s + 7) != 1) {
        wl_event_source_timer_update(g->completion, 10);
        return 0;
    }
    if (send(g->client, "committed", 9, MSG_DONTWAIT | MSG_NOSIGNAL) != 9) return guard_drop(g);
    g->phase = GUARD_FROZEN;
    if (g->timer) { wl_event_source_remove(g->timer); g->timer = NULL; }
    if (g->completion) { wl_event_source_remove(g->completion); g->completion = NULL; }
    wl_event_source_remove(g->socket_source); g->socket_source = NULL;
    close(g->client); g->client = -1;
    return 0;
}

static int transaction(int fd, uint32_t mask, void *data)
{
    struct guard *g = data;
    int directory = -1;
    if ((mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) && !(mask & WL_EVENT_READABLE)) goto drop;
    char text[32] = { 0 }, control[CMSG_SPACE(4 * sizeof(int))] = { 0 };
    struct iovec iov = { text, sizeof text - 1 };
    struct msghdr message = { .msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = control, .msg_controllen = sizeof control };
    ssize_t n = recvmsg(fd, &message, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    if (n < 0) goto drop;
    for (struct cmsghdr *h = CMSG_FIRSTHDR(&message); h; h = CMSG_NXTHDR(&message, h)) {
        if (h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS) continue;
        size_t count = (h->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < count; i++) {
            int next; memcpy(&next, (char *)CMSG_DATA(h) + sizeof(int) * i, sizeof next);
            if (directory < 0) directory = next; else close(next);
        }
    }
    if (!n) goto drop;
    if (message.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) text[0] = '\0';
    const char *reply = "error invalid transaction";
    if (g->phase == GUARD_NEW && directory >= 0 && !strcmp(text, "begin")) {
        struct stat st;
        struct statfs fs;
        if (fstat(directory, &st) < 0 || !S_ISDIR(st.st_mode) ||
                fstatfs(directory, &fs) < 0 || fs.f_type != CGROUP2_SUPER_MAGIC) goto respond;
        char link[64], path[4096];
        snprintf(link, sizeof link, "/proc/self/fd/%d", directory);
        ssize_t len = readlink(link, path, sizeof path - 1);
        if (len < 0) goto respond;
        path[len] = 0;
        const char *base = strrchr(path, '/');
        if (!base || strncmp(base + 1, "app_", 4) || !base[5]) goto respond;
        int top = open("/sys/fs/cgroup", O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (top < 0) goto respond;
        bool valid = !same_directory(top, directory) && beneath(directory, top) &&
            read_number(directory, "cgroup.freeze") == 0;
        close(top);
        if (!valid) goto respond;

        struct guard *other;
        wl_list_for_each(other, &guards, link) {
            if (same_directory(other->directory, directory)) {
                reply = "error freeze already in progress";
                goto respond;
            }
        }
        g->directory = directory;
        directory = -1;
        g->phase = GUARD_RESERVED;
        g->events = openat(g->directory, "cgroup.events", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (g->events < 0) goto respond;
        snprintf(path, sizeof path, "%s/cgroup.freeze", link);
        g->watch = inotify_add_watch(watches, path, IN_MODIFY | IN_DELETE_SELF);
        if (g->watch < 0) goto respond;
        if (send(fd, "ready", 5, MSG_DONTWAIT | MSG_NOSIGNAL) == 5) return 0;
        goto drop;
    }
    if (g->phase == GUARD_RESERVED && !strcmp(text, "commit")) {
        /* Only the compositor commits a freeze while the reservation is live. */
        int freezer = openat(g->directory, "cgroup.freeze", O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
        if (freezer < 0) goto respond;
        ssize_t written = write(freezer, "1", 1);
        close(freezer);
        if (written != 1) goto respond;
        g->phase = GUARD_FREEZING;
        g->completion = wl_event_loop_add_timer(server.wl_event_loop, finish_commit, g);
        if (!g->completion) goto respond;
        wl_event_source_timer_update(g->completion, 1);
        if (directory >= 0) close(directory);
        return 0;
    }
    if (!strcmp(text, "abort")) reply = "aborted";
respond:
    send(fd, reply, strlen(reply), MSG_DONTWAIT | MSG_NOSIGNAL);
drop:
    if (directory >= 0) close(directory);
    return guard_drop(g);
}

static int accept_transaction(int fd, uint32_t mask, void *data)
{
    (void)mask; (void)data;
    int client = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (client < 0) return 0;
    struct ucred cred; socklen_t size = sizeof cred;
    if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &cred, &size) < 0 || cred.uid != 0) { close(client); return 0; }
    struct guard *g = calloc(1, sizeof *g);
    if (!g) { close(client); return 0; }
    g->client = client; g->directory = g->events = g->watch = -1;
    wl_list_insert(&guards, &g->link);
    g->socket_source = wl_event_loop_add_fd(server.wl_event_loop, client, WL_EVENT_READABLE, transaction, g);
    g->timer = wl_event_loop_add_timer(server.wl_event_loop, guard_drop, g);
    if (!g->socket_source || !g->timer) return guard_drop(g);
    wl_event_source_timer_update(g->timer, 6000);
    return 0;
}

static struct tracked_client *tracked_client(struct wl_client *client)
{
    struct wl_listener *l = wl_client_get_destroy_listener(client, client_event);
    struct tracked_client *c;
    return l ? wl_container_of(l, c, destroy) : NULL;
}

static int client_cgroup(struct wl_client *client)
{
    struct tracked_client *c = tracked_client(client);
    if (!c) return -1;
    /* For selection and drops, follow live moves. An inherited connection
     * whose creator exited keeps the last cgroup we pinned for it. */
    int fd = process_cgroup(c->pid, c->pidfd);
    if (fd >= 0) {
        if (c->cgroup >= 0) close(c->cgroup);
        c->cgroup = fd;
    }
    return c->cgroup;
}

/* Only the top-level app_ group counts, not names an app can create in a
 * delegated child. The same group names native and container windows. */
static bool app_name(int cgroup, char name[64])
{
    static const char prefix[] = "/sys/fs/cgroup/app_";
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-";
    char link[64], path[4096];
    name[0] = 0;
    if (cgroup < 0) return false;
    snprintf(link, sizeof link, "/proc/self/fd/%d", cgroup);
    ssize_t n = readlink(link, path, sizeof path - 1);
    if (n < (ssize_t)sizeof prefix || n == (ssize_t)sizeof path - 1 ||
            memcmp(path, prefix, sizeof prefix - 1)) return false;
    path[n] = 0;
    char *s = path + sizeof prefix - 1;
    s[strcspn(s, "/")] = 0;
    size_t len = strlen(s);
    if (!len || len >= 64 || strchr("_.-", s[0]) || strspn(s, alphabet) != len || strstr(s, "..")) return false;
    memcpy(name, s, len + 1);
    return true;
}

bool locachy_client_app(struct wl_client *client, char name[64])
{
    return app_name(client_cgroup(client), name);
}

void locachy_view_app(struct view *view, char name[64])
{
#if HAVE_XWAYLAND
    if (view->type == LAB_XWAYLAND_VIEW) {
        /* wlroots 0.20 xwayland/xwm.c obtains XRes LOCAL_CLIENT_PID and
         * ignores _NET_WM_PID. XRes gives no generation: reuse before
         * pidfd_open is possible if another process inherited a dead
         * client's connection. The shared X server is not an isolation
         * boundary, and the private-files drop gate still refuses X11. */
        pid_t pid = view->impl->get_pid(view);
        int pidfd = pid > 0 ? syscall(SYS_pidfd_open, pid, 0) : -1;
        int fd = process_cgroup(pid, pidfd);
        app_name(fd, name);
        if (fd >= 0) close(fd);
        if (pidfd >= 0) close(pidfd);
        return;
    }
#endif
    struct tracked_client *c = view->surface ? tracked_client(wl_resource_get_client(view->surface->resource)) : NULL;
    name[0] = 0;
    if (c) memcpy(name, c->app, sizeof c->app);
}

bool locachy_owner_visible(const struct wl_client *client, const char *interface)
{
    if (strcmp(interface, locachy_window_owner_v1_interface.name)) return true;
    uid_t uid;
    struct wl_client *c = (struct wl_client *)client;
    wl_client_get_credentials(c, NULL, &uid, NULL);
    struct tracked_client *tracked = tracked_client(c);
    return uid == 0 && tracked && tracked->attributed && !tracked->app[0] &&
        (!server.security_context_manager_v1 ||
         !wlr_security_context_manager_v1_lookup_client(server.security_context_manager_v1, c));
}

static void owner_destroy(struct wl_resource *resource)
{
    wl_list_remove(wl_resource_get_link(resource));
}

static void owner_move_to_output(struct wl_client *client, struct wl_resource *resource,
    uint32_t handle_id, struct wl_resource *output_resource)
{
    if (!locachy_owner_visible(client, wl_resource_get_class(resource))) return;
    struct wl_resource *handle = wl_client_get_object(client, handle_id);
    if (!handle || strcmp(wl_resource_get_class(handle), "zwlr_foreign_toplevel_handle_v1")) return;
    struct wlr_foreign_toplevel_handle_v1 *t = wl_resource_get_user_data(handle);
    struct wlr_foreign_toplevel *wlr_view = t ? t->data : NULL;
    if (!wlr_view || wlr_view->handle != t || !wlr_view->view->mapped) return;
    struct wlr_output *wlr_output = wlr_output_from_resource(output_resource);
    struct output *output = wlr_output ? output_from_wlr_output(wlr_output) : NULL;
    if (output_is_usable(output) && output != wlr_view->view->output)
        view_send_to_output(wlr_view->view, output);
}

static void owner_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
    (void)data;
    static const struct locachy_window_owner_v1_interface impl = { .move_to_output = owner_move_to_output };
    struct wl_resource *resource = wl_resource_create(client, &locachy_window_owner_v1_interface, version, id);
    if (!resource) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(resource, &impl, NULL, owner_destroy);
    wl_list_insert(&owner_resources, wl_resource_get_link(resource));
}

bool locachy_clipboard_allowed(bool primary)
{
    struct wl_client *client = sender;
    const char *interface = primary ? "zwp_primary_selection_device_v1" : "wl_data_device";
    bool selection = request_interface && request_name && !strcmp(request_interface, interface)
        && !strcmp(request_name, "set_selection");
    sender = NULL;
    request_interface = request_name = NULL;
    if (!client || !selection) return true;
    int fd = client_cgroup(client);
    if (fd < 0) return false;
    struct guard *g;
    wl_list_for_each(g, &guards, link) {
        if (g->directory >= 0 && beneath(fd, g->directory) &&
                (g->phase != GUARD_FROZEN || read_number(g->directory, "cgroup.freeze") == 1)) return false;
    }
    /* The kernel stays authoritative across compositor restarts. */
    return read_number(fd, "cgroup.freeze") == 0;
}

void locachy_clipboard_init(void)
{
    wl_list_init(&guards);
    wl_list_init(&owner_resources);
    created.notify = client_event;
    wl_display_add_client_created_listener(server.wl_display, &created);
    logger = wl_display_add_protocol_logger(server.wl_display, protocol_message, NULL);
    /* Register before the foreign manager so hosts can bind in wire order. */
    if (logger && !wl_global_create(server.wl_display, &locachy_window_owner_v1_interface, 2, NULL, owner_bind)) {
        wlr_log(WLR_ERROR, "LOCachy window ownership interface unavailable");
    }
    watches = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (watches >= 0) watch_source = wl_event_loop_add_fd(server.wl_event_loop, watches, WL_EVENT_READABLE, changed, NULL);
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    if (!runtime || snprintf(socket_path, sizeof socket_path, "%s/locachy-clipboard-guard.sock", runtime) >= (int)sizeof socket_path) return;
    listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listener < 0) return;
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    strcpy(address.sun_path, socket_path);
    unlink(socket_path);
    mode_t old = umask(0177);
    int n = bind(listener, (struct sockaddr *)&address, sizeof address);
    umask(old);
    if (n < 0 || listen(listener, 16) < 0 || !logger || watches < 0 || !watch_source) goto fail;
    listener_source = wl_event_loop_add_fd(server.wl_event_loop, listener, WL_EVENT_READABLE, accept_transaction, NULL);
    if (listener_source) return;
fail:
    wlr_log(WLR_ERROR, "LOCachy clipboard freeze guard unavailable");
    close(listener); listener = -1;
    unlink(socket_path);
}

void locachy_clipboard_finish(void)
{
    if (listener_source) wl_event_source_remove(listener_source);
    if (listener >= 0) close(listener);
    if (socket_path[0]) unlink(socket_path);
    struct guard *g, *gt;
    wl_list_for_each_safe(g, gt, &guards, link) guard_drop(g);
    if (logger) wl_protocol_logger_destroy(logger);
    wl_list_remove(&created.link);
    if (watch_source) wl_event_source_remove(watch_source);
    if (watches >= 0) close(watches);
}
