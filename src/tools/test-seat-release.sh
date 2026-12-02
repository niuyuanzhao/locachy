#!/bin/sh
# Device-free seat handover deadline and helper process-group cleanup.
set -eu
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
out=${1:?usage: test-seat-release.sh NEW_OUTPUT_DIRECTORY}
case "$out" in /*) ;; *) printf '%s\n' 'Output must be a new absolute directory' >&2; exit 2 ;; esac
[ ! -e "$out" ] || { printf '%s\n' 'Output must be a new absolute directory' >&2; exit 2; }
mkdir -p "$out"
# The base library (tools/base-library.sh), as every program links it.
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
# shellcheck disable=SC2086
gcc -O2 -g -Wall -Wextra -Werror -D_GNU_SOURCE -ffunction-sections -fdata-sections \
    -I"$src/base/include" -I"$src/base" "$src/tools/test-seat-release.c" \
    $BASE_TEST_LINK -o "$out/test-seat-release"
timeout 10 "$out/test-seat-release"
