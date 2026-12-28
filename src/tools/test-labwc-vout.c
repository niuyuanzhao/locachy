/* A view of the shared display for test-labwc.sh, opened as the extended
 * display's sender opens one:
 *   test-labwc-vout [--hold] NAME only|extend WIDTH HEIGHT MILLIHERTZ [SECONDS]
 * It asks labwc-control for the output, gives it that mode ("mode ok"), and
 * counts for SECONDS the frames a surface that always changes gets there:
 * "rate HZ ok", or "high" (half a percent above what was asked) or "low" (two
 * below). It holds the output until it is killed; a line "WIDTH HEIGHT
 * MILLIHERTZ" of standard input is another mode, answered by one more "mode
 * ok". With --hold it asks process 1 for the display first (base_display_hold)
 * and gives it a view's screen of each size; it prints what process 1 says
 * ("ready", "front host", "locked", ...), "picture WIDTH HEIGHT PIXELS" for
 * each other picture there, with how many are not black, and "pointer" for each
 * motion of the pointer on the output.
 *   test-labwc-vout --panel LOG
 * is a program on the screen that process 1 starts it on. Under the name of the
 * program for links it stands for that one. It draws the last key and whether
 * the keyboard is here, and writes to LOG "pid N", "shown" when it is given its
 * screen, "keys here" or "keys there", "key C" and "pointer". Enter goes where
 * home is; Ctrl+Q ends it. */
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "base.h"
#include "internal.h"
#include "session.h"
#include "view-screen.h"
#include "wl-client.h"
#include "wl-output.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "wlr-output-management-unstable-v1-client-protocol.h"

static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct zwlr_layer_shell_v1 *shell;
static struct wl_heads heads;
static struct wl_output_watch outputs[8];
static size_t noutputs;
static int applied;
static struct wl_surface *surface;
static struct wl_buffer *buffer;
static double first, last;
static int frames;

static struct wl_seat *seat;
static struct wl_pointer *pointer;

static int fail(const char *what)
{
    printf("FAIL test-labwc-vout: %s\n", what);
    return 1;
}

static double seconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y)
{ (void)data; (void)p; (void)serial; (void)s; (void)x; (void)y; }
static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s)
{ (void)data; (void)p; (void)serial; (void)s; }
static void pointer_motion(void *data, struct wl_pointer *p, uint32_t ms, wl_fixed_t x, wl_fixed_t y)
{ (void)data; (void)p; (void)ms; (void)x; (void)y; puts("pointer"); }
static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t ms, uint32_t button, uint32_t state)
{ (void)data; (void)p; (void)serial; (void)ms; (void)button; (void)state; }
static void pointer_axis(void *data, struct wl_pointer *p, uint32_t ms, uint32_t axis, wl_fixed_t value)
{ (void)data; (void)p; (void)ms; (void)axis; (void)value; }

/* There is a pointer only while the desktop has a mouse. */
static void seat_can(void *data, struct wl_seat *s, uint32_t can)
{
    static const struct wl_pointer_listener listener = { .enter = pointer_enter, .leave = pointer_leave,
        .motion = pointer_motion, .button = pointer_button, .axis = pointer_axis };
    (void)data;
    if (!(can & WL_SEAT_CAPABILITY_POINTER)) {
        if (pointer) wl_pointer_destroy(pointer);
        pointer = NULL;
    } else if (!pointer) {
        pointer = wl_seat_get_pointer(s);
        wl_pointer_add_listener(pointer, &listener, NULL);
    }
}

static void global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t version)
{
    static const struct wl_seat_listener seat_listener = { .capabilities = seat_can };
    (void)data;
    if (wl_bind_once(r, name, iface, version, &wl_seat_interface, 1, &seat, &seat_listener, NULL)) return;
    if (wl_bind_once(r, name, iface, version, &wl_compositor_interface, 4, &compositor, NULL, NULL) ||
        wl_bind_once(r, name, iface, version, &wl_shm_interface, 1, &shm, NULL, NULL) ||
        wl_bind_once(r, name, iface, version, &zwlr_layer_shell_v1_interface, 1, &shell, NULL, NULL) ||
        wl_heads_bind(&heads, r, name, iface, version)) return;
    if (!strcmp(iface, wl_output_interface.name) && noutputs < sizeof outputs / sizeof *outputs &&
        wl_output_watch(&outputs[noutputs], r, name, version) == 0) noutputs++;
}

static void global_remove(void *data, struct wl_registry *r, uint32_t name) { (void)data; (void)r; (void)name; }

