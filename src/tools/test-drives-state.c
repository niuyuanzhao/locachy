/* The real drives lifecycle with a mount table and block metadata fixtures.
 * No mount, unmount, device access or ownership change reaches the host. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <dirent.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
static FILE *fixture_fopen(const char *, const char *);
static DIR *fixture_opendir(const char *);
static struct passwd *fixture_user(uid_t);
static int fixture_stat(const char *, struct stat *);
static int fixture_mount(const char *, const char *, const char *, unsigned long, const void *);
static int fixture_umount(const char *, int);
static int fixture_mkdir(const char *, mode_t);
static int fixture_fchown(int, uid_t, gid_t);
static int fixture_unlinkat(int, const char *, int);
static int fixture_poll(struct pollfd *, nfds_t, int);
static char control_path[256], locked_path[256], disks_path[256];
#define DRIVES_CONTROL control_path
#define DRIVES_DISKS disks_path
#define DRIVES_VOLUMES "/nonexistent/volumes.json"
#define DRIVES_LOCKED locked_path
#define HOST_BUS "/nonexistent/bus"
#define fopen fixture_fopen
#define opendir fixture_opendir
#define getpwuid fixture_user
#define stat(path, st) fixture_stat(path, st)
#define mount fixture_mount
#define umount2 fixture_umount
#define mkdir fixture_mkdir
#define fchown fixture_fchown
#define unlinkat fixture_unlinkat
#define poll fixture_poll
#define main drives_main
#include "../progs/drives.c"
#include "../base/file-io.c"
#undef main
#undef fopen
#undef opendir
#undef getpwuid
#undef stat
#undef mount
#undef umount2
#undef mkdir
#undef fchown
#undef unlinkat
#undef poll
#include "../base/uevent.c" /* the shared uevent socket drives.c uses */
#include "i18n-stub.h"

static char scratch[200], mount_table[16384];
static int unmounts, removals, mounts;
static unsigned long bind_flags;
static struct passwd user;
void say(const char *fmt, ...) { (void)fmt; }
static FILE *fixture_fopen(const char *path, const char *mode)
{
    if (strcmp(path, "/proc/self/mountinfo") == 0) return fmemopen(mount_table, strlen(mount_table), "r");
    return fopen(path, mode);
}
static DIR *fixture_opendir(const char *path)
{
    if (strcmp(path, "/sys/block") == 0) return NULL;
    return opendir(path);
}
static struct passwd *fixture_user(uid_t uid)
{
    assert(uid == USER);
    user.pw_uid = uid;
    user.pw_gid = 1234;
    user.pw_dir = scratch;
    return &user;
}
static int fixture_stat(const char *path, struct stat *st)
{
    if (strcmp(path, "/dev/sdb1") == 0) {
        memset(st, 0, sizeof *st);
        st->st_mode = S_IFBLK | 0600;
        st->st_rdev = makedev(8, 17);
        return 0;
    }
    if (strstr(path, "/Cloud")) {
        memset(st, 0, sizeof *st);
        st->st_mode = S_IFDIR | 0755;
        st->st_dev = makedev(0, 77);
        return 0;
    }
    return stat(path, st);
}
static int fixture_mount(const char *from, const char *to, const char *fs, unsigned long flags, const void *data)
{
    (void)from; (void)to; (void)fs; (void)data;
    mounts++;
    if (flags & MS_BIND) bind_flags = flags;
    return 0;
}
static int fixture_umount(const char *path, int flags)
{
    (void)path; (void)flags;
    unmounts++;
    return 0;
}
static int fixture_mkdir(const char *path, mode_t mode) { (void)path; (void)mode; return 0; }
static int fixture_fchown(int fd, uid_t uid, gid_t gid) { (void)fd; (void)uid; (void)gid; return 0; }
static int fixture_unlinkat(int fd, const char *path, int flags) { (void)fd; (void)path; (void)flags; removals++; return 0; }
static int fixture_poll(struct pollfd *p, nfds_t n, int ms)
{
    (void)ms;
    assert(n == 4 && p[3].fd >= 0);
    /* The daemon has SIGTERM blocked and is polling its signalfd. */
    assert(raise(SIGTERM) == 0);
    int ready = poll(p + 3, 1, 1000);
    assert(ready == 1 && (p[3].revents & POLLIN));
    return ready;
}
static void table(const char *text) { snprintf(mount_table, sizeof mount_table, "%s", text); }

