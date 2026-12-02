/*
 * gpu-route: the hybrid display route of base/screen.c on the running system
 * (screen_hybrid_route_from on /sys/class/drm and /dev/dri), for the tools
 * that must agree with the screen about which GPU drives the internal panel
 * (locachy-gpu-graphics refuses to turn off the discrete GPU without it).
 * Reads sysfs and the device nodes' metadata only: no DRM device is opened,
 * no connector probed, no GPU woken.
 *
 *   gpu-route    prints "panel\tNODE\noffload\tNODE\n" when there is a route
 *
 * Exit status: 0 a route (the connected internal panel on one GPU, the other
 * GPU fixed beside it under the same host bridge); 1 no route; 2 usage.
 */
#include <stdio.h>
#include "base.h"

int main(int argc, char **argv)
{
    (void)argv;
    if (argc != 1) {
        fputs("usage: gpu-route\n", stderr);
        return 2;
    }
    struct screen_hybrid_route route;
    if (!screen_hybrid_route_from("/sys/class/drm", "/dev/dri", &route)) return 1;
    printf("panel\t%s\noffload\t%s\n", route.panel_card, route.offload_card);
    return 0;
}
