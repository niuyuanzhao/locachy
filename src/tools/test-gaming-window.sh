#!/bin/bash
# test-gaming-window.sh OUTPUT_DIRECTORY: gaming mode as a window of the shared
# display, as process 1 starts it (gaming-session --window), with the gamescope
# and labwc installed here, on this GPU; a stand-in runs in Steam's place. The
# window covers the output of a view, follows its size and rate, goes to the
# computer's own screen when the view ends and to the next view, all without
# Steam starting again. As root, on a system with the gaming module. /run/user
# and /run/locachy are the test's own (private mount and PID namespaces), so
# that the running desktop is left alone.
set -u
src=$(cd "$(dirname "$0")/.." && pwd)
out=${1:?usage: test-gaming-window.sh OUTPUT_DIRECTORY}
missing() { echo "SKIP gaming window: $*"; exit 77; }
[ "$(id -u)" = 0 ] || missing "it needs root"
getent passwd 1000 >/dev/null || missing "there is no user with uid 1000"
for file in /usr/lib/steamos/gamescope-session /usr/lib/steamos/steam-launcher /usr/bin/steam /usr/bin/gamescope /usr/bin/labwc; do
    [ -x "$file" ] || missing "$file is not installed"
done
[ -e /run/netns/locachy-net ] || missing "there is no locachy-net"
ls /dev/dri/renderD* >/dev/null 2>&1 || missing "there is no GPU to draw with"
mkdir -p "$out" && out=$(cd "$out" && pwd) || exit 1

. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib" || exit 1
cc="gcc -O2 -Wall -Wextra -D_GNU_SOURCE $BASE_CFLAGS -I$src/base/include -I$src/base -I$BASE_TEST_PROTO"
$cc -o "$out/labwc-control" "$src/progs/labwc-control.c" $BASE_TEST_LINK || exit 1
$cc -o "$out/test-labwc-vout" "$src/tools/test-labwc-vout.c" $BASE_TEST_LINK || exit 1

# Something to show, as Steam's own window is: gamescope has a window, and learns
# the screen's rate, once there is a picture. Its app id is Steam's (769), and
# the root window says that this one is in front; another colour ten times a
# second. It keeps its size, as many games do: with another one of the view's
# the picture has bars.
cat >"$out/picture.c" <<'EOF'
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xcb/xcb.h>
static void say(xcb_connection_t *c, xcb_window_t w, const char *name, uint32_t value)
{
    xcb_intern_atom_reply_t *a = xcb_intern_atom_reply(c, xcb_intern_atom(c, 0, (uint16_t)strlen(name), name), NULL);
    if (a) xcb_change_property(c, XCB_PROP_MODE_REPLACE, w, a->atom, XCB_ATOM_CARDINAL, 32, 1, &value);
    free(a);
}
int main(void)
{
    xcb_connection_t *c = xcb_connect(NULL, NULL);
    if (xcb_connection_has_error(c)) return 1;
    const xcb_screen_t *s = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    const xcb_window_t w = xcb_generate_id(c);
    const xcb_gcontext_t gc = xcb_generate_id(c);
    xcb_create_window(c, XCB_COPY_FROM_PARENT, w, s->root, 0, 0, s->width_in_pixels, s->height_in_pixels, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, s->root_visual, XCB_CW_BACK_PIXEL, &s->black_pixel);
    say(c, w, "STEAM_GAME", 769);
    say(c, s->root, "GAMESCOPECTRL_BASELAYER_APPID", 769);
    xcb_create_gc(c, gc, w, 0, NULL);
    xcb_map_window(c, w);
    for (uint32_t n = 0; !xcb_connection_has_error(c); n++) {
        xcb_change_gc(c, gc, XCB_GC_FOREGROUND, &(uint32_t){ (n * 40 & 255) << 8 });
        xcb_poly_fill_rectangle(c, w, gc, 1, &(xcb_rectangle_t){ 0, 0, 16384, 16384 });
        xcb_flush(c);
        usleep(100000);
    }
    return 0;
}
EOF
$cc -o "$out/picture" "$out/picture.c" $(pkg-config --cflags --libs xcb) || exit 1

# Steam is started with this one, and asked to end with "steam -shutdown".
cat >"$out/steam-launcher" <<EOF
#!/bin/bash
echo "\$\$" >"\$XDG_RUNTIME_DIR/steam-stand-in"
echo started
env | sed 's/^/steam: /'
"$out/picture" &
picture=\$!
trap 'kill \$picture; echo ended; exit 0' TERM
while :; do sleep 1 & wait \$!; done
EOF
cat >"$out/steam" <<'EOF'
#!/bin/bash
[ "$*" != -shutdown ] || kill -TERM "$(<"$XDG_RUNTIME_DIR/steam-stand-in")"
EOF
chmod 0755 "$out/steam-launcher" "$out/steam"

