/* The initramfs's module loading (init.c prepare_boot_storage: modload's
 * coldplug), run over an image root that locachy-boot's own module packing
 * made from this machine's real kernel (test-root-boot-unit.py builds it and
 * judges the result): every device under SYSFS/devices with a modalias gets
 * the packed modules its alias asks for, with what they need, as the
 * initramfs's process 1 loads them; modprobe.d (packed into the image root)
 * is honoured. finit_module is a double that only records which module file
 * it was given: nothing is loaded into the running kernel.
 *   test-init-initramfs IMAGE_ROOT SYSFS
 * prints "loaded NAME" for each module, in load order. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static char recorded[512][64];
static int nrecorded;

static long record_finit(int fd, const char *opts, int flags)
{
    char link[64], path[PATH_MAX];
    (void)opts;
    (void)flags;
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    ssize_t n = readlink(link, path, sizeof path - 1);
    if (n <= 0) {
        errno = EBADF;
        return -1;
    }
    path[n] = '\0';
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (nrecorded < (int)(sizeof recorded / sizeof recorded[0])) {
        snprintf(recorded[nrecorded], sizeof recorded[0], "%.*s", (int)strcspn(base, "."), base);
        for (char *p = recorded[nrecorded]; *p; p++) {
            if (*p == '-') *p = '_';
        }
        nrecorded++;
    }
    return 0;
}

#define MODLOAD_FINIT_MODULE(fd, opts, flags) record_finit((fd), (opts), (flags))
#include "../base/modload.c"
#undef MODLOAD_FINIT_MODULE

void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

double uptime(void)
{
    return 0;
}

int main(int argc, char **argv)
{
    static char cmdline[PATH_MAX], devices[PATH_MAX];
    if (argc != 3) {
        fprintf(stderr, "usage: test-init-initramfs IMAGE_ROOT SYSFS\n");
        return 2;
    }
    snprintf(cmdline, sizeof cmdline, "%s/cmdline", argv[2]);
    snprintf(devices, sizeof devices, "%s/devices", argv[2]);
    modload_cmdline_path = cmdline;
    modload_sysfs_devices = devices;
    modload_quiet_ms = 0;
    if (modules_start(argv[1]) != 0) {
        puts("FAIL the image root has no module index modload can read");
        return 1;
    }
    for (int i = 0; i < nrecorded; i++) {
        printf("loaded %s\n", recorded[i]);
    }
    modload_reset_for_test();
    return 0;
}
