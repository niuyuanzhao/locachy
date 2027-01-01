# Tablet mode and automatic rotation

[简体中文](TABLET.zh.md)

## Tablet mode

Process 1 owns the system's tablet-mode state and publishes it to
`/run/locachy/tablet` with two keys:

- `capable="1"` when the machine exposes a hardware `SW_TABLET_MODE` switch or
  an IIO accelerometer, or `"0"` otherwise.
- `tablet="1"` when tablet mode is active, or `"0"` when it is off.

On hardware with a `SW_TABLET_MODE` switch (for example, a 360° hinge or a
swivel sensor), tablet mode follows that switch automatically. On any capable
machine, tablet mode can also be switched by hand:

- **Control Center:** open **Ctrl** at the far right of the top bar (in both
  the shared Wayland desktop and direct KMS programs) and tap **Tablet** to
  toggle tablet mode without leaving the current screen.
- **Shortcut (`key_tablet`):** configurable under **Settings → Appearance &
  Apps → Shortcuts → Tablet mode key** (empty by default). Pressing the bound
  key toggles tablet mode from direct programs, process 1, or the shared
  display (including while `locachy-bar` holds the keyboard grab).
- **Settings:** **Settings → Input & Output → Tablet Mode → Tablet mode**
  shows the current state and toggles it directly under process 1 or through
  `labwc-control` on the shared display. When `capable="0"`, the row states that the
  machine has no tablet mode instead of offering a switch.

## Automatic rotation and rotation lock (`auto_rotate`)

The orientation service (`/usr/local/lib/locachy/orientation`, started via
`service_orientation` in `/etc/locachy/rc.conf`) reads the IIO accelerometer
and writes the resolved run-time orientation of the built-in screen to
`/run/locachy/monitor-runtime` (`CONNECTOR="normal"|"90"|"180"|"270"`).
How the sensor is mounted comes from udev's record of it (`ACCEL_MOUNT_MATRIX`,
systemd's hardware database or a machine profile's `.hwdb`). It is read each
time turning starts. At the start of the system the service is there before
that record: it then waits for udev's event of the sensor, and turns nothing
until it comes.

Automatic rotation is independent of tablet mode by default and can be toggled
at any time from **Control Center** (**Rotate on** / **Rotate lock**) or
configured under **Settings → Input & Output → Tablet Mode → Automatic
rotation** (`auto_rotate` in `/etc/locachy/rc.conf`). In tablet mode, on a
machine with an accelerometer, the top bar also shows a **Rotate** block
(**auto** / **lock**) that runs the same toggle with one tap. Turning rotation
on while tablet mode is on writes `tablet`, so the screen stops turning when
the machine goes back to laptop use; turning it on outside tablet mode writes
`on`, and turning it off writes `off`.

| Setting | `rc.conf` | Behaviour |
| --- | --- | --- |
| Off (locked) (default) | `off` | Stop automatic rotation and keep the screen locked at its current orientation. |
| In tablet mode | `tablet` | Rotate the built-in screen with the accelerometer while tablet mode is on, returning to default upright when leaving tablet mode. |
| Always | `on` | Rotate the built-in screen with the accelerometer regardless of tablet mode. |

A rotation chosen explicitly under **Settings → Input & Output → Display &
Monitor** (`transform=` in `monitor-profiles.conf` or `monitors.conf`) always
stays fixed at that chosen angle. Leave the screen's Rotation row on
**Automatic** for automatic rotation to apply (selecting **Automatic** while
`auto_rotate="off"` also clears any locked run-time rotation); see
`MONITORS.md`.

## Built-in keyboard and touchpad (`tablet_disable_input`, `internal_input`)

Built-in keyboard and touchpad suppression is independent of tablet mode by
default and can be toggled at any time from **Control Center** (**Kbd/Pad on** /
**Kbd/Pad off**) or configured under **Settings → Input & Output → Tablet Mode
→ Built-in keyboard and touchpad** (`tablet_disable_input` in
`/etc/locachy/rc.conf`):

| Setting | `rc.conf` | Behaviour |
| --- | --- | --- |
| Stay on (default) | `off` | Keep the built-in keyboard and touchpad active even in tablet mode. |
| Off in tablet mode | `tablet` | Disable the built-in keyboard and touchpad while tablet mode is on. |
| Always off | `on` | Keep the built-in keyboard and touchpad disabled at all times. |

