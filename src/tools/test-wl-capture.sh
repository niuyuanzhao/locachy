#!/bin/bash
# Captures of a private headless labwc (base/wl-capture.c), with each of wlroots'
# renderers: pixman, which has no GPU buffers, and, where this machine has a
# render node, gles2 and vulkan. What is captured into buffers goes through the
# extended display's encoder and the receiver's decoder (test-wl-capture.c).
# No uinput, physical input or display; the output directory must be new.
#   RENDERERS="gles2" only those; EXTDISPLAY_ZERO_COPY=1: a dma-buf that the CPU
#   has to read is a failure (on a machine whose GPU encodes).
set -euo pipefail
src=$(cd "$(dirname "$0")/.." && pwd)
out=${1:?usage: test-wl-capture.sh NEW_ABSOLUTE_OUTPUT_DIRECTORY}
[[ $out = /* && ! -e $out ]] || exit 2
packages="libavcodec libavfilter libavutil libswscale libva egl glesv2 json-c wayland-client"
for need in labwc wayland-scanner; do
    command -v "$need" >/dev/null || { echo "SKIP wl-capture: $need is not installed"; exit 77; }
done
# shellcheck disable=SC2086
pkg-config --exists $packages || { echo "SKIP wl-capture: not all of $packages are installed"; exit 77; }
mkdir -p "$out"
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
# shellcheck disable=SC2046,SC2086
gcc -O2 -g -Wall -Wextra -Werror -D_GNU_SOURCE -I"$src/base/include" -I"$src/base" -I"$src/progs" -I"$src/tools" -I"$BASE_TEST_PROTO" \
    $BASE_CFLAGS $(pkg-config --cflags $packages) -o "$out/test-wl-capture" "$src/tools/test-wl-capture.c" \
    "$src/progs/extdisplay-encode.c" "$src/progs/extdisplay-decode.c" "$src/progs/extdisplay-protocol.c" \
    $BASE_TEST_LINK $(pkg-config --libs $packages)

fails=0
timeout 10 "$out/test-wl-capture" || fails=1
lab=
cleanup() {
    [ -z "$lab" ] || kill "$lab" 2>/dev/null || true
    [ -z "$lab" ] || wait "$lab" 2>/dev/null || true
    lab=
}
trap cleanup EXIT
unset WAYLAND_DISPLAY DISPLAY
nodes=(/dev/dri/renderD*)
for renderer in ${RENDERERS:-pixman gles2 vulkan}; do
    if [ "$renderer" != pixman ] && [ ! -e "${nodes[0]}" ]; then
        echo "SKIP $renderer: this machine has no render node"
        continue
    fi
    run=$out/$renderer
    mkdir -m 700 "$run"
    XDG_RUNTIME_DIR=$run WLR_BACKENDS=headless WLR_RENDERER=$renderer WLR_HEADLESS_OUTPUTS=1 XKB_DEFAULT_LAYOUT=us \
        labwc >"$run/labwc.log" 2>&1 &
    lab=$!
    # Its socket, or its end.
    until [ -S "$run/wayland-0" ] || ! kill -0 "$lab" 2>/dev/null; do sleep .05; done
    if [ -S "$run/wayland-0" ]; then
        XDG_RUNTIME_DIR=$run WAYLAND_DISPLAY=wayland-0 timeout 180 "$out/test-wl-capture" "$renderer" || fails=1
    elif [ "$renderer" = vulkan ]; then
        echo "SKIP vulkan: labwc does not start with it here: $(tail -n 1 "$run/labwc.log")"
    else
        echo "FAIL $renderer: labwc does not start: $(tail -n 3 "$run/labwc.log" | tr '\n' ' ')"
        fails=1
    fi
    cleanup
done
if [ "$fails" = 0 ]; then echo "PASS wl-capture"; else echo "FAIL wl-capture"; exit 1; fi
