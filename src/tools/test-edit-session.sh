#!/bin/sh
# Run in the approved disposable Linux root, as root, with uid 1000 present.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
src=$(CDPATH= cd -- "$here/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
pkg-config --atleast-version=1.10 json-glib-1.0
# The base library (tools/base-library.sh), linked as every program links it.
. "$src/tools/base-library.sh"
base_for_tests "$tmp/base-lib"
flags=''
if [ "${SANITIZE:-0}" = 1 ]; then
    flags='-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all'
fi
# shellcheck disable=SC2046,SC2086
cc -std=c11 -Wall -Wextra -Wpedantic -Werror -g -O1 $flags $BASE_CFLAGS -I"$src/base/include" -I"$src/base" \
    $(pkg-config --cflags json-glib-1.0) \
    "$src/progs/edit-session.c" "$src/progs/edit-layout.c" "$src/progs/edit-file.c" "$src/progs/edit-lsp.c" \
    "$here/test-edit-session.c" \
    -Wl,--wrap=write -Wl,--wrap=renameat -Wl,--wrap=fsync -Wl,--wrap=getpwuid \
    $BASE_TEST_LINK $(pkg-config --libs json-glib-1.0) -o "$tmp/test-edit-session"
timeout 90 "$tmp/test-edit-session"
