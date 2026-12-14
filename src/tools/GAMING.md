# Gaming session

[中文](GAMING.zh.md)

The optional `gaming` module runs Steam Big Picture in its own full-screen `gamescope` Wayland compositor under `locachy-seat`, managed by process 1 as its own frame rather than as a window on the shared `labwc` desktop.

## What the module installs

`link/modules.json` defines `gaming` with:

- `gamescope-session-locachy`: the adapted `/usr/lib/steamos/gamescope-session` and `/usr/lib/steamos/steam-launcher` scripts.
- `gamescope`, `steam`, and `mangohud`.
- The 64-bit and 32-bit Vulkan user-space drivers for each GPU bound to a kernel driver on the machine, selected automatically from `link/gpu-drivers.json` (`vulkan` and `vulkan32`) by `locachy-pkg`.

Once `gamescope-session-locachy` is installed, `make.sh` offers `program_gaming="/usr/local/bin/locachy-seat /usr/local/lib/locachy/gaming-session"` in `/etc/locachy/rc.conf`.

## Requirements

- **Multilib repository**: `repo_multilib` must be enabled (the default unless set to `"0"` in `/etc/locachy/rc.conf` or turned off under **Settings → Software & Updates → Software Sources**). Both `steam` and the `lib32-*` Vulkan packages come from `multilib`.
- **Network namespace**: the session enters `locachy-net` and refuses to start if `/run/netns/locachy-net` is absent; it never falls back to a direct host connection.
- **Audio**: if the optional `audio` module is running, the wrapper binds `/run/pipewire/restricted` and `/run/pulse/restricted` into the session's private runtime directory. If either directory is absent, it warns on stderr and continues without that audio socket.

## Installing and starting

1. Open **Settings → Software & Updates → Optional Components** and install `gaming`.
2. Return to **Home**; `gaming` appears in the **Programs** list once the module is installed.
3. Select `gaming` to start the full-screen `gamescope` session. Process 1 manages its cgroup and seat transitions like any other frame:
   - Process 1 (at boot) and `locachy-seat` (before starting a compositor) keep `/tmp/.X11-unix` as a root-owned `01777` sticky directory, and process 1 cleans up stale X11 lock and socket files when the shared `labwc` display stops, so starting `gamescope` after `labwc` (or `labwc` after `gamescope`) does not fail on Xwayland socket permissions.
   - When an exclusive seat such as `gaming` is in front while the shared `labwc` desktop is running, process 1 suspends running desktop applications (containers and managed Wayland windows, respecting the clipboard freeze barrier, live held sessions, and non-freezing VMs, while leaving manually frozen applications untouched) and freezes `labwc` in the background with memory reclaim. Returning to the shared desktop thaws `labwc` and resumes only the applications suspended for the exclusive seat.
   - To avoid accidental exits or freezing a live Vulkan compositor during gameplay, the home key (`Super+Esc` / `key_home`) is disabled while the gaming session is in front. Leave the session in either of two ways:
   - **From Steam Big Picture's Power menu**: **Switch to Desktop** notifies the session supervisor (via the private `com.steampowered.SteamOSManager1.SessionManagement1` D-Bus service `/usr/local/lib/locachy/gaming-dbus` or `steamos-session-select`), triggers a clean `steam -shutdown`, stops `gamescope`, and returns to Home. **Shut Down** and **Restart** write the sentinel files pointed to by `STEAMOS_STEAM_SHUTDOWN_SENTINEL` and `STEAMOS_STEAM_REBOOT_SENTINEL` and exit Steam cleanly back to Home without powering off or rebooting the host.
   - **From the host**: `Super+L` (lock) and `Ctrl+Alt+Del` remain available at all times. Pressing `H` ("end session and go home") on the `Ctrl+Alt+Del` screen ends the foreground session and returns to Home if Steam or a game stops responding.

## Session isolation and device access

`link/gaming-session` runs as root inside process 1's frame cgroup under `locachy-seat`, then drops privileges to the primary user (`uid 1000`, using that account's primary gid and home from `passwd`):

