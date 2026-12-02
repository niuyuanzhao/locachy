#!/bin/sh
# Mock-screen tests of the content font with installed DejaVu Sans Mono and
# Noto CJK, chosen through fontconfig in fixture configurations
# (font-fixtures.sh; FONT_FIXTURES: ones made already), no display/input.
# Run in the approved Linux development root with FreeType development files.
set -eu
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
out=${1:-/tmp/test-content-font}
mkdir -p "$out"
fixtures=${FONT_FIXTURES:-$out/fixtures}
[ -n "${FONT_FIXTURES:-}" ] || sh "$src/tools/font-fixtures.sh" "$fixtures"
. "$fixtures/env"
export HOME="$out/home" XDG_CONFIG_HOME="$out/home/.config" LANG=C.UTF-8
unset FC_LANG LC_ALL LC_CTYPE
cc=${CC:-cc}
flags="-std=c11 -O2 -Wall -Wextra -Werror -I$src/base/include -I$src/base"
# The base library (tools/base-library.sh), as every program links it. Its
# build compiles font.c on its own, so including the implementation in the
# tests hides no unused helper or accidental external dependency.
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
case " $BASE_HAVE " in
*" CONFIG_FREETYPE "*) ;;
*) echo "FAIL content font: the base library was built without FreeType (freetype2, fontconfig)"; exit 1 ;;
esac
for kind in normal sanitize; do
    extra=
    [ "$kind" = normal ] || extra="-g -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all"
    # shellcheck disable=SC2086
    $cc $flags $extra $BASE_CFLAGS "$src/tools/test-content-font.c" $BASE_TEST_LINK -o "$out/test-$kind"
    FONTCONFIG_FILE="$fixtures/cjk.conf" "$out/test-$kind" cjk "$MONO"
    FONTCONFIG_FILE="$fixtures/latin.conf" "$out/test-$kind" latin
    # font.c without FreeType (as the static musl programs have it).
    # shellcheck disable=SC2086
    $cc $flags $extra "$src/tools/test-content-font.c" $BASE_TEST_LINK -o "$out/test-unavailable-$kind"
    "$out/test-unavailable-$kind"
done
# The static musl programs (process 1), with the musl build of the same
# library (make.sh's base_build_musl).
if command -v musl-gcc >/dev/null 2>&1; then
    base_musl_for_tests "$out/base-musl"
    # shellcheck disable=SC2086
    $BASE_TEST_MUSL_CC -std=c11 "$src/tools/test-content-font.c" $BASE_TEST_MUSL_LINK -o "$out/test-unavailable-musl"
    "$out/test-unavailable-musl"
fi
