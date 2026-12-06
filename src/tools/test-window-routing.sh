#!/bin/bash
# Device-free window request routing: locachy-seat --window (client and the
# seat's forwarding to process 1) and labwc-control's part. Process 1's
# registry of the windows is test-app-registry.sh's.
set -euo pipefail
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
out=${1:?usage: test-window-routing.sh NEW_ABSOLUTE_DIRECTORY}
[[ "$out" = /* && ! -e "$out" ]] || { printf '%s\n' 'Output must be a new absolute directory' >&2; exit 2; }
mkdir -p "$out"
# The base library (tools/base-library.sh), with the Wayland protocols' code.
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
cc=(gcc -O2 -g -Wall -Wextra -Werror -D_GNU_SOURCE -ffunction-sections -fdata-sections
    -Duptime=fixture_uptime -I"$src/base/include" -I"$src/base" -I"$BASE_TEST_PROTO")
# shellcheck disable=SC2086
"${cc[@]}" $BASE_CFLAGS "$src/tools/test-seat-window.c" $BASE_TEST_LINK -o "$out/seat-window"
timeout 20 "$out/seat-window"
# labwc-control reads no settings here: base/rc.c with an empty fixture
# startup file, ahead of the library, never this host's /etc/locachy/rc.conf.
: >"$out/control-window-rc.conf"
# shellcheck disable=SC2086
"${cc[@]}" $BASE_CFLAGS -DRC_CONF="\"$out/control-window-rc.conf\"" "$src/base/rc.c" \
    "$src/tools/test-control-window.c" $BASE_TEST_LINK -o "$out/control-window"
timeout 20 "$out/control-window"
printf '%s\n' 'PASS window request routing (seat client, seat, labwc-control)'
