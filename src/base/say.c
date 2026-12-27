/*
 * The log. Every line goes into the kernel's log through /dev/kmsg, so lines
 * from process 1, the programs and the kernel come out whole and in order on
 * the console (the serial port in QEMU) and stay readable later (dmesg). The
 * kernel takes printk.devkmsg=on, or it would drop lines past a burst of ten.
 * Before /dev is mounted, or if writing there fails, lines go to stderr.
 */
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include "base.h"
#include "tty-backend.h"

static int kmsg = -1;

void base_kmsg_redirect(void)
{
    struct stat st;
    if (fstat(STDERR_FILENO, &st) < 0 || !S_ISCHR(st.st_mode) || st.st_rdev != makedev(1, 3)) return;
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)dup2(fd, STDERR_FILENO);
        close(fd);
    }
}

void say(const char *fmt, ...)
{
    char line[512] = "<6>"; /* KERN_INFO */
    va_list ap;

    va_start(ap, fmt);
    int n = vsnprintf(line + 3, sizeof line - 4, fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    n += 3;
    if (n > (int)sizeof line - 2) {
        n = (int)sizeof line - 2;
    }
    line[n++] = '\n';
    if (kmsg < 0) {
        kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    }
    if (kmsg >= 0 && write(kmsg, line, (size_t)n) == n) {
        return;
    }
    /* While the terminal backend draws on a TTY, stderr on that TTY would corrupt the screen. */
    if (tty_backend_active && tty_backend_active() && isatty(2)) {
        return;
    }
    write(2, line + 3, (size_t)n - 3);
}
