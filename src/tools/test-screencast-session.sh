#!/bin/bash
set -euo pipefail
out=${1:?usage: test-screencast-session.sh NEW_OUTPUT_DIR [isolated|host-candidate|host-baseline]}
mode=${2:-isolated}
case "$mode" in isolated|host-candidate|host-baseline) ;; *) exit 2 ;; esac
src=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
mkdir -p "$out"
out=$(realpath "$out")
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
read -ra base_cflags <<<"$BASE_CFLAGS"
read -ra link <<<"$BASE_TEST_LINK"
cc=(gcc -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -I"$src/base/include" -I"$BASE_TEST_PROTO" "${base_cflags[@]}")
# shellcheck disable=SC2207
pw_cflags=($(pkg-config --cflags libpipewire-0.3))
# shellcheck disable=SC2207
pw_libs=($(pkg-config --libs libpipewire-0.3))
"${cc[@]}" "${pw_cflags[@]}" "$src/progs/screencast-session.c" "${link[@]}" "${pw_libs[@]}" -o "$out/broker"
"${cc[@]}" "${pw_cflags[@]}" "$src/tools/test-screencast-frame.c" "${link[@]}" "${pw_libs[@]}" -o "$out/frame"
"${cc[@]}" "$src/tools/test-window.c" "${link[@]}" -o "$out/window"
# Use the packaged daemons, but mask any running system graph and its local
# settings behind the test's private configuration and socket namespace.
export out src mode
exec timeout --kill-after=5 105 unshare --mount --propagation private -- bash -euc '
    mkdir -p /run/pipewire /etc/pipewire /etc/wireplumber
    for path in /run/pipewire /etc/pipewire /etc/wireplumber; do
        mount -t tmpfs -o mode=0755,nosuid,nodev tmpfs "$path"
    done
    exec python3 -I "$src/tools/test-screencast-session.py" "$out" "$out/broker" "$out/frame" "$out/window" "$mode"
'
