#!/bin/bash
# test-shot.sh: locachy-shot on a headless labwc with two screens (1 and 1.5),
# as root on a built system. Uses virtual keyboard and pointer (no uinput,
# empty /dev/input) in private mount and PID namespaces.
#   1. locachy-shot -f -b -C -o $out/full.png: full desktop capture stitched
#      across outputs (2133x720) with window colours, path copied to clipboard;
#      -f -b -c: the same image as image/png in the clipboard, nothing saved
#   2. locachy-shot -m -b -o $out/current.png: current screen capture
#   3. locachy-shot -a -b -o $out/active.png: active window capture via
#      ext-foreign-toplevel-image-capture-source-v1, exact window size (160x100)
#      and colour (4488cc)
#   4. Interactive region mode (locachy-shot -r): drag a region (300x200), the
#      toolbar's buttons inside its frame on both screens, draw an arrow,
#      Return: the 300x200 image with the arrow (da4453) in the clipboard and
#      no file; again with Ctrl+S: ~/Pictures/Screenshots/Screenshot_*.png,
#      300x200, owned by uid 1000
#   4c. A drag that ends inside the toolbar still follows the pointer: the
#      toolbar is hidden while the drag lasts, as in Spectacle
#   4d. Moving a captured window keeps its pixels; resizing exports a screen crop
#   4e. Touch-only selection, SE resize with jitter filtering, HUD Copy (exact
#       pixels), and HUD Cancel with slide-off rejection
#   5. Escape clears the tool, then selection, then cancels without writing a
#      file
# Tested with both pixman and gles2 (XBGR8888) renderers.
set -u
src=$(cd "$(dirname "$0")/.." && pwd)
out=/var/tmp/locachy-shot-test
rm -rf "$out"
install -d -o 1000 -g 1000 "$out" # locachy-shot saves as the user, for root too
cd "$out"

# The base library (tools/base-library.sh), with the Wayland protocols' code;
# every program and client below links it.
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib" || exit 1
cc="gcc -O2 -Wall -Wextra -Werror -D_GNU_SOURCE $BASE_CFLAGS -I$src/base/include -I$src/base -I$BASE_TEST_PROTO"
# make.sh's LIB_IME: Rime before the shared libraries.
ime_link="${BASE_TEST_LINK%"$BASE_LIBS"} $IME_LIBS $BASE_LIBS"
# labwc-control, clipboard, locachy-shot and locachy-bar as make.sh builds them.
$cc -o labwc-control "$src/progs/labwc-control.c" $BASE_TEST_LINK || exit 1
$cc -o clipboard "$src/progs/clipboard.c" $BASE_TEST_LINK || exit 1
$cc -o locachy-shot "$src/progs/shot.c" \
    $HOOK_THEME_WATCH $HOOK_BASE $HOOK_OPEN $BASE_TEST_LINK || exit 1
$cc -DSHOT_TEST -o shot-touch "$src/progs/shot.c" \
    $HOOK_THEME_WATCH $HOOK_BASE $HOOK_OPEN $BASE_TEST_LINK || exit 1
$cc -o test-window "$src/tools/test-window.c" $BASE_TEST_LINK || exit 1
$cc -o test-screenshot "$src/tools/test-screenshot.c" $BASE_TEST_LINK || exit 1
$cc -o test-click "$src/tools/test-click.c" $BASE_TEST_LINK || exit 1
$cc -o test-keys "$src/tools/test-keys.c" $BASE_TEST_LINK || exit 1
$cc $IME_CFLAGS -o locachy-bar "$src/progs/bar.c" $HOOK_THEME $HOOK_BASE $HOOK_BAR $HOOK_OPEN $ime_link || exit 1

cat >test-drag.c <<'EOF'
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <linux/input-event-codes.h>
#include <wayland-client.h>
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"

static struct wl_seat *seat;
static struct zwlr_virtual_pointer_manager_v1 *manager;

static void global(void *data, struct wl_registry *r, uint32_t name, const char *iface, uint32_t v)
{
    (void)data; (void)v;
    if (strcmp(iface, wl_seat_interface.name) == 0 && !seat)
        seat = wl_registry_bind(r, name, &wl_seat_interface, 1);
    else if (strcmp(iface, zwlr_virtual_pointer_manager_v1_interface.name) == 0)
        manager = wl_registry_bind(r, name, &zwlr_virtual_pointer_manager_v1_interface, 1);
}
static void global_remove(void *data, struct wl_registry *r, uint32_t name) { (void)data; (void)r; (void)name; }
static const struct wl_registry_listener reg_listener = { global, global_remove };

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

