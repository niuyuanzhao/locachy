/* Running processes still on replaced or deleted files, and the kernel waiting
 * to be booted (base/stale.c). Called from a short-lived child of process 1:
 * one pass over /proc, no timers, no threads, no heap allocation (about 600 KiB
 * of stack: a script and a file it loads are searched in place). */
#ifndef LOCACHY_STALE_H
#define LOCACHY_STALE_H

#include <stddef.h>
#include <sys/types.h>

/* The boot target file: plain KEY=VALUE lines (conf_kv_read) release=,
 * version= (not in an older file), uki=, cmdline=, kexec=, kexec_reason=,
 * written by locachy_boot_target (link/locachy_rc.sh, the same path there). */
#ifndef LOCACHY_BOOT_TARGET
#define LOCACHY_BOOT_TARGET "/var/lib/locachy/boot-target"
#endif

/* One line of /proc/PID/maps (proc_pid_maps(5)). perms is "rwxp"-style; path
 * points into the line and is path_len bytes long, without a line end or the
 * " (deleted)" the kernel appends to a file that has lost its name (deleted is
 * then 1); an anonymous mapping has inode 0 and path_len 0. Returns 0, or -1
 * with errno EINVAL when the line is not a maps line. */
struct base_map {
    unsigned long start, end;
    char perms[5];
    unsigned int major, minor;
    unsigned long long inode;
    const char *path;
    size_t path_len;
    int deleted;
};
int base_maps_parse(const char *line, struct base_map *out);

/* Visit every process under proc_root ("/proc"; a fixture tree in tests)
 * whose program, a mapped file or its script was replaced or deleted on disk, with
 * its cgroup v2 path (the "0::" line of PID/cgroup, "" when it has none) and
 * the first such path, as the process sees it. Paths are resolved inside the
 * process's own root (PID/root), so a container's files are its own.
 *   - An executable mapping (code, as needrestart counts it) is stale when the
 *     kernel shows it " (deleted)", the mapped file has no name left, or the
 *     path now names another file (device and inode of PID/map_files/START-END
 *     against the file at the path).
 *   - The program is stale only when, in the same sense, it was replaced and
 *     the file now at its path has other content (relinks are often byte for
 *     byte the same), or nothing is at its path now.
 *   - A script (the first argument after the program, flags such as -I before
 *     it, that names a regular file starting with "#!") is stale when its
 *     change time is later than the process's start (field 22 of PID/stat
 *     plus btime of PROC_ROOT/stat), or when it is gone while the process
 *     still has it open (a shell; an interpreter that closed its script and
 *     whose script was removed is not seen). So is a regular file in the
 *     script's directory that changed after the start and that the script
 *     loads: its name less its extension occurs in the script's first 256 KiB
 *     (". name.sh", "import name"), or in those of a text file there that the
 *     script loads. The path reported is the script or that file.
 *   - Files on memory-only file systems (tmpfs, ramfs, hugetlbfs, secretmem:
 *     memfd, /dev/shm, SysV segments) and files that are not regular are
 *     never stale. A path that does not resolve in the process's root and that
 *     the kernel does not show deleted (a chroot inside a mount namespace) is
 *     not counted.
 * Kernel threads, the caller itself and processes that end during the scan are
 * left out. Needs CAP_SYS_ADMIN or CAP_CHECKPOINT_RESTORE for map_files and
 * openat2(2) (Linux 5.6). each returns 0 to go on; any other value stops the
 * scan. Returns the number of processes reported, or -1 with errno (ECANCELED
 * when each stopped it, EPROTO when PROC_ROOT/stat has no btime). */
int stale_scan(const char *proc_root,
               int (*each)(void *ctx, pid_t pid, const char *cgroup, const char *path), void *ctx);

/* Compare regular files by identity and contents: 1 equal, 0 different,
 * -1 on error. May open /proc/self/fd to read a pinned inode. */
int base_files_equal(const char *a, const char *b);

/* Fields 4, 6 and (when present and valid) 22 of proc_pid_stat(5). path is
 * relative to dir, or absolute; returns 0, or -1 on read/ID parse errors. */
struct base_proc_stat { int parent, session, have_ticks; unsigned long long ticks; };
int base_proc_stat(int dir, const char *path, struct base_proc_stat *out);

/* Last release= (0 when nonempty and it fits), or -1 with its file error, ENODATA or ERANGE. */
int base_target_release(const char *path, char *release, size_t size);

/* The kernel that boots next (the last release= and version= in target_file,
 * LOCACHY_BOOT_TARGET) against the running one (uname -r and -v). Returns 1
 * when they differ, 0 when they are the same or only the releases are known
 * (installed is the release in both cases), or -1 with errno and installed "":
 * the file's own error, ENODATA when it has no release, ERANGE when installed
 * is too small. Another build of the running release is named by the release
 * and as much of the version as fits, '_' for spaces: never the release alone,
 * so that a caller can tell a restart that did not reach it. */
int stale_kernel(const char *target_file, char *installed, size_t size);

#endif
