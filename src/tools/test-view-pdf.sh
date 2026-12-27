#!/bin/sh
# test-view-pdf.sh: the viewer's PDF editing (forms, annotations, signatures, encryption, saving) over its own
# fixtures, plain and with ASan/UBSan; as root with a user of uid 1000, whom the saving parts run as.
set -eu
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
dir=$(mktemp -d "${TMPDIR:-/tmp}/view-pdf.XXXXXX")
trap 'rm -rf "$dir"' EXIT
chmod 755 "$dir"
# The base library (tools/base-library.sh), as every program links it.
. "$src/tools/base-library.sh"
base_for_tests "$dir/base-lib"
for build in normal sanitize; do
    flags="-std=c11 -O2 -g -Wall -Wextra -Werror"
    [ "$build" = normal ] || flags="$flags -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined"
    gcc $flags -I"$src/base/include" "$src/progs/view-pdf.c" "$src/tools/test-view-pdf.c" \
        $BASE_TEST_LINK -lmupdf -o "$dir/test-$build"
    data="$dir/$build"
    mkdir -p "$data/root-only"
    chmod 700 "$data/root-only"
    printf '%s' 'ROOT ORIGINAL' > "$data/root-only/original.pdf"
    "$dir/test-$build" fixture "$data"
    python3 "$src/tools/test-view-pdf-sign.py" "$data" make
    "$dir/test-$build" root "$data"
    chown 1000:1000 "$data"
    find "$data" -maxdepth 1 -type f -exec chown 1000:1000 {} +
    timeout 120 setpriv --reuid=1000 --regid=1000 --clear-groups "$dir/test-$build" user "$data"
    python3 "$src/tools/test-view-pdf-sign.py" "$data" check
    [ "$(cat "$data/root-only/original.pdf")" = 'ROOT ORIGINAL' ]
    if find "$data" -name '.save-*' | grep -q .; then
        printf '%s\n' 'FAIL leaked PDF save temporary'
        exit 1
    fi
    printf '%s\n' "PASS view-pdf $build"
done