Which input devices count as built in comes from the machine profile's
`internal_input` key (`machines/<profile>.conf`, overridable in `rc.conf`).
Its value is a space-separated list of `BUS:VENDOR:PRODUCT` tokens in
hexadecimal, matching each evdev device's `id/bustype`, `id/vendor` and
`id/product` in sysfs (for example `usb:1234:abcd` or `i8042:0001:0001`).
External keyboards and mice are not matched and keep working. When
`internal_input` is unset, Settings states that no built-in devices are
declared instead of offering the switch.

## Lid switch in tablet mode (`tablet_ignore_lid`)

**Settings → Input & Output → Tablet Mode → Ignore the lid in tablet mode**
sets `tablet_ignore_lid` (`"0"` by default, `"1"` to enable). When enabled,
closing or triggering the lid switch while tablet mode is active neither locks
nor suspends the machine—useful on convertibles whose hinge or lid magnet
triggers when folded back.

## On-screen keyboard (`osk`, `osk_dock`, `osk_height`)

LOCachy includes a shared three-state on-screen keyboard used both on the
shared Wayland display (hosted by `locachy-bar` via `zwlr_layer_shell_v1` and
`zwp_virtual_keyboard_v1`) and in direct KMS programs (including the lock
screen).

**Settings → Input & Output → Tablet Mode → On-screen keyboard** sets `osk` in
`/etc/locachy/rc.conf`:

| Setting | `rc.conf` | Behaviour |
| --- | --- | --- |
| Off | `off` | Disabled; neither opens automatically nor appears as a toggle on the top bar. |
| Manual only | `manual` | Never opens automatically; the top bar's **Kbd** toggle is always there. |
| Auto in tablet mode (default) | `tablet` | Opens automatically on text input while tablet mode is on; the top bar's **Kbd** toggle appears in tablet mode only (Control Center's **OSK on** / **OSK off** button works at any time). |
| Always auto | `on` | Opens automatically on text input regardless of tablet mode; the top bar's **Kbd** toggle is always there. |

**Settings → Input & Output → Tablet Mode → On-screen keyboard placement** sets
`osk_dock` in `/etc/locachy/rc.conf`:

| Setting | `rc.conf` | Behaviour |
| --- | --- | --- |
| Dock (resize windows) (default) | `1` | Reserves a bottom `exclusive_zone` so tiled, maximized and floating windows stay above the keyboard. `labwc-locachy` lifts and clamps floating windows into the remaining usable area without overwriting their saved placement, restoring them to their original position and size once the keyboard hides. In direct KMS framebuffer programs, Dock mode likewise shrinks the usable screen height above the keyboard and notifies the program to reflow, restoring full height once the keyboard hides. |
| Float over windows | `0` | Places the keyboard over windows with no `exclusive_zone` and without resizing them. |

**Settings → Input & Output → Tablet Mode → On-screen keyboard height** sets
`osk_height` in `/etc/locachy/rc.conf` (key row height in logical pixels,
`28`–`88`, default `48`, step `4` px). Changes signal `locachy-bar` with
`SIGHUP` and resize the live keyboard immediately; total height is safely
capped at 65% of the screen height (25% for the collapsed single-row bar).

### Three states and automatic popup rules

- **Hidden (0 px) ↔ Collapsed accessory bar (1 row) ↔ Full keyboard (bar + keys).**
- When auto-popup is active, a fresh `text-input-v3` `activate` event expands
  the full keyboard.
- Tapping `⌄` collapses the keyboard down to the single-row accessory bar and
  marks the current input cycle as manually dismissed, so it will not pop back
  up while focus stays in the same text field.
- Tapping `×` or receiving a `text-input-v3` `deactivate` event hides the
  keyboard completely (`0 px`).
- One tap on `Kbd` in the collapsed bar—or on the keyboard toggle in the top
  bar or Control Center—re-expands the full keyboard at any time.

### Keys, layers, modifiers and IME

- **Sticky and multi-touch modifiers:** `Ctrl`, `Shift`, `Alt` and `Super`
  cycle through three sticky states on tap (`off → one-shot → locked → off`)
  and also support true multi-touch physical hold (holding a modifier with one
  finger while tapping keys with another does not toggle sticky state).
