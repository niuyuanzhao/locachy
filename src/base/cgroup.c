/* Cgroup v2 state (base.h): the one cgroup.events reader ("populated",
 * "frozen") for process 1, the job and document services and the programs. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base.h"

/* The value of key in the cgroup.events file at events_path: 0 when the file
 * is absent or unreadable, or has no such line. */
static int cgroup_event(const char *events_path, const char *key)
{
    if (!events_path || !events_path[0]) return 0;
    size_t n = strlen(key);
    char line[128];
    int value = 0;
    FILE *in = fopen(events_path, "re");
    while (in && fgets(line, sizeof line, in)) {
        if (strncmp(line, key, n) == 0 && line[n] == ' ') value = atoi(line + n + 1);
    }
    if (in) fclose(in);
    return value;
}

int cgroup_populated(const char *events_path)
{
    return cgroup_event(events_path, "populated");
}

int cgroup_frozen(const char *events_path)
{
    return cgroup_event(events_path, "frozen");
}
