/* How an update takes effect (update-state.h): the state file process 1
 * writes, read, and put into words for the top bar, home and packages. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "base.h"
#include "update-state.h"

const char *const base_update_step_names[] = {
    [UPDATE_IDLE] = "idle", [UPDATE_SERVICES] = "services", [UPDATE_WAITING_INIT] = "waiting_init",
    [UPDATE_WAITING_RESTART] = "waiting_restart", [UPDATE_SWAPPING] = "swapping", [UPDATE_FAILED] = "failed",
};

static void take(const char *key, const char *value, void *arg)
{
    struct update_state *s = arg;
    const struct { const char *key; char *out; size_t size; } fields[] = {
        { "state", s->state, sizeof s->state }, { "restarted", s->restarted, sizeof s->restarted },
        { "stale_programs", s->stale_programs, sizeof s->stale_programs }, { "kernel", s->kernel, sizeof s->kernel },
        { "restart_why", s->restart_why, sizeof s->restart_why }, { "method", s->method, sizeof s->method },
        { "method_reason", s->method_reason, sizeof s->method_reason },
        { "blockers", s->blockers, sizeof s->blockers }, { "error", s->error, sizeof s->error },
    };
    for (size_t i = 0; i < sizeof fields / sizeof *fields; i++)
        if (!strcmp(key, fields[i].key)) { base_copy_z(fields[i].out, fields[i].size, value); break; }
    /* Count whole items before truncation; words() formats the same list grammar. */
    int *count = !strcmp(key, "blockers") ? &s->nblockers : !strcmp(key, "stale_programs") ? &s->nstale : NULL;
    if (count) {
        *count = 0;
        for (const char *p = value; *(p += strspn(p, ",")); p += strcspn(p, ",")) (*count)++;
    }
}

int base_update_state(const char *path, struct update_state *out)
{
    struct stat st;
    memset(out, 0, sizeof *out);
    if (stat(path, &st) != 0 || conf_kv_read(path, take, out) < 0) {
        int error = errno;
        memset(out, 0, sizeof *out);
        if (error == ENOENT) return 0; /* not written yet, or replaced between the two looks */
        out->step = UPDATE_UNREADABLE;
        errno = error;
        return -1;
    }
    out->written = st.st_mtim;
    for (int i = UPDATE_IDLE; i <= UPDATE_FAILED; i++)
        if (!strcmp(out->state, base_update_step_names[i])) out->step = (enum update_step)i;
    if (out->step == UPDATE_NONE) {
        out->step = UPDATE_UNREADABLE;
        errno = EBADMSG;
        return -1;
    }
    if (out->step == UPDATE_WAITING_INIT || out->step == UPDATE_WAITING_RESTART) {
        char policy[16];
        out->manual = rc_get("update_apply", policy, sizeof policy) &&
                      (!strcmp(policy, "services") || !strcmp(policy, "off"));
    }
    return 1;
}

void base_update_badge(const struct update_state *s, char *top, size_t tsize, char *detail, size_t dsize)
{
    char count[48];
    const char *d = count;
    switch (s->step) {
    case UPDATE_SERVICES:
        /* TRANSLATORS: top bar, under "Update": programs still on the old version; keep short. */
        if (s->nstale) snprintf(count, sizeof count, P_("%d to reopen", "%d to reopen", (unsigned long)s->nstale), s->nstale);
        /* TRANSLATORS: top bar, under "Update"; keep short. */
        else d = C_("update", "services restarted");
        break;
    case UPDATE_WAITING_INIT:
    case UPDATE_WAITING_RESTART:
        /* TRANSLATORS: top bar, under "Update": automatic restart is off; keep short. */
        if (s->manual) d = C_("update", "at next restart");
        /* TRANSLATORS: top bar, under "Update": how many things it waits for; keep short. */
        else if (s->nblockers) snprintf(count, sizeof count, P_("waiting for %d", "waiting for %d", (unsigned long)s->nblockers), s->nblockers);
        /* TRANSLATORS: top bar, under "Update"; keep short. */
        else d = C_("update", "pending");
        break;
    /* TRANSLATORS: top bar, under "Update"; keep short. */
    case UPDATE_SWAPPING: d = C_("update", "switching"); break;
    /* TRANSLATORS: top bar, under "Update"; keep short. */
    case UPDATE_FAILED: d = C_("update", "failed"); break;
    /* TRANSLATORS: top bar, under "Update": its state file says nothing known; keep short. */
    case UPDATE_UNREADABLE: d = C_("update", "state unknown"); break;
    default:
        base_copy_z(top, tsize, "");
        base_copy_z(detail, dsize, "");
        return;
    }
    /* TRANSLATORS: top bar block title while an update takes effect; keep very short. */
    base_copy_z(top, tsize, C_("panel", "Update"));
    base_copy_z(detail, dsize, d);
}

