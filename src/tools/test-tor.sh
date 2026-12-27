#!/bin/bash
# test-tor.sh [MIHOMO [DIR]]: full-system Tor's firewall (tor-enforce), its
# service (tor-client) and mihomo beside it (clash-client), in network, mount
# and PID namespaces of the test's own with a private /run (as any user: a
# user namespace too, the subordinate ids of /etc/subuid and /etc/subgid
# giving it nobody, a tor user and the others), in a throwaway namespace (a
# dummy interface its default route and local network, not locachy-net).
# The network policy (locachy_network.py, reconcile and lan) keeps its rc.conf and state in DIR, never
# /etc/locachy or /var/lib/locachy: "load FRONT" is rc.conf saying so, then
# a reconcile. Offline: nothing it sends reaches anything; what leaves is
# counted on the dummy interface (a table of its own, after the firewall),
# and what Tor's ports would get is taken by listeners of the test where tor
# is not running. Part 3 needs the tor program (skipped without it), 3b a
# delegated cgroup (as root), 4 MIHOMO and /dev/net/tun.
#   1. the rules load for each front and go with the layer; the service loads
#      them first, keeps them while Tor is on, removes them when it is off
#   2. a program (nobody, root) connecting to 192.0.2.1 (TEST-NET-1) comes to
#      the TransPort with that address; the local network is reached; other
#      UDP and ICMP are refused; DNS, anywhere, comes to the DNSPort (TCP is
#      refused); IPv6 goes nowhere but loopback; a socket bound to the
#      interface leaves nothing; the tor user goes out (bridges) or only to
#      mihomo (via mihomo), whose marked connections go out, and whose ports
#      nobody else reaches; Tor's SocksPort (127.0.0.1:9050) is reached as it
#      is, the same port elsewhere goes to the TransPort, a port Tor does not
#      have is refused
#   3. tor itself (lyrebird for a bridge, when installed): TransPort,
#      DNSPort and SocksPort taken, the SocksPort in the namespace only (the
#      host does not reach it), no control port, tor's own connections out;
#      killed, the kill switch: a new connection, the SocksPort's too, is
#      refused, nothing leaves, the status says so
#   4. with MIHOMO (and /dev/net/tun): its configuration for each Tor
#      arrangement (mihomo -t takes them); with bridges, its TUN leaves the
#      tor user alone and its own connections come to the TransPort; as
#      Tor's front, Tor's port sends Tor through a proxy, out, and the rest
#      is Tor's
set -u
mihomo=${1:-}
src=$(cd "$(dirname "$0")/.." && pwd)
out=${2:-/var/tmp/locachy-tor-test}
ns=locachy-tor-test
if [ "${LOCACHY_TOR_TEST:-}" != inner ]; then
    mkdir -p "$out"
    out=$(cd "$out" && pwd)
    user=()
    if [ "$(id -u)" != 0 ]; then
        sub() { awk -F: -v n="$(id -un)" -v u="$(id -u)" '($1 == n || $1 == u) && $3 >= 65535 { print $2; exit }' "$1" 2>/dev/null; }
        subuid=$(sub /etc/subuid) subgid=$(sub /etc/subgid)
        [ -n "$subuid" ] && [ -n "$subgid" ] ||
            { echo "SKIP tor: no block of 65535 subordinate ids for $(id -un) (/etc/subuid, /etc/subgid)"; exit 77; }
        user=(--map-users="1:$subuid:65535" --map-groups="1:$subgid:65535" --map-root-user)
    fi
    LOCACHY_TOR_TEST=inner exec timeout 900 unshare "${user[@]}" --net --mount --pid --fork --mount-proc \
        bash "$0" "$mihomo" "$out"
fi
fail=0
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; fail=1; fi; }
skip() { echo "SKIP $1"; }
find "$out" -mindepth 1 -delete
mkdir -p "$out/state" "$out/run" "$out/data" "$out/clash" "$out/network"
chmod 755 "$out"
mount -t tmpfs tmpfs /run
ip link set lo up # unshare --net starts lo DOWN; host loopback checks need ECONNREFUSED, not ENETUNREACH
mkdir -p /run/netns /run/tor-test
# DIR where nobody and the tor user reach it (its parents may be private).
mount --bind "$out" /run/tor-test
out=/run/tor-test
# rc.conf as the scripts read it (locachy-config rc get): /etc/locachy/rc.conf
# is DIR/rc.conf (test-network-root.sh), before the binds under /etc below.
. "$src/tools/test-network-root.sh"
network_root "$src" "$out" "$out/rc.conf" || { echo "FAIL the test's rc.conf root (overlays, locachy-config)"; exit 1; }
# A tor user where tor is not installed (tor-enforce looks it up by name).
if ! getent passwd tor >/dev/null; then
    cp /etc/passwd "$out/passwd"
    cp /etc/group "$out/group"
    echo 'tor:x:4343:4343:Tor (test):/:/usr/bin/nologin' >>"$out/passwd"
    echo 'tor:x:4343:' >>"$out/group"
    mount --bind "$out/passwd" /etc/passwd
    mount --bind "$out/group" /etc/group
fi
# tor itself only in part 3; elsewhere tor-client needs a program there.
tor_bin=/usr/bin/tor
if [ ! -x "$tor_bin" ]; then
    tor_bin=$out/no-tor
    printf '#!/bin/sh\nexit 1\n' >"$tor_bin"
    chmod 755 "$tor_bin"
fi
export LOCACHY_TOR_NETNS=$ns LOCACHY_TOR_STATE=$out/state LOCACHY_TOR_RUN=$out/run LOCACHY_TOR_DATA=$out/data \
    LOCACHY_TOR_ENFORCE=$src/link/tor-enforce LOCACHY_TOR=$tor_bin \
    LOCACHY_NETWORK_RC=$out/rc.conf LOCACHY_NETWORK_STATE=$out/network LOCACHY_NETWORK_NETNS=$ns
