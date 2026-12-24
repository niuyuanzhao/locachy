#!/bin/bash
# test-network-handoff.sh [DIR]: network-client's handoff of the host's
# interfaces to locachy-net, locachy-setup's debug port and the udevd of
# locachy-net, as any user, in user, network, mount and process namespaces
# of the test's (unshare -rnmpf). The kernel, ip and systemd-udevd are the
# real ones: moves, name and altname clashes, renames and uevents are the
# kernel's. Dummy, ipvlan (a permanent address) and tun interfaces stand
# for cards: DIR/class-net,
# mounted over /sys/class/net, gives each a device of its own (not
# /sys/devices/virtual); the kernel log is DIR/kmsg, rc.conf DIR/rc.conf.
#   1. a card named as one in locachy-net goes, under a free name
#   2. a card of another type than Ethernet (raw IP, as a modem's) goes
#   3. a card renamed before the rule's program runs goes, by its index
#   4. a virtual interface stays; an interface gone is no error
#   5. one that cannot go (its altname taken there) stays, down, said once;
#      the others go all the same
#   6. the debug link's port is its card's permanent address, whatever its
#      name and present address; with no address recorded, none stays
#   7. locachy-setup debug-link on records the card's address and takes it
#      from locachy-net, finds it again under another name, gives it back;
#      its user-sudo writes the user's sudo rule, or keeps the old one
#   8. two movers of one card at once: it goes, nothing said
#   9. the host's udevd announces at its start the interfaces still on the
#      host (udev-client's coldplug), and the preset rule moves them; a
#      driver that refuses its announcement does not end the service
#  10. the udevd of locachy-net: the rules of interfaces only (/etc first,
#      masked ones none), a /dev of its own, never on the host
#  11. the Type-C wake of the host routers (--wake-tb): read only, and only
#      while a background Thunderbolt mode is on; power/control untouched
#  12. the Thunderbolt inbound ports (--sync-tb-filter): the broker's port and
#      rc.conf's compute_port (or the one passed), layered over the machine
#      profile; an invalid one refused
#  13. the system-sleep hook: NetworkManager asleep before, cards moved and
#      NetworkManager awake after, the service ended only when it does not wake
#  14. locachy-net-udev (in init_user_ns when run as root): BPF-filtered
#      SUBSYSTEM=net udevd drops non-net kernel events, and --relay-host-udev
#      forwards host-enriched non-net UDEV broadcasts verbatim into locachy-net
#      while blocking host SUBSYSTEM=net events
# A check this machine cannot give the precondition of (namespaces of the
# test's own, a sysfs of its network namespace, a TUN device, an interface
# rule not installed) is a SKIP line with its reason; the test then exits 77.
set -u
src=$(cd "$(dirname "$0")/.." && pwd)
out=${1:-/var/tmp/locachy-network-handoff-test}
if [ "${LOCACHY_HANDOFF_TEST:-}" != inner ]; then
    rm -rf "$out"
    mkdir -p "$out"
    out=$(cd "$out" && pwd)
    if [ "$(id -u)" = 0 ] && awk '$1==0 && $2==0 && $3==4294967295 { ok=1 } END { exit !ok }' /proc/self/uid_map 2>/dev/null; then
        . "$src/tools/base-library.sh"
        base_for_tests "$out/base-lib-init" || { echo "FAIL base library build for net-udev check"; exit 1; }
        # shellcheck disable=SC2086
        command cc -O2 -Wall -Wextra -Werror -D_GNU_SOURCE $BASE_CFLAGS -I"$src/base/include" -I"$src/base" \
            -o "$out/locachy-net-udev-init" "$src/progs/net-udev.c" $BASE_TEST_LINK || {
            echo "FAIL build locachy-net-udev"; exit 1
        }
        timeout 60 unshare -nmpf --mount-proc bash -euc '
            out=$1 helper=$2
            mount -t tmpfs tmpfs /run
            mkdir -p /run/netns /run/udev
            ip netns add locachy-net
            exec 3</proc/self/ns/net
            # 1) BPF-filtered systemd-udevd in locachy-net drops non-net events and keeps net events.
            ip netns exec locachy-net unshare --mount --propagation slave bash -euc '\''
                out=$1 helper=$2
                mount -t tmpfs -o mode=0755 tmpfs /run/udev
                mkdir -p /run/udev/rules.d
                printf "%s\n" "ACTION!=\"remove\", SUBSYSTEM==\"net\", ENV{LOCACHY_BPF_NET}=\"1\"" >/run/udev/rules.d/99-bpf-test.rules
                for d in /etc/udev/rules.d /usr/local/lib/udev/rules.d /usr/lib/udev/rules.d; do
                    [ ! -d "$d" ] || mount -t tmpfs -o ro,mode=0755 tmpfs "$d"
                done
                "$helper" --exec-net-udevd /usr/lib/systemd/systemd-udevd 2>"$out/bpf-udevd.log" &
                ud=$!
                "$helper" --relay-host-udev --host-ns-fd 3 2>"$out/relay.log" &
                rel=$!
                exec 3<&-
                trap "kill $rel $ud 2>/dev/null || true; wait $rel $ud 2>/dev/null || true" EXIT
                for _ in $(seq 1 100); do [ -S /run/udev/control ] && break; sleep 0.05; done
                [ -S /run/udev/control ] || { echo "FAIL bpf-filtered udevd did not start" >&2; exit 1; }
                timeout 5 stdbuf -oL udevadm monitor --udev --property >"$out/bpf-mon.out" 2>&1 &
                mon=$!
                sleep 0.25
                udevadm trigger --action=change --subsystem-match=input >/dev/null 2>&1 || true
                ip link add bpf_dummy0 type dummy
                ip link del bpf_dummy0
                sleep 0.25
                # Mark readiness for host-side synthetic libudev broadcast test.
                : >"$out/relay.ready"
                for _ in $(seq 1 80); do [ -e "$out/relay.sent" ] && break; sleep 0.05; done
                sleep 0.35
                kill "$mon" 2>/dev/null || true
                wait "$mon" 2>/dev/null || true
            '\'' _ "$out" "$helper" &
            ns_pid=$!
            exec 3<&-
            for _ in $(seq 1 100); do [ -e "$out/relay.ready" ] && break; sleep 0.05; done
            [ -e "$out/relay.ready" ] || { echo "FAIL relay test did not become ready" >&2; wait "$ns_pid" || true; exit 1; }
            # Emit two root libudev broadcasts on this isolated host netns (group 2):
            # one enriched input event (must be relayed verbatim) and one host net event (must be dropped).
            python3 -I - <<'\''PY'\''
