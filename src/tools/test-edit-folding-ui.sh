#!/bin/sh
# Build the ACTUAL editor UI via its existing screen/key/pointer harness.
# Rename only its test main in a generated temporary copy; repository tests
# and editor sources are never rewritten or patched by this script.
set -eu
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
out=${1:-/tmp/test-edit-folding-ui}
mkdir -p "$out"
python3 - "$src/tools/test-edit-ui.c" "$out/harness.c" <<'PY'
import pathlib, sys
source = pathlib.Path(sys.argv[1]).read_text()
old = 'int main(int argc, char **argv)'
assert source.count(old) == 1
pathlib.Path(sys.argv[2]).write_text(source.replace(old, 'int folding_harness_main(int argc, char **argv)'))
PY
cc=${CC:-cc}
# The base library (tools/base-library.sh), linked as every program links it.
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
# EDIT_TEST_ROOT: a root whose usr/lib has the grammars (see test-edit.sh).
syntax_flags=
[ -z "${EDIT_TEST_ROOT:-}" ] || syntax_flags="-DEDIT_GRAMMARS=\"$EDIT_TEST_ROOT/usr/lib\" -DPACKAGED_QUERIES=\"$EDIT_TEST_ROOT/usr/share/tree-sitter/queries\""
for kind in plain sanitized; do
    extra=
    [ "$kind" = plain ] || extra='-g -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all'
    # shellcheck disable=SC2086
    "$cc" -O2 -D_GNU_SOURCE -Wall -Wextra -Werror $extra $syntax_flags \
        -DCONFIG_IME $BASE_CFLAGS $(pkg-config --cflags json-glib-1.0) \
        "-DEDIT_LANGUAGES=\"$src/progs/edit-languages.json\"" \
        -I"$src/base/include" -I"$src/base" \
        "-DEDIT_TEST_SOURCE=\"$src/progs/edit.c\"" \
        "-DEDIT_FOLDING_UI_HARNESS=\"$out/harness.c\"" \
        "-DEDIT_QUERIES=\"$src/edit/queries\"" \
        "$src/tools/test-edit-folding-ui.c" \
        "$src/progs/edit-buffer.c" "$src/progs/edit-doc.c" "$src/progs/edit-file.c" \
        "$src/progs/edit-search.c" "$src/progs/edit-syntax.c" "$src/progs/edit-tree.c" \
        "$src/progs/edit-layout.c" "$src/progs/edit-lsp.c" "$src/progs/edit-session.c" \
        "$src/progs/edit-filesearch.c" \
        -o "$out/test-edit-folding-ui-$kind" $BASE_TEST_LINK -ltree-sitter -lpcre2-8 $(pkg-config --libs json-glib-1.0)
    dir=$(mktemp -d "$out/run-$kind-XXXXXX")
    rmdir "$dir"
    ASAN_OPTIONS=detect_leaks=0 "$out/test-edit-folding-ui-$kind" "$dir"
done
printf '%s\n' 'PASS actual editor folding UI (plain and ASan/UBSan)'