unset LOCACHY_NETWORK_HELPER LOCACHY_CLASH_CLIENT
enforce() { bash "$src/link/tor-enforce" "$@"; }
# The network policy (locachy_network.py): reconcile enforces what rc.conf
# says; lan refreshes Tor's local networks (tor-client's light refresh).
policy() { python3 "$src/link/locachy_network.py" "$@"; }
# Tor on through FRONT in rc.conf (Clash on too, for mihomo; none: no front),
# then the policy reconciled.
load() {
    case $1 in
    mihomo) rc 'service_tor="tor-client"' 'tor_front="mihomo"' 'service_clash="clash-client"' 'clash_mode="proxy"' ;;
    bridges) rc 'service_tor="tor-client"' 'tor_front="bridges"' ;;
    *) rc 'service_tor="tor-client"' ;;
    esac
    policy reconcile
}
off() { rc; policy reconcile; } # Tor off in rc.conf, reconciled
tc() { bash "$src/link/tor-client" "$@"; }
in_ns() { ip netns exec "$ns" "$@"; }
as() { local who=$1; shift; in_ns setpriv --reuid="$who" --regid="$(id -g "$who")" --clear-groups "$@"; }
tor_uid=$(id -u tor 2>/dev/null) || { echo "FAIL the tor user (install tor)"; exit 1; }

# The test's programs: clients and the listeners in Tor's place.
cat >"$out/net.py" <<'EOF'
import socket, struct, sys
cmd = sys.argv[1]
def done(text):
    print(text, flush=True)
    sys.exit(0)
if cmd in ("tcp", "tcp6"):
    host, port = sys.argv[2], int(sys.argv[3])
    s = socket.socket(socket.AF_INET6 if cmd == "tcp6" else socket.AF_INET)
    s.settimeout(float(sys.argv[5]) if len(sys.argv) > 5 else 2)
    if len(sys.argv) > 4 and sys.argv[4] not in ("", "-"):
        opt, value = sys.argv[4].split("=")
        if opt == "dev":
            s.setsockopt(socket.SOL_SOCKET, socket.SO_BINDTODEVICE, value.encode())
        elif opt == "src":
            s.bind((value, 0))
        else:
            s.setsockopt(socket.SOL_SOCKET, socket.SO_MARK, int(value))
    try:
        s.connect((host, port))
        done("connected")
    except ConnectionRefusedError:
        done("refused")
    except socket.timeout:
        done("timeout")
    except OSError as e:
        done("error " + e.strerror)
elif cmd in ("udp", "dns", "udp6"):
    host, port = sys.argv[2], int(sys.argv[3])
    s = socket.socket(socket.AF_INET6 if cmd == "udp6" else socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(1.5)
    query = struct.pack(">HHHHHH", 0x4c4f, 0x0100, 1, 0, 0, 0) + b"\x07example\x03com\x00\x00\x01\x00\x01"
    try:
        s.sendto(query if cmd == "dns" else b"hello", (host, port))
        data, peer = s.recvfrom(512)
        done("reply" if data[:2] == query[:2] or cmd != "dns" else "other")
    except socket.timeout:
        done("timeout")
    except OSError as e:
        done("error " + e.strerror)
elif cmd == "socks":
    port, host, dport = int(sys.argv[2]), sys.argv[3], int(sys.argv[4])
    s = socket.create_connection(("127.0.0.1", port), timeout=3)
    s.sendall(b"\x05\x01\x00")
    if s.recv(2) != b"\x05\x00":
        done("no socks")
    s.sendall(b"\x05\x01\x00\x01" + socket.inet_aton(host) + struct.pack(">H", dport))
    try:
        done("socks reply %d" % s.recv(10)[1])
    except socket.timeout:
        done("socks pending")
elif cmd == "listen-tcp":
    host, port, log = sys.argv[2], int(sys.argv[3]), sys.argv[4]
    s = socket.socket(socket.AF_INET6 if ":" in host else socket.AF_INET)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((host, port))
    s.listen(16)
    open(log + ".ready", "w").close()
    while True:
        c, peer = s.accept()
        where = "-"
        try:
            raw = c.getsockopt(socket.SOL_IP, 80, 16)  # SO_ORIGINAL_DST
            where = "%s:%d" % (socket.inet_ntoa(raw[4:8]), struct.unpack(">H", raw[2:4])[0])
        except OSError:
            pass
        with open(log, "a") as f:
            f.write(where + "\n")
        c.close()
elif cmd == "listen-dns":
    port, log = int(sys.argv[2]), sys.argv[3]
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", port))
    open(log + ".ready", "w").close()
    while True:
        data, peer = s.recvfrom(512)
        with open(log, "a") as f:
            f.write("query\n")
        s.sendto(data[:2] + b"\x81\x80" + data[4:6] + b"\x00\x00\x00\x00\x00\x00" + data[12:], peer)
EOF
net() { python3 -I "$out/net.py" "$@"; }
# A listener in the namespace as USER (tor, in place of Tor's ports; root,
# of mihomo's), until stop_listeners: what it takes in $out/heard/NAME. Not
# through in_ns: $! must be python (ip netns exec and setpriv become it).
listen() { # NAME USER ARGS...
    local name=$1 who=$2
    shift 2
    mkdir -p "$out/heard"
    chmod 777 "$out/heard"
    ip netns exec "$ns" setpriv --reuid="$who" --regid="$(id -g "$who")" --clear-groups \
        python3 -I "$out/net.py" "$@" "$out/heard/$name" &
    listeners+=($!)
    for _ in $(seq 50); do [ -e "$out/heard/$name.ready" ] && return; sleep 0.1; done
}
listeners=()
stop_listeners() { kill "${listeners[@]}" 2>/dev/null; wait "${listeners[@]}" 2>/dev/null; listeners=(); rm -rf "$out/heard"; }

# The namespace: dummy0 its local network 10.99.0.0/24 and default route,
# 2001:db8::/64 for IPv6; what leaves it is counted after the firewall.
ip netns del "$ns" 2>/dev/null
ip netns add "$ns" || { echo "FAIL tor: cannot create the test network namespace"; exit 1; }
# ip netns exec normally remounts writable sysfs after entering; a standalone
# sysfs mount is not an equivalent probe. Keep any other setup error a FAIL.
if ! err=$(in_ns true 2>&1); then
    ip netns del "$ns"
    case $err in
        *'mount of /sys failed: Operation not permitted'*)
            echo "SKIP tor: ip netns exec cannot remount sysfs here ($err)"
            exit 77 ;;
        *) echo "FAIL tor: cannot enter the test network namespace ($err)"; exit 1 ;;
    esac
