/* Cgroup v2 control, with one directory identity throughout each operation. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <linux/magic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statfs.h>
#include <unistd.h>

#include "base.h"
#include "daemon-helpers.h"
#include "file-io.h"
#include "internal.h"

static int read_events(int fd, struct cgroup_events *out)
{
    *out = (struct cgroup_events){ -1, -1 };
    if (lseek(fd, 0, SEEK_SET) < 0) return -1;
    char buf[1024];
    /* Kernfs returns this small file from one read; don't rearm POLLPRI
     * through a second read after taking the snapshot. */
    ssize_t n;
    do { n = read(fd, buf, sizeof buf); } while (n < 0 && errno == EINTR);
    if (n < 0) return -1;
    if ((size_t)n == sizeof buf) { errno = EOVERFLOW; return -1; }
    for (size_t i = 0; i < (size_t)n;) {
        char *line = buf + i, *end = memchr(line, '\n', (size_t)n - i);
        size_t length = end ? (size_t)(end - line) : (size_t)n - i;
        i += length + 1;
        if (length < 2 || (line[length - 1] != '0' && line[length - 1] != '1')) continue;
        int value = line[length - 1] - '0';
        if (length == sizeof "populated 0" - 1 && !memcmp(line, "populated ", sizeof "populated " - 1))
            out->populated = value;
        if (length == sizeof "frozen 0" - 1 && !memcmp(line, "frozen ", sizeof "frozen " - 1))
            out->frozen = value;
    }
    return 0;
}

int cgroup_events_at(int dirfd, const char *path, struct cgroup_events *out)
{
    if (!out) { errno = EINVAL; return -1; }
    *out = (struct cgroup_events){ -1, -1 };
    int fd = openat(dirfd, path ? path : "cgroup.events", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return -1;
    int result = read_events(fd, out);
    base_close(fd);
    return result;
}

int cgroup_app_state(const char *root, const char *name)
{
    if (!root || !*root || !base_valid_app_name(name, 1)) { errno = EINVAL; return -1; }
    char path[PATH_MAX];
    int n = snprintf(path, sizeof path, "%s/app_%s/cgroup.events", root, name);
    if (n < 0 || (size_t)n >= sizeof path) { errno = ENAMETOOLONG; return -1; }
    struct cgroup_events s;
    if (cgroup_events_at(AT_FDCWD, path, &s) < 0) return -1;
    if (s.populated == 0) return 0;
    if (s.populated < 0 || s.frozen < 0) { errno = EPROTO; return -1; }
    return 1 + s.frozen;
}

int cgroup_populated(const char *events_path)
{
    struct cgroup_events s;
    return events_path && cgroup_events_at(AT_FDCWD, events_path, &s) == 0 && s.populated == 1;
}

int cgroup_frozen(const char *events_path)
{
    struct cgroup_events s;
    return events_path && cgroup_events_at(AT_FDCWD, events_path, &s) == 0 && s.frozen == 1;
}

int cgroup_procs_each(int dirfd, const char *path, int (*visit)(pid_t, void *), void *arg)
{
    if (!visit) { errno = EINVAL; return -1; }
    int fd = openat(dirfd, path ? path : "cgroup.procs", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return -1;
    FILE *f = fdopen(fd, "r");
    if (!f) { base_close(fd); return -1; }
    int result = 0;
    for (char line[32]; !result && fgets(line, sizeof line, f);) {
        char *end;
        errno = 0;
        long pid = strtol(line, &end, 10);
        if (errno || pid <= 0 || pid > INT_MAX || (*end != '\n' && (*end || !feof(f)))) {
            errno = EPROTO;
            result = -1;
        } else result = visit((pid_t)pid, arg);
    }
    if (!result && ferror(f)) result = -1;
    int saved = errno;
    if (fclose(f) < 0 && !result) return -1;
    errno = saved;
    return result;
}

int cgroup_write(int dirfd, const char *path, const char *value)
{
    return base_write_file(dirfd, path, value);
}

int cgroup_wait_event(int dirfd, const char *key, int want, int timeout_ms)
{
    int frozen = key && !strcmp(key, "frozen");
    if ((!frozen && (!key || strcmp(key, "populated"))) || (want != 0 && want != 1) || timeout_ms < 0 || dirfd < 0) {
        errno = EINVAL;
        return -1;
    }
    struct pollfd event = { .fd = openat(dirfd, "cgroup.events", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK),
                            .events = POLLPRI };
    if (event.fd < 0) return -1;
    double end = uptime() + (double)timeout_ms / 1000.0;
    struct statfs fs;
    int kernfs = fstatfs(event.fd, &fs) == 0 && (unsigned long)fs.f_type == CGROUP2_SUPER_MAGIC;
    int rc = -1;
    for (;;) {
        struct cgroup_events s;
        if (read_events(event.fd, &s) < 0) break;
        if ((frozen ? s.frozen : s.populated) == want) { rc = 0; break; }
        double left = end - uptime();
        if (left <= 0.0) { errno = ETIMEDOUT; break; }
        /* Kernfs poll observes changes on this exact open file. Also recheck
         * periodically for ordinary file fixtures that cannot signal POLLPRI. */
        int ms = (int)(left * 1000.0) + 1;
        if (ms > timeout_ms) ms = timeout_ms;
        if (!kernfs && ms > 20) ms = 20;
        if (poll(&event, 1, ms) < 0 && errno != EINTR) break;
        if (event.revents & (POLLHUP | POLLNVAL)) { errno = ENODEV; break; }
    }
    base_close(event.fd);
    return rc;
}

int cgroup_set_frozen(int dirfd, int want, int timeout_ms)
{
    if ((want != 0 && want != 1) || timeout_ms < 0) { errno = EINVAL; return -1; }
    struct statfs fs;
    if (fstatfs(dirfd, &fs) < 0 || cgroup_write(dirfd, "cgroup.freeze", want ? "1" : "0") < 0) return -1;
    /* Ordinary fixture files do not report kernel transitions. */
    return (unsigned long)fs.f_type == CGROUP2_SUPER_MAGIC ? cgroup_wait_event(dirfd, "frozen", want, timeout_ms) : 0;
}

int cgroup_kill_wait(int dirfd, int timeout_ms)
{
    if (timeout_ms < 0 || dirfd < 0) { errno = EINVAL; return -1; }
    if (cgroup_write(dirfd, "cgroup.kill", "1") < 0) return -1;
    return cgroup_wait_event(dirfd, "populated", 0, timeout_ms);
}