/* Render each nonempty item; blocker kinds become localized text. */
static void words(const char *list, int blockers, char *out, size_t size)
{
    static const struct { const char *kind, *named, *bare; } kinds[] = {
        { "job", N_("system job %s"), N_("a system job") },
        { "handover", N_("screen handover (%s)"), N_("a screen handover") },
        { "lock", N_("lock screen (%s)"), N_("the lock screen") },
        { "program", N_("program %s"), N_("a program") },
        { "container", N_("container %s"), N_("a container") },
        { "ssh", N_("SSH session (%s)"), N_("an SSH session") },
        { "compute", N_("compute environment %s"), N_("a compute environment") },
    };
    size_t used = 0;
    out[0] = '\0';
    for (const char *p = list; used + 1 < size && *(p += strspn(p, ","));) {
        size_t len = strcspn(p, ",");
        char entry[256], word[320];
        snprintf(entry, sizeof entry, "%.*s", (int)len, p);
        p += len;
        base_copy_z(word, sizeof word, entry);
        char *name = blockers ? strchr(entry, ':') : NULL;
        if (name) *name++ = '\0';
        for (size_t i = 0; name && i < sizeof kinds / sizeof *kinds; i++) {
            if (strcmp(entry, kinds[i].kind)) continue;
            if (*name) snprintf(word, sizeof word, _(kinds[i].named), name);
            else base_copy_z(word, sizeof word, _(kinds[i].bare));
            break;
        }
        int n = snprintf(out + used, size - used, "%s%s", used ? ", " : "", word);
        if (n < 0 || (size_t)n >= size - used) break;
        used += (size_t)n;
    }
}

void base_update_line(const struct update_state *s, char *out, size_t size)
{
    char a[1200], b[1200], what[300], how[320];
    base_copy_z(out, size, "");
    switch (s->step) {
    case UPDATE_SERVICES:
        words(s->restarted, 0, a, sizeof a);
        words(s->stale_programs, 0, b, sizeof b);
        if (a[0] && b[0]) snprintf(out, size, _("Update: services restarted (%s). Still on the old version until reopened: %s."), a, b);
        else if (a[0]) snprintf(out, size, _("Update: services restarted (%s)."), a);
        else if (b[0]) snprintf(out, size, _("Update: still on the old version until reopened: %s."), b);
        else base_copy_z(out, size, _("Update: services restarted."));
        return;
    case UPDATE_WAITING_INIT:
        words(s->blockers, 1, b, sizeof b);
        if (s->manual)
            base_copy_z(out, size, _("Update: a new process 1 is installed; it takes effect when you restart "
                                     "(automatic restart is off: Settings, Software Update)."));
        else if (b[0]) snprintf(out, size, _("Update: process 1 is replaced in place once these end; nothing closes. Waiting for: %s."), b);
        else base_copy_z(out, size, _("Update: process 1 is replaced in place; nothing closes."));
        return;
    case UPDATE_WAITING_RESTART:
    case UPDATE_SWAPPING: {
        char running[64], installed[64];
        /* restart_why names the reason; kernel= only details a kernel change. */
        if (!strncmp(s->restart_why, "service:", 8) && s->restart_why[8])
            snprintf(what, sizeof what, _("service %s changed (it does not restart while you work)"), s->restart_why + 8);
        else if (s->kernel[0] && sscanf(s->kernel, "%63s %63s", running, installed) == 2)
            snprintf(what, sizeof what, _("kernel %s installed (running %s)"), installed, running);
        else if (s->kernel[0] || !strcmp(s->restart_why, "kernel"))
            base_copy_z(what, sizeof what, _("a new kernel is installed"));
        else what[0] = '\0';
        if (!strcmp(s->method, "kexec")) base_copy_z(how, sizeof how, _("a fast switch"));
        else if (strcmp(s->method, "reboot")) base_copy_z(how, sizeof how, _("a restart"));
        else if (s->method_reason[0]) snprintf(how, sizeof how, _("a full restart (%s)"), s->method_reason);
        else base_copy_z(how, sizeof how, _("a full restart"));
        if (s->step == UPDATE_SWAPPING) {
            if (what[0]) snprintf(out, size, _("Update: restarting now, by %s."), how);
            else base_copy_z(out, size, _("Update: replacing process 1 in place now; nothing closes."));
            return;
        }
        if (!what[0]) base_copy_z(what, sizeof what, _("a restart is needed"));
        words(s->blockers, 1, b, sizeof b);
        if (s->manual)
            snprintf(out, size, _("Update: %s; it takes effect when you restart (automatic restart is off: "
                                  "Settings, Software Update)."), what);
        else if (b[0]) snprintf(out, size, _("Update: %s; %s once nothing of yours is open. Waiting for: %s."), what, how, b);
        else snprintf(out, size, _("Update: %s; %s as soon as nothing of yours is open."), what, how);
        return;
    }
    case UPDATE_FAILED:
        if (s->error[0]) snprintf(out, size, _("Update failed: %s"), s->error);
        else base_copy_z(out, size, _("Update failed; no reason was recorded."));
        return;
    case UPDATE_UNREADABLE:
        if (s->state[0]) snprintf(out, size, _("Update state unknown: \"%s\" is not a state this version knows."), s->state);
        else base_copy_z(out, size, _("Update state unknown: its file has no state line or cannot be read."));
        return;
    default:
        return;
    }
}