fi
ip -n "$ns" link set lo up
ip -n "$ns" link add dummy0 type dummy
# Suppress kernel-autonomous IPv6 Router Solicitations on the synthetic test interface
# so postrouting out-all counts only packets originated by tested processes.
in_ns sysctl -q net.ipv6.conf.dummy0.accept_ra=0 net.ipv6.conf.dummy0.router_solicitations=0
ip -n "$ns" addr add 10.99.0.2/24 dev dummy0
ip -n "$ns" addr add 2001:db8::2/64 dev dummy0 nodad
ip -n "$ns" link set dummy0 up
ip -n "$ns" route add default via 10.99.0.1
ip -n "$ns" -6 route add default via 2001:db8::1
in_ns nft -f - <<'EOF'
table inet probe {
    counter out-all {}
    counter out-doc1 {}
    counter out-doc10 {}
    counter out-lan {}
    counter out-v6 {}
    counter out-loop {}
    chain leaving {
        type filter hook postrouting priority 300; policy accept;
        oifname != "dummy0" return
        counter name out-all
        ip daddr 192.0.2.1 counter name out-doc1
        ip daddr 192.0.2.10 counter name out-doc10
        ip daddr 10.99.0.0/24 counter name out-lan
        ip daddr 127.0.0.0/8 counter name out-loop
        meta nfproto ipv6 counter name out-v6
    }
}
EOF
packets() { # TABLE COUNTER
    in_ns nft list counter inet "$1" "$2" 2>/dev/null | sed -n 's/.*packets \([0-9]*\).*/\1/p'
}
left() { packets probe "out-$1"; } # numbers: compared with -eq, -gt (an empty one fails)
rc() { printf '%s\n' "$@" >"$out/rc.conf"; }

# 1. The rules, with the layer.
for f in bridges mihomo none; do
    check "the rules for front $f load" "load $f && enforce loaded"
done
check "reconcile with Tor off in rc.conf: no rules" "rc && policy reconcile && ! enforce loaded"
check "tor-enforce no longer loads or removes the table itself (usage, exit 2)" \
    "! enforce load bridges 2>/dev/null && ! enforce remove 2>/dev/null && ! enforce loaded"
load bridges
off
check "removed: no rules" "! enforce loaded && ! in_ns nft list table inet locachy-tor >/dev/null 2>&1"
rc 'service_tor="tor-client"' 'tor_front="mihomo"'
bash "$src/link/tor-client" >"$out/service.log" 2>&1 &
svc=$!
for _ in $(seq 50); do grep -q waiting "$out/run/state" 2>/dev/null && break; sleep 0.1; done
check "the service loads them first, waiting for its front" "enforce loaded && grep -q 'waiting for Clash' $out/run/state"
check "its status: waiting, nothing goes out" "tc --status | grep -q 'waiting for Clash, its front: nothing goes out'"
kill -TERM $svc
wait $svc
check "ended while Tor is on: the rules stay" "enforce loaded"
rm -f "$out/run/state"
bash "$src/link/tor-client" >"$out/service.log" 2>&1 &
svc=$!
for _ in $(seq 50); do grep -q waiting "$out/run/state" 2>/dev/null && break; sleep 0.1; done
rc 'tor_front="mihomo"'
for _ in $(seq 60); do kill -0 $svc 2>/dev/null || break; sleep 0.1; done
check "Tor off: the service removes them and ends" "! kill -0 $svc 2>/dev/null && ! enforce loaded"
check "its status: off, direct" "tc --status | grep -q '^off: the network goes direct'"
wait $svc 2>/dev/null

# 2. What the rules do with each kind of traffic (front: bridges, then mihomo).
load bridges
listen trans tor listen-tcp 127.0.0.1 9040
listen dns tor listen-dns 5353
r0=$(packets locachy-tor redirected) d1=$(left doc1)
check "nobody to 192.0.2.1:80: to the TransPort, nothing out" \
    "[ \"\$(as nobody python3 -I $out/net.py tcp 192.0.2.1 80)\" = connected ] && grep -qx 192.0.2.1:80 $out/heard/trans && [ \$(left doc1) -eq $d1 ]"
check "root to 192.0.2.1:443: to the TransPort too" \
    "[ \"\$(in_ns python3 -I $out/net.py tcp 192.0.2.1 443)\" = connected ] && grep -qx 192.0.2.1:443 $out/heard/trans && [ \$(left doc1) -eq $d1 ]"
check "counted as redirected" "[ \$(packets locachy-tor redirected) -gt $r0 ]"
listen socks tor listen-tcp 127.0.0.1 9050
s0=$(packets locachy-tor socks)
check "nobody to Tor's SocksPort (127.0.0.1:9050): reached as it is, not redirected, counted" \
    "[ \"\$(as nobody python3 -I $out/net.py tcp 127.0.0.1 9050)\" = connected ] && [ -s $out/heard/socks ] && ! grep -q :9050 $out/heard/trans && [ \$(packets locachy-tor socks) -gt $s0 ]"
