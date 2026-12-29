# Display-set layouts

[中文](MONITORS.zh.md)

Settings saves the connected display set as one layout in
`/etc/locachy/monitor-profiles.conf`. Each set keeps its resolution and exact
millihertz, scale, relative placement, optional signed logical X,Y and
optional rotation (`transform=`). A laptop alone, that laptop with a desk
monitor, and an external-only session are independent profiles. Saving one
set replaces only that set.

The identity is a hash of the kernel-provided raw EDID bytes, not an EDID
parser. A unique display can move between connectors. Identical EDIDs in
the same set are disambiguated by connector; without EDID the connector is
the identity. Thus indistinguishable monitors swapped between ports cannot
be identified reliably. Hotplug identity discovery uses the same host
sysfs path in settings, the controller and direct KMS.

The old `monitors.conf` remains a read-only legacy fallback. An unmatched
set uses it in memory; it does not overwrite any saved profile. Settings
shows whether a saved set matched or fallback is being used. Connecting the
rest of a remembered set selects its full profile. The controller rechecks
on head addition/removal, late enable, or advertised-mode changes, without
idle polling. File updates also reselect while the display is active.

Profile records are `profile=HASH`, one tab-separated
`IDENTITY CONNECTOR PLACE,WIDTHxHEIGHT@MILLIHZ,SCALE[,X,Y][,transform=T]`
line per output, then `end`. Files are bounded when rewritten, written beside
the old file, flushed, synced and renamed. They are local configuration, not
source files.
The legacy mode without `@MILLIHZ` is still accepted and does not force the
highest refresh rate. The legacy `preferred` value means automatic:
keep an advertised active mode first, otherwise use the preferred mode.
Settings obtains available timings from DRM; the
resolution row shows Hz with each advertised mode. No custom modeline or
bandwidth estimate is generated. For example `1920x1080@59940` is
59.940 Hz. Direct KMS retries a refused timing with the previous active
advertised timing, then advertised timings with lower pixel-clock demand;
it logs that temporary fallback without modifying the saved target.

When `transform=T` is present, `T` is one of `normal`, `90`, `180` or `270`:
the `wl_output` transform (the picture turned counter-clockwise by that angle,
matching `wlr-randr` and `kanshi`: `270` turns the picture 90° clockwise,
`180` upside down, and `90` 90° counterclockwise). When `transform=` is
omitted, the output uses any run-time automatic rotation written by the
orientation service (`/run/locachy/monitor-runtime`, cleared on reboot), and
otherwise follows the kernel DRM connector's `panel orientation` property (a
portrait panel mounted sideways is shown upright automatically, and a normal
or unreported panel uses `normal`). For hardware with a sideways panel that
the kernel does not recognise on its own, declare it through the standard
kernel command-line parameter
`video=CONNECTOR:panel_orientation=left_side_up|right_side_up|upside_down|normal`
(configurable under System → Boot → Kernel options) so the kernel, direct KMS
and the shared display agree on the default. The live installer also offers a
**Screen rotation** row on its start page (and `locachy-install
--screen-rotation CONNECTOR=normal|90|180|270`): changing it rotates the live
installer, terminal and rescue interface immediately via
`/etc/locachy/monitor-profiles.conf`, and records it into the installed system —
as `video=CONNECTOR:panel_orientation=...` in `boot_cmdline` for an internal
panel (preserving other machine-profile kernel options and omitting a redundant
override when the selected machine profile already matches, so early LUKS unlock
is upright and tablet `auto_rotate` stays free), or into
`/etc/locachy/monitor-profiles.conf` (falling back to `monitors.conf` without a
live EDID profile) for an external display.

In Settings under Input & Output → Display & Monitor, each connected output
has a Rotation row beside its Resolution and Scale rows. For how the
per-screen Scale interacts with the shared X11 scaling mode, see
[X11 application scaling](../XWAYLAND.md#x11-application-scaling).
Rotation cycles through Automatic (omits `transform=` and shows the effective resolved rotation from
`monitor_transform()`, including any active automatic rotation or kernel panel
orientation), No rotation (`normal`), 90° clockwise (`270`), Upside down
(`180`) and 90° counterclockwise (`90`). Choosing an explicit rotation keeps
the screen fixed at that angle even when automatic rotation is enabled; see
`TABLET.md` for the automatic rotation policy (`auto_rotate`). Arrangement
geometry swaps the logical width and height for 90° and 270° transforms, and
the display controller (`labwc-control`) notifies the touchscreen gesture
daemon (`gestures`, `SIGHUP`) whenever an applied transform changes so touch
coordinates follow the new orientation.

Touches and pen input on a turned screen follow its picture: the direct
programs and the shared display map them through the same transform, and
`gestures` starts `lisgd` with `-o` for the internal screen's turn and `-w`/`-h`
for its current mode (from `locachy-config monitor panel`, which prints the
turn and the mode as `T W H`). With the size given, `lisgd` does not ask the
first `wl_output` for its own size and turn, which would override `-o`.

The controller tests an entire configuration before applying it. A refused
test/commit leaves the active compositor layout, logs the refusal, and does
not repeatedly submit the same failed target. A topology change invalidates
a pending test and causes fresh selection. A saved mode absent from the
current advertised list is reported; the current usable mode is retained
rather than silently replacing the saved desire with another rate.

`tools/test-monitor-profiles.sh NEW_ABSOLUTE_DIRECTORY` checks independent
profiles, fallback preservation, identity/port changes, duplicate identities,
atomic-save failure, exact mHz round trips, late-enable events and controller
transaction failure/cancellation. The profile tests also run with ASan and
UBSan.
