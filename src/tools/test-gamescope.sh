#!/bin/bash
# Installed gamescope smoke contract: verify the binary links cleanly and,
# whenever software Vulkan (lavapipe) is present (always required outside
# --update-smoke), run headless gamescope at 1920x1200 and verify live
# ConfigureRequest / ConfigureNotify geometry handling.
set -euo pipefail
usage='usage: test-gamescope.sh RESULT_DIRECTORY [--update-smoke]'
out=${1:?$usage}
if [ "$#" -gt 2 ] || { [ "$#" -eq 2 ] && [ "$2" != --update-smoke ]; }; then
    printf '%s\n' "$usage" >&2
    exit 2
fi
scope=${2-}
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
mkdir -p "$out"
exec > >(tee "$out/gamescope.log") 2>&1
tee_pid=$!
gs_pid=
runtime=
cleanup() {
    local s=$?
    if [ -n "$gs_pid" ]; then
        kill "$gs_pid" 2>/dev/null || true
        wait "$gs_pid" 2>/dev/null || true
    fi
    [ -z "$runtime" ] || rm -rf -- "$runtime"
    exec >&- 2>&-
    wait "$tee_pid" 2>/dev/null || true
    exit "$s"
}
trap cleanup EXIT
rm -f "$out/gate.json"

LC_ALL=C pacman -Q gamescope >"$out/package.txt"
/usr/bin/gamescope --help >"$out/help.txt" 2>&1
grep -q -- '--backend' "$out/help.txt"
grep -q -- '--xwayland-count' "$out/help.txt"
if ldd /usr/bin/gamescope >"$out/ldd.txt" 2>&1 && grep -q 'not found' "$out/ldd.txt"; then
    echo 'FAIL gamescope has missing shared library dependencies' >&2
    cat "$out/ldd.txt" >&2
    exit 1
fi
nm -D /usr/bin/gamescope >"$out/nm.txt" 2>/dev/null || true
grep -q ' XGetWindowAttributes$' "$out/nm.txt" || {
    echo 'FAIL gamescope does not import XGetWindowAttributes' >&2
    exit 1
}

lvp_icd=
for f in /usr/share/vulkan/icd.d/lvp_icd*.json; do
    [ -r "$f" ] && { lvp_icd=$f; break; }
done
have_udmabuf=0
if [ -c /dev/udmabuf ] && [ -r /dev/udmabuf ] && [ -w /dev/udmabuf ]; then
    have_udmabuf=1
fi

tests='binary-link'
skip_reason=
if [ -n "$lvp_icd" ] && [ "$have_udmabuf" = 1 ]; then
    gcc -O2 -Wall -Wextra -Werror "$src/tools/test-gamescope.c" -lX11 -o "$out/probe"
    runtime=$(mktemp -d /tmp/locachy-gamescope-smoke.XXXXXXXX)
    chmod 0700 "$runtime"
    ready_fifo="$runtime/ready"
    mkfifo -m 0600 "$ready_fifo"
    mkdir -p -m 1777 /tmp/.X11-unix 2>/dev/null || true
    env XDG_RUNTIME_DIR="$runtime" VK_ICD_FILENAMES="$lvp_icd" VK_DRIVER_FILES="$lvp_icd" \
        LIBGL_ALWAYS_SOFTWARE=1 \
        /usr/bin/gamescope --backend headless -W 1920 -H 1200 -w 1920 -h 1200 \
            --xwayland-count 2 -e -R "$ready_fifo" >"$out/compositor.log" 2>&1 &
    gs_pid=$!
    x_disp=
    wl_disp=
    if ! read -r -t 20 x_disp wl_disp <>"$ready_fifo"; then
        echo 'FAIL headless gamescope did not become ready within 20 s' >&2
        tail -n 60 "$out/compositor.log" >&2 || true
        exit 1
    fi
    if [ -z "$x_disp" ]; then
        echo 'FAIL headless gamescope reported an empty X11 display' >&2
        tail -n 60 "$out/compositor.log" >&2 || true
        exit 1
    fi
    timeout --kill-after=5 30 env DISPLAY="$x_disp" "$out/probe"
    kill "$gs_pid" 2>/dev/null || true
    wait "$gs_pid" 2>/dev/null || true
    gs_pid=
    tests='binary-link,headless-configure-live-geometry,headless-noop-synthetic-configure'
else
    if [ -z "$lvp_icd" ]; then
        skip_reason='no software Vulkan ICD (vulkan-swrast)'
    else
        skip_reason='no writable /dev/udmabuf for lavapipe DMA-BUF export'
    fi
    if [ "$scope" != --update-smoke ]; then
        printf 'FAIL %s; required for full gamescope headless verification\n' "$skip_reason" >&2
        exit 1
    fi
fi

python3 -I - "$out/gate.json" "$scope" "$tests" <<'PY'
import json, sys
proof = {
    'name': 'gamescope',
    'id': 'gamescope-configure-v1',
    'passed': True,
    'tests': sys.argv[3].split(','),
}
if sys.argv[2] == '--update-smoke':
    proof.update(id='gamescope-configure-smoke-v1', scope='update-smoke')
with open(sys.argv[1], 'w') as result:
    json.dump(proof, result, sort_keys=True)
PY
if [ -z "$skip_reason" ]; then
    printf '%s\n' 'PASS gamescope headless live-geometry ConfigureNotify contract'
else
    printf 'PASS gamescope binary/linkage smoke (%s)\n' "$skip_reason"
fi
