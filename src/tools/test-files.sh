#!/bin/sh
# test-files.sh NEW_OUTPUT: build test-files and the cloud folder worker, and
# run them as an unprivileged user (uid 1000) in a disposable user and mount
# namespace with a private /run: OPEN_REQUEST is real there. The scratch home
# is two levels below /, as the history test going up to / expects. A second
# tmpfs (/run/other) is another filesystem for moves across filesystems.
set -eu
[ "$#" = 1 ] || { echo "usage: test-files.sh NEW_OUTPUT" >&2; exit 2; }
out=$(realpath -m "$1")
[ ! -e "$out" ] || { echo "$out exists" >&2; exit 2; }
mkdir -p "$out"
src=$(cd "$(dirname "$0")/.." && pwd)
# Both link the base library (tools/base-library.sh).
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
# shellcheck disable=SC2086
gcc -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -flto=auto -I"$src/base/include" -I"$src/base" \
    $(pkg-config --cflags gio-2.0) "$src/progs/files-cloud-list.c" \
    $BASE_TEST_LINK $(pkg-config --libs gio-2.0) -o "$out/files-cloud-list"
status=0
for mode in plain sanitize; do
    flags="-O2 -g"
    [ "$mode" = plain ] || flags="$flags -fsanitize=address,undefined -fno-omit-frame-pointer"
    # shellcheck disable=SC2086
    gcc $flags -Wall -Wextra -Werror -D_GNU_SOURCE -flto=auto -I"$src/base/include" -I"$src/base" \
        -DCONFIG_GIO -DCLOUD_LIST='"/run/bin/files-cloud-list"' "$src/tools/test-files.c" \
        -Wl,--wrap=renameat2 -Wl,--wrap=close -Wl,--wrap=readdir -Wl,--wrap=fsync -Wl,--wrap=read -Wl,--wrap=write -Wl,--wrap=unlink -Wl,--wrap=unlinkat $BASE_TEST_LINK -o "$out/test-files-$mode"
    # The test user cannot enter the builder's home: the binaries are copied in.
    run_rc=0
    unshare --map-auto --map-root-user --mount sh -c '
        mount -t tmpfs -o mode=1777 tmpfs /run || exit 9
        mkdir -m 1777 /run/locachy /run/bin /run/scratch /run/other
        mount -t tmpfs -o mode=1777 tmpfs /run/other || exit 9
        install -m 755 "$1" /run/scratch/test-files
        install -m 755 "$2" /run/bin/files-cloud-list
        exec setpriv --reuid=1000 --regid=1000 --clear-groups -- timeout 150 /run/scratch/test-files /run/fhome
    ' sh "$out/test-files-$mode" "$out/files-cloud-list" >"$out/$mode.log" 2>&1 || run_rc=$?
    if [ "$run_rc" -eq 0 ] && grep -q '^ALL PASSED$' "$out/$mode.log" && ! grep -qE 'Sanitizer|runtime error' "$out/$mode.log"; then
        echo "PASS test-files ($mode): $(grep -c '^== ' "$out/$mode.log") scenarios"
    else
        echo "FAIL test-files ($mode, status $run_rc): see $out/$mode.log"
        status=1
    fi
done
exit "$status"