check "nobody to 192.0.2.1:9050 (the SocksPort's number elsewhere): to the TransPort, nothing out" \
    "[ \"\$(as nobody python3 -I $out/net.py tcp 192.0.2.1 9050)\" = connected ] && grep -qx 192.0.2.1:9050 $out/heard/trans && [ \$(grep -c . $out/heard/socks) = 1 ] && [ \$(left doc1) -eq $d1 ]"
check "nobody to a port Tor does not have (127.0.0.1:9051, no control port): refused, nothing out" \
    "[ \"\$(as nobody python3 -I $out/net.py tcp 127.0.0.1 9051)\" = refused ] && [ \$(left doc1) -eq $d1 ]"
in_ns ip addr add 198.51.100.7/32 dev lo
check "from an address of the machine not on the local network (as mihomo's TUN's): to the TransPort, answered" \
    "[ \"\$(as nobody python3 -I $out/net.py tcp 192.0.2.1 81 src=198.51.100.7)\" = connected ] && grep -qx 192.0.2.1:81 $out/heard/trans && [ \$(left doc1) -eq $d1 ]"
l0=$(left lan)
check "nobody to the local network (10.99.0.7:80): out, not to Tor" \
    "[ \"\$(as nobody python3 -I $out/net.py tcp 10.99.0.7 80 - 1)\" = timeout ] && [ \$(left lan) -gt $l0 ] && ! grep -q 10.99.0.7 $out/heard/trans"
ip -n "$ns" addr add 8.8.8.2/8 dev dummy0
policy lan
check "a rogue public link subnet (8.0.0.0/8) is excluded from @lan and goes to Tor" \
    "[ \"\$(as nobody python3 -I $out/net.py tcp 8.8.8.8 80)\" = connected ] && grep -qx 8.8.8.8:80 $out/heard/trans"
ip -n "$ns" addr del 8.8.8.2/8 dev dummy0
policy lan
ip -n "$ns" addr add 100.64.0.2/24 dev dummy0
policy lan
check "CGNAT subnet (100.64.0.0/24) is excluded from @lan and goes to Tor" \
    "[ \"\$(as nobody python3 -I $out/net.py tcp 100.64.0.7 80)\" = connected ] && grep -qx 100.64.0.7:80 $out/heard/trans"
ip -n "$ns" addr del 100.64.0.2/24 dev dummy0
policy lan
dr0=$(packets locachy-tor dropped)
check "nobody, UDP to 192.0.2.1:9999: refused, nothing out" \
    "as nobody python3 -I $out/net.py udp 192.0.2.1 9999 | grep -q -e error -e timeout && [ \$(left doc1) -eq $d1 ]"
check "root, ICMP to 192.0.2.1 (ping): refused, nothing out" \
    "! in_ns ping -c 1 -W 1 192.0.2.1 >/dev/null 2>&1 && [ \$(left doc1) -eq $d1 ] && [ \$(packets locachy-tor dropped) -gt $dr0 ]"
a0=$(left all)
check "nobody, DNS to 192.0.2.53: the DNSPort answers" \
    "[ \"\$(as nobody python3 -I $out/net.py dns 192.0.2.53 53)\" = reply ] && grep -q query $out/heard/dns"
check "nobody, DNS to the local network's resolver (10.99.0.1): the DNSPort too" \
    "[ \"\$(as nobody python3 -I $out/net.py dns 10.99.0.1 53)\" = reply ] && [ \$(grep -c query $out/heard/dns) = 2 ]"
check "nobody, DNS over TCP: refused at the DNSPort (UDP only), nothing out" \
    "[ \"\$(as nobody python3 -I $out/net.py tcp 192.0.2.53 53)\" = refused ] && [ \$(left all) -eq $a0 ]"
v0=$(left v6) i0=$(packets locachy-tor ipv6)
check "IPv6, nobody and root to [2001:db8::99]: refused, nothing out" \
    "as nobody python3 -I $out/net.py tcp6 2001:db8::99 80 | grep -q -e refused -e error && in_ns python3 -I $out/net.py udp6 2001:db8::99 53 | grep -q -e timeout -e error && [ \$(left v6) -eq $v0 ] && [ \$(packets locachy-tor ipv6) -gt $i0 ]"
listen loop6 root listen-tcp ::1 8080
check "IPv6 loopback (::1) stays usable" "[ \"\$(as nobody python3 -I $out/net.py tcp6 ::1 8080)\" = connected ]"
check "a socket bound to dummy0 (redirected, it would leave as 127.0.0.1): nothing out" \
    "[ \"\$(in_ns python3 -I $out/net.py tcp 192.0.2.1 80 dev=dummy0 1)\" = timeout ] && [ \$(left loop) -eq 0 ] && [ \$(left doc1) -eq $d1 ] && [ \$(packets locachy-tor leaving) -gt 0 ]"
t0=$(packets locachy-tor tor)
check "the tor user, TCP to 192.0.2.1:443: out (bridges)" \
    "[ \"\$(as tor python3 -I $out/net.py tcp 192.0.2.1 443 - 1)\" = timeout ] && [ \$(left doc1) -gt $d1 ] && [ \$(packets locachy-tor tor) -gt $t0 ]"
l0=$(left lan)
check "the tor user, DNS to the local resolver: out (WebTunnel finds its host)" \
    "as tor python3 -I $out/net.py dns 10.99.0.1 53 | grep -q timeout && [ \$(left lan) -gt $l0 ]"
d1=$(left doc1)
check "the tor user, other UDP and IPv6: refused, nothing out" \
    "as tor python3 -I $out/net.py udp 192.0.2.1 9999 | grep -q -e error -e timeout && as tor python3 -I $out/net.py tcp6 2001:db8::99 443 | grep -q -e refused -e error && [ \$(left doc1) -eq $d1 ] && [ \$(left v6) -eq $v0 ]"

