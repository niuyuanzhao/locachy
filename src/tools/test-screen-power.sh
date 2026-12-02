#!/bin/sh
# base_screen_power (base/screen.c) against a recording fake of its DRM calls,
# injected at compile time (SCREEN_POWER_IOCTL); no device, no display. Built
# as the programs build screen.c (glibc), sanitized, and with musl as process
# 1 builds it. Judged by the PASS/FAIL lines.
set -eu
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
out=${1:?usage: test-screen-power.sh OUTPUT_DIRECTORY}
mkdir -p "$out"
flags="-O2 -Wall -Wextra -Werror -D_GNU_SOURCE -I$src/base/include -I$src/base"
# The rest of base comes from the base library (tools/base-library.sh): the
# glibc build the programs link, the musl build process 1 links. screen.c is
# compiled here with the library's features (BASE_CFLAGS), so that it defines
# what the library's screen.c does and the library's is not linked as well.
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
glibc="$flags -flto=auto $BASE_CFLAGS -I$BASE_TEST_PROTO"
# shellcheck disable=SC2086
gcc $glibc "$src/tools/test-screen-power.c" $BASE_TEST_LINK -o "$out/test-glibc"
# shellcheck disable=SC2086
gcc $glibc -g -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all \
    "$src/tools/test-screen-power.c" $BASE_TEST_LINK -o "$out/test-sanitize"
builds="glibc sanitize"
status=0
if command -v musl-gcc >/dev/null 2>&1; then
    if base_musl_for_tests "$out/base-musl"; then
        # shellcheck disable=SC2086
        $BASE_TEST_MUSL_CC -D_GNU_SOURCE "$src/tools/test-screen-power.c" $BASE_TEST_MUSL_LINK -o "$out/test-musl"
        builds="$builds musl"
    else
        echo "FAIL test-screen-power (musl): the base library's musl build failed"
        status=1
    fi
fi
for build in $builds; do
    rc=0
    "$out/test-$build" >"$out/$build.log" 2>&1 || rc=$?
    sed "s/^/$build: /" "$out/$build.log"
    if [ "$rc" -eq 0 ] && grep -q '^ALL PASSED$' "$out/$build.log" && ! grep -q '^FAIL' "$out/$build.log" &&
       ! grep -qE 'Sanitizer|runtime error' "$out/$build.log"; then
        echo "PASS test-screen-power ($build)"
    else
        echo "FAIL test-screen-power ($build) (status $rc)"
        status=1
    fi
done
exit $status
