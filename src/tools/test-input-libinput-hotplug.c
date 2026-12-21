/* libinput path-device lifecycle doubles, not virtual or physical devices.
 * Exercise rejected-before-udev retry, duplicate leases and incremental
 * remove/reconnect through the real pointer.c libinput adapter. Link libinput
 * for the event accessors (unused here); no libinput device is opened. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define CONFIG_LIBINPUT
/* Stand-ins take test_ names so liblocachy.a keeps its own symbols. */
#define control_fd test_control_fd
#define control_send_fields test_control_send_fields
#define rc_read test_rc_read
#define screen_pixels test_screen_pixels
#define screen_cell_at test_screen_cell_at
#define screen_cursor_move test_screen_cursor_move
#define screen_cursor_visible test_screen_cursor_visible
#define screen_scale test_screen_scale
#define screen_is_extended test_screen_is_extended
#define screen_output_get test_screen_output_get
#define screen_desk_count test_screen_desk_count
#define screen_desk_project test_screen_desk_project
#define screen_hover test_screen_hover
#define screen_output_cell_at test_screen_output_cell_at
#define screen_window_top test_screen_window_top
#include "../base/pointer.c"
#include <assert.h>

static const struct libinput_interface *callbacks;
static int ready, adds, removes, closes, input_fd = -1, refs;
static struct libinput *context = (struct libinput *)(uintptr_t)1;
static struct libinput_device *device = (struct libinput_device *)(uintptr_t)2;

struct libinput *libinput_path_create_context(const struct libinput_interface *i, void *data)
{ (void)data; callbacks = i; return context; }
int libinput_get_fd(struct libinput *c) { assert(c == context); return -1; }
int libinput_dispatch(struct libinput *c) { assert(c == context); return 0; }
struct libinput_event *libinput_get_event(struct libinput *c) { assert(c == context); return NULL; }
struct libinput_device *libinput_path_add_device(struct libinput *c, const char *path)
{
    assert(c == context && input_fd < 0);
    adds++;
    input_fd = callbacks->open_restricted(path, O_RDONLY, NULL);
    assert(input_fd >= 0);
    if (!ready) {
        callbacks->close_restricted(input_fd, NULL); closes++;
        input_fd = -1;
        return NULL;
    }
    refs = 1; /* context's reference */
    return device;
}
struct libinput_device *libinput_device_ref(struct libinput_device *d)
{ assert(d == device); refs++; return d; }
struct libinput_device *libinput_device_unref(struct libinput_device *d)
{ assert(d == device && refs > 0); refs--; return refs ? d : NULL; }
/* A pointer device, no touch screen: its removal resets no touch state. */
int libinput_device_has_capability(struct libinput_device *d, enum libinput_device_capability c)
{ assert(d == device && refs > 0); (void)c; return 0; }
void libinput_path_remove_device(struct libinput_device *d)
{
    assert(d == device && input_fd >= 0);
    removes++;
    callbacks->close_restricted(input_fd, NULL); closes++;
    input_fd = -1;
    refs--; /* context's reference */
}
struct libinput *libinput_unref(struct libinput *c)
{
    assert(c == context);
    if (input_fd >= 0) {
        callbacks->close_restricted(input_fd, NULL); closes++;
        input_fd = -1;
        refs--;
    }
    assert(!refs);
    return NULL;
}
void screen_pixels(int *w, int *h) { *w = 1000; *h = 800; }
void screen_cell_at(int x, int y, int *col, int *row) { *col = x / 10; *row = y / 20; }
void screen_cursor_move(int x, int y) { (void)x; (void)y; }
void screen_cursor_visible(int on) { (void)on; }
double screen_scale(void) { return 1; }
int screen_is_extended(void) { return 0; }
int screen_output_get(int index, struct screen_output *out)
{
    if (index) return -1;
    *out = (struct screen_output){ .width = 1000, .height = 800, .pixel_width = 1000, .pixel_height = 800, .scale = 1.0 };
    return 0;
}
int screen_desk_count(void) { return 0; }
int screen_desk_project(int to_desk, int x, int y, int *ox, int *oy)
{ (void)to_desk; (void)x; (void)y; (void)ox; (void)oy; return -1; }
void screen_hover(int output) { (void)output; }
int screen_output_cell_at(int output, int lx, int ly, int *col, int *row) { (void)output; screen_cell_at(lx, ly, col, row); return 0; }
int screen_window_top(void) { return 0; }
int rc_read(void (*fn)(const char *, const char *, void *), void *arg)
{ (void)fn; (void)arg; return 0; }
int control_fd(void) { return -1; }
int control_send_fields(int fd, const char *const *fields) { (void)fd; (void)fields; abort(); }

int main(void)
{
    const char *path = "/dev/input/event5";
    int pair[2];
    assert(pipe2(pair, O_NONBLOCK | O_CLOEXEC) == 0);
    int original = dup(pair[0]);
    assert(pointer_take(original, path) < 0 && ndevices == 1 && adds == 1 && closes == 1);
    assert(devices[0].fd == original && fcntl(original, F_GETFD) >= 0);
    ready = 1; /* the processed udev event follows the raw kernel event */
    pointer_retry();
    assert(ndevices == 1 && devices[0].input == device && adds == 2 && refs == 2);
    assert(fcntl(original, F_GETFD) >= 0 && input_fd != original);
    pointer_retry();
    assert(adds == 2); /* already accepted devices are never reopened */
    assert(pointer_take(dup(pair[0]), path) == 0 && ndevices == 1 && adds == 2);
    pointer_remove(path);
    assert(!ndevices && removes == 1 && closes == 2 && !refs);
    assert(fcntl(original, F_GETFD) < 0 && errno == EBADF);
    pointer_remove(path); /* late duplicate removal is harmless */
    for (int i = 0; i < 12; i++) {
        assert(pointer_take(dup(pair[0]), path) == 0 && ndevices == 1);
        pointer_remove(path);
        assert(!ndevices && !refs && input_fd < 0);
    }
    assert(pointer_take(dup(pair[0]), path) == 0);
    int replacement[2];
    assert(pipe2(replacement, O_NONBLOCK | O_CLOEXEC) == 0);
    int before = removes;
    assert(pointer_take(dup(replacement[0]), path) == 0);
    assert(ndevices == 1 && removes == before + 1 && input_same(devices[0].fd, replacement[0]));
    pointer_release();
    assert(!ndevices && !li && !refs && input_fd < 0 && epoll_fd < 0 && timer_fd < 0);
    close(replacement[0]); close(replacement[1]);
    close(pair[0]); close(pair[1]);
    puts("PASS rejected pre-udev leases retry without stale descriptors or duplicate accepted devices");
    puts("PASS incremental libinput removal/reconnect and final release balance device refs and fd copies");
    puts("ALL PASSED");
    return 0;
}
