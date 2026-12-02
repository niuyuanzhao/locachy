/* The app lifecycle states (app-state.c): the one table of the states a row
 * of base_apps (base.h) can be in, and their labels as shown. */
#ifndef LOCACHY_APP_STATE_H
#define LOCACHY_APP_STATE_H

/* Whether state is one of the lifecycle states (closed, starting, opening,
 * running, freezing, frozen, stopping, failed); 1 or 0 (NULL: 0). Its label
 * as shown: translated, an unknown state as it is. */
int base_app_state_valid(const char *state);
const char *base_app_state_label(const char *state);

#endif