import socket, struct
def send_udev(props):
    payload = b"".join(p.encode() + b"\0" for p in props)
    hdr = b"libudev\0" + struct.pack(">I", 0xfeedcafe) + struct.pack("=IIIIQQ", 40, 40, len(payload), 0, 0, 0)
    # 40-byte header: prefix(8) + magic(4) + hdr_size(4) + props_off(4) + props_len(4) + subsys_hash(4) + devtype_hash(4) + bloom_hi(4) + bloom_lo(4)
    hdr = b"libudev\0" + struct.pack(">I", 0xfeedcafe) + struct.pack("=IIIIIII", 40, 40, len(payload), 0, 0, 0, 0)
    assert len(hdr) == 40
    s = socket.socket(socket.AF_NETLINK, socket.SOCK_RAW, 15)
    s.bind((0, 0))
    s.sendto(hdr + payload, (0, 2))
    s.close()

send_udev([
    "ACTION=add",
    "DEVPATH=/devices/virtual/input/input99/event99",
    "SUBSYSTEM=input",
    "ID_INPUT=1",
    "ID_INPUT_MOUSE=1",
    "LOCACHY_RELAY_MARK=ok",
    "SEQNUM=99001",
    "USEC_INITIALIZED=123456",
])
send_udev([
    "ACTION=add",
    "DEVPATH=/devices/virtual/net/hostleak0",
    "SUBSYSTEM=net",
    "INTERFACE=hostleak0",
    "IFINDEX=99",
    "SEQNUM=99002",
    "USEC_INITIALIZED=123457",
])
PY
            : >"$out/relay.sent"
            wait "$ns_pid"
            grep -q "^LOCACHY_BPF_NET=1$" "$out/bpf-mon.out" || { echo "FAIL bpf-filtered udevd missed SUBSYSTEM=net" >&2; cat "$out/bpf-mon.out" >&2; exit 1; }
            ! grep -q "USEC_INITIALIZED=.*input" "$out/bpf-mon.out" || true
            grep -q "^ID_INPUT_MOUSE=1$" "$out/bpf-mon.out" || { echo "FAIL relay did not forward host input event" >&2; cat "$out/bpf-mon.out" >&2; exit 1; }
            grep -q "^LOCACHY_RELAY_MARK=ok$" "$out/bpf-mon.out" || { echo "FAIL relay did not preserve host input properties" >&2; cat "$out/bpf-mon.out" >&2; exit 1; }
            if grep -q "hostleak0" "$out/bpf-mon.out"; then
                echo "FAIL relay leaked host SUBSYSTEM=net event into locachy-net" >&2
                cat "$out/bpf-mon.out" >&2
                exit 1
            fi
            # Confirm zero stripped input events arrived from locachy-net udevd (the only input event is our relayed one).
            input_events=$(grep -c "^SUBSYSTEM=input$" "$out/bpf-mon.out" || true)
            if [ "$input_events" != 1 ]; then
                echo "FAIL expected exactly 1 relayed SUBSYSTEM=input event, got $input_events" >&2
                cat "$out/bpf-mon.out" >&2
                exit 1
            fi
            echo "PASS locachy-net-udev: BPF-filtered net udevd drops non-net kernel events and relay forwards host non-net UDEV broadcasts verbatim"
        ' _ "$out" "$out/locachy-net-udev-init" || exit 1
    else
        echo "SKIP locachy-net-udev BPF + host relay: requires root in initial user namespace"
    fi
    if ! err=$(unshare -rnmpf --mount-proc true 2>&1); then
        echo "SKIP network-handoff: no user, network, mount and process namespaces of its own here (${err%%$'\n'*})"
        exit 77
    fi
    LOCACHY_HANDOFF_TEST=inner exec timeout 300 unshare -rnmpf --mount-proc bash "$0" "$out"
fi
fail=0 skipped=0
# check NAME CONDITION [LOG]: on a FAIL, LOG (what the step said) is shown.
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; fail=1; [ -z "${3:-}" ] || sed 's/^/    /' "$3"; fi; }
skip() { echo "SKIP $1: $2"; skipped=$((skipped + 1)); } # NAME REASON

mount -t tmpfs tmpfs /run
mkdir -p /run/netns /run/udev /run/dbus
# A sysfs of the test's network namespace: kernfs shows in /sys/class/net and
# /sys/devices/virtual/net only the interfaces of the namespace that mounted
# it (fs/sysfs/mount.c sysfs_init_fs_context, fs/kernfs/dir.c). In a user
# namespace the kernel mounts one only where a whole sysfs is visible already,
# writable if this one is (fs/namespace.c, mount_too_revealing): never over a
# read-only /sys, nor over one with a mount on a directory not always empty.
# Read-only would not do either: ip netns exec unmounts a sysfs the test
# mounted and mounts a writable one in its place (iproute2 lib/namespace.c,
# netns_switch). Without it /sys is the env's, of another network namespace,
# and the checks that read the test's interfaces there are skipped (sys_check).
no_sys=
if ! err=$(mount -t sysfs sysfs /sys 2>&1); then
    no_sys="no sysfs of the test's network namespace here, /sys is another's (${err%%$'\n'*})"