static void succeeded(void *data, struct zwlr_output_configuration_v1 *c) { (void)data; (void)c; applied = 1; }
static void failed(void *data, struct zwlr_output_configuration_v1 *c) { (void)data; (void)c; applied = -1; }
/* The outputs changed meanwhile: again, with the serial of now. */
static void cancelled(void *data, struct zwlr_output_configuration_v1 *c) { (void)data; (void)c; applied = 2; }

static struct wl_head *head_find(const char *name)
{
    struct wl_head *h = heads.first;
    while (h && strcmp(h->name, name)) h = h->next;
    return h;
}

static int mode_set(struct wl_display *display, const char *name, int w, int h, int mhz)
{
    static const struct zwlr_output_configuration_v1_listener listener = { succeeded, failed, cancelled };
    for (int tries = 0; tries < 10; tries++) {
        /* Between a change of the heads and its "done" there is no serial for them. */
        while (heads.changed) if (wl_display_dispatch(display) < 0) return -1;
        struct wl_head *view = head_find(name);
        if (!view) return -1;
        struct zwlr_output_configuration_v1 *c = zwlr_output_manager_v1_create_configuration(heads.manager, heads.serial);
        zwlr_output_configuration_v1_add_listener(c, &listener, NULL);
        for (struct wl_head *hd = heads.first; hd; hd = hd->next) {
            if (!hd->enabled) { zwlr_output_configuration_v1_disable_head(c, hd->head); continue; }
            struct zwlr_output_configuration_head_v1 *ch = zwlr_output_configuration_v1_enable_head(c, hd->head);
            if (hd == view) zwlr_output_configuration_head_v1_set_custom_mode(ch, w, h, mhz);
        }
        applied = 0;
        zwlr_output_configuration_v1_apply(c);
        while (!applied && wl_display_roundtrip(display) >= 0) {}
        zwlr_output_configuration_v1_destroy(c);
        if (applied != 2) return applied == 1 ? 0 : -1;
        wl_display_roundtrip(display);
    }
    return -1;
}

static void draw(void);

static void shown(void *data, struct wl_callback *cb, uint32_t ms)
{
    (void)data; (void)ms;
    wl_callback_destroy(cb);
    last = seconds();
    if (frames++ == 0) first = last;
    draw();
}

static void draw(void)
{
    static const struct wl_callback_listener listener = { shown };
    wl_callback_add_listener(wl_surface_frame(surface), &listener, NULL);
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage(surface, 0, 0, 64, 64);
    wl_surface_commit(surface);
}

static void configure(void *data, struct zwlr_layer_surface_v1 *layer, uint32_t serial, uint32_t w, uint32_t h)
{
    static int drawing;
    (void)data; (void)w; (void)h;
    zwlr_layer_surface_v1_ack_configure(layer, serial);
    if (!drawing) draw();
    drawing = 1;
}

static void closed(void *data, struct zwlr_layer_surface_v1 *layer) { (void)data; (void)layer; exit(fail("the output closed")); }

/* All of the output, so that the pointer is on it wherever it goes. */
static void cover(void *data, struct zwlr_layer_surface_v1 *layer, uint32_t serial, uint32_t w, uint32_t h)
{
    static uint32_t width, height;
    (void)data;
    zwlr_layer_surface_v1_ack_configure(layer, serial);
    if (w != width || h != height) {
        if (buffer) wl_buffer_destroy(buffer);
        buffer = wl_shm_alloc_buffer(shm, (int)(width = w), (int)(height = h), WL_SHM_FORMAT_XRGB8888, "test-labwc-vout", 0, NULL);
    }
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage(surface, 0, 0, (int)w, (int)h);
    wl_surface_commit(surface);
}

static struct { struct view_screen_header *head; uint32_t w, h; size_t size; int event; uint64_t hash; } screen = { .event = -1 };

static int screen_offer(int process1, int w, int h)
{
    const struct view_screen_header head = { .magic = VIEW_SCREEN_MAGIC, .width = (uint32_t)w, .height = (uint32_t)h, .stride = (uint32_t)w * 4 };
    if (screen.head) munmap(screen.head, screen.size);
    base_close(screen.event);
    screen.w = head.width;
    screen.h = head.height;
    screen.size = VIEW_SCREEN_PIXELS + (size_t)head.stride * head.height;
    screen.event = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    int memfd = base_memfd_sealed("test-view", screen.size, NULL);
    if (memfd < 0 || pwrite(memfd, &head, sizeof head, 0) != (ssize_t)sizeof head) return -1;
    void *map = mmap(NULL, screen.size, PROT_READ, MAP_SHARED, memfd, 0);
    screen.head = map == MAP_FAILED ? NULL : map;
    char line[48];
    int len = snprintf(line, sizeof line, "view-screen %d %d 1000", w, h);
    int rc = screen.head ? base_packet_send(process1, line, (size_t)len, (int[]){ memfd, screen.event }, 2, 0) : -1;
    close(memfd);
    return rc;
}

