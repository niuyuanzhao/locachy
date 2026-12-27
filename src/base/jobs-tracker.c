/* The one job a front end follows, over jobs.h's queries: a file of its own,
 * so that the front ends' tests can stand in for the queue. */
#include <string.h>

#include "base.h"
#include "jobs.h"

int jobs_tracker_submit(struct jobs_tracker *t, const char *kind, const char *const args[], char *why, size_t size)
{
    int id, position;
    if (jobs_submit(kind, args, &id, &position, why, size) < 0) return -1;
    t->watch.id = id;
    t->watch.next = 0;
    t->row = (struct jobs_row){ .id = id, .position = position };
    base_copy_z(t->row.kind, sizeof t->row.kind, kind);
    base_copy_z(t->row.state, sizeof t->row.state, position ? "queued" : "running");
    return 0;
}

int jobs_tracker_step(struct jobs_tracker *t, double now, unsigned attach_policy, struct jobs_watch_event *event)
{
    struct jobs_watch_event local;
    if (!event) event = &local;
    int r = jobs_watch_step(&t->watch, now, attach_policy, event);
    if (r > 0) t->row = event->row;
    return r;
}