fi
sys_check() { if [ -z "$no_sys" ]; then check "$@"; else skip "$1" "$no_sys"; fi; } # as check
: >"$out/kmsg"
# A container may have no /dev/kmsg to bind DIR/kmsg over: then a /dev of the
# test's own, as network-client --udevd makes one (a tmpfs, the container's
# nodes bound into it), so nothing is written into the container's /dev.
if [ ! -e /dev/kmsg ]; then
    mkdir /run/test-dev
    mount -t tmpfs -o mode=0755,nosuid tmpfs /run/test-dev
    for node in /dev/*; do
        name=${node##*/}
        if [ -L "$node" ]; then
            ln -s "$(readlink "$node")" "/run/test-dev/$name"
        elif [ -d "$node" ]; then
            mkdir "/run/test-dev/$name" && mount --rbind "$node" "/run/test-dev/$name"
        else
            : >"/run/test-dev/$name" && mount --bind "$node" "/run/test-dev/$name"
        fi
    done
    : >/run/test-dev/kmsg
    mount --move /run/test-dev /dev && rmdir /run/test-dev
fi
check "the test's kernel log: DIR/kmsg is /dev/kmsg (what is said is read there)" \
    "mount --bind $out/kmsg /dev/kmsg"
mkdir -p "$out/class-net" "$out/devices" "$out/bin" "$out/rules"
ln -s /sys/devices/virtual/net/lo "$out/class-net/lo"
mount --bind "$out/class-net" /sys/class/net
# rc.conf as network-client reads it (locachy-config rc get): /etc/locachy/rc.conf
# is DIR/rc.conf, the machine profiles DIR/machines (test-network-root.sh).
. "$src/tools/test-network-root.sh"
network_root "$src" "$out" "$out/rc.conf" || { echo "FAIL the test's rc.conf root (overlays, locachy-config)"; exit 1; }
# nmcli (locachy-setup's): there is no NetworkManager here.
printf '#!/bin/sh\nexit 0\n' >"$out/bin/nmcli"
chmod +x "$out/bin/nmcli"
export PATH=$out/bin:$PATH LOCACHY_SETUP_RC=$out/rc.conf
export LOCACHY_NETWORK_CLIENT=$src/link/network-client
NC=$src/link/network-client
nc() { bash "$NC" "$@"; }
in_ns() { ip netns exec locachy-net "$@"; }
# ip netns exec mounts a sysfs of locachy-net, under the rule above.
if ! err=$({ ip netns add locachy-net && in_ns ip link set lo up; } 2>&1); then
    echo "SKIP network-handoff: no command runs in a network namespace of the test's here (${err%%$'\n'*})"
    [ "$fail" = 0 ] || exit 1
    exit 77
fi

slot=16
# card NAME MAC: a card's interface on the host, a device of its own in
# class-net (a slot of the test's PCI bus).
card() {
    ip link add "$1" address "$2" type dummy
    device "$1"
}
# perm_card NAME PERM: a card with a permanent address, PERM (an ipvlan:
# NET_ADDR_PERM, so the kernel keeps its address at registration as its
# permanent one, net/core/dev.c); NetworkManager's address on it later is
# its lower interface's, set by new_address NAME ADDRESS.
# In locachy-net with in=in_ns.
perm_card() {
    ${in:-} ip link add "l-$1" address "$2" type dummy
    ${in:-} ip link add "$1" link "l-$1" type ipvlan mode l2
}
new_address() { ${in:-} ip link set "l-$1" address "$2"; }
device() {
    slot=$((slot + 1))
    mkdir -p "$out/devices/pci0000:00/0000:00:$slot.0/net/$1"
    ln -sfn "$out/devices/pci0000:00/0000:00:$slot.0/net/$1" "$out/class-net/$1"
}
ifindex() { ip -o link show dev "$1" 2>/dev/null | sed -n 's/^\([0-9]*\): .*/\1/p'; }
here() { ip -o link show | grep -qi "link/[a-z]* $1 "; }
there() { in_ns ip -o link show | grep -i "link/[a-z]* $1 " | sed -n 's/^[0-9]*: \([^:@]*\).*/\1/p'; }
said() { grep -c "$1" "$out/kmsg"; }
rc() { printf '%s\n' 'service_network="/usr/local/lib/locachy/network-client"' "$@" >"$out/rc.conf"; }
rc
in_ns ip link add eth0 address 02:00:00:00:00:01 type dummy

# 1. A card named as one in locachy-net (a USB card hotplugged after boot).
card eth0 52:54:00:00:00:21
nc --ifindex "$(ifindex eth0)"
new=$(there 52:54:00:00:00:21)
check "a card named eth0 as one in locachy-net goes there, as $new" \
    "! here 52:54:00:00:00:21 && [[ \$new =~ ^eth[1-9][0-9]*$ ]] && [ \$(said '<3>') = 0 ]"
card eth0 52:54:00:00:00:22
nc --ifindex "$(ifindex eth0)"
check "and a second one" "! here 52:54:00:00:00:22 && [ -n \"\$(there 52:54:00:00:00:22)\" ]"

# 2. Raw IP (ARPHRD_NONE), as qmi_wwan's and mhi_net's: a tun interface.
if err=$(ip tuntap add mode tun name wwan0 2>&1); then
    device wwan0
    nc --ifindex "$(ifindex wwan0)"
    check "a card of raw IP goes (type $(in_ns cat /sys/class/net/wwan0/type 2>/dev/null))" \
        "[ -z \"\$(ifindex wwan0)\" ] && [ \"\$(in_ns cat /sys/class/net/wwan0/type)\" = 65534 ]"
else
    skip "a card of raw IP goes" "no tun interface here to stand for one (ip tuntap add, which opens /dev/net/tun: ${err%%$'\n'*})"
fi

# 3. Renamed by udevd (NAME=, a .link file) after the rule was read.
card eth5 52:54:00:00:00:25
index=$(ifindex eth5)
ip link set eth5 name lan0
device lan0
nc --ifindex "$index"
check "by its index: it goes" "! here 52:54:00:00:00:25 && [ \"\$(there 52:54:00:00:00:25)\" = lan0 ]"