static void test_lock_watch(void)
{
    char dir[256];
    snprintf(dir, sizeof dir, "%s/watch", scratch);
    assert(mkdir(dir, 0700) == 0);
    snprintf(locked_path, sizeof locked_path, "%s/watch/locked", scratch);
    int fd = open_lock_watch(), due = 0;
    assert(fd >= 0);
    assert(rmdir(dir) == 0);
    assert(base_inotify_drain(fd, 8, lock_watch_event, &due) > 0 && due == -1);
    close(fd);
    assert(open_lock_watch() < 0 && errno == ENOENT);
    assert(mkdir(dir, 0700) == 0);
    fd = open_lock_watch();
    assert(fd >= 0 && mkdir(locked_path, 0700) == 0);
    due = 0;
    assert(base_inotify_drain(fd, 8, lock_watch_event, &due) > 0 && due == 1);
    close(fd);
    puts("PASS deleting the lock marker's directory invalidates the watch; rebuilding observes new marker events");
}
static void reset(void)
{
    ndrives = unmounts = removals = mounts = 0;
    bind_flags = 0;
    memset(drives, 0, sizeof drives);
}
int main(int argc, char **argv)
{
    assert(argc == 2 && strlen(argv[1]) + 32 < sizeof scratch);
    snprintf(scratch, sizeof scratch, "%s", argv[1]);
    assert(mkdir(scratch, 0700) == 0);
    char path[1024];
    snprintf(path, sizeof path, "%s/Drives", scratch); assert(mkdir(path, 0700) == 0);
    snprintf(path, sizeof path, "%s/Drives/Cloud", scratch); assert(mkdir(path, 0700) == 0);
    snprintf(path, sizeof path, "%s/Drives/Empty", scratch); assert(mkdir(path, 0700) == 0);
    snprintf(path, sizeof path, "%s/control", scratch); assert(mkdir(path, 0700) == 0);
    snprintf(control_path, sizeof control_path, "%s/control/socket", scratch);
    snprintf(disks_path, sizeof disks_path, "%s/drives-disks", scratch);
    snprintf(locked_path, sizeof locked_path, "%s/locked", scratch);
    snprintf(mount_table, sizeof mount_table,
             "1 0 0:1 / / rw - tmpfs root rw\n2 1 0:77 / %s/Drives/Cloud rw - fuse.rclone cloud: rw\n", scratch);
    char *dargv[] = { "drives", NULL };
    assert(drives_main(1, dargv) == 0 && unmounts == 0 && removals == 0);
    assert(user_uid == USER && user_gid == 1234);
    assert(mounts == 2 && bind_flags == (MS_BIND | MS_REC));
    puts("PASS startup preserves cloud mounts and empty user folders; recursive bind retains child mounts");
    struct stat cs;
    assert(lstat(control_path, &cs) == 0 && S_ISSOCK(cs.st_mode) && (cs.st_mode & 0777) == 0600);
    puts("PASS the eject control socket is root-only (0600 in a 0700 folder)");
    char link_dir[256], saved_control[256];
    snprintf(saved_control, sizeof saved_control, "%s", control_path);
    snprintf(link_dir, sizeof link_dir, "%s/control-link", scratch);
    assert(symlink(scratch, link_dir) == 0);
    snprintf(control_path, sizeof control_path, "%s/socket", link_dir);
    assert(control_socket() < 0);
    snprintf(control_path, sizeof control_path, "%s", saved_control);
    puts("PASS control_socket refuses a symlinked control directory (fd-based O_NOFOLLOW check)");

    snprintf(path, sizeof path, "%s/Drives/Cloud", scratch);
    assert(mounted(path, 0) == 1);
    assert(mounted("/not/a/mount", 0) == 0);
    snprintf(path, sizeof path, "%s/Drives/Cloud/child", scratch);
    assert(mounted(path, 0) == 0);
    puts("PASS mount membership uses the exact mount table rather than probing remote directories");

    reset();
    snprintf(top, sizeof top, "/home/user/Drives");
    struct drive d = { .dev = "sdb1" };
    table("20 1 8:17 / /home/user/Drives/USB\\040drive rw - ext4 /dev/sdb1 rw\n");
    struct base_mounts *snapshot = base_mount_load(NULL);
    assert(snapshot && adopt_mount(snapshot, &d) && !d.owned && strcmp(d.dir, "/home/user/Drives/USB drive") == 0);
    assert(d.device == makedev(8, 17) && mount_matches(snapshot, d.dir, 0, d.dev, d.device));
    base_mount_free(snapshot);
    puts("PASS an existing removable block mount is adopted without unmounting or renaming it");

    table("20 1 8:17 / /home/user/Drives/USB\\040drive rw - ext4 /dev/sdb1 rw\n"
          "21 20 0:77 / /home/user/Drives/USB\\040drive rw - fuse.rclone cloud: rw\n");
    snapshot = base_mount_load(NULL);
    assert(snapshot && !mount_matches(snapshot, d.dir, 0, d.dev, d.device));
    assert(mounted(d.dir, 20) == 0 && mounted(d.dir, 21) == 1);
    d.dir[0] = '\0';
    assert(!adopt_mount(snapshot, &d));
    base_mount_free(snapshot);
    puts("PASS an overmounted cloud path is not adopted as the hidden block mount");

    static const char *const unrelated[] = {
        "20 1 0:77 / /home/user/Drives/Cloud rw - fuse.rclone cloud: rw\n",
        "20 1 8:18 / /home/user/Drives/USB rw - ext4 /dev/sdb1 rw\n",
        "20 1 8:17 / /home/user/Drives/USB rw - ext4 /dev/sdc1 rw\n",
        "20 1 8:17 /sub /home/user/Drives/USB rw - ext4 /dev/sdb1 rw\n",
        "20 1 8:17 / /home/user/Drives-other/USB rw - ext4 /dev/sdb1 rw\n",
        "20 1 8:17 / /home/user/Drives/USB/nested rw - ext4 /dev/sdb1 rw\n",
    };
    for (size_t i = 0; i < sizeof unrelated / sizeof unrelated[0]; i++) {
        d.dir[0] = '\0';
        table(unrelated[i]);
        snapshot = base_mount_load(NULL);
        assert(snapshot && !adopt_mount(snapshot, &d));
        base_mount_free(snapshot);
    }
    puts("PASS cloud, wrong device identity, bind subtree and paths outside direct drive roots stay unrelated");

    table("20 1 8:17 / /home/user/Drives/USB rw - fuseblk /dev/sdb1 rw\n"
          "21 20 8:17 /sub /home/user/Drives/USB-bind rw - fuseblk /dev/sdb1 rw\n");
    snapshot = base_mount_load(NULL);
    assert(snapshot && adopt_mount(snapshot, &d) && !strcmp(d.dir, "/home/user/Drives/USB"));
    assert(mount_matches(snapshot, d.dir, 0, d.dev, d.device) && mounted("/home/user/Drives/USB-bind", 0) == 1);
    base_mount_free(snapshot);
    puts("PASS a local fuseblk mount is adopted, and a same-device bind is still a distinct mount");

    reset();
    drives[0] = (struct drive){ .dev = "sdb1", .device = makedev(8, 17), .owned = 1 };
    snprintf(drives[0].dir, sizeof drives[0].dir, "/home/user/Drives/USB");
    ndrives = 1;
    table("20 1 0:77 / /home/user/Drives/USB rw - fuse.rclone cloud: rw\n");
    scan();
    assert(ndrives == 0 && unmounts == 0 && removals == 0);
    puts("PASS unplug cleanup does not unmount a replacement cloud filesystem");
    test_lock_watch();
    return 0;
}
