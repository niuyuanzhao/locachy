#!/bin/bash
# Start the installed compositor with no seat and verify that the LOCachy
# clipboard guard initializes and that a virtual output lasts as long as the
# connection it was made for, also as the only screen. The focused compositor
# contracts and broader device/interaction regressions remain separate
# developer-only checks.
set -euo pipefail
out=${1:?usage: test-labwc-locachy.sh RESULT_DIRECTORY}
rm -f -- "$out/gate.json"
runtime=$(mktemp -d /run/locachy-labwc-smoke.XXXXXXXX)
comp=
cleanup() {
    if [ -n "$comp" ]; then
        kill "$comp" 2>/dev/null || true
        wait "$comp" 2>/dev/null || true
    fi
    rm -rf -- "$runtime"
}
trap cleanup EXIT
export XDG_RUNTIME_DIR="$runtime" WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=1
printf '%s\n' '<labwc_config/>' >"$runtime/rc.xml"
/usr/bin/labwc -C "$runtime" -c "$runtime/rc.xml" >"$out/labwc.log" 2>&1 &
comp=$!
ready=0
for ((i = 0; i < 100; i++)); do
    kill -0 "$comp" 2>/dev/null || break
    if [ -S "$runtime/wayland-0" ] && [ -S "$runtime/locachy-clipboard-guard.sock" ]; then
        ready=1
        break
    fi
    sleep .05
done
if [ "$ready" != 1 ]; then
    echo 'FAIL labwc did not start with the LOCachy clipboard guard' >&2
    tail -n 40 "$out/labwc.log" >&2
    exit 1
fi
if ! python3 -I - "$runtime/locachy-vout.sock" <<'PY'
import socket, sys

def ask(request, passed=()):
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as s:
        s.settimeout(5)
        s.connect(sys.argv[1])
        socket.send_fds(s, [request], passed) if passed else s.send(request)
        return s.recv(128).decode()

def expect(got, want):
    if got != want:
        sys.exit('FAIL virtual output: %r instead of %r' % (got, want))

for mode in (b'extend', b'only', b'only'):
    ours, theirs = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    expect(ask(b'add EXTD-gate ' + mode, [theirs.fileno()]), 'ok EXTD-gate')
    theirs.close()
    expect(ask(b'add EXTD-gate'), 'error duplicate output name')
    ours.close()
    expect(ask(b'remove EXTD-gate'), 'error not found') # it went with its connection
expect(ask(b'add EXTD-gate only'), 'error invalid output mode')
expect(ask(b'add EXTD-gate'), 'ok EXTD-gate')
expect(ask(b'remove EXTD-gate'), 'ok')
PY
then
    tail -n 40 "$out/labwc.log" >&2
    exit 1
fi
kill -TERM "$comp" || { echo 'FAIL labwc ended with its virtual outputs' >&2; exit 1; }
status=0
wait "$comp" || status=$?
comp=
if [ "$status" != 0 ]; then
    printf 'FAIL labwc exited with status %s after SIGTERM\n' "$status" >&2
    tail -n 40 "$out/labwc.log" >&2
    exit 1
fi
python3 -I - "$out/gate.json" <<'PY'
import json, sys
with open(sys.argv[1], 'w') as output:
    json.dump({'name': 'labwc-locachy', 'id': 'labwc-locachy-update-smoke-v1',
               'scope': 'update-smoke', 'passed': True,
               'tests': ['headless-start', 'clipboard-guard-socket', 'virtual-output-lifetime',
                         'clean-sigterm-exit']}, output, sort_keys=True)
PY
printf '%s\n' 'PASS labwc starts headlessly with the LOCachy clipboard guard and virtual outputs, then exits cleanly'
