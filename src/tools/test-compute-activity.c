/* Compute environment activity and idle detection (base/compute-activity.c).
 * Uses real cgroup-shaped directories, fake /proc trees, CDI JSON/YAML specs,
 * guest systemd-inhibit files, and real kernel inotify watches in a scratch
 * directory. Link the base library; pass a new scratch directory.
 *   test-compute-activity DIRECTORY */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include "base.h"
#include "compute-activity.h"
#include "file-io.h"

static int failed;
#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            failed = 1;                                                           \
            printf("  failed (line %d): %s\n", __LINE__, #cond);                  \
        }                                                                         \
    } while (0)

static void verdict(int before, const char *what)
{
    printf("%s %s\n", failed == before ? "PASS" : "FAIL", what);
}

static void mk(const char *path)
{
    char copy[1024];
    base_copy_z(copy, sizeof copy, path);
    for (char *p = copy + 1; *p; p++) {
        if (*p != '/') continue;
        *p = '\0';
        (void)mkdir(copy, 0755);
        *p = '/';
    }
    (void)mkdir(copy, 0755);
}

static void put(const char *path, const char *text)
{
    char dir[1024];
    base_copy_z(dir, sizeof dir, path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        mk(dir);
    }
    FILE *f = fopen(path, "w");
    if (!f || fputs(text, f) < 0 || fclose(f) != 0) {
        printf("FAIL compute-activity: cannot write %s: %s\n", path, strerror(errno));
        exit(1);
    }
}

static void make_systemd_env(const char *cg, const char *proc, const char *name,
                             const char *ctr_name, int init_pid, int conmon_pid)
{
    char path[1024], buf[64];
    snprintf(path, sizeof path, "%s/%s/cgroup.events", cg, name);
    put(path, "populated 1\nfrozen 0\n");
    snprintf(path, sizeof path, "%s/%s/podman/launcher/cgroup.events", cg, name);
    put(path, "populated 1\nfrozen 0\n");
    snprintf(path, sizeof path, "%s/%s/podman/launcher/cgroup.procs", cg, name);
    snprintf(buf, sizeof buf, "%d\n", conmon_pid);
    put(path, buf);
    snprintf(path, sizeof path, "%s/%d/comm", proc, conmon_pid);
    put(path, "conmon\n");

    snprintf(path, sizeof path, "%s/%s/podman/%s/cgroup.events", cg, name, ctr_name);
    put(path, "populated 1\nfrozen 0\n");
    snprintf(path, sizeof path, "%s/%s/podman/%s/cgroup.procs", cg, name, ctr_name);
    put(path, "");
    snprintf(path, sizeof path, "%s/%s/podman/%s/init.scope/cgroup.events", cg, name, ctr_name);
    put(path, "populated 1\nfrozen 0\n");
    snprintf(path, sizeof path, "%s/%s/podman/%s/init.scope/cgroup.procs", cg, name, ctr_name);
    snprintf(buf, sizeof buf, "%d\n", init_pid);
    put(path, buf);
    snprintf(path, sizeof path, "%s/%d/comm", proc, init_pid);
    put(path, "systemd\n");
    snprintf(path, sizeof path, "%s/%d/fd", proc, init_pid);
    mk(path);
    snprintf(path, sizeof path, "%s/%d/root/run/systemd/inhibit", proc, init_pid);
    mk(path);

    snprintf(path, sizeof path, "%s/%s/podman/%s/system.slice/cgroup.events", cg, name, ctr_name);
    put(path, "populated 1\nfrozen 0\n");
    snprintf(path, sizeof path, "%s/%s/podman/%s/system.slice/ssh.service/cgroup.events", cg, name, ctr_name);
    put(path, "populated 1\nfrozen 0\n");
    snprintf(path, sizeof path, "%s/%s/podman/%s/system.slice/ssh.service/cgroup.procs", cg, name, ctr_name);
    snprintf(buf, sizeof buf, "%d\n", init_pid + 1);
    put(path, buf);
    snprintf(path, sizeof path, "%s/%d/comm", proc, init_pid + 1);
    put(path, "sshd\n");
    snprintf(path, sizeof path, "%s/%d/fd", proc, init_pid + 1);
    mk(path);

    snprintf(path, sizeof path, "%s/%s/podman/%s/user.slice/cgroup.events", cg, name, ctr_name);
    put(path, "populated 0\nfrozen 0\n");
}

