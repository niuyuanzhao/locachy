# Audio stack and native mixer

[中文](AUDIO.zh.md)

LOCachy runs an optional host audio stack built on PipeWire, WirePlumber and
`pipewire-pulse`, paired with its own native mixer (`/usr/local/bin/mixer`).

## Audio service (`audio-client`)

When the `audio` module is enabled (`/etc/locachy/rc.conf` sets
`service_audio="/usr/local/lib/locachy/audio-client"` and
`program_mixer="/usr/local/bin/mixer"`), process 1 starts `audio-client`.
Because LOCachy has no systemd, `audio-client` runs the three daemons directly
as the dedicated system user `pipewire` (supplementary group `audio`,
`--no-new-privs`, ambient `CAP_SYS_NICE` only for real-time scheduling, and a
clean environment):

- **PipeWire** (`/usr/bin/pipewire`, `PIPEWIRE_RUNTIME_DIR=/run/pipewire`):
  creates the native sockets defined in
  `/etc/pipewire/pipewire.conf.d/50-locachy-sockets.conf`:
  - `/run/pipewire/pipewire-0` (`0660`, `"default"` access) — host programs
    connect through the symlink `/run/user/0/pipewire-0 → /run/pipewire/pipewire-0`,
    which `locachy-bar` and the base status helpers also use to detect that the
    audio service is up.
  - `/run/pipewire/pipewire-0-manager` (`0600`, `"unrestricted"` access) —
    used by WirePlumber and `wpctl`.
  - `/run/pipewire/host/pipewire-0` (`0660`, `"default"` access) — host-tier
    socket directory.
  - `/run/pipewire/restricted/pipewire-0` (`0666`, `"restricted"` access) —
    the compatibility endpoint for managed real-system apps and VM audio.
  - `/run/pipewire/isolated/pipewire-0` and `/run/pipewire/playback/pipewire-0`
    (both `0666`) — isolated apps with recording or with playback only.
- **WirePlumber** (`/usr/bin/wireplumber -p main-systemwide`, state in
  `/var/lib/locachy/audio/wireplumber`): waits for `udevd` sound-card
  enumeration, manages device profiles and default nodes, and enforces
  `/etc/wireplumber/wireplumber.conf.d/50-locachy-access.conf`.
- **pipewire-pulse** (`/usr/bin/pipewire-pulse`,
  `PULSE_RUNTIME_PATH=/run/pulse`, configured by
  `/etc/pipewire/pipewire-pulse.conf.d/50-locachy-pulse.conf`): exposes
  `/run/pulse/host/native` and separate `native` sockets in `restricted/`,
  `isolated/` and `playback/`
  (`client.access = "restricted"`, `pulse.allow-module-loading = false`).
  Root's PulseAudio clients (libcanberra, which plays the volume change sound)
  connect through the symlink `/run/user/0/pulse/native → /run/pulse/host/native`,
  where libpulse looks for the server.

### A card is set up before it is used

The kernel leaves some cards with every route switched off: no output or input
of such a card can be opened, and WirePlumber then has only `Dummy Output`.
The sequence that switches the routes on is in the card's ALSA profile (UCM,
`alsa-ucm-conf`, `BootSequence`), and PipeWire does not run it. `alsa-utils`
does, as in other distributions: its udev rule (`90-alsa-restore.rules`) runs
`alsactl restore` for each card that appears, at the start and when it is
plugged in, before WirePlumber hears of the card. LOCachy saves no mixer state
of its own (`alsactl store`), so this sets the profile's, or ALSA's, default
values each time; WirePlumber then applies the volumes it has saved.

A card that is set up again while it is in use loses its levels, and one that
WirePlumber finds closed is taken for unusable. So the order is fixed:

- `udev-client` alone announces devices, each once as new. When the service
  starts again, a device it knows already is announced as changed.
- `audio-client` waits until udev has done with every card there is
  (`udevadm wait`), or the card is gone, and starts the servers then.
- A WirePlumber that ends switches the routes off that it had in use. Before
  the next one starts, `audio-client` runs `alsactl restore` itself.

### Host vs. container audio boundary

`/run/pipewire` is `2710` owned by `pipewire:root` and `/run/pulse` is `0700`
owned by `pipewire:pipewire`, so only the audio daemons and root can traverse
them; the first also lets in a root program that gave up its capabilities, as
the one that sends this computer's screen and sound does. Application containers never
see the raw ALSA devices or the host/manager sockets: `locachy-app` bind-mounts
only the two socket directories for the chosen tier (binding the
directory rather than the socket file ensures restarted audio daemons remain
reachable to running containers).

