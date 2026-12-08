/* Fixed, non-shell configuration client. The public command accepts only the
 * startup file or one named container, so callers cannot redirect writes through
 * an environment variable or an arbitrary path. It is also the shell's reader
 * of the startup file: rc get prints what rc_read gives (the machine profile
 * first, rc.conf over it, as every program reads it). */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "base.h"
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

static void usage(void)
{
    fprintf(stderr, "usage: locachy-config rc (set NAME VALUE | unset NAME) ...\n"
                    "       locachy-config rc get [--default VALUE] NAME...\n"
                    "       locachy-config container NAME (set NAME VALUE | unset NAME) ...\n"
                    "       locachy-config monitor panel [CONNECTOR]\n");
}

/* rc get: the asked names and, once rc_read has given them, their values
 * (the last one given wins: rc.conf's over the machine profile's, an
 * explicit NAME="" included). */
struct wanted {
    char **names;
    char **values;
    int count;
    int oom;
};

static void take_value(const char *name, const char *value, void *arg)
{
    struct wanted *w = arg;
    for (int i = 0; i < w->count; i++) {
        if (strcmp(w->names[i], name) != 0) continue;
        char *copy = strdup(value);
        if (!copy) {
            w->oom = 1;
            return;
        }
        free(w->values[i]);
        w->values[i] = copy;
    }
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
    struct wanted w = { argv + first, NULL, argc - first, 0 };
    if (w.count < 1) {
        usage();
        return 2;
    }
    for (int i = 0; i < w.count; i++) {
        if (!conf_valid_key(w.names[i])) {
            fprintf(stderr, "locachy-config: invalid name: %s\n", w.names[i]);
            return 2;
        }
    }
    w.values = calloc((size_t)w.count, sizeof *w.values);
    if (!w.values) {
        perror("locachy-config");
        return 1;
    }
    rc_read(take_value, &w); /* -1: no rc.conf, so nothing is set */
    int status = 0;
    if (w.oom) {
        perror("locachy-config");
        status = 1;
    }
    for (int i = 0; i < w.count && !w.oom; i++) {
        const char *value = w.values[i] ? w.values[i] : fallback;
        if (value) {
            printf("%s=%s\n", w.names[i], value);
        } else if (w.count == 1) {
            status = 1;
        }
    }
    for (int i = 0; i < w.count; i++) free(w.values[i]);
    free(w.values);
    if (fflush(stdout) != 0) {
        perror("locachy-config");
        return 1;
    }
    return status;
}

static int apply(const char *path, int argc, char **argv)
{
    struct conf_change *changes;
    int count = 0;
    for (int i = 0; i < argc; ) {
        if (!strcmp(argv[i], "set")) {
            if (++i >= argc || i + 1 >= argc) { errno = EINVAL; return -1; }
            i += 2; count++;
        } else if (!strcmp(argv[i], "unset")) {
            if (++i >= argc) { errno = EINVAL; return -1; }
            i++; count++;
        } else {
            errno = EINVAL;
            return -1;
        }
    }
    if (!count) { errno = EINVAL; return -1; }
    changes = calloc((size_t)count, sizeof *changes);
    if (!changes) return -1;
    int n = 0;
    for (int i = 0; i < argc; ) {
        if (!strcmp(argv[i], "set")) {
            changes[n].name = argv[++i];
            changes[n++].value = argv[++i];
        } else {
            changes[n].name = argv[++i];
            changes[n++].value = NULL;
        }
        i++;
    }
    for (int i = 0; i < count; i++) {
        if (!conf_valid_key(changes[i].name)) {
            free(changes);
            errno = EINVAL;
            return -1;
        }
    }
    int result = conf_update(path, changes, (size_t)count);
    free(changes);
    return result;
}

struct internal_pick {
    char name[64];
    int found;
};

static int pick_internal(const char *entry, const char *name, void *arg)
{
    (void)entry;
    struct internal_pick *p = arg;
    if (!monitor_internal(name)) return 0;
    base_copy_z(p->name, sizeof p->name, name);
    p->found = 1;
    return 1;
}

/* monitor panel: "T W H" for CONNECTOR, or the connected internal screen.
 * T is the turn it is shown with (monitor_transform: a saved profile set,
 * monitors.conf, else the kernel's panel orientation; 0..3); W x H its current
 * mode as DRM reports it, unturned (else the preferred one; 0 0 when unread):
 * what a touch tool needs to scale and turn the touches of its panel. */
static int monitor_panel_cmd(int argc, char **argv)
{
    if (argc > 1) {
        usage();
        return 2;
    }
    const char *connector = NULL;
    struct internal_pick pick = { { 0 }, 0 };
    if (argc == 1) {
        connector = argv[0];
        if (!connector[0] || strchr(connector, '/') || strpbrk(connector, " \t\r\n")) {
            fprintf(stderr, "locachy-config: invalid connector: %s\n", connector);
            return 2;
        }
    } else {
        drm_connected_each(CONFIG_DRM_SYSFS, NULL, pick_internal, &pick);
        if (!pick.found) return 1;
        connector = pick.name;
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
    if (argc < 4 || !strcmp(argv[1], "--help")) {
        usage();
        return 2;
    }
    if (!strcmp(argv[1], "rc")) {
        if (argc < 4) { usage(); return 2; }
        path = CONFIG_RC_PATH;
        first = 2;
    } else if (!strcmp(argv[1], "container") && argc >= 5 && base_valid_app_name(argv[2], 0)) {
        if (snprintf(container, sizeof container, "%s/%s.conf", CONFIG_CONTAINER_DIR, argv[2]) >= (int)sizeof container) {
            fprintf(stderr, "locachy-config: container name is too long\n");
            return 2;
        }
        path = container;
        first = 3;
    } else {
        usage();
        return 2;
    }
    if (apply(path, argc - first, argv + first) < 0) {
        perror("locachy-config");
        return 1;
    }
    return 0;
}
