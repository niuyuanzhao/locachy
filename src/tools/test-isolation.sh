#!/bin/bash
# test-isolation.sh [CANDIDATES]: a container started from nothing, and what a
# program in it sees; as root with the user (uid 1000) made, on a built system
# or, with CANDIDATES (an output directory of tools/build-check.sh), on one
# without LOCachy. A throwaway container (in $out, not among the real ones)
# runs a check script on a headless labwc, in private mount and PID
# namespaces; the screen, /run/user/0, the user's home (an empty one here) and
# the real containers are not touched. It writes a file in the shared
# Downloads, and is given a directory of the home of its own (directories=);
# two it is refused.
set -u
src=$(cd "$(dirname "$0")/.." && pwd)
out=/var/cache/locachy-isolation-test # not /tmp or /var/tmp: a container has its own
rm -rf "$out"
mkdir -p "$out/containers/isotest/upper" # built, with nothing of its own
IFS=: read -r user _ uid gid _ uhome _ <<<"$(getent passwd 1000)"
[ -n "${uid:-}" ] || { echo "no user with uid 1000"; exit 1; }
sha256sum /etc/passwd /etc/group >"$out/host-ids.before"
cand=${1:-} labwc_control=/usr/local/lib/locachy/labwc-control labwc_conf=/etc/locachy/labwc
if [ -n "$cand" ]; then
    labwc_control=$cand/labwc-control labwc_conf=$out/labwc
    install -D -m 0644 "$src/link/labwc-rc.xml" "$labwc_conf/rc.xml" || exit 1
    install -d "$out/containers/isotest/upper/var/lib/locachy" || exit 1
    install -D -m 0644 "$src/link/container-bus.conf" \
        "$out/containers/isotest/upper/usr/local/share/locachy/container-bus.conf" || exit 1
    shared=$out/containers/isotest/upper/usr/local/share/locachy
    install -D -m 0644 "$src/link/org.freedesktop.portal.Desktop.container.service" \
        "$shared/container-data/dbus-1/services/org.freedesktop.portal.Desktop.service" || exit 1
    install -D -m 0644 "$src/link/portals.conf" "$shared/container-config/xdg-desktop-portal/portals.conf" || exit 1
    install -D -m 0644 "$src/link/locachy.portal" "$shared/container-data/xdg-desktop-portal/portals/locachy.portal" || exit 1
    install -D -m 0755 "$src/link/xdg-desktop-portal-client" \
        "$out/containers/isotest/upper/usr/local/lib/locachy/xdg-desktop-portal-client" || exit 1
    if [ -x "$cand/appearance-portal" ]; then
        install -m 0755 "$cand/appearance-portal" "$out/containers/isotest/upper/usr/local/lib/locachy/appearance-portal" || exit 1
        install -D -m 0644 "$src/link/org.freedesktop.impl.portal.desktop.locachy.service" \
            "$out/containers/isotest/upper/usr/local/share/dbus-1/services/org.freedesktop.impl.portal.desktop.locachy.service" || exit 1
    fi
    export LOCACHY_APP_INIT="$cand/app-init" LOCACHY_RC_CONF="$src/rc.conf" LOCACHY_MACHINES_DIR="$src/machines"
fi