Under `50-locachy-access.conf`, restricted clients get `rx` (read and execute
only). Apps with recording allowed can play and record, but cannot change
hardware profiles, alter default devices, modify another client's stream, write
metadata or load/unload PulseAudio modules. Host programs — including
`/usr/local/bin/mixer` — connect with `"default"` access through
`/run/user/0/pipewire-0` and can manage devices, streams, defaults and card
profiles.

**Microphone** in Packages → Containers writes `microphone="0"` (playback
only) or `"1"`. Existing apps without the key retain recording. With it off,
WirePlumber denies direct graph links and its own capture links; PipeWire's
Pulse listener additionally refuses record streams. The launcher never binds
a capture-capable socket as a fallback. If its audio service is unavailable
or older than PipeWire 1.6.12 or WirePlumber 0.5.21, no app of its own gets sound,
and its log and the system log say so. Camera access comes from the device
nodes controlled by **Camera**. Host programs and VM audio do not use this switch.

**Screen sharing** uses a separate native PipeWire connection. The desktop
portal receives a snapshot of video nodes published by its own trusted backend
only after a person picks a screen. Ordinary sound connections do not see
those nodes. The granted snapshot cannot grow after the portal hands the
connection to the app. WirePlumber lets the trusted producer see only the
matching reader's node when linking them, without granting either client
access to arbitrary links. Closing the session removes the capture node. If
PipeWire restarts, the launcher republishes the listener, and the next
sharing request asks the person to choose again.

## Shared PipeWire base engine and Control Center audio

`/usr/local/bin/mixer`, the shared Control Center (`base/control-center.c`) and
the top bar (`base/status.c`, `locachy-bar`) share one PipeWire client engine
in the base library (`base/audio.c`, compiled when `CONFIG_PIPEWIRE` is
enabled):

- **Control Center audio section:** the volume slider and **`[Mute]`**
  button, and beneath them, when there is more than one output, a dropdown
  showing the current output. Opening it lists the outputs (up to 8), the
  current one highlighted; choosing one, the current one included, makes it the
  default output, closes the list and plays the volume change sound on it
  (below). With a single output the dropdown is not shown and the header names
  that output. As in GNOME's output menu, an output whose port is unplugged (an
  HDMI or DisplayPort output with no monitor, headphones not plugged in) is left
  out unless it is the current one. Outputs are named port first, then the
  card, as GNOME and plasma-pa name them: `HDMI / DisplayPort 2 Output (Built-in
  Audio)`, so the outputs of one card stay apart in a narrow row. Volume, mute and default-output selection talk directly to PipeWire
  without spawning `wpctl`. The full L → R speaker test and the live microphone
  level check stay in the native mixer (`/usr/local/bin/mixer`, see below).
- **Event-driven and on-demand connections:** `locachy-bar` keeps an
  event-driven PipeWire loop integrated into its `poll` loop with zero periodic
  `wpctl` polling. Direct KMS framebuffer programs hold the same connection, in
  the same wait as their input, while their top bar is on the screen, and drop it
  when another program takes the screen: the bar and the Control Center show a
  volume change as PipeWire reports it.
- **`wpctl` fallback:** process 1 (a static musl binary, without `libpipewire`)
  runs `wpctl` for the volume and mute keys. Nothing else falls back to it: a
  build without `libpipewire` shows no volume.

### Volume change sound

As KDE Plasma's volume applet (plasma-pa) does, a short sound confirms a volume
change on the output it applies to: the XDG sound theme's `audio-volume-change`
event, played through libcanberra (its PulseAudio driver; `libcanberra` and the
default theme, `sound-theme-freedesktop`, come with the `audio` module) on that
output. It plays when:

- a volume key (`key_volume_up`, `key_volume_down`) changes the volume;
- the mute key (`key_volume_mute`) unmutes the output;
- the Control Center's volume slider is released after a drag, or its − / +
  buttons step the volume;
- an output is chosen in the Control Center's output dropdown.

