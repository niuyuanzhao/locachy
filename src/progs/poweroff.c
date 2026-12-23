/* One CLI installed as poweroff and reboot. All four signals ask PID 1
 * for a clean shutdown; only the immediate ones skip its wait for jobs. */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "base.h"
#include "jobs.h"

int main(int argc, char **argv)
{
    const char *name = strrchr(argv[0], '/');
    name = name ? name + 1 : argv[0];
    int reboot = strcmp(name, "reboot") == 0;
    if (!reboot && strcmp(name, "poweroff")) return 2;
    int force = argc == 2 && (!strcmp(argv[1], "--force") || !strcmp(argv[1], "-f"));
    if (!force && argc != 1 && !(argc == 2 && !argv[1][0])) {
        fprintf(stderr, _("usage: %s [--force]\n"), name);
        return 2;
    }
    if (getuid() != 0) {
        const char *path = reboot ? "/usr/local/bin/reboot" : "/usr/local/bin/poweroff";
        execlp("sudo", "sudo", path, argv[1], (char *)NULL);
        perror("sudo");
        return 1;
    }
    int sig = reboot ? (force ? SIG_REBOOT_NOW : SIGTERM) : (force ? SIG_POWEROFF_NOW : SIGUSR2);
    if (force) {
        fputs(reboot ? _("reboot: immediate reboot requested.\n") : _("poweroff: immediate power off requested.\n"), stderr);
    } else {
        int id, n = jobs_running_cgroups_at(JOBS_CGROUP, -1, &id);
        if (id > 0) {
            char kind[32];
            jobs_read_kind_at(JOBS_DIR, id, kind, sizeof kind);
            fprintf(stderr, _("%s: queued; init will wait for job %d%s%s%s (use %s --force to continue now).\n"),
                    name, id, kind[0] ? " (" : "", kind, kind[0] ? ")" : "", name);
        } else if (n < 0) {
            fprintf(stderr, _("%s: requested; cannot check active jobs: %s.\n"), name, strerror(errno));
        } else {
            fprintf(stderr, _("%s: requested.\n"), name);
        }
    }
    if (kill(1, sig) == 0) return 0;
    perror(name);
    return 1;
}
