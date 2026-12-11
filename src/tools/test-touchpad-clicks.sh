#!/bin/bash
# Touchpad Clicks with the real libinput (pkg-config's) through base/pointer.c,
# without devices or root: in a user and mount namespace of its own, tmpfs
# over /sys/devices/virtual/mem, /sys/dev/char and /run/udev holds what udev
# and sysfs would say of a clickpad, a TrackPoint and a two-button touchpad;
# /dev/null, /dev/zero and /dev/full are bound at their nodes, a /dev of the
# test's own. libinput reads settings' section from its local overrides
# file, a directory of the test's bound at /etc/libinput (or, without that
# directory, the packaged quirks and the section through LIBINPUT_QUIRKS_DIR).
# Also checks that labwc's rc.xml has the lines settings writes.
set -euo pipefail
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
out=${1:?usage: test-touchpad-clicks.sh NEW_OUTPUT_DIRECTORY}
[[ "$out" = /* && ! -e "$out" ]] || { echo 'Output must be a new absolute directory' >&2; exit 2; }
# Source-text gates, not behaviour: they only check that the shipped labwc-rc.xml
# and settings.c carry the lines settings writes. The verdict of this script is the
# real libinput run below (its PASS line in the program's output), not these gates.
grep -q '^    <device>$' "$src/link/labwc-rc.xml" &&
    grep -q '^    <device category="touchpad">$' "$src/link/labwc-rc.xml" &&
    grep -q '^      <tap>yes</tap>$' "$src/link/labwc-rc.xml" &&
    grep -q '^      <tapAndDrag></tapAndDrag>$' "$src/link/labwc-rc.xml" &&
    grep -q '^      <dragLock></dragLock>$' "$src/link/labwc-rc.xml" &&
    grep -q '^      <clickMethod></clickMethod>$' "$src/link/labwc-rc.xml" &&
    grep -q '^      <scrollButton></scrollButton>$' "$src/link/labwc-rc.xml" ||
    { echo 'FAIL labwc-rc.xml lacks the device profiles or input lines settings writes'; exit 1; }
[ "$(grep -c '<tap>\|<tapAndDrag>\|<dragLock>\|<clickMethod>\|<scrollButton>' "$src/link/labwc-rc.xml")" = 5 ] &&
    [ "$(grep -c '^      <scrollMethod></scrollMethod>$' "$src/link/labwc-rc.xml")" = 2 ] ||
    { echo 'FAIL labwc-rc.xml has unexpected tap, tapAndDrag, dragLock, clickMethod, scrollMethod or scrollButton counts'; exit 1; }
echo 'source text (not behaviour) OK: labwc-rc.xml has default and touchpad profiles with tap, tapAndDrag, dragLock, clickMethod, scrollMethod and scrollButton placeholders'
# labwc reads the acceleration as pointerSpeed (src/config/rcxml.c) and
# ignores unknown elements silently.
[ "$(grep -c '^      <pointerSpeed>0\.4</pointerSpeed>$' "$src/link/labwc-rc.xml")" = 2 ] &&
    ! grep -q 'pointerAcceleration' "$src/link/labwc-rc.xml" "$src/progs/settings.c" ||
    { echo 'FAIL labwc-rc.xml or settings does not use labwc pointerSpeed for the acceleration'; exit 1; }
echo 'source text (not behaviour) OK: labwc-rc.xml and settings write the acceleration as pointerSpeed in both device profiles (labwc parsing itself is not exercised here)'
mkdir -p "$out/dev/input" "$out/etc-libinput" "$out/quirks"
read -r -a libinput_cflags <<<"$(pkg-config --cflags libinput)"
read -r -a libinput_libs <<<"$(pkg-config --libs libinput)"
# The rest of base comes from the base library (tools/base-library.sh).
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
read -r -a base_link <<<"$BASE_TEST_LINK"
gcc -O2 -g -Wall -Wextra -Werror -D_GNU_SOURCE -flto=auto -I"$src/base/include" -I"$src/base" \
    "${libinput_cflags[@]}" "$src/tools/test-touchpad-clicks.c" "${base_link[@]}" "${libinput_libs[@]}" \
    -o "$out/touchpad-clicks"
for n in 100 101 102 103; do touch "$out/dev/input/event$n"; done
for n in null zero full random; do touch "$out/dev/$n"; done
ln -s /proc/self/fd "$out/dev/fd"
if [ -d /etc/libinput ]; then
    quirks=/etc/libinput/local-overrides.quirks
else
    cp /usr/share/libinput/*.quirks "$out/quirks/"
    quirks=$out/quirks/zz-local-overrides.quirks
fi
unshare --map-root-user --mount bash -euc '
    out=$1 quirks=$2
    mount --bind /dev/null "$out/dev/input/event100"
    mount --bind /dev/zero "$out/dev/input/event101"
    mount --bind /dev/full "$out/dev/input/event102"
    mount --bind /dev/random "$out/dev/input/event103"
    for n in null zero full random; do mount --bind "/dev/$n" "$out/dev/$n"; done
    mount --rbind "$out/dev" /dev
    for d in /sys/devices/virtual/mem /sys/dev/char /run/udev; do mount -t tmpfs fake "$d"; done
    mkdir /run/udev/data
    if [ "$quirks" = /etc/libinput/local-overrides.quirks ]; then
        mount --bind "$out/etc-libinput" /etc/libinput
    else
        export LIBINPUT_QUIRKS_DIR=$out/quirks
    fi
    exec timeout 120 "$out/touchpad-clicks" "$quirks"
' bash "$out" "$quirks" 2>&1 | tee "$out/touchpad-clicks.log"
grep -q '^PASS back to tap and press' "$out/touchpad-clicks.log"
grep -q '^PASS touchpad scroll methods' "$out/touchpad-clicks.log"
grep -q '^PASS middle-button scrolling' "$out/touchpad-clicks.log"