**Settings → Connected Devices → Sound → Volume change sound** turns it on or
off: `volume_feedback` in `/etc/locachy/rc.conf`, `"1"` (on) by default, `"0"`
off; a missing key counts as on. It is Plasma's "Play audio feedback when
changing volume" (`AudioFeedback`, on by default). Process 1's `wpctl`
fallback changes the volume without the sound.

## Native mixer (`/usr/local/bin/mixer`)

`mixer` is a direct base-library program linked against `libpipewire` and the
shared LOCachy UI stack. It runs identically on the direct KMS framebuffer, as
a single managed Wayland window (`LOCACHY_BACKEND=wayland`, [WINDOWS.md](WINDOWS.md)),
and over SSH or a local PTY (`LOCACHY_BACKEND=tty`, [SSH-TUI.md](SSH-TUI.md)).
It requires no terminal emulator wrapper or external TUI mixer package.

### Opening the mixer

- **Home:** choose **Mixer** under **System and hardware**.
- **Top bar:** middle-click the **Volume** status block, or open **Control
  Center** (`Ctrl` or left-click Volume) and choose **Mixer**.
- **Global search:** open Search (`Super+Space` by default) and run **Mixer**.
- **SSH / terminal:** run `mixer` (or `/usr/local/bin/mixer`).

Only one managed mixer window opens on the shared display; requesting it again
raises the existing window.

### Layout and tabs

A summary header at the top always shows the active default output and input
with their current volume and mute state, plus the connection status. Five tabs
group the live PipeWire graph:

1. **Outputs** — hardware and virtual audio sinks (speakers, headphones, HDMI,
   Bluetooth outputs). The current default sink carries a `[DEFAULT]` badge.
2. **Inputs** — audio sources (built-in microphones, headset mics, USB inputs).
   The current default source carries a `[DEFAULT]` badge.
3. **Playback** — active playback streams from host programs and containers,
   showing each stream's current output target.
4. **Recording** — active capture streams, showing each stream's current input
   source.
5. **Profiles** — audio cards and their available hardware profiles (such as
   Analog Stereo Duplex, HDMI/DisplayPort outputs, or Bluetooth A2DP / HSP/HFP).

Pressing `Enter` acts according to the active tab:

- On **Outputs** or **Inputs**: sets the selected device as the system default.
- On **Playback** or **Recording**: opens a target picker to reroute that
  stream to a different sink or source.
- On **Profiles**: opens a profile picker to switch the selected card's active
  profile.

### Built-in speaker test and microphone check

- **L → R stereo speaker test (`t` on Outputs):** plays a short left-channel
  then right-channel test tone to the selected output so you can confirm wiring,
  channel balance and mute state without external audio files.
- **Live microphone level check (`t` on Inputs):** opens a live capture stream
  on the selected input and draws a real-time input level meter so you can check
  gain, mute state and microphone selection in place.

Press `t` again, or `Esc` / `q`, to stop the active test or level check.

### Keys and pointer controls

`mixer` follows the shared LOCachy action table (`base/key-action.c`,
[KEYS.md](KEYS.md)):

| Input | Action |
|---|---|
| `Up` / `Down`, `PgUp` / `PgDn`, `Home` / `End`, wheel | Move selection in the current list or picker |
| `Left` / `Right` | Adjust selected volume by ±5% |
| `Shift+Left` / `Shift+Right` | Fine-adjust selected volume by ±1% |
| Click or drag on volume bar | Jump to or scrub the volume level directly |
| `m` or `Space` | Toggle mute on the selected device or stream |
| `Enter` | Set default output/input, reroute playback/recording stream, or pick card profile |
| `Tab` / `Ctrl+Tab` / `1`–`5` | Switch between Outputs, Inputs, Playback, Recording and Profiles tabs (clicking a tab also switches) |
| `t` | Start or stop the L → R speaker test (Outputs) or live microphone level check (Inputs) |
| `r` or `F5` | Reconnect to PipeWire and refresh the graph |
| `Esc` or `q` | Stop an active speaker test / mic check, or close an open picker menu (never quits) |
| `Ctrl+Q` | Quit the mixer (window close button / `Alt+F4` uses the same quit path) |
| `F1` | Open the built-in help overlay |

### Event-driven idle behaviour

`mixer` integrates PipeWire's loop file descriptor (`pw_loop_get_fd()`)
directly into the base UI event loop instead of polling on a timer. When no
PipeWire graph event, input event or active audio test is running, `mixer`
blocks cleanly with zero idle wakeups.
