/*
 * locachy-docs (/usr/local/lib/locachy/locachy-docs): the host's document
 * service, through which a private file of the user's home is dragged into
 * one container and no other (tools/DOCUMENTS.md).
 *
 *   locachy-docs              the service (rc.conf service_documents), as
 *                             root: in a cgroup of its own (DOCS_CGROUP) it
 *                             runs, as the user, the documents bus (a
 *                             dbus-daemon only the user reaches, never a
 *                             container), on which the packaged
 *                             xdg-document-portal and xdg-permission-store
 *                             start by their own service files, and the
 *                             server below; it attaches the containers'
 *                             views and ends all of it when one part ends
 *                             (process 1 starts it again)
 *   locachy-docs --attach NAME  (as root: link/locachy-app before container
 *                             NAME starts) DOCS_VIEWS/NAME made, and NAME's
 *                             view of the document portal attached on it
 *                             when the service runs; the service attaches
 *                             every DOCS_VIEWS/NAME itself when it starts
 *   locachy-docs --user       the server, as the user (the service starts it,
 *                             with the control socket on fd 3)
 *
 * The server answers the control socket (docs-proto.h), which only root
 * reaches; a container's process (cgroup app_NAME) is refused even then.
 * begin: the files of a drag become documents with no permission for any
 * application (AddFull, app id "", not persistent, not reused). drop: from
 * labwc before it lets a drop through, GrantPermissions(read) for container
 * NAME's app id (docs-proto.h) once NAME runs and has its view. end
 * cancelled, a connection that closes before its end, a drop refused: the
 * documents are deleted, their grants revoked first (labwc may have given
 * up waiting for the answer). A finished drop's documents stay until the
 * container's cgroup is empty (cgroup.events), then they go the same way.
 *
 * A view: the document portal's FUSE mount (/run/user/UID/doc, the user's,
 * without allow_other) shows container NAME only by-app/APPID: the documents
 * it may read. Root cannot look up a path in it, so the server opens it
 * (O_PATH, as the user) and root clones that (open_tree) onto DOCS_VIEWS/NAME
 * (move_mount): a directory of a shared mount. link/locachy-app binds that
 * directory itself (not the view on it) into the container as a slave at
 * /run/user/UID/doc, then attaches the view again: every attach and detach
 * on the host (the service started again) reaches the running container.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <glib-unix.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "base.h"
#include "daemon-helpers.h"
#include "docs-proto.h"
#include "file-io.h"
#include "exec.h"
#include "sandbox.h"
#include "internal.h"

#define USER_UID 1000
#ifndef DOCS_CGROUP
#define DOCS_CGROUP "/sys/fs/cgroup/locachy-docs"
#endif
#ifndef CGROUP_ROOT
#define CGROUP_ROOT "/sys/fs/cgroup" /* the containers' app_NAME */
#endif
#ifndef BUS_CONF
#define BUS_CONF "/usr/local/share/locachy/docs-bus.conf"
#endif
#ifndef SELF
#define SELF "/usr/local/lib/locachy/locachy-docs"
#endif
#define DOCS_LOCK DOCS_DIR "/lock"
#define DOCS_USER DOCS_DIR "/user"  /* the user's: the bus, the portal's data */
#define DOCS_BUS DOCS_USER "/bus"
#define DOCS_DATA DOCS_USER "/data"
#define DOCS_MAX 1024               /* documents of one drag */
#define LISTEN_FD 3
#define READY_FD 4
#ifndef AT_RECURSIVE
#define AT_RECURSIVE 0x8000
#endif

#define PORTAL "org.freedesktop.portal.Documents"
#define PORTAL_PATH "/org/freedesktop/portal/documents"

/* --- Root: the views --- */

/* Only change ownership on an opened directory, never through a symlink.
 * A private service directory may be reclaimed; the user runtime may not. */
static int ensure_dir(const char *path, mode_t mode, uid_t uid, gid_t gid, int reclaim)
{
    int made = mkdir(path, mode) == 0, fd = -1, ok = 0;
    if (made || errno == EEXIST) fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    if (fd >= 0 && fstat(fd, &st) == 0) {
        ok = reclaim || st.st_uid == (made ? geteuid() : uid);
        if (!ok) errno = EPERM;
        if (ok && (reclaim || (made && gid != (gid_t)-1))) ok = fchown(fd, uid, gid) == 0;
        if (ok && (gid == (gid_t)-1 || reclaim)) ok = fchmod(fd, mode) == 0;
    }
    int saved = errno;
    if (fd >= 0) close(fd);
    if (ok) return 0;
    say("locachy-docs: cannot prepare %s: %s", path, strerror(errno = saved));
    return -1;
}

/* DOCS_VIEWS: a tmpfs of its own, shared, so that what is mounted on a
 * directory in it reaches the containers' slave binds of that directory.
 * Under DOCS_LOCK (the service and locachy-app make it). */