int main(int argc, char **argv)
{
    if (argc < 7) return 2;
    int x0 = atoi(argv[1]), y0 = atoi(argv[2]), x1 = atoi(argv[3]), y1 = atoi(argv[4]);
    uint32_t w = (uint32_t)atoi(argv[5]), h = (uint32_t)atoi(argv[6]);
    struct wl_display *dpy = wl_display_connect(NULL);
    if (!dpy) return 1;
    wl_registry_add_listener(wl_display_get_registry(dpy), &reg_listener, NULL);
    wl_display_roundtrip(dpy);
    if (!manager) return 1;
    struct zwlr_virtual_pointer_v1 *p = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(manager, seat);
    wl_display_roundtrip(dpy);
    usleep(250000);
    zwlr_virtual_pointer_v1_motion_absolute(p, now_ms(), (uint32_t)x0, (uint32_t)y0, w, h);
    zwlr_virtual_pointer_v1_frame(p);
    wl_display_roundtrip(dpy);
    usleep(50000);
    zwlr_virtual_pointer_v1_button(p, now_ms(), BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    zwlr_virtual_pointer_v1_frame(p);
    wl_display_roundtrip(dpy);
    int steps = 10;
    for (int i = 1; i <= steps; i++) {
        int cx = x0 + (x1 - x0) * i / steps;
        int cy = y0 + (y1 - y0) * i / steps;
        usleep(15000);
        zwlr_virtual_pointer_v1_motion_absolute(p, now_ms(), (uint32_t)cx, (uint32_t)cy, w, h);
        zwlr_virtual_pointer_v1_frame(p);
        wl_display_flush(dpy);
    }
    wl_display_roundtrip(dpy);
    usleep(50000);
    zwlr_virtual_pointer_v1_button(p, now_ms(), BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
    zwlr_virtual_pointer_v1_frame(p);
    wl_display_roundtrip(dpy);
    usleep(80000);
    zwlr_virtual_pointer_v1_destroy(p);
    wl_display_roundtrip(dpy);
    wl_display_disconnect(dpy);
    return 0;
}
EOF
$cc -o test-drag test-drag.c $BASE_TEST_LINK || exit 1

cat >png-info.c <<'EOF'
#include <png.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    FILE *fp = fopen(argv[1], "rb");
    if (!fp) return 1;
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop info = png ? png_create_info_struct(png) : NULL;
    if (!png || !info || setjmp(png_jmpbuf(png))) return 1;
    png_init_io(png, fp);
    png_read_info(png, info);
    int w = (int)png_get_image_width(png, info);
    int h = (int)png_get_image_height(png, info);
    int ct = png_get_color_type(png, info);
    int bd = png_get_bit_depth(png, info);
    if (bd == 16) png_set_strip_16(png);
    if (ct == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (ct == PNG_COLOR_TYPE_GRAY && bd < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (ct == PNG_COLOR_TYPE_GRAY || ct == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);
    if (ct & PNG_COLOR_MASK_ALPHA) png_set_strip_alpha(png);
    png_read_update_info(png, info);

    uint8_t *row = malloc((size_t)w * 3);
    long count = 0;
    int raw = argc > 2 && !strcmp(argv[2], "--rgb");
    uint32_t target = argc > 2 && !raw ? (uint32_t)strtoul(argv[2], NULL, 16) : 0;
    for (int y = 0; y < h; y++) {
        png_read_row(png, row, NULL);
        if (raw) {
            if (fwrite(row, 3, (size_t)w, stdout) != (size_t)w) return 1;
        } else if (argc > 2) {
            for (int x = 0; x < w; x++) {
                uint32_t c = ((uint32_t)row[x * 3] << 16) | ((uint32_t)row[x * 3 + 1] << 8) | row[x * 3 + 2];
                if (c == target) count++;
            }
        }
    }
    free(row);
    png_destroy_read_struct(&png, &info, NULL);
    fclose(fp);
    if (!raw) {
        if (argc > 2) printf("%dx%d %ld\n", w, h, count);
        else printf("%dx%d\n", w, h);
    }
    return 0;
}
EOF
$cc $(pkg-config --cflags libpng) -o png-info png-info.c $BASE_TEST_LINK $(pkg-config --libs libpng) || exit 1

cat >png-quadrants.c <<'EOF'
#include <png.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/* Find the bounding boxes of test-window --striped's four quadrants (TL red
 * e02020, TR green 20c040, BL blue 2060e0, BR yellow e0c020) inside a PNG and
 * print "WxH ok" when all four appear in upright order (TL above BL, TL left of
 * TR, TR above BR, BL left of BR) with >= 1000 pixels each, else "WxH bad". */
int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    FILE *fp = fopen(argv[1], "rb");
    if (!fp) return 1;
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop info = png ? png_create_info_struct(png) : NULL;
    if (!png || !info || setjmp(png_jmpbuf(png))) return 1;
    png_init_io(png, fp);
    png_read_info(png, info);
    int w = (int)png_get_image_width(png, info), h = (int)png_get_image_height(png, info);
    int ct = png_get_color_type(png, info), bd = png_get_bit_depth(png, info);
    if (bd == 16) png_set_strip_16(png);
    if (ct == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (ct == PNG_COLOR_TYPE_GRAY && bd < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (ct == PNG_COLOR_TYPE_GRAY || ct == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);
    if (ct & PNG_COLOR_MASK_ALPHA) png_set_strip_alpha(png);
    png_read_update_info(png, info);
    static const uint32_t col[4] = { 0xe02020u, 0x20c040u, 0x2060e0u, 0xe0c020u };
    double sx[4] = {0}, sy[4] = {0};
    long cnt[4] = {0};
    int bx0 = w, by0 = h, bx1 = -1, by1 = -1;
    uint8_t *row = malloc((size_t)w * 3);
    for (int y = 0; y < h; y++) {
        png_read_row(png, row, NULL);
        for (int x = 0; x < w; x++) {
            uint32_t c = ((uint32_t)row[x * 3] << 16) | ((uint32_t)row[x * 3 + 1] << 8) | row[x * 3 + 2];
            for (int k = 0; k < 4; k++) {
                if (c == col[k]) {
                    sx[k] += x; sy[k] += y; cnt[k]++;
                    if (x < bx0) bx0 = x;
                    if (x > bx1) bx1 = x;
                    if (y < by0) by0 = y;
                    if (y > by1) by1 = y;
                }
            }
        }
    }
    free(row);
    png_destroy_read_struct(&png, &info, NULL);
    fclose(fp);
    int ok = 1;
    for (int k = 0; k < 4; k++) if (cnt[k] < 1000) ok = 0;
    if (ok) {
        double cx[4], cy[4];
        for (int k = 0; k < 4; k++) { cx[k] = sx[k] / cnt[k]; cy[k] = sy[k] / cnt[k]; }
        ok = cx[0] < cx[1] && cx[2] < cx[3] && cy[0] < cy[2] && cy[1] < cy[3];
    }
    printf("%dx%d %s %d %d %d %d\n", w, h, ok ? "ok" : "bad", bx0, by0, bx1 + 1, by1 + 1);
    return 0;
}
EOF
$cc $(pkg-config --cflags libpng) -o png-quadrants png-quadrants.c $BASE_TEST_LINK $(pkg-config --libs libpng) || exit 1

# The toolbar inside its frame: on every row with button pixels (BTN_BG,
# 31363b), the panel's border (HIGHLIGHT, 3daee9) is left and right of them.
# Prints the rows with buttons and the rows where a button sticks out.
cat >hud-inside.py <<'EOF'
import sys
data = open(sys.argv[1], 'rb').read()
magic, size, depth, px = data.split(b'\n', 3)
w, h = map(int, size.split())
btn, hi = bytes.fromhex('31363b'), bytes.fromhex('3daee9')
rows = bad = 0
for y in range(h):
    row = px[y * w * 3:(y + 1) * w * 3]
    b = [x for x in range(w) if row[3 * x:3 * x + 3] == btn]
    if not b:
        continue
    e = [x for x in range(w) if row[3 * x:3 * x + 3] == hi]
    rows += 1
    if not e or min(e) >= min(b) or max(e) <= max(b):
        bad += 1
print(rows, bad)
EOF

mkdir -p etc
cp -a /etc/locachy/. etc/
rm -rf etc/containers && mkdir etc/containers
printf "HEADLESS-1=origin,1280x720,1\nHEADLESS-2=right,preferred,1.5\n" >etc/monitors.conf
python3 - "$src/link/labwc-rc.xml" etc/labwc/rc.xml <<'EOF'
import sys
s = open(sys.argv[1]).read().replace("TERMINAL-KEY", "C-A-t").replace("HOME-KEY", "W-Escape")
s = "".join(line for line in s.replace("LOCK-KEY", "W-l").splitlines(True) if "IME-KEY" not in line)
rules = """<windowRules>
  <windowRule title="First:*"><action name="MoveToOutput" output="HEADLESS-1"/></windowRule>
  <windowRule title="Second:*"><action name="MoveToOutput" output="HEADLESS-2"/></windowRule>
</windowRules>
"""
open(sys.argv[2], "w").write(s.replace("</openbox_config>", rules + "</openbox_config>"))
EOF

run_suite() {
    export out src SHOT_RENDERER="$1"
    printf "HEADLESS-1=origin,1280x720,1\nHEADLESS-2=right,preferred,1.5\n" >"$out/etc/monitors.conf"
    echo "=== Renderer: $SHOT_RENDERER ==="
    unshare --mount --propagation private --pid --fork --kill-child --mount-proc bash -c '
    set -u
    fail=0
    check() { if eval "$2"; then echo "PASS [$SHOT_RENDERER] $1"; else echo "FAIL [$SHOT_RENDERER] $1"; fail=1; fi; }
    mkdir -p /run/user /run/locachy /dev/input
    mount -t tmpfs -o mode=0755 tmpfs /run/user
    mkdir -m 0700 /run/user/0
    export XDG_RUNTIME_DIR=/run/user/0
    mount -t tmpfs -o mode=0755 tmpfs /run/locachy
    mount -t tmpfs -o mode=0755 tmpfs /dev/input
    mount --bind $out/etc /etc/locachy
    mkdir -p $out/rime-upper $out/rime-work $out/bin-upper $out/bin-work
    mount -t overlay overlay -o lowerdir=/var/lib/locachy/rime,upperdir=$out/rime-upper,workdir=$out/rime-work \
        /var/lib/locachy/rime
    mount -t overlay overlay -o lowerdir=/usr/local/bin,upperdir=$out/bin-upper,workdir=$out/bin-work /usr/local/bin
    cp $out/locachy-shot /usr/local/bin/locachy-shot

    user_home=$(getent passwd 1000 | cut -d: -f6)
    [ -n "$user_home" ] || user_home=/home/tester
    mkdir -p "$user_home"
    mount -t tmpfs -o mode=0755,uid=1000,gid=1000 tmpfs "$user_home"

    WLR_BACKENDS=headless WLR_RENDERER=$SHOT_RENDERER WLR_HEADLESS_OUTPUTS=2 \
        labwc -C /etc/locachy/labwc -c /etc/locachy/labwc/rc.xml >$out/labwc-$SHOT_RENDERER.log 2>&1 &
    for i in $(seq 50); do [ -S /run/user/0/wayland-0 ] && break; sleep 0.1; done
    export WAYLAND_DISPLAY=wayland-0
    $out/clipboard --serve >$out/clipboard-$SHOT_RENDERER.log 2>&1 &
    $out/labwc-control >$out/control-$SHOT_RENDERER.log 2>&1 &
    for i in $(seq 50); do [ -S /run/user/0/locachy-0 ] && break; sleep 0.1; done
    $out/locachy-bar >$out/bar-$SHOT_RENDERER.log 2>&1 &
    sleep 1.2

    L="2133 720"
    up() { pgrep -x locachy-shot >/dev/null; }
    keys() { $out/test-keys "$@" 2>>$out/client.log; }
    click() { $out/test-click "$@" 2>>$out/client.log; }
    drag() { $out/test-drag "$@" 2>>$out/client.log; }

    $out/test-window --title "First: one" >$out/win-one &
    sleep 0.4
    $out/test-window --title "Second: two" >$out/win-two &
    sleep 0.8

    echo "-- 1. Full desktop capture (-f -b -C -o: saved, its path copied)"
    rm -f $out/full.png
    /usr/local/bin/locachy-shot -f -b -C -o $out/full.png
    info=$($out/png-info $out/full.png 4488cc 2>/dev/null || echo "none 0")
    dim=$(echo "$info" | cut -d" " -f1)
    pxs=$(echo "$info" | cut -d" " -f2)
    clip=$($out/clipboard get 2>/dev/null || true)
    check "full.png is valid 2133x720 PNG with window colour ($info) and path in clipboard ($clip)" \
        "[ \"$dim\" = 2133x720 ] && [ \"$pxs\" -ge 16000 ] && [ \"$clip\" = \"$out/full.png\" ]"

    echo "-- 1b. Full desktop straight to the clipboard (-f -b -c), nothing saved"
    rm -rf "$user_home/Pictures/Screenshots"
    /usr/local/bin/locachy-shot -f -b -c
    $out/clipboard get --png >$out/clip-full.png 2>/dev/null
    info=$($out/png-info $out/clip-full.png 4488cc 2>/dev/null || echo "none 0")
    dim=$(echo "$info" | cut -d" " -f1)
    pxs=$(echo "$info" | cut -d" " -f2)
    files=$(ls "$user_home"/Pictures/Screenshots 2>/dev/null | wc -l)
    check "clipboard image/png is the 2133x720 desktop ($info), no file saved ($files)" \
        "[ \"$dim\" = 2133x720 ] && [ \"$pxs\" -ge 16000 ] && [ \"$files\" = 0 ]"

    echo "-- 2. Current screen capture (-m -b -o)"
    rm -f $out/current.png
    /usr/local/bin/locachy-shot -m -b -o $out/current.png
    info=$($out/png-info $out/current.png 4488cc 2>/dev/null || echo "none 0")
    dim=$(echo "$info" | cut -d" " -f1)
    pxs=$(echo "$info" | cut -d" " -f2)
    check "current.png is single screen 1280x720 PNG with window colour ($info)" \
        "[ \"$dim\" = 1280x720 ] && [ \"$pxs\" -ge 10000 ]"

    echo "-- 3. Active window capture (-a -b -o)"
    rm -f $out/active.png
    /usr/local/bin/locachy-shot -a -b -o $out/active.png
    info=$($out/png-info $out/active.png 4488cc 2>/dev/null || echo "none 0")
    dim=$(echo "$info" | cut -d" " -f1)
    pxs=$(echo "$info" | cut -d" " -f2)
    check "active.png is exact window size 160x100 and colour 4488cc ($info)" \
        "[ \"$dim\" = 160x100 ] && [ \"$pxs\" = 16000 ]"

    echo "-- 4. Interactive region mode (-r): drag region, toolbar inside its frame, annotate, Return copies"
    rm -rf "$user_home/Pictures/Screenshots"
    $out/clipboard clear
    /usr/local/bin/locachy-shot -r >$out/shot-ui.log 2>&1 &
    for i in $(seq 30); do up && break; sleep 0.1; done
    sleep 0.6
    check "interactive locachy-shot -r overlay is up" "up"
    # Drag a 300x200 region from (100, 100) to (400, 300) on HEADLESS-1
    drag 100 100 400 300 $L
    sleep 0.3
    $out/test-screenshot $out/hud-$SHOT_RENDERER 2>>$out/client.log
    inside1=$(python3 -I $out/hud-inside.py $out/hud-$SHOT_RENDERER-HEADLESS-1.ppm 2>/dev/null || echo "0 -1")
    inside2=$(python3 -I $out/hud-inside.py $out/hud-$SHOT_RENDERER-HEADLESS-2.ppm 2>/dev/null || echo "0 -1")
    check "toolbar buttons inside the panel (rows, outside: $inside1 at 1, $inside2 at 1.5)" \
        "[ \"${inside1%% *}\" -gt 0 ] && [ \"${inside1##* }\" = 0 ] && [ \"${inside2##* }\" = 0 ]"
    # Find the Region button on the HUD below the selection.
    read -r region_x region_y <<<"$(python3 - "$out/hud-$SHOT_RENDERER-HEADLESS-1.ppm" <<"EOF"
import sys
p = open(sys.argv[1], "rb").read().split(b"\n", 3)
w, h = map(int, p[1].split())
accent = bytes.fromhex("3daee9") * 50
for y in range(304, h):  # below the selection frame (rows 299-302)
    row = p[3][y * w * 3:(y + 1) * w * 3]
    x = row.find(accent)
    if x >= 0 and x % 3 == 0:
        # The active Region button is the first wide accent fill inside the HUD.
        for by in range(y + 6, min(y + 80, h)):
            bx = p[3][by * w * 3:(by + 1) * w * 3].find(accent)
            if bx >= 0 and bx % 3 == 0:
                print(bx // 3 + 12, by + 3)
                break
        break
EOF
)"
    check "HUD Region button has a test point" "[ -n \"$region_x\" ] && [ -n \"$region_y\" ]"
    # Clicking Region clears the tool, but pressing R after re-enabling it does not.
    keys 1
    if [ -n "$region_x" ] && [ -n "$region_y" ]; then click "$region_x" "$region_y" $L; fi
    keys 1 r
    sleep 0.2
    drag 150 150 300 250 $L
    sleep 0.3
    # Return: the image to the clipboard, nothing saved
    keys Return
    for i in $(seq 30); do ! up && break; sleep 0.1; done
    $out/clipboard get --png >$out/clip-region.png 2>/dev/null
    info=$($out/png-info $out/clip-region.png da4453 2>/dev/null || echo "none 0")
    dim=$(echo "$info" | cut -d" " -f1)
    annopx=$(echo "$info" | cut -d" " -f2)
    files=$(ls "$user_home"/Pictures/Screenshots 2>/dev/null | wc -l)
    check "Return copied the 300x200 region with the arrow ($info) to the clipboard, no file ($files)" \
        "! up && [ \"$dim\" = 300x200 ] && [ \"$annopx\" -ge 100 ] && [ \"$files\" = 0 ]"

    echo "-- 4b. Interactive region mode: Ctrl+S saves the file"
    /usr/local/bin/locachy-shot -r >>$out/shot-ui.log 2>&1 &
    for i in $(seq 30); do up && break; sleep 0.1; done
    sleep 0.6
    drag 100 100 400 300 $L
    sleep 0.3
    keys Ctrl+s
    for i in $(seq 30); do ! up && break; sleep 0.1; done
    saved=$(ls "$user_home"/Pictures/Screenshots/Screenshot_*.png 2>/dev/null | head -n 1)
    info=$([ -n "$saved" ] && $out/png-info "$saved" 4488cc 2>/dev/null || echo "none 0")
    dim=$(echo "$info" | cut -d" " -f1)
    owner=$([ -n "$saved" ] && stat -c "%u:%g" "$saved" || echo "none")
    dir_owner=$([ -d "$user_home/Pictures/Screenshots" ] && stat -c "%u:%g" "$user_home/Pictures/Screenshots" || echo "none")
    check "saved $saved is 300x200 ($info) and owned by 1000:1000 ($owner, dir $dir_owner)" \
        "! up && [ -n \"$saved\" ] && [ \"$dim\" = 300x200 ] && [ \"$owner\" = 1000:1000 ] && [ \"$dir_owner\" = 1000:1000 ]"

    echo "-- 4b2. A failed Save keeps the selection; the Copy button exports the same image as Return"
    $out/clipboard clear
    mkdir -p $out/not-a-file
    /usr/local/bin/locachy-shot -r -o $out/not-a-file >$out/shot-retry.log 2>&1 &
    for i in $(seq 30); do up && break; sleep 0.1; done
    sleep 0.6
    drag 100 100 400 300 $L
    sleep 0.3
    keys 1
    sleep 0.2
    drag 150 150 300 250 $L
    sleep 0.3
    $out/test-screenshot $out/hud-before-retry-$SHOT_RENDERER 2>>$out/client.log
    keys Ctrl+s
    sleep 0.4
    check "saving onto a directory fails without leaving the overlay" "up && [ -d $out/not-a-file ]"
    $out/test-screenshot $out/hud-retry-$SHOT_RENDERER 2>>$out/client.log
    check "Save failure is drawn in the HUD" \
        "[ -s $out/hud-before-retry-$SHOT_RENDERER-HEADLESS-1.ppm ] && [ -s $out/hud-retry-$SHOT_RENDERER-HEADLESS-1.ppm ] && \
         ! cmp -s $out/hud-before-retry-$SHOT_RENDERER-HEADLESS-1.ppm $out/hud-retry-$SHOT_RENDERER-HEADLESS-1.ppm"
    read -r copy_x copy_y <<<"$(python3 - "$out/hud-retry-$SHOT_RENDERER-HEADLESS-1.ppm" <<"EOF"
import sys
p = open(sys.argv[1], "rb").read().split(b"\n", 3)
w, h = map(int, p[1].split())
# Copy is the leftmost button on the first HUD row, below this selection.
for y in range(304, h):
    row = p[3][y * w * 3:(y + 1) * w * 3]
    x = row.find(bytes.fromhex("31363b") * 10)
    if x >= 0 and x % 3 == 0:
        print(x // 3 + 5, y + 2)
        break
EOF
)"
    check "Copy button is still visible after Save failure" "[ -n \"$copy_x\" ] && [ -n \"$copy_y\" ]"
    if [ -n "$copy_x" ] && [ -n "$copy_y" ]; then click "$copy_x" "$copy_y" $L; fi
    for i in $(seq 30); do ! up && break; sleep 0.1; done
    $out/clipboard get --png >$out/clip-retry.png 2>/dev/null
    check "clicking Copy exports exactly the same annotated PNG as Return" \
        "! up && cmp -s $out/clip-region.png $out/clip-retry.png"
    if up; then pkill -x locachy-shot; fi

    echo "-- 4c. A drag that runs into the toolbar keeps following the pointer (Spectacle hides it while pressed)"
    $out/clipboard clear
    /usr/local/bin/locachy-shot -r >>$out/shot-ui.log 2>&1 &
    for i in $(seq 30); do up && break; sleep 0.1; done
    sleep 0.6
    # With nothing selected the toolbar sits at the bottom of HEADLESS-1;
    # find its top border and end the drag inside it.
    $out/test-screenshot $out/hud-empty-$SHOT_RENDERER 2>>$out/client.log
    read -r tb_x tb_y <<<"$(python3 - "$out/hud-empty-$SHOT_RENDERER-HEADLESS-1.ppm" <<"EOF"
import sys
p = open(sys.argv[1], "rb").read().split(b"\n", 3)
w, h = map(int, p[1].split())
px = bytes.fromhex("3daee9")
for y in range(360, h):
    row = p[3][y * w * 3:(y + 1) * w * 3]
    x = row.find(px * 50)
    if x >= 0 and x % 3 == 0:
        end = x // 3
        while end + 1 < w and row[(end + 1) * 3:(end + 2) * 3] == px:
            end += 1
        print(end - 25, y + 12)  # the right end, so the drag can start 300 px to its left
        break
EOF
)"
    check "toolbar found at the bottom with nothing selected ($tb_x, $tb_y)" \
        "[ -n \"$tb_x\" ] && [ -n \"$tb_y\" ] && [ \"$tb_x\" -ge 300 ]"
    if [ -n "$tb_x" ] && [ -n "$tb_y" ] && [ "$tb_x" -ge 300 ]; then
        drag $((tb_x - 300)) 200 "$tb_x" "$tb_y" $L
        sleep 0.3
        keys Return
        for i in $(seq 30); do ! up && break; sleep 0.1; done
        $out/clipboard get --png >$out/clip-through.png 2>/dev/null
        info=$($out/png-info $out/clip-through.png 4488cc 2>/dev/null || echo "none 0")
        dim=$(echo "$info" | cut -d" " -f1)
        check "the selection reached the end of the drag inside the toolbar: 300x$((tb_y - 200)) ($dim)" \
            "! up && [ \"$dim\" = 300x$((tb_y - 200)) ]"
    else
        pkill -x locachy-shot
    fi

    echo "-- 4d. Moving a window capture keeps its pixels; resizing switches to a screen crop"
    for op in move resize; do
        rm -f "$out/shot-$op.png"
        /usr/local/bin/locachy-shot -r -o "$out/shot-$op.png" >>$out/shot-ui.log 2>&1 &
        for i in $(seq 30); do up && break; sleep 0.1; done
        sleep 0.6
        click 640 360 $L move # select the 1280x720 output before centering the 160x100 window
        keys a
        sleep 0.3
        drag 640 360 740 440 $L
        sleep 0.3
        if [ "$op" = resize ]; then
            drag 820 440 860 440 $L # move the right handle 40 pixels
            sleep 0.3
        fi
        keys Ctrl+s
        for i in $(seq 30); do ! up && break; sleep 0.1; done
        check "$op exports the window or crop without leaving the overlay up" "! up && [ -s $out/shot-$op.png ]"
        if up; then pkill -x locachy-shot; fi
    done
    info=$($out/png-info $out/shot-move.png 4488cc 2>/dev/null || echo "none 0")
    check "moving preserves the exact window image ($info)" "[ \"$info\" = \"160x100 16000\" ]"
    info=$($out/png-info $out/shot-resize.png 4488cc 2>/dev/null || echo "none 0")
    check "resizing exports a 200x100 desktop crop ($info)" "[ \"${info%% *}\" = 200x100 ]"

    echo "-- 4e. Touch selects, resizes, copies the exact crop, and cancels"
    $out/clipboard clear
    rm -rf "$user_home/Pictures/Screenshots"
    rm -f "$out/touch-save.png"
    $out/test-screenshot "$out/touch-reference-$SHOT_RENDERER" 2>>$out/client.log
    # Slice the expected 350x240 crop at (300,100) from the desktop before
    # opening the overlay, independently of the gesture and export paths.
    python3 -I - "$out/touch-reference-$SHOT_RENDERER-HEADLESS-1.ppm" >"$out/touch-expected.rgb" <<"EOF"
import sys
magic, size, depth, pixels = open(sys.argv[1], "rb").read().split(b"\n", 3)
assert (magic, size, depth) == (b"P6", b"1280 720", b"255")
assert len(pixels) == 1280 * 720 * 3
for y in range(100, 340):
    start = (y * 1280 + 300) * 3
    sys.stdout.buffer.write(pixels[start:start + 350 * 3])
EOF

    # Wait for a drawn HUD of the requested size, with a bound only to report
    # missing output as a test failure. Coordinates come from its actual hit boxes.
    touch_frame() {
        local tag screen selection
        while read -r -t 5 -u 8 tag screen selection copy_x copy_y cancel_x cancel_y; do
            [ "$tag $screen $selection" = "frame 1280x720 $1" ] && return 0
        done
        return 1
    }
    touch_exit() {
        local rc
        while :; do
            read -r -t 5 -u 8 && continue
            rc=$?
            break
        done
        if [ "$rc" != 1 ]; then
            kill "$touch_pid" 2>/dev/null || true
            wait "$touch_pid"
            return 124
        fi
        wait "$touch_pid"
    }
    touch_start() {
        local label=$1
        shift
        mkfifo "$out/touch-in" "$out/touch-out" || return 1
        "$out/shot-touch" -r "$@" <"$out/touch-in" >"$out/touch-out" 2>"$out/touch-$label-$SHOT_RENDERER.log" &
        touch_pid=$!
        exec 7>"$out/touch-in" 8<"$out/touch-out"
        rm "$out/touch-in" "$out/touch-out"
    }
    touch_start copy -o "$out/touch-save.png" || exit 1
    check "touch overlay draws on HEADLESS-1" "touch_frame 0x0"
    printf "%s\n" "down 1280x720 300 100" "motion 600 300" up >&7
    check "touch drag draws a 300x200 selection" "touch_frame 300x200"
    # A cancelled touch must release the ID and end the drag before resizing.
    printf "%s\n" "down 1280x720 450 200" cancel >&7
    # Start inside the touch radius, but outside the mouse radius, at SE.
    printf "%s\n" "down 1280x720 585 288" "motion 635 328" up >&7
    check "touch drag on the SE handle draws a 350x240 selection after a cancelled touch" "touch_frame 350x240"
    printf "%s\n" "down 1280x720 650 340" "motion 652 340" up >&7
    check "2-pixel touch jitter on the SE handle leaves the selection at 350x240" "touch_frame 350x240"
    printf "%s\n" "down 1280x720 $copy_x $copy_y" up >&7
    # A successful HUD action closes the overlay (and its stdout).
    touch_exit
    touch_status=$?
    exec 7>&- 8<&-
    $out/clipboard get --png >"$out/touch-copy.png" 2>/dev/null
    dim=$($out/png-info "$out/touch-copy.png" 2>/dev/null || true)
    $out/png-info "$out/touch-copy.png" --rgb >"$out/touch-copy.rgb" 2>/dev/null
    check "tapping HUD Copy exports the exact resized PNG without saving a file" \
        "[ $touch_status = 0 ] && [ \"$dim\" = 350x240 ] && cmp -s $out/touch-expected.rgb $out/touch-copy.rgb && [ ! -e $out/touch-save.png ]"

    touch_start cancel || exit 1
    check "a fresh HUD offers Cancel" "touch_frame 0x0"
    # Slide off Cancel before releasing, then draw a selection. A distinct
    # frame size proves the overlay survived instead of matching a queued frame.
    printf "%s\n" "down 1280x720 $cancel_x $cancel_y" "motion 100 100" up \
        "down 1280x720 100 100" "motion 400 300" up >&7
    selection_drawn=0
    if touch_frame 300x200; then selection_drawn=1; fi
    check "sliding off HUD Cancel lets the overlay keep accepting touch input" "[ $selection_drawn = 1 ]"
    if [ "$selection_drawn" = 1 ]; then printf "%s\n" "down 1280x720 $cancel_x $cancel_y" up >&7; fi
    touch_exit
    touch_status=$?
    exec 7>&- 8<&-
    check "tapping HUD Cancel exits normally without writing a screenshot" \
        "[ $touch_status = 1 ] && [ ! -d \"$user_home/Pictures/Screenshots\" ]"

    echo "-- 5. Escape clears tool, then selection, then leaves without writing a file"
    rm -rf "$user_home/Pictures/Screenshots"
    /usr/local/bin/locachy-shot -r >>$out/shot-ui.log 2>&1 &
    for i in $(seq 30); do up && break; sleep 0.1; done
    sleep 0.6
    drag 120 120 320 260 $L
    sleep 0.3
    keys 1 Escape
    sleep 0.4
    check "first Escape clears the tool and keeps overlay up" "up"
    keys Escape
    sleep 0.4
    check "second Escape clears the selection and keeps overlay up" "up"
    keys Escape
    for i in $(seq 30); do ! up && break; sleep 0.1; done
    leftover=$(ls "$user_home"/Pictures/Screenshots/Screenshot_*.png 2>/dev/null | wc -l)
    check "third Escape exits without saving a file (files: $leftover)" "! up && [ \"$leftover\" = 0 ]"

    echo "-- 6. Turned output (transform 90): full, current, active window and region are upright"
    pkill -f "$out/test-window" 2>/dev/null || true
    printf "HEADLESS-1=origin,1280x720,1,transform=90\nHEADLESS-2=right,preferred,1.5\n" >/etc/locachy/monitors.conf.tmp
    mv /etc/locachy/monitors.conf.tmp /etc/locachy/monitors.conf # labwc-control applies it by itself
    sleep 1
    $out/test-window --striped --title "First: turned" >$out/win-turned &
    sleep 0.8
    rm -f $out/turned-cur.png $out/turned-full.png $out/turned-win.png $out/turned-reg.png
    /usr/local/bin/locachy-shot -m -b -o $out/turned-cur.png
    read -r tdim tok tx0 ty0 tx1 ty1 <<<"$($out/png-quadrants $out/turned-cur.png 2>/dev/null || echo "none bad 0 0 0 0")"
    check "turned HEADLESS-1 current capture is upright 720x1280 with quadrant order ($tdim $tok box $tx0,$ty0-$tx1,$ty1)" \
        "[ \"$tdim\" = 720x1280 ] && [ \"$tok\" = ok ]"
    /usr/local/bin/locachy-shot -f -b -o $out/turned-full.png
    read -r fdim fok _ _ _ _ <<<"$($out/png-quadrants $out/turned-full.png 2>/dev/null || echo "none bad 0 0 0 0")"
    check "turned full desktop capture is upright 1573x1280 ($fdim $fok)" \
        "[ \"$fdim\" = 1573x1280 ] && [ \"$fok\" = ok ]"
    /usr/local/bin/locachy-shot -a -b -o $out/turned-win.png
    read -r wdim wok _ _ _ _ <<<"$($out/png-quadrants $out/turned-win.png 2>/dev/null || echo "none bad 0 0 0 0")"
    check "turned active window capture is upright 160x100 ($wdim $wok)" \
        "[ \"$wdim\" = 160x100 ] && [ \"$wok\" = ok ]"
    # Interactive region drag around the striped window on the turned output (layout 1573x1280).
    if [ "$tok" = ok ] && [ "$tx1" -gt "$tx0" ] && [ "$ty1" -gt "$ty0" ]; then
        $out/clipboard clear
        /usr/local/bin/locachy-shot -r >>$out/shot-ui.log 2>&1 &
        for i in $(seq 30); do up && break; sleep 0.1; done
        sleep 0.6
        drag "$tx0" "$ty0" "$tx1" "$ty1" 1573 1280
        sleep 0.3
        keys Return
        for i in $(seq 30); do ! up && break; sleep 0.1; done
        $out/clipboard get --png >$out/turned-reg.png 2>/dev/null
        read -r rdim rok _ _ _ _ <<<"$($out/png-quadrants $out/turned-reg.png 2>/dev/null || echo "none bad 0 0 0 0")"
        want_r="$((tx1 - tx0))x$((ty1 - ty0))"
        check "region drag on turned HEADLESS-1 maps to upright window pixels ($rdim $rok, want $want_r)" \
            "! up && [ \"$rdim\" = \"$want_r\" ] && [ \"$rok\" = ok ]"
        if up; then pkill -x locachy-shot; fi
    else
        check "region drag on turned HEADLESS-1 skipped (current capture failed)" "false"
    fi

    pkill -f "$out/test-window"
    exit $fail
    '
}

total_fail=0
run_suite pixman || total_fail=1
if ls /dev/dri/renderD* >/dev/null 2>&1; then
    run_suite gles2 || total_fail=1
else
    echo "SKIP [gles2]: no /dev/dri/renderD* node in environment"
fi
[ $total_fail = 0 ] && echo "ALL PASSED" || echo "SOME FAILED"
exit $total_fail
