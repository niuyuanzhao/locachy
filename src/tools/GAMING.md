# Gaming session

[中文](GAMING.zh.md)

The optional `gaming` module runs Steam Big Picture in its own full-screen `gamescope` Wayland compositor under `locachy-seat`, managed by process 1 as its own frame rather than as a window on the shared `labwc` desktop. Only while another computer shows this one does it open as a full-screen window of that desktop instead (see [Gaming window mode](#gaming-window-mode)).

## What the module installs

`link/modules.json` defines `gaming` with:

- `gamescope-session-locachy`: the adapted `/usr/lib/steamos/gamescope-session` and `/usr/lib/steamos/steam-launcher` scripts.
- `gamescope`, `steam`, and `mangohud`.
- The 64-bit and 32-bit Vulkan user-space drivers for each GPU bound to a kernel driver on the machine, selected automatically from `link/gpu-drivers.json` (`vulkan` and `vulkan32`) by `locachy-pkg`.

Once `gamescope-session-locachy` is installed, `make.sh` offers `program_gaming="/usr/local/bin/locachy-seat /usr/local/lib/locachy/gaming-session"` in `/etc/locachy/rc.conf` and automatically enables the built-in `steam` desktop host program (`containers/steam.conf` → `/etc/locachy/containers/steam.conf`) whenever the `steam` package is installed (removing unmodified copies again when `steam` is uninstalled). Both modes share the same host Vulkan drivers, `mangohud`, and `~/.local/share/Steam` game library.

## Requirements

- **x86-64**: the module is not offered on ARM64, where Steam and its 32-bit libraries have no packages ([ARCHITECTURES.md](ARCHITECTURES.md)).
- **Multilib repository**: `repo_multilib` must be enabled (the default unless set to `"0"` in `/etc/locachy/rc.conf` or turned off under **Settings → Software & Updates → Software Sources**). Both `steam` and the `lib32-*` Vulkan packages come from `multilib`.
- **Network namespace**: the session enters `locachy-net` (`locachy-net --keep-sys`) and refuses to start if `/run/netns/locachy-net` is absent; it never falls back to a direct host connection. Running `gamescope` and Steam in the same network namespace allows SteamRT3's sandboxed runtime to connect to `gamescope`'s secondary Xwayland abstract sockets (`:1`+) without leaking host connectivity, while `network-client`'s `locachy-net-udev` filters `locachy-net`'s `udevd` to `SUBSYSTEM=net` and relays host `udevd`'s enriched non-net hotplug events (input, DRM, controllers) verbatim into `locachy-net`.
- **Audio**: the wrapper uses the optional `audio` module's host sockets at `/run/pipewire/host` and `/run/pulse/host`. If a host socket directory is missing, it reports the fallback to the corresponding restricted socket (without volume control), or continues without that socket if neither directory exists.

## Installing and starting

1. Open **Settings → Software & Updates → Optional Components** and install `gaming`.
2. Return to **Home**; `gaming` appears in the **Programs** list once the module is installed.
3. Select `gaming` to start the full-screen `gamescope` session. Process 1 manages its cgroup and seat transitions like any other frame:
   - Process 1 (at boot) and `locachy-seat` (before starting a compositor) keep `/tmp/.X11-unix` as a root-owned `01777` sticky directory, and process 1 cleans up stale X11 lock and socket files when the shared `labwc` display stops, so starting `gamescope` after `labwc` (or `labwc` after `gamescope`) does not fail on Xwayland socket permissions.
   - When an exclusive seat such as `gaming` is in front while the shared `labwc` desktop is running, process 1 suspends running desktop applications (containers and managed Wayland windows, respecting the clipboard freeze barrier, live held sessions, and non-freezing VMs, while leaving manually frozen applications untouched) and freezes `labwc` in the background with memory reclaim. Apps declaring `seat_stop="1"` (such as desktop `steam`, which shares `~/.local/share/Steam` and its single-instance lock with `gaming`) are stopped cleanly before the exclusive seat starts—even if manually frozen—so both modes never collide, and are not auto-relaunched when returning to the desktop. Returning to the shared desktop thaws `labwc` and resumes only the applications suspended for the exclusive seat.
   - To avoid accidental exits or freezing a live Vulkan compositor during gameplay, the home key (`Super+Esc` / `key_home`) is disabled while the full-screen gaming session is in front. `Super+L` (lock) and `Ctrl+Alt+Del` remain available. If Steam or a game stops responding, press `H` ("end session and go home") on the `Ctrl+Alt+Del` screen to end the foreground session and return to Home.

### Opening the Steam menu and leaving a stuck game

Devices without a dedicated Steam button use Steam and `gamescope`'s built-in shortcuts (process 1 leaves these keys and controller buttons untouched while the gaming session is in front):

- **Keyboard in a game:** `Shift+Tab` opens the Steam menu (where you can pick **Exit Game** or return to the game), and `Ctrl+Shift+Tab` opens the Quick Access Menu (`...`). Both bindings can be customized in Steam under **Settings → In Game** and are routed by `gamescope`'s action-binding protocol.
- **Keyboard in the Steam UI:** `Ctrl+1` opens the Steam menu and `Ctrl+2` opens the Quick Access Menu.
- **Standard controller (Xbox, PlayStation, Switch Pro, etc.):** the **Guide / Home** button opens the Steam menu, **Guide + A** (PlayStation: **PS + Cross**) opens the Quick Access Menu, and holding **Guide + B** for a few seconds force-closes the running game.
- **If Steam or `gamescope` itself stops responding:** press `Ctrl+Alt+Del` (or short-press the power button when `power_button="ask"`), then press `H` to end the foreground gaming session and return to Home.

### Steam Big Picture's Power menu

- **Switch to Desktop** requests a clean `steam -shutdown` through the private `com.steampowered.SteamOSManager1.SessionManagement1` service (`gaming-dbus`) or `steamos-session-select`. The supervisor stops `gamescope` and returns to **Home**, where you can open the shared desktop.
- **Shut Down** and **Restart** have Steam write the request file named by `STEAMOS_STEAM_SHUTDOWN_SENTINEL` or `STEAMOS_STEAM_REBOOT_SENTINEL` and exit. After cleaning up the gaming session, the supervisor asks the host's `org.freedesktop.login1` service (`power-dbus`) for `PowerOff` or `Reboot`. Process 1 performs the actual shutdown or restart. If the request is refused, the reason is logged and the host stays up.
- **Sleep** asks the same host service to suspend through `org.freedesktop.login1`. Process 1 locks the screen and controls suspend and resume; `power-dbus` relays `PrepareForSleep(true)` before suspend and `PrepareForSleep(false)` when that transition ends.

Process 1 refuses shutdown or restart while a system job is running, and refuses sleep if an active session must stay awake. `power-dbus` also honors D-Bus block inhibitors for the requested action. Delay inhibitors can be listed but do not delay the transition.

### Starting automatically and using the power button

- **Settings → System → Boot → Start session** sets `boot_session` in `/etc/locachy/rc.conf`: `"home"` (default) opens Home, `"desktop"` starts the shared Wayland desktop, and `"gaming"` starts the full-screen gaming session after boot and any required unlock. The system stays at Home if the chosen session is unavailable.
- **Settings → Power & Battery → Power Management → Power button** sets `power_button` in `/etc/locachy/rc.conf`: `"sleep"` (default) suspends, `"lock"` locks the screen, `"ask"` opens a confirmation prompt (sleep, power off, restart, end an exclusive session, or stay), `"poweroff"` shuts down cleanly, and `"ignore"` ignores short presses. With no user setting, a machine profile can supply the hardware default; a saved user setting overrides it.

## Gaming window mode

A paired computer can show this one in a window and use it, which is called a view here ([EXTDISPLAY.md](EXTDISPLAY.md#showing-this-computer-on-a-paired-computer)). To play there, open `gaming` at home in the view. A session that has the screens for itself cannot be shown on another computer, so process 1 starts the same session with `gaming-session --window`: `gamescope` is one full-screen window of the shared desktop. Steam, the game library, the network namespace, MangoHud and the Steam Power menu are the same as in the full-screen session. There is nothing to switch on.

- **Size and rate.** The session has exactly the pixels of the window on the other computer and at most the refresh rate of the screen that window is on. When that window is resized or made full screen, Steam and the game get the new size without starting again.
- **Keyboard, mouse and controllers.** The keyboard and mouse of both computers work, and so do controllers connected to this one. A view does not bring over a controller that is connected to the other computer. For games that look around with the mouse, capture the pointer in the window there (**Control-Option-Command-C** in the companion for the Mac).
- **Home key.** It works, unlike in the full-screen session: `Super+Esc` goes home in the view, and the game goes on. Open `gaming` again to come back to it. The `H` key on the `Ctrl+Alt+Del` screen is for the full-screen session only.
- **Sound** goes with the picture. By default this computer's speakers are silent meanwhile, and Steam's volume slider sets how loud it is on the other computer (`extdisplay_send_screens` in [EXTDISPLAY.md](EXTDISPLAY.md#in-both-ways)).
- **Desktop Steam** cannot run beside it, as with the full-screen session: it is stopped cleanly first, and while the gaming window is open it is refused with "it cannot run beside the full-screen session that is open; end that first".
- **Locking.** This computer does not lock itself while the gaming window is in front, in the view or on its own screen, because input from a controller is not noticed. When you lock it, the other computer gets no picture and no sound until it is unlocked.

What ends, and what goes on:

- **Leaving Steam** (**Switch to Desktop**, for example) ends the session but not the view: the shared desktop is in front there then.
- **When the view ends first**, Steam and the game go on. The window is on the shared desktop on this computer's own screen, with that screen's size and rate. If the panel of Extended display or Send screen has the screen, go home and open `gaming` to bring the window to the front. The next view can take it over in the same way. As long as this window is there, `gaming` opens it and starts no full-screen session.
- **A full-screen session that was here before the view** stays on this computer's own screens with this computer's keyboard, mouse and controllers, and the view shows home. It does not become a window. To play in the view, end it first.

## Gamepad navigation and handhelds

**Settings → Input & Output → Keyboard → Gamepad navigation** sets `gamepad_nav` in `/etc/locachy/rc.conf`: `"1"` (default) enables navigation and `"0"` disables it. A standard gamepad works in LOCachy menus, the lock screen and the on-screen keyboard. LOCachy stops handling controller navigation automatically while the exclusive `gamescope` session is in front, leaving input to the game. Navigation takes only the controller's buttons and sticks: other keys on the same device, such as volume, home or record, are ordinary keys bound like a keyboard's, with navigation on or off.

| Gamepad control | Action |
| --- | --- |
| D-pad or left stick | Move up, down, left or right |
| A / B | Confirm / back |
| X / Y | On-screen keyboard / Tab |
| LB / RB | Page up / page down |
| Select / Start / Guide | Help / Control Center / Home |

When the initramfs asks for the LUKS disk passphrase, use the on-screen keyboard by touch, by the gamepad or with keyboard arrows. The early-boot keyboard does not require a physical keyboard or the shared desktop.

The `valve-steam-deck` machine profile (**Settings → System → About This System → Machine profile**) applies to the Steam Deck LCD and OLED. It uses the kernel's DRM panel orientation instead of forcing a rotation. For the handheld, which has neither a physical keyboard nor a lid switch, the profile sets `power_button="sleep"`, `mem_sleep="s2idle"` (suspend-to-idle), and `gamepad_nav="1"`.

## Session isolation and device access

`link/gaming-session` runs as root inside process 1's frame cgroup under `locachy-seat`, then drops privileges to the primary user (`uid 1000`, using that account's primary gid and home from `passwd`):

- Enters `locachy-net` (`locachy-net --keep-sys`, which uses `nsenter --net` + a slave mount namespace and binds `/etc/netns/locachy-net/resolv.conf` without replacing `/sys`, preserving `/sys/fs/cgroup` and `/sys/kernel/*`) with a private mount namespace (`unshare --mount --propagation slave`) and a `0700` tmpfs on `/run/user/<uid>`, then drops privileges to run `dbus-daemon`, `gaming-dbus`, `gamescope-session`, `mangoapp`, and `steam-launcher`. Running `gamescope` and Steam together in `locachy-net` lets SteamRT3 reach `gamescope`'s secondary Xwayland abstract sockets (`:1`+), while `locachy-net-udev` keeps `locachy-net`'s `udevd` restricted to `SUBSYSTEM=net` and relays host `udevd` hotplug events for input, DRM, and controllers cleanly into `locachy-net`.
- Captures root-stage and user-stage logs into `/run/locachy/gaming.log` from startup without truncating pre-user warnings, and also writes fatal/warning diagnostics to `/dev/kmsg` so early failures appear in Home's System Log (`L`).
- Transfers ownership of `SEATD_SOCK` (validated under `/run/locachy/seat-*.sock`, non-symlink) to the user (`0600`) before dropping privileges, and raises the hard and soft open-file limits to `524288`.
- Grants only the existing groups from `video`, `render`, `gamepad`, and `pipewire` via `setpriv --reset-env`, binds default-access host audio sockets (`/run/pipewire/host` and `/run/pulse/host`, leaving container `/run/*/restricted` sockets isolated) so Steam's volume slider and output selector work, ensures `/sys/class/backlight/*/brightness` is writable by group `video` (also installed as `link/94-locachy-backlight.rules`), preserves `LANG` (from `LANG`, `rc.conf` `language=`, or `C.UTF-8`), sets `XDG_CURRENT_DESKTOP=gamescope` and `XDG_SESSION_TYPE=wayland`, grants `CAP_SYS_NICE` strictly to `gamescope` (never passed to the `locachy-net` supervisor, `dbus-daemon`, `gaming-dbus`, `mangoapp`, or `steam-launcher`), exports `STEAMOS_STEAM_SHUTDOWN_SENTINEL`, `STEAMOS_STEAM_REBOOT_SENTINEL`, and `LOCACHY_GAMING_SESSION_PID`, writes `$XDG_RUNTIME_DIR/gaming-session.pid` (`0600`), starts a private `dbus-daemon --session` at `$XDG_RUNTIME_DIR/bus` rather than connecting to root's bus, and runs `/usr/local/lib/locachy/gaming-dbus` on that private bus to serve `com.steampowered.SteamOSManager1.SessionManagement1` (briefly verifying it stays up / claims the bus name and warning if absent or exiting early).
- While the exclusive gaming seat is in front, process 1 handles hardware volume, mute, mic-mute (non-blocking helper via `base_audio_key`), and brightness keys (`base_brightness_key`) directly since `locachy-bar` is not running.
- Probes `gamescope --help` at runtime and passes `--force-composition-rotation` when supported by the installed `gamescope`, so rotated internal panels compose cleanly on DRM drivers whose planes advertise 90°/270° rotation but reject rotated modifiers (unrotated displays keep direct scanout unaffected, and older `gamescope` builds without that flag still launch).
- Supervises `/usr/lib/steamos/gamescope-session` in its own process group (with a 30 s `read_gamescope_env` startup timeout), waits up to 30 s for `$XDG_RUNTIME_DIR/gamescope-environment` (verified as a regular file owned by the user), loads its `KEY=VALUE` entries line-by-line without shell evaluation, optionally starts `mangoapp` when installed, and runs `/usr/lib/steamos/steam-launcher`. On `SIGUSR1` (sent by `gaming-dbus` or `steamos-session-select` for desktop switches), the wrapper triggers a detached `steam -shutdown` and waits up to 10 s for `steam-launcher` to exit cleanly before tearing down the session and exiting `0`. When the session ends, the wrapper stops `mangoapp`, sends `SIGTERM` to the `gamescope-session` leader first (letting `gamescope` shut down its Xwayland children cleanly, escalating to `SIGKILL` on its process group only after 10 s), stops `gaming-dbus` and `dbus-daemon`, and removes its runtime PID and request files. On an unexpected non-zero exit, cleanup runs before logging the exiting component and status/signal as the final line of `/run/locachy/gaming.log`. Only a shutdown or restart request left by an exited Steam launcher is forwarded to the host after cleanup.
- With `--window [WIDTH HEIGHT]` ([Gaming window mode](#gaming-window-mode)) it uses no seat: `SEATD_SOCK` is neither needed nor passed on. It refuses to start when the shared desktop does not run, binds that desktop's socket for containers (`/run/user/0/locachy-0`) into its private runtime directory for `gamescope` alone (Steam gets only `gamescope`'s own display), and takes the keyboard layout from `/etc/locachy/labwc/environment`. `gamescope`'s options (`--backend wayland -f --force-composition`, and `-W`/`-H` with a size to start with) reach the adapted `gamescope-session` in `GAMESCOPE_ARGS`. It composes the picture itself because it would otherwise put one with bars over a black surface that the desktop does not draw: it would then never hear when a picture was shown, nor at which rate. A small `gamescope` script makes a touch count as a click, because `gamescope` takes the mouse over its window for a touch and the pointer would otherwise stand still once a controller was used.
- Generic udev rules (`link/93-locachy-gamepads.rules`, installed to `/usr/local/lib/udev/rules.d/93-locachy-gamepads.rules`) grant the dedicated `gamepad` system group (`link/locachy-gamepad.sysusers` → `/usr/local/lib/sysusers.d/locachy-gamepad.conf`, created by `make.sh` and `udev-client`) `MODE="0660"` on `uinput` and joystick `hidraw`/`event*`/`js*` nodes (`ID_INPUT_JOYSTICK=="1"`), so gamepads and Steam Input work in both `gaming` and desktop apps declaring `gamepad="1"` without `logind` `uaccess` tags, without vendor/product ID tables, and without exposing keyboard or pointer devices (`group input`). Hotplugged joysticks also reach running isolated containers with `gamepad="1"` via `locachy-app gamepads`, and `locachy-app` raises `RLIMIT_NOFILE` to `524288` so Proton/Esync games work on the shared desktop as well.

## Differences from upstream CachyOS gamescope-session

Upstream CachyOS `gamescope-session` assumes a systemd and KDE Plasma desktop environment plus device-specific handheld hooks. The following parts are intentionally cut:

- **systemd user units and `systemctl` lifecycle**: LOCachy does not run systemd; `locachy-seat` and `gaming-session` supervise the compositor, private session bus, and launcher directly within process 1's cgroup.
- **KDE Plasma / desktop switching (`kwriteconfig`, session logouts)**: LOCachy switches between Home, the shared `labwc` desktop, and the gaming session through process 1 rather than logging out into another display manager.
- **Board-name and vendor branches**: LOCachy production code never branches on machine, board, or vendor names; machine-specific hardware policy belongs in machine profiles and generic interfaces.
- **Automatic deletion of games**: destructive operations on user data are never run automatically.
- **Fan and LED toggles**: device-specific thermal and lighting controls are omitted from the gaming wrapper.

## Verification status

**Unit and contract coverage:** `tools/test-settings-monitors.c` covers Settings placement, saved values, machine-profile precedence and a failed write. `tools/test-gaming-session.py` checks that the supervisor forwards Steam's shutdown and restart requests after cleanup. `tools/test-power-dbus.c` checks the D-Bus interface, request/error forwarding, block inhibitors and `PrepareForSleep` using a simulated process 1. `tools/test-gamepad.c` checks controller mapping and on-screen keyboard navigation with synthetic input. These checks do not exercise real hardware.

Existing unit and contract coverage also includes X11 socket preparation and cleanup, exclusive-seat handoff and Home-key blocking, selective suspension and resumption of `labwc` and its apps, seat socket isolation, package recipe/update checks (including rotation support), Vulkan driver and multilib resolution, `CAP_SYS_NICE` scoping, and safe parsing of `gamescope-environment`.

**Gaming window mode:** `tools/test-init-screen.c` checks process 1's part with stand-ins for the programs: the window opens once what it excludes has ended, the view stays, the window outlives the view, and a full-screen session that was there first keeps its screens and devices. `tools/test-gaming-window.sh` runs the installed `gamescope` and `labwc` on the machine's GPU with a stand-in for Steam: the window takes the size and rate of the view, goes to this computer's own screen when the view ends and on to the next view without Steam starting again, and **Switch to Desktop** ends it. It needs root and the `gaming` module, and is skipped where `gamescope` cannot use the GPU.

**Still to verify end to end on real hardware:**

- Booting into the selected session and falling back to Home when unavailable; starting `gamescope` under `locachy-seat` on a real GPU, switching between it and `labwc`, and returning to Home.
- Steam Big Picture sign-in, 32-bit Vulkan games, and MangoHud in `locachy-net`, plus sound playback and volume control through the host audio sockets.
- The Steam Power menu's actual host shutdown, restart, and suspend/resume; short-press power behavior and `s2idle` on Steam Deck LCD and OLED.
- Physical controller detection and Steam Input, handoff of the controller between LOCachy and `gamescope`, and LUKS passphrase entry by touch, gamepad, or arrow keys during boot.
- Steam itself and real games in gaming window mode, shown on another computer: picture, sound, captured pointer and controllers.
