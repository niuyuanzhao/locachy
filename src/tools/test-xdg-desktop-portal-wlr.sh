#!/bin/bash
# Test the installed backend, including an untrusted caller supplying restore data.
set -euo pipefail
out=${1:?usage: test-xdg-desktop-portal-wlr.sh OUT}
backend=${LOCACHY_TEST_PORTAL_WLR:-/usr/lib/xdg-desktop-portal-wlr}
mkdir -p "$out"
rm -f -- "$out/gate.json"
export out backend
runtime=$(mktemp -d "${TMPDIR:-/tmp}/portal-wlr.XXXXXXXX")
trap 'rm -rf -- "$runtime"' EXIT
export XDG_RUNTIME_DIR=$runtime
unset WAYLAND_DISPLAY WAYLAND_SOCKET DISPLAY XAUTHORITY
export WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=1
printf '%s\n' '<labwc_config/>' >"$runtime/rc.xml"
printf '%s\n' '[screencast]' 'chooser_type=simple' \
    'chooser_cmd=touch "$XDG_RUNTIME_DIR/asked"; exit 1' >"$runtime/chooser.conf"
# The real compositor notifies its startup command once its socket is ready.
mkfifo "$runtime/ready"
exec 8<>"$runtime/ready"
portal=
comp=
pw=
cleanup() {
    for pid in "$portal" "$comp" "$pw"; do
        [ -z "$pid" ] || { kill "$pid" 2>/dev/null || :; wait "$pid" 2>/dev/null || :; }
    done
    rm -rf -- "$runtime"
}
trap cleanup EXIT
export PIPEWIRE_RUNTIME_DIR=$runtime
cat >"$runtime/pipewire.conf" <<'EOF'
context.properties = { core.daemon = true core.name = pipewire-0 }
context.spa-libs = { support.* = support/libspa-support }
context.modules = [
    { name = libpipewire-module-protocol-native args = { sockets = [ { name = "pipewire-0" } ] } }
    { name = libpipewire-module-client-node }
    { name = libpipewire-module-adapter }
    { name = libpipewire-module-metadata }
]
EOF
# Use a standalone config so host /etc/pipewire/pipewire.conf.d drop-ins cannot
# require extra socket subdirectories inside this private runtime directory.
mkfifo "$runtime/pw-ready"
exec 7<>"$runtime/pw-ready"
PIPEWIRE_NOTIFICATION_FD=7 pipewire -c "$runtime/pipewire.conf" >"$out/pipewire.log" 2>&1 8>&- &
pw=$!
IFS= read -r -t 10 -u 7 _ || :
exec 7>&-
if ! kill -0 "$pw" 2>/dev/null || [ ! -S "$runtime/pipewire-0" ]; then
    printf '%s\n' 'FAIL private pipewire socket did not appear' >&2
    exit 1
fi
labwc -C "$runtime" -c "$runtime/rc.xml" -s 'sh -c '\''printf "%s\n" "$WAYLAND_DISPLAY" >"$XDG_RUNTIME_DIR/ready"'\''' \
    >"$out/compositor.log" 2>&1 8>&- &
comp=$!
IFS= read -r -t 15 -u 8 WAYLAND_DISPLAY || { printf '%s\n' 'FAIL headless compositor did not start' >&2; exit 1; }
exec 8>&-
export WAYLAND_DISPLAY
export XDPW_PERSIST_MODE=permanent
if ! timeout --kill-after=2 35 dbus-run-session -- bash -euc '
    service=org.freedesktop.impl.portal.desktop.wlr
    port=/org/freedesktop/portal/desktop
    iface=org.freedesktop.impl.portal.ScreenCast
    portal=
    trap '\''if [ -n "$portal" ]; then kill "$portal" 2>/dev/null || :; wait "$portal" 2>/dev/null || :; fi'\'' EXIT
    call() { busctl --user --timeout=5s call "$service" "$port" "$iface" "$@"; }
    for mode in restore no-restore; do
        args=(); [ "$mode" != no-restore ] || args+=(--no-restore)
        "$backend" -l INFO --config="$XDG_RUNTIME_DIR/chooser.conf" "${args[@]}" >"$out/$mode.log" 2>&1 &
        portal=$!
        gdbus wait --session --timeout 6 "$service"
        # Read the output name from the real backend rather than assuming a compositor name.
        test "$(call CreateSession oosa{sv} /test/create /test/session test.app 0)" = "ua{sv} 0 0"
        test "$(call SelectSources oosa{sv} /test/discover /test/session test.app 1 types u 3)" = "ua{sv} 1 0"
        output=$(grep -m1 -oE "capturable output: [0-9]+ [^ ]+" "$out/$mode.log" | cut -d" " -f4)
        test -n "$output" && test -e "$XDG_RUNTIME_DIR/asked"
        rm "$XDG_RUNTIME_DIR/asked"
        response=$(call SelectSources oosa{sv} /test/restore /test/session test.app 2 types u 3 \
            restore_data "(suv)" wlroots 1 a{sv} 1 output_name s "$output")
        if [ "$mode" = restore ]; then
            test "$response" = "ua{sv} 0 0" -a ! -e "$XDG_RUNTIME_DIR/asked"
        else
            test "$response" = "ua{sv} 1 0" -a -e "$XDG_RUNTIME_DIR/asked"
            rm "$XDG_RUNTIME_DIR/asked"
        fi
        kill "$portal"
        wait "$portal" || :
        portal=
    done
'; then
    printf '%s\n' 'FAIL portal restore-data control or chooser cancellation; see compositor and backend logs' >&2
    exit 1
fi
printf '%s\n' '{"name":"xdg-desktop-portal-wlr","id":"xdg-desktop-portal-wlr-consent-v1","scope":"update-smoke","passed":true,"tests":["mixed-source-request","restore-data-control","restore-data-ignored-with-no-restore","cancellation"]}' >"$out/gate.json"
printf '%s\n' 'PASS packaged portal requires a new choice even with supplied restore data'