static int watch_ready(int fd, int ms)
{
    struct pollfd p = { .fd = fd, .events = POLLIN };
    if (poll(&p, 1, ms) <= 0 || !(p.revents & POLLIN)) return 0;
    char buf[4096];
    while (read(fd, buf, sizeof buf) > 0) {}
    return 1;
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: test-compute-activity DIRECTORY\n");
        return 2;
    }
    const char *root = argv[1];
    char cg[512], proc[512], dev[512], cdi_etc[512], cdi_run[512], path[1024], summary[128];
    snprintf(cg, sizeof cg, "%s/cg", root);
    snprintf(proc, sizeof proc, "%s/proc", root);
    snprintf(dev, sizeof dev, "%s/dev", root);
    snprintf(cdi_etc, sizeof cdi_etc, "%s/etc-cdi", root);
    snprintf(cdi_run, sizeof cdi_run, "%s/run-cdi", root);
    mk(cg); mk(proc); mk(dev); mk(cdi_etc); mk(cdi_run);

    struct compute_probe_paths paths = {
        .cgroup_root = cg, .proc_root = proc, .dev_root = dev, .cdi_dirs = { cdi_etc, cdi_run },
    };
    struct compute_activity act;

    /* 1. Entry validation, stopped env, non-systemd container, micro-VM. */
    int before = failed;
    CHECK(compute_env_entry("env-a") && compute_env_entry("vm-b"));
    CHECK(!compute_env_entry("podman") && !compute_env_entry("service") &&
          !compute_env_entry("env-") && !compute_env_entry("vm-") && !compute_env_entry("env-a/b"));
    CHECK(compute_activity_probe(&paths, "podman", &act) < 0 && errno == EINVAL);

    snprintf(path, sizeof path, "%s/env-stopped/cgroup.events", cg);
    put(path, "populated 0\nfrozen 0\n");
    CHECK(compute_activity_probe(&paths, "env-stopped", &act) == 0 && !act.populated && !act.busy_restart && !act.busy_sleep);
    compute_activity_summary(&act, 0, summary, sizeof summary);
    CHECK(summary[0] == '\0');

    snprintf(path, sizeof path, "%s/env-nonsystemd/cgroup.events", cg);
    put(path, "populated 1\nfrozen 0\n");
    CHECK(compute_activity_probe(&paths, "env-nonsystemd", &act) == 0 && act.populated && !act.structured &&
          act.busy_restart && act.busy_sleep);
    compute_activity_summary(&act, 0, summary, sizeof summary);
    CHECK(!strcmp(summary, "running"));

    snprintf(path, sizeof path, "%s/vm-box/cgroup.events", cg);
    put(path, "populated 1\nfrozen 0\n");
    CHECK(compute_activity_probe(&paths, "vm-box", &act) == 0 && act.populated && !act.structured &&
          act.busy_restart && act.busy_sleep);
    verdict(before, "stopped env, non-systemd container, and micro-VM conservative classification");

    /* 2. Idle systemd container, linger-only idle vs user service busy. */
    before = failed;
    make_systemd_env(cg, proc, "env-sys", "libpod-0123", 1000, 999);
    CHECK(compute_activity_probe(&paths, "env-sys", &act) == 0 && act.populated && act.structured &&
          !act.busy_restart && !act.busy_sleep && act.init_pid == 1000);
    compute_activity_summary(&act, 0, summary, sizeof summary);
    CHECK(!strcmp(summary, "idle"));

    /* Enable linger with only user@1000.service/init.scope populated -> still idle. */
    snprintf(path, sizeof path, "%s/env-sys/podman/libpod-0123/user.slice/cgroup.events", cg);
    put(path, "populated 1\nfrozen 0\n");
    snprintf(path, sizeof path, "%s/env-sys/podman/libpod-0123/user.slice/user-1000.slice/cgroup.events", cg);
    put(path, "populated 1\nfrozen 0\n");
    snprintf(path, sizeof path, "%s/env-sys/podman/libpod-0123/user.slice/user-1000.slice/user@1000.service/cgroup.events", cg);
    put(path, "populated 1\nfrozen 0\n");
    snprintf(path, sizeof path, "%s/env-sys/podman/libpod-0123/user.slice/user-1000.slice/user@1000.service/init.scope/cgroup.events", cg);
    put(path, "populated 1\nfrozen 0\n");
    snprintf(path, sizeof path, "%s/env-sys/podman/libpod-0123/user.slice/user-1000.slice/user@1000.service/app.slice/cgroup.events", cg);
    put(path, "populated 0\nfrozen 0\n");
    CHECK(compute_activity_probe(&paths, "env-sys", &act) == 0 && !act.busy_restart && !act.busy_sleep && act.user_services == 0);
    compute_activity_summary(&act, 0, summary, sizeof summary);
    CHECK(!strcmp(summary, "idle"));

    /* Running a user service under user@1000.service/app.slice -> busy. */
    snprintf(path, sizeof path, "%s/env-sys/podman/libpod-0123/user.slice/user-1000.slice/user@1000.service/app.slice/cgroup.events", cg);
    put(path, "populated 1\nfrozen 0\n");
    snprintf(path, sizeof path, "%s/env-sys/podman/libpod-0123/user.slice/user-1000.slice/user@1000.service/app.slice/worker.service/cgroup.events", cg);
    put(path, "populated 1\nfrozen 0\n");
    CHECK(compute_activity_probe(&paths, "env-sys", &act) == 0 && act.busy_restart && act.busy_sleep && act.user_services == 1);
    compute_activity_summary(&act, 0, summary, sizeof summary);
    CHECK(!strcmp(summary, "1 user service"));
    snprintf(path, sizeof path, "%s/env-sys/podman/libpod-0123/user.slice/user-1000.slice/user@1000.service/app.slice/cgroup.events", cg);
    put(path, "populated 0\nfrozen 0\n");
    verdict(before, "systemd idle container, linger-only user manager stays idle, user services mark busy");

    /* 3. SSH sessions (modern sshd-session & legacy sshd), detached scopes, local exec, system sshd children. */
    before = failed;
    snprintf(path, sizeof path, "%s/env-sys/podman/libpod-0123/user.slice/user-1000.slice/session-c1.scope/cgroup.events", cg);
    put(path, "populated 1\nfrozen 0\n");
    snprintf(path, sizeof path, "%s/env-sys/podman/libpod-0123/user.slice/user-1000.slice/session-c1.scope/cgroup.procs", cg);
    put(path, "2001\n2002\n");
    snprintf(path, sizeof path, "%s/2001/comm", proc); put(path, "sshd-session\n");
    snprintf(path, sizeof path, "%s/2001/fd", proc); mk(path);
    snprintf(path, sizeof path, "%s/2002/comm", proc); put(path, "bash\n");
    snprintf(path, sizeof path, "%s/2002/fd", proc); mk(path);

    snprintf(path, sizeof path, "%s/env-sys/podman/libpod-0123/user.slice/user-1000.slice/session-c2.scope/cgroup.events", cg);
    put(path, "populated 1\nfrozen 0\n");
    snprintf(path, sizeof path, "%s/env-sys/podman/libpod-0123/user.slice/user-1000.slice/session-c2.scope/cgroup.procs", cg);
    put(path, "2003\n");
    snprintf(path, sizeof path, "%s/2003/comm", proc); put(path, "tmux\n");
    snprintf(path, sizeof path, "%s/2003/fd", proc); mk(path);

    CHECK(compute_activity_probe(&paths, "env-sys", &act) == 0 && act.busy_restart && act.busy_sleep &&
          act.ssh_sessions == 1 && act.detached == 1);
    compute_activity_summary(&act, 0, summary, sizeof summary);
    CHECK(!strcmp(summary, "1 SSH; 1 detached"));

    /* Local podman exec in container root cgroup.procs -> local shell. */
    char procs_path[1024];
    snprintf(procs_path, sizeof procs_path, "%s/env-sys/podman/libpod-0123/cgroup.procs", cg);
    put(procs_path, "2009\n");
    snprintf(path, sizeof path, "%s/2009/fd", proc); mk(path);
    CHECK(compute_activity_probe(&paths, "env-sys", &act) == 0 && act.local_exec == 1);
    compute_activity_summary(&act, 0, summary, sizeof summary);
    CHECK(!strcmp(summary, "1 SSH; 1 detached; 1 local shell"));
    put(procs_path, "");

    /* Clear user.slice, test non-PAM extra sshd child in system.slice/ssh.service. */
    snprintf(path, sizeof path, "%s/env-sys/podman/libpod-0123/user.slice/cgroup.events", cg);
    put(path, "populated 0\nfrozen 0\n");
    snprintf(procs_path, sizeof procs_path, "%s/env-sys/podman/libpod-0123/system.slice/ssh.service/cgroup.procs", cg);
    put(procs_path, "1001\n1099\n");
    snprintf(path, sizeof path, "%s/1099/fd", proc); mk(path);
    CHECK(compute_activity_probe(&paths, "env-sys", &act) == 0 && act.busy_restart && act.ssh_sessions == 1);
    put(procs_path, "1001\n");
    verdict(before, "SSH sessions, detached scopes, local exec shells, and system.slice sshd fallback");

    /* 4. GPU device fd detection via CDI YAML & JSON (only GPU-class kind, ignoring hooks/mounts) + DRM render + accel. */
    before = failed;
    snprintf(path, sizeof path, "%s/gpu-a.yaml", cdi_run);
    put(path,
        "---\n"
        "cdiVersion: 0.7.0\n"
        "kind: vendor-a.example/gpu\n"
        "devices:\n"
        "  - name: \"0\"\n"
        "    containerEdits:\n"
        "      deviceNodes:\n"
        "        - path: /dev/gpu-dev0\n"
        "      hooks:\n"
        "        - path: /dev/not-a-device-node\n"
        "containerEdits:\n"
        "  deviceNodes:\n"
        "    - hostPath: /dev/gpu-ctl\n");
    snprintf(path, sizeof path, "%s/gpu-b.json", cdi_etc);
    put(path,
        "{\"cdiVersion\":\"0.6.0\",\"kind\":\"vendor-b.example/gpu\",\"devices\":[{\"name\":\"0\","
        "\"containerEdits\":{\"deviceNodes\":[{\"path\":\"/dev/compute-k\"}]}}]}");
    snprintf(path, sizeof path, "%s/non-gpu.json", cdi_etc);
    put(path,
        "{\"cdiVersion\":\"0.6.0\",\"kind\":\"vendor-c.example/net\",\"devices\":[{\"name\":\"0\","
        "\"containerEdits\":{\"deviceNodes\":[{\"path\":\"/dev/ignored-net\"}]}}]}");

    /* System service holding CDI YAML GPU node while user.slice is empty -> busy (GPU active). */
    snprintf(path, sizeof path, "%s/env-sys/podman/libpod-0123/system.slice/worker.service/cgroup.procs", cg);
    put(path, "3001\n");
    snprintf(path, sizeof path, "%s/3001/fd", proc); mk(path);
    snprintf(path, sizeof path, "%s/3001/fd/7", proc);
    CHECK(symlink("/dev/gpu-dev0", path) == 0);
    CHECK(compute_activity_probe(&paths, "env-sys", &act) == 0 && act.busy_restart && act.busy_sleep && act.gpu_procs == 1);
    compute_activity_summary(&act, 0, summary, sizeof summary);
    CHECK(!strcmp(summary, "GPU active"));

    /* Non-GPU CDI device & hook path must NOT trigger GPU active. */
    unlink(path);
    CHECK(symlink("/dev/ignored-net", path) == 0);
    CHECK(compute_activity_probe(&paths, "env-sys", &act) == 0 && !act.busy_restart && act.gpu_procs == 0);
    unlink(path);
    CHECK(symlink("/dev/not-a-device-node", path) == 0);
    CHECK(compute_activity_probe(&paths, "env-sys", &act) == 0 && !act.busy_restart && act.gpu_procs == 0);

    /* JSON CDI GPU node, standard /dev/dri/renderD128, and /dev/accel/accel0 all trigger GPU active. */
    const char *gpu_targets[] = { "/dev/compute-k", "/dev/dri/renderD128", "/dev/accel/accel0" };
    for (size_t i = 0; i < sizeof gpu_targets / sizeof *gpu_targets; i++) {
        unlink(path);
        CHECK(symlink(gpu_targets[i], path) == 0);
        CHECK(compute_activity_probe(&paths, "env-sys", &act) == 0 && act.busy_restart && act.gpu_procs == 1);
    }
    unlink(path);
    CHECK(compute_activity_probe(&paths, "env-sys", &act) == 0 && !act.busy_restart && act.gpu_procs == 0);
    verdict(before, "GPU/accelerator fd detection from CDI YAML/JSON (/gpu only), DRM renderD, and /dev/accel");

    /* 5. Guest systemd-inhibit block locks (shutdown vs sleep vs delay vs .ref FIFO). */
    before = failed;
    snprintf(path, sizeof path, "%s/1000/root/run/systemd/inhibit/1", proc);
    put(path, "# private\nWHAT=shutdown\nMODE=block\nPID=3001\n");
    CHECK(compute_activity_probe(&paths, "env-sys", &act) == 0 && act.inhibit_shutdown == 1 &&
          act.inhibit_sleep == 0 && act.busy_restart && !act.busy_sleep);
    compute_activity_summary(&act, 0, summary, sizeof summary);
    CHECK(!strcmp(summary, "inhibited"));

    put(path, "WHAT=sleep\nMODE=block\nPID=3001\n");
    CHECK(compute_activity_probe(&paths, "env-sys", &act) == 0 && act.inhibit_shutdown == 0 &&
          act.inhibit_sleep == 1 && !act.busy_restart && act.busy_sleep);
    compute_activity_summary(&act, 1, summary, sizeof summary);
    CHECK(!strcmp(summary, "inhibited"));

    put(path, "WHAT=shutdown:sleep:idle\nMODE=delay\nPID=3001\n");
    CHECK(compute_activity_probe(&paths, "env-sys", &act) == 0 && !act.busy_restart && !act.busy_sleep);

    unlink(path);
    snprintf(path, sizeof path, "%s/1000/root/run/systemd/inhibit/1.ref", proc);
    CHECK(mkfifo(path, 0600) == 0); /* FIFO must never be opened or block */
    CHECK(compute_activity_probe(&paths, "env-sys", &act) == 0 && !act.busy_restart && !act.busy_sleep);
    unlink(path);
    verdict(before, "guest systemd-inhibit block locks distinguish shutdown/sleep, ignore delay and .ref FIFOs");

    /* 6. Real kernel inotify watches on user.slice and guest /run/systemd/inhibit. */
    before = failed;
    int wfd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    CHECK(wfd >= 0);
    if (wfd >= 0) {
        CHECK(compute_activity_probe(&paths, "env-sys", &act) == 0);
        compute_activity_watch(&paths, "env-sys", &act, wfd);
        snprintf(path, sizeof path, "%s/env-sys/podman/libpod-0123/user.slice/cgroup.events", cg);
        put(path, "populated 1\nfrozen 0\n");
        CHECK(watch_ready(wfd, 500));
        snprintf(path, sizeof path, "%s/1000/root/run/systemd/inhibit/2", proc);
        put(path, "WHAT=shutdown:sleep\nMODE=block\n");
        CHECK(watch_ready(wfd, 500));
        unlink(path);
        CHECK(watch_ready(wfd, 500));
        close(wfd);
    }
    verdict(before, "compute_activity_watch fires kernel inotify on user.slice and guest inhibit changes");

    return failed ? 1 : 0;
}
