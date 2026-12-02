#!/bin/bash
# Compile the real bar corner state machine with dead unused paths removed.
set -euo pipefail
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
out=${1:?usage: test-bar-corner.sh NEW_ABSOLUTE_OUTPUT_DIRECTORY}
[[ $out = /* && ! -e $out ]] || { printf '%s\n' 'Output must be a new absolute directory' >&2; exit 2; }
mkdir -p "$out"
# The base library (tools/base-library.sh), with the Wayland protocols' code.
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
read -r -a base_cflags <<<"$BASE_CFLAGS"
read -r -a base_link <<<"$BASE_TEST_LINK"
gcc -O2 -g -Wall -Wextra -Werror -D_GNU_SOURCE -ffunction-sections -fdata-sections "${base_cflags[@]}" \
    -I"$src/base/include" -I"$src/base" -I"$BASE_TEST_PROTO" \
    "$src/tools/test-bar-corner.c" "${base_link[@]}" -o "$out/test"
"$out/test"
