#!/bin/bash
# test-labwc.sh: the shared compositor's host clients on a headless labwc, as
# root on a built system, without touching the screen, the real keyboards,
# /run/user/0, the containers or the Rime user data: everything runs in
# private mount and PID namespaces (whatever is left is killed with them,
# however the test ends), typing comes from a uinput test keyboard. Only the
# results go to standard output; the programs' output goes to files in $out.
#   1. locachy-0 (labwc-control) hides the privileged interfaces
#   2. "show NAME" raises a minimized window of container NAME; "focused"
#      names the container of the focused window; "raise" takes an app id too
#   3. monitors.conf: fractional scales and placement, applied at start, on
#      request, and by itself when the file changes; an output for a view:
#      its mode and exact frame rate, no work while nothing changes, the only
#      screen while its client lives, and the others as they were once that is killed
#   4. locachy-bar: Ctrl+Space, "nihao" + 1 types its first candidate into a plain
#      wl_keyboard client without resizing it; back in direct mode nothing is
#      grabbed; released (home on screen) it ignores keys; key_home while
#      grabbed asks locachy-seat for home; each screen has the top bar, two
#      rows of text in its 27 pixels (one and a half rows of 18), the window
#      in its window list; a click
#      there minimizes the focused window, another brings it back; swaybg
#      draws the wallpaper under the windows
#      (screenshots: $out/shot-OUTPUT.ppm, clicks: a virtual pointer)
#   5. locachy-seat, as process 1 starts it (a stand-in at its control
#      socket), is ready without the screens when told "background"; it
#      starts labwc and swaybg with rc.conf's wallpaper: on every
#      screen, changed while released (as settings and files write it) at
#      the next take, started again if it exited, ended with no wallpaper;
#      the touchpad's swipes (labwc-control --action) reach process 1; told
#      "input" it asks for no screen
#   6. only with --screens, and then nothing else: on the running system, with
#      its own process 1, home, screens and keyboard. For a virtual machine
#      with this LOCachy and labwc-locachy installed, the keys as they come
#      with it, unlocked, with no program open; LOCACHY_TEST_PASSWORD is its
#      user's password (letters and digits), without it the lock is left out.
#      A stand-in for the program that sends the picture (test-labwc-vout.c)
#      is on the screen, a view's screen beside it, and keyboard and mouse work
#      in what is in front there: home, a direct program, the desktop
set -u
src=$(cd "$(dirname "$0")/.." && pwd)
out=/tmp/locachy-labwc-test
rm -rf "$out"
mkdir -p "$out"
cd "$out"
fail=0
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; fail=1; fi; }

# The base library (tools/base-library.sh), with the Wayland protocols' code;
# every program and client below links it.
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib" || exit 1
cc="gcc -O2 -Wall -Wextra -D_GNU_SOURCE $BASE_CFLAGS -I$src/base/include -I$src/base -I$BASE_TEST_PROTO"
# make.sh's LIB_IME: Rime before the shared libraries.
ime_link="${BASE_TEST_LINK%"$BASE_LIBS"} $IME_LIBS $BASE_LIBS"
# labwc-control, locachy-bar and locachy-seat as make.sh builds them.
$cc -o labwc-control "$src/progs/labwc-control.c" $BASE_TEST_LINK || exit 1
$cc $IME_CFLAGS -o locachy-bar "$src/progs/bar.c" $HOOK_THEME $HOOK_BASE $HOOK_BAR $HOOK_OPEN $ime_link || exit 1
$cc -o locachy-seat "$src/progs/seat.c" $BASE_TEST_LINK || exit 1
$cc -o test-window "$src/tools/test-window.c" $BASE_TEST_LINK || exit 1
$cc -o test-ime-client "$src/tools/test-ime-client.c" $BASE_TEST_LINK || exit 1
$cc -o wayland-check "$src/tools/wayland-check.c" $BASE_TEST_LINK || exit 1
$cc -o test-uinput "$src/tools/test-uinput.c" $BASE_TEST_LINK || exit 1
$cc -o test-screenshot "$src/tools/test-screenshot.c" $BASE_TEST_LINK || exit 1
$cc -o test-click "$src/tools/test-click.c" $BASE_TEST_LINK || exit 1
$cc -o output-state "$src/tools/test-output-state.c" $BASE_TEST_LINK || exit 1
$cc -o test-labwc-vout "$src/tools/test-labwc-vout.c" $BASE_TEST_LINK || exit 1
pc_xml=/usr/share/wayland-protocols/unstable/pointer-constraints/pointer-constraints-unstable-v1.xml
if [ -r "$pc_xml" ]; then
    wayland-scanner client-header "$pc_xml" "$BASE_TEST_PROTO/pointer-constraints-unstable-v1-client-protocol.h" || exit 1
    wayland-scanner private-code "$pc_xml" "$out/pointer-constraints-unstable-v1-protocol.c" || exit 1
    $cc -o test-labwc-pointer-lock "$src/tools/test-labwc-pointer-lock.c" "$out/pointer-constraints-unstable-v1-protocol.c" $BASE_TEST_LINK -lm || exit 1