- **Horizontally scrollable accessory bar:** each strip key and pinned control is
  sized from its rendered label text (including translated labels such as
  `Dock`/`Float` and `Kbd`) so labels never truncate to ellipses. When the strip
  exceeds the screen width, `<`/`>` scroll buttons and a bottom horizontal
  scrollbar appear alongside finger swipe, scrollbar tap/drag, and pointer wheel
  scrolling, covering `Ctrl`, `Shift`, `Alt`, `Super`, `Esc`, `Tab`, `Ret`,
  arrow keys, `Del`, `Fn`, `Home`/`End`, `PgUp`/`PgDn`, `IME` and
  `Dock`/`Float`, with collapse (`⌄`) and close (`×`) pinned on the right.
- **Layers:** switch between the main alphabetic layout, `123`, `#+` and `Fn`
  (`F1`–`F12`, volume, brightness, `Home` and `Lock`). As on Gboard and the
  AOSP keyboard, `123` holds the digits and the punctuation typed most
  (`@ # $ _ & - + ( ) /` and `* " ' : ; ! ?`), with the same bottom row as the
  letters (`,`, space and `.`); `#+` holds the rest of ASCII, starting with the
  shifted digit row of a hardware keyboard (`! @ # $ % ^ & * ( )`).
- **Rime candidate strip:** when the Rime input method is active, the candidate
  strip replaces the top accessory strip in-place (keeping the right-side
  collapse and hide buttons pinned) so total keyboard height, `exclusive_zone`,
  and main key positions never change or trigger window reflows while composing.
  The preedit text sits right-aligned beside the pinned buttons (tail-fitted
  when long) so candidates always start at the fixed left edge and never shift
  as you type. Candidates are shown whole without digit labels (a tap chooses
  one, in Chinese and English mode alike) as one continuous horizontally
  draggable strip (also scrollable by pointer wheel), lazily preloading further
  Rime candidates in a sliding window as you drag with no visible page breaks
  or arrow buttons.
- **Direct KMS and lock screen:** direct framebuffer programs (including the
  lock screen) share the same layout and modifier model, so passphrases and
  prompts remain usable without a physical keyboard. They show what Rime is
  composing in their own input lines (digits choose there), not on the
  keyboard's top row. Because the lock and login screen has no Control Center,
  it draws its own large **On-screen keyboard** button below the password line
  whenever `osk` is not `"off"`, so a touchscreen or pointer can open and close
  the keyboard without entering tablet mode first. On a machine with an
  accelerometer a **Rotate on** / **Rotate lock** button stands beside it: the
  same toggle of `auto_rotate` as Control Center's, so the screen can be
  turned, or held as it is, before anyone has logged in.

## Selecting, copying, and resizing by touch

- **Text selection and menus:** in native programs, hold your finger on text
  for 400 ms and then drag, or double-tap and drag without lifting on the
  second tap, to select individual characters. Double-tap to select a word or
  triple-tap to select a line. Hold for 400 ms and lift without dragging to
  open a menu with **Cut**, **Copy**, **Paste** and **Select**.
- **File and image clipboard:** copying or cutting files in `files` whose
  canonical paths live inside the shared folders (`user_dirs` and mounted
  `Drives`) publishes them to the system clipboard as `text/uri-list` and
  `x-special/gnome-copied-files`, so browsers and other programs can paste
  screenshots and files directly while private host files outside shared
  folders stay local to that `files` window. Pasting in `files` accepts file
  lists from other programs (always copying external cuts so another app
  cannot move host files). `view` copies rendered area selections as
  `image/png` to the clipboard.
- **Window resizing and moving by touch:** `labwc-locachy` handles touch-initiated
  move and resize requests for client-side decorated windows (such as browsers)
  and widens server-side window border hit zones for touch input (24 logical px
  outside, with an inward fallback on edges pressed against screen edges, the
  top bar or a docked keyboard) without changing mouse border geometry. Native
  Wayland windows also participate in `text-input-v3` so text prompts, forms,
  search, terminal and editor open the on-screen keyboard automatically when
  `osk` is `"tablet"` or `"on"`.

## Tablet-mode and narrow-screen navigation (two-row top bar, Home, Close and Overview)

