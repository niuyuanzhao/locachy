/* Monotonic boot clock (base.h uptime). Kept in its own archive member so
 * callers that only need timestamps do not pull say() into unit test doubles. */
#include <errno.h>
#include <limits.h>
#include <time.h>

#include "base.h"
#include "file-io.h"

static int64_t clock_ns(clockid_t clock)
{
    struct timespec t;
    if (clock_gettime(clock, &t) < 0) return -1;
    if (t.tv_sec < 0 || (uint64_t)t.tv_sec > (uint64_t)(INT64_MAX - t.tv_nsec) / 1000000000) {
        errno = EOVERFLOW;
        return -1;
    }
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

int64_t base_monotonic_ms(void)
{
    int64_t ns = clock_ns(CLOCK_MONOTONIC);
    return ns < 0 ? -1 : ns / 1000000;
}

double base_monotonic(void)
{
    int64_t ns = clock_ns(CLOCK_MONOTONIC);
    return ns < 0 ? -1.0 : (double)ns / 1e9;
}

int base_deadline_left_ms(const struct base_deadline *d)
{
    if (!d) return -1;
    int64_t ns = clock_ns(d->clock);
    if (ns < 0) return -1;
    int64_t now = ns / 1000000;
    if (d->at_ms <= now) return 0;
    int64_t left = d->at_ms - now;
    return left > INT_MAX ? INT_MAX : (int)left;
}

uint64_t base_fnv1a(uint64_t state, const void *buf, size_t n)
{
    const unsigned char *p = buf;
    while (n--) state = (state ^ *p++) * UINT64_C(1099511628211);
    return state;
}

__attribute__((weak)) double uptime(void)
{
    struct timespec t;

    clock_gettime(CLOCK_BOOTTIME, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
