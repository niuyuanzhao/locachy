/* Process 1's resume of a frozen container (init/apps.c): resume, open and
 * show all go on through locachy-app resume, the one resume there is (it also
 * stops the memory going out to swap and continues a VM it paused over QMP);
 * apps.c never thaws a container's cgroup itself, on a real cgroup2 or not.
 * The cgroup is a fixture under FX (a compile-time path), the tool a double
 * that records its arguments and leaves the cgroup as it is, so a write by
 * apps.c itself would show. Then a session with a compositor of its own as one
 * window of the shared display (BASE_NATIVE_SEAT).
 *   cc ... -I init -DFX='"/new/dir"' test-init-apps.c && ./a.out */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef FX
#error "FX: a new fixture directory (string)"
#endif
#define APP_CONF FX "/conf"
#define APP_RUN FX "/run"
#define APP_TOOL FX "/locachy-app"
#define APP_CGROUP_ROOT FX "/cgroup"
#define APP_DISPLAY FX "/display"
#define APP_DISPLAY_READY FX "/display-ready"
#define APP_CLIPBOARD FX "/no-clipboard"
#define APP_PROC FX "/proc"
#define APP_NATIVE_DIR FX "/bin"
#define APP_WAYLAND_RUNTIME FX
#define APP_WINDOW_CONTROL FX "/no-window-control.sock"
#define base_native_find test_base_native_find
#include "../init/apps.c"
#undef base_native_find

#include <stdarg.h>
#include <time.h>

const struct base_native_program *test_base_native_find(const char *program)
{
    static const struct base_native_program session = {
        .program = "session", .title = "Session", .binary = FX "/bin/session", .argument = "--window", .single = 1,
        .flags = BASE_NATIVE_DIRECT_ONLY | BASE_NATIVE_SEAT, .window_id = "fixture.app",
    };
    return program && !strcmp(program, session.program) ? &session : NULL;
}

static int failed;

void say(const char *fmt, ...)
{
    (void)fmt;
}

int init_session_caps(int desired) { (void)desired; return -1; }
void init_session_caps_release(void) {}

static void put(const char *path, const char *text)
{
    FILE *f = fopen(path, "w");
    if (!f || fputs(text, f) < 0 || fclose(f) != 0) {
        fprintf(stderr, "cannot write %s\n", path);
        exit(2);
    }
}

static const char *text_of(const char *path)
{
    static char text[512];
    text[0] = '\0';
    FILE *f = fopen(path, "r");
    if (f) {
        size_t n = fread(text, 1, sizeof text - 1, f);
        text[n] = '\0';
        fclose(f);
    }
    return text;
}

static void check(int ok, const char *what)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    failed |= !ok;
}

static void frozen_again(const char *name)
{
    char path[256];
    snprintf(path, sizeof path, APP_CGROUP_ROOT "/app_%s/cgroup.freeze", name);
    put(path, "1\n");
    snprintf(path, sizeof path, APP_CGROUP_ROOT "/app_%s/cgroup.events", name);
    put(path, "populated 1\nfrozen 1\n");
    unlink(FX "/tool.argv");
}

/* Every job apps.c started has ended and been told of (as process 1 reaps). */
static void reap_jobs(void)
{
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, 0)) > 0) {
        apps_reap(pid, status);
    }
    apps_tick();
}

