#!/bin/sh
# test-edit.sh [OUT]: build edit as make.sh builds it (to see that it compiles
# with -Werror and links the base library with the anchors make.sh gives it),
# then build its tests twice, as they are and with AddressSanitizer and UBSan,
# each linking the base library, and run them all, the LSP UI test (the
# editor's real callbacks against clangd) among them.
# For the development root: its queries are read from edit/queries here
# (installed by main to /usr/local/share/locachy/edit/queries). As root, the
# tests also check that files are read and written as the user (uid 1000).
# Without tree-sitter, PCRE2 and json-glib (found as make.sh finds them) or
# clangd it prints one SKIP line naming what is missing and exits 0.
# Prints PASS lines; exits non-zero on any failure.
set -eu
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
out=${1:-/tmp/test-edit}
missing=
pkg-config --exists tree-sitter || missing="$missing tree-sitter"
pkg-config --exists libpcre2-8 || missing="$missing pcre2"
pkg-config --exists json-glib-1.0 || missing="$missing json-glib"
command -v clangd >/dev/null 2>&1 || missing="$missing clangd"
if [ -n "$missing" ]; then
    echo "SKIP edit tests: not installed:$missing"
    exit 0
fi
rm -rf "$out"
mkdir -p "$out"
# Tests that run as root and drop to uid 1000 themselves (their own scripts say
# so): run by a user, each prints one SKIP line saying why, not a failure.
root_only=' filesearch session session-ui '
needs_root() {
    case "$root_only" in *" $1 "*) ;; *) return 1 ;; esac
    [ "$(id -u)" = 0 ] && return 1
    echo "SKIP test-edit-$1: it runs as root and drops to uid 1000 itself; this run is uid $(id -u)"
}

# The base library (tools/base-library.sh); the scripts called below link the
# same one (LOCACHY_BASE_LIB).
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
lib=${BASE_TEST_PROTO%/proto}
export LOCACHY_BASE_LIB="$lib"
cc="gcc -O2 -Wall -Wextra -Werror -D_GNU_SOURCE $BASE_SEC $BASE_LTO -I$src/base/include -I$src/base -I$BASE_TEST_PROTO"
# Where the tree-sitter grammars and packaged queries are read from. A test
# machine without them in /usr/lib sets EDIT_TEST_ROOT to a root that has them
# (its usr/lib and usr/share/tree-sitter/queries); the default is the system's.
syntax_flags=
if [ -n "${EDIT_TEST_ROOT:-}" ]; then
    syntax_flags="-DEDIT_GRAMMARS=\"$EDIT_TEST_ROOT/usr/lib\" -DPACKAGED_QUERIES=\"$EDIT_TEST_ROOT/usr/share/tree-sitter/queries\""
fi
edit_src="$src/progs/edit.c $src/progs/edit-buffer.c $src/progs/edit-doc.c $src/progs/edit-file.c
    $src/progs/edit-search.c $src/progs/edit-syntax.c $src/progs/edit-tree.c $src/progs/edit-layout.c
    $src/progs/edit-lsp.c $src/progs/edit-session.c $src/progs/edit-filesearch.c"
# As make.sh builds it: edit's modules and files.c (files_pick), a window's
# anchors where the base has the Wayland backend, the base library with the
# input method's libraries before the rest ($LIB_IME), tree-sitter and PCRE2.
win=$HOOK_THEME
[ -z "$BASE_WAYLAND" ] || win="$HOOK_THEME_WATCH $HOOK_WIN"
$cc $BASE_CFLAGS $IME_CFLAGS $syntax_flags $(pkg-config --cflags json-glib-1.0) -o "$out/edit" $edit_src "$src/progs/files.c" \
    $win $HOOK_BASE $HOOK_BAR $HOOK_OPEN $BASE_LTO $BASE_LINK "$lib/liblocachy.a" $IME_LIBS $BASE_LIBS \
    -ltree-sitter -lpcre2-8 $(pkg-config --libs json-glib-1.0)
echo "PASS build: edit links as make.sh builds it ($out/edit)"

modules="$src/progs/edit-buffer.c $src/progs/edit-doc.c $src/progs/edit-file.c $src/progs/edit-search.c
    $src/progs/edit-syntax.c $src/progs/edit-tree.c $src/progs/edit-layout.c"
queries="-DEDIT_QUERIES=\"$src/edit/queries\" -DEDIT_LANGUAGES=\"$src/progs/edit-languages.json\""
# The LSP UI test drives edit.c's own callbacks through test-edit-ui.c's
# screen and key harness, its main renamed.
mkdir -p "$out/lsp-ui"
sed 's/^int main(int argc, char \*\*argv)$/int edit_lsp_original_ui_main(int argc, char **argv)/' \
    "$src/tools/test-edit-ui.c" >"$out/lsp-ui/test-edit-lsp-ui-harness.inc"
