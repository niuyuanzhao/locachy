/* X11 regression probe for gamescope's configure_request live-geometry patch:
 * 1. Create a 1280x800 STEAM_GAME=769 window on a 1920x1200 gamescope output,
 *    map it, and immediately send an in-flight ConfigureRequest(CWX=0, CWY=0).
 *    Assert the settled ConfigureNotify geometry is 1920x1200 (never overwritten
 *    by a stale synthetic ConfigureNotify(1280, 800)).
 * 2. Once settled at 1920x1200, send a no-op ConfigureRequest(0, 0, 1920, 1200)
 *    and assert a synthetic ConfigureNotify(0, 0, 1920, 1200) arrives (ICCCM 4.1.5). */
#define _GNU_SOURCE
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int drain_configure(Display *dpy, Window win, int quiet_ms, int max_ms,
                           int *last_w, int *last_h, int *saw_real_full,
                           int *stale_synth_after_full, int *saw_synth_full)
{
    int xfd = ConnectionNumber(dpy);
    int64_t start = now_ms(), last_ev = start;
    int count = 0;

    while (now_ms() - start < max_ms) {
        while (XPending(dpy) > 0) {
            XEvent ev;
            XNextEvent(dpy, &ev);
            if (ev.type != ConfigureNotify || ev.xconfigure.window != win) continue;
            count++;
            last_ev = now_ms();
            *last_w = ev.xconfigure.width;
            *last_h = ev.xconfigure.height;
            if (!ev.xconfigure.send_event && ev.xconfigure.width == 1920 && ev.xconfigure.height == 1200)
                *saw_real_full = 1;
            if (ev.xconfigure.send_event && ev.xconfigure.width == 1920 && ev.xconfigure.height == 1200)
                *saw_synth_full = 1;
            if (ev.xconfigure.send_event && *saw_real_full &&
                (ev.xconfigure.width != 1920 || ev.xconfigure.height != 1200)) {
                fprintf(stderr, "stale synthetic ConfigureNotify after 1920x1200: pos=%d,%d size=%dx%d\n",
                        ev.xconfigure.x, ev.xconfigure.y, ev.xconfigure.width, ev.xconfigure.height);
                *stale_synth_after_full = 1;
            }
        }
        int64_t since = now_ms() - last_ev;
        if (count > 0 && since >= quiet_ms) break;
        int wait_ms = (int)(quiet_ms - since);
        if (wait_ms < 10) wait_ms = 10;
        if (wait_ms > 100) wait_ms = 100;
        struct pollfd pfd = { .fd = xfd, .events = POLLIN };
        poll(&pfd, 1, wait_ms);
    }
    return count;
}

int main(void)
{
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "FAIL: cannot open DISPLAY=%s\n", getenv("DISPLAY") ? getenv("DISPLAY") : "(unset)");
        return 1;
    }
    int scr = DefaultScreen(dpy);
    Window root = RootWindow(dpy, scr);
    int rw = DisplayWidth(dpy, scr), rh = DisplayHeight(dpy, scr);
    printf("Root geometry: %dx%d\n", rw, rh);
    if (rw != 1920 || rh != 1200) {
        fprintf(stderr, "FAIL: expected 1920x1200 root window, got %dx%d\n", rw, rh);
        XCloseDisplay(dpy);
        return 1;
    }

    Atom steam_game = XInternAtom(dpy, "STEAM_GAME", False);
    unsigned long app_id = 769;

    /* Map 1280x800 windows, then set STEAM_GAME=769 (triggering gamescope's
     * asynchronous XResizeWindow to 1920x1200) while sending rapid no-op
     * ConfigureRequests (XMoveWindow(0, 0)) in flight. Stock gamescope 3.17.3
     * emits a stale synthetic ConfigureNotify(1280, 800) after the real
     * ConfigureNotify(1920, 1200); the live-geometry patch must never do so. */
    Window keep_win = None;
    for (int iter = 0; iter < 30; iter++) {
        Window w = XCreateSimpleWindow(dpy, root, 0, 0, 1280, 800, 0, 0, 0);
        XSelectInput(dpy, w, StructureNotifyMask);
        XMapWindow(dpy, w);
        XSync(dpy, False);
        usleep(5000);
        XChangeProperty(dpy, w, steam_game, XA_CARDINAL, 32, PropModeReplace,
                        (unsigned char *)&app_id, 1);
        XFlush(dpy);
        for (int k = 0; k < 20; k++) {
            usleep(100);
            XMoveWindow(dpy, w, 0, 0);
            XFlush(dpy);
        }

        int last_w = 1280, last_h = 800, saw_real_full = 0, stale_synth = 0, saw_synth_full = 0;
        drain_configure(dpy, w, 150, 1500, &last_w, &last_h, &saw_real_full, &stale_synth, &saw_synth_full);
        if (stale_synth) {
            fprintf(stderr, "FAIL[iter %d]: stale synthetic ConfigureNotify arrived after 1920x1200\n", iter);
            XCloseDisplay(dpy);
            return 1;
        }
        if (last_w != 1920 || last_h != 1200) {
            fprintf(stderr, "FAIL[iter %d]: settled at %dx%d instead of 1920x1200\n", iter, last_w, last_h);
            XCloseDisplay(dpy);
            return 1;
        }
        if (iter == 29) {
            keep_win = w;
        } else {
            XDestroyWindow(dpy, w);
            XSync(dpy, False);
        }
    }
    puts("PASS gamescope in-flight ConfigureRequest keeps live 1920x1200 geometry (30/30)");

    /* ICCCM 4.1.5: a genuine no-op ConfigureRequest on a settled 1920x1200 window
     * must still receive a synthetic ConfigureNotify(0, 0, 1920, 1200). */
    XWindowChanges ch;
    memset(&ch, 0, sizeof ch);
    ch.x = 0;
    ch.y = 0;
    ch.width = 1920;
    ch.height = 1200;
    XConfigureWindow(dpy, keep_win, CWX | CWY | CWWidth | CWHeight, &ch);
    XFlush(dpy);

    int last_w = 0, last_h = 0, saw_real_full = 0, stale_synth = 0, saw_synth_full = 0;
    drain_configure(dpy, keep_win, 400, 1500, &last_w, &last_h, &saw_real_full, &stale_synth, &saw_synth_full);
    if (!saw_synth_full || last_w != 1920 || last_h != 1200) {
        fprintf(stderr, "FAIL: no-op ConfigureRequest did not produce synthetic ConfigureNotify(1920x1200) (saw_synth=%d final=%dx%d)\n",
                saw_synth_full, last_w, last_h);
        XCloseDisplay(dpy);
        return 1;
    }
    puts("PASS gamescope no-op ConfigureRequest still emits synthetic ConfigureNotify(1920x1200)");

    XDestroyWindow(dpy, keep_win);
    XCloseDisplay(dpy);
    return 0;
}
