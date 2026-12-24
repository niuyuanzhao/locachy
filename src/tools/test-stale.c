/*
 * The stale scan (base/stale.c) on a fixture /proc tree, the maps line parser
 * and the kernel check. Usage:
 *   test-stale FIXTURES
 * FIXTURES: a directory for this run (made if missing) on a file system whose
 * files are not kept in memory only (the scan leaves those out). Each case
 * prints PASS, FAIL or SKIP; the last line sums up. Exit 1 on a failure, 77
 * when a case could not run here.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/magic.h>
#include <linux/openat2.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "file-io.h"
#include "stale.h"

#ifndef SYS_openat2
#define SYS_openat2 437
#endif

static int failures, skips;
static char top[PATH_MAX / 2];
static pid_t base_pid;

#define CHECK(c) do { if (!(c)) { printf("FAIL: %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static void verdict(int before, const char *what)
{
    printf("%s %s\n", failures == before ? "PASS" : "FAIL", what);
}

static void skip(const char *what, const char *why)
{
    printf("SKIP %s: %s\n", what, why);
    skips++;
}

static void die(const char *what)
{
    printf("FAIL fixture %s: %s\n", what, strerror(errno));
    exit(1);
}

/* TOP/REL, in one of a few rotating buffers. */
static const char *at(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static const char *at(const char *fmt, ...)
{
    static char bufs[16][PATH_MAX];
    static unsigned next;
    char rel[PATH_MAX / 2];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(rel, sizeof rel, fmt, ap);
    va_end(ap);
    char *out = bufs[next++ % 16];
    if (n < 0 || (size_t)n >= sizeof rel || snprintf(out, PATH_MAX, "%s/%s", top, rel) >= PATH_MAX) {
        errno = ENAMETOOLONG;
        die(fmt);
    }
    return out;
}

static void parent_dir(const char *path)
{
    char dir[PATH_MAX];
    if (base_path_parent(path, dir, sizeof dir) < 0 || base_mkdir_p(dir, 0755) < 0) die(path);
}

static void put_bytes(const char *path, const void *data, size_t len)
{
    parent_dir(path);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0 || base_write_all(fd, data, len, 0) < 0 || close(fd) < 0) die(path);
}

static void put(const char *path, const char *text)
{
    put_bytes(path, text, strlen(text));
}

static void link_to(const char *target, const char *path)
{
    parent_dir(path);
    if (symlink(target, path) < 0) die(path);
}

/* A fixture process PROC/PID (base_pid + k); NULL leaves a part out. */
static pid_t process(int k, const char *root, const char *exe, const char *cgroup, const char *maps)
{
    pid_t pid = base_pid + k;
    if (base_mkdir_p(at("proc/%d", (int)pid), 0755) < 0) die("proc");
    if (root) link_to(root, at("proc/%d/root", (int)pid));
    if (exe) link_to(exe, at("proc/%d/exe", (int)pid));
    if (cgroup) put(at("proc/%d/cgroup", (int)pid), cgroup);
    if (maps) put(at("proc/%d/maps", (int)pid), maps);
    return pid;
}

static void map_file(pid_t pid, const char *range, const char *target)
{
    link_to(target, at("proc/%d/map_files/%s", (int)pid, range));
}

/* argv as /proc/PID/cmdline has it: each argument and its NUL. */
static size_t args(char *out, size_t size, ...)
{
    va_list ap;
    size_t n = 0;
    va_start(ap, size);
    for (const char *a; (a = va_arg(ap, const char *)) != NULL;) {
        size_t len = strlen(a) + 1;
        if (n + len > size) { errno = ENAMETOOLONG; die("cmdline"); }
        memcpy(out + n, a, len);
        n += len;
    }
    va_end(ap);
    return n;
}

struct hit { pid_t pid; char cgroup[256], path[PATH_MAX]; };
static struct hit hits[32];
static int nhits;