load mihomo
listen front root listen-tcp 127.0.0.1 7891
listen mixed root listen-tcp 127.0.0.1 7890
d1=$(left doc1)
check "via mihomo: the tor user to 192.0.2.1:443 is refused, nothing out" \
    "as tor python3 -I $out/net.py tcp 192.0.2.1 443 | grep -q -e refused -e error && [ \$(left doc1) -eq $d1 ]"
check "via mihomo: the tor user reaches mihomo's port for Tor (7891)" \
    "[ \"\$(as tor python3 -I $out/net.py tcp 127.0.0.1 7891)\" = connected ] && [ -s $out/heard/front ]"
check "via mihomo: nobody else reaches mihomo's ports (7890, 7891, 9090)" \
    "[ \"\$(as nobody python3 -I $out/net.py tcp 127.0.0.1 7891)\" = refused ] && [ \"\$(in_ns python3 -I $out/net.py tcp 127.0.0.1 7890)\" = refused ] && [ \"\$(as nobody python3 -I $out/net.py tcp 127.0.0.1 9090)\" = refused ] && [ ! -s $out/heard/mixed ]"
f0=$(packets locachy-tor front)
check "via mihomo: mihomo's marked connections (2023) go out" \
    "[ \"\$(in_ns python3 -I $out/net.py tcp 192.0.2.1 443 mark=2023 1)\" = timeout ] && [ \$(left doc1) -gt $d1 ] && [ \$(packets locachy-tor front) -gt $f0 ]"
d1=$(left doc1)
check "via mihomo: everyone else still to the TransPort" \
    "[ \"\$(as nobody python3 -I $out/net.py tcp 192.0.2.1 8443)\" = connected ] && grep -qx 192.0.2.1:8443 $out/heard/trans && [ \$(left doc1) -eq $d1 ]"
stop_listeners

# 3. tor itself, through a bridge (lyrebird) or, without lyrebird, through
# mihomo's port (nobody there); then killed.
if [ "$tor_bin" != /usr/bin/tor ]; then
    skip "tor itself: its ports, its own connections, the kill switch (tor is not installed)"
else
    if [ -x /usr/bin/lyrebird ]; then
        front=bridges
        echo 'obfs4 192.0.2.10:443 0123456789ABCDEF0123456789ABCDEF01234567 cert=AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA iat-mode=0' \
            >"$out/state/bridges"
        rc 'service_tor="tor-client"' 'tor_front="bridges"'
    else
        front=mihomo
        skip "tor's own connections through a bridge (lyrebird is not installed)"
        rc 'service_tor="tor-client"' 'tor_front="mihomo"' 'service_clash="clash-client"'
    fi
    check "its configuration: TransPort, DNSPort, SocksPort on loopback, no control port, the front" \
        "tc --torrc $front | grep -qx 'TransPort 127.0.0.1:9040 IsolateDestAddr IsolateDestPort' && tc --torrc $front | grep -qx 'SocksPort 127.0.0.1:9050 IsolateSOCKSAuth KeepAliveIsolateSOCKSAuth' && [ \$(tc --torrc $front | grep -c '^SocksPort') = 1 ] && ! tc --torrc $front | grep -qi '^ControlPort' && tc --torrc $front | grep -q -e '^Bridge obfs4 192.0.2.10:443' -e '^Socks5Proxy 127.0.0.1:7891'"
    d10=$(left doc10)
    bash "$src/link/tor-client" >"$out/service.log" 2>&1 &
    svc=$!
    for _ in $(seq 100); do
        pid=$(cat "$out/run/tor.pid" 2>/dev/null)
        # A well-formed query: Arch's tor dies of a malformed one (bugs.archlinux.org/task/65313).
        [ -n "$pid" ] && [ "$(in_ns python3 -I "$out/net.py" dns 127.0.0.1 5353)" != error ] && break
        sleep 0.2
    done
    sleep 2
    check "tor runs as the tor user" "[ -n \"\$pid\" ] && [ \"\$(stat -c %U /proc/\$pid)\" = tor ]"
    check "its status: through $front" "tc --status | grep -q -e '^starting, through' -e '^connecting through'"
    check "nobody to 192.0.2.1:80: tor's TransPort takes it" \
        "[ \"\$(as nobody python3 -I $out/net.py tcp 192.0.2.1 80)\" = connected ]"
    # Its TCP listeners, in the namespace and on the host (the test's own network
    # namespace): TransPort and SocksPort on the namespace's loopback, nothing else.
    in_ns ss -Hltnp >"$out/ss-ns.txt" 2>&1
    ss -Hltnp >"$out/ss-host.txt" 2>&1
    tor_listens=$(grep "pid=$pid," "$out/ss-ns.txt" | awk '{print $4}' | sort | paste -sd' ' -)
    check "tor's TCP ports in the namespace: the TransPort and the SocksPort, on loopback only ($tor_listens)" \
        "[ '$tor_listens' = '127.0.0.1:9040 127.0.0.1:9050' ]"
    check "the host does not reach the SocksPort: no tor socket there, 127.0.0.1:9050 refused" \
        "! grep -q \"pid=\$pid,\" $out/ss-host.txt && [ \"\$(python3 -I $out/net.py tcp 127.0.0.1 9050)\" = refused ]"
    check "nobody speaks SOCKS to tor's SocksPort: it answers" \
        "as nobody python3 -I $out/net.py socks 9050 192.0.2.1 443 | grep -q '^socks '"
    d1=$(left doc1)
    check "nobody to the SocksPort's number on the namespace's own address (10.99.0.2:9050) or to a port Tor does not have (127.0.0.1:9051): refused, nothing out" \
        "[ \"\$(as nobody python3 -I $out/net.py tcp 10.99.0.2 9050)\" = refused ] && [ \"\$(as nobody python3 -I $out/net.py tcp 127.0.0.1 9051)\" = refused ] && [ \$(left doc1) -eq $d1 ]"
    if [ $front = bridges ]; then
        for _ in $(seq 30); do [ "$(left doc10)" -gt "$d10" ] && break; sleep 0.5; done
        check "tor's own connections go out, to its bridge (192.0.2.10)" "[ \$(left doc10) -gt $d10 ]"
    fi
    kill -KILL "$pid"
    for _ in $(seq 60); do kill -0 $svc 2>/dev/null || break; sleep 0.1; done
    d1=$(left doc1)
    check "tor killed: the rules stay" "enforce loaded"
    check "the kill switch: nobody to 192.0.2.1:80 is refused, nothing out" \
        "[ \"\$(as nobody python3 -I $out/net.py tcp 192.0.2.1 80)\" = refused ] && [ \$(left doc1) -eq $d1 ]"
    check "the kill switch: the SocksPort (127.0.0.1:9050) refuses too, nothing out" \
        "[ \"\$(as nobody python3 -I $out/net.py tcp 127.0.0.1 9050)\" = refused ] && [ \$(left doc1) -eq $d1 ]"
    check "its status says so" "tc --status | grep -q 'kill switch holds the network, nothing goes out'"
    wait $svc 2>/dev/null
    off
    rm -f "$out/state/bridges"
