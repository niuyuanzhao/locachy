#!/bin/bash
# The machines' hardware data (machines/*.hwdb) as make.sh installs it, after
# systemd's own: test-machine-hwdb.sh NEW_SCRATCH_DIR
#   - systemd-hwdb takes every entry without a word (it reports a bad line and
#     goes on, in strict mode too)
#   - an entry wins over systemd's for its own hardware, and for no other
#   - make.sh's block installs the file, compiles it where systemd's own hook
#     does (nothing in /etc/udev hides a later update of systemd's data), and
#     does neither again while nothing changes
set -euo pipefail
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
out=${1:?usage: test-machine-hwdb.sh NEW_SCRATCH_DIR}
command -v systemd-hwdb >/dev/null || { echo "SKIP machine-hwdb: no systemd-hwdb here"; exit 77; }
root=$out/root
mkdir -p "$root/usr/lib/udev/hwdb.d" "$root/etc/udev/hwdb.d" "$out/bin" "$out/build"
cp /usr/lib/udev/hwdb.d/60-sensor.hwdb "$root/usr/lib/udev/hwdb.d/"
printf '#!/bin/sh\necho "$*" >>"%s/calls"\nexec %s --strict --root="%s" "$@"\n' \
    "$out" "$(command -v systemd-hwdb)" "$root" >"$out/bin/systemd-hwdb"
chmod +x "$out/bin/systemd-hwdb"
block=$(sed -n '/^hwdb=\/etc\//,/^fi$/p' "$src/make.sh")
[ -n "$block" ] || { echo "FAIL make.sh has no hwdb block"; exit 1; }
install_block() {
    { echo '. "$src/tools/base-library.sh"'; sed "s|/etc/udev/|$root/etc/udev/|g; s|/usr/lib/udev/|$root/usr/lib/udev/|g" <<<"$block"; } |
        PATH=$out/bin:$PATH src=$src b=$out/build sh -eu
}
install_block 2>"$out/said"
[ ! -s "$out/said" ] || { cat "$out/said"; echo "FAIL the machines' hardware data has errors (above)"; exit 1; }
install_block
[ "$(cat "$out/calls")" = "--usr update" ] || { echo "FAIL compiled once: $(cat "$out/calls")"; exit 1; }
[ -s "$root/usr/lib/udev/hwdb.bin" ] && [ ! -e "$root/etc/udev/hwdb.bin" ] ||
    { echo "FAIL the compiled data is not (only) where systemd's hook writes it"; exit 1; }
echo "PASS make.sh installs and compiles the machines' hardware data once, without errors, where systemd's hook does"
matrix() { # DMI: the mount matrix of a cros-ec lid sensor on that machine
    systemd-hwdb --root="$root" query "sensor:accel-display:modalias:platform:cros-ec-accel:dmi:bvnU-Boot:bvr1:bd1:$1:" |
        sed -n 's/^ACCEL_MOUNT_MATRIX=//p'
}
other=$(matrix svnAcme:pnBoard)
[ -n "$other" ] || { echo "SKIP machine-hwdb: systemd's data has no cros-ec entry to compare with"; exit 77; }
for file in "$src"/machines/*.hwdb; do
    [ "$(grep -c '^[^# ]' "$file")" = "$(grep -c '^sensor:.*:dmi:\*:.*:\*$' "$file")" ] ||
        { echo "FAIL ${file##*/}: an entry this test does not check"; exit 1; }
    sed -n 's/^sensor:.*:dmi:\*:\(.*\):\*$/\1/p' "$file" | while IFS= read -r dmi; do
        want=$(grep -F -A1 "$dmi" "$file" | sed -n 's/^ ACCEL_MOUNT_MATRIX=//p')
        got=$(matrix "$(tr '*' 0 <<<"$dmi")")
        [ "$got" = "$want" ] && [ "$got" != "$other" ] || { echo "FAIL ${file##*/}: $dmi: '$got', not '$want'"; exit 1; }
        echo "PASS ${file##*/}: its own matrix there, systemd's elsewhere"
    done
done