/* A picture drawn on meanwhile is left: its event is still to come. */
static void screen_look(void)
{
    uint64_t events, hash = 14695981039346656037ULL;
    uint32_t seq, lit = 0;
    if (read(screen.event, &events, sizeof events) < 0 || !view_screen_copy_begin(screen.head, &seq)) return;
    const uint32_t *px = (const uint32_t *)((const char *)screen.head + VIEW_SCREEN_PIXELS);
    hash = base_fnv1a(hash, px, screen.size - VIEW_SCREEN_PIXELS);
    for (size_t i = 0; i < (size_t)screen.w * screen.h; i++) lit += (px[i] & 0xFFFFFF) != 0;
    if (!view_screen_copy_end(screen.head, seq) || hash == screen.hash) return;
    screen.hash = hash;
    printf("picture %u %u %u\n", screen.w, screen.h, lit);
}

/* Until it is killed: what process 1 and the pointer say, the pictures, and other modes. */
static int watch(struct wl_display *display, struct wl_output *output, const char *name, int process1)
{
    int modes = STDIN_FILENO;
    static const struct zwlr_layer_surface_v1_listener listener = { cover, closed };
    surface = wl_compositor_create_surface(compositor);
    struct zwlr_layer_surface_v1 *layer = zwlr_layer_shell_v1_get_layer_surface(shell, surface, output,
        ZWLR_LAYER_SHELL_V1_LAYER_TOP, "test-labwc-vout");
    zwlr_layer_surface_v1_set_anchor(layer, ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                            ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(layer, -1);
    zwlr_layer_surface_v1_add_listener(layer, &listener, NULL);
    wl_surface_commit(surface);
    for (;;) {
        struct pollfd p[4] = { { process1, POLLIN, 0 }, { .fd = -1 }, { modes, POLLIN, 0 }, { screen.event, POLLIN, 0 } };
        int prepared;
        while ((prepared = wl_poll_prepare(display, &p[1])) > 0 && wl_display_dispatch_pending(display) >= 0) {}
        if (prepared) return fail("the compositor went");
        int ready = poll(p, 4, -1);
        if (wl_poll_finish(display, p[1].revents, ready) < 0 || wl_display_dispatch_pending(display) < 0)
            return fail("the compositor went");
        char line[128];
        ssize_t n = p[0].revents ? recv(process1, line, sizeof line - 1, MSG_DONTWAIT) : -1;
        if (p[0].revents && n <= 0) return fail("process 1 ended the hold");
        if (n > 0) printf("%.*s\n", (int)n, line);
        if (p[3].revents) screen_look();
        if (!p[2].revents) continue;
        int w, h, mhz;
        n = read(modes, line, sizeof line - 1);
        line[n > 0 ? n : 0] = '\0';
        if (n <= 0) modes = -1;
        else if (sscanf(line, "%d %d %d", &w, &h, &mhz) != 3 || mode_set(display, name, w, h, mhz) < 0 ||
                 screen_offer(process1, w, h) < 0) return fail("the mode was refused");
        else puts("mode ok");
    }
}

static int panel(const char *path)
{
    enum { BG = 0x101820, FG = 0xD0D0D0 };
    int had = -1, typed = '-';
    FILE *out = fopen(path, "a");
    if (!out) return fail(path);
    setvbuf(out, NULL, _IOLBF, 0);
    fprintf(out, "pid %d\n", (int)getpid());
    screen_direct_only();
    if (!screen_open(BASE_FONT)) return 1;
    keys_open();
    (void)base_session_hold(BASE_HOLD_BACKGROUND);
    for (;;) {
        int key = key_poll_timeout(-1, 200), fd, here = keys_fds(&fd, 1) > 0;
        if (key == K_SHOWN) fprintf(out, "shown\n");
        else if (key == '\n') control_send_fields(control_fd(), (const char *const[]){ "home", NULL });
        else if (key == K_POINTER) fprintf(out, "pointer\n");
        else if (key_action(key, keys_modifiers()) == ACT_QUIT) return 0;
        else if (key > ' ' && key < 127) fprintf(out, "key %c\n", typed = key);
        else if (here == had) continue;
        if (here != had) fprintf(out, "keys %s\n", (had = here) ? "here" : "there");
        char text[64];
        snprintf(text, sizeof text, "last key %c, keys %s", typed, here ? "here" : "there");
        screen_fill(0, 0, screen_cols(), screen_rows(), BG);
        screen_text(2, 4, text, FG, BG);
        screen_flush();
    }
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "--panel")) return panel(argv[2]);
    int process1 = -1, holding = argc > 1 && !strcmp(argv[1], "--hold");
    argc -= holding;
    argv += holding;
    if (argc < 6) return fail("usage: [--hold] NAME only|extend WIDTH HEIGHT MILLIHERTZ [SECONDS], or --panel LOG");
    const char *name = argv[1];
    int mhz = atoi(argv[5]);
    double wanted = argc > 6 ? atof(argv[6]) : 0;
    setvbuf(stdout, NULL, _IOLBF, 0);

    char path[108], text[160];
    if (holding) {
        if ((process1 = base_display_hold(NULL)) < 0) return fail("process 1 gives no hold");
        struct pollfd starting = { process1, POLLIN, 0 };
        ssize_t said = poll(&starting, 1, 60000) > 0 ? recv(process1, text, sizeof text - 1, MSG_DONTWAIT) : 0;
        text[said > 0 ? said : 0] = '\0';
        puts(text);
        if (strcmp(text, "ready")) return fail("the display does not run");
    }
    const struct base_deadline deadline = { CLOCK_MONOTONIC, base_monotonic_ms() + 5000 };
    int hold = base_runtime_socket("locachy-control.sock", path, sizeof path) < 0 ? -1 :
               base_unix_connect(path, SOCK_SEQPACKET, &deadline);
    int len = snprintf(text, sizeof text, "virtual-add %s %s", name, argv[2]);
    ssize_t n = hold < 0 ? -1 : base_packet_exchange(hold, text, (size_t)len, -1, text, sizeof text - 1, NULL, &deadline, 0);
    text[n > 0 ? n : 0] = '\0';
    if (strncmp(text, "ok ", 3)) return fail(n > 0 ? text : "no answer from labwc-control");

    struct wl_display *display = wl_display_connect(NULL);
    if (!display) return fail("no compositor");
    static const struct wl_registry_listener listener = { global, global_remove };
    wl_registry_add_listener(wl_display_get_registry(display), &listener, NULL);
    for (int i = 0; i < 3; i++) if (wl_display_roundtrip(display) < 0) return fail("the compositor went");
    struct wl_output *output = NULL;
    for (size_t i = 0; i < noutputs; i++) if (!strcmp(outputs[i].snapshot.name, name)) output = outputs[i].snapshot.output;
    if (!output || !heads.manager || !compositor || !shm || !shell) return fail("the output or an interface is missing");
    if (mode_set(display, name, atoi(argv[3]), atoi(argv[4]), mhz) < 0) return fail("the mode was refused");
    puts("mode ok");
    if (wanted > 0) {
        static const struct zwlr_layer_surface_v1_listener layer_listener = { configure, closed };
        buffer = wl_shm_alloc_buffer(shm, 64, 64, WL_SHM_FORMAT_XRGB8888, "test-labwc-vout", 0, NULL);
        surface = wl_compositor_create_surface(compositor);
        if (!buffer || !surface) return fail("no surface");
        struct zwlr_layer_surface_v1 *layer = zwlr_layer_shell_v1_get_layer_surface(shell, surface, output,
            ZWLR_LAYER_SHELL_V1_LAYER_TOP, "test-labwc-vout");
        zwlr_layer_surface_v1_set_size(layer, 64, 64);
        zwlr_layer_surface_v1_add_listener(layer, &layer_listener, NULL);
        wl_surface_commit(surface);
        while (last - first < wanted) if (wl_display_dispatch(display) < 0) return fail("the compositor went");
        double rate = (frames - 1) / (last - first), asked = mhz / 1e3;
        /* A clock of whole milliseconds is one percent off at 90 Hz, four at 60; a lost frame is not the clock's. */
        printf("rate %.3f %s\n", rate, rate > asked * 1.005 ? "high" : rate < asked * 0.98 ? "low" : "ok");
    }
    if (process1 >= 0 && screen_offer(process1, atoi(argv[3]), atoi(argv[4])) < 0) return fail("no screen for process 1");
    if (process1 >= 0) return watch(display, output, name, process1);
    int w, h;
    while (scanf("%d %d %d", &w, &h, &mhz) == 3) {
        if (mode_set(display, name, w, h, mhz) < 0) return fail("the mode was refused");
        puts("mode ok");
    }
    for (;;) pause();
}
