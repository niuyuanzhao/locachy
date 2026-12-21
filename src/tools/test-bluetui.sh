#!/bin/bash
# The installed bluetui's rfkill check (pkgbuilds/bluetui): an rfkill class
# whose first entries dangle (a wireless phy in another network namespace)
# and a blocked Bluetooth radio after them. The check must skip the dangling
# entries and still say the radio is soft or hard blocked. The class is a
# fixture on a private /sys in a mount namespace of the test's own; no
# device, display or Bluetooth service is involved. Run as root (the package
# gate) or in a user namespace; LOCACHY_TEST_BLUETUI names another binary.
set -euo pipefail
usage='usage: test-bluetui.sh RESULT_DIRECTORY [--update-smoke]'
out=${1:?$usage}
if [ "$#" -gt 2 ] || { [ "$#" -eq 2 ] && [ "$2" != --update-smoke ]; }; then
    printf '%s\n' "$usage" >&2
    exit 2
fi
bluetui=${LOCACHY_TEST_BLUETUI:-/usr/bin/bluetui}
mkdir -p "$out"
exec > >(tee "$out/rfkill.log") 2>&1
tee_pid=$!
trap 's=$?; exec >&- 2>&-; wait "$tee_pid" 2>/dev/null || true; exit "$s"' EXIT
rm -f "$out/gate.json"
if [ ! -x "$bluetui" ]; then
    printf 'FAIL bluetui: %s is not installed\n' "$bluetui"
    exit 1
fi
fails=0
# NAME STATE (sysfs-class-rfkill: 0 soft blocked, 2 hard blocked) EXPECTED-TEXT
blocked_case() {
    local name=$1 state=$2 expect=$3 status=0 text
    text=$(unshare --mount --propagation private bash -euc '
        state=$1 bluetui=$2
        mount -t tmpfs -o mode=0755,nosuid,nodev,noexec rfkill-fixture /sys
        mkdir -p /sys/class/rfkill /sys/devices/fixture/bluetooth
        printf "bluetooth\n" >/sys/devices/fixture/bluetooth/type
        printf "%s\n" "$state" >/sys/devices/fixture/bluetooth/state
        ln -s ../../devices/fixture/bluetooth /sys/class/rfkill/rfkill9
        for n in 0 1 2; do ln -s "../../devices/gone$n" "/sys/class/rfkill/rfkill$n"; done
        # The directory order the check reads must put a dangling entry first.
        first=$(ls -f /sys/class/rfkill | grep -vx "\.\.\?" | head -n 1)
        if [ "$first" = rfkill9 ]; then
            echo "fixture: the Bluetooth entry comes first; the case would not test the skip"
            exit 3
        fi
        exec timeout 10 "$bluetui" </dev/null
    ' sh "$state" "$bluetui" 2>&1) || status=$?
    if [ "$status" -eq 1 ] && printf '%s\n' "$text" | grep -q "$expect"; then
        printf 'PASS bluetui: %s\n' "$name"
    else
        printf 'FAIL bluetui: %s (exit %s): %s\n' "$name" "$status" "$(printf '%s' "$text" | tr '\n' ' ' | cut -c1-300)"
        fails=$((fails + 1))
    fi
}
blocked_case 'dangling rfkill entries are skipped; the soft-blocked radio after them is reported' 0 'soft blocked'
blocked_case 'dangling rfkill entries are skipped; the hard-blocked radio after them is reported' 2 'hard blocked'
[ "$fails" -eq 0 ] || exit 1
python3 -I - "$out/gate.json" <<'PY'
import json, sys
proof = {'name': 'bluetui', 'id': 'bluetui-rfkill-smoke-v1', 'passed': True, 'scope': 'update-smoke',
         'tests': ['dangling-then-soft-blocked', 'dangling-then-hard-blocked']}
with open(sys.argv[1], 'w') as result:
    json.dump(proof, result, sort_keys=True)
PY
printf '%s\n' 'PASS bluetui rfkill check skips unreadable entries and keeps the block messages'
