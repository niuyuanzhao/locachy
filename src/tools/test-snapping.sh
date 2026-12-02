#!/bin/bash
# Actual window drags on two and three private headless outputs: exterior
# and shared boundaries, corners, maximize, fractional scale, negative positions.
# No uinput, physical input or display. Run as root in a disposable test root.
# The output directory must be new; logs and screenshots are retained there.
set -euo pipefail
src=$(cd "$(dirname "$0")/.." && pwd)
out=${1:?usage: test-snapping.sh NEW_ABSOLUTE_OUTPUT_DIRECTORY}
[[ $out = /* && ! -e $out ]] || exit 2
mkdir -p "$out/etc/labwc"
# The base library (tools/base-library.sh), with the Wayland protocols' code
# and, where Rime is installed, the input method (snapping does not need it).
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
# The input method's programs, as make.sh's LIB_IME: Rime before the shared
# libraries.
ime_link="${BASE_TEST_LINK%"$BASE_LIBS"} $IME_LIBS $BASE_LIBS"
cc=(gcc -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -I"$src/base/include" -I"$src/base" -I"$BASE_TEST_PROTO")
# labwc-control as make.sh links it; test-output-state.c includes it whole.
# shellcheck disable=SC2086
"${cc[@]}" $BASE_CFLAGS "$src/progs/labwc-control.c" $BASE_TEST_LINK -o "$out/control"
# shellcheck disable=SC2086
"${cc[@]}" $BASE_CFLAGS "$src/tools/test-output-state.c" $BASE_TEST_LINK -o "$out/outputs"
bar_flags=()
if [ "${2:-}" = --corner ]; then
    bar_flags=("-DOVERVIEW=\"$out/overview-marker\"" -DCORNER_TEST_MOTION)
    printf '#!/bin/sh\nprintf "trigger\\n" >>"%s/triggers"\n' "$out" >"$out/overview-marker"
    chmod 755 "$out/overview-marker"
fi
# The bar as make.sh builds locachy-bar.
# shellcheck disable=SC2086
"${cc[@]}" $BASE_CFLAGS $IME_CFLAGS "${bar_flags[@]}" "$src/progs/bar.c" \
    $HOOK_THEME $HOOK_BASE $HOOK_BAR $HOOK_OPEN $ime_link -o "$out/bar"
# These two clients define _GNU_SOURCE themselves.
# shellcheck disable=SC2086
"${cc[@]}" -U_GNU_SOURCE "$src/tools/test-snap-window.c" $BASE_TEST_LINK -o "$out/window"
# shellcheck disable=SC2086
"${cc[@]}" -U_GNU_SOURCE "$src/tools/test-snap-drag.c" $BASE_TEST_LINK -o "$out/drag"
# shellcheck disable=SC2086
"${cc[@]}" "$src/tools/test-screenshot.c" $BASE_TEST_LINK -o "$out/shot"
cp "$src/rc.conf" "$out/etc/rc.conf"
printf '\nlock_after="0"\n' >>"$out/etc/rc.conf"
mkdir -p "$out/etc/containers"
python3 - "$src/link/labwc-rc.xml" "$out/etc/labwc/rc.xml" <<'PY'
from pathlib import Path
import sys
text = Path(sys.argv[1]).read_text().replace('TERMINAL-KEY', 'C-A-t').replace('HOME-KEY', 'W-Escape')
text = ''.join(line for line in text.replace('LOCK-KEY', 'W-l').splitlines(True) if 'IME-KEY' not in line)
# Only deterministic starting placement is added. Do not set snap ranges:
# testing the shipped config and the installed compositor's real defaults.
text = text.replace('</openbox_config>', '''<windowRules>
<windowRule identifier="locachy-snap-test"><action name="MoveTo" x="300" y="200"/></windowRule>
</windowRules></openbox_config>''')
Path(sys.argv[2]).write_text(text)
PY
test_script=test-snapping.py
[ "${2:-}" != --inner-edge ] || test_script=test-inner-edge.py
[ "${2:-}" != --corner ] || test_script=test-corner-edge.py
export src out test_script LOCACHY_TEST_LABWC="${LOCACHY_TEST_LABWC:-labwc}"
exec unshare --mount --propagation private --pid --fork --kill-child --mount-proc bash -euc '
    mkdir -p /dev/input /run/user /run/locachy /etc/locachy
    mount -t tmpfs -o mode=0755 tmpfs /dev/input
    mount -t tmpfs -o mode=0755 tmpfs /run/user
    mount -t tmpfs -o mode=0755 tmpfs /run/locachy
    mkdir -m 0700 /run/user/0
    mount --bind "$out/etc" /etc/locachy
    export XDG_RUNTIME_DIR=/run/user/0
    export LOCACHY_TEST_LABWC
    python3 "$src/tools/$test_script" "$out"
'
