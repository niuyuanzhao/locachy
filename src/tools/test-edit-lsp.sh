#!/bin/sh
# Run inside the approved disposable Linux root, never on the deployed machine.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
src=$(CDPATH= cd -- "$here/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT HUP INT TERM
command -v clangd >/dev/null
pkg-config --exists json-glib-1.0
# The base library (tools/base-library.sh), linked as every program links it.
. "$src/tools/base-library.sh"
base_for_tests "$tmp/base-lib"
flags=''
if [ "${SANITIZE:-0}" = 1 ]; then
    flags='-fsanitize=address,undefined -fno-omit-frame-pointer'
fi
# shellcheck disable=SC2046,SC2086
cc -std=c11 -Wall -Wextra -Wpedantic -Werror -g -O1 $flags $BASE_CFLAGS -I"$src/base/include" -I"$src/base" \
    $(pkg-config --cflags json-glib-1.0) "$src/progs/edit-lsp.c" "$here/test-edit-lsp.c" \
    $BASE_TEST_LINK $(pkg-config --libs json-glib-1.0) -o "$tmp/test-edit-lsp"
EDIT_LSP_TEST_SERVER="$here/test-edit-lsp-server.py" \
    timeout 90 "$tmp/test-edit-lsp" "$@"
