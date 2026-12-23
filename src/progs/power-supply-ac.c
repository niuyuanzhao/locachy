/*
 * power-supply-ac: the system AC rule of base/power-supply.c for scripts
 * (link/locachy-firmware's flash guard), so no script keeps its own copy.
 *
 * Prints "online", "offline" or "unknown". Exit 0 only when a system power
 * input is verified online, 1 offline, 2 unknown, 3 when the power_supply
 * class cannot be read. LOCACHY_POWER_SUPPLY_DIR overrides the class
 * directory (tests).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "power-supply.h"

int main(void)
{
    struct power_supply_snapshot s;
    if (power_supply_snapshot(NULL, 0, &s, NULL, NULL) != 0) {
        fprintf(stderr, "power-supply-ac: cannot read %s: %s\n", power_supply_root(), strerror(errno));
        puts("unknown");
        return 3;
    }
    if (s.ac.system == POWER_AC_ONLINE) {
        puts("online");
        return 0;
    }
    puts(s.ac.system == POWER_AC_OFFLINE ? "offline" : "unknown");
    return s.ac.system == POWER_AC_OFFLINE ? 1 : 2;
}
