/* Register two native PipeWire SecurityContexts for one app lifetime. Only
 * the consumer directory is visible in the app. The close pipe revokes both
 * listeners and their clients. Re-register on the manager socket's return. */
#include "base.h"
#include "exec.h"
#include "file-io.h"
#include <errno.h>
#include <pipewire/pipewire.h>
#include <pipewire/extensions/security-context.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

struct cast {
    struct pw_main_loop *loop;
    struct pw_registry *registry;
    struct pw_security_context *security;
    int sequence, result, ended;
};

static void global(void *arg, uint32_t id, uint32_t perms, const char *type,
                   uint32_t version, const struct spa_dict *props)
{
    (void)perms; (void)props;
    struct cast *c = arg;
    if (!strcmp(type, PW_TYPE_INTERFACE_SecurityContext))
        c->security = pw_registry_bind(c->registry, id, type, SPA_MIN(version, (uint32_t)PW_VERSION_SECURITY_CONTEXT), 0);
}

static void complete(void *arg, uint32_t id, int seq)
{
    struct cast *c = arg;
    if (id == PW_ID_CORE && seq == c->sequence) pw_main_loop_quit(c->loop);
}

static void failed(void *arg, uint32_t id, int seq, int error, const char *message)
{
    (void)id; (void)seq;
    struct cast *c = arg;
    c->result = error;
    fprintf(stderr, "screencast-session: PipeWire: %s\n", message);
    pw_main_loop_quit(c->loop);
}

static void shutdown_cast(void *arg, int sig)
{
    (void)sig;
    struct cast *c = arg;
    c->ended = 1;
    pw_main_loop_quit(c->loop);
}

static void reaped(void *arg, int sig)
{
    (void)sig;
    struct cast *c = arg;
    pw_main_loop_quit(c->loop);
}

static void changed(void *arg, int fd, uint32_t mask)
{
    (void)fd; (void)mask;
    pw_main_loop_quit(((struct cast *)arg)->loop);
}

static int sync_core(struct cast *c, struct pw_core *core)
{
    c->sequence = pw_core_sync(core, PW_ID_CORE, 0);
    if (c->sequence < 0) return c->sequence;
    int result = pw_main_loop_run(c->loop);
    return c->ended ? -EINTR : c->result < 0 ? c->result : result;
}

static int serve(struct cast *c, const char *manager, const char *sink, const char *source,
                 const char *app, const char *instance, char *const backend[])
{
    struct pw_loop *loop = pw_main_loop_get_loop(c->loop);
    struct pw_context *ctx = pw_context_new(loop, NULL, 0);
    if (!ctx) return -errno;
    struct pw_core *core = pw_context_connect(ctx, pw_properties_new(PW_KEY_REMOTE_NAME, manager, NULL), 0);
    int result = -errno, lease[2] = {-1, -1}, fds[2] = {-1, -1};
    pid_t child = -1;
    if (!core) goto done;
    struct spa_hook core_hook, registry_hook;
    static const struct pw_core_events events = { PW_VERSION_CORE_EVENTS, .done = complete, .error = failed };
    static const struct pw_registry_events registry_events = { PW_VERSION_REGISTRY_EVENTS, .global = global };
    pw_core_add_listener(core, &core_hook, &events, c);
    c->registry = pw_core_get_registry(core, PW_VERSION_REGISTRY, 0);
    if (!c->registry) goto done;
    pw_registry_add_listener(c->registry, &registry_hook, &registry_events, c);
    c->security = NULL;
    c->result = 0;
    if ((result = sync_core(c, core)) < 0 || !c->security) {
        if (result >= 0) result = -ENOTSUP;
        goto done;
    }
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, lease) < 0) { result = -errno; goto done; }
    const char *paths[] = { sink, source };
    const char *engines[] = { "org.locachy.screencast", "org.locachy.screencast-provider" };
    for (unsigned i = 0; i < 2; i++) {
        fds[i] = base_unix_listen(paths[i], SOCK_STREAM, i == 0 ? 0666 : 0600);
        if (fds[i] < 0) { result = -errno; goto done; }
        const struct spa_dict_item props[] = {
            { PW_KEY_SEC_ENGINE, engines[i] }, { PW_KEY_SEC_APP_ID, app },
            { PW_KEY_SEC_INSTANCE_ID, instance }, { PW_KEY_ACCESS, "restricted" },
        };
        const struct spa_dict properties = SPA_DICT_INIT_ARRAY(props);
        if ((result = pw_security_context_create(c->security, fds[i], lease[1], &properties)) < 0) goto done;
    }
    if ((result = sync_core(c, core)) < 0) goto done;
    close(lease[1]); lease[1] = -1;
    if (setenv("PIPEWIRE_REMOTE", source, 1) < 0) { result = -errno; goto done; }
    child = base_child_start_pid(&(struct base_child_spec){ .argv = backend,
        .flags = BASE_CHILD_CLOSE_FDS,
        .sandbox = &(struct base_child_sandbox){ .flags = BASE_SANDBOX_PDEATHSIG | BASE_SANDBOX_NNP } });
    unsetenv("PIPEWIRE_REMOTE");
    if (child < 0) { result = -errno; goto done; }
    for (;;) {
        int running = pw_main_loop_run(c->loop);
        if (c->ended || c->result < 0) break;
        if (running < 0) { c->result = running; break; }
        if (waitpid(child, NULL, WNOHANG) == child) {
            child = -1;
            c->result = -ECHILD;
            break;
        }
    }
    result = c->result;