fi
# Part 6: the file names are in $out, where this runs.
screens_part() {
    if [ "$(id -u)" != 0 ] || [ ! -S /run/locachy/power.sock ] || [ ! -e /dev/uinput ]; then
        echo "FAIL this needs root, LOCachy's process 1 and uinput"
        return 1
    fi
    if [ -e /run/locachy/locked ]; then echo "FAIL the computer is locked"; return 1; fi
    export XDG_RUNTIME_DIR=/run/user/0
    mountpoint -q /sys/kernel/debug || mount -t debugfs debugfs /sys/kernel/debug
    conf=/etc/locachy/rc.conf
    spool=/run/locachy/open-request
    view= client= forced= hold=
    run=$(date +%s%N)
    mark() { echo "<6>test-labwc: mark $run $1" >/dev/kmsg; }
    # logged MARK PATTERN: how many lines since then
    logged() { dmesg | sed -n "/test-labwc: mark $run $1\$/,\$p" | grep -c "$2"; }
    # waits SECONDS COMMAND...: until it is true
    waits() {
        local n=$(($1 * 10))
        shift
        while [ $n -gt 0 ]; do "$@" && return 0; sleep 0.1; n=$((n - 1)); done
        return 1
    }
    # keyboard NAME FD: one whose keys are written to FD
    keyboard() {
        mkfifo "$1.in"
        ./test-uinput <"$1.in" >"$1.out" 2>"$1.log" &
        eval "exec $2>$1.in"
        waits 5 test -s "$1.out"
    }
    key() { for k in "$@"; do echo "$k" >&6; done; sleep 0.4; }
    code() { # the key of a letter or a digit
        case $1 in
        1) echo 2;; 2) echo 3;; 3) echo 4;; 4) echo 5;; 5) echo 6;; 6) echo 7;; 7) echo 8;; 8) echo 9;; 9) echo 10;; 0) echo 11;;
        q) echo 16;; w) echo 17;; e) echo 18;; r) echo 19;; t) echo 20;; y) echo 21;; u) echo 22;; i) echo 23;; o) echo 24;;
        p) echo 25;; a) echo 30;; s) echo 31;; d) echo 32;; f) echo 33;; g) echo 34;; h) echo 35;; j) echo 36;; k) echo 37;;
        l) echo 38;; z) echo 44;; x) echo 45;; c) echo 46;; v) echo 47;; b) echo 48;; n) echo 49;; m) echo 50;;
        esac
    }
    word() {
        local i c
        for ((i = 0; i < ${#1}; i++)); do
            c=${1:i:1}
            case $c in
            [[:upper:]]) key +42 "$(code "${c,,}")" -42;;
            *) key "$(code "$c")";;
            esac
        done
    }
    home_key() { key +125 1 -125; }
    keys_are() { [ "$(grep "^keys" panel.log | tail -n 1)" = "keys $1" ]; }
    here() { keys_are here; }
    there() { keys_are there; }
    front() { [ "$(grep "^front" view.out | tail -n 1)" = "front $1" ]; }
    # What gets the input opens its devices then: what is typed at once is nobody's.
    desktop() { ask testdesktop; waits 20 front desktop || return 1; sleep 1; }
    leave() { home_key; waits 3 front host || return 1; sleep 0.5; } # from the desktop there: home there
    to_panel() { home_key; waits 3 here || return 1; sleep 0.5; } # from home there
    to_view() { key 28; waits 3 there || return 1; sleep 0.5; }
    shown() { grep -c "^shown" panel.log; }
    pictures() { grep -c "^picture" view.out; }
    more() { [ "$($1)" -gt "$2" ]; }
    typed() { grep -qx "$1" typed; }
    has() { grep -q "$2" "$1"; }
    unlocked() { [ ! -e /run/locachy/locked ]; }
    # ask NAME: home runs its program NAME, as the desktop's launcher asks it to
    ask() {
        install -d -m 700 "$spool"
        (umask 077; printf "program:%s\n\n" "$1" >"$spool/.tmp-test")
        mv "$spool/.tmp-test" "$spool/req-$(date +%s%N)-$$-test"
    }
    outputs() { WAYLAND_DISPLAY=wayland-0 ./output-state 2>>client.log; }
    names() { outputs | cut -d" " -f1; }
    no_view() { ! names | grep -q ^EXTD-; }
    # Whose pictures the screens show, as the kernel has it.
    drawn_by() { grep -hs "allocated by" /sys/kernel/debug/dri/*/state | sort -u; }
    lit() { drawn_by | grep -q labwc && outputs | grep -v ^EXTD- | awk '$2 == 1 { on = 1 } END { exit !on }'; }
    dark() { ! drawn_by | grep -q labwc; }
    view_open() { # [only|extend]; its next sizes are written to fd 8
        rm -f size.in
        mkfifo size.in
        ./test-labwc-vout --hold EXTD-test "${1:-only}" 1000 600 60000 <size.in >view.out 2>>client.log &
        view=$!
        exec 8>size.in
        waits 60 has view.out "^mode ok"
    }
    sized() { [ "$(grep -c "^mode ok" view.out)" = 2 ] && outputs | grep -q "^EXTD-test 1 .* $1 $2 "; }
    client_open() {
        rm -f typed typed.keys
        WAYLAND_DISPLAY=wayland-0 ./test-ime-client typed >>client.log 2>&1 &
        client=$!
        sleep 1
    }
    tidy() {
        [ -z "$forced" ] || echo detect >"$forced"
        exec 6>&- 7>&- 8>&- 9>&-
        for p in $view $client $hold $(sed -n "s/^pid //p" panel.log direct.log); do kill -KILL "$p" 2>/dev/null; done
        rm -f "$spool/.tmp-test" "$spool"/req-*-$$-test
        if [ -e rc.conf.before ]; then cp -p rc.conf.before $conf.test && mv $conf.test $conf; fi
    }
    trap tidy EXIT

    : >panel.log
    : >direct.log
    cp -p $conf rc.conf.before
    cp test-labwc-vout extdisplay # the name of the program for links: its hold is taken by that
    cp -p $conf $conf.test
    {
        grep -v "^program_test" rc.conf.before
        echo "program_testpanel=\"$out/extdisplay --panel $out/panel.log\""
        echo "program_testdirect=\"$out/test-labwc-vout --panel $out/direct.log\""
        echo "program_testseat=\"/usr/local/bin/locachy-seat /usr/bin/true\""
        echo "program_testdesktop=\"/usr/local/bin/locachy-seat /usr/bin/labwc\""
    } >$conf.test
    mv $conf.test $conf
    keyboard first 6
    sleep 2 # udev describes it, process 1 opens it
    home_key
    home_key

    echo "== 6. a view's screen"
    ask testpanel
    check "home starts the stand-in for the sending program" "waits 20 has panel.log ^shown"
    key 30 # a
    check "the keyboard is there before a view" "has panel.log '^key a' && here"
    check "a view opens" view_open
    check "keyboard and mouse go to it, and home is in front there" "waits 5 there && waits 5 front host"
    check "home is in its picture" "waits 5 has view.out '^picture 1000 600 [1-9]'"
    check "the screens show the panel's pictures, undisturbed ($(drawn_by | tr -s ' \t\n' ' '))" \
        "drawn_by | grep -q . && dark && [ \$(shown) = 1 ]"

    ask testdirect
    check "home starts a direct program there" "waits 20 has direct.log ^shown"
    sleep 1
    before=$(pictures)
    key 48 # b
    check "it has the keys, once each, and the panel none" "[ \$(grep -c '^key b' direct.log) = 1 ] && ! has panel.log '^key b'"
    check "a letter changes the picture" "waits 3 more pictures $before"
    echo "800 500 60000" >&8
    check "a new size: the program there is given it, and draws in it" \
        "waits 10 has view.out '^picture 800 500 [1-9]' && [ \$(grep -c ^shown direct.log) = 2 ] && front host && there && [ \$(shown) = 1 ]"

    before=$(pictures)
    home_key
    check "Super+Esc: home there" "waits 3 more pictures $before && there"
    check "at home: the panel, which stayed on the screen" "to_panel && [ \$(shown) = 1 ]"
    key 46 # c
    check "keys are the panel's again, once each" "[ \$(grep -c '^key c' panel.log) = 1 ] && ! has direct.log '^key c'"
    home_key
    check "Super+Esc there leads back" "waits 3 there"
    to_panel
    check "and so does its Enter" to_view
    check "the keys went to and fro once each" \
        "[ \"\$(grep ^keys panel.log | cut -d' ' -f2 | tr '\n' ' ')\" = 'here there here there here there ' ]"

    mark seat
    ask testseat
    refused() { [ "$(logged seat 'it cannot run as a window')" = 1 ]; }
    check "an exclusive session that is no window is refused there" "waits 10 refused && front host && there && dark"

    check "the desktop opens there" desktop
    client_open
    key 17 # w: Super+w is the overview's, if Super stayed down
    check "it has the keys, and no modifier stayed down" "waits 3 typed w && ! has panel.log '^key w' && ! has direct.log '^key w'"
    check "it has the view's output and no other ($(names | tr '\n' ' '))" "[ \"\$(names)\" = EXTD-test ] && dark"
    mark search
    key +125 57 -125
    sleep 2
    check "Super+Space: one search, a window of the desktop" \
        "[ \$(logged search 'init: window search:') = 1 ] && [ \$(logged search 'init: started search') = 0 ] && front desktop"
    key 1
    sleep 1
    key +56 59 -56 # Alt+F1: the launcher, for which the bar takes the keyboard from everybody
    sleep 1
    check "Super+Esc while the bar has the keyboard: home there, not the panel" "leave && sleep 1 && there"
    desktop
    key 35 # h
    check "the desktop's window has the keyboard afterwards" "waits 3 typed wh"
    key +33 # f stays down
    leave
    key -33
    desktop
    key 34 # g
    check "a key held down on the way home is let go in the desktop" "waits 3 typed whfg"

    keyboard second 7
    sleep 2
    echo 50 >&7 # m
    check "a keyboard that comes meanwhile types in the desktop" "waits 3 typed whfgm"
    exec 7>&-
    sleep 1
    key 49 # n
    check "one that goes takes nothing along" "waits 3 typed whfgmn"
    mkfifo mouse.in
    python3 -I mouse.py <mouse.in 2>>client.log &
    exec 9>mouse.in
    sleep 2
    echo "40 30" >&9
    echo "40 30" >&9
    check "a mouse that comes meanwhile moves the desktop's pointer, not the panel's" \
        "waits 3 has view.out ^pointer && ! has panel.log ^pointer"
    leave
    to_panel
    moved=$(grep -c ^pointer view.out)
    echo "40 30" >&9
    echo "40 30" >&9
    check "and the panel's when the keyboard is there" "waits 3 has panel.log ^pointer && [ \$(grep -c ^pointer view.out) = $moved ]"
    to_view
    desktop
    mark output
    for c in /sys/class/drm/card*-*/status; do
        [ "$(cat "$c")" = disconnected ] || continue
        forced=$c
        echo on >"$c"
        break
    done
    refreshed() { [ "$(logged output "init: outputs: .*refreshed")" != 0 ]; }
    if [ -n "$forced" ] && waits 10 refreshed; then
        sleep 1
        key 24 # o
        check "a screen that comes is set up, and the desktop keeps the keyboard" \
            "waits 3 typed whfgmno && [ \"\$(names)\" = EXTD-test ]"
    else
        echo "SKIP a screen that comes: no connector is free here, or its driver reports no change"
    fi
    [ -z "$forced" ] || echo detect >"$forced"
    forced=
    sleep 3

    if [ -n "${LOCACHY_TEST_PASSWORD:-}" ]; then
        before=$(cat typed)
        mark lock
        key +125 38 -125
        check "Super+L locks, once" \
            "waits 5 test -e /run/locachy/locked && sleep 2 && [ \$(logged lock 'init: locking') = 1 ]"
        check "the view hears it" "waits 3 has view.out ^locked"
        word "$LOCACHY_TEST_PASSWORD"
        key 28
        check "the password unlocks, and reached no window of the desktop" "waits 10 unlocked && typed $before"
        sleep 2
        key 25 # p
        check "the desktop has the keyboard again" "waits 3 typed ${before}p"
    else
        echo "SKIP the lock: LOCACHY_TEST_PASSWORD is not set"
    fi

    kill -KILL "$view"
    check "the view is killed: the panel has the keyboard" "waits 5 here"
    sleep 0.5
    key 23 # i
    check "and gets the keys" "waits 3 has panel.log '^key i' && dark"
    check "the next view opens, with home in front" "view_open && waits 5 front host && waits 5 there"
    check "its desktop opens" desktop
    client_open
    key 37 # k
    check "and has the keys" "waits 3 typed k"

    # The display kept without a view: with its screens it is as ever.
    python3 -I hold.py 2>>client.log &
    hold=$!
    sleep 1
    kill -KILL "$view"
    waits 3 no_view
    waits 5 here
    home_key
    ask testdesktop
    check "opened from home the desktop has the screens as ever" "waits 20 lit"
    sleep 1
    key 49 # n
    check "and the keyboard" "waits 3 typed kn"
    home_key
    check "Super+Esc there is home" "waits 3 dark"

    # From here on labwc knows the screens it does not have.
    for how in only extend; do
        before=$(shown)
        ask testpanel
        check "$how: a view after that opens beside the panel" "waits 20 more shown $before && view_open $how && waits 5 there && dark"
        check "$how: the desktop is in front there" "desktop && dark"
        kill -0 "$view" && echo "800 500 60000" >&8
        check "$how: a new size is answered" "waits 10 sized 800 500 && waits 3 front desktop"
        key 46 # c
        check "$how: the window from before has the keys" "waits 3 has typed 'c$' && dark"
        kill -KILL "$view"
        waits 3 no_view
        check "$how: the panel is in front when it ends" "waits 5 here && dark"
        home_key
        ask testdesktop
        check "$how: opened from home the desktop has its screens" "waits 20 lit"
        sleep 1
        key 49 # n
        check "$how: and its window the keyboard" "waits 3 has typed 'cn$'"
        home_key
        waits 3 dark
    done

    before=$(shown)
    check "only: a view opens while home is on the screen: the panel is there now" "view_open only && waits 5 more shown $before && dark"
    check "only: the desktop in front there has the view's output and no other" "desktop && [ \"\$(names)\" = EXTD-test ]"
    kill -KILL "$view"
    check "only: the view ends: the desktop goes on in front, on this computer's screen" "waits 20 lit"
    home_key
    waits 3 dark
}
if [ "${1:-}" = --screens ]; then
    cat >mouse.py <<'EOF'
# A mouse made with uinput, moved by the "DX DY" lines of standard input.
import fcntl, os, struct, sys
fd = os.open("/dev/uinput", os.O_WRONLY)
for request, value in ((0x40045564, 1), (0x40045564, 2), (0x40045565, 0x110), (0x40045565, 0x111),
                       (0x40045566, 0), (0x40045566, 1)):  # EV_KEY, EV_REL, BTN_LEFT, BTN_RIGHT, REL_X, REL_Y
    fcntl.ioctl(fd, request, value)
fcntl.ioctl(fd, 0x405c5503, struct.pack("HHHH80sI", 6, 1, 9, 1, b"locachy test mouse", 0))  # UI_DEV_SETUP
fcntl.ioctl(fd, 0x5501)  # UI_DEV_CREATE
for line in sys.stdin:
    x, y = map(int, line.split())
    for kind, code, value in ((2, 0, x), (2, 1, y), (0, 0, 0)):
        os.write(fd, struct.pack("llHHi", 0, 0, kind, code, value))
EOF
    cat >hold.py <<'EOF'
# The shared display held, as base_display_hold() does, with no view of it.
import socket, time
s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
s.connect("/run/locachy/power.sock")
s.send(b"display-hold")
time.sleep(600)
EOF
    screens_part || fail=1
    [ $fail = 0 ] && echo "ALL PASSED" || echo "SOME FAILED"
    exit $fail
fi
# pixel.py FILE X Y RRGGBB: is the pixel of the screenshot that colour?
cat >pixel.py <<'EOF'
import sys
d = open(sys.argv[1], "rb").read().split(b"\n", 3)
w, h = map(int, d[1].split())
i = (int(sys.argv[3]) * w + int(sys.argv[2])) * 3
got = d[3][i:i + 3]
if got != bytes.fromhex(sys.argv[4]):
    print("%s %s,%s: %s, not %s" % (sys.argv[1], sys.argv[2], sys.argv[3], got.hex(), sys.argv[4]), file=sys.stderr)
sys.exit(0 if got == bytes.fromhex(sys.argv[4]) else 1)
EOF
# A screenshot of one screen, H (27) pixels of bar: is the bar there (its
# colour over the top H rows, not below), text in both of its rows right of
# LOCachy, and the first button of the window list: "BUTTON X on|off" (its
# middle, and whether its colour is the focused one).
cat >bar-check.py <<'EOF'
import sys
BG, ON, OFF = bytes((0x20, 0x30, 0x48)), bytes((0x46, 0x66, 0x9A)), bytes((0x2A, 0x3C, 0x5C))
head = open(sys.argv[1], "rb").read().split(b"\n", 3)
H = int(sys.argv[2]) if len(sys.argv) > 2 else 27
w, h = map(int, head[1].split())
px = head[3]
at = lambda x, y: px[(y * w + x) * 3:(y * w + x) * 3 + 3]
bar = sum(at(x, y) in (BG, ON, OFF) for y in range(H) for x in range(0, w, 2)) > w // 2 * (H - 6)
below = sum(at(x, H) == BG for x in range(w)) < w // 2
lit = lambda ys: sum(at(x, y)[0] > 0x60 for y in ys for x in range(150, w))
top, bottom = lit(range(0, H // 2)), lit(range(H // 2, H))
xs = [x for x in range(w) if at(x, H // 2) in (ON, OFF)]
button = "BUTTON %d %s" % ((xs[0] + 20), "on" if at(xs[0], H // 2) == ON else "off") if xs else "no window button"
print("bar %s, text %d/%d, %s" % ("yes" if bar and below else "no", top, bottom, button))
sys.exit(0 if bar and below and top > 200 and bottom > 200 else 1)
EOF
# p1.py SEAT ARG...: process 1 for locachy-seat, its control socket at fd 3:
# "take" (with a descriptor, as the screen comes) and "release" from standard
# input go to it, "master" is answered "mastered", what it sends is printed
# (fields separated by spaces).
cat >p1.py <<'EOF'
import os, selectors, socket, sys
a, b = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
os.environ["LOCACHY_CONTROL"] = "3"
if os.fork() == 0:
    os.dup2(b.fileno(), 3)
    os.execv(sys.argv[1], sys.argv[1:])
b.close()
null = os.open("/dev/null", os.O_RDONLY)
sel = selectors.DefaultSelector()
sel.register(a, selectors.EVENT_READ)
sel.register(sys.stdin, selectors.EVENT_READ)
while True:
    for key, _ in sel.select():
        if key.fileobj is a:
            msg = a.recv(4096)
            if not msg:
                sys.exit(0)
            print(msg.decode().replace("\0", " "), flush=True)
            if msg == b"master":
                a.send(b"mastered")
        else:
            cmd = sys.stdin.readline().strip()
            if not cmd:
                sys.exit(0)
            if cmd == "take":
                socket.send_fds(a, [b"take"], [null])
            else:
                a.send(cmd.encode())
EOF
# Two wallpapers, PNG files of one colour each.
python3 - <<'EOF'
import struct, zlib
def png(path, rgb):
    raw = b"".join(b"\0" + bytes(rgb) * 64 for _ in range(48))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    open(path, "wb").write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 64, 48, 8, 2, 0, 0, 0)) +
                           chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b""))
png("wall-a.png", (0x30, 0xa0, 0x50))
png("wall-b.png", (0x20, 0x40, 0xc0))
EOF
modprobe uinput 2>/dev/null || true

demo=locachy-window-demo-$$
group=/sys/fs/cgroup/app_$demo
mkdir "$group" || exit 1
trap 'rmdir "$group"' EXIT
export out src demo group
unshare --mount --propagation private --pid --fork --kill-child --mount-proc bash -c '
set -u
fail=0
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; fail=1; fi; }
mount -t tmpfs -o mode=0755 tmpfs /run/user
mkdir -m 0700 /run/user/0
export XDG_RUNTIME_DIR=/run/user/0
mount -t tmpfs tmpfs /var/lib/locachy/containers
mkdir -p /var/lib/locachy/containers/demo/upper/usr/share/applications
printf "[Desktop Entry]\nName=Demo\n" \
    >/var/lib/locachy/containers/demo/upper/usr/share/applications/demo.desktop
mkdir -p $out/etc $out/rime-upper $out/rime-work
cp -a /etc/locachy/. $out/etc/
# What the checks count on, whatever is set on this computer.
sed -i -E "/^(accent_color|ime_chinese|ime_english)=/d" $out/etc/rc.conf
printf "accent_color=\"default\"\nime_chinese=\"1\"\nime_english=\"1\"\n" >>$out/etc/rc.conf
rm -rf $out/etc/containers && mkdir $out/etc/containers
echo "command=\"true\"" >$out/etc/containers/demo.conf
printf "HEADLESS-1=origin,1280x720,1.25\nHEADLESS-2=right,preferred,1.5\n" >$out/etc/monitors.conf
mount --bind $out/etc /etc/locachy
mount -t overlay overlay -o lowerdir=/var/lib/locachy/rime,upperdir=$out/rime-upper,workdir=$out/rime-work \
    /var/lib/locachy/rime

WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=2 \
    labwc -C /etc/locachy/labwc -c /etc/locachy/labwc/rc.xml >$out/labwc.log 2>&1 &
labwc=$!
for i in $(seq 50); do [ -S /run/user/0/wayland-0 ] && break; sleep 0.1; done
export WAYLAND_DISPLAY=wayland-0
run=$(date +%s%N)
mark() { echo "<6>test-labwc: mark $run $1" >/dev/kmsg; }
since() { dmesg | sed -n "/test-labwc: mark $run $1\$/,\$p"; }
mark start
$out/labwc-control >$out/control.log 2>&1 &
control=$!
for i in $(seq 50); do [ -S /run/user/0/locachy-0 ] && break; sleep 0.1; done

echo "== 1. the containers display"
check "locachy-0 is a socket anyone may open" "[ \"\$(stat -c %a /run/user/0/locachy-0)\" = 666 ]"
check "the control socket is root-only" "[ \"\$(stat -c %a /run/user/0/locachy-control.sock)\" = 600 ]"
WAYLAND_DISPLAY=wayland-0 $out/wayland-check >$out/host.globals
WAYLAND_DISPLAY=locachy-0 $out/wayland-check >$out/container.globals
for g in zwlr_screencopy_manager_v1 zwp_virtual_keyboard_manager_v1 zwlr_foreign_toplevel_manager_v1 \
         zwlr_output_manager_v1 zwlr_layer_shell_v1 zwp_input_method_manager_v2 zwlr_data_control_manager_v1 \
         wp_security_context_manager_v1 locachy_window_owner_v1; do
    check "$g: host yes, container no" "grep -q \"^$g \" $out/host.globals && ! grep -q \"^$g \" $out/container.globals"
done
check "containers keep xdg_wm_base and fractional scale" \
    "grep -q \"^xdg_wm_base \" $out/container.globals && grep -q \"^wp_fractional_scale_manager_v1 \" $out/container.globals"

request() { python3 -c "
import socket, sys
s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
s.connect(\"/run/user/0/locachy-control.sock\")
s.send(sys.argv[1].encode())
print(s.recv(256).decode())" "$1"; }

echo "== 2. show"
(printf "0\n" >"$group/cgroup.procs"; WAYLAND_DISPLAY=locachy-0 exec "$out/test-window" --minimize) >$out/window.out 2>&1 &
window=$!
sleep 0.5
: >$out/window.out
reply=$(request "show $demo")
sleep 0.3
check "show by managed cgroup -> ok shown 1 ($reply)" "[ \"$reply\" = \"ok shown 1\" ]"
check "the minimized window was activated" "grep -q activated $out/window.out"
reply=$(request "show other")
check "a name with no owned windows is an error ($reply)" "[ \"\${reply%% *}\" = error ]"
reply=$(request "raise locachy-test-window")
check "raise never finds a window by its app id ($reply)" "[ \"$reply\" = \"error no window of locachy-test-window is open\" ]"
reply=$(request focused)
check "focused reports its managed cgroup ($reply)" "[ \"$reply\" = \"ok $demo\" ]"
kill $window
sleep 0.3
reply=$(request focused)
check "no window: focused -> ok ($reply)" "[ \"$reply\" = ok ]"

echo "== 3. screens"
sleep 0.2
check "monitors.conf applied at start" "since start | grep -q \"labwc-control: HEADLESS-1 1280x720 scale 1.25 transform 0 at 0,0\" && since start | grep -q \"HEADLESS-2 1280x720 scale 1.50 transform 0 at 1024,0\" && since start | grep -q \"screens configured\""
printf "HEADLESS-1=origin,1280x720,1\nHEADLESS-2=left,preferred,1.75\n" >/etc/locachy/monitors.conf
mark reload
reply=$(request reload-monitors)
sleep 0.3
check "reload-monitors -> ok ($reply)" "[ \"$reply\" = \"ok monitors\" ]"
check "new placement applied (left, 1.75)" "since reload | grep -q \"HEADLESS-2 1280x720 scale 1.75 transform 0 at 0,0\" && since reload | grep -q \"HEADLESS-1 1280x720 scale 1.00 transform 0 at 731,0\" && since reload | grep -q \"screens configured\""
# As settings writes it (while the shared display is frozen): no request.
mark watch
printf "HEADLESS-1=origin,1280x720,1\nHEADLESS-2=above,preferred,1\n" >/etc/locachy/monitors.conf.tmp
mv /etc/locachy/monitors.conf.tmp /etc/locachy/monitors.conf
sleep 1
check "a changed monitors.conf is applied by itself (above)" "since watch | grep -q \"HEADLESS-2 1280x720 scale 1.00 transform 0 at 0,0\" && since watch | grep -q \"HEADLESS-1 1280x720 scale 1.00 transform 0 at 0,720\" && since watch | grep -q \"screens configured\""
mark rotate
printf "HEADLESS-1=origin,1280x720,1,transform=90\nHEADLESS-2=right,preferred,1\n" >/etc/locachy/monitors.conf.tmp
mv /etc/locachy/monitors.conf.tmp /etc/locachy/monitors.conf
sleep 1
check "transform=90 swaps logical width for neighbour placement" "since rotate | grep -q \"HEADLESS-1 1280x720 scale 1.00 transform 1 at 0,0\" && since rotate | grep -q \"HEADLESS-2 1280x720 scale 1.00 transform 0 at 720,0\" && since rotate | grep -q \"screens configured\""

printf "HEADLESS-1=origin,1280x720,1.25\nHEADLESS-2=right,preferred,1.5\n" >/etc/locachy/monitors.conf
request reload-monitors >/dev/null
sleep 0.5
state() { $out/output-state | sort; }
before=$(state)
same() { [ "$(state)" = "$before" ]; }
beside() { [ "$(state | grep -v ^EXTD-)" = "$before" ]; }
alone() { [ "$(state | grep -c "^HEADLESS-[12] 0 ")" = 2 ] && state | grep -q "^EXTD-test 1 .* $1 $2 "; }
view() { : >$out/view.out; $out/test-labwc-vout "$@" >>$out/view.out 2>>$out/client.log & view=$!; }
prints() { for i in $(seq 100); do grep -q "^$1" $out/view.out && return 0; kill -0 $view || return 1; sleep 0.1; done; return 1; }
gone() { kill -KILL $view; wait $view 2>/dev/null; for i in $(seq 50); do same && return 0; sleep 0.1; done; return 1; }
for rate in 60000 90000 120000 144000 240000; do
    view EXTD-test only 1000 600 $rate 2
    check "a view at $((rate / 1000)) Hz gets that many frames, and no more" "prints \"rate .* ok\""
    check "it is the only screen" "alone 1000 600"
    check "its client killed, the others are as they were" gone
    cat $out/view.out
done
view EXTD-test only 8192 4608 240000
check "the largest mode is taken" "prints \"mode ok\" && alone 8192 4608"
sleep 1
woken() { sed -n "s/^voluntary_ctxt_switches:[^0-9]*//p" /proc/$labwc/status; }
idle() { local n=$(woken); sleep 2; n=$(($(woken) - n)); [ $n -le 10 ]; }
check "nothing changes on it: the compositor sleeps" idle
gone
view EXTD-test extend 800 600 60000
check "extend: beside the others" "prints \"mode ok\" && beside"
check "and it goes with its client" gone
if [ -x "$out/test-labwc-pointer-lock" ]; then
    check "pointer lock on virtual output notifies holder and turns locked absolute motion into deltas" \
        "timeout 20 $out/test-labwc-pointer-lock EXTD-lock && same"
fi

echo "== 4. locachy-bar"
# Wait for complete matching lines in the log, after an optional line count.
# Subscribe before reading: an event before the watch is already in the file.
await_lines() { python3 -I - "$@" <<\PY
import ctypes, os, pathlib, re, select, sys, time
path = pathlib.Path(sys.argv[1])
pattern = re.compile(sys.argv[2])
skip = int(sys.argv[3]) if len(sys.argv) > 3 else 0
count = int(sys.argv[4]) if len(sys.argv) > 4 else 1
libc = ctypes.CDLL(None, use_errno=True)
fd = libc.inotify_init1(os.O_CLOEXEC)
# IN_MODIFY | IN_CLOSE_WRITE; the caller creates each log before the writer.
if fd < 0 or libc.inotify_add_watch(fd, os.fsencode(path), 0x0a) < 0:
    sys.exit(f"cannot watch {path}: {os.strerror(ctypes.get_errno())}")
end = time.monotonic() + 60
while True:
    lines = path.read_text(encoding="utf-8", errors="replace").split("\n")[skip:-1]
    if sum(bool(pattern.search(line)) for line in lines) >= count:
        sys.exit(0)
    remaining = end - time.monotonic()
    if remaining <= 0 or not select.select([fd], [], [], remaining)[0]:
        sys.exit(f"timed out waiting for {pattern.pattern!r} in {path} after line {skip}")
    os.read(fd, 65536)
PY
}
# Each screencopy waits for a fresh compositor frame. Inspect the frame for
# the requested state, with a deadline only to report a hung/missing update.
await_frame() {
    local end=$((SECONDS + 60)) remaining
    while (( (remaining = end - SECONDS) > 0 )); do
        timeout "$remaining" "$out/test-screenshot" "$out/shot" 2>>"$out/client.log" && "$@" && return 0
    done
    return 1
}
need() { "$@" || { echo "FAIL $*"; exit 1; }; }
: >"$out/bar.messages"
: >"$out/bar.pid"
: >"$out/bar.log"
: >"$out/client.log"
: >"$out/home"
: >"$out/typed.keys"

printf "HEADLESS-1=origin,1280x720,1\nHEADLESS-2=right,preferred,1\n" >/etc/locachy/monitors.conf
request reload-monitors >/dev/null
coproc KEYS { $out/test-uinput 2>$out/uinput.log; }
need read -r -t 60 dev <&${KEYS[0]}
mount -t tmpfs -o mode=0755 tmpfs /dev/input
mknod /dev/input/event0 c ${dev%%:*} ${dev##*:}
key() { local k; for k in "$@"; do echo "$k" >&${KEYS[1]}; done; }
# The bar first: a headless labwc has no keyboard but the virtual one of the bar.
( trap "echo home >>$out/home" USR1
  LOCACHY_TEST_BAR_MESSAGES="$out/bar.messages" WAYLAND_DEBUG=client \
      python3 "$src/tools/test-bar-keys.py" /dev/input/event0 -- "$out/locachy-bar" &
  bar=$!; echo "$bar" >"$out/bar.pid"
  while kill -0 "$bar" 2>/dev/null; do wait "$bar"; done ) >"$out/bar.log" 2>&1 &
need await_lines "$out/bar.messages" "^desktop-wait[?]$"
need await_lines "$out/bar.pid" "^[0-9]+$"
bar=$(<"$out/bar.pid")
# The first keymap is from startup, the second from taking the lent device
# after draining its old evdev events. Do not type into that initial drain.
need await_lines "$out/bar.log" "zwp_virtual_keyboard_v1[^. ]+\.keymap\(" 0 2
WAYLAND_DEBUG=client WAYLAND_DISPLAY=wayland-0 "$out/test-ime-client" "$out/typed" >"$out/client.log" 2>&1 &
client=$!
# Keyboard focus means that labwc has mapped the window and can route keys.
need await_lines "$out/client.log" "wl_keyboard[^. ]+\.enter\("
need await_lines "$out/client.log" "^activated$"
check "the bar and a plain wl_keyboard client are running" "kill -0 $bar && kill -0 $client"
swaybg -c "#c03020" >$out/swaybg.log 2>&1 &
wallpaper_pixel() { python3 "$out/pixel.py" "$out/shot-HEADLESS-1.ppm" 10 700 c03020 2>>"$out/pixel.log"; }
check "the wallpaper (swaybg) is under the windows" "await_frame wallpaper_pixel"
bar_is() { drawing=$(python3 "$out/bar-check.py" "$out/shot-$1.ppm" "$2"); }
check_frame() {
    local label=$1 result=0
    shift
    drawing=
    await_frame "$@" || result=$?
    check "$label ($drawing)" "[ $result = 0 ]"
}
for o in HEADLESS-1 HEADLESS-2; do
    check_frame "$o: the top bar, two rows of text in 27 pixels" bar_is "$o" 27
done
: >$out/typed
key +29 57 -29                 # Ctrl+Space: direct -> Chinese
# The first key reports the initial locks. Consume that report before a
# release can send an identical packet; none of the later keys changes them.
need await_lines "$out/bar.messages" "^locks [0-9]+$"
key 49 23 35 30 24 2           # n i h a o, candidate 1
check "Chinese mode types 你好 into a plain wl_keyboard client" "await_lines \"$out/typed\" \"^你好$\""
# Chromium drops a character typed on Esc (1); Backspace, Tab, Enter have
# meanings of their own too. The client logs each key after writing the text.
check "the text came on plain character keys, not Esc/Backspace/Tab/Enter" \
    "await_lines \"$out/typed.keys\" . 0 2 && [ -s $out/typed.keys ] && ! grep -qE \"^(1|14|15|28) \" $out/typed.keys"
check "the candidate overlay did not resize the window" "! grep -q reconfigured $out/typed"
key +125 1 -125                # Super+Esc (key_home) while grabbed
check "key_home while grabbed asks locachy-seat for home" "await_lines \"$out/home\" \"^home$\""
: >$out/typed
key +29 57 -29 +29 57 -29      # Ctrl+Space twice: Chinese -> English -> direct
key 44                         # z: direct mode, labwc (headless: no keyboard) gets it
# Num Lock twice is a marker after z on the same evdev queue. Wait for both
# lock reports; this restores the initial lock state without typing text.
lines=$(wc -l <"$out/bar.messages")
key 69 69
need await_lines "$out/bar.messages" "^locks [0-9]+$" "$lines" 2
check "direct mode leaves the keyboard to labwc (nothing typed by the bar)" "[ ! -s $out/typed ]"
bar_signal() {
    local lines=$(wc -l <"$out/bar.messages")
    need kill "-$1" "$bar"
    need await_lines "$out/bar.messages" "$2" "$lines"
}
bar_signal USR2 "^(released|locks [0-9]+)$" # reset and release acknowledged
key +29 57 -29 49 23 2
# Short observation window: inactive evdev input has no acknowledgement.
# The cumulative text assertion below also catches stray or delayed text.
sleep 0.4
check "released, it ignores the keyboard (no mode switch, nothing typed)" "[ ! -s $out/typed ]"
# Resuming rebuilds the keymaps before the query; the remaining EVIOCGRAB is
# synchronous on the same loop, before it can consume any queued evdev keys.
bar_signal USR1 "^desktop-wait[?]$"
key +29 57 -29 49 23 35 30 24 2
# The client writes all the text it has received: the first word and this one.
check "back on the screen, it works again" "await_lines \"$out/typed\" \"^你好你好$\""
check "the client is still running" "kill -0 $client"
button_is() {
    drawing=$(python3 "$out/bar-check.py" "$out/shot-HEADLESS-1.ppm" | grep -o "BUTTON.*")
    [ "${drawing##* }" = "$1" ]
}
check_frame "the window list shows the client, focused" button_is on
x=$(echo "$drawing" | cut -d" " -f2)
need timeout 60 "$out/test-click" "$x" 18 2560 720 2>>"$out/client.log"
check_frame "a click on the focused window minimizes it" button_is off
need timeout 60 "$out/test-click" "$x" 18 2560 720 2>>"$out/client.log"
check_frame "a click on the minimized one brings it back, focused" button_is on
printf "HEADLESS-1=origin,1280x720,1\nHEADLESS-2=right,preferred,1.5\n" >/etc/locachy/monitors.conf
check_frame "at scale 1.5 the bar is 42 pixels (one and a half rows of 28), drawn at that size" bar_is HEADLESS-2 42

# The controller unlinks both sockets on exit. Subscribe before sending TERM
# so the exit cannot be missed, even if it is faster than the first check.
stop_control() { python3 -I - "$control" <<\PY
import os, select, signal, sys
try:
    fd = os.pidfd_open(int(sys.argv[1]))
    signal.pidfd_send_signal(fd, signal.SIGTERM)
except ProcessLookupError:
    sys.exit(0)
if not select.select([fd], [], [], 60)[0]:
    sys.exit("timed out waiting for labwc-control to exit")
PY
}
kill $bar $client 2>/dev/null
check "labwc-control removed its sockets" "stop_control && [ ! -e /run/user/0/locachy-0 ] && [ ! -e /run/user/0/locachy-control.sock ]"
kill $labwc 2>/dev/null
wait $labwc 2>/dev/null

echo "== 5. the wallpaper (locachy-seat)"
# locachy-seat starts labwc, labwc-control (this one) and swaybg itself;
# udevadm, settings --apply, the bar and the gestures are left out: they
# would act on the real devices.
mount -t tmpfs tmpfs /run/udev && : >/run/udev/control
mount --bind /usr/bin/true /usr/bin/udevadm
[ ! -e /usr/local/bin/settings ] || mount --bind /usr/bin/true /usr/local/bin/settings
mount --bind $out/labwc-control /usr/local/lib/locachy/labwc-control
[ ! -e /usr/local/bin/locachy-bar ] || mount --bind /dev/null /usr/local/bin/locachy-bar
[ ! -e /usr/local/lib/locachy/gestures ] || mount --bind /dev/null /usr/local/lib/locachy/gestures
# As settings and files write it.
wallpaper() { grep -v "^wallpaper=" /etc/locachy/rc.conf >/etc/locachy/rc.conf.tmp
    [ -z "$1" ] || echo "wallpaper=\"$1\"" >>/etc/locachy/rc.conf.tmp
    mv /etc/locachy/rc.conf.tmp /etc/locachy/rc.conf; }
said() { for i in $(seq 100); do [ "$(grep -cx "$1" $out/p1.out)" -ge "$2" ] && return 0; sleep 0.2; done; return 1; }
shows() { for i in $(seq 10); do $out/test-screenshot $out/wall 2>>$out/client.log
    python3 $out/pixel.py $out/wall-HEADLESS-1.ppm 10 700 $1 2>>$out/pixel.log &&
    python3 $out/pixel.py $out/wall-HEADLESS-2.ppm 10 700 $1 2>>$out/pixel.log && return 0; sleep 0.5; done
    return 1; }
wallpaper $out/wall-a.png
mkfifo $out/p1.in
WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=2 \
    python3 $out/p1.py $out/locachy-seat /usr/bin/labwc <$out/p1.in >$out/p1.out 2>$out/seat.log &
exec 8>$out/p1.in
echo background >&8
check "told background it is ready, and asked for no screens" "said display-ready 1 && ! grep -qx master $out/p1.out"
echo take >&8
said master 1 && echo release >&8 # as process 1 does: home stays on the screen
check "taken, then released" "said released 1"
echo input >&8
sleep 0.5
echo release >&8
check "told input it asks for no screens, and gives the input back" \
    "said released 2 && [ \$(grep -cx master $out/p1.out) = 1 ]"
check "rc.conf wallpaper is drawn by its swaybg on both screens" "shows 30a050"
wallpaper $out/wall-b.png
echo take >&8
check "one chosen while released is drawn at the next take, on both screens" "said master 2 && shows 2040c0"
# As link/libinput-gestures.conf runs it for three-finger swipes.
for a in home lock next prev; do $out/labwc-control --action $a >>$out/client.log 2>&1 || echo "action $a: $?" >>$out/client.log; done
check "swipes: labwc-control --action home, lock, next, prev reach process 1" \
    "said home 1 && said lock 1 && said \"switch next\" 1 && said \"switch prev\" 1"
swaybg_pid=$(pgrep -x swaybg)
[ -z "$swaybg_pid" ] || kill "$swaybg_pid"
sleep 0.3
echo release >&8; said released 3; echo take >&8
check "a swaybg that exited is started again at the next take" "said master 3 && shows 2040c0"
wallpaper ""
echo release >&8; said released 4; echo take >&8
said master 4; sleep 0.5
check "no wallpaper: its swaybg is ended" "! pgrep -x swaybg >/dev/null"
exec 8>&-
eval "exec ${KEYS[1]}>&-"
wait 2>/dev/null
[ $fail = 0 ] && echo "ALL PASSED" || echo "SOME FAILED"
exit $fail
'