In tablet mode—or on any narrow/portrait screen below 900 logical pixels wide—
returning home, switching windows and closing apps all work with a single finger
and no physical keyboard:

- **Two-row top bar (`locachy-bar`):** on the shared Wayland desktop, the top
  bar expands to two equal 1.5-row strips (updating `exclusive_zone`
  automatically). Row 1 holds `LOCachy`, tablet **Home** and **Close** buttons,
  status readouts, **Kbd**, **Rotate** and the far-right **Ctrl** Control Center button.
  Row 2 is a dedicated full-width window taskbar with a pinned **Overview**
  button on the right, so window buttons stay large and tappable instead of
  being squeezed between status blocks.
- **Tablet-mode shortcuts:** tablet mode is what brings the touch controls to
  the top bar, as Windows shows its touch keyboard button in tablet posture:
  **Home** and **Close** (below), **Kbd** (the on-screen keyboard, under the
  default `osk="tablet"`) and **Rotate** (automatic rotation, on a machine
  with an accelerometer). They stay on the bar even when it is narrow. Out of
  tablet mode they leave the bar; Control Center keeps its own toggles.
- **Top-bar Home and Close buttons:** in both the shared desktop and direct
  framebuffer programs (except Home itself and the lock screen), the top bar
  shows direct **Home** and **Close** buttons next to `LOCachy`. Tapping
  **Home** returns immediately to Home; tapping **Close** closes the focused
  Wayland window or sends the standard quit action (`Ctrl+Q`, prompting first
  if work would be lost) to the active direct program.
- **Window Overview:** drag a window's picture with the pointer or a finger
  onto another screen. The destination is outlined; release to move the window
  and keep Overview open. Press `Esc` to cancel the drag. A click or tap still
  opens the window, and on a touchscreen you can still drag down on the same
  screen to close it.
- **Touchscreen gestures (`lisgd`):** three-finger swipe up opens **Overview**,
  where every window shows a touch close button. Three-finger swipe down
  closes Overview; four-finger swipe up jumps directly to **Home**.

## Shared Control Center (`control_center_items`)

A single shared Control Center (`base/control-center.c`) is available in **both**
the shared Wayland top bar and direct KMS framebuffer programs (never on the
lock screen):

- **Enter and exit:** tap or click **Ctrl** at the top-right corner of the top
  bar (or the Volume status block) to open the Control Center; tap **Ctrl**
  again, tap **X** in the panel header, tap outside the panel, or press `Esc`
  to close it.
- **Configurable items (`control_center_items`):** tap **Edit** in the Control
  Center header—or open **Settings → Appearance & Apps → Control Center →
  Control center items**—to choose which sliders, toggles and shortcuts appear
  in one form. Items whose hardware or context is absent hide automatically;
  `"none"` hides every control while keeping **Edit** and **X** reachable.
- **Default controls:**
  - **Sliders:** `volume` (active output, direct PipeWire volume slider and
    mute, plus a collapsed output dropdown beneath the slider whenever more
    than one sink is available; releasing the slider, its − / + buttons and
    choosing an output play the volume change sound on that output, see
    [Volume change sound](AUDIO.md#volume-change-sound); the full L → R speaker
    test and live microphone check stay in [Mixer](AUDIO.md)) and `brightness`.
  - **Independent toggles:** `rotate` (Auto-rotate / Rotation lock), `input`
    (Built-in keyboard and touchpad), `tablet` (Tablet mode), `osk` (On-screen
    keyboard), `bt` (Bluetooth power plus paired device quick
    connect/disconnect), and `awake`
    ([Keep awake](DISPLAY-POWER.md#keep-awake): no automatic display-off or
    lock).
  - **Actions and tools:** `lock`, `home`, `overview` (shared desktop),
    `screenshot`, `mixer` (native [Mixer](AUDIO.md)), `bt` (`bluetui`),
    `net` (Network settings) and `settings`.

Tap **Screenshot** in Control Center or **PrtSc** on the on-screen keyboard's
**Fn** layer. On the shared Wayland desktop this opens the touch-enabled
`locachy-shot` capture tool. In direct KMS programs it saves the screen as a
PNG and tries to copy the image to the clipboard. The Control Center and
on-screen keyboard close before capture. Screenshots are unavailable on the
lock screen.