fi
off # Tor off, its firewall removed (part 3 does it too, when it runs)

# 3b. A Tor-only container (tor="1"): refused when Tor or its firewall is off,
# and its own cgroup table permits only 127.0.0.1:9050 even if Tor goes off.
mkdir -p "$out/conf" "$out/cont" "$out/apprun" "$out/xdg"
ln -sf /bin/true "$out/app-init"
python3 -I -c 'import socket,sys; s=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM); s.bind(sys.argv[1]); s.listen(1); input()' \
    "$out/xdg/locachy-0" </dev/zero >/dev/null 2>&1 &
wsock=$!
for _ in $(seq 50); do [ -S "$out/xdg/locachy-0" ] && break; sleep 0.05; done
# The bundled-Tor capability is a preset key (own_tor="1", own_tor_port), as
# locachy-app reads it (own_tor_supported); tor-only lacks it.
printf 'package="tor-browser-bin"\ncommand="/usr/bin/env"\narguments="MOZ_APP_REMOTINGNAME=tor-browser TOR_PROVIDER=none TOR_SOCKS_HOST=127.0.0.1 TOR_SOCKS_PORT=9050 /usr/bin/tor-browser"\nnetwork="1"\ntor="1"\nown_tor="1"\nown_tor_port="9150"\n' >"$out/conf/tor-browser.conf"
printf 'package="firefox"\ncommand="/bin/true"\nnetwork="1"\n' >"$out/conf/plain-app.conf"
printf 'package="firefox"\ncommand="/bin/true"\nnetwork="1"\ntor="1"\n' >"$out/conf/tor-only.conf"
app_try() {
    XDG_RUNTIME_DIR=$out/xdg LOCACHY_CONT_CONF=$out/conf LOCACHY_CONT_BASE=$out/cont \
        LOCACHY_APP_RUNTIME=$out/apprun LOCACHY_APP_INIT=$out/app-init \
        LOCACHY_TOR_ENFORCE=$src/link/tor-enforce LOCACHY_RC_CONF=$out/rc.conf \
        bash "$src/link/locachy-app" "$@" 2>&1
}
rc 'tor_front="bridges"'
check "tor=\"1\": locachy-app refuses to start without --own-tor when service_tor is off" \
    "! app_try start tor-browser >/dev/null && app_try start tor-browser | grep -q 'pass --own-tor'"
check "--own-tor is refused on a container without tor=\"1\"" \
    "! app_try start --own-tor plain-app >/dev/null && app_try start --own-tor plain-app | grep -q 'does not use Tor'"
check "--own-tor is refused for a non-Tor-Browser tor=\"1\" container" \
    "! app_try start --own-tor tor-only >/dev/null && app_try start --own-tor tor-only | grep -q 'no supported bundled Tor'"
rc 'service_tor="tor-client"' 'tor_front="bridges"'
check "tor=\"1\": locachy-app refuses to start when Tor's firewall is not loaded" \
    "! app_try start tor-browser >/dev/null && app_try start tor-browser | grep -q 'firewall is not loaded'"
check "tor=\"1\": --own-tor is refused when full-system Tor is on (no Tor over Tor)" \
    "! app_try start --own-tor tor-browser >/dev/null && app_try start --own-tor tor-browser | grep -q 'do not pass --own-tor'"
kill "$wsock" 2>/dev/null; wait "$wsock" 2>/dev/null
check "tor-enforce app-load refuses malformed names or cgroup paths" \
    "! enforce app-load '../bad' '/app_bad' 2>/dev/null && ! enforce app-load 'tor-browser' '/other' 2>/dev/null"
