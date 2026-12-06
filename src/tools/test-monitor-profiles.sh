#!/bin/bash
# Device-free profile persistence and controller event regressions.
set -euo pipefail
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
out=${1:?usage: test-monitor-profiles.sh NEW_ABSOLUTE_DIRECTORY}
[[ "$out" = /* && ! -e "$out" ]] || exit 2
mkdir -p "$out"
# Both link the base library (tools/base-library.sh), which has the Wayland
# protocols' code; their headers are in BASE_TEST_PROTO.
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
read -r -a base_link <<<"$BASE_TEST_LINK"
read -r -a base_cflags <<<"$BASE_CFLAGS"
cc=(gcc -O2 -g -Wall -Wextra -Werror -D_GNU_SOURCE -flto=auto "${base_cflags[@]}" -I"$src/base/include" -I"$src/base")
"${cc[@]}" "$src/tools/test-monitor-profiles.c" "${base_link[@]}" -o "$out/profiles"
"$out/profiles" "$out/fixtures"
"${cc[@]}" -fsanitize=address,undefined "$src/tools/test-monitor-profiles.c" "${base_link[@]}" -o "$out/profiles-san"
ASAN_OPTIONS=detect_leaks=0 "$out/profiles-san" "$out/fixtures-san"
"${cc[@]}" -I"$BASE_TEST_PROTO" "$src/tools/test-monitor-controller.c" "${base_link[@]}" -o "$out/controller"
"$out/controller"
printf '%s\n' 'PASS monitor profiles and controller event selection'