cat >"$out/check.sh" <<'EOF'
#!/bin/sh
# Runs in the container as the user.
r() { printf '%s=%s\n' "$1" "$2"; }
r uid "$(id -u)"
r user "$(id -un)"
r home "$HOME"
r groups "$(id -G)"
r var_lib_locachy "$(ls -A /var/lib/locachy 2>&1 | tr '\n' ' ')"
r other_container "$(ls /var/lib/locachy/containers/edge/data 2>&1 | head -1)"
r runtime "$(cd /run/user/$(id -u) && find . -mindepth 1 -not -path "./dbus-1*" | sort | tr '\n' ' ')"
r sound_links "$(readlink /run/user/$(id -u)/pipewire-0) $(readlink /run/user/$(id -u)/pulse/native)"
r sound_write "$(touch /run/user/$(id -u)/locachy-sound/pipewire/x 2>&1 | grep -c 'Read-only')"
r bus "${DBUS_SESSION_BUS_ADDRESS:-none}"
r bus_socket "$([ -S /run/locachy-bus/bus ] && echo yes || echo no)"
r cast_disabled "$([ ! -e /run/locachy-screencast ] && [ -z "${LOCACHY_SCREENCAST_REMOTE:-}" ] && echo yes || echo no)"
r host_buses "$(ls /run/dbus /run/user/0/bus 2>&1 | tr '\n' ' ')"
r snd "$(ls /dev/snd 2>&1 | head -1)"
r dri "$(ls /dev/dri 2>&1 | tr '\n' ' ')"
r user_dirs "$(grep -c '^XDG_.*_DIR="\$HOME/' "$HOME/.config/user-dirs.dirs" 2>&1)"
r shared "$(for d in Documents Downloads Music Pictures Videos; do [ -w "$HOME/$d" ] && printf '%s ' "$d"; done)"
echo isolation-test >"$HOME/Downloads/.locachy-isolation-test"
r wrote "$?"
r dir_read "$(cat "$HOME/locachy-isolation-dir/from-host" 2>&1)"
echo container >"$HOME/locachy-isolation-dir/from-container"
r dir_wrote "$?"
r var_tmp "$(ls -A /var/tmp 2>&1 | tr '\n' ' ')$(findmnt -no FSTYPE /var/tmp | sed 's/tmpfs/memory/')"
echo kept >/var/tmp/kept
r shadow "$(head -c1 /etc/shadow 2>&1 | head -1)"
r root_home "$(ls /root 2>&1 | head -1)"
EOF
chmod 755 "$out/check.sh"

export out src uid gid uhome cand labwc_control labwc_conf
exec unshare --mount --propagation private --pid --fork --kill-child --mount-proc bash -c '
set -u
fail=0
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; fail=1; fi; }
mount -t tmpfs -o mode=0700,uid=$uid,gid=$gid tmpfs "$uhome"
if [ -n "$cand" ]; then
    mount -t tmpfs -o mode=0755 tmpfs /run
    mkdir -p /run/user /run/locachy
    for tier in restricted isolated playback; do
        mkdir -p /run/pipewire/$tier /run/pulse/$tier
        touch /run/pipewire/$tier/pipewire-0 /run/pipewire/$tier/pipewire-0.lock /run/pulse/$tier/native
        printf "%s\n" "$tier" >/run/pipewire/$tier/pipewire-0
        printf "%s\n" "$tier" >/run/pulse/$tier/native
    done
fi
mount -t tmpfs -o mode=0755 tmpfs /run/user
mkdir -m 0700 /run/user/0
export XDG_RUNTIME_DIR=/run/user/0
mount -t tmpfs -o mode=0755 tmpfs /run/locachy
WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=1 \
    labwc -C $labwc_conf -c $labwc_conf/rc.xml >$out/labwc.log 2>&1 &
for i in $(seq 50); do [ -S /run/user/0/wayland-0 ] && break; sleep 0.1; done
WAYLAND_DISPLAY=wayland-0 $labwc_control >$out/control.log 2>&1 &
for i in $(seq 50); do [ -S /run/user/0/locachy-0 ] && break; sleep 0.1; done
# The check script, on the root the container sees (a host path through the overlay).
app() { LOCACHY_CONT_BASE=$out/containers LOCACHY_CONT_CONF=$out/conf LOCACHY_APP_RUNTIME=/run/locachy/apps \
    bash $src/link/locachy-app "$@" </dev/null; }
