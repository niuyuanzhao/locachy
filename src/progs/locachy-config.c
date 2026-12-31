/* Fixed, non-shell configuration client. The public command accepts only the
 * startup file or one named container, so callers cannot redirect writes through
 * an environment variable or an arbitrary path. It is also the shell's reader
 * of the startup file: rc get prints what rc_read gives (the machine profile
 * first, rc.conf over it, as every program reads it). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "base.h"
#include "compute-activity.h"
#include "config.h"
#include "monitor-profile.h"

/* The focused test supplies compile-time paths, never runtime overrides. The
 * writes take CONFIG_RC_PATH; rc get reads RC_CONF and MACHINES_DIR through
 * rc_read itself (a test gives it a root of its own: a mount namespace). */
#ifndef CONFIG_RC_PATH
#define CONFIG_RC_PATH "/etc/locachy/rc.conf"
#endif
#ifndef CONFIG_CONTAINER_DIR
#define CONFIG_CONTAINER_DIR "/etc/locachy/containers"
#endif
#ifndef CONFIG_DRM_SYSFS
#define CONFIG_DRM_SYSFS "/sys/class/drm"
#endif
#ifndef CONFIG_COMPUTE_CGROUP
#define CONFIG_COMPUTE_CGROUP COMPUTE_CGROUP_DEFAULT
#endif
#ifndef CONFIG_PROC_ROOT
#define CONFIG_PROC_ROOT "/proc"
#endif
#ifndef CONFIG_DEV_ROOT
#define CONFIG_DEV_ROOT "/dev"
#endif
#ifndef CONFIG_CDI_ETC
#define CONFIG_CDI_ETC "/etc/cdi"
#endif
#ifndef CONFIG_CDI_RUN
#define CONFIG_CDI_RUN "/var/run/cdi"
#endif

static int usage(void)
{
    fprintf(stderr, "usage: locachy-config rc (set NAME VALUE | unset NAME) ...\n"
                    "       locachy-config rc get [--default VALUE] NAME...\n"
                    "       locachy-config container NAME (set NAME VALUE | unset NAME) ...\n"
                    "       locachy-config monitor panel [CONNECTOR]\n"
                    "       locachy-config compute activity [ENTRY]\n");
    return 2;
}

/* NAME=VALUE for each asked name that is set (or that --default fills), in
 * the order asked. Exit 1 when the one name asked is not set; 2 on misuse. */
static int get(int argc, char **argv)
{
    const char *fallback = NULL;
    int first = 0;
    if (argc >= 2 && !strcmp(argv[0], "--default")) {
        fallback = argv[1];
        first = 2;
    }
    int count = argc - first;
    if (count < 1) return usage();
    for (int i = first; i < argc; i++) {
        if (!conf_valid_key(argv[i])) {
            fprintf(stderr, "locachy-config: invalid name: %s\n", argv[i]);
            return 2;
        }
    }
    char (*values)[CONF_LINE_MAX] = calloc((size_t)count, sizeof *values);
    struct conf_field *fields = calloc((size_t)count, sizeof *fields);
    if (!fields || !values) { perror("locachy-config"); free(fields); free(values); return 1; }
    for (int i = 0; i < count; i++) fields[i] = (struct conf_field){ argv[first + i], values[i], sizeof *values, 0 };
    rc_read_fields(fields, (size_t)count); /* No rc.conf: use the fallback. */
    int status = 0;
    for (int i = 0; i < count; i++) {
        const char *value = fields[i].found ? values[i] : fallback;
        if (value) printf("%s=%s\n", fields[i].name, value);
        else if (count == 1) status = 1;
    }
    free(fields);
    free(values);
    if (fflush(stdout) != 0) {
        perror("locachy-config");
        return 1;
    }
    return status;
}

static int apply(const char *path, int argc, char **argv)
{
    if (!argc) { errno = EINVAL; return -1; }
    struct conf_change *changes = calloc((size_t)argc / 2 + 1, sizeof *changes);
    if (!changes) return -1;
    int count = 0, i = 0;
    while (i < argc) {
        int set = !strcmp(argv[i], "set");
        if ((!set && strcmp(argv[i], "unset")) || argc - i < 2 + set || !conf_valid_key(argv[i + 1])) break;
        changes[count++] = (struct conf_change){ argv[i + 1], set ? argv[i + 2] : NULL };
        i += 2 + set;
    }
    int result = -1;
    if (i == argc) result = conf_update(path, changes, (size_t)count);
    else errno = EINVAL;
    free(changes);
    return result;
}

