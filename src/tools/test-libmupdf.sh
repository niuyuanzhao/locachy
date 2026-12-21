#!/bin/bash
# The libmupdf contract in a disposable target root: the candidate opens
# Markdown by itself (its bundled cmark-gfm gives headings their ids).
# The full regression also opens PDF and EPUB and tests view-render.
set -euo pipefail
usage='usage: test-libmupdf.sh RESULT_DIRECTORY [--update-smoke]'
out=${1:?$usage}
if [ "$#" -gt 2 ] || { [ "$#" -eq 2 ] && [ "$2" != --update-smoke ]; }; then
    printf '%s\n' "$usage" >&2
    exit 2
fi
mode=${2-}
probe() {
    if [ "$mode" = --update-smoke ]; then
        timeout --kill-after=5 30 "$@"
    else
        "$@"
    fi
}
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
mkdir -p "$out"
exec > >(tee "$out/libmupdf.log") 2>&1
tee_pid=$!
trap 's=$?; exec >&- 2>&-; wait "$tee_pid" 2>/dev/null || true; exit "$s"' EXIT
rm -f "$out/gate.json"
dir=/tmp/libmupdf-test
rm -rf "$dir"
mkdir -p "$dir"
probe gcc -O2 -Wall -Wextra -Werror "$src/tools/test-libmupdf.c" -o "$dir/alone" -lmupdf
# Nothing but libmupdf may supply cmark-gfm here.
probe ldd "$dir/alone" >"$out/alone.ldd"
if grep -q 'libcmark-gfm' "$out/alone.ldd"; then
    echo 'FAIL libmupdf loads a system cmark-gfm'
    exit 1
fi
if [ "$mode" = --update-smoke ]; then
    probe "$dir/alone" "$dir" --update-smoke
    probe python3 -I - "$out/gate.json" <<'PY'
import json, sys
json.dump({'name': 'libmupdf', 'id': 'libmupdf-markdown-smoke-v1', 'passed': True,
           'scope': 'update-smoke', 'tests': ['markdown-heading-anchors', 'no-system-cmark-gfm']},
          open(sys.argv[1], 'w'), sort_keys=True)
PY
    printf '%s\n' 'PASS libmupdf Markdown heading anchors without system cmark-gfm'
    exit 0
fi
timeout 60 "$dir/alone" "$dir"
# Our renderer, built against the candidate's headers and library. Its test
# runs it as tester (uid 1000) in /home/tester, the development root's
# account; the build root hides /home. Give this disposable root that
# account and home (the host's own uid 1000 keeps its files: only this
# copy of the root is renamed).
owner=$(getent passwd 1000 | cut -d: -f1 || true) # none yet in a new root
if [ -z "$owner" ]; then
    useradd -u 1000 -U -M -d /home/tester -s /usr/bin/nologin tester
elif [ "$(getent passwd 1000 | cut -d: -f1,6)" != tester:/home/tester ]; then
    usermod -l tester -d /home/tester "$owner"
fi
install -d -o 1000 -g 1000 -m 0700 /home/tester
timeout 400 sh "$src/tools/test-view-render.sh" >"$out/view-render.log" 2>&1 || {
    tail -n 40 "$out/view-render.log"
    exit 1
}
tail -n 3 "$out/view-render.log"
python3 -I - "$out/gate.json" <<'PY'
import json, sys
json.dump({'name': 'libmupdf', 'id': 'libmupdf-markdown-v1', 'passed': True,
           'tests': ['markdown-heading-anchors', 'pdf', 'epub', 'view-render']},
          open(sys.argv[1], 'w'), sort_keys=True)
PY
printf '%s\n' 'PASS libmupdf opens Markdown by itself; PDF, EPUB and view-render still work'
