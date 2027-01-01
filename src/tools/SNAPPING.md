# Multi-output window snapping

[中文](SNAPPING.zh.md)

## Inner-edge hold during window drag

Upstream labwc's `screenEdgeStrength` resists a window rectangle's edges, not the cursor at an inner output seam. `pkgbuilds/labwc-locachy/inner-edge-hold.patch` adds an inner-edge cursor hold during interactive floating-window moves:

- While moving a floating window interactively, a cursor crossing a shared output edge pauses on the original output for 750 ms (`<snapping><innerEdgeHold>750</innerEdgeHold></snapping>`; `0` disables it).
- Releasing during the hold snaps the window to the half-screen tile on the original output; continuing past 750 ms crosses into the adjacent output; pulling back cancels the hold immediately.
- Ordinary pointer movement and interactive resizing are unaffected.

## Top-left overview corner

As the pointer approaches a screen's top-left corner, the corner glows in the
accent color: the nearer, the brighter, as in KDE. Keep pushing into the corner
to open or close the overview.

In **Settings → Input & Output → Display & Monitor**, **Top-left corner opens
the overview** offers **Off**, **75 ms**, **150 ms**, **250 ms** (default), and
**300 ms**. The change takes effect immediately. The setting is saved as
`overview_corner_hold_ms="250"` in `/etc/locachy/rc.conf`; it also accepts `off`
or a whole number from 50 to 300. Turning it off does not disable the overview
button or shortcut.

## Tests

```sh
bash tools/test-bar-corner.sh /tmp/locachy-corner-unit
LOCACHY_TEST_LABWC=/path/to/labwc bash tools/test-snapping.sh /tmp/locachy-inner --inner-edge
LOCACHY_TEST_LABWC=/path/to/labwc bash tools/test-snapping.sh /tmp/locachy-corner --corner
LOCACHY_TEST_LABWC=/path/to/labwc bash tools/test-snapping.sh /tmp/locachy-geometry
```