dir=$uhome/locachy-isolation-dir
mkdir -p $out/conf $dir
echo host >$dir/from-host
chown -R $uid $dir
printf "directories=\"%s\"\nscreencast=\"0\"\n" "$dir" >$out/conf/isotest.conf
touch /var/tmp/.locachy-isolation-host
app start isotest $out/check.sh >$out/result 2>$out/app.log
echo "launcher exit $?"
rm -f /var/tmp/.locachy-isolation-host
v() { sed -n "s/^$1=//p" $out/result; }
check "runs as the user, uid 1000 ($(v user))" "[ \"$(v uid)\" = $uid ]"
check "no supplementary groups" "[ \"$(v groups)\" = \"$(id -g $uid)\" ]"
check "home is the user home path ($(v home))" "[ \"$(v home)\" = $uhome ]"
check "/var/lib/locachy is empty inside" "[ \"$(v var_lib_locachy | wc -w)\" = 0 ]"
check "another container data is out of reach" "v other_container | grep -q \"No such file\""
sound="./locachy-sound ./locachy-sound/pipewire ./locachy-sound/pipewire/pipewire-0 ./locachy-sound/pipewire/pipewire-0.lock"
sound="$sound ./locachy-sound/pulse ./locachy-sound/pulse/native ./pipewire-0 ./pulse ./pulse/native"
# doc: the mount point container-documents names (its GetMountPoint), when it runs.
runtime=$(v runtime | sed "s|^\./doc ||")
check "runtime: display and sound only ($(v runtime))" "[ \"$runtime\" = \"./locachy-0 $sound \" ] || [ \"$runtime\" = \"./locachy-0 \" ]"
# Its sound: the directories of the restricted sockets of the servers,
# read-only, its session paths linked into them (a restarted server is
# reached).
check "sound: pipewire-0 and pulse/native link into locachy-sound ($(v sound_links))" \
    "[ \"$(v sound_links)\" = \"locachy-sound/pipewire/pipewire-0 ../locachy-sound/pulse/native\" ] || [ \"$runtime\" = \"./locachy-0 \" ]"
check "sound: the socket directories are read-only in it" "[ \"$(v sound_write)\" = 1 ] || [ \"$runtime\" = \"./locachy-0 \" ]"
check "its own session bus ($(v bus))" "[ \"$(v bus)\" = unix:path=/run/locachy-bus/bus ] && [ \"$(v bus_socket)\" = yes ]"
check "no bus of the host" "v host_buses | grep -q \"No such file\" && ! v host_buses | grep -q system_bus_socket"
check "screen sharing off does not expose a capture socket" "[ \"$(v cast_disabled)\" = yes ]"
check "no sound devices" "v snd | grep -q \"No such file\""
check "GPU render nodes only ($(v dri))" "! v dri | grep -q card && { v dri | grep -q renderD || ! ls /dev/dri/renderD* >/dev/null 2>&1; }"
check "user-dirs.dirs names the 5 shared directories" "[ \"$(v user_dirs)\" = 5 ]"
check "the 5 shared directories are writable" "[ \"$(v shared)\" = \"Documents Downloads Music Pictures Videos \" ]"
check "a file written in Downloads is on the host, owned by the user" \
    "[ -f $uhome/Downloads/.locachy-isolation-test ] && [ \"$(stat -c %u $uhome/Downloads/.locachy-isolation-test 2>/dev/null)\" = $uid ]"
check "its own directory is there ($(v dir_read)), and what it writes in it is on the host, owned by the user" \
    "[ \"$(v dir_read)\" = host ] && [ \"$(stat -c %u $dir/from-container 2>/dev/null)\" = $uid ]"
for refused in /etc $uhome/Downloads; do
    printf "directories=\"%s\"\n" "$refused" >$out/conf/isotest.conf
    app start isotest /bin/true >/dev/null 2>$out/refused.log
    status=$?
    check "$refused is refused ($(cat $out/refused.log))" "[ $status != 0 ] && grep -q \"cannot have $refused\" $out/refused.log"
