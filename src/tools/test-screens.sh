#!/bin/bash
# Isolated screen arrangement integration: no uinput, physical input, DRM
# device, host configuration or running compositor is used. Read back actual
# headless output state rather than treating a sent request as success.
set -euo pipefail
src=$(cd "$(dirname "$0")/.." && pwd)
out=${LOCACHY_SCREENS_TEST_OUT:-$(mktemp -d /var/tmp/locachy-screens-test.XXXXXX)}
if [ -e "$out" ] && [ -n "$(find "$out" -mindepth 1 -maxdepth 1 -print -quit)" ]; then
    printf 'Output directory must be empty: %s\n' "$out" >&2
    exit 2
fi
mkdir -p "$out"
out=$(realpath "$out")
# The base library (tools/base-library.sh), with the Wayland protocols' code.
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
cc=(gcc -O2 -g -Wall -Wextra -Werror -D_GNU_SOURCE -ffunction-sections -fdata-sections
    -I"$src/base/include" -I"$src/base" -I"$BASE_TEST_PROTO")
# labwc-control as make.sh links it; test-output-state.c includes it whole.
# shellcheck disable=SC2086
"${cc[@]}" $BASE_CFLAGS "$src/progs/labwc-control.c" $BASE_TEST_LINK -o "$out/control"
# shellcheck disable=SC2086
"${cc[@]}" $BASE_CFLAGS "$src/tools/test-output-state.c" $BASE_TEST_LINK -o "$out/state"
# shellcheck disable=SC2086
"${cc[@]}" "$src/tools/test-monitor-layout.c" $BASE_TEST_LINK -o "$out/layout-test"
"$out/layout-test"
# shellcheck disable=SC2046,SC2086
"${cc[@]}" $(pkg-config --cflags json-c) "$src/tools/test-settings-monitors.c" \
    $BASE_TEST_LINK $(pkg-config --libs json-c) -o "$out/settings-test"