grep -q '^int edit_lsp_original_ui_main(' "$out/lsp-ui/test-edit-lsp-ui-harness.inc" ||
    { echo "FAIL test-edit-lsp-ui: tools/test-edit-ui.c has no 'int main(int argc, char **argv)' line"; exit 1; }
# test-edit-ui.c stands in for the screen, keys, pointer, clipboard, fonts and
# input method: it renames its stand-ins to test_NAME itself and compiles
# base/ui.c and base/help.c with them, so every build that includes it (here
# and in the scripts below) gets the same doubles.
status=0
for kind in plain asan; do
    extra=
    [ "$kind" = plain ] || extra="-g -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all"
    for t in core syntax ui layout; do
        files="$src/tools/test-edit-$t.c $modules"
        [ "$t" != ui ] || files="$src/tools/test-edit-$t.c $modules
            $src/progs/edit-lsp.c $src/progs/edit-session.c $src/progs/edit-filesearch.c"
        # shellcheck disable=SC2086
        $cc -DCONFIG_IME -DCONFIG_FREETYPE $(pkg-config --cflags freetype2 fontconfig json-glib-1.0) $queries $syntax_flags $extra -o "$out/test-edit-$t-$kind" $files \
            $BASE_TEST_LINK -ltree-sitter -lpcre2-8 $(pkg-config --libs freetype2 fontconfig json-glib-1.0)
    done
    # shellcheck disable=SC2086
    $cc -std=gnu11 -Wno-unused-function -Wno-format-truncation -g -O1 $extra -DCONFIG_IME -DCONFIG_FREETYPE \
        -I"$src/progs" -I"$out/lsp-ui" -DEDIT_TEST_SOURCE=\"$src/progs/edit.c\" $queries $syntax_flags \
        $(pkg-config --cflags freetype2 json-glib-1.0) -o "$out/test-edit-lsp-ui-$kind" "$src/tools/test-edit-lsp-ui.c" $modules \
        "$src/progs/edit-lsp.c" "$src/progs/edit-session.c" "$src/progs/edit-filesearch.c" \
        -Wl,--wrap=getpwuid -Wl,--wrap=renameat2 -Wl,--wrap=rename -Wl,--wrap=rmdir \
        $BASE_TEST_LINK -ltree-sitter -lpcre2-8 $(pkg-config --libs freetype2 json-glib-1.0)
    for t in core syntax ui layout; do
        dir="$out/run-$t-$kind"
        echo "== test-edit-$t ($kind)"
        if ! (cd "$out" && ASAN_OPTIONS=detect_leaks=0 "./test-edit-$t-$kind" "$dir"); then
            echo "FAIL test-edit-$t ($kind)"
            status=1
        fi
    done
    for case in horizontal tree-wheel tree-refresh tree-git-refresh tree-read-failure tree-skip-entry tree-git-submodule tree-empty \
        selection-scope encoding-controls reload-safety readonly-save-as save-as-open-modified save-all-shift \
        many-tabs selection-no-scope close-in-question; do
        dir="$out/run-audit-$case-$kind"
        echo "== test-edit-ui audit: $case ($kind)"
        if ! ASAN_OPTIONS=detect_leaks=0 "$out/test-edit-ui-$kind" "$dir" "$case"; then
            echo "FAIL test-edit-ui audit: $case ($kind)"
            status=1
        fi
    done
    echo "== test-edit-lsp-ui ($kind)"
    if ! ASAN_OPTIONS=detect_leaks=0 timeout 45 "$out/test-edit-lsp-ui-$kind" "$out/run-lsp-ui-$kind"; then
        echo "FAIL test-edit-lsp-ui ($kind)"
        status=1
    fi
done
# The modules and the editor features built on them, each with its own
# fixtures: these scripts build plain and sanitized themselves...
for t in folding folding-ui multicursor filesearch filesearch-ui; do
    echo "== test-edit-$t"
    needs_root "$t" && continue
    sh "$src/tools/test-edit-$t.sh" "$out/$t" || { echo "FAIL test-edit-$t"; status=1; }
done
echo "== test-content-font"
sh "$src/tools/test-content-font.sh" "$out/content-font" || { echo "FAIL test-content-font"; status=1; }
# ...these once per SANITIZE value.
for t in lsp session session-ui workspace kate; do
    needs_root "$t" && continue
    for sanitize in 0 1; do
        echo "== test-edit-$t (SANITIZE=$sanitize)"
        SANITIZE=$sanitize sh "$src/tools/test-edit-$t.sh" || { echo "FAIL test-edit-$t (SANITIZE=$sanitize)"; status=1; }
    done
done
[ "$status" = 0 ] && echo "PASS all edit tests (plain and sanitized)"
exit "$status"
