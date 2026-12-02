/* The app lifecycle states (app-state.h): the one table of the states a row
 * of base_apps can be in, and their labels as shown. It needs nothing else,
 * so the programs that show app states link nothing of the control channel
 * for it. */
#include <string.h>

#include "base.h"

/* The app lifecycle states: the one table, marked for translation. */
static const char *app_state_known(const char *state)
{
    static const char *const states[] = {
        N_("closed"), N_("starting"), N_("opening"), N_("running"),
        N_("freezing"), N_("frozen"), N_("stopping"), N_("failed"),
    };
    for (size_t i = 0; state && i < sizeof states / sizeof *states; i++) {
        if (strcmp(state, states[i]) == 0) return states[i];
    }
    return NULL;
}

int base_app_state_valid(const char *state)
{
    return app_state_known(state) != NULL;
}

const char *base_app_state_label(const char *state)
{
    const char *known = app_state_known(state);
    return known ? _(known) : state;
}