"$out/settings-test" "$out/ui-fixtures"
export src out
exec timeout 120 unshare --mount --propagation private --pid --fork --kill-child --mount-proc bash -euc '
    mount -t tmpfs tmpfs /run # its own /run: user, locachy and nothing of the host
    install -d -m 0755 /run/user /run/locachy
    install -d -m 0700 /run/user/0
    mkdir -p "$out/etc/labwc"
    printf "<labwc_config/>\n" >"$out/etc/labwc/rc.xml"
    if [ ! -d /etc/locachy ]; then # a system without LOCachy: the directory in this namespace only
        mkdir -p "$out/etc-upper" "$out/etc-work"
        mount -t overlay overlay -o "lowerdir=/etc,upperdir=$out/etc-upper,workdir=$out/etc-work" /etc
        mkdir /etc/locachy
    fi
    mount --bind "$out/etc" /etc/locachy
    # Hide physical input and DRM even if an accidental backend is selected.
    mount -t tmpfs -o mode=0755 tmpfs /dev/input
    mount -t tmpfs -o mode=0755 tmpfs /dev/dri
    mount --bind /dev/full /dev/kmsg
    export XDG_RUNTIME_DIR=/run/user/0 WAYLAND_DISPLAY=wayland-0
    export XDG_CONFIG_HOME="$out/etc" HOME="$out" XDG_CONFIG_DIRS="$out/etc"
    comp= control=
    trap '\''kill ${control:-} ${comp:-} 2>/dev/null || true'\'' EXIT
    alive() {
        kill -0 "$comp" || { printf "FAIL compositor exited\n"; return 1; }
        if [ -n "$control" ]; then kill -0 "$control" || { printf "FAIL controller exited\n"; return 1; }; fi
    }
    request() {
        timeout 4 python3 -c "import socket,sys; s=socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET); s.settimeout(2); s.connect(sys.argv[1]); s.send(b\"reload-monitors\"); print(s.recv(256).decode())" "$XDG_RUNTIME_DIR/locachy-control.sock"
    }
    config() {
        "$out/settings-test" --fixture-dir "$out/fixture-$1" --place "$1"
        # Settings saves the connected set in monitor-profiles.conf
        # (IDENTITY TAB CONNECTOR TAB VALUE). Headless outputs have no DRM
        # sysfs identity here, so the controller reads them as monitors.conf.
        awk -F "\t" "NF == 3 { print \$2 \"=\" \$3 }" "$out/fixture-$1/monitor-profiles.conf" \
            >/etc/locachy/monitors.conf.tmp
        mv /etc/locachy/monitors.conf.tmp /etc/locachy/monitors.conf
    }
    state_matches() {
        timeout 3 "$out/state" >"$out/state-$1.txt" || return 1
        python3 -c "import sys
rows={r[0]:r[1:] for r in map(str.split,open(sys.argv[1]))}
a,b=rows.get(\"HEADLESS-1\"),rows.get(\"HEADLESS-2\")
expected={
    \"right\":(((0,0),1.25,0),((1024,0),1.5,0)),
    \"left\":(((853,0),1.25,0),((0,0),1.5,0)),
    \"above\":(((0,480),1.25,0),((0,0),1.5,0)),
    \"below\":(((0,0),1.25,0),((0,576),1.5,0)),
    \"rot90\":(((0,0),1.0,1),((720,0),1.0,0)),
    \"rot270\":(((0,0),1.25,3),((576,0),1.0,0)),
}
if not a or not b or len(rows)!=2: sys.exit(1)
for row,(xy,scale,tr) in ((a,expected[sys.argv[2]][0]),(b,expected[sys.argv[2]][1])):
 if int(row[0])!=1 or tuple(map(int,row[1:3]))!=xy or tuple(map(int,row[3:5]))!=(1280,720) or abs(float(row[5])-scale)>0.001 or int(row[6])!=tr: sys.exit(1)
" "$out/state-$1.txt" "$1"
    }
    wait_state() {
        for _ in $(seq 1 50); do
            alive
            if state_matches "$1"; then
                printf "PASS UI -> saved config -> compositor: %s\n" "$1"
                cat "$out/state-$1.txt"
                return 0
            fi
            sleep 0.1
        done
        cat "$out/state-$1.txt" "$out/control.log" "$out/labwc.log"
        printf "FAIL actual output geometry: %s\n" "$1"
        return 1
    }
    start_control() {
        "$out/control" >>"$out/control.log" 2>&1 &
        control=$!
        for _ in $(seq 1 50); do
            alive
            [ -S "$XDG_RUNTIME_DIR/locachy-control.sock" ] && return 0
            sleep 0.1
        done
        return 1
    }
    # Start with no monitors.conf: unconfigured outputs with desired transform
    # equal to current transform stay untouched by labwc-control.
    rm -f /etc/locachy/monitors.conf /etc/locachy/monitor-profiles.conf
    WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=2 \
        labwc -C /etc/locachy/labwc -c /etc/locachy/labwc/rc.xml >"$out/labwc.log" 2>&1 &
    comp=$!
    for _ in $(seq 1 50); do
        alive
        [ -S "$XDG_RUNTIME_DIR/wayland-0" ] && break
        sleep 0.1
    done
    [ -S "$XDG_RUNTIME_DIR/wayland-0" ]
    timeout 3 "$out/state" >"$out/state-unconf-before.txt"
    start_control
    [ "$(request)" = "ok monitors" ]
    sleep 0.3
    timeout 3 "$out/state" >"$out/state-unconf-after.txt"
    if cmp -s "$out/state-unconf-before.txt" "$out/state-unconf-after.txt" &&
       ! grep -q "screens configured" "$out/control.log"; then
        printf "PASS unconfigured outputs untouched when desired transform equals current\n"
    else
        cat "$out/state-unconf-before.txt" "$out/state-unconf-after.txt" "$out/control.log"
        printf "FAIL unconfigured outputs were modified\n"
        exit 1
    fi
    config right
    [ "$(request)" = "ok monitors" ]
    wait_state right
    config left
    [ "$(request)" = "ok monitors" ]
    wait_state left
    config above
    wait_state above
    config below
    wait_state below
    # monitors.conf transform=90 and transform=270: head transform is applied
    # and the neighbour is placed using the swapped logical width.
    printf "HEADLESS-1=origin,1280x720,1,transform=90\nHEADLESS-2=right,1280x720,1\n" >/etc/locachy/monitors.conf.tmp
    mv /etc/locachy/monitors.conf.tmp /etc/locachy/monitors.conf
    [ "$(request)" = "ok monitors" ]
    wait_state rot90
    printf "HEADLESS-1=origin,1280x720,1.25,transform=270\nHEADLESS-2=right,1280x720,1\n" >/etc/locachy/monitors.conf.tmp
    mv /etc/locachy/monitors.conf.tmp /etc/locachy/monitors.conf
    [ "$(request)" = "ok monitors" ]
    wait_state rot270
    # Reload from the saved file after both display and controller restart.
    kill -TERM "$control"; wait "$control"; control=
    kill -TERM "$comp"; wait "$comp"; comp=
    WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=2 \
        labwc -C /etc/locachy/labwc -c /etc/locachy/labwc/rc.xml >>"$out/labwc.log" 2>&1 &
    comp=$!
    for _ in $(seq 1 50); do alive; [ -S "$XDG_RUNTIME_DIR/wayland-0" ] && break; sleep 0.1; done
    start_control
    wait_state rot270
    printf "PASS saved arrangement and transform survive controller and compositor restart\n"
    printf "Screen test results: %s\n" "$out"
'
