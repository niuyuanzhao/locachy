#!/bin/sh
# build-check.sh OUT: build candidates without replacing the running host or
# its boot image: the system's build exactly as make.sh does it (make.sh
# --check: the base library for glibc and for musl, every program, process 1
# and the other static binaries, in OUT) and the live medium's
# (installer/make-live.sh --check, its root in OUT/live), both under -Werror;
# then the shell scripts' syntax and the setpriv capabilities they name.
set -eu
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
out=${1:?usage: build-check.sh OUTPUT_DIR}
mkdir -p "$out"
status=0
sh "$src/make.sh" --check "$out" || status=1
if sh "$src/installer/make-live.sh" --check "$src" "$out/live"; then
    echo "PASS installer/make-live.sh --check: the live medium's programs built in $out/live with -Werror"
else
    echo "FAIL installer/make-live.sh --check"
    status=1
fi
# The shell scripts parse (an apostrophe in a comment of a single-quoted
# inner script ends the quote: the script then fails as a whole).
for f in "$src"/link/* "$src"/*.sh "$src"/tools/*.sh "$src"/installer/*.sh; do
    case "$(head -n 1 "$f" 2>/dev/null)" in
    '#!/bin/bash'* | '#!/usr/bin/env bash'*) bash -n "$f" || { echo "build-check: $f does not parse" >&2; exit 1; } ;;
    '#!/bin/sh'*) sh -n "$f" || { echo "build-check: $f does not parse" >&2; exit 1; } ;;
    esac
done
if command -v setpriv >/dev/null 2>&1; then
    caps=$(setpriv --list-caps)
    for spec in $(grep -d skip -hoE -- '--bounding-set=[^[:space:]"]+' "$src"/link/*); do
        for tok in $(printf '%s\n' "${spec#--bounding-set=}" | tr ',' ' '); do
            cap=${tok#[+-]}
            [ "$cap" = all ] || printf '%s\n' "$caps" | grep -qxF "$cap" ||
                { echo "build-check: unknown setpriv capability '$cap' in $spec" >&2; exit 1; }
        done
    done
fi
[ "$status" = 0 ] || { echo "FAIL build-check: see the FAIL lines above"; exit 1; }
printf 'PASS build-check: candidate binaries built in %s; installed system unchanged.\n' "$out"