owner=window-gaming-session-$$
group=/sys/fs/cgroup/app_$owner
mkdir "$group" || exit 1
trap 'rmdir "$group"' EXIT
export src out owner group
unshare --mount --propagation private --pid --fork --kill-child --mount-proc bash -c '
set -u
fail=0
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; fail=1; fi; }
log=/run/locachy/gaming.log
mount -t tmpfs -o mode=0755 tmpfs /run/user
mount -t tmpfs -o mode=0755 tmpfs /run/locachy
mkdir -m 0700 /run/user/0
export XDG_RUNTIME_DIR=/run/user/0
mount --bind "$out/steam-launcher" /usr/lib/steamos/steam-launcher
mount --bind "$out/steam" /usr/bin/steam
[ -d /tmp/.X11-unix ] || install -d -m 1777 /tmp/.X11-unix

# until COMMAND...: true within a minute, while the session runs
until_() {
    for i in $(seq 600); do "$@" && return 0; kill -0 $session 2>/dev/null || return 1; sleep 0.1; done
    return 1
}
said() { [ "$(grep -c -- "$1" $log)" -ge "${2:-1}" ]; }
steam_mode() { said "Updating mode for xwayland server #0: $1$"; } # the size and rate Steam is given
prints() { for i in $(seq 100); do grep -q "^$1" "$out/view.out" && return 0; sleep 0.1; done; return 1; }
view() { : >"$out/view.out"; "$out/test-labwc-vout" "$@" <"$out/size" >>"$out/view.out" 2>&1 & view=$!; }

mkdir "$out/labwc" 2>/dev/null
echo "<labwc_config/>" >"$out/labwc/rc.xml"
WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 labwc -C "$out/labwc" -c "$out/labwc/rc.xml" >"$out/labwc.log" 2>&1 &
labwc=$!
for i in $(seq 100); do [ -S /run/user/0/wayland-0 ] && break; sleep 0.1; done
export WAYLAND_DISPLAY=wayland-0
"$out/labwc-control" >"$out/control.log" 2>&1 &
for i in $(seq 100); do [ -S /run/user/0/locachy-0 ] && break; sleep 0.1; done

rm -f "$out/size"
mkfifo "$out/size"
exec 8<>"$out/size"
view EXTD-test only 1000 600 90000
check "a view is open" "prints \"mode ok\""
(printf "0\n" >"$group/cgroup.procs"; exec env -u WAYLAND_DISPLAY "$src/link/gaming-session" --window 1000 600) >"$out/session.log" 2>&1 &
session=$!
if ! until_ said "^started"; then
    if grep -qE "failed to find physical device|Missing required extension|vkCreateDevice failed" $log; then
        echo "SKIP gaming window: gamescope cannot use the GPU of this system"
        cp $log "$out/"
        exit 77
    fi
fi
check "Steam is started" "said ^started"
check "it has the display of gamescope and not the shared one" \
    "said \"^steam: DISPLAY=:\" && said \"^steam: GAMESCOPE_WAYLAND_DISPLAY=\" && ! said \"^steam: WAYLAND_DISPLAY=\""
check "the window has the view: its pixels and its rate" "until_ steam_mode 1000x600@90"
request() { python3 -c "
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
s.connect(\"/run/user/0/locachy-control.sock\")
s.send(sys.argv[1].encode())
print(s.recv(256).decode())" "$1"; }
reply=$(request "raise $owner")
check "it is found by its managed cgroup ($reply)" "[ \"$reply\" = \"ok shown 1\" ]"
echo "1400 900 60000" >&8
check "the view changes its size and rate: so does the window" "until_ steam_mode 1400x900@60"
kill -KILL $view
check "the view ends: the window goes to the screen of this computer" "until_ steam_mode 1280x720@60"
view EXTD-other only 1200 700 120000
check "another view: the window goes there" "until_ steam_mode 1200x700@120"
check "Steam was started once, and runs" "[ \$(grep -c ^started $log) = 1 ] && ! said ^ended && kill -0 $session"
kill -USR1 $session # Switch to Desktop
status=0
wait $session || status=$?
check "asked to, it ends Steam and itself ($status)" "said ^ended && [ $status = 0 ]"
check "the shared display goes on" "kill -0 $labwc"
cp $log "$out/"
[ $fail = 0 ] && echo "PASS gaming window" || tail -n 60 $log
exit $fail
'
