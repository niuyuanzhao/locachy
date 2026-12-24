# Native direct-program screens

[中文](MULTI-OUTPUT.zh.md)

Process 1 gives each direct program a DRM lease for the outputs it owns. The
lock owns every available output while locked. Its authentication session and
password buffer are shared; multiple displays do not create additional PAM
transactions or independent unlock states.

`screen_extended(1)` opts into the existing per-output native canvases. Select
an output with `screen_output_select` before laying out text: its row count,
column count, pixel dimensions and font scale then describe that output.
Programs that do not opt in retain the fitted, aspect-preserving mirrored
canvas. Failure to enable native canvases keeps that mirrored mode.

## Between two programs

The screen stays on, in the same mode, when it goes from one program to the
next. What the last program showed stays until the next one has painted
something (its first `screen_flush`); process 1 shows nothing in between.
A program that gives the screen back, or ends by itself, drops its
framebuffers with `DRM_IOCTL_MODE_CLOSEFB` (Linux 6.8), which leaves the
picture where it is. An older kernel removes them (`RMFB`): the screen then
goes dark at every change, and the log says so once.

Process 1 shows a page of its own only

- on a screen no program has: what it waits for or asks (`LOCachy: starting`,
  a restart question, a shutdown that waits for a system job);
- when it locks: at once on every screen, each as its program gives it back or
  is cut off after 500 ms, before the lock program gets any. So nothing of the
  session is on a screen while the lock starts, or when the lock program ends
  without unlocking. If a screen does not take the page, it is turned off;
- before a compositor that runs for one program (`locachy-seat`, but not the
  shared desktop): it becomes DRM master and could read what is on the screen.

The screen still goes off and on again after a program that crashed or was
killed from outside, or a compositor that was ended: the kernel removes the
framebuffers of a file that is closed. A compositor that sets a mode of its own
causes a mode set too.

A display event (a kernel uevent of any DRM device, or lost events, when so
many came that the kernel dropped some) makes process 1 compare the connected
outputs and their modes on its card with those in use, once a second at most.
If they are the same, no program loses the screen or the keyboard. If they
differ, all of them give the screens back, only the outputs that changed are set
up again, and the programs get the screens again. The log has a line for each
look, ten a minute at most: `init: outputs: EVENT: the outputs are the same`, or
`screen: the outputs are set up again: DP-3 came` and `init: outputs: EVENT:
refreshed, 2 screens`.

A program that does not give its lease back within 500 ms loses the screen, and
nothing else (a compositor is DRM master, which cannot be taken from it: one
that does not let go is ended). It gets a new lease as soon as it is to have the screen again,
and one that has only just started waits for that. A program that can show
nothing on its lease tells process 1 (`take-failed`). Process 1 then shows its
page and gives the program the screen again, every second at first and every
five seconds after a while.

## Lock

The lock lays out the same clock, password prompt, device status and failure
on each native canvas. Short screens remove decorative gaps, then the clock,
date or user label as necessary; the password/error and footer stay separate.
Every pixel of each canvas is cleared, including pixels outside whole text
cells. A new lease (`K_SHOWN`) redraws without clearing the typed password or
restarting authentication. Topology changes do not authenticate or unlock.

## Files

Files has one browser state (tabs, folder contents, selection and operations)
with a native layout on each output, not one first-output screenshot scaled
onto all screens. Auxiliary drawing preserves the active output's scroll
alignment and pending follow-selection request. The input output is drawn
last so the shared hit map names its actual file tiles and buttons.

A pointer event selects its output and rebuilds that output's layout before
hit testing. Desktop logical pixels are converted to local native pixels for
rubberband selection and drag placement. An item drag may move to another
output; a rubberband anchor belongs to its original grid and is cancelled on
crossing. Output/mode/scale changes cancel pixel-dependent drag and pull state,
not the folder or selection. Dialogs remain on the output that opened them;
clicking another output cannot accept their buttons by matching coordinates.

Files temporarily enables native layouts and restores the caller's previous
screen mode and target on exit. This includes file pickers called by settings,
packages or a program owning only one output. Home no longer switches files
back to a first-output mirrored canvas.

## Checks

- `tools/test-lock-layout.c`: two independently sized canvases, compact large
  text, portrait-sized output, removal/reappearance with one auth state, and
  mirrored fallback. No PAM, DRM device or live lock is used.
- `tools/test-screen-mirror.c`: process 1 and programs in turn on a card that
  records what its CRTCs show: no CRTC turned off and no mode set between them,
  the page on a lock, outputs that come and go, a kernel without `CLOSEFB`.
- `tools/test-init-screen.c`: when process 1 shows its page, and which display
  events take the screen and the keyboard.
- `tools/test-lock.c`: private PAM services retain password, fingerprint,
  face-idle and clear/failed-password behavior.
- `tools/test-files.sh`: browser/file operations plus native mixed-size cell
  layouts, output-local hit testing and scaled pointer conversion, rubberband
  crossing, real browse-loop `K_SHOWN` handling and mirror/native transitions;
  plain and AddressSanitizer/UndefinedBehaviorSanitizer builds.
