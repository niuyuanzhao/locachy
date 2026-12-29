#!/bin/bash
# Verify KWin-style XWayland native fractional scaling on a private headless
# labwc compositor with real Xwayland, wlr-output-management, wlr-screencopy,
# and wlr-virtual-pointer:
#   1. system mode (1920x1080 @ 1.5x): RandR 1280x720, no Xft.dpi added,
#      XSettings 96 DPI, 1-px stripes upscaled (blurred gray pixels)
#   2. SIGHUP live switch to native mode (same Xwayland PID): RandR 1920x1080,
#      Xft.dpi=144 preserving unrelated RESOURCE_MANAGER entries, XSettings
#      144 DPI with Gdk/WindowScalingFactor=1, 1-px stripes rendered 1:1 with
#      zero gray pixels
#   3. virtual pointer hit-testing on managed window, override-redirect popup,
#      and drag outside pressed surface in W-space coordinates
#   4. live output scale changes (2.0x, 1.25x) and mixed-DPI + negative-origin
#      dual-head layout (zero seam, all X11 coords non-negative)
#   5. SIGHUP live switch back to system mode (restores RandR/XSettings,
#      removes managed Xft.dpi while keeping unrelated RESOURCE_MANAGER)
#   6. Xwayland restart recovery under native mode
#
#   test-xwayland-scale.sh OUT [LABWC]
set -euo pipefail
src=$(cd "$(dirname "$0")/.." && pwd)
out=${1:?usage: test-xwayland-scale.sh NEW_ABSOLUTE_OUTPUT_DIRECTORY [LABWC]}
labwc=${2:-/usr/bin/labwc}
[[ $out = /* && ! -e $out ]] || exit 2

for tool in Xwayland gcc pkg-config wayland-scanner "$labwc"; do
    command -v "$tool" >/dev/null || { echo "SKIP $tool is not installed"; exit 77; }
done
if ! grep -q "xwaylandScale" "$labwc" 2>/dev/null; then
    echo "SKIP $labwc does not have LOCachy xwaylandScale support yet"
    exit 77
fi

mkdir -p "$out/cfg" "$out/run"
chmod 0700 "$out/run"
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib" >/dev/null
cc=(gcc -O2 -Wall -Wextra -Werror -I"$src/base/include" -I"$src/base" -I"$BASE_TEST_PROTO")
# shellcheck disable=SC2086
"${cc[@]}" $BASE_CFLAGS "$src/tools/test-xwayland-scale.c" $BASE_TEST_LINK -lxcb -lxcb-randr -o "$out/probe"
# shellcheck disable=SC2086
"${cc[@]}" $BASE_CFLAGS "$src/tools/test-click.c" $BASE_TEST_LINK -o "$out/click"

cat >"$out/cfg/rc.xml" <<'EOF'
<?xml version="1.0"?>
<openbox_config xmlns="http://openbox.org/3.4/rc">
  <core>
    <xwaylandPersistence>yes</xwaylandPersistence>
    <xwaylandScale>system</xwaylandScale>
  </core>
</openbox_config>
EOF

fail=0
check() {
    if eval "$2"; then
        printf 'PASS %s\n' "$1"
    else
        printf 'FAIL %s\n' "$1"
        fail=1
    fi
}

comp=
win=
cleanup() {
    [ -z "$win" ] || { kill "$win" 2>/dev/null || true; wait "$win" 2>/dev/null || true; }
    [ -z "$comp" ] || { kill "$comp" 2>/dev/null || true; wait "$comp" 2>/dev/null || true; }
}
trap cleanup EXIT

cat >"$out/cfg/xinitrc" <<EOF
#!/bin/sh
printf '%s\n' "\$DISPLAY" >>"$out/displays"
EOF
chmod +x "$out/cfg/xinitrc"

export XDG_RUNTIME_DIR="$out/run"
WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=2 \
    "$labwc" -C "$out/cfg" -c "$out/cfg/rc.xml" >"$out/labwc.log" 2>&1 &
comp=$!

for _ in $(seq 1 100); do
    kill -0 "$comp" 2>/dev/null || { echo "FAIL labwc exited early"; cat "$out/labwc.log"; exit 1; }
    [ -S "$out/run/wayland-0" ] && [ -s "$out/displays" ] && break
    sleep 0.05
done
export WAYLAND_DISPLAY=wayland-0
disp=$(head -n 1 "$out/displays" 2>/dev/null || true)
[ -n "$disp" ] || { echo "FAIL Xwayland did not publish DISPLAY via xinitrc"; cat "$out/labwc.log"; exit 1; }
export DISPLAY="$disp"
xw_pid() { ps -eo pid=,args= | awk -v d="$disp" '$2 ~ /(^|\/)Xwayland$/ && $3 == d { print $1; exit }'; }
xw1=$(xw_pid)
[ -n "$xw1" ] || { echo "FAIL cannot locate Xwayland PID for $disp"; cat "$out/labwc.log"; exit 1; }

wait_info() {
    local want=$1 outf=$2
    for _ in $(seq 1 60); do
        "$out/probe" info >"$outf" 2>/dev/null || true
        grep -q "$want" "$outf" && return 0
        sleep 0.05
    done
    return 1
}

# Single 1920x1080 @ 1.5x output (HEADLESS-2 disabled initially)
"$out/probe" layout HEADLESS-1 1920 1080 1.5 0 0 >"$out/layout1.out"
wait_info "RANDR=1280x720+0+0" "$out/info-sys.out" || true

# Seed an unrelated RESOURCE_MANAGER entry before toggling modes
"$out/probe" setrm $'LOCachy.keep:\tyes\n'
"$out/probe" info >"$out/info-sys.out"
check "system mode: RandR reports logical 1280x720 at 1.5x" \
    "grep -q 'RANDR=1280x720+0+0' '$out/info-sys.out'"
check "system mode: Xft.dpi not added, unrelated RESOURCE_MANAGER kept, XSettings at 96 DPI" \
    "grep -q 'RM=LOCachy.keep:	yes;' '$out/info-sys.out' && ! grep -q 'Xft.dpi:' '$out/info-sys.out' && grep -q 'Gdk/WindowScalingFactor=1 Xft/DPI=98304' '$out/info-sys.out'"

"$out/probe" window 100 100 400 260 >"$out/win-sys.out" 2>&1 &
win=$!
for _ in $(seq 1 60); do grep -q '^DRAWN ' "$out/win-sys.out" && break; sleep 0.05; done
sleep 0.1
"$out/probe" stripes 150 150 600 390 >"$out/stripes-sys.out"
check "system mode: 1-px stripes upscaled by compositor produce blurred gray pixels ($(cat "$out/stripes-sys.out"))" \
    "python3 -c 'import re,sys; s=open(sys.argv[1]).read(); g=int(re.search(r\"gray=(\d+)\",s).group(1)); sys.exit(0 if g>100 else 1)' '$out/stripes-sys.out'"
kill "$win" 2>/dev/null || true; wait "$win" 2>/dev/null || true; win=

# 2. Live SIGHUP switch to native mode
sed -i 's/<xwaylandScale>system/<xwaylandScale>native/' "$out/cfg/rc.xml"
kill -HUP "$comp"
wait_info "RANDR=1920x1080+0+0" "$out/info-nat.out" || true
check "native mode via SIGHUP: same Xwayland PID, RandR updates live to 1920x1080" \
    "[ \"\$(xw_pid)\" = \"$xw1\" ] && grep -q 'RANDR=1920x1080+0+0' '$out/info-nat.out'"
check "native mode: Xft.dpi=144 merged with existing resource, XSettings at 144 DPI and factor 1" \
    "grep -q 'LOCachy.keep:	yes;' '$out/info-nat.out' && grep -q 'Xft.dpi:	144;' '$out/info-nat.out' && grep -q 'Gdk/UnscaledDPI=147456 Gdk/WindowScalingFactor=1 Xft/DPI=147456' '$out/info-nat.out'"

"$out/probe" window 150 150 600 390 popup >"$out/win-nat.out" 2>&1 &
win=$!
for _ in $(seq 1 60); do grep -q '^DRAWN ' "$out/win-nat.out" && break; sleep 0.05; done
sleep 0.1
# Sample y=160..240 (above the popup at y=300..390) to inspect main window 1-px stripes
"$out/probe" stripes 150 160 600 80 >"$out/stripes-nat.out"
check "native mode: 1-px stripes render 1:1 with zero gray blur ($(cat "$out/stripes-nat.out"))" \
    "python3 -c 'import re,sys; s=open(sys.argv[1]).read(); b=int(re.search(r\"black=(\d+)\",s).group(1)); w=int(re.search(r\"white=(\d+)\",s).group(1)); g=int(re.search(r\"gray=(\d+)\",s).group(1)); t=int(re.search(r\"transitions=(\d+)\",s).group(1)); sys.exit(0 if g==0 and b>=280 and w>=280 and t>=550 else 1)' '$out/stripes-nat.out'"

# 3. Pointer hit-testing on managed window (100,100..500,360 logical -> 150,150..750,540 X11)
# Click at logical (200, 180) on 1280x720 logical layout -> expect event=(150,120), root=(300,270)
"$out/click" 200 180 1280 720 left
# Click on override-redirect popup (X11 450,300 150x90 -> logical 300,200 100x60) at logical (340, 220)
# -> expect event=(60,30), root=(510,330)
"$out/click" 340 220 1280 720 left
# Drag from inside main window logical (140, 180) to 30 logical px left of left edge (70, 180)
# -> expect negative motion event_x near -45 (scaled by 1.5, not -30)
"$out/probe" drag 140 180 70 180 1280 720
sleep 0.1
check "native mode: pointer clicks hit exact 1.5x X11 coordinates on managed window and override-redirect popup" \
    "python3 - '$out/win-nat.out' <<'PY'
import re, sys
txt = open(sys.argv[1]).read()
m_main = re.search(r'CLICK win=main event=(-?\d+),(-?\d+) root=(-?\d+),(-?\d+)', txt)
m_pop = re.search(r'CLICK win=popup event=(-?\d+),(-?\d+) root=(-?\d+),(-?\d+)', txt)
m_drag = [int(x) for x in re.findall(r'MOTION event=(-?\d+),', txt)]
ok = bool(m_main and m_pop and m_drag)
if ok:
    mx, my, mrx, mry = map(int, m_main.groups())
    px, py, prx, pry = map(int, m_pop.groups())
    ok = (abs(mx - 150) <= 2 and abs(my - 120) <= 2 and abs(mrx - 300) <= 2 and abs(mry - 270) <= 2
          and abs(px - 60) <= 2 and abs(py - 30) <= 2 and abs(prx - 510) <= 2 and abs(pry - 330) <= 2
          and min(m_drag) <= -40 and min(m_drag) >= -50)
if not ok:
    print(txt, file=sys.stderr)
sys.exit(0 if ok else 1)
PY"

# 4. Live scale changes (2.0x and 1.25x) + verify window preserves logical 400x260 -> 800x520 / 500x325!
"$out/probe" layout HEADLESS-1 1920 1080 2.0 0 0 >"$out/layout2.out"
wait_info "Xft.dpi:	192;" "$out/info-2x.out" || true
for _ in $(seq 1 40); do grep -q 'CONFIG pos=200,200 size=800x520' "$out/win-nat.out" && break; sleep 0.05; done
check "native mode: live scale change to 2.0x updates RandR 1920x1080, 192 DPI, and keeps window logical size (800x520)" \
    "grep -q 'RANDR=1920x1080+0+0' '$out/info-2x.out' && grep -q 'Xft.dpi:	192;' '$out/info-2x.out' && grep -q 'Xft/DPI=196608' '$out/info-2x.out' && grep -q 'CONFIG pos=200,200 size=800x520' '$out/win-nat.out'"

"$out/probe" layout HEADLESS-1 1920 1080 1.25 0 0 >"$out/layout125.out"
wait_info "Xft.dpi:	120;" "$out/info-125x.out" || true
for _ in $(seq 1 40); do grep -q 'CONFIG pos=125,125 size=500x325' "$out/win-nat.out" && break; sleep 0.05; done
check "native mode: live scale change to 1.25x updates RandR 1920x1080, 120 DPI, and keeps window logical size (500x325)" \
    "grep -q 'RANDR=1920x1080+0+0' '$out/info-125x.out' && grep -q 'Xft.dpi:	120;' '$out/info-125x.out' && grep -q 'Xft/DPI=122880' '$out/info-125x.out' && grep -q 'CONFIG pos=125,125 size=500x325' '$out/win-nat.out'"

# Dual head: HEADLESS-2 at (-1280, 0) 1280x720 @ 1.0x, HEADLESS-1 at (0, 0) 1920x1080 @ 1.5x
# S = max(1.0, 1.5) = 1.5; X-only origin shifts -1280 -> 0 so both sit seamlessly at +0+0 and +1920+0.
"$out/probe" layout HEADLESS-1 1920 1080 1.5 0 0 HEADLESS-2 1280 720 1.0 -1280 0 >"$out/layout-dual.out"
wait_info "1920x1080+1920+0" "$out/info-dual.out" || true
check "native mode: mixed 1.5x+1.0x with negative logical origin tiles seamlessly at non-negative X11 coords" \
    "grep -q '1920x1080+0+0' '$out/info-dual.out' && grep -q '1920x1080+1920+0' '$out/info-dual.out' && grep -q 'Xft.dpi:	144;' '$out/info-dual.out'"

# Back to single 1.5x head and SIGHUP switch back to system mode while window is open
"$out/probe" layout HEADLESS-1 1920 1080 1.5 0 0 >"$out/layout-back.out"
sed -i 's/<xwaylandScale>native/<xwaylandScale>system/' "$out/cfg/rc.xml"
kill -HUP "$comp"
wait_info "RANDR=1280x720+0+0" "$out/info-sys2.out" || true
check "SIGHUP switch back to system mode: RandR 1280x720, Xft.dpi removed, unrelated resource kept, XSettings 96 DPI" \
    "grep -q 'RANDR=1280x720+0+0' '$out/info-sys2.out' && grep -q 'LOCachy.keep:	yes;' '$out/info-sys2.out' && ! grep -q 'Xft.dpi:' '$out/info-sys2.out' && grep -q 'Xft/DPI=98304' '$out/info-sys2.out'"
kill "$win" 2>/dev/null || true; wait "$win" 2>/dev/null || true; win=

# 6. Xwayland restart recovery under native mode
sed -i 's/<xwaylandScale>system/<xwaylandScale>native/' "$out/cfg/rc.xml"
kill -HUP "$comp"
wait_info "RANDR=1920x1080+0+0" "$out/info-nat2.out" || true
kill -KILL "$xw1" 2>/dev/null || true
for _ in $(seq 1 80); do
    [ "$(wc -l <"$out/displays" 2>/dev/null || echo 0)" -ge 2 ] && break
    sleep 0.05
done
xw2=$(xw_pid)
wait_info "Xft.dpi:	144;" "$out/info-restart.out" || true
check "Xwayland restart under native mode: new Xwayland ($xw1 -> $xw2) restores 1920x1080, Xft.dpi=144, XSettings 144 DPI" \
    "[ -n \"$xw2\" ] && [ \"$xw2\" != \"$xw1\" ] && grep -q 'RANDR=1920x1080+0+0' '$out/info-restart.out' && grep -q 'Xft.dpi:	144;' '$out/info-restart.out' && grep -q 'Xft/DPI=147456' '$out/info-restart.out'"

[ "$fail" = 0 ] && echo "ALL PASSED (logs: $out)" || { echo "SOME FAILED (logs: $out)"; cat "$out/labwc.log"; }
exit "$fail"