# 4. Software's own interfaces; one gone.
ip link add v0 address 52:54:00:00:00:30 type dummy
ln -s /sys/devices/virtual/net/v0 "$out/class-net/v0"
nc --ifindex "$(ifindex v0)"
# In another namespace's sysfs v0's link leads nowhere: it would stay unseen.
sys_check "a virtual interface stays" "here 52:54:00:00:00:30"
nc --ifindex 999
status=$?
check "an interface gone: no error, nothing said" "[ $status = 0 ] && [ \$(said '<3>') = 0 ]"

# 5. One that cannot go: its altname is a name in locachy-net (EEXIST, with or
# without a pattern).
card c1 52:54:00:00:00:41
ip link property add dev c1 altname lan9
in_ns ip link add lan9 address 02:00:00:00:00:09 type dummy
ip link set c1 up
card eth6 52:54:00:00:00:46
card eth7 52:54:00:00:00:47
nc --interfaces
status=$?
check "the one that cannot go stays, down, said once at <3>" \
    "here 52:54:00:00:00:41 && ! ip -o link show c1 | grep -q '[<,]UP[,>]' && [ \$(said '<3>network-client: c1 stays on the host, down') = 1 ]"
check "the others go all the same; the whole fails ($status)" \
    "! here 52:54:00:00:00:46 && ! here 52:54:00:00:00:47 && [ $status = 1 ]"
ip link del c1

# 6. The debug link's port: debug_link_mac, its card's permanent address.
rc 'service_link="/usr/local/lib/locachy/link-client fe80::1 2300"' 'debug_link_interface="eth0"' \
    'debug_link_mac="52:54:00:00:00:10"'
card eth0 52:54:00:00:00:31
perm_card eth1 52:54:00:00:00:10
new_address eth1 02:12:34:56:78:9a
device eth1
nc --interfaces
check "another card named eth0 (debug_link_interface) goes" "! here 52:54:00:00:00:31"
check "the card of debug_link_mac stays, its address changed (permaddr $(nc --address eth1))" \
    "ip -o link show dev eth1 | grep -q 'link/ether 02:12:34:56:78:9a '"
check "network-client --debug-port: eth1" "[ \"\$(nc --debug-port)\" = eth1 ]"
card eth2 02:00:00:00:00:10
check "a card without a permanent address: its address names it (as NetworkManager)" \
    "[ \"\$(nc --address eth2)\" = 02:00:00:00:00:10 ]"
ip link del eth2
rc 'service_link="/usr/local/lib/locachy/link-client fe80::1 2300"' 'debug_link_interface="eth1"'
nc --interfaces
check "the link on, no debug_link_mac: none stays, said at <4>" \
    "[ -z \"\$(ifindex eth1)\" ] && [ \$(said '<4>network-client: the debug link has no port') -ge 1 ]"

# 7. locachy-setup debug-link on, a card in locachy-net (NetworkManager's
# address on it, not its own).
in=in_ns perm_card lan4 52:54:00:00:00:44
in=in_ns new_address lan4 02:00:00:00:00:44
rc 'debug_link_interface="eth0"'
bash "$src/link/locachy-setup" debug-link on fe80::1 2300 lan4 >"$out/setup.log" 2>&1
device lan4
check "debug-link on lan4: its permanent address recorded, the port here" \
    "grep -qx 'debug_link_mac=\"52:54:00:00:00:44\"' $out/rc.conf && grep -q '^service_link=' $out/rc.conf && [ -n \"\$(ifindex lan4)\" ]"
ip link set lan4 name lan5
device lan5
check "renamed lan5 (another boot): --debug-port lan5, it stays" \
    "[ \"\$(nc --debug-port)\" = lan5 ] && nc --interfaces && [ -n \"\$(ifindex lan5)\" ]"
bash "$src/link/locachy-setup" debug-link off >>"$out/setup.log" 2>&1
check "debug-link off: it goes to locachy-net" "[ -z \"\$(ifindex lan5)\" ] && in_ns ip link show dev lan5 >/dev/null"
rm "$out/class-net/lan5" # gone from the host's sysfs, as the kernel's
bash "$src/link/locachy-setup" debug-link on >>"$out/setup.log" 2>&1
device lan5
check "debug-link on again: found in locachy-net by its address, here again" "[ -n \"\$(ifindex lan5)\" ]"
in_ns ip link add r0 type dummy
check "a card with a random address (addr_assign_type 1) is refused" \
    "! in_ns bash $NC --address r0 2>/dev/null && ! bash $src/link/locachy-setup debug-link on fe80::1 2300 r0 >>$out/setup.log 2>&1"
ip link set dev lan5 netns locachy-net
rc

# 7b. locachy-setup user-sudo, the one writer of the user's sudo rule (make.sh
# and the wizard call it): for uid 1000, whatever its name; a rule visudo
# refuses leaves the old one, and no unfinished file stays.
user_sudo() { # ENTRY: what getent finds for uid 1000
    printf '#!/bin/sh\n[ "$*" = "passwd 1000" ] && [ -n "%s" ] && echo "%s"\n' "$1" "$1" >"$out/bin/getent"
    chmod +x "$out/bin/getent"
    LOCACHY_SETUP_SUDOERS=$out/sudoers.d/10-user bash "$src/link/locachy-setup" user-sudo >>"$out/setup.log" 2>&1
}
printf '#!/bin/sh\n! grep -q "^bad " "$2" || { echo "syntax error" >&2; exit 1; }\n' >"$out/bin/visudo"
chmod +x "$out/bin/visudo"
mkdir "$out/sudoers.d"
check "no user yet: no sudo rule, no failure" "user_sudo '' && [ -z \"\$(ls $out/sudoers.d)\" ]"
check "the user (uid 1000) gets sudo, mode 0440" \
    "user_sudo tester:x:1000:1000::/home/tester:/bin/bash && grep -qx 'tester ALL=(ALL:ALL) ALL' $out/sudoers.d/10-user && [ \"\$(stat -c %a $out/sudoers.d/10-user)\" = 440 ]"