cg_here=$(sed -n 's/^0:://p' /proc/self/cgroup)
if [ -n "$cg_here" ] && [ "$cg_here" != / ] || [ -w /sys/fs/cgroup/cgroup.procs ]; then
    cg_parent="/sys/fs/cgroup${cg_here%/}"
    if mkdir -p "$cg_parent/host_scope" "$cg_parent/app_tor-browser" 2>/dev/null &&
       (echo 0 >"$cg_parent/host_scope/cgroup.procs") 2>/dev/null; then
        echo 0 >"$cg_parent/host_scope/cgroup.procs"
        cg_target="${cg_here%/}/app_tor-browser"
        # A live generic tor-only instance must not skip explicit-flag checks
        # through the start/open/new running fast paths.
        if [ "$cg_parent" = /sys/fs/cgroup ] && mkdir -p "$cg_parent/app_tor-only"; then
            (echo 0 >"$cg_parent/app_tor-only/cgroup.procs"; exec sleep 30) &
            generic_pid=$!
            for _ in $(seq 50); do grep -q 'populated 1' "$cg_parent/app_tor-only/cgroup.events" && break; sleep 0.05; done
            check "running generic tor=\"1\": start --own-tor stays rejected" \
                "! app_try start --own-tor tor-only >/dev/null && app_try start --own-tor tor-only | grep -q 'no supported bundled Tor'"
            check "running generic tor=\"1\": open --own-tor stays rejected" \
                "! app_try open --own-tor tor-only https://example.org/ >/dev/null && app_try open --own-tor tor-only https://example.org/ | grep -q 'no supported bundled Tor'"
            check "running generic tor=\"1\": new --own-tor stays rejected" \
                "! app_try new --own-tor tor-only >/dev/null && app_try new --own-tor tor-only | grep -q 'no supported bundled Tor'"
            kill "$generic_pid" 2>/dev/null; wait "$generic_pid" 2>/dev/null
            rmdir "$cg_parent/app_tor-only" 2>/dev/null || true
        fi
        load bridges
        listen socks tor listen-tcp 127.0.0.1 9050
        listen trans tor listen-tcp 127.0.0.1 9040
        listen dns tor listen-dns 5353
        listen loop6 root listen-tcp ::1 8080
        check "tor=\"1\": app-load installs the container's cgroup firewall" \
            "enforce app-load tor-browser '$cg_target'"
        in_app() {
            (echo 0 >"$cg_parent/app_tor-browser/cgroup.procs" && as nobody "$@")
        }
        a0=$(left all)
        check "tor=\"1\" (Tor on): reaches 127.0.0.1:9050, while direct TCP, LAN, TransPort, DNS/UDP and IPv6 are all refused" \
            "[ \"\$(in_app python3 -I $out/net.py tcp 127.0.0.1 9050)\" = connected ] && [ -s $out/heard/socks ] && [ \"\$(in_app python3 -I $out/net.py tcp 192.0.2.1 80)\" = refused ] && [ ! -s $out/heard/trans ] && [ \"\$(in_app python3 -I $out/net.py tcp 10.99.0.7 80)\" = refused ] && [ \"\$(in_app python3 -I $out/net.py tcp 127.0.0.1 9040)\" = refused ] && in_app python3 -I $out/net.py dns 192.0.2.53 53 | grep -q '^error ' && [ ! -s $out/heard/dns ] && in_app python3 -I $out/net.py udp 192.0.2.1 443 | grep -q '^error ' && [ \"\$(in_app python3 -I $out/net.py tcp6 ::1 8080)\" = refused ] && [ \"\$(in_app python3 -I $out/net.py tcp6 2001:db8::99 443)\" = refused ] && [ \$(left all) -eq $a0 ]"
        check "tor=\"1\" (Tor on): another process outside app_tor-browser still reaches the TransPort" \
            "[ \"\$(as nobody python3 -I $out/net.py tcp 192.0.2.1 80)\" = connected ] && grep -qx 192.0.2.1:80 $out/heard/trans"
        # Now switch full-system Tor off (remove locachy-tor and stop the SocksPort):
        # the running Tor-only container's table stays and still blocks all non-Tor traffic.
        rc 'tor_front="bridges"'
        policy reconcile
        stop_listeners
        a0=$(left all)
        check "tor=\"1\" (Tor switched off mid-run): 9050, direct TCP, LAN, UDP and IPv6 all fail closed; zero packets leave" \
            "! enforce loaded && [ \"\$(in_app python3 -I $out/net.py tcp 127.0.0.1 9050)\" = refused ] && [ \"\$(in_app python3 -I $out/net.py tcp 192.0.2.1 80)\" = refused ] && [ \"\$(in_app python3 -I $out/net.py tcp 10.99.0.7 80)\" = refused ] && in_app python3 -I $out/net.py udp 192.0.2.1 443 | grep -q '^error ' && in_app python3 -I $out/net.py dns 10.99.0.1 53 | grep -q '^error ' && [ \"\$(in_app python3 -I $out/net.py tcp6 2001:db8::99 443)\" = refused ] && [ \$(left all) -eq $a0 ]"
        check "tor=\"1\": app-remove takes the container's table away once stopped" \
            "enforce app-remove tor-browser && ! in_ns nft list tables | grep -q locachy_tor_app_"
    else
        skip "tor=\"1\" cgroup firewall packet checks (no delegated cgroup)"
    fi
else
    skip "tor=\"1\" cgroup firewall packet checks (no delegated cgroup)"
fi

# 4. mihomo beside Tor.
tun=0
if [ -n "$mihomo" ] && [ -c /dev/net/tun ]; then
    tun=1
fi
if [ -z "$mihomo" ]; then
    skip "mihomo beside Tor (no MIHOMO given)"
else
    cat >"$out/clash.yaml" <<'EOF'
mode: rule
proxies:
  - { name: node-a, type: socks5, server: 192.0.2.10, port: 1080 }
proxy-groups:
  - name: Choose
    type: select
    proxies: [node-a, DIRECT]
