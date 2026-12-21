#!/bin/bash
# test-clipboard-ipc.sh NEW_OUTPUT: base/clipboard.c against the real host
# clipboard service (progs/clipboard.c) on a private socket. No display,
# root, host clipboard or terminal: the local protocol, the text MIME ranks
# and clipboard_set over a terminal (a stand-in tty backend). Normal and
# ASan/UBSan builds.
set -euo pipefail
src=$(cd "$(dirname "$0")/.." && pwd)
out=${1:?usage: test-clipboard-ipc.sh NEW_OUTPUT}
[ ! -e "$out" ] || { echo "$out exists" >&2; exit 2; }
mkdir -p "$out"
# The base library (tools/base-library.sh): base/clipboard.c and the Wayland
# protocols' code.
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
cc=(gcc -O2 -g -Wall -Wextra -Werror -I"$src/base/include" -I"$src/base" -I"$BASE_TEST_PROTO")
# shellcheck disable=SC2086
"${cc[@]}" $BASE_CFLAGS "$src/progs/clipboard.c" $BASE_TEST_LINK -o "$out/clipboard"
# shellcheck disable=SC2086
"${cc[@]}" "$src/tools/test-clipboard-ipc.c" $BASE_TEST_LINK -o "$out/ipc"
# shellcheck disable=SC2086
"${cc[@]}" -fsanitize=address,undefined -fno-omit-frame-pointer "$src/tools/test-clipboard-ipc.c" \
    $BASE_TEST_LINK -o "$out/ipc-san"
# shellcheck disable=SC2086
"${cc[@]}" $BASE_CFLAGS "$src/tools/test-clipboard-write.c" $BASE_TEST_LINK -o "$out/write"
status=0
for b in ipc ipc-san; do
    mkdir "$out/run-$b"
    if "$out/$b" "$out/clipboard" "$out/run-$b" >"$out/$b.log" 2>&1 && grep -qx 'ALL PASSED' "$out/$b.log" &&
       ! grep -qE 'Sanitizer|runtime error' "$out/$b.log"; then
        grep '^PASS' "$out/$b.log" | sed "s/^PASS/PASS ($b)/"
    else
        echo "FAIL local clipboard API ($b): $out/$b.log"
        status=1
    fi
done
if "$out/write" >"$out/write.log" 2>&1 && grep -qx 'ALL PASSED' "$out/write.log"; then
    grep '^PASS' "$out/write.log" | sed 's/^PASS/PASS (write)/'
else
    echo "FAIL clipboard write transfer: $out/write.log"
    status=1
fi
exit "$status"