done
if [ -n "$cand" ]; then
    printf "microphone=\"0\"\nscreencast=\"1\"\n" >$out/conf/isotest.conf
    app start isotest /bin/sh -c '\''r=/run/user/$(id -u); test "$(cat "$r/pipewire-0")" = playback &&
        test "$(cat "$r/pulse/native")" = playback && test ! -e /run/pipewire/restricted &&
        test ! -e /run/pulse/restricted && test ! -e /run/pipewire/isolated && test ! -e /run/pulse/isolated'\'' \
        >$out/playback.log 2>&1
    status=$?
    check "microphone off mounts exactly the playback paths" "[ $status = 0 ]"
    app start isotest /bin/sh -c '\''test "$LOCACHY_SCREENCAST_REMOTE" = /run/locachy-screencast/remote &&
        findmnt -n -o VFS-OPTIONS --mountpoint /run/locachy-screencast | grep -Eq "(^|,)ro(,|$)" &&
        test ! -e /run/locachy/apps/isotest/screencast-provider && test ! -e /run/pipewire/pipewire-0-manager'\''
    status=$?
    check "screen sharing exposes only its read-only consumer directory" "[ $status = 0 ]"
    if [ -x /usr/lib/xdg-desktop-portal ] && [ -x /usr/lib/xdg-desktop-portal-gtk ] && [ -x "$cand/appearance-portal" ]; then
        for sharing in 0 1; do
            printf "screencast=\"%s\"\n" "$sharing" >$out/conf/isotest.conf
            app start isotest /bin/sh -ec '\''
                portal() { timeout 10 gdbus call --session --dest org.freedesktop.portal.Desktop \
                    --object-path /org/freedesktop/portal/desktop --method "$@"; }
                portal org.freedesktop.portal.Settings.Read org.freedesktop.appearance color-scheme | grep -F uint32
                portal org.freedesktop.DBus.Properties.Get org.freedesktop.portal.FileChooser version | grep -F uint32
                portal org.freedesktop.portal.FileChooser.OpenFile "" "Attach" "{}" | grep -F /request/
            '\'' >$out/portal-$sharing.log 2>&1
            status=$?
            check "private portal Settings and FileChooser work with screen sharing $sharing" "[ $status = 0 ]"
        done
        printf "microphone=\"0\"\nscreencast=\"1\"\n" >$out/conf/isotest.conf
    else
        echo "SKIP private portal Settings and FileChooser need both packaged portals and the appearance backend"
    fi
    chmod 0700 /run/pipewire/playback /run/pulse/playback # as audio-client leaves them when its servers are too old
    app start isotest /bin/sh -c '\''r=/run/user/$(id -u); ! cat "$r/pipewire-0" "$r/pulse/native"'\'' >$out/no-policy.log 2>&1
    status=$?
    check "the directory closed: the app has no sound, and its log says so" \
        "[ $status = 0 ] && grep -q \"no sound: the sound service\" /run/locachy/apps/isotest.log"
fi
check "CONT_BASE is closed to the host user (0700)" "[ \"$(stat -c %a $out/containers)\" = 700 ]"
printf "network=\"0\"\n" >$out/conf/isotest.conf
rm -f $out/containers/isotest/data/.config/user-dirs.dirs
ln -s /run/locachy/pwn-link $out/containers/isotest/data/.config/user-dirs.dirs
app start isotest /bin/true >/dev/null 2>>$out/app.log
check "a link in the container home is not followed by host root" "[ ! -e /run/locachy/pwn-link ]"
check "/var/tmp is its own, on the disk ($(v var_tmp)); what it writes there is kept, owned by the user" \
    "! v var_tmp | grep -q \"locachy-isolation-host\\|memory\" && [ \"$(stat -c %u:%a:%s $out/containers/isotest/var-tmp/kept)\" = $uid:644:5 ]"
check "/etc/shadow and /root stay closed" "v shadow | grep -q denied && v root_home | grep -q denied"
check "the host passwd and group are unchanged" "sha256sum -c --quiet $out/host-ids.before"
[ $fail = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; cat $out/result $out/app.log | head -40; }
rmdir /sys/fs/cgroup/app_isotest 2>/dev/null || true
exit $fail
'
