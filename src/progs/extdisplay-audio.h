/*
 * The sound of a view (extdisplay-sender.c): what this computer plays, for the
 * computer that shows its picture, from the host's PipeWire (tools/AUDIO.md).
 *
 * The default output is what is sent, whichever that is at the time; this
 * computer's volume and mute do not change what the viewer gets of it. With
 * only, the default output is one of this program's own while the sound is
 * open: the speakers have nothing to play, and the volume keys, the Control
 * Center and Steam's slider set what the viewer gets. It begins at 100% each
 * time, and this computer's own levels stay as they were. Nothing of it is
 * stored: when the sound is closed, or this program is killed, WirePlumber
 * goes back to the output it had.
 *
 * All calls are for one thread, the one that opened it; none of them waits.
 */
#ifndef LOCACHY_EXTDISPLAY_AUDIO_H
#define LOCACHY_EXTDISPLAY_AUDIO_H

#include <stddef.h>
#include <sys/types.h>

/* A message: EXTDISPLAY_SOUND_MAGIC, the position of its first frame (uint32,
 * big-endian), then its frames, EXTDISPLAY_SOUND_FORMAT. The position counts
 * the frames of a clock that began when the sound was opened and does not stop
 * while nothing plays (nothing is sent then): a message that does not begin
 * where the last one ended comes after a silence, or after sound that was
 * dropped because nobody had taken it in time. */
enum {
    EXTDISPLAY_AUDIO_RATE = 48000,
    EXTDISPLAY_AUDIO_HEADER = 8,
    EXTDISPLAY_AUDIO_FRAME = 4,    /* bytes: two channels of 16 bits */
    EXTDISPLAY_AUDIO_FRAMES = 128, /* a message's at most: 2.7 ms */
    EXTDISPLAY_AUDIO_MAX = EXTDISPLAY_AUDIO_HEADER + EXTDISPLAY_AUDIO_FRAMES * EXTDISPLAY_AUDIO_FRAME,
};

struct extdisplay_audio;
/* only: this computer's speakers are silent meanwhile. NULL with errno and a line in the log. */
struct extdisplay_audio *extdisplay_audio_open(int only);
/* Readable: sound waits, or it ended. The same descriptor until take has returned -1. */
int extdisplay_audio_fd(struct extdisplay_audio *);
/* The next message, header included, into out (size: at least EXTDISPLAY_AUDIO_MAX):
 * its length, 0 none yet, -1 the sound has ended (the log says why; close it). */
ssize_t extdisplay_audio_take(struct extdisplay_audio *, unsigned char *out, size_t size);
void extdisplay_audio_close(struct extdisplay_audio *);

#endif
