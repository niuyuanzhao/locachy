#!/usr/bin/env bash
# Isolated Linux-only regression tests: pipes, socketpairs and libinput
# lifecycle doubles. No physical input, uinput, real display, or PID 1.
set -euo pipefail
source=$(cd "$(dirname "$0")/.." && pwd)
build=$(mktemp -d /tmp/input-hotplug.XXXXXX)
trap 'rm -rf "$build"' EXIT
# The base library (tools/base-library.sh), as every program links it.
src=$source
. "$source/tools/base-library.sh"
base_for_tests "$build/base-lib"
for test in input-hotplug input-libinput-hotplug; do
    # shellcheck disable=SC2086
    cc -O2 -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
        -I"$source/base/include" -I"$source/base" -I"$source/init" $(pkg-config --cflags libinput) \
        "$source/tools/test-$test.c" $BASE_TEST_LINK $(pkg-config --libs libinput) -o "$build/$test"
    timeout 20 "$build/$test"
done