static int collect(void *ctx, pid_t pid, const char *cgroup, const char *path)
{
    (void)ctx;
    if (nhits < 32) {
        hits[nhits].pid = pid;
        snprintf(hits[nhits].cgroup, sizeof hits[nhits].cgroup, "%s", cgroup);
        snprintf(hits[nhits].path, sizeof hits[nhits].path, "%s", path);
    }
    nhits++;
    return 0;
}

static int stop(void *ctx, pid_t pid, const char *cgroup, const char *path)
{
    (void)pid; (void)cgroup; (void)path;
    ++*(int *)ctx;
    return 1;
}

static const struct hit *hit_of(pid_t pid)
{
    for (int i = 0; i < nhits && i < 32; i++)
        if (hits[i].pid == pid) return &hits[i];
    return NULL;
}

static void expect(pid_t pid, const char *cgroup, const char *path, const char *what)
{
    int before = failures;
    const struct hit *h = hit_of(pid);
    CHECK(h != NULL);
    if (h) {
        CHECK(!strcmp(h->cgroup, cgroup));
        CHECK(!strcmp(h->path, path));
        if (strcmp(h->path, path)) printf("    reported %s, expected %s\n", h->path, path);
    }
    verdict(before, what);
}

static void expect_none(pid_t pid, const char *what)
{
    int before = failures;
    const struct hit *h = hit_of(pid);
    CHECK(h == NULL);
    if (h) printf("    reported %s\n", h->path);
    verdict(before, what);
}

static int in_memory(const char *path)
{
    struct statfs fs;
    if (statfs(path, &fs) < 0) return -1;
    unsigned long t = (unsigned long)fs.f_type;
    return t == TMPFS_MAGIC || t == RAMFS_MAGIC || t == HUGETLBFS_MAGIC || t == SECRETMEM_MAGIC;
}

static void parse_cases(void)
{
    int before = failures;
    struct base_map m;
    const char *line = "00400000-00452000 r-xp 00001000 103:02 1234567                    /usr/bin/x y (deleted)\n";
    CHECK(base_maps_parse(line, &m) == 0);
    CHECK(m.start == 0x400000 && m.end == 0x452000 && !strcmp(m.perms, "r-xp"));
    CHECK(m.major == 0x103 && m.minor == 2 && m.inode == 1234567ULL);
    CHECK(m.deleted && m.path_len == strlen("/usr/bin/x y") && !strncmp(m.path, "/usr/bin/x y", m.path_len));
    CHECK(base_maps_parse("7ffd0000-7ffd1000 rw-p 00000000 00:00 0 ", &m) == 0 && m.inode == 0 && m.path_len == 0);
    CHECK(base_maps_parse("7ffd0000-7ffd1000 rw-p 00000000 00:00 0                          [stack]", &m) == 0 &&
          m.path_len == 7 && !m.deleted && !strcmp(m.perms, "rw-p"));
    errno = 0;
    CHECK(base_maps_parse("not a maps line", &m) < 0 && errno == EINVAL);
    CHECK(base_maps_parse("7f00-7f10 r-xp 00000000 08:01", &m) < 0);
    verdict(before, "maps lines parse: range, permissions, device, inode, path, deleted");
}