check "a rule visudo refuses: said with visudo's reason, the old rule stays alone" \
    "! user_sudo bad:x:1000:1000::/home/bad:/bin/bash && tail -n 2 $out/setup.log | grep -q 'syntax error' && grep -q '^tester ' $out/sudoers.d/10-user && [ \"\$(ls $out/sudoers.d)\" = 10-user ]"
rm "$out/bin/getent" "$out/bin/visudo"

# 8. Two movers of one card at once (network-client's start, the rule's run).
card eth12 52:54:00:00:00:52
before=$(said '<3>')
nc --ifindex "$(ifindex eth12)" & nc --interfaces & wait
check "two movers at once: it goes, nothing said" "! here 52:54:00:00:00:52 && [ \$(said '<3>') = $before ]"

# 9. A card that appeared while the host's udevd was not there (its start,
# its restart): its coldplug (udev-client's line) announces it, the preset
# rule moves it. The rule's program is this network-client; DEVPATH!=
# "/devices/virtual/*" is left out, the test's cards being dummies.
card eth13 52:54:00:00:00:53
sed -e 's|DEVPATH!="/devices/virtual/\*", ||' \
    -e "s|/usr/local/lib/locachy/network-client|/usr/bin/env LOCACHY_CONFIG_TOOL=$LOCACHY_CONFIG_TOOL PATH=$PATH /bin/bash $NC|" \
    "$src/link/90-locachy-network.rules" >"$out/rules/90-locachy-network.rules"
check "the preset rule is valid (udevadm verify)" \
    "udevadm verify --resolve-names=never $src/link/90-locachy-network.rules >$out/verify.log 2>&1"
unshare --mount --propagation private bash -c 'mount -t tmpfs tmpfs /run/udev
    mount -t tmpfs -o ro tmpfs /usr/lib/udev/rules.d
    mount --bind "$0" /etc/udev/rules.d
    exec /usr/lib/systemd/systemd-udevd' "$out/rules" 2>"$out/host-udevd.log" &
