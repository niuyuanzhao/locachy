#!/bin/bash
# Installed libva-intel-driver candidate check, headless (no DRM device).
# Full regression also runs under ASan/UBSan.
set -euo pipefail
usage='usage: test-libva-intel-driver.sh RESULT_DIRECTORY [--update-smoke]'
out=${1:?$usage}
if [ "$#" -gt 2 ] || { [ "$#" -eq 2 ] && [ "$2" != --update-smoke ]; }; then
    printf '%s\n' "$usage" >&2
    exit 2
fi
scope=${2-}
probe() {
    if [ "$scope" = --update-smoke ]; then
        timeout --kill-after=5 30 "$@"
    else
        "$@"
    fi
}
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
mkdir -p "$out"
exec > >(tee "$out/driver.log") 2>&1
tee_pid=$!
trap 's=$?; exec >&- 2>&-; wait "$tee_pid" 2>/dev/null || true; exit "$s"' EXIT
rm -f "$out/gate.json"
modes=(normal sanitizer)
if [ "$scope" = --update-smoke ]; then
    modes=(normal)
fi
probe pacman -Q libva-intel-driver >"$out/package.txt"
for mode in "${modes[@]}"; do
    flags=(-O2 -g -Wall -Wextra -Werror)
    if [ "$mode" = sanitizer ]; then
        flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
    fi
    probe gcc "${flags[@]}" "$src/tools/test-libva-intel-driver.c" -lva -ldl -o "$out/vpp-caps-$mode"
    if [ "$scope" = --update-smoke ]; then
        probe "$out/vpp-caps-$mode"
    else
        ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 timeout 30 "$out/vpp-caps-$mode"
    fi
done
probe python3 -I - "$out/gate.json" "$scope" <<'PY'
import json, sys
proof = {'name': 'libva-intel-driver', 'id': 'libva-intel-driver-vpp-bt709-v1', 'passed': True,
         'tests': ['dlopen-abi', 'vpp-color-standards']}
if sys.argv[2] == '--update-smoke':
    proof.update(id='libva-intel-driver-vpp-bt709-smoke-v1', scope='update-smoke')
else:
    proof['tests'].append('asan-ubsan')
with open(sys.argv[1], 'w') as result:
    json.dump(proof, result, sort_keys=True)
PY
if [ "$scope" = --update-smoke ]; then
    printf '%s\n' 'PASS libva-intel-driver ABI and VPP BT.709 color standard capabilities'
else
    printf '%s\n' 'PASS libva-intel-driver ABI and VPP BT.709 color standard capabilities under sanitizers'
fi
