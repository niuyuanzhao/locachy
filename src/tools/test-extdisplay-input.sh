#!/bin/sh
# The extended display's touch and tablet input (tools/EXTDISPLAY.md): the
# protocol's capability negotiation and JSON formatters, the droppable rules,
# the pointer layer's raw direct queue, and that the libinput build of
# base/pointer.c still compiles. No device, display or process 1 is involved;
# the libinput mapping itself is exercised by test-pointer-libinput.sh in a VM.
set -eu
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
out=$(mktemp -d "${TMPDIR:-/tmp}/locachy-extdisplay-input.XXXXXX")
trap 'rm -rf "$out"' EXIT
if ! pkg-config --exists json-c; then
    echo "SKIP: json-c is not installed" >&2
    exit 77
fi
# The base library (tools/base-library.sh), as every program links it. Its
# build compiles base/pointer.c with libinput where libinput is installed.
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
cflags="-std=gnu11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -I$src/progs -I$src/base/include -I$src/base"
cc $cflags $(pkg-config --cflags json-c) "$src/tools/test-extdisplay-input.c" \
    "$src/progs/extdisplay-protocol.c" $BASE_TEST_LINK $(pkg-config --libs json-c) -o "$out/test-extdisplay-input"
"$out/test-extdisplay-input"
# The library linked above: its pointer.o calls libinput where it was built with it.
if ! pkg-config --exists libinput; then
    echo "SKIP: libinput is not installed; base/pointer.c was not built with it" >&2
elif gcc-nm -A "${BASE_TEST_PROTO%/proto}/liblocachy.a" 2>/dev/null | grep -q ':pointer\.o: *U libinput_'; then
    echo "PASS: base/pointer.c builds with libinput in the base library (the device mapping is verified in a VM)"
else
    echo "FAIL: libinput is installed, but the base library's pointer.o was built without it"
    exit 1
fi