static int lock_docs(int prepare_views)
{
    if (ensure_dir("/run/locachy", 0755, 0, (gid_t)-1, 0) < 0 ||
        ensure_dir(DOCS_DIR, 0755, 0, (gid_t)-1, 0) < 0) return -1;
    int fd = open(DOCS_LOCK, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    const char *action = "lock", *path = DOCS_LOCK;
    if (fd < 0 || flock(fd, LOCK_EX) < 0) goto failed;
    if (prepare_views) {
        struct stat dir, views;
        path = DOCS_VIEWS;
        action = "prepare";
        if (ensure_dir(path, 0755, 0, (gid_t)-1, 0) < 0 ||
            stat(DOCS_DIR, &dir) < 0 || stat(path, &views) < 0 ||
            (dir.st_dev == views.st_dev &&
             mount("docs-views", path, "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "mode=0755,size=1m") < 0) ||
            mount(NULL, path, NULL, MS_SHARED, NULL) < 0) goto failed;
    }
    return fd;
failed:
    say("locachy-docs: cannot %s %s: %s", action, path, strerror(errno));
    if (fd >= 0) close(fd);
    return -1;
}

/* Under DOCS_LOCK: ask the server for container NAME's portal O_PATH view and
 * clone it onto DOCS_VIEWS/NAME. Both the service and container start may call
 * this concurrently. */
static int attach_name(const char *name)
{
    char path[PATH_MAX], msg[128], reply[256];
    if (base_path_join(path, sizeof path, DOCS_VIEWS, name) < 0) return -1;
    int s = base_unix_connect(DOCS_CONTROL, SOCK_SEQPACKET, NULL), fd = -1, n = snprintf(msg, sizeof msg, "view %s", name);
    struct base_deadline dl = { CLOCK_MONOTONIC, base_monotonic_ms() + 10000 };
    ssize_t got = s >= 0 && n > 0 && (size_t)n < sizeof msg
                  ? base_packet_exchange(s, msg, (size_t)n, -1, reply, sizeof reply - 1, &fd, &dl, 0) : -1;
    if (s >= 0) close(s);
    if (got > 0) reply[got] = '\0';
    if (got <= 0 || strcmp(reply, "ok") != 0 || fd < 0) {
        if (s >= 0) say("locachy-docs: container %s: no view from the server: %s", name, got > 0 ? reply : "no answer");
        if (fd >= 0) close(fd);
        return -1;
    }
    int lock = lock_docs(0), r = -1;
    if (lock >= 0) {
        int tree = open_tree(fd, "", OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC | AT_EMPTY_PATH);
        if (tree < 0) {
            say("locachy-docs: container %s: cannot clone its view: %s", name, strerror(errno));
        } else {
            /* Private before it is attached: a peer of nothing but what the shared
             * mount gives it there. */
            struct mount_attr attr = { .propagation = MS_PRIVATE };
            if (mount_setattr(tree, "", AT_EMPTY_PATH | AT_RECURSIVE, &attr, sizeof attr) < 0) {
                say("locachy-docs: container %s: cannot isolate its new view; keeping the old view: %s", name, strerror(errno));
            } else {
                for (int i = 0; i < 64 && umount2(path, MNT_DETACH | UMOUNT_NOFOLLOW) == 0; i++) {}
                r = move_mount(tree, "", AT_FDCWD, path, MOVE_MOUNT_F_EMPTY_PATH);
                if (r < 0) say("locachy-docs: container %s: cannot attach its view on %s: %s", name, path, strerror(errno));
            }
            close(tree);
        }
        close(lock);
    }
    close(fd);
    return r;
}

static void for_each_view(int do_attach)
{
    DIR *d = opendir(DOCS_VIEWS);
    struct dirent *e;
    char path[PATH_MAX];
    while (d && (e = readdir(d)) != NULL) {
        if (do_attach) {
            if (base_valid_app_name(e->d_name, 0) && e->d_type == DT_DIR) attach_name(e->d_name);
        } else if (base_valid_app_name(e->d_name, 1) &&
                   base_path_join(path, sizeof path, DOCS_VIEWS, e->d_name) == 0) {
            for (int i = 0; i < 64 && umount2(path, MNT_DETACH | UMOUNT_NOFOLLOW) == 0; i++) {}
        }
    }
    if (d) closedir(d);
}

/* --- Root: the service --- */

enum { DOCS_BUS_CHILD, DOCS_SERVER_CHILD, DOCS_CHILDREN };

struct docs_stop { pid_t self; int sig, left; };

static int stop_member(pid_t pid, void *arg)
{
    struct docs_stop *s = arg;
    if (pid != s->self) { s->left = 1; kill(pid, s->sig); }
    return 0;
}

/* Ask politely, then use cgroup.kill only when the supervisor is outside it. */
static void end_children(int cdir, pid_t children[DOCS_CHILDREN])
{
    struct docs_stop stop = { .self = getpid() };
    double until = uptime() + 3;
    for (;;) {
        stop.left = 0;
        stop.sig = uptime() >= until ? SIGKILL : SIGTERM;
        if (cgroup_procs_each(cdir, NULL, stop_member, &stop) < 0 && errno != ENOENT)
            say("locachy-docs: cannot read %s members: %s", DOCS_CGROUP, strerror(errno));
        for (int i = 0; i < DOCS_CHILDREN; i++)
            if (children[i] > 0 && kill(children[i], stop.sig) == 0) stop.left = 1;
        for (pid_t gone; (gone = waitpid(-1, NULL, WNOHANG)) > 0;)
            for (int i = 0; i < DOCS_CHILDREN; i++)
                if (gone == children[i]) children[i] = 0;
        if (!stop.left || stop.sig == SIGKILL) {
            /* Remain managed even if the parent cgroup rejects migration.
             * A successful write is required before killing the group. */
            if (stop.left && strcmp(DOCS_CGROUP, CGROUP_ROOT) &&
                base_path_has_prefix(DOCS_CGROUP, CGROUP_ROOT) &&
                cgroup_write(AT_FDCWD, CGROUP_ROOT "/cgroup.procs", "0") == 0 &&
                cgroup_kill_wait(cdir, 2000) < 0)
                say("locachy-docs: cannot clear %s: %s", DOCS_CGROUP, strerror(errno));
            break;
        }
        usleep(50000);
    }
}

/* --- The server, as the user --- */

enum { DROP_NONE, DROP_CONTAINER, DROP_HOST };

struct conn {
    int fd;
    pid_t pid;
    enum base_cgroup_peer_kind kind;
    char comm[16];
};

struct session {
    unsigned id;
    struct conn *conn;     /* of its begin; NULL once it ended (done) */
    GPtrArray *docs;       /* document ids */
    int drop, revoke_pending;
    char app[256];         /* retained even after the container watch is removed */
    struct watch *target;  /* DROP_CONTAINER: live container watch */
    struct session *next;
};

struct watch {
    int wd;
    char name[65];
    char events[sizeof CGROUP_ROOT + 90];
    struct watch *next;
};

static GDBusConnection *bus;
static char mountpoint[PATH_MAX], home[PATH_MAX];
static struct session *sessions;
static struct watch *watches;
static unsigned next_session;
static int notify = -1;

static int portal_not_found(const GError *error)
{
    g_autofree char *name = error ? g_dbus_error_get_remote_error(error) : NULL;
    return g_strcmp0(name, "org.freedesktop.portal.Error.NotFound") == 0;
}

static GVariant *portal_call(const char *method, GVariant *args, GUnixFDList *fds, int timeout_ms,
                             char *why, size_t size, int *not_found)
{
    g_autoptr(GError) error = NULL;
    GVariant *r = g_dbus_connection_call_with_unix_fd_list_sync(bus, PORTAL, PORTAL_PATH, PORTAL, method, args, NULL,
                                                               G_DBUS_CALL_FLAGS_NONE, timeout_ms, fds, NULL, NULL,
                                                               &error);
    if (not_found) *not_found = portal_not_found(error);
    if (!r) snprintf(why, size, "%s: %s", method, error ? error->message : "failed");
    return r;
}

enum lease_event { LEASE_CANCEL, LEASE_DONE };
static guint revoke_timer;
static gboolean retry_revoke(gpointer data);

static void lease_end(struct session *s, enum lease_event event)
{
    s->conn = NULL;
    if (event == LEASE_DONE && s->drop == DROP_CONTAINER) return;
    s->target = NULL;
    if (event != LEASE_DONE || s->drop != DROP_HOST) {
        /* Keep each unconfirmed document for retry, even after its source
         * connection or its container watch is gone. */
        char why[256];
        for (guint i = 0; i < s->docs->len;) {
            const char *id = g_ptr_array_index(s->docs, i);
            int absent = 0;
            g_autoptr(GVariant) revoked = s->app[0]
                ? portal_call("RevokePermissions", g_variant_new("(ss^as)", id, s->app, (char *[]){ "read", NULL }),
                              NULL, 5000, why, sizeof why, &absent) : NULL;
            if (s->app[0] && !revoked && !absent) say("locachy-docs: %s", why);
            g_autoptr(GVariant) deleted = absent ? NULL :
                portal_call("Delete", g_variant_new("(s)", id), NULL, 5000, why, sizeof why, &absent);
            if (!deleted && !absent) say("locachy-docs: %s%s", why, revoked ? "" : "; revocation pending");
            if (revoked || deleted || absent) g_ptr_array_remove_index(s->docs, i);
            else i++;
        }
        if (s->docs->len) {
            s->revoke_pending = 1;
            /* Back off only after a portal failure; clean up immediately on lifecycle events. */
            if (!revoke_timer) revoke_timer = g_timeout_add_seconds(5, retry_revoke, NULL);
            return;
        }
    }
    struct session **p = &sessions;
    while (*p != s) p = &(*p)->next;
    *p = s->next;
    g_ptr_array_unref(s->docs);
    g_free(s);
}

/* A container ending revokes even a grant whose source has not sent end yet. */
static void revoke_owned_leases(struct conn *c, const struct watch *target)
{
    for (struct session *s = sessions, *next; s; s = next) {
        next = s->next;
        if (c ? s->conn != c : s->target != target) continue;
        if (target) say("locachy-docs: container %s ended: withdrawing its %u documents", target->name, s->docs->len);
        lease_end(s, LEASE_CANCEL);
    }
}

static void retry_finished(struct session *s, int done)
{
    if (done) g_ptr_array_remove_index(s->docs, 0);
    else {
        g_ptr_array_add(s->docs, g_ptr_array_steal_index(s->docs, 0));
    }
    revoke_timer = 0;
    if (!s->docs->len) lease_end(s, LEASE_CANCEL);
    else {
        /* Pending sessions have no connection; rotate them so a failing
         * document cannot keep another abandoned lease from being retried. */
        struct session **p = &sessions;
        while (*p != s) p = &(*p)->next;
        *p = s->next;
        while (*p) p = &(*p)->next;
        *p = s;
        s->next = NULL;
    }
    for (const struct session *p = sessions; p; p = p->next) if (p->revoke_pending) {
        revoke_timer = done ? g_idle_add(retry_revoke, NULL) : g_timeout_add_seconds(5, retry_revoke, NULL);
        break;
    }
}

static void retry_revoked(GObject *source, GAsyncResult *result, gpointer data)
{
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    int done = reply || portal_not_found(error);
    if (!done) say("locachy-docs: RevokePermissions: %s; revocation pending", error->message);
    retry_finished(data, done);
}

static void retry_deleted(GObject *source, GAsyncResult *result, gpointer data)
{
    struct session *s = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    int done = reply || portal_not_found(error);
    if (!done) {
        say("locachy-docs: Delete: %s; revocation pending", error->message);
        if (s->app[0]) {
            const char *id = g_ptr_array_index(s->docs, 0);
            g_dbus_connection_call(bus, PORTAL, PORTAL_PATH, PORTAL, "RevokePermissions",
                                   g_variant_new("(ss^as)", id, s->app, (char *[]){ "read", NULL }), NULL,
                                   G_DBUS_CALL_FLAGS_NONE, 5000, NULL, retry_revoked, s);
            return;
        }
    }
    retry_finished(s, done);
}

static gboolean retry_revoke(gpointer data)
{
    (void)data;
    for (struct session *s = sessions; s; s = s->next) if (s->revoke_pending) {
        /* One asynchronous call per pass; deletion itself revokes all grants. */
        g_dbus_connection_call(bus, PORTAL, PORTAL_PATH, PORTAL, "Delete",
                               g_variant_new("(s)", (const char *)g_ptr_array_index(s->docs, 0)), NULL,
                               G_DBUS_CALL_FLAGS_NONE, 5000, NULL, retry_deleted, s);
        return G_SOURCE_REMOVE; /* Keep revoke_timer nonzero until the reply. */
    }
    revoke_timer = 0;
    return G_SOURCE_REMOVE;
}

static struct session *session_of(struct conn *c, const char *id, pid_t pid)
{
    unsigned long n = 0;
    if (id) {
        /* Match the canonical decimal spelling sent in the begin reply. */
        if (id[0] < '0' || id[0] > '9' || (id[0] == '0' && id[1])) return NULL;
        char *end;
        errno = 0;
        n = strtoul(id, &end, 10);
        if (errno == ERANGE || *end || n > UINT_MAX) return NULL;
    }
    for (struct session *s = sessions; s; s = s->next)
        if (id ? s->conn == c && s->id == n : s->conn && s->conn->pid == pid &&
                 s->drop == DROP_NONE && s->docs->len) return s;
    return NULL;
}

static void conn_close(gpointer data)
{
    struct conn *c = data;
    revoke_owned_leases(c, NULL);
    close(c->fd);
    g_free(c);
}

static gboolean on_conn(gint fd, GIOCondition cond, gpointer data)
{
    struct conn *c = data;
    char text[DOCS_MSG_MAX + 1], single_line[512];
    const char *answer = NULL;
    g_autoptr(GString) paths = NULL;
    int fds[DOCS_FDS_MAX], view_fd = -1;
    size_t nfds = 0;
    ssize_t n = base_packet_recv(fd, text, DOCS_MSG_MAX, fds, DOCS_FDS_MAX, &nfds, MSG_DONTWAIT);
    if (n < 0) {
        if (errno == EMSGSIZE) { answer = "error malformed request"; goto respond; }
        return errno == EAGAIN && !(cond & (G_IO_HUP | G_IO_ERR)) ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
    }
    if (n == 0) goto respond;
    text[n] = '\0';
    if (strlen(text) != (size_t)n) {
        answer = "error malformed request";
    } else if (strncmp(text, "begin", 5) == 0) {
        /* begin / begin-more SESSION: names (lines after the first) and fds. */
        char *names[DOCS_FDS_MAX + 1], *save = NULL, *head = strtok_r(text, "\n", &save);
        int nnames = 0;
        for (char *l = strtok_r(NULL, "\n", &save); l && nnames <= DOCS_FDS_MAX; l = strtok_r(NULL, "\n", &save))
            names[nnames++] = l;
        struct session *s = NULL;
        if (head && strcmp(head, "begin") == 0) {
            s = g_new0(struct session, 1);
            *s = (struct session){ .id = ++next_session, .conn = c, .docs = g_ptr_array_new_with_free_func(g_free), .next = sessions };
            sessions = s;
        } else if (head && strncmp(head, "begin-more ", 11) == 0) {
            s = session_of(c, head + 11, 0);
        }
        if (!s || s->drop != DROP_NONE) { answer = "error no such drag"; goto respond; }
        char why[512] = "";
        if (nnames != (int)nfds || nnames == 0 || nnames > DOCS_FDS_MAX)
            snprintf(why, sizeof why, "%d names for %d files", nnames, (int)nfds);
        else if (s->docs->len + (guint)nnames > DOCS_MAX)
            snprintf(why, sizeof why, "more than %d files", DOCS_MAX);
        /* What each fd is, as the portal will see it: its path's last name
         * must be the name files saw, in the home, a file or a folder. */
        int dirs[DOCS_FDS_MAX] = { 0 }, ndirs = 0;
        for (int i = 0; i < nnames && !why[0]; i++) {
            char at[64], path[PATH_MAX];
            struct stat st;
            int flags = fcntl(fds[i], F_GETFL);
            snprintf(at, sizeof at, "/proc/self/fd/%d", fds[i]);
            ssize_t r = readlink(at, path, sizeof path - 1);
            if (r > 0) path[r] = '\0';
            const char *base = r > 0 ? strrchr(path, '/') : NULL;
            const char *err = (flags < 0 || !(flags & O_PATH) || (flags & O_NOFOLLOW) || fstat(fds[i], &st) < 0)
                ? "not an O_PATH descriptor that follows links"
                : (!base || strcmp(base + 1, names[i]) != 0) ? "renamed or moved"
                : (!home[1] || !base_path_has_prefix(path, home) || !strcmp(path, home)) ? "not in the home"
                : (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) ? "neither a file nor a folder" : NULL;
            if (err) snprintf(why, sizeof why, "%s: %s", names[i], err);
            else ndirs += (dirs[i] = S_ISDIR(st.st_mode));
        }
        /* Files, then folders (the DIRECTORY flag is per call): AddFull, no
         * application's permission, a document of its own each time. */
        const char *ids[DOCS_FDS_MAX] = { 0 }; /* borrowed from s->docs */
        for (int pass = 0; pass < 2 && !why[0]; pass++) {
            if ((pass == 1 && ndirs == 0) || (pass == 0 && ndirs == nnames)) continue;
            g_autoptr(GUnixFDList) list = g_unix_fd_list_new();
            GVariantBuilder handles;
            g_variant_builder_init(&handles, G_VARIANT_TYPE("ah"));
            int order[DOCS_FDS_MAX], k = 0;
            for (int i = 0; i < nnames && !why[0]; i++) {
                if (dirs[i] != pass) continue;
                int h = g_unix_fd_list_append(list, fds[i], NULL);
                if (h < 0) snprintf(why, sizeof why, "cannot pass %s", names[i]);
                g_variant_builder_add(&handles, "h", h);
                order[k++] = i;
            }
            if (why[0]) { g_variant_builder_clear(&handles); break; }
            g_autoptr(GVariant) r = portal_call("AddFull", g_variant_new("(ahus^as)", &handles, pass ? 8u : 0u,
                                               "", (char *[]){ NULL }), list, 10000, why, sizeof why, NULL);
            if (!r) break;
            g_auto(GStrv) got = NULL;
            g_variant_get(r, "(^as@a{sv})", &got, NULL);
            guint count = got ? g_strv_length(got) : 0;
            for (guint i = 0; i < count; i++) {
                if (!got[i][0]) continue;
                char *id = g_strdup(got[i]);
                g_ptr_array_add(s->docs, id);
                if (i < (guint)k) ids[order[i]] = id;
            }
            if (count != (guint)k) snprintf(why, sizeof why, "the portal made %u documents of %d", count, k);
        }
        paths = g_string_new(NULL);
        g_string_printf(paths, "ok %u", s->id);
        for (int i = 0; i < nnames && !why[0]; i++) {
            if (!ids[i] || strchr(ids[i], '/')) { snprintf(why, sizeof why, "%s: no document", names[i]); break; }
            g_string_append_printf(paths, "\n%s/%s/%s", mountpoint, ids[i], names[i]);
        }
        if (paths->len >= DOCS_MSG_MAX) snprintf(why, sizeof why, "the paths do not fit a reply");
        answer = paths->str;
        if (why[0]) {
            /* All or nothing: the drag's documents so far go too. */
            say("locachy-docs: pid %d: drag refused: %s", (int)c->pid, why);
            lease_end(s, LEASE_CANCEL);
            g_snprintf(single_line, sizeof single_line, "error %s", why);
            answer = single_line;
        }
    } else if (nfds > 0) {
        answer = "error unexpected descriptors";
    } else if (strncmp(text, "end ", 4) == 0) {
        /* end SESSION done|cancelled: unanswered (files closes right after). */
        char id[16], how[16];
        struct session *s = sscanf(text, "end %15s %15s", id, how) == 2 ? session_of(c, id, 0) : NULL;
        if (!s || (strcmp(how, "done") != 0 && strcmp(how, "cancelled") != 0))
            say("locachy-docs: pid %d: %.40s: no such drag", (int)c->pid, text);
        else
            lease_end(s, strcmp(how, "done") == 0 ? LEASE_DONE : LEASE_CANCEL);
    } else if (strncmp(text, "drop ", 5) == 0) {
        /* drop SOURCE_PID container NAME | host | xwayland, from labwc */
        int pid = 0, used = 0;
        char where[16] = "", name[80] = "", app[256], why[512] = "";
        if (c->kind != BASE_PEER_HOST || strcmp(c->comm, "labwc") != 0) { answer = "refuse only the compositor tells drops"; goto respond; }
        if (sscanf(text, "drop %d %15s %n", &pid, where, &used) < 2 || pid <= 0) { answer = "refuse malformed drop"; goto respond; }
        if (used) base_copy_z(name, sizeof name, text + used);
        struct session *s = session_of(NULL, NULL, pid); /* newest first */
        if (!s) { snprintf(single_line, sizeof single_line, "refuse no drag of pid %d", pid); answer = single_line; goto respond; }
        if (strcmp(where, "host") == 0 && !name[0]) { s->drop = DROP_HOST; answer = "ok"; goto respond; }
        if (strcmp(where, "container") == 0 && base_valid_app_name(name, 1) && base_native_window_name(name)) {
            /* labwc asks "host" for one (locachy-drop.c): it is no container. */
            snprintf(why, sizeof why, "%s is a native window, not a container", name);
        } else if (strcmp(where, "container") != 0 || docs_app_id(name, app, sizeof app) < 0) {
            snprintf(why, sizeof why, "%s cannot be told apart", strcmp(where, "xwayland") == 0 ? "X11 programs" : "the target");
        } else {
            char view_path[PATH_MAX], own_path[PATH_MAX];
            struct stat a, b;
            int view_ok = base_path_join(view_path, sizeof view_path, DOCS_VIEWS, name) == 0 &&
                          snprintf(own_path, sizeof own_path, "%s/by-app/%s", mountpoint, app) < (int)sizeof own_path &&
                          stat(view_path, &a) == 0 && stat(own_path, &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
            if (!view_ok) {
                snprintf(why, sizeof why, "%s has no document view", name);
            } else {
                /* Watch container NAME so its documents are deleted once its cgroup empties. */
                struct watch *w = watches;
                while (w && strcmp(w->name, name)) w = w->next;
                if (!w) {
                    w = g_new0(struct watch, 1);
                    base_copy_z(w->name, sizeof w->name, name);
                    snprintf(w->events, sizeof w->events, "%s/app_%s/cgroup.events", CGROUP_ROOT, w->name);
                    w->wd = inotify_add_watch(notify, w->events, IN_MODIFY | IN_DELETE_SELF);
                    if (w->wd < 0) { g_free(w); w = NULL; }
                    else { w->next = watches; watches = w; }
                }
                if (!w || !cgroup_populated(w->events)) {
                    snprintf(why, sizeof why, "%s is not running", name);
                } else {
                    /* Recorded before the first grant so any failure/cancel revokes everything granted. */
                    s->drop = DROP_CONTAINER;
                    s->target = w;
                    base_copy_z(s->app, sizeof s->app, app);
                }
            }
        }
        for (guint i = 0; i < s->docs->len && !why[0]; i++) {
            g_autoptr(GVariant) r = portal_call("GrantPermissions",
                                                g_variant_new("(ss^as)", (char *)g_ptr_array_index(s->docs, i), app,
                                                              (char *[]){ "read", NULL }), NULL, 2000, why, sizeof why, NULL);
            if (!r) break;
        }
        if (why[0]) {
            /* Refused: labwc cancels the drag; nothing of it stays readable. */
            say("locachy-docs: pid %d: drop refused: %s", pid, why);
            lease_end(s, LEASE_CANCEL);
            g_snprintf(single_line, sizeof single_line, "refuse %s", why);
            answer = single_line;
        } else {
            say("locachy-docs: pid %d: %u documents readable by %s", pid, s->docs->len, name);
            answer = "ok";
        }
    } else if (strncmp(text, "view ", 5) == 0) {
        /* view NAME: from root's link/locachy-app or the service, not a window. */
        char app[256], path[PATH_MAX];
        if (c->kind != BASE_PEER_HOST || docs_app_id(text + 5, app, sizeof app) < 0 ||
            snprintf(path, sizeof path, "%s/by-app/%s", mountpoint, app) >= (int)sizeof path) {
            answer = "error no view for that";
        } else if ((view_fd = open(path, O_PATH | O_DIRECTORY | O_CLOEXEC)) < 0) {
            g_snprintf(single_line, sizeof single_line, "error %s: %s", path, strerror(errno));
            answer = single_line;
        } else answer = "ok";
    } else {
        answer = "error unknown request";
    }
respond:
    if (answer == single_line)
        for (char *p = single_line; (p = strchr(p, '\n')); p++) *p = ' ';
    if (answer && base_packet_send(c->fd, answer, strlen(answer), &view_fd, view_fd >= 0, MSG_DONTWAIT) < 0)
        say("locachy-docs: pid %d: reply not sent: %s", (int)c->pid, strerror(errno));
    if (view_fd >= 0) close(view_fd);
    for (size_t i = 0; i < nfds; i++) close(fds[i]);
    return n > 0 || answer ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

static gboolean on_listen(gint fd, GIOCondition cond, gpointer data)
{
    (void)cond; (void)data;
    int s = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (s < 0) return G_SOURCE_CONTINUE;
    struct conn *c = g_new0(struct conn, 1);
    c->fd = s;
    /* A peer of the control socket: root only, and no container's process even then. */
    struct base_unix_peer peer;
    c->kind = base_unix_host_peer(s, 0, NULL, &peer);
    c->pid = peer.id.pid;
    base_copy_z(c->comm, sizeof c->comm, peer.comm);
    int ok = c->kind != BASE_PEER_UNKNOWN;
    if (!ok && (!c->pid || !peer.id.uid))
        say("locachy-docs: pid %d (%s) refused: %s%s", (int)c->pid, c->comm, peer.cgroup[0] ? "0::" : "",
            peer.cgroup[0] ? peer.cgroup : errno == ESRCH ? "gone" : strerror(errno));
    base_unix_peer_close(&peer);
    if (!ok) { close(s); g_free(c); return G_SOURCE_CONTINUE; }
    g_unix_fd_add_full(G_PRIORITY_DEFAULT, s, G_IO_IN | G_IO_HUP | G_IO_ERR, on_conn, c, conn_close);
    return G_SOURCE_CONTINUE;
}

static void notify_event(const struct inotify_event *event, void *data)
{
    (void)data;
    /* Overflow can hide the event that emptied a watched cgroup. */
    for (struct watch **w = &watches; *w;) {
        struct watch *watched = *w;
        int ignored = watched->wd == event->wd && (event->mask & IN_IGNORED);
        if ((watched->wd == event->wd || (event->mask & IN_Q_OVERFLOW)) &&
            (ignored || !cgroup_populated(watched->events))) {
            revoke_owned_leases(NULL, watched);
            if (!ignored) inotify_rm_watch(notify, watched->wd);
            *w = watched->next;
            g_free(watched);
        } else w = &watched->next;
    }
}

static gboolean on_term(gpointer data) { g_main_loop_quit(data); return G_SOURCE_REMOVE; }

static gboolean on_notify(gint fd, GIOCondition cond, gpointer data)
{
    (void)cond;
    if (base_inotify_drain(fd, 8, notify_event, NULL) >= 0) return G_SOURCE_CONTINUE;
    say("locachy-docs: cannot read container watches: %s; ending", strerror(errno));
    return on_term(data);
}

static void portal_vanished(GDBusConnection *connection, const gchar *name, gpointer data)
{ (void)connection; say("locachy-docs: %s is gone: ending", name); g_main_loop_quit(data); }

static void stop_on_signal(int sig, void *arg)
{ if (sig != SIGCHLD && !*(int *)arg) *(int *)arg = sig; }

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    if (argc == 2 && strcmp(argv[1], "--user") == 0) {
        const char *address = getenv("DBUS_SESSION_BUS_ADDRESS"), *h = getenv("HOME");
        if (!address || !h || !realpath(h, home) || fcntl(LISTEN_FD, F_GETFD) < 0) {
            say("locachy-docs: --user: started by the service only");
            return 2;
        }
        g_autoptr(GError) error = NULL;
        bus = g_dbus_connection_new_for_address_sync(address, G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                                      G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, &error);
        if (!bus) { say("locachy-docs: no documents bus: %s", error->message); return 1; }
        g_dbus_connection_set_exit_on_close(bus, TRUE);
        char why[512];
        /* Started by its service file, it answers once its FUSE file system is mounted. */
        GVariant *r = portal_call("GetMountPoint", NULL, NULL, 30000, why, sizeof why, NULL);
        if (!r) { say("locachy-docs: no document portal: %s", why); return 1; }
        const char *mp = NULL;
        g_variant_get(r, "(^&ay)", &mp);
        snprintf(mountpoint, sizeof mountpoint, "%s", mp ? mp : "");
        g_variant_unref(r);
        if (mountpoint[0] != '/') { say("locachy-docs: the document portal has no mount point"); return 1; }
        GMainLoop *loop = g_main_loop_new(NULL, FALSE);
        g_bus_watch_name_on_connection(bus, PORTAL, G_BUS_NAME_WATCHER_FLAGS_NONE, NULL, portal_vanished, loop, NULL);
        notify = base_inotify_open(NULL, 0, NULL);
        if (notify < 0) return 1;
        g_unix_fd_add(notify, G_IO_IN, on_notify, loop);
        g_unix_fd_add(LISTEN_FD, G_IO_IN, on_listen, NULL);
        g_unix_signal_add(SIGTERM, on_term, loop);
        g_unix_signal_add(SIGINT, on_term, loop);
        if (base_write_all(READY_FD, "ready\n", 6, 0) < 0) return 1;
        close(READY_FD);
        say("locachy-docs: documents at %s", mountpoint);
        g_main_loop_run(loop);
        return 1; /* the service ends with it, and starts again */
    }
    if (argc == 3 && strcmp(argv[1], "--attach") == 0) {
        const char *name = argv[2];
        char path[PATH_MAX];
        if (geteuid() != 0 || !base_valid_app_name(name, 0)) {
            say("locachy-docs: usage: locachy-docs --attach NAME (as root; NAME a container)");
            return 2;
        }
        /* Make and verify DOCS_VIEWS/NAME in a bare clone of the views mount, never
         * through the user's FUSE mount attached on it (which root cannot enter). */
        int lock = lock_docs(1);
        int ok = lock >= 0 && base_path_join(path, sizeof path, DOCS_VIEWS, name) == 0 &&
                 (mkdir(path, 0755) == 0 || errno == EEXIST);
        int bare = ok ? open_tree(AT_FDCWD, DOCS_VIEWS, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC) : -1;
        struct stat st;
        ok = bare >= 0 && fstatat(bare, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode) &&
             st.st_uid == 0 && fchmodat(bare, name, 0755, 0) == 0;
        if (!ok && lock >= 0) say("locachy-docs: %s/%s is not a folder of root's: %s", DOCS_VIEWS, name, strerror(errno));
        if (bare >= 0) close(bare);
        if (lock >= 0) close(lock);
        if (!ok) return 1;
        if (attach_name(name) < 0) {
            say("locachy-docs: container %s: no document view now (the document service attaches it when it runs)", name);
            return 1;
        }
        return 0;
    }
    if (argc != 1) { say("locachy-docs: usage: locachy-docs [--attach NAME]"); return 2; }
    umask(077);
    if (geteuid() != 0) { say("locachy-docs: the service runs as root"); return 2; }
    struct base_user user;
    if (base_user(USER_UID, &user) < 0 || user.home[0] != '/') {
        say("locachy-docs: there is no user %d with an absolute home directory", USER_UID);
        return 1;
    }
    char runtime[64], doc_mount[80];
    snprintf(runtime, sizeof runtime, "/run/user/%u", (unsigned)user.uid);
    snprintf(doc_mount, sizeof doc_mount, "%s/doc", runtime);

    /* Enter DOCS_CGROUP after clearing any leftover processes from an earlier run. */
    if (mkdir(DOCS_CGROUP, 0755) < 0 && errno != EEXIST) { say("locachy-docs: cannot make %s: %s", DOCS_CGROUP, strerror(errno)); return 1; }
    int cdir = open(DOCS_CGROUP, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (cdir < 0) { say("locachy-docs: cannot open %s: %s", DOCS_CGROUP, strerror(errno)); return 1; }
    struct cgroup_events ev;
    if (cgroup_events_at(cdir, NULL, &ev) == 0 && ev.populated == 1) {
        say("locachy-docs: ending what an earlier run left in %s", DOCS_CGROUP);
        (void)cgroup_kill_wait(cdir, 2000);
    }
    if (cgroup_write(cdir, "cgroup.procs", "0") < 0) { say("locachy-docs: cannot enter %s: %s", DOCS_CGROUP, strerror(errno)); return 1; }
    prctl(PR_SET_CHILD_SUBREAPER, 1);

    /* Ensure /dev/fuse is user-accessible (0666 from udevd) before portal startup. */
    struct stat st = { 0 };
    if (access("/dev/fuse", F_OK) != 0 && base_run_status((char *[]){ "/sbin/modprobe", "-q", "fuse", NULL }, 0) != 0) {
        say("locachy-docs: no /dev/fuse: the document portal cannot mount");
        return 1;
    }
    if (stat("/dev/fuse", &st) != 0 || (st.st_mode & 0006) != 0006) {
        char *trigger[] = { "/usr/bin/udevadm", "trigger", "--action=add", "--subsystem-match=misc",
                            "--sysname-match=fuse", "--settle", NULL };
        if (base_udev_wait_and_trigger(&(struct base_child_spec){ .argv = trigger,
                                       .flags = BASE_CHILD_GROUP | BASE_CHILD_DEFAULT_NULL }, 30000, 0) != 0)
            say("locachy-docs: udevd did not describe /dev/fuse");
        if (stat("/dev/fuse", &st) < 0 || (st.st_mode & 0006) != 0006) {
            say("locachy-docs: /dev/fuse is not open to the user (mode %o): the document portal cannot mount",
                (unsigned)(st.st_mode & 07777));
            return 1;
        }
    }

    int lock = lock_docs(1);
    if (lock < 0) return 1;
    for_each_view(0); /* views of an earlier run's portal */
    close(lock);

    /* Prepare the user's runtime directory and private bus/portal data dir. */
    if (ensure_dir("/run/user", 0755, 0, (gid_t)-1, 0) < 0 || ensure_dir(runtime, 0700, user.uid, user.gid, 0) < 0) return 1;
    for (int i = 0; i < 64 && umount2(doc_mount, MNT_DETACH | UMOUNT_NOFOLLOW) == 0; i++) {}
    if (ensure_dir(DOCS_USER, 0700, user.uid, user.gid, 1) < 0 || ensure_dir(DOCS_DATA, 0700, user.uid, user.gid, 0) < 0) return 1;

    const int handled[] = { SIGCHLD, SIGTERM, SIGINT, SIGHUP };
    int signals = base_signalfd_open(handled, sizeof handled / sizeof *handled, 1, NULL);
    if (signals < 0) { say("locachy-docs: signalfd: %s", strerror(errno)); return 1; }
    int control = base_unix_listen(DOCS_CONTROL, SOCK_SEQPACKET, 0600);
    if (control < 0) say("locachy-docs: cannot listen on %s: %s", DOCS_CONTROL, strerror(errno));
    int ready[DOCS_CHILDREN][2];
    if (control < 0 || pipe2(ready[DOCS_BUS_CHILD], O_CLOEXEC) < 0 || pipe2(ready[DOCS_SERVER_CHILD], O_CLOEXEC) < 0) return 1;

    /* Kept while the service runs. Private runtime data, not the user's flatpak database. */
    char *const env[] = { g_strconcat("HOME=", user.home, NULL), g_strconcat("USER=", user.name, NULL),
        g_strconcat("LOGNAME=", user.name, NULL), g_strconcat("XDG_RUNTIME_DIR=", runtime, NULL),
        "PATH=/usr/local/sbin:/usr/local/bin:/usr/bin", "XDG_DATA_HOME=" DOCS_DATA,
        "DBUS_SESSION_BUS_ADDRESS=unix:path=" DOCS_BUS, NULL };
    char *bus_argv[] = { "/usr/bin/dbus-daemon", "--config-file=" BUS_CONF, "--nofork", "--nopidfile",
                         "--address=unix:path=" DOCS_BUS, "--print-address=" G_STRINGIFY(READY_FD), NULL };
    char *server_argv[] = { SELF, "--user", NULL };
    pid_t children[DOCS_CHILDREN] = { 0 };
    const struct { char *const *argv; const char *name; int timeout; } parts[DOCS_CHILDREN] = {
        [DOCS_BUS_CHILD] = { bus_argv, "documents bus", 10 },
        [DOCS_SERVER_CHILD] = { server_argv, "server", 30 },
    };
    sigset_t none;
    sigemptyset(&none);
    for (int i = 0; i < DOCS_CHILDREN; i++) {
        int server = i == DOCS_SERVER_CHILD;
        /* nnp only for server: the bus's portal mounts FUSE via setuid fusermount3. */
        const struct base_fd_map map[] = { { BASE_FD_NULL, STDIN_FILENO }, { ready[i][1], READY_FD }, { server ? control : -1, LISTEN_FD } };
        const struct base_child_sandbox sandbox = { .uid = user.uid, .gid = user.gid, .cwd = "/", .death_signal = SIGTERM,
            .flags = BASE_SANDBOX_IDS | BASE_SANDBOX_CLEAR_GROUPS | BASE_SANDBOX_PDEATHSIG |
                     (server ? BASE_SANDBOX_NNP | BASE_SANDBOX_NONDUMPABLE : 0) };
        children[i] = base_child_start_pid(&(struct base_child_spec){
            .path = parts[i].argv[0], .argv = parts[i].argv, .envp = env, .map = map, .nmaps = server ? 3 : 2,
            .mask = &none, .sandbox = &sandbox, .flags = BASE_CHILD_CLOSE_FDS,
        });
        if (children[i] < 0) say("locachy-docs: cannot start %s: %s", parts[i].argv[0], strerror(errno));
        if (server) close(control);
        close(ready[i][1]);
        /* Wait for the bus address or server ready line. Any bytes count,
         * even if the line ends at EOF instead of a newline. */
        struct pollfd p = { .fd = ready[i][0], .events = POLLIN };
        double until = uptime() + parts[i].timeout;
        char line[255];
        size_t n = 0;
        while (children[i] > 0 && n < sizeof line) {
            int left = (int)((until - uptime()) * 1000);
            if (left <= 0 || poll(&p, 1, left) <= 0) break;
            ssize_t r = read(p.fd, line + n, sizeof line - n);
            if (r <= 0) break;
            n += (size_t)r;
            if (memchr(line, '\n', n)) break;
        }
        if (!n) {
            say("locachy-docs: the %s did not start", parts[i].name);
            end_children(cdir, children);
            if (server) unlink(DOCS_CONTROL);
            return 1;
        }
        close(p.fd);
    }
    for_each_view(1);
    say("locachy-docs: serving %s (bus pid %d, server pid %d)", DOCS_CONTROL,
        (int)children[DOCS_BUS_CHILD], (int)children[DOCS_SERVER_CHILD]);

    int status = 0;
    for (;;) {
        struct pollfd p = { .fd = signals, .events = POLLIN };
        int stop = 0;
        if (poll(&p, 1, -1) < 0) {
            if (errno == EINTR) continue;
            say("locachy-docs: cannot wait for signals: %s", strerror(errno));
            status = 1; break;
        }
        if (!(p.revents & POLLIN) || base_signalfd_drain(signals, stop_on_signal, &stop) < 0) {
            say("locachy-docs: cannot read signals"); status = 1; break;
        }
        if (stop) { say("locachy-docs: ending (signal %d)", stop); break; }
        pid_t pid;
        int st_w, gone = 0;
        while ((pid = waitpid(-1, &st_w, WNOHANG)) > 0)
            for (int i = 0; i < DOCS_CHILDREN; i++) if (pid == children[i]) {
                say("locachy-docs: the %s ended (status %d): ending, to start again", i == DOCS_BUS_CHILD ? "bus" : parts[i].name,
                    WIFEXITED(st_w) ? WEXITSTATUS(st_w) : 128 + WTERMSIG(st_w));
                children[i] = 0;
                gone = 1;
            }
        if (gone) { status = 1; break; }
    }
    close(signals);
    end_children(cdir, children);
    close(cdir);
    int l = lock_docs(0);
    for_each_view(0);
    if (l >= 0) close(l);
    for (int i = 0; i < 64 && umount2(doc_mount, MNT_DETACH | UMOUNT_NOFOLLOW) == 0; i++) {}
    unlink(DOCS_CONTROL);
    return status;
}