hudevd=$!
# udevd's control socket, in udevd's own root: systemd-udevd's
# /run/udev/control may be a link to its Varlink socket by an absolute path,
# which through /proc/PID/root would resolve in this shell's root.
udevd_up() {
    local root=/proc/$1/root ctl=/proc/$1/root/run/udev/control target
    if [ -L "$ctl" ]; then
        target=$(readlink "$ctl") || return 1
        case $target in /*) ctl=$root$target ;; *) ctl=$root/run/udev/$target ;; esac
    fi
    [ -S "$ctl" ]
}
for _ in $(seq 1 100); do udevd_up "$hudevd" && break; sleep 0.05; done
check "until the host's udevd announces it, eth13 is on the host" \
    "udevd_up $hudevd && here 52:54:00:00:00:53" "$out/host-udevd.log"
# What udev-client's line announces, read in the test's sysfs (udevadm reads
# devices under /sys only, not the test's class-net); then that announcement
# of eth13, the write of "add" to its uevent file that udevadm trigger makes.
coldplug=$(sed -n 's/^\(udevadm trigger --type=devices --action=add[^|]*\) || .*/\1/p' "$src/link/udev-client")
[ -n "$no_sys" ] ||
    unshare --mount bash -c "umount /sys/class/net && $coldplug --dry-run --verbose" >"$out/coldplug.list" 2>"$out/coldplug.err"
sys_check "udev-client's coldplug ($coldplug) announces eth13" \
    "grep -qx /sys/devices/virtual/net/eth13 $out/coldplug.list" "$out/coldplug.err"
[ -n "$no_sys" ] ||
    nsenter -t "$hudevd" -m bash -c 'printf add >/sys/devices/virtual/net/eth13/uevent && udevadm settle -t 10'
sys_check "announced, eth13 goes (the preset rule)" "! here 52:54:00:00:00:53 && [ -n \"\$(there 52:54:00:00:00:53)\" ]"
kill "$hudevd"
wait "$hudevd" 2>/dev/null
# A driver that refuses its announcement (a battery gauge's EIO), after which
# udevadm trigger ends with a status: the service of the host's udevd goes on.
mkdir "$out/refuse"
printf '#!/bin/sh\n[ "$1" != trigger ] || exit 1\n' >"$out/refuse/udevadm"
printf '#!/bin/sh\nexit 1\n' >"$out/refuse/kmod"
printf '#!/bin/sh\n' >"$out/refuse/systemd-sysusers"
chmod +x "$out/refuse"/*
unshare --mount --propagation private bash -c 'mount -t tmpfs tmpfs /run/udev
    mount -t tmpfs -o ro tmpfs /usr/lib/udev/rules.d
    PATH=$0:$PATH exec sh "$1"' "$out/refuse" "$src/link/udev-client" 2>"$out/refuse.log" &
hudevd=$!
for _ in $(seq 1 100); do [ -e "/proc/$hudevd/root/run/udev/locachy-settled" ] && break; sleep 0.05; done
check "a driver refuses its announcement: udevd goes on, and it is said" \
    "[ -e /proc/$hudevd/root/run/udev/locachy-settled ] && grep -q 'udev-client: a driver refused' $out/kmsg" "$out/refuse.log"
kill "$hudevd" $(ps -o pid= --ppid "$hudevd")
wait "$hudevd" 2>/dev/null

# 10. The udevd of locachy-net, started as network-client starts it. In
# /etc/udev/rules.d: a rule of no interface's (it must not run), one of
# NetworkManager's replaced, one masked.
nc --udevd 2>/dev/null
status=$?
check "--udevd on the host: refused ($status), nothing hidden" \
    "[ $status = 2 ] && [ -n \"\$(ls /usr/lib/udev/rules.d)\" ]"
mkdir -p "$out/etc-rules"
printf '%s\n' "ACTION==\"add\", RUN+=\"/usr/bin/touch $out/hidden-ran\"" >"$out/etc-rules/95-probe.rules"
printf '%s\n' 'SUBSYSTEM=="net", ENV{PROBE_ETC}="1"' >"$out/etc-rules/85-nm-unmanaged.rules"
ln -s /dev/null "$out/etc-rules/81-net-dhcp.rules"
mount --bind "$out/etc-rules" /etc/udev/rules.d
cat >"$out/netns.sh" <<'INNER'
# In locachy-net, where NetworkManager would run: its /run/udev, its udevd.
nc=$1 out=$2
mount -t tmpfs -o mode=0755 tmpfs /run/udev
unshare --mount --propagation private bash "$nc" --udevd 2>"$out/netns-udevd.log" &
udevd=$!
for _ in $(seq 1 100); do [ -S /run/udev/control ] && break; sleep 0.05; done
ip link add n1 address 02:00:00:00:00:61 type dummy
udevadm settle -t 10
udevadm info /sys/class/net/n1 >"$out/n1.info" 2>&1
root=/proc/$udevd/root
ls "$root/run/udev/rules.d" | tr '\n' ' ' >"$out/netns-rules"
wc -c <"$root/run/udev/rules.d/81-net-dhcp.rules" >"$out/netns-masked"
{ ls -A "$root/usr/lib/udev/rules.d"; ls -A "$root/etc/udev/rules.d"; } >"$out/netns-hidden"
ls -A "$root/dev" | tr '\n' ' ' >"$out/netns-dev"
kill "$udevd"
wait "$udevd"
INNER
in_ns unshare --mount --propagation slave bash "$out/netns.sh" "$NC" "$out"
check "NetworkManager's view: n1 initialized, ID_NET_DRIVER=dummy (50-net-driver)" \
    "grep -q '^E: USEC_INITIALIZED=' $out/n1.info && grep -qx 'E: ID_NET_DRIVER=dummy' $out/n1.info"
check "/etc first: its 85-nm-unmanaged.rules, not /usr/lib's" "grep -qx 'E: PROBE_ETC=1' $out/n1.info"
check "systemd's 99-systemd.rules (SYSTEMD_ALIAS)" "grep -q '^E: SYSTEMD_ALIAS=' $out/n1.info"
check "a rule of no interface's (95-probe.rules) did not run" "[ ! -e $out/hidden-ran ]"
# Its rules: network-client's 50-net-driver.rules, the test's /etc ones and
# each other rule of interfaces installed here (systemd's, NetworkManager's);
# one installed nowhere cannot be read, so it is not expected: said.
want= absent=
for name in 50-net-driver 75-net-description 80-net-setup-link 81-net-bridge 81-net-dhcp \
    82-net-auto-link-local 84-nm-drivers 85-nm-unmanaged 99-systemd; do
    if [ "$name" = 50-net-driver ] || [ -e "/etc/udev/rules.d/$name.rules" ] ||
        [ -e "/usr/local/lib/udev/rules.d/$name.rules" ] || [ -e "/usr/lib/udev/rules.d/$name.rules" ]; then
        want+="$name.rules "
    else
        absent+=" $name.rules"
    fi
done
check "its rules: $(cat "$out/netns-rules")" "[ \"\$(cat $out/netns-rules)\" = '$want' ]"
[ -z "$absent" ] || skip "its rules include$absent" "not installed in any rules directory here"
check "the masked one (a link to /dev/null) empty" "[ \"\$(cat $out/netns-masked)\" = 0 ]"
check "the other rules directories hidden from it" "[ ! -s $out/netns-hidden ]"
check "its /dev: $(cat "$out/netns-dev")" \
    "! tr ' ' '\n' <$out/netns-dev | grep -qvxE 'null|zero|full|random|urandom|kmsg|char|block|'"
check "it set no mode of the host's device nodes" "! grep -q 'Failed to set owner/mode' $out/netns-udevd.log"

# 11. Type-C partner Thunderbolt runtime-PM wake (--wake-tb, read-only):
#     ICM host router (0-0/nvm_active0/nvmem + domain0/boot_acl), USB4 SW CM
#     host router (1-0/nvm_active0/nvmem), and PCI NHI config read; downstream
#     0-1 and non-host 0-1-0 skipped; no-op when background TB modes are off;
#     power/control never modified; missing directories succeed cleanly.
check "the preset rule triggers --wake-tb on typec_partner add" \
    "grep -q 'ENV{DEVTYPE}==\"typec_partner\"' $src/link/90-locachy-network.rules && grep -q -- '--wake-tb' $src/link/90-locachy-network.rules"
mkdir -p "$out/tb-bus/domain0" "$out/tb-bus/0-0/power" "$out/tb-bus/0-0/nvm_active0" \
    "$out/tb-bus/1-0/power" "$out/tb-bus/1-0/nvm_active0" \
    "$out/tb-bus/0-1/nvm_active0" "$out/tb-bus/0-1-0/nvm_active0" \
    "$out/tb-pci/0000:07:00.0/power"
printf 'auto\n' >"$out/tb-bus/0-0/power/control"
printf 'auto\n' >"$out/tb-bus/1-0/power/control"
printf 'auto\n' >"$out/tb-pci/0000:07:00.0/power/control"
mkfifo "$out/tb-bus/0-0/nvm_active0/nvmem" "$out/tb-bus/domain0/boot_acl" \
    "$out/tb-bus/1-0/nvm_active0/nvmem" "$out/tb-pci/0000:07:00.0/config"
# FIFOs with no writer block until timeout if mistakenly read: 0-1 and 0-1-0 must be skipped.
mkfifo "$out/tb-bus/0-1/nvm_active0/nvmem" "$out/tb-bus/0-1-0/nvm_active0/nvmem"
(printf 'M' >"$out/tb-bus/0-0/nvm_active0/nvmem" && : >"$out/wake-nvm0") &
wp0=$!
(printf ',' >"$out/tb-bus/domain0/boot_acl" && : >"$out/wake-bootacl") &
wp1=$!
(printf 'N' >"$out/tb-bus/1-0/nvm_active0/nvmem" && : >"$out/wake-nvm1") &
wp2=$!
(printf '1234' >"$out/tb-pci/0000:07:00.0/config" && : >"$out/wake-pci") &
wp3=$!
printf 'extdisplay_tb_shared="1"\n' >"$out/rc.conf"
timeout 5 env LOCACHY_TB_BUS_DIR="$out/tb-bus" LOCACHY_TB_PCI_DIR="$out/tb-pci" bash "$NC" --wake-tb
wake_rc=$?
if [ "$wake_rc" = 0 ]; then
    # Writers unblock as soon as --wake-tb reads their FIFOs; give them a moment
    # to create the marker files before cleaning up any stuck writer.
    for _ in $(seq 1 40); do
        [ -e "$out/wake-nvm0" ] && [ -e "$out/wake-bootacl" ] && [ -e "$out/wake-nvm1" ] && [ -e "$out/wake-pci" ] && break
        sleep 0.05
    done
fi
kill "$wp0" "$wp1" "$wp2" "$wp3" 2>/dev/null || :
wait "$wp0" "$wp1" "$wp2" "$wp3" 2>/dev/null || :
check "--wake-tb wakes ICM router+boot_acl, USB4 router and PCI config without touching 0-1 or 0-1-0" \
    "[ $wake_rc = 0 ] && [ -e $out/wake-nvm0 ] && [ -e $out/wake-bootacl ] && [ -e $out/wake-nvm1 ] && [ -e $out/wake-pci ]"
: >"$out/rc.conf"
check "--wake-tb is a no-op when background Thunderbolt modes are off" \
    "timeout 5 env LOCACHY_TB_BUS_DIR=$out/tb-bus LOCACHY_TB_PCI_DIR=$out/tb-pci bash $NC --wake-tb"
# The peripheral service listens on Thunderbolt too (sync_tb_filter opens its port).
printf 'service_periph="/usr/local/bin/locachy-net /usr/local/lib/locachy/periphd"\n' >"$out/rc.conf"
(printf 'M' >"$out/tb-bus/0-0/nvm_active0/nvmem" && : >"$out/wake-periph") &
wp0=$!
(printf ',' >"$out/tb-bus/domain0/boot_acl") &
wp1=$!
(printf 'N' >"$out/tb-bus/1-0/nvm_active0/nvmem") &
wp2=$!
(printf '1234' >"$out/tb-pci/0000:07:00.0/config") &
wp3=$!
timeout 5 env LOCACHY_TB_BUS_DIR="$out/tb-bus" LOCACHY_TB_PCI_DIR="$out/tb-pci" bash "$NC" --wake-tb
wake_rc=$?
for _ in $(seq 1 40); do [ -e "$out/wake-periph" ] && break; sleep 0.05; done
kill "$wp0" "$wp1" "$wp2" "$wp3" 2>/dev/null || :
wait "$wp0" "$wp1" "$wp2" "$wp3" 2>/dev/null || :
check "--wake-tb wakes the host routers when only the peripheral service is on" \
    "[ $wake_rc = 0 ] && [ -e $out/wake-periph ]"
: >"$out/rc.conf"
check "--wake-tb never modifies power/control" \
    "[ \"\$(cat $out/tb-bus/0-0/power/control)\" = auto ] && [ \"\$(cat $out/tb-bus/1-0/power/control)\" = auto ] && [ \"\$(cat $out/tb-pci/0000:07:00.0/power/control)\" = auto ]"
printf 'extdisplay_tb_shared="1"\n' >"$out/rc.conf"
check "--wake-tb exits 0 when no Thunderbolt sysfs exists" \
    "LOCACHY_TB_BUS_DIR=$out/absent-bus LOCACHY_TB_PCI_DIR=$out/absent-pci bash $NC --wake-tb"

# 12. The Thunderbolt inbound ports (--sync-tb-filter) into the shipped
#     locachy-filter of locachy-net: the extended display's broker port and
#     the compute port of rc.conf (compute_port, layered over the machine
#     profile as rc_read does), or the one compute-client passes; never a
#     fixed 27184 when the user chose another.
awk '/^ip netns exec "\$NS" nft -f - <<.EOF.$/{f=1;next} /^EOF$/{if(f)exit} f' "$NC" >"$out/locachy-filter.nft"
in_ns nft -f "$out/locachy-filter.nft"
tb_ports() { in_ns nft -j list set inet locachy-filter tb_tcp_ports |
    python3 -I -c 'import json,sys; s=[i["set"] for i in json.load(sys.stdin)["nftables"] if "set" in i][0]; print(" ".join(str(e) for e in sorted(s.get("elem", []))))'; }
tb_sync() { LOCACHY_EXTDISPLAY_BROKER=${broker:-$out/extdisplay-broker} bash "$NC" --sync-tb-filter "$@"; }
mkdir -p "$out/machines"
# The broker's port from its one definition (extdisplay-broker-protocol.h),
# printed as the broker's --print-port prints it.
printf '%s\n' '#include <stdio.h>' '#include <string.h>' '#include "extdisplay-broker-protocol.h"' \
    'int main(int c, char **v) { if (c != 2 || strcmp(v[1], "--print-port")) return 2;' \
    '    printf("%d\n", EXTDISPLAY_BROKER_PORT); return 0; }' >"$out/broker-port.c"
# shellcheck disable=SC2086
cc -Wall -Wextra -Werror -I"$src/progs" -o "$out/extdisplay-broker" "$out/broker-port.c" $BASE_TEST_LINK
broker_port=$("$out/extdisplay-broker" --print-port)
printf '%s\n' 'service_compute="/usr/local/lib/locachy/compute-client"' 'compute_bind_tb="1"' 'compute_port="31337"' \
    >"$out/rc.conf"
tb_sync
status=$?
check "custom compute_port 31337: the broker's port ($broker_port) and 31337 open on Thunderbolt, not 27184 (exit $status: $(tb_ports))" \
    "[ $status = 0 ] && [ -n '$broker_port' ] && [ \"\$(tb_ports)\" = '$broker_port 31337' ]"
check "network-client has no port number of its own; the compute default is defined once (locachy_rc.sh)" \
    "! grep -Eq '\\b2718[34]\\b' $NC && [ \"\$(grep -c '2718[34]' $src/link/locachy_rc.sh)\" = 1 ] && grep -q '^LOCACHY_COMPUTE_DEFAULT_PORT=\"27184\"' $src/link/locachy_rc.sh"
tb_sync 40001
check "the port compute-client passes (40001) wins over rc.conf ($(tb_ports))" "[ \"\$(tb_ports)\" = '$broker_port 40001' ]"
tb_sync 70000 2>"$out/tbport.err"
status=$?
check "an invalid port is refused with its reason (exit $status), the sets kept" \
    "[ $status = 2 ] && grep -q 'invalid compute port' $out/tbport.err && [ \"\$(tb_ports)\" = '$broker_port 40001' ]"
printf '%s\n' 'machine="tbbox"' 'service_compute="/usr/local/lib/locachy/compute-client"' 'compute_bind_tb="1"' \
    >"$out/rc.conf"
printf '%s\n' 'description="test profile"' 'compute_port="31338"' >"$out/machines/tbbox.conf"
tb_sync
check "compute_port from the machine profile (31338) when rc.conf has none ($(tb_ports))" \
    "[ \"\$(tb_ports)\" = '$broker_port 31338' ]"
printf '%s\n' 'compute_port=""' >>"$out/rc.conf"
before=$(said 'the default 27184 is opened')
tb_sync
check "an explicit empty compute_port overrides the profile: locachy-compute's default (27184) opened, said ($(tb_ports))" \
    "[ \"\$(tb_ports)\" = '$broker_port 27184' ] && [ \$(said 'the default 27184 is opened') -gt $before ]"
printf '%s\n' 'service_compute="/usr/local/lib/locachy/compute-client"' 'compute_bind_tb="1"' 'compute_port="31337"' \
    >"$out/rc.conf"
before=$(said 'extended display port stays closed')
broker=$out/absent-broker tb_sync
check "no broker installed: its port closed, said; the compute port open ($(tb_ports))" \
    "[ \"\$(tb_ports)\" = 31337 ] && [ \$(said 'extended display port stays closed') -gt $before ]"
printf '%s\n' 'service_compute=""' 'compute_bind_tb="1"' 'compute_port="31337"' >"$out/rc.conf"
tb_sync
check "service_compute empty (off): no Thunderbolt port opened ($(tb_ports))" "[ -z \"\$(tb_ports)\" ]"

# 13. The system-sleep hook (network-client-sleep, as process 1 runs it):
#     before, NetworkManager asked to sleep; after, a card back on the host
#     goes to locachy-net and NetworkManager wakes; when it does not answer,
#     the service (a session leader of process 1's, here the test's bash) is
#     ended so that it starts again. dbus-send is the test's, recording.
rc
cat >"$out/bin/dbus-send" <<EOF
#!/bin/sh
echo "\$*" >>"$out/dbus.calls"
case \$(cat "$out/dbus.mode" 2>/dev/null) in
awake) echo "Error org.freedesktop.NetworkManager.AlreadyAsleepOrAwake: Already awake" >&2; exit 1 ;;
fail) echo "Error org.freedesktop.DBus.Error.NoReply: no reply" >&2; exit 1 ;;
esac
echo "method return"
EOF
chmod +x "$out/bin/dbus-send"
hook() { SYSTEMD_SLEEP_ACTION=suspend LOCACHY_NETWORK_CLIENT=$NC LOCACHY_NETWORK_PIDFILE=$out/nc.pid \
    sh "$src/link/network-client-sleep" "$@"; }
: >"$out/dbus.calls"
hook pre suspend
status=$?
check "pre: NetworkManager asked to sleep (exit $status)" \
    "[ $status = 0 ] && grep -q 'org.freedesktop.NetworkManager.Sleep boolean:true' $out/dbus.calls"
card eth21 52:54:00:00:00:61
: >"$out/dbus.calls"
hook post suspend
status=$?
check "post: the card back on the host goes to locachy-net, NetworkManager wakes (exit $status)" \
    "[ $status = 0 ] && ! here 52:54:00:00:00:61 && [ -n \"\$(there 52:54:00:00:00:61)\" ] && grep -q 'Sleep boolean:false' $out/dbus.calls"
echo awake >"$out/dbus.mode"
setsid sleep 300 &
svc=$!
for _ in $(seq 1 50); do [ "$(ps -o sid= -p "$svc" 2>/dev/null | tr -d ' ')" = "$svc" ] && break; sleep 0.05; done
echo "$svc" >"$out/nc.pid"
hook post suspend
check "post, NetworkManager already awake: success, the service kept" "kill -0 $svc 2>/dev/null"
echo fail >"$out/dbus.mode"
before=$(said 'did not wake')
hook post suspend
status=$?
for _ in $(seq 1 50); do kill -0 "$svc" 2>/dev/null || break; sleep 0.05; done
check "post, NetworkManager not answering: said, the service ended for process 1 to start again (exit $status)" \
    "[ $status = 0 ] && ! kill -0 $svc 2>/dev/null && [ \$(said 'did not wake') -gt $before ]"
wait "$svc" 2>/dev/null
echo "$$" >"$out/nc.pid" # not a session leader of process 1's: never ended
hook post suspend
check "post: a recorded pid that is not the service is never signalled" "kill -0 $$"
rm -f "$out/dbus.mode" "$out/bin/dbus-send"
check "the hook refuses a call without pre or post (exit 2)" \
    "! sh $src/link/network-client-sleep 2>/dev/null && ! bash $NC --sleep resume 2>/dev/null"

if [ "$fail" != 0 ]; then
    echo "FAIL network-client handoff (files in $out)"
    exit 1
elif [ "$skipped" != 0 ]; then
    echo "SKIP network-client handoff: $skipped check(s) cannot run here, their SKIP lines say why (files in $out)"
    exit 77
fi
echo "PASS network-client: no interface left on the host, by the kernel's rules"