rules:
- MATCH,Choose
EOF
    echo "file://$out/clash.yaml" >"$out/clash/subscription"
    cc() { LOCACHY_CLASH_STATE=$out/clash LOCACHY_CLASH_NETNS=$ns LOCACHY_MIHOMO=$mihomo bash "$src/link/clash-client" "$@"; }
    for t in none mihomo bridges; do
        for m in tun proxy; do
            cc --config "$out/clash.yaml" $m secret $t >"$out/c-$t-$m.yaml"
            check "mihomo -t takes the $m configuration with Tor $t" \
                "timeout 120 $mihomo -t -d $out/clash -f $out/c-$t-$m.yaml >$out/t.log 2>&1 || { tail -3 $out/t.log; false; }"
        done
    done
    check "Tor off: as before (no mark, no port for Tor)" \
        "! grep -q -e routing-mark -e exclude-uid -e listeners -e LOCachy-Tor-front $out/c-none-tun.yaml && grep -q 'auto-detect-interface: true' $out/c-none-tun.yaml"
    check "front: the port for Tor through a group of all proxies, never DIRECT, first; its mark; no tun or mixed-port" \
        "grep -q 'port: 7891.*proxy: LOCachy-Tor-front' $out/c-mihomo-tun.yaml && grep -A1 '^proxy-groups:' $out/c-mihomo-tun.yaml | grep -q 'LOCachy-Tor-front' && grep -qx 'routing-mark: 2023' $out/c-mihomo-tun.yaml && ! grep -q '^tun:' $out/c-mihomo-tun.yaml && ! grep -q '^mixed-port:' $out/c-mihomo-tun.yaml"
    check "bridges: its own mark, no interface of its own; the tor user out of its TUN" \
        "grep -qx 'routing-mark: 2024' $out/c-bridges-tun.yaml && grep -q 'auto-detect-interface: false' $out/c-bridges-tun.yaml && grep -qx '  exclude-uid: \[$tor_uid\]' $out/c-bridges-tun.yaml"
    if [ $tun = 0 ]; then
        skip "mihomo's TUN beside Tor (no /dev/net/tun)"
    else
        clash() { # the service, in the background (exec: $! is clash-client itself)
            LOCACHY_CLASH_ALLOW_FILE=1 LOCACHY_CLASH_STATE=$out/clash LOCACHY_CLASH_NETNS=$ns LOCACHY_MIHOMO=$mihomo \
                exec bash "$src/link/clash-client"
        }
        up() { ip -n "$ns" link show mihomo >/dev/null 2>&1; }
        controller() { in_ns curl -s --max-time 2 --unix-socket "$out/clash/controller.sock" -H "Authorization: Bearer $(cat "$out/clash/secret")" "http://localhost/$1"; }
        listen trans tor listen-tcp 127.0.0.1 9040
        listen dns tor listen-dns 5353
        rc 'service_tor="tor-client"' 'tor_front="bridges"' 'service_clash="clash-client"' 'clash_mode="tun"'
        policy reconcile
        clash >"$out/clash.log" 2>&1 &
        svc=$!
        for _ in $(seq 120); do controller version | grep -q version && break; sleep 0.5; done
        check "front: mihomo does not create a TUN interface" "! up"
        check "bridges: mihomo's TUN up" "up"
        check "bridges: its TUN leaves the tor user's connections to the main routes" \
            "ip -n $ns rule show | grep -q 'uidrange $tor_uid-$tor_uid goto'"
        check "bridges: its marked connections take the main routes (rule 8999)" \
            "ip -n $ns rule show | grep -q '^8999:.*fwmark 0x7e8 lookup main'"
        d1=$(left doc1) d10=$(left doc10)
        check "bridges: the tor user to 192.0.2.1:443 goes out, not into mihomo" \
            "[ \"\$(as tor python3 -I $out/net.py tcp 192.0.2.1 443 - 1)\" = timeout ] && [ \$(left doc1) -gt $d1 ] && ! grep -q '192.0.2.1:443' $out/clash.log"
        d1=$(left doc1)
        as nobody python3 -I "$out/net.py" tcp 192.0.2.1 80 - 3 >/dev/null
        for _ in $(seq 20); do grep -q 192.0.2.10:1080 "$out/heard/trans" 2>/dev/null && break; sleep 0.2; done
        check "bridges: nobody to 192.0.2.1:80 goes into mihomo, whose connection to its proxy comes to the TransPort" \
            "grep -qx 192.0.2.10:1080 $out/heard/trans && [ \$(left doc1) -eq $d1 ] && [ \$(left doc10) -eq $d10 ]"
        rc 'service_tor="tor-client"' 'tor_front="mihomo"' 'service_clash="clash-client"' 'clash_mode="tun"'
        policy reconcile
        for _ in $(seq 100); do kill -0 $svc 2>/dev/null || break; sleep 0.1; done
        check "Tor's arrangement changed: clash-client ends (process 1 starts it again)" \
            "! kill -0 $svc 2>/dev/null && grep -q \"Tor's arrangement changed\" $out/clash.log && ! ip -n $ns rule show | grep -q '^8999:'"
        wait $svc 2>/dev/null
        clash >"$out/clash.log" 2>&1 &
        svc=$!
        for _ in $(seq 120); do controller version | grep -q version && break; sleep 0.5; done
        check "front: mihomo does not create a TUN interface" "! up"
        : >"$out/heard/trans"
        d10=$(left doc10) f0=$(packets locachy-tor front)
        check "front: Tor (the tor user) through mihomo's port: out to its proxy, marked" \
            "as tor python3 -I $out/net.py socks 7891 192.0.2.1 443 >/dev/null; for _ in \$(seq 20); do [ \$(left doc10) -gt $d10 ] && break; sleep 0.2; done; [ \$(left doc10) -gt $d10 ] && [ \$(packets locachy-tor front) -gt $f0 ]"
        check "front: nobody reaches mihomo's ports" \
            "[ \"\$(as nobody python3 -I $out/net.py tcp 127.0.0.1 7890)\" = refused ] && [ \"\$(as nobody python3 -I $out/net.py tcp 127.0.0.1 7891)\" = refused ]"
        d1=$(left doc1)
        check "front: nobody to 192.0.2.1:80 comes to the TransPort, not into mihomo" \
            "[ \"\$(as nobody python3 -I $out/net.py tcp 192.0.2.1 80)\" = connected ] && grep -qx 192.0.2.1:80 $out/heard/trans && [ \$(left doc1) -eq $d1 ]"
        kill -TERM $svc
        wait $svc 2>/dev/null
        check "clash-client ended: its TUN and rules gone" "! up && ! ip -n $ns rule show | grep -q -e '^9[0-9][0-9][0-9]:' -e '^8999:'"
        stop_listeners
    fi
fi

off
ip netns del "$ns"
[ $fail = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; tail -5 "$out/service.log"; }
exit $fail