- Enters `locachy-net` (`locachy-net --keep-sys`, which uses `nsenter --net` + a slave mount namespace and binds `/etc/netns/locachy-net/resolv.conf` without replacing `/sys`, preserving `/sys/fs/cgroup` and `/sys/kernel/*`) and creates a private mount namespace (`unshare --mount --propagation slave`) with a `0700` tmpfs on `/run/user/<uid>`.
- Captures root-stage and user-stage logs into `/run/locachy/gaming.log` from startup without truncating pre-user warnings, and also writes fatal/warning diagnostics to `/dev/kmsg` so early failures appear in Home's System Log (`L`).
- Transfers ownership of `SEATD_SOCK` (validated under `/run/locachy/seat-*.sock`, non-symlink) to the user (`0600`) before dropping privileges, and raises the hard and soft open-file limits to `524288`.
- Grants only the existing groups from `video`, `render`, `input`, and `pipewire` via `setpriv --reset-env`, binds default-access host audio sockets (`/run/pipewire/host` and `/run/pulse/host`, leaving container `/run/*/restricted` sockets isolated) so Steam's volume slider and output selector work, ensures `/sys/class/backlight/*/brightness` is writable by group `video` (also installed as `link/94-locachy-backlight.rules`), preserves `LANG` (from `LANG`, `rc.conf` `language=`, or `C.UTF-8`), sets `XDG_CURRENT_DESKTOP=gamescope` and `XDG_SESSION_TYPE=wayland`, grants `CAP_SYS_NICE` strictly to `gamescope` (dropped again before starting `dbus-daemon`, `gaming-dbus`, `mangoapp`, and `steam-launcher`), exports `STEAMOS_STEAM_SHUTDOWN_SENTINEL`, `STEAMOS_STEAM_REBOOT_SENTINEL`, and `LOCACHY_GAMING_SESSION_PID`, writes `$XDG_RUNTIME_DIR/gaming-session.pid` (`0600`), starts a private `dbus-daemon --session` at `$XDG_RUNTIME_DIR/bus` rather than connecting to root's bus, and runs `/usr/local/lib/locachy/gaming-dbus` on that private bus to serve `com.steampowered.SteamOSManager1.SessionManagement1` (briefly verifying it stays up / claims the bus name and warning if absent or exiting early).
- While the exclusive gaming seat is in front, process 1 handles hardware volume, mute, mic-mute (non-blocking helper via `base_audio_key`), and brightness keys (`base_brightness_key`) directly since `locachy-bar` is not running.
- Probes `gamescope --help` at runtime and passes `--force-composition-rotation` when supported by the installed `gamescope`, so rotated internal panels compose cleanly on DRM drivers whose planes advertise 90°/270° rotation but reject rotated modifiers (unrotated displays keep direct scanout unaffected, and older `gamescope` builds without that flag still launch).
- Supervises `/usr/lib/steamos/gamescope-session` in its own process group (with a 30 s `read_gamescope_env` startup timeout), waits up to 30 s for `$XDG_RUNTIME_DIR/gamescope-environment` (verified as a regular file owned by the user), loads its `KEY=VALUE` entries line-by-line without shell evaluation, optionally starts `mangoapp` when installed, and runs `/usr/lib/steamos/steam-launcher`. On `SIGUSR1` (sent by `gaming-dbus` or `steamos-session-select` for desktop switches), the wrapper triggers a detached `steam -shutdown` and waits up to 10 s for `steam-launcher` to exit cleanly before tearing down the session and exiting `0`. When `steam-launcher` exits via either Steam shutdown/reboot sentinel or when `gamescope-session` exits, the wrapper stops `mangoapp`, sends `SIGTERM` to the `gamescope-session` process group (10 s wait, then `SIGKILL`), stops `gaming-dbus` and `dbus-daemon`, removes its runtime PID and sentinel files, and exits cleanly back to Home.
- Generic udev rules (`link/93-locachy-gamepads.rules`, installed to `/usr/local/lib/udev/rules.d/93-locachy-gamepads.rules`) grant `GROUP="input"`, `MODE="0660"` on `uinput` and joystick `hidraw`/`event*` nodes so gamepads and Steam Input work without `logind` `uaccess` tags and without vendor or product ID tables.

## Differences from upstream CachyOS gamescope-session

Upstream CachyOS `gamescope-session` assumes a systemd and KDE Plasma desktop environment plus device-specific handheld hooks. The following parts are intentionally cut:

- **systemd user units and `systemctl` lifecycle**: LOCachy does not run systemd; `locachy-seat` and `gaming-session` supervise the compositor, private session bus, and launcher directly within process 1's cgroup.
- **KDE Plasma / desktop switching (`kwriteconfig`, session logouts)**: LOCachy switches between Home, the shared `labwc` desktop, and the gaming session through process 1 rather than logging out into another display manager.
- **Board-name and vendor branches**: LOCachy production code never branches on machine, board, or vendor names; machine-specific hardware policy belongs in machine profiles and generic interfaces.
- **Automatic deletion of games**: destructive operations on user data are never run automatically.
- **Fan and LED toggles**: device-specific thermal and lighting controls are omitted from the gaming wrapper.

## Verification status

Not yet verified on real hardware or in a VM:

- Launching `gamescope` under `locachy-seat` on a real GPU (DRM master handover, scanout, switching back and forth with `labwc`, and returning to Home).
- Signing in and running Steam Big Picture, 32-bit Vulkan games, and MangoHud inside `locachy-net`.
- PipeWire/PulseAudio sound playback through the bound restricted sockets.
- Physical gamepad and Steam Input detection via `93-locachy-gamepads.rules`.

Automated unit and contract checks (`tools/test-base-helpers.c`, `tools/test-app-registry.c`, `tools/test-gaming-session.py`, `tools/test-gamescope-session-locachy.sh`, `tools/test-init-screen.c`, `tools/test-seat-master.c`, and `tools/test-pkg-sync.py`) cover `/tmp/.X11-unix` sticky-directory preparation and stale X11 lock/socket cleanup, process 1 exclusive-seat handoff, background `labwc`/app suspension and selective resume, exclusive-seat `Super+Esc` blocking, per-instance seat socket isolation, `gamescope-session-locachy` recipe adaptation (including `--force-composition-rotation`) and installed-package update smoke validation, `vulkan`/`vulkan32` and `repo_multilib` package resolution, `CAP_SYS_NICE` scoping, and safe `gamescope-environment` parsing.