/* monitor panel: "T W H" for CONNECTOR, or the connected internal screen.
 * T is the turn it is shown with (monitor_transform: a saved profile set,
 * monitors.conf, else the kernel's panel orientation; 0..3); W x H its current
 * mode as DRM reports it, unturned (else the preferred one; 0 0 when unread):
 * what a touch tool needs to scale and turn the touches of its panel. */
static int monitor_panel_cmd(int argc, char **argv)
{
    if (argc > 1) return usage();
    const char *connector = NULL;
    char internal[64];
    if (argc == 1) {
        connector = argv[0];
        if (!connector[0] || strchr(connector, '/') || strpbrk(connector, " \t\r\n")) {
            fprintf(stderr, "locachy-config: invalid connector: %s\n", connector);
            return 2;
        }
    } else {
        if (!monitor_internal_connected(CONFIG_DRM_SYSFS, internal, sizeof internal)) return 1;
        connector = internal;
    }
    monitor_profiles_select_sysfs();
    struct monitor_mode modes[64];
    int n = monitor_modes(connector, modes, 64), use = -1;
    for (int i = 0; i < n; i++) if (modes[i].current || (use < 0 && modes[i].preferred)) use = i;
    printf("%d %d %d\n", monitor_transform(connector), use < 0 ? 0 : modes[use].width, use < 0 ? 0 : modes[use].height);
    if (fflush(stdout) != 0) {
        perror("locachy-config");
        return 1;
    }
    return 0;
}

/* compute activity [ENTRY]: TSV rows from base/compute-activity.c for every
 * env-* / vm-* directory under CONFIG_COMPUTE_CGROUP (or one named ENTRY). */
static void print_compute_activity(const struct compute_probe_paths *paths, const char *entry)
{
    struct compute_activity act;
    if (compute_activity_probe(paths, entry, &act) < 0) return;
    char summary[96];
    compute_activity_summary(&act, 0, summary, sizeof summary);
    printf("%s\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%s\n",
           entry, act.populated, act.structured, act.busy_restart, act.busy_sleep,
           act.ssh_sessions, act.detached, act.user_services, act.local_exec,
           act.gpu_procs, act.gpu_unreadable, act.inhibit_shutdown, act.inhibit_sleep, summary);
}

static int compute_activity_cmd(int argc, char **argv)
{
    if (argc > 1) return usage();
    const struct compute_probe_paths paths = {
        .cgroup_root = CONFIG_COMPUTE_CGROUP,
        .proc_root = CONFIG_PROC_ROOT,
        .dev_root = CONFIG_DEV_ROOT,
        .cdi_dirs = { CONFIG_CDI_ETC, CONFIG_CDI_RUN },
    };
    if (argc == 1) {
        if (!compute_env_entry(argv[0])) {
            fprintf(stderr, "locachy-config: invalid compute entry: %s\n", argv[0]);
            return 2;
        }
        print_compute_activity(&paths, argv[0]);
    } else {
        DIR *d = opendir(paths.cgroup_root);
        for (struct dirent *e; d && (e = readdir(d)) != NULL;)
            if (compute_env_entry(e->d_name)) print_compute_activity(&paths, e->d_name);
        if (d) closedir(d);
    }
    if (fflush(stdout) != 0) {
        perror("locachy-config");
        return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *path = NULL;
    int first;
    char container[256];
    if (argc >= 3 && !strcmp(argv[1], "rc") && !strcmp(argv[2], "get")) {
        return get(argc - 3, argv + 3);
    }
    if (argc >= 3 && !strcmp(argv[1], "monitor") && !strcmp(argv[2], "panel")) {
        return monitor_panel_cmd(argc - 3, argv + 3);
    }
    if (argc >= 3 && !strcmp(argv[1], "compute") && !strcmp(argv[2], "activity")) {
        return compute_activity_cmd(argc - 3, argv + 3);
    }
    if (argc < 4 || !strcmp(argv[1], "--help")) return usage();
    if (!strcmp(argv[1], "rc")) {
        path = CONFIG_RC_PATH;
        first = 2;
    } else if (!strcmp(argv[1], "container") && argc >= 5 && base_valid_app_name(argv[2], 0)) {
        if (snprintf(container, sizeof container, "%s/%s.conf", CONFIG_CONTAINER_DIR, argv[2]) >= (int)sizeof container) {
            fprintf(stderr, "locachy-config: container name is too long\n");
            return 2;
        }
        path = container;
        first = 3;
    } else return usage();
    if (apply(path, argc - first, argv + first) < 0) {
        perror("locachy-config");
        return 1;
    }
    return 0;
}