static void kernel_cases(void)
{
    struct utsname u;
    char installed[256], text[512];
    int before = failures;
    CHECK(uname(&u) == 0);
    snprintf(text, sizeof text, "release=%s\nuki=/efi/EFI/Linux/test.efi\nkexec=0\nkexec_reason=TPM unlock is sealed to PCR 11\n",
             u.release);
    put(at("kernel/same"), text);
    CHECK(stale_kernel(at("kernel/same"), installed, sizeof installed) == 0 && !strcmp(installed, u.release));
    verdict(before, "stale_kernel: the running release is current (0)");

    before = failures;
    put(at("kernel/newer"), "release=0.0.0-stale-test\nrelease=0.0.1-stale-test\nkexec=1\nkexec_reason=\n");
    CHECK(stale_kernel(at("kernel/newer"), installed, sizeof installed) == 1 && !strcmp(installed, "0.0.1-stale-test"));
    verdict(before, "stale_kernel: another release is stale (1), the last release= counts");

    /* The same release: its build decides, where the file tells it. */
    before = failures;
    snprintf(text, sizeof text, "release=%s\nversion=%s\nkexec=1\n", u.release, u.version);
    put(at("kernel/samebuild"), text);
    CHECK(stale_kernel(at("kernel/samebuild"), installed, sizeof installed) == 0 && !strcmp(installed, u.release));
    snprintf(text, sizeof text, "release=%s\nversion=\nkexec=1\n", u.release);
    put(at("kernel/nobuild"), text);
    CHECK(stale_kernel(at("kernel/nobuild"), installed, sizeof installed) == 0 && !strcmp(installed, u.release));
    snprintf(text, sizeof text, "release=%s\nversion=#2 SMP PREEMPT Wed Dec  9 17:02:49 UTC 2026\nkexec=1\n", u.release);
    put(at("kernel/otherbuild"), text);
    size_t len = strlen(u.release);
    CHECK(stale_kernel(at("kernel/otherbuild"), installed, sizeof installed) == 1 && !strncmp(installed, u.release, len) &&
          !strcmp(installed + len, "#2_SMP_PREEMPT_Wed_Dec__9_17:02:49_UTC_2026"));
    CHECK(stale_kernel(at("kernel/otherbuild"), installed, len + 4) == 1 && !strcmp(installed + len, "#2_"));
    verdict(before, "stale_kernel: another build of the running release is stale (1) under a name of its own; an unknown build is not");

    before = failures;
    errno = 0;
    CHECK(stale_kernel(at("kernel/none"), installed, sizeof installed) < 0 && errno == ENOENT && !installed[0]);
    put(at("kernel/norelease"), "uki=/efi/EFI/Linux/test.efi\nrelease=\n");
    errno = 0;
    CHECK(stale_kernel(at("kernel/norelease"), installed, sizeof installed) < 0 && errno == ENODATA);
    errno = 0;
    CHECK(stale_kernel(at("kernel/newer"), installed, 4) < 0 && errno == ERANGE && !installed[0]);
    verdict(before, "stale_kernel: unknown (-1) without the file, without release= or without room");
}

/* Why the scan cases cannot run here, or NULL. */
static const char *scan_blocker(void)
{
    static char why[256];
    struct open_how how = { .flags = O_PATH | O_CLOEXEC, .resolve = RESOLVE_IN_ROOT };
    long fd = syscall(SYS_openat2, AT_FDCWD, ".", &how, sizeof how);
    if (fd < 0) {
        snprintf(why, sizeof why, "openat2 is not available here (%s)", strerror(errno));
        return why;
    }
    close((int)fd);
    if (in_memory(top) != 0) return "the fixture directory is on a memory-only file system";
    return NULL;
}

static void wait_past(time_t sec)
{
    for (;;) {
        struct timespec now, nap = { 0, 50 * 1000 * 1000 };
        clock_gettime(CLOCK_REALTIME, &now);
        if (now.tv_sec > sec || (now.tv_sec == sec && now.tv_nsec >= 100 * 1000 * 1000)) return;
        nanosleep(&nap, NULL);
    }
}

static struct timespec ctime_of(const char *path)
{
    struct stat st;
    if (stat(path, &st) < 0) die(path);
    return st.st_ctim;
}

/* A script's process: an interpreter (host/bin/same) with this command line,
 * started at the given clock tick after boot. */
static pid_t script_process(int k, const char *cmdline, size_t len, unsigned long long ticks, const char *cgroup)
{
    char maps[PATH_MAX + 128], line[256];
    snprintf(maps, sizeof maps, "55d0c0000000-55d0c0001000 r-xp 00000000 08:01 11 %s\n", at("host/bin/same"));
    pid_t pid = process(k, "/", at("host/bin/same"), cgroup, maps);
    map_file(pid, "55d0c0000000-55d0c0001000", at("host/bin/same"));
    /* A name with spaces and parentheses: field 22 counts from the last ')'. */
    snprintf(line, sizeof line, "%d (sh (odd) name) S 1 %d %d 0 -1 4194560 0 0 0 0 0 0 0 0 20 0 1 0 %llu 0 0\n",
             (int)pid, (int)pid, (int)pid, ticks);
    put(at("proc/%d/stat", (int)pid), line);
    put_bytes(at("proc/%d/cmdline", (int)pid), cmdline, len);
    return pid;
}

