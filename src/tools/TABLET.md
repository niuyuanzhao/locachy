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

- **Top bar:** while `capable="1"`, the status bar shows a **Tablet** block
  (`on` / `off`). Clicking or tapping it sends a `"tablet" "toggle"` request
  through `locachy-seat` to process 1.
- **Shortcut (`key_tablet`):** configurable under **Settings → Appearance &
  Apps → Shortcuts → Tablet mode key** (empty by default). Pressing the bound
  key toggles tablet mode from direct programs, process 1, or the shared
  display (including while `locachy-bar` holds the keyboard grab).
- **Settings:** **Settings → Input & Output → Tablet Mode → Tablet mode**
  shows the current state and toggles it directly under process 1 or through
  `labwc-control` on the shared display. When `capable="0"`, the row states that the
  machine has no tablet mode instead of offering a switch.

## Automatic rotation (`auto_rotate`)

The orientation service (`/usr/local/lib/locachy/orientation`, started via
`service_orientation` in `/etc/locachy/rc.conf`) reads the IIO accelerometer
and writes the resolved run-time orientation of the built-in screen to
`/run/locachy/monitor-runtime` (`CONNECTOR="normal"|"90"|"180"|"270"`).

**Settings → Input & Output → Tablet Mode → Automatic rotation** sets
`auto_rotate` in `/etc/locachy/rc.conf`:

| Setting | `rc.conf` | Behaviour |
| --- | --- | --- |
| Off | `off` | Never rotate automatically. |
| In tablet mode (default) | `tablet` | Rotate the built-in screen with the accelerometer while tablet mode is on. |
| Always | `on` | Rotate the built-in screen with the accelerometer regardless of tablet mode. |

A rotation chosen explicitly under **Settings → Input & Output → Display &
Monitor** (`transform=` in `monitor-profiles.conf` or `monitors.conf`) always
stays fixed at that chosen angle. Leave the screen's Rotation row on
**Automatic** for automatic rotation to apply; see `MONITORS.md`.

## Built-in keyboard and touchpad (`tablet_disable_input`, `internal_input`)

**Settings → Input & Output → Tablet Mode → Built-in keyboard and touchpad**
sets `tablet_disable_input` in `/etc/locachy/rc.conf`:

| Setting | `rc.conf` | Behaviour |
| --- | --- | --- |
| Stay on | `off` | Keep the built-in keyboard and touchpad active in tablet mode. |
| Off in tablet mode (default) | `tablet` | Disable the built-in keyboard and touchpad while tablet mode is on. |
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
| Manual only | `manual` | Never opens automatically; toggle from the top bar whenever needed. |
| Auto in tablet mode (default) | `tablet` | Opens automatically on text input while tablet mode is on; always toggleable from the top bar. |
| Always auto | `on` | Opens automatically on text input regardless of tablet mode; always toggleable from the top bar. |

**Settings → Input & Output → Tablet Mode → On-screen keyboard placement** sets
`osk_dock` in `/etc/locachy/rc.conf`:

| Setting | `rc.conf` | Behaviour |
| --- | --- | --- |
| Dock (resize windows) (default) | `1` | Reserves a bottom `exclusive_zone` so tiled, maximized and floating windows stay above the keyboard. `labwc-locachy` lifts and clamps floating windows into the remaining usable area without overwriting their saved placement, restoring them to their original position and size once the keyboard hides. |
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
  bar—re-expands the full keyboard at any time.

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
- **Layers:** switch between the main alphabetic layout, `123` (numbers and
  common symbols), `#+` (extra symbols) and `Fn` (`F1`–`F12`, volume,
  brightness, `Home` and `Lock`).
- **Rime candidate strip:** when the Rime input method is active, the preedit
  and candidate pages replace the top accessory strip in-place (keeping the
  right-side collapse and hide buttons pinned) so total keyboard height,
  `exclusive_zone`, and main key positions never change or trigger window
  reflows while composing.
- **Direct KMS and lock screen:** direct framebuffer programs (including the
  lock screen) share the same layout, modifier model and Rime candidate strip
  so passphrases and prompts remain usable without a physical keyboard.

## Tablet-mode navigation (Home, Close and Overview)

While tablet mode is active, returning home, closing apps and switching windows
all work with a single finger and no physical keyboard:

- **Top-bar Home and Close buttons:** in both the shared desktop and direct
  framebuffer programs (except Home itself and the lock screen), the top bar
  shows direct **Home** and **Close** buttons next to `LOCachy`. Tapping
  **Home** returns immediately to Home; tapping **Close** closes the focused
  Wayland window or sends the standard quit action (`Ctrl+Q`, prompting first
  if work would be lost) to the active direct program. On narrow portrait
  screens in tablet mode, the top bar prioritizes **Volume**, **Tablet** and
  **Kbd** over optional telemetry blocks so essential touch controls remain
  reachable.
- **Touchscreen gestures (`lisgd`):** three-finger swipe up opens window
  **Overview** (where every window shows a touch close button and supports
  drag-down-to-close), three-finger swipe down closes Overview, and four-finger
  swipe up jumps directly to **Home**.

## Top-bar quick control panel

Clicking or tapping the volume block on the top bar opens a quick control panel
designed for touch and pointer use:

- **Immediate touch sliders:** drag or tap the **Volume** (with one-tap mute)
  and **Brightness** sliders directly without opening a separate mixer.
- **Quick toggles:** switch **Tablet mode**, toggle the **On-screen keyboard**,
  toggle **Bluetooth** power, connect or disconnect paired Bluetooth devices,
  **Lock** the screen, or jump straight to **Home**.
- **Full tools:** direct buttons open **Overview** (switch or close windows),
  `wiremix` (audio mixer), `bluetui` (Bluetooth manager), `nmtui` (network
  connections) and **Settings**.

