/* Output ordering must be independent of DRM and Wayland discovery order. */
#include <assert.h>
#include <stdio.h>
#include "../base/monitor-layout.c"

static int permutations;

static void permute(struct monitor_rect *r, int first, int n)
{
    if (first == n) {
        struct monitor_rect copy[5];
        memcpy(copy, r, (size_t)n * sizeof *r);
        size_t a = monitor_layout(copy, (size_t)n);
        assert(strcmp(copy[a].name, "eDP-1") == 0);
        for (int i = 0; i < n; i++) {
            if (strcmp(copy[i].name, "eDP-1") == 0) assert(copy[i].x == 400 && copy[i].y == 300);
            if (strcmp(copy[i].name, "DP-1") == 0) assert(copy[i].x == 1424 && copy[i].y == 300);
            if (strcmp(copy[i].name, "DP-2") == 0) assert(copy[i].x == 2155 && copy[i].y == 300);
            if (strcmp(copy[i].name, "HDMI-A-1") == 0) assert(copy[i].x == 0 && copy[i].y == 300);
            if (strcmp(copy[i].name, "VGA-1") == 0) assert(copy[i].x == 400 && copy[i].y == 0);
        }
        permutations++;
        return;
    }
    for (int i = first; i < n; i++) {
        struct monitor_rect tmp = r[first]; r[first] = r[i]; r[i] = tmp;
        permute(r, first + 1, n);
        tmp = r[first]; r[first] = r[i]; r[i] = tmp;
    }
}

int main(void)
{
    assert(monitor_layout(NULL, 0) == 0);
    struct monitor_rect r[] = {
        { .name = "eDP-1", .width = 1024, .height = 576, .place = MONITOR_ORIGIN },
        { .name = "DP-1", .width = 731, .height = 411, .place = MONITOR_RIGHT },
        { .name = "DP-2", .width = 1280, .height = 720, .place = MONITOR_RIGHT },
        { .name = "HDMI-A-1", .width = 400, .height = 600, .place = MONITOR_LEFT },
        { .name = "VGA-1", .width = 800, .height = 300, .place = MONITOR_ABOVE },
    };
    permute(r, 0, 5);
    struct monitor_rect missing[] = {
        { .name = "B", .width = 100, .height = 200, .place = MONITOR_LEFT },
        { .name = "A", .width = 300, .height = 400, .place = MONITOR_RIGHT },
    };
    assert(monitor_layout(missing, 2) == 1);
    assert(missing[0].x == 0 && missing[1].x == 100);
    missing[0].place = missing[1].place = MONITOR_ORIGIN;
    assert(monitor_layout(missing, 2) == 1);
    assert(missing[0].x == 300 && missing[1].x == 0);
    missing[0].place = MONITOR_BELOW;
    monitor_layout(missing, 2);
    assert(missing[0].x == 0 && missing[0].y == 400);
    struct monitor_rect free_xy[] = {
        { .name = "eDP-1", .width = 1280, .height = 720, .place = MONITOR_ORIGIN,
          .has_position = 1, .x = 120, .y = 240 },
        { .name = "DP-1", .width = 1920, .height = 1080, .place = MONITOR_RIGHT,
          .has_position = 1, .x = -1800, .y = -80 },
        { .name = "HDMI-A-1", .width = 800, .height = 600, .place = MONITOR_BELOW },
    };
    assert(monitor_layout(free_xy, 3) == 0);
    assert(free_xy[0].x == 120 && free_xy[0].y == 240 && free_xy[1].x == -1800 && free_xy[1].y == -80);
    assert(free_xy[2].x == 120 && free_xy[2].y == 960);
    monitor_layout(free_xy, 3);
    assert(free_xy[0].x == 120 && free_xy[1].x == -1800 && free_xy[2].y == 960);
    puts("PASS explicit positive/negative XY survive layout and legacy outputs remain relative to origin");
    int w, h;
    monitor_logical_size(1200, 1920, 1.5, 3, &w, &h); assert(w == 1280 && h == 800);
    monitor_logical_size(1200, 1920, 1.5, 1, &w, &h); assert(w == 1280 && h == 800);
    monitor_logical_size(1200, 1920, 1.5, 2, &w, &h); assert(w == 800 && h == 1280);
    monitor_logical_size(1366, 768, 0, 0, &w, &h); assert(w == 1366 && h == 768);
    monitor_logical_size(1920, 1080, 1.25, 1, &w, &h); assert(w == 864 && h == 1536);
    monitor_logical_size(1366, 768, 1.5, 0, &w, &h); assert(w == 910 && h == 512);
    puts("PASS logical sizes swap sides at 90 and 270 and truncate like the compositor");
    /* Corners of a portrait panel turned 270 (its right edge up): the native
     * top-right corner is the picture's top-left. */
    static const double corner[4][2] = { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 1, 1 } };
    static const double want[4][4][2] = {
        { { 0, 0 }, { 1, 0 }, { 0, 1 }, { 1, 1 } },
        { { 1, 0 }, { 1, 1 }, { 0, 0 }, { 0, 1 } },
        { { 1, 1 }, { 0, 1 }, { 1, 0 }, { 0, 0 } },
        { { 0, 1 }, { 0, 0 }, { 1, 1 }, { 1, 0 } },
    };
    for (int t = 0; t < 4; t++) {
        for (int i = 0; i < 4; i++) {
            double x = corner[i][0], y = corner[i][1];
            monitor_transform_point(t, &x, &y);
            assert(x == want[t][i][0] && y == want[t][i][1]);
        }
        double x = 0.25, y = 0.625;
        monitor_transform_point(t, &x, &y);
        monitor_transform_point((4 - t) & 3, &x, &y);
        assert(x == 0.25 && y == 0.625);
    }
    puts("PASS input points turn with the picture for each transform and the opposite turn undoes it");
    /* Whole pixels turn as their centres do; the inverse takes the picture's
     * pixel back to the buffer's (a 5x3 buffer: a 3x5 picture at 90/270). */
    for (int t = 0; t < 4; t++) {
        int bw = 5, bh = 3, pw = t & 1 ? bh : bw, ph = t & 1 ? bw : bh;
        for (int by = 0; by < bh; by++) for (int bx = 0; bx < bw; bx++) {
            int px = bx, py = by;
            monitor_transform_pixel(t, 0, bw, bh, &px, &py);
            double u = (bx + 0.5) / bw, v = (by + 0.5) / bh;
            monitor_transform_point(t, &u, &v);
            assert(px == (int)(u * pw) && py == (int)(v * ph));
            monitor_transform_pixel(t, 1, pw, ph, &px, &py);
            assert(px == bx && py == by);
        }
    }
    puts("PASS whole pixels turn as their centres do and the inverse turn finds the buffer pixel");
    printf("monitor layout: %d discovery permutations, empty, fallback, duplicate origin and below passed.\n", permutations);
    return 0;
}
