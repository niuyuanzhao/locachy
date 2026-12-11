# Touchpads

[简体中文](TOUCHPADS.zh.md)

## Touchpad Clicks

**Settings → Input & Output → Mouse & Touchpad → Touchpad Clicks** chooses
what makes a touchpad click. It is stored as `touchpad_clicks` in
`/etc/locachy/rc.conf`:

| Value | rc.conf | Tap | Pressing the surface | Separate buttons |
| --- | --- | --- | --- | --- |
| tap and press (default) | unset | clicks | clicks | click |
| press only | `press` | nothing | clicks | click |
| pointing only | `pointing` | nothing | nothing | click |

Separate buttons are the TrackPoint's buttons, or a touchpad's own
buttons, like those under the round touchpads of Panasonic's CF-SV and CF-FV
models.

### How it is applied

Direct programs and the shared display both go through libinput, configured
the same way:

- **Tap to click** is libinput's tapping setting. `base/pointer.c` reads
  `touchpad_clicks` when it sets a device up, explicitly disabling tap-and-drag
  and drag-lock whenever tapping is off. For the shared display, settings writes
  `<tap>yes</tap>` or `<tap>no</tap>` (plus `<tapAndDrag>no</tapAndDrag>` and
  `<dragLock>no</dragLock>` when tapping is off) into the
  `<libinput><device category="touchpad">` profile of labwc's `rc.xml`.
  labwc gives each device only the one profile that matches it best, so
  `pointerSpeed` and `naturalScroll` are repeated in both `<device>` and
  `<device category="touchpad">`.
- **Pointing only, the press.** A clickpad (kernel `INPUT_PROP_BUTTONPAD`)
  has its button switch under its surface. libinput has no setting that turns it
  off. Click method `none` only removes the soft button areas, and a press
  anywhere is then a left click. labwc's manual says `none` produces no button
  events, but libinput 1.32 does not behave that way. So for each clickpad
  present, settings writes a section of libinput's local quirks file,
  `/etc/libinput/local-overrides.quirks`, with
  `AttrEventCode=-BTN_LEFT;-BTN_RIGHT;-BTN_MIDDLE`. libinput quirks cannot match
  on input properties, so the section matches that one device by udev type, bus,
  vendor, product and name. `locachy-seat` also re-runs `settings --apply` after
  `udevadm settle` when `touchpad_clicks="pointing"` so clickpads that probe
  late at boot receive their quirk before labwc opens libinput. libinput drops
  the button codes when it opens the device; the touchpad still points, scrolls
  and does gestures.
- **Pointing only, the click method.** Settings also writes
  `<clickMethod>none</clickMethod>` for labwc, and `pointer.c` sets the same
  method, because the soft button areas are useless once nothing clicks.
  Without them, a finger that starts in the bottom strip points at once. On
  pads at least 50 mm tall, libinput's thumb detection still holds back a
  slow finger there.
- **Separate buttons keep working.** A TrackPoint's buttons belong to the
  TrackPoint's own input device. The kernel routes them there even when
  they are wired through the touchpad (Synaptics pass-through, RMI4 F03,
  Elantech). A touchpad with buttons of its own has `BTN_LEFT` and
  `BTN_RIGHT` and is not a clickpad, so no section matches it. Only tapping
  turns off there.
- **Exception: top soft buttons.** The ThinkPad *40 series
  (`INPUT_PROP_TOPBUTTONPAD`) has no physical TrackPoint buttons. Its
  TrackPoint buttons are areas of the clickpad surface, so they stop
  clicking with pointing only.
- **Hardware limitation: HID mouse-emulated touchpads.** Some mini-laptop
  touchpads present a plain USB HID mouse interface to the kernel (classified by
  libinput as a mouse with no tap capability rather than a touchpad) and
  translate taps into `BTN_LEFT` inside the touchpad controller's firmware.
  Because those taps arrive on the same mouse node as physical clicks, libinput
  touchpad rules cannot disable them; Settings notes when no standard touchpad
  is present. Where a machine profile declares an optional device-firmware
  package, `touchpad_clicks="pointing"` can be paired with its matching
  firmware variant through `firmware` (**Machine Firmware** tab; see
  [MACHINE-FIRMWARE.md](MACHINE-FIRMWARE.md)) — flashing is always explicit and
  never automatic.

The quirks sections stay as long as pointing only stays, including those for
clickpads seen earlier. `settings --apply` runs at boot and after resume,
possibly before a touchpad's driver has probed it, so dropping sections then
would lose them. A clickpad connected for the first time gets its section at
the next `settings --apply` or when settings opens. Choosing another value
removes all of these sections. The rest of the file, including the Touchpad
Circular Scrolling section, is kept.

A quirks file that libinput cannot parse disables every quirk, libinput's
own too. Settings therefore turns any character of a device name that the
parser would not take as it is into `*`.

### When it takes effect

- **Direct programs:** when they next take the pointer (after home). Each
  new libinput context reads rc.conf and the quirks again.
- **Shared display:** tapping and the click method change at once, because
  settings writes labwc's `rc.xml` copy and labwc reconfigures its devices on
  `SIGHUP`. libinput reads quirks only once per context, so the press
  disappears or returns only at the display's next start.