static void scan_cases(void)
{
    char maps[4 * PATH_MAX], cmd[4 * PATH_MAX], text[1024], host[PATH_MAX];
    size_t n;
    snprintf(host, sizeof host, "%s", at("host"));

    /* Programs and mappings. */
    put(at("host/bin/same"), "program-v1");
    put(at("host/lib/libkeep.so"), "keep");
    put(at("host/lib/libgone-old"), "gone"); /* the deleted file, by another name */
    put(at("host/lib/libnew.so"), "new");
    put(at("host/lib/libnew-old"), "old");
    put(at("host/bin/relinked (deleted)"), "program-v1");
    put(at("host/bin/relinked"), "program-v1");
    put(at("host/bin/changed (deleted)"), "program-v1");
    put(at("host/bin/changed"), "program-v2");
    put(at("host/bin/removed (deleted)"), "program-v1");
    put(at("host/cache/fonts-old"), "cache");
    put(at("host/lib/libdup.so"), "host copy");
    put(at("root/%s/lib/libdup.so", host + 1), "container copy");
    put(at("host/bin/cexe"), "program-v1");
    put(at("root/%s/bin/cexe", host + 1), "program-v2");
    put(at("host/lib/liblink-target.so"), "host target");
    put(at("root/%s/lib/liblink-target.so", host + 1), "container target");
    link_to(at("host/lib/liblink-target.so"), at("root/%s/lib/liblink.so", host + 1));

    snprintf(maps, sizeof maps,
             "55d0c0000000-55d0c0001000 r-xp 00000000 08:01 11 %s\n"
             "7f0000000000-7f0000001000 r-xp 00000000 08:01 12 %s\n"
             "7f0000010000-7f0000011000 r-xp 00000000 08:01 13 %s (deleted)\n"
             "7ffd00000000-7ffd00021000 rw-p 00000000 00:00 0                          [stack]\n",
             at("host/bin/same"), at("host/lib/libkeep.so"), at("host/lib/libgone.so"));
    pid_t deleted = process(1, "/", at("host/bin/same"), "0::/svc-a\n", maps);
    map_file(deleted, "55d0c0000000-55d0c0001000", at("host/bin/same"));
    map_file(deleted, "7f0000000000-7f0000001000", at("host/lib/libkeep.so"));
    map_file(deleted, "7f0000010000-7f0000011000", at("host/lib/libgone-old"));

    snprintf(maps, sizeof maps,
             "00400000-00401000 r-xp 00000000 08:01 21 %s\n"
             "7f0000030000-7f0000031000 r-xp 00000000 08:01 22 %s (deleted)\n",
             at("host/lib/libnew.so"), at("host/lib/libgone.so"));
    pid_t replaced = process(2, "/", at("host/bin/same"), "12:cpu,cpuacct:/old\n0::/app_web/main\n", maps);
    map_file(replaced, "400000-401000", at("host/lib/libnew-old"));
    map_file(replaced, "7f0000030000-7f0000031000", at("host/lib/libgone-old"));

    snprintf(maps, sizeof maps,
             "55d0c0000000-55d0c0001000 r-xp 00000000 08:01 31 %s (deleted)\n"
             "7f0000000000-7f0000001000 r-xp 00000000 08:01 12 %s\n",
             at("host/bin/relinked"), at("host/lib/libkeep.so"));
    pid_t relinked = process(3, "/", at("host/bin/relinked (deleted)"), "0::/p1\n", maps);
    map_file(relinked, "55d0c0000000-55d0c0001000", at("host/bin/relinked (deleted)"));
    map_file(relinked, "7f0000000000-7f0000001000", at("host/lib/libkeep.so"));

    snprintf(maps, sizeof maps, "55d0c0000000-55d0c0001000 r-xp 00000000 08:01 41 %s (deleted)\n", at("host/bin/changed"));
    pid_t changed = process(4, "/", at("host/bin/changed (deleted)"), "0::/p2\n", maps);
    snprintf(maps, sizeof maps, "55d0c0000000-55d0c0001000 r-xp 00000000 08:01 51 %s (deleted)\n", at("host/bin/removed"));
    pid_t removed = process(5, "/", at("host/bin/removed (deleted)"), "0::/p3\n", maps);

    pid_t memory = 0;
    char memfd_link[64];
    int mem = memfd_create("stale-test", MFD_CLOEXEC);
    snprintf(memfd_link, sizeof memfd_link, "/proc/self/fd/%d", mem);
    if (mem < 0 || write(mem, "jit", 3) != 3 || in_memory(memfd_link) != 1) {
        skip("a mapped file on a memory-only file system is not stale", "no memfd on tmpfs here");
    } else {
        snprintf(maps, sizeof maps,
                 "7f0000040000-7f0000041000 r-xs 00000000 00:01 41 %s (deleted)\n"
                 "7f0000050000-7f0000051000 r-xs 00000000 00:01 42 /memfd:jit (deleted)\n",
                 at("host/run/jit-buffer"));
        memory = process(6, "/", at("host/bin/same"), "0::/p4\n", maps);
        map_file(memory, "7f0000040000-7f0000041000", memfd_link);
        map_file(memory, "7f0000050000-7f0000051000", memfd_link);
    }

    snprintf(maps, sizeof maps,
             "7f0000090000-7f0000091000 r--s 00000000 08:01 71 %s (deleted)\n"
             "7f00000a0000-7f00000a1000 r--p 00000000 08:01 72 %s\n",
             at("host/cache/fonts.cache"), at("host/lib/libnew.so"));
    pid_t data = process(7, "/", at("host/bin/same"), "0::/p5\n", maps);
    map_file(data, "7f0000090000-7f0000091000", at("host/cache/fonts-old"));
    map_file(data, "7f00000a0000-7f00000a1000", at("host/lib/libnew-old"));

    snprintf(maps, sizeof maps, "7f0000060000-7f0000061000 r-xp 00000000 08:01 51 %s\n", at("host/lib/libdup.so"));
    pid_t cmap = process(8, at("root"), at("host/bin/same"), "0::/app_box/main\n", maps);
    map_file(cmap, "7f0000060000-7f0000061000", at("root/%s/lib/libdup.so", host + 1));

    snprintf(maps, sizeof maps, "7f0000070000-7f0000071000 r-xp 00000000 08:01 52 %s\n", at("host/lib/liblink.so"));
    pid_t clink = process(9, at("root"), at("host/bin/same"), "0::/app_box/main\n", maps);
    map_file(clink, "7f0000070000-7f0000071000", at("root/%s/lib/liblink-target.so", host + 1));

    snprintf(maps, sizeof maps, "55d0c0000000-55d0c0001000 r-xp 00000000 08:01 61 %s\n", at("host/bin/cexe"));
    pid_t cexe = process(10, at("root"), at("host/bin/cexe"), "0::/app_box/main\n", maps);

    pid_t vanished = process(11, NULL, NULL, NULL, NULL);
    pid_t kthread = process(12, "/", NULL, "0::/\n", "");
    snprintf(maps, sizeof maps, "7f0000080000-7f0000081000 r-xp 00000000 08:01 62 %s (deleted)\n", at("host/lib/libgone.so"));
    pid_t area_gone = process(13, "/", at("host/bin/same"), "0::/p6\n", maps);
    snprintf(maps, sizeof maps, "55d0c0000000-55d0c0001000 r-xp 00000000 08:01 51 %s (deleted)\n", at("host/bin/removed"));
    pid_t ended = process(14, "/", at("host/bin/removed (deleted)"), NULL, maps); /* no cgroup: it ended */
    link_to("/", at("proc/%d/root", (int)getpid()));
    link_to(at("host/bin/removed (deleted)"), at("proc/%d/exe", (int)getpid()));
    put(at("proc/%d/cgroup", (int)getpid()), "0::/\n");
    put(at("proc/%d/maps", (int)getpid()), "");
    link_to("1", at("proc/self"));
    put(at("proc/uptime"), "1.00 1.00\n");

    /* Scripts: old files, then a start time, then files changed after it. */
    put(at("host/scripts/s-same/run.sh"), "#!/bin/sh\n. ./lib.sh\n");
    put(at("host/scripts/s-same/lib.sh"), "x=1\n");
    put(at("host/scripts/s-import/run.py"), "#!/usr/bin/python3\nimport helper\n");
    put(at("host/scripts/s-unrelated/run.py"), "#!/usr/bin/python3\nimport helper\n");
    put(at("host/scripts/s-unrelated/helper.py"), "x = 1\n");
    put(at("host/scripts/s-flags/data.txt"), "not a script\n");
    put(at("host/scripts/s-level2/run.sh"), "#!/bin/sh\n. ./mid.sh\n");
    put(at("host/scripts/s-level2/mid.sh"), ". ./leaf.sh\n");
    put(at("host/scripts/s-binary/run.sh"), "#!/bin/sh\nexec ./tool\n");
    static const char tool[] = "\177ELF\0\0 runs leaf.sh";
    put_bytes(at("host/scripts/s-binary/tool"), tool, sizeof tool);
    put(at("host/scripts/marker"), "");
    time_t start = ctime_of(at("host/scripts/marker")).tv_sec + 1;
    wait_past(start + 1); /* any timestamp granularity down to a second */
    put(at("host/scripts/s-changed/run.sh"), "#!/bin/sh\necho changed\n");
    put(at("host/scripts/s-import/helper.py"), "x = 2\n");
    put(at("host/scripts/s-unrelated/other.py"), "y = 2\n");
    put(at("host/scripts/s-flags/run.py"), "#!/usr/bin/python3 -I\nprint(1)\n");
    put(at("host/scripts/s-level2/leaf.sh"), "y=2\n");
    put(at("host/scripts/s-binary/leaf.sh"), "y=2\n");
    struct timespec newest = ctime_of(at("host/scripts/s-binary/leaf.sh"));
    if (newest.tv_sec < start || (newest.tv_sec == start && newest.tv_nsec == 0)) {
        errno = ERANGE;
        die("change times (the file system's clock did not move past the start)");
    }

    long hz = sysconf(_SC_CLK_TCK);
    long long btime = (long long)start - 10000;
    unsigned long long ticks = 10000ULL * (unsigned long long)hz; /* exactly at start */
    char intr[1024] = "intr";
    for (int i = 0; i < 300; i++) strcat(intr, " 0"); /* longer than the line the scan keeps */
    snprintf(text, sizeof text, "cpu  10 0 10 1000 0 0 0 0 0 0\n%s\nctxt 100\nbtime %lld\nprocesses 50\n", intr, btime);
    put(at("proc/stat"), text);

    n = args(cmd, sizeof cmd, "/bin/sh", at("host/scripts/s-changed/run.sh"), (char *)NULL);
    pid_t s_changed = script_process(20, cmd, n, ticks, "0::/svc-changed\n");
    n = args(cmd, sizeof cmd, "/bin/sh", at("host/scripts/s-same/run.sh"), "start", (char *)NULL);
    pid_t s_same = script_process(21, cmd, n, ticks, "0::/svc-same\n");
    n = args(cmd, sizeof cmd, "python3", at("host/scripts/s-import/run.py"), (char *)NULL);
    pid_t s_import = script_process(22, cmd, n, ticks, "0::/svc-import\n");
    n = args(cmd, sizeof cmd, "python3", at("host/scripts/s-unrelated/run.py"), (char *)NULL);
    pid_t s_unrelated = script_process(23, cmd, n, ticks, "0::/svc-unrelated\n");
    n = args(cmd, sizeof cmd, "python3", "-I", "-u", at("host/scripts/s-flags/data.txt"),
             at("host/scripts/s-flags/run.py"), "--flag", (char *)NULL);
    pid_t s_flags = script_process(24, cmd, n, ticks, "0::/svc-flags\n");
    n = args(cmd, sizeof cmd, "/bin/sh", at("host/scripts/s-level2/run.sh"), (char *)NULL);
    pid_t s_level2 = script_process(25, cmd, n, ticks, "0::/svc-level2\n");
    n = args(cmd, sizeof cmd, "/bin/sh", at("host/scripts/s-binary/run.sh"), (char *)NULL);
    pid_t s_binary = script_process(26, cmd, n, ticks, "0::/svc-binary\n");
    n = args(cmd, sizeof cmd, "/bin/sh", at("host/scripts/s-removed/gone.sh"), (char *)NULL);
    pid_t s_removed = script_process(27, cmd, n, ticks, "0::/svc-removed\n");
    snprintf(maps, sizeof maps, "%s (deleted)", at("host/scripts/s-removed/gone.sh"));
    link_to("/dev/null", at("proc/%d/fd/0", (int)s_removed));
    link_to(maps, at("proc/%d/fd/255", (int)s_removed));
    n = args(cmd, sizeof cmd, "/bin/sh", "-c", "/nonexistent-stale-test/cmd arg", (char *)NULL);
    pid_t s_dashc = script_process(28, cmd, n, ticks, "0::/svc-dashc\n");
    link_to("/dev/null", at("proc/%d/fd/0", (int)s_dashc));

    nhits = 0;
    errno = 0;
    int count = stale_scan(at("proc"), collect, NULL), before = failures;
    if (count < 0) printf("FAIL: stale_scan: %s\n", strerror(errno));
    CHECK(count == 10 && nhits == 10);
    verdict(before, "one scan reports each stale process once (10 of the fixture's)");
    expect(deleted, "/svc-a", at("host/lib/libgone.so"), "a deleted executable mapping is stale, with its cgroup");
    expect(replaced, "/app_web/main", at("host/lib/libnew.so"),
           "a mapping whose path now names another inode is stale (low address; hybrid cgroup file; first path only)");
    expect_none(relinked, "a program relinked with the same bytes is current");
    expect(changed, "/p2", at("host/bin/changed"), "a program replaced with other bytes is stale");
    expect(removed, "/p3", at("host/bin/removed"), "a deleted program with nothing at its path is stale");
    if (memory) expect_none(memory, "a mapped file on a memory-only file system (memfd) is not stale");
    expect_none(data, "deleted or replaced data mappings (not executable) are not stale");
    expect_none(cmap, "a container's mapping is resolved in its own root");
    expect_none(clink, "an absolute symbolic link in a container stays in its root");
    expect(cexe, "/app_box/main", at("host/bin/cexe"), "a container's program is compared with the file in its root");
    before = failures;
    CHECK(!hit_of(vanished) && !hit_of(kthread) && !hit_of(area_gone) && !hit_of(ended) && !hit_of(getpid()));
    verdict(before, "ended processes, kernel threads, gone areas and the scanner itself are left out");
    expect(s_changed, "/svc-changed", at("host/scripts/s-changed/run.sh"), "a script changed after its start is stale");
    expect_none(s_same, "an unchanged script and its unchanged sibling are current");
    expect(s_import, "/svc-import", at("host/scripts/s-import/helper.py"),
           "a changed sibling the script imports is stale (name without extension)");
    expect_none(s_unrelated, "a changed sibling the script does not load is not stale");
    expect(s_flags, "/svc-flags", at("host/scripts/s-flags/run.py"),
           "the script is the first argument starting with #! (flags and other files before it)");
    expect(s_level2, "/svc-level2", at("host/scripts/s-level2/leaf.sh"),
           "a changed file loaded by a file the script loads is stale (one level further)");
    expect_none(s_binary, "a program in the script's directory is not searched for names");
    expect(s_removed, "/svc-removed", at("host/scripts/s-removed/gone.sh"),
           "a removed script the process still has open is stale");
    expect_none(s_dashc, "a missing path in the arguments that the process does not hold is not a script");

    before = failures;
    int calls = 0;
    errno = 0;
    CHECK(stale_scan(at("proc"), stop, &calls) < 0 && errno == ECANCELED && calls == 1);
    errno = 0;
    CHECK(stale_scan(at("no-proc"), collect, NULL) < 0 && errno == ENOENT);
    if (base_mkdir_p(at("proc-nobtime/1"), 0755) < 0) die("proc-nobtime");
    put(at("proc-nobtime/stat"), "cpu  1 2 3\n");
    errno = 0;
    CHECK(stale_scan(at("proc-nobtime"), collect, NULL) < 0 && errno == EPROTO);
    verdict(before, "the callback stops the scan (ECANCELED); no tree (ENOENT) or no btime (EPROTO) fails it");

    /* Permission-denied isolation: an inaccessible argument (simulating a
     * user-private FUSE mount such as the document portal) or restricted
     * process entry must not abort the rest of the /proc scan, whereas an
     * unreadable proc_root itself still fails with EACCES. */
    before = failures;
    put(at("host/private/secret.txt"), "private\n");
    if (chmod(at("host/private"), 0000) < 0) die("chmod private");
    n = args(cmd, sizeof cmd, "python3", at("host/private/secret.txt"), at("host/scripts/s-changed/run.sh"), (char *)NULL);
    pid_t s_private_arg = script_process(29, cmd, n, ticks, "0::/svc-privarg\n");
    pid_t p_locked = process(30, "/", at("host/bin/same"), "0::/svc-locked\n", "");
    if (chmod(at("proc/%d", (int)p_locked), 0000) < 0) die("chmod locked pid");
    if (base_mkdir_p(at("proc-denied"), 0755) < 0 || chmod(at("proc-denied"), 0000) < 0) die("chmod proc-denied");
    pid_t parent = getpid();
    pid_t helper = fork();
    if (helper == 0) {
        if (geteuid() == 0 && (setgid(65534) < 0 || setuid(65534) < 0)) _exit(2);
        nhits = 0;
        errno = 0;
        int rc = stale_scan(at("proc"), collect, NULL);
        int err1 = errno;
        /* parent's own proc/<parent> fixture is no longer self in the child. */
        int ok = rc == 12 && hit_of(parent) != NULL && hit_of(s_private_arg) != NULL &&
                 hit_of(deleted) != NULL && hit_of(p_locked) == NULL;
        errno = 0;
        int rc2 = stale_scan(at("proc-denied"), collect, NULL);
        int err2 = errno;
        ok &= rc2 < 0 && err2 == EACCES;
        if (!ok)
            printf("    helper: rc=%d err1=%d priv=%d del=%d lock=%d parent=%d rc2=%d err2=%d\n",
                   rc, err1, hit_of(s_private_arg) != NULL, hit_of(deleted) != NULL,
                   hit_of(p_locked) != NULL, hit_of(parent) != NULL, rc2, err2);
        _exit(ok ? 0 : 1);
    }
    int st = 0;
    CHECK(helper > 0 && waitpid(helper, &st, 0) == helper && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    (void)chmod(at("host/private"), 0755);
    (void)chmod(at("proc/%d", (int)p_locked), 0755);
    (void)chmod(at("proc-denied"), 0755);
    verdict(before, "EACCES on one process or private/FUSE argument is skipped without aborting the scan; unreadable /proc still fails");
    if (mem >= 0) close(mem);
}

int main(int argc, char **argv)
{
    char real[PATH_MAX];
    if (argc != 2) {
        fprintf(stderr, "usage: test-stale FIXTURES\n");
        return 2;
    }
    if (base_mkdir_p(argv[1], 0755) < 0 || !realpath(argv[1], real)) die(argv[1]);
    if (strlen(real) >= sizeof top) { errno = ENAMETOOLONG; die(argv[1]); }
    strcpy(top, real);
    base_pid = getpid() + 1000;
    parse_cases();
    kernel_cases();
    const char *why = scan_blocker();
    if (why) skip("stale_scan cases", why);
    else scan_cases();
    if (failures) {
        printf("FAIL stale: %d checks failed\n", failures);
        return 1;
    }
    if (skips) {
        printf("SKIP stale: %d part(s) could not run here (above)\n", skips);
        return 77;
    }
    puts("PASS stale: all cases");
    return 0;
}
