#ifndef LOCACHY_EXTDISPLAY_UPDATE_H
#define LOCACHY_EXTDISPLAY_UPDATE_H

#include <sys/types.h>

#define EXTDISPLAY_UPDATE_RELOAD "reload"

/* Fork the update session, consuming stream on success or failure. Returns
 * a PID and a SEQPACKET fd: the child can send only EXTDISPLAY_UPDATE_RELOAD.
 * Closing notify stops the agent, never the jobs it submitted. */
pid_t extdisplay_update_spawn(int stream, int *notify);

#endif