The row's notice says which of these applies to the change just made.

## Touchpad Scrolling

**Settings → Input & Output → Mouse & Touchpad → Touchpad Scrolling** chooses
how touchpads scroll. It is stored as `touchpad_scroll` in
`/etc/locachy/rc.conf` (default `"auto"`):

| Value | rc.conf | Behaviour |
| --- | --- | --- |
| automatic (default) | `auto` | libinput's own default per device: two-finger scrolling on standard rectangular touchpads, circular outer-ring scrolling only on hardware-quirked round touchpads |
| two-finger | `twofinger` | two-finger scrolling (`LIBINPUT_CONFIG_SCROLL_2FG`) on every touchpad |
| edge | `edge` | standard linear right/bottom edge scrolling (`LIBINPUT_CONFIG_SCROLL_EDGE`) on every touchpad; does not treat the touchpad as circular |
| circular | `circular` | force circular outer-ring scrolling (`ModelCircularTouchpad=1` quirk) on every touchpad |
| off | `none` | disable touchpad scrolling (`LIBINPUT_CONFIG_SCROLL_NO_SCROLL`) |

For backward compatibility with older `rc.conf` files where `touchpad_scroll`
is unset, a legacy `touchpad_circular="1"` is treated as `circular` and
`touchpad_circular="0"` as `twofinger`.

### Circular scrolling parameters

Two optional keys in `/etc/locachy/rc.conf` tune circular scrolling only and
are passed through `/etc/libinput/local-overrides.quirks`:

- `touchpad_circular_width`: unitless coordinate-range parameter for the
  outer circular scroll ring (default `25`, range `1`–`50`,
  `AttrCircularScrollRingWidth`). The value is not a calibrated physical
  distance.
- `touchpad_circular_dwell`: dwell time in milliseconds before circular
  scrolling engages (default `300`, range `0`–`2000`,
  `AttrCircularScrollDwell`).

### How it is applied

- `base/pointer.c` reads `touchpad_scroll` (falling back to legacy
  `touchpad_circular` when unset) and calls
  `libinput_device_config_scroll_set_method()` on touchpads for `twofinger`,
  `edge` and `none`, leaving libinput's own default (or circular quirk) for
  `auto` and `circular`.
- For the shared display, settings renders `<scrollMethod>` inside
  `<libinput><device category="touchpad">` (`twofinger`, `edge`, `none`, or
  omitted for `auto` and `circular`) and manages the `ModelCircularTouchpad`
  quirk section in `/etc/libinput/local-overrides.quirks` for `circular` and
  the circular-scrolling parameters.

## Middle-Button Scrolling

**Settings → Input & Output → Mouse & Touchpad → Middle-Button Scrolling**
controls hold-middle-button-and-drag scrolling on non-touchpad pointers
(mice and pointing sticks). It is stored as `middle_button_scroll` in
`/etc/locachy/rc.conf` (default `"auto"`):

| Value | rc.conf | Behaviour |
| --- | --- | --- |
| automatic (default) | `auto` | libinput's per-device default (enabled on pointing sticks such as TrackPoints, disabled on regular mice) |
| on | `on` | enable on-button scrolling (`LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN`) with `BTN_MIDDLE` (274) on non-touchpad pointers that support it |
| off | `off` | disable on-button scrolling (`LIBINPUT_CONFIG_SCROLL_NO_SCROLL`) on non-touchpad pointers |

Machine profiles (`machines/*.conf`) can set `middle_button_scroll="on"` for
built-in pointing devices that libinput classifies as regular mice rather
than pointing sticks; setting `middle_button_scroll` in `/etc/locachy/rc.conf`
or Settings overrides the machine profile.

### How it is applied

- `base/pointer.c` reads `middle_button_scroll` and applies
  `LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN` with `BTN_MIDDLE` (for `on`) or
  `LIBINPUT_CONFIG_SCROLL_NO_SCROLL` (for `off`) to non-touchpad devices
  whose supported scroll methods include
  `LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN`.
- For the shared display, settings renders `<scrollMethod>onbutton</scrollMethod>`
  and `<scrollButton>274</scrollButton>` (for `on`),
  `<scrollMethod>none</scrollMethod>` (for `off`), or omits both lines (for
  `auto`) inside the default `<libinput><device>` profile of labwc's
  `rc.xml`. Changes take effect in labwc immediately on `SIGHUP` and in
  direct programs on their next pointer context.

## Tests

- `tools/test-settings-monitors.c` checks the rc.conf keys, the labwc lines
  for both `<device>` profiles, and the quirks sections: written for
  clickpads only, kept, and removed.
- `tools/test-touchpad-clicks.sh` runs the real libinput through
  `pointer.c` without devices or root. In a user and mount namespace, tmpfs
  holds the udev and sysfs view of a clickpad, a TrackPoint, a two-button
  touchpad and a mouse, and their evdev events arrive through pipes. It
  verifies touchpad click modes, touchpad scroll methods (`edge`,
  `twofinger`, `none`), and middle-button scrolling on mice and TrackPoints.

Both run in `tools/test-interaction-regressions.sh`.