int main(void)
{
    char why[256];
    if (mkdir(FX, 0700) != 0) {
        perror(FX);
        return 2;
    }
    mkdir(APP_CONF, 0755);
    mkdir(APP_RUN, 0700);
    mkdir(APP_CGROUP_ROOT, 0755);
    mkdir(APP_CGROUP_ROOT "/app_c1", 0755);
    put(APP_CONF "/c1.conf", "package=\"fixture\"\n");
    put(APP_CGROUP_ROOT "/app_c1/cgroup.procs", "");
    put(APP_DISPLAY, "");
    put(APP_DISPLAY_READY, "");
    put(APP_TOOL, "#!/bin/sh\nprintf '%s\\n' \"$@\" >>" FX "/tool.argv\n");
    chmod(APP_TOOL, 0755);
    apps_display_ready();
    apps_init();

    frozen_again("c1");
    int r = apps_request("resume", "c1", NULL, why, sizeof why);
    reap_jobs();
    check(r == 0 && strcmp(text_of(FX "/tool.argv"), "resume\nc1\n") == 0 &&
          strcmp(text_of(APP_CGROUP_ROOT "/app_c1/cgroup.freeze"), "1\n") == 0,
          "resume of a frozen container: locachy-app resume, apps.c writes no cgroup.freeze");

    frozen_again("c1");
    r = apps_request("open", "c1", NULL, why, sizeof why);
    reap_jobs();
    check(r == 0 && strcmp(text_of(FX "/tool.argv"), "resume\nc1\n") == 0 &&
          strcmp(text_of(APP_CGROUP_ROOT "/app_c1/cgroup.freeze"), "1\n") == 0,
          "open of a frozen container: locachy-app resume (a paused VM continues), then its window raised");

    frozen_again("c1");
    r = apps_request("show", "c1", NULL, why, sizeof why);
    reap_jobs();
    check(strcmp(text_of(FX "/tool.argv"), "resume\nc1\n") == 0 &&
          strcmp(text_of(APP_CGROUP_ROOT "/app_c1/cgroup.freeze"), "1\n") == 0,
          "show of a frozen container: locachy-app resume, apps.c writes no cgroup.freeze");

    put(APP_CGROUP_ROOT "/app_c1/cgroup.events", "populated 1\n");
    char list[2048];
    apps_list(list, sizeof list);
    check(apps_display_state() == APPS_DISPLAY_ACTIVE && apps_seat_suspend(APPS_SEAT_SUSPEND) == 1 &&
          strstr(list, "c1\tfailed\t") && strstr(list, "cgroup state is unknown"),
          "unknown freezer state does not look closed, frozen, or safe for exclusive seat handoff");

    frozen_again("c1");
    put(APP_TOOL, "#!/bin/sh\nprintf '%s\\n' \"$@\" >>" FX "/tool.argv\n"
                  "echo 'locachy-app: c1: QMP cont failed while resuming'\nexit 1\n");
    r = apps_request("resume", "c1", NULL, why, sizeof why);
    reap_jobs();
    apps_list(list, sizeof list);
    check(r == 0 && strstr(list, "c1\tfailed\t") && strstr(list, "QMP cont failed while resuming"),
          "a resume locachy-app refuses: the container failed, with locachy-app's reason for home");

    /* seat_stop="1": stopped cleanly before an exclusive seat (even if manually
     * frozen), while normal apps stay untouched during pre-stop (suspend == 2),
     * freeze during exclusive seat (suspend == 1), and resume on return (0)
     * without relaunching the stopped seat_stop app. */
    mkdir(APP_CGROUP_ROOT "/app_cstop", 0755);
    put(APP_CONF "/cstop.conf", "host=\"1\"\npackage=\"fixture\"\nseat_stop=\"1\"\n");
    put(APP_CGROUP_ROOT "/app_cstop/cgroup.procs", "");
    put(APP_CGROUP_ROOT "/app_cstop/cgroup.events", "populated 1\nfrozen 0\n");
    put(APP_CGROUP_ROOT "/app_c1/cgroup.events", "populated 1\nfrozen 0\n");
    put(APP_TOOL, "#!/bin/sh\nprintf '%s\\n' \"$@\" >>" FX "/tool.argv\n"
                  "if [ \"$1\" = stop ]; then printf 'populated 0\\nfrozen 0\\n' >" APP_CGROUP_ROOT "/app_$2/cgroup.events; fi\n"
                  "if [ \"$1\" = freeze ]; then printf 'populated 1\\nfrozen 1\\n' >" APP_CGROUP_ROOT "/app_$2/cgroup.events; fi\n"
                  "if [ \"$1\" = resume ]; then printf 'populated 1\\nfrozen 0\\n' >" APP_CGROUP_ROOT "/app_$2/cgroup.events; fi\n");
    chmod(APP_TOOL, 0755);
    unlink(FX "/tool.argv");
    conf_dirty = 1;
    r = apps_seat_suspend(APPS_SEAT_PRESTOP);
    reap_jobs();
    check(r == 1 && strcmp(text_of(FX "/tool.argv"), "stop\ncstop\n") == 0,
          "seat_stop pre-seat pass stops running seat_stop app without touching normal apps");
    check(apps_seat_suspend(APPS_SEAT_PRESTOP) == 0, "seat_stop pre-seat pass completes once cgroup empties");

    unlink(FX "/tool.argv");
    r = apps_seat_suspend(APPS_SEAT_SUSPEND);
    reap_jobs();
    check(r == 1 && strcmp(text_of(FX "/tool.argv"), "freeze\nc1\n") == 0,
          "exclusive seat freezes normal running apps without touching stopped seat_stop app");
    check(apps_seat_suspend(APPS_SEAT_SUSPEND) == 0, "exclusive seat suspend settles once normal app freezes");

    unlink(FX "/tool.argv");
    r = apps_seat_suspend(APPS_SEAT_RESUME);
    reap_jobs();
    check(r == 1 && strcmp(text_of(FX "/tool.argv"), "resume\nc1\n") == 0,
          "returning to shared display resumes normal app and does not restart seat_stop app");

    /* Manually frozen seat_stop="1" app is still stopped (never left holding locks). */
    frozen_again("cstop");
    r = apps_seat_suspend(APPS_SEAT_PRESTOP);
    reap_jobs();
    check(r == 1 && strcmp(text_of(FX "/tool.argv"), "stop\ncstop\n") == 0,
          "manually frozen seat_stop app is stopped before an exclusive seat");
    check(apps_seat_suspend(APPS_SEAT_PRESTOP) == 0, "manually frozen seat_stop app settles once stopped");

    /* A session's window: it runs from its start, as its program knows nothing
     * of a window's readiness (it even closes that descriptor). */
    mkdir(FX "/bin", 0755);
    put(FX "/bin/session", "#!/bin/sh\necho \"$@\" >" FX "/session.argv\nexec sleep 60 3>&- 4<&-\n");
    chmod(FX "/bin/session", 0755);
    mkdir(APP_CGROUP_ROOT "/app_window-session-1", 0755);
    put(APP_CGROUP_ROOT "/app_window-session-1/cgroup.procs", "");
    put(APP_CGROUP_ROOT "/app_window-session-1/cgroup.events", "populated 0\nfrozen 0\n");
    r = apps_window_open("session", "", why, sizeof why);
    struct app *w = app_slot("window-session-1", NULL, 0);
    check(r == 0 && w && w->launcher.pid > 0 && apps_window_runs(BASE_NATIVE_SEAT), "a session's window is started in a cgroup of its own");
    if (!w || w->launcher.pid <= 0) return 1;
    put(APP_CGROUP_ROOT "/app_window-session-1/cgroup.events", "populated 1\nfrozen 0\n");
    struct pollfd closed = { .fd = w->ready_fd, .events = POLLIN };
    poll(&closed, 1, 10000);
    apps_tick();
    check(w->phase == APP_IDLE && !w->error[0] && w->ready_fd < 0 && !apps_busy() && !strcmp(text_of(FX "/session.argv"), "--window\n"),
          "it is not ended for want of a first window's report");
    r = apps_request("open", "cstop", NULL, why, sizeof why);
    check(r < 0 && strstr(why, "cannot run beside") != NULL, "a seat_stop app does not start beside it, and says why");
    if (sizeof APP_WINDOW_CONTROL <= 108) {
        int control = base_unix_listen(APP_WINDOW_CONTROL, SOCK_SEQPACKET, 0600);
        r = apps_window_open("session", "", why, sizeof why);
        int asked = control >= 0 ? accept(control, NULL, NULL) : -1;
        char request[64] = "";
        check(r == 0 && asked >= 0 && recv(asked, request, sizeof request - 1, 0) > 0 && !strcmp(request, "raise fixture.app"),
              "opened again it is raised by its window's own app id");
        base_close(asked);
        base_close(control);
        apps_tick();
    }
    pid_t session = w->launcher.pid;
    int status = 0;
    kill(session, SIGTERM);
    check(waitpid(session, &status, 0) == session && apps_reap(session, status) == 1 && !apps_window_runs(BASE_NATIVE_SEAT),
          "it has ended with its program");

    printf("%s\n", failed ? "FAILED" : "ALL PASSED");
    return failed;
}