done:
    if (child > 0) { kill(child, SIGKILL); while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {} }
    for (unsigned i = 0; i < 2; i++) { base_close(fds[i]); base_close(lease[i]); }
    if (fds[0] >= 0) unlink(sink);
    if (fds[1] >= 0) unlink(source);
    pw_context_destroy(ctx);
    return result;
}

int main(int argc, char **argv)
{
    if (argc < 8 || !base_valid_app_name(argv[5], 0)) {
        fputs("usage: screencast-session WATCH-DIR MANAGER CONSUMER PRODUCER APP INSTANCE BACKEND [ARGS...]\n", stderr);
        return 2;
    }
    int fd = base_inotify_open(&(struct base_watch_spec){ argv[1], IN_CREATE | IN_MOVED_TO | IN_DELETE | IN_MOVED_FROM }, 1, NULL);
    if (fd < 0) { perror("screencast-session: watch the audio server"); return 1; }
    unsetenv("PIPEWIRE_REMOTE");
    pw_init(NULL, NULL);
    struct cast c = { .loop = pw_main_loop_new(NULL) };
    if (!c.loop) return 1;
    struct pw_loop *loop = pw_main_loop_get_loop(c.loop);
    struct spa_source *watch = pw_loop_add_io(loop, fd, 0, true, changed, &c);
    if (!watch || !pw_loop_add_signal(loop, SIGTERM, shutdown_cast, &c) ||
        !pw_loop_add_signal(loop, SIGINT, shutdown_cast, &c) || !pw_loop_add_signal(loop, SIGCHLD, reaped, &c)) return 1;
    while (!c.ended) {
        base_inotify_drain(fd, 0, NULL, NULL);
        int result = serve(&c, argv[2], argv[3], argv[4], argv[5], argv[6], argv + 7);
        if (c.ended) break;
        if (result != -EPIPE && result != -EHOSTDOWN && result != -ECONNREFUSED && result != -ECONNRESET &&
            result != -ENOENT && !(result == -ECHILD && access(argv[2], F_OK) < 0)) {
            fprintf(stderr, "screencast-session: backend or listener ended: %s\n", strerror(-result));
            break;
        }
        /* Subscribe before connecting; any replacement that raced with the
         * disconnect is already queued. Do not retry on a clock. */
        pw_loop_update_io(loop, watch, SPA_IO_IN);
        pw_main_loop_run(c.loop);
        pw_loop_update_io(loop, watch, 0);
    }
    pw_main_loop_destroy(c.loop);
    pw_deinit();
    return c.ended ? 0 : 1;
}
