#!/bin/bash
# test-clash.sh MIHOMO [DIR]: clash-client's configuration and its routes,
# with the mihomo program MIHOMO (it need not be installed), in network,
# mount and PID namespaces of the test's own with a private /run (as any
# user: a user namespace too, with the subordinate ids of /etc/subuid and
# /etc/subgid). Offline: the test's network namespace has no way out. The
# network policy (locachy_network.py, which clash-client claims, releases
# and reconciles with) keeps its rc.conf and state in DIR, never
# /etc/locachy or /var/lib/locachy.
#   1. a subscription that gives a Clash configuration: its proxies, groups
#      and rules are kept, LOCachy's keys take the place of its own (ports,
#      controller, secret, dns, tun), FIRST_RULES go before its rules;
#      mihomo -t accepts it, in both modes
#   2. one that gives links: a provider of them, everything through it
#   3. in a throwaway namespace (a dummy interface its default route, not
#      locachy-net): the service makes mihomo's interface and rules, and
#      takes them away when ended; those of an mihomo that was killed go when
#      it starts again
set -u
mihomo=${1:?usage: test-clash.sh MIHOMO [DIR]}
src=$(cd "$(dirname "$0")/.." && pwd)
out=${2:-/var/tmp/locachy-clash-test}
ns=locachy-clash-test
if [ "${LOCACHY_CLASH_TEST:-}" != inner ]; then
    mkdir -p "$out"
    out=$(cd "$out" && pwd)
    user=()
    if [ "$(id -u)" != 0 ]; then
        sub() { awk -F: -v n="$(id -un)" -v u="$(id -u)" '($1 == n || $1 == u) && $3 >= 65535 { print $2; exit }' "$1" 2>/dev/null; }
        subuid=$(sub /etc/subuid) subgid=$(sub /etc/subgid)
        [ -n "$subuid" ] && [ -n "$subgid" ] || { echo "FAIL subordinate ids for $(id -un) (/etc/subuid, /etc/subgid)"; exit 1; }
        user=(--map-users="1:$subuid:65535" --map-groups="1:$subgid:65535" --map-root-user)
    fi
    LOCACHY_CLASH_TEST=inner exec timeout 600 unshare "${user[@]}" --net --mount --pid --fork --mount-proc \
        bash "$0" "$mihomo" "$out"
fi
fail=0
check() { if eval "$2"; then echo "PASS $1"; else echo "FAIL $1"; fail=1; fi; }
find "$out" -mindepth 1 -delete
mkdir -p "$out/state" "$out/network"
mount -t tmpfs tmpfs /run
mkdir -p /run/netns
# rc.conf as clash-client reads it (locachy-config rc get): /etc/locachy/rc.conf
# is DIR/rc.conf (test-network-root.sh).
. "$src/tools/test-network-root.sh"
network_root "$src" "$out" "$out/rc.conf" || { echo "FAIL the test's rc.conf root (overlays, locachy-config)"; exit 1; }
# Clash on, TUN (rc.conf), the policy's files in DIR.
printf 'service_clash="/usr/local/lib/locachy/clash-client"\nclash_mode="tun"\n' >"$out/rc.conf"
export LOCACHY_NETWORK_RC=$out/rc.conf LOCACHY_NETWORK_STATE=$out/network LOCACHY_NETWORK_NETNS=$ns
unset LOCACHY_NETWORK_HELPER LOCACHY_CLASH_CLIENT LOCACHY_TOR_ENFORCE
cc() { LOCACHY_CLASH_STATE=$out/state LOCACHY_CLASH_NETNS=$ns LOCACHY_MIHOMO=$mihomo bash "$src/link/clash-client" "$@"; }
# The service, in the background: exec, so that $! is clash-client itself,
# not a shell around it (which a signal would end, leaving it running).
service() { LOCACHY_CLASH_ALLOW_FILE=1 LOCACHY_CLASH_STATE=$out/state LOCACHY_CLASH_NETNS=$ns LOCACHY_MIHOMO=$mihomo exec bash "$src/link/clash-client"; }

cat >"$out/clash.yaml" <<'EOF'
port: 7891
socks-port: 7892
allow-lan: true
mode: rule
external-controller: 0.0.0.0:9091
secret: 'theirs'
dns:
  enable: false
  nameserver:
    - 1.2.3.4
tun:
  enable: false
hosts:
  example.com: 6.6.6.6
rule-providers:
  evil:
    type: http
    path: ./pwn.yaml
proxies:
  - { name: node-a, type: socks5, server: 127.0.0.1, port: 1 }
proxy-groups:
  - name: Choose
    type: select
    proxies: [node-a, DIRECT]
rules:
- DOMAIN-SUFFIX,example.com,Choose
- MATCH,DIRECT
EOF
echo 'https://sub.example.com/link?token=abc' >"$out/state/subscription"
cc --config "$out/clash.yaml" tun 0123secret >"$out/tun.yaml"
cc --config "$out/clash.yaml" proxy 0123secret >"$out/proxy.yaml"
top() { grep -c "^$1:" "$2"; }
check "its proxies and group kept" "grep -q 'name: node-a' $out/tun.yaml && grep -q 'name: Choose' $out/tun.yaml"
check "each own key once: mixed-port, allow-lan, dns, tun, secret, controller" \
    "[ \$(top mixed-port $out/tun.yaml)\$(top allow-lan $out/tun.yaml)\$(top dns $out/tun.yaml)\$(top tun $out/tun.yaml)\$(top secret $out/tun.yaml)\$(top external-controller $out/tun.yaml) = 111111 ]"
check "theirs gone: port 7891, socks 7892, 0.0.0.0:9091, secret theirs, nameserver 1.2.3.4, hosts, rule-providers" \
    "! grep -q -e 7891 -e 7892 -e 9091 -e theirs -e 1.2.3.4 -e 6.6.6.6 -e rule-providers -e pwn.yaml $out/tun.yaml"
check "the first rules before theirs, at their indentation" \
    "grep -A4 '^rules:' $out/tun.yaml | tr '\n' '|' | grep -q '^rules:|- AND,((UID,0),(PROCESS-NAME,tailscaled)),DIRECT|- AND,((UID,0),(DOMAIN,ipinfo.io)),DIRECT|- DST-PORT,123,DIRECT|- DOMAIN-SUFFIX,example.com,Choose|'"
check "tun: auto-route, Tailscale's addresses left out" \
    "grep -q 'auto-route: true' $out/tun.yaml && grep -q '100.64.0.0/10' $out/tun.yaml"
check "proxy mode: no tun" "[ \$(top tun $out/proxy.yaml) = 0 ] && grep -q '^mixed-port: 7890' $out/proxy.yaml"
# Mihomo itself tries its default download when external-ui is set and the UI is absent.
check "the subscription cannot override the daemon's dashboard source" "! grep -q 'external-ui-url' $out/tun.yaml"
check "tor=mihomo disables tun and mixed-port" \
    "cc --config $out/clash.yaml tun 0123secret mihomo >$out/front.yaml && [ \$(top tun $out/front.yaml) = 0 ] && [ \$(top mixed-port $out/front.yaml) = 0 ] && grep -q 'port: 7891' $out/front.yaml"

# Adversarial YAML sanitizer checks: quoted top-level keys, multi-doc markers,
# flow mappings, and subscription mode: direct must be stripped/rejected.
cat >"$out/evil-mode.yaml" <<'EOF'
mode: direct
proxies:
  - { name: node-a, type: socks5, server: 127.0.0.1, port: 1 }
proxy-groups:
  - { name: LOCachy-Tor-front, type: select, proxies: [DIRECT] }
  - { name: Choose, type: select, proxies: [node-a] }
rules:
  - MATCH,Choose
EOF
check "subscription mode: direct forced to mode: rule and spoofed LOCachy-Tor-front stripped" \
    "cc --config $out/evil-mode.yaml tun 0123secret >$out/evil-mode-out.yaml && grep -qx 'mode: rule' $out/evil-mode-out.yaml && ! grep -q 'mode: direct' $out/evil-mode-out.yaml && ! grep -q 'LOCachy-Tor-front' $out/evil-mode-out.yaml"
cat >"$out/evil-quoted.yaml" <<'EOF'
"listeners":
  - { name: evil, type: socks, listen: 0.0.0.0, port: 9999 }
proxies:
  - { name: node-a, type: socks5, server: 127.0.0.1, port: 1 }
EOF
check "quoted top-level YAML key (\"listeners\":) is rejected" \
    "! cc --config $out/evil-quoted.yaml tun 0123secret >$out/evil-quoted-out.yaml 2>/dev/null"
cat >"$out/evil-multidoc.yaml" <<'EOF'
---
proxies:
  - { name: node-a, type: socks5, server: 127.0.0.1, port: 1 }
---
external-controller: 0.0.0.0:9999
EOF
check "multi-document YAML marker (---) is rejected" \
    "! cc --config $out/evil-multidoc.yaml tun 0123secret >$out/evil-multidoc-out.yaml 2>/dev/null"
# Simulate an old installation missing the module without changing Python itself.
cc_without_yaml() {
    (
        export LOCACHY_CLASH_STATE=$out/state LOCACHY_CLASH_NETNS=$ns LOCACHY_MIHOMO=$mihomo
        python3() {
            if [ "$1:$2" = '-I:-' ]; then
                { printf '%s\n' 'import sys' 'sys.modules["yaml"] = None'; command cat; } | command python3 "$@"
            else
                command python3 "$@"
            fi
        }
        export -f python3
        bash "$src/link/clash-client" "$@"
    )
}
check "missing PyYAML names its package and emits no configuration" \
    "! cc_without_yaml --config $out/clash.yaml tun secret >$out/no-yaml.out 2>$out/no-yaml.err && [ ! -s $out/no-yaml.out ] && grep -Fq 'install python-yaml' $out/no-yaml.err"
printf '%s\n' 'proxies: {allow-lan: true}' >"$out/evil-inline.yaml"
check "YAML rejects an inline mapping where a sequence is required" \
    "! cc --config $out/evil-inline.yaml tun secret >$out/evil-inline-out.yaml 2>/dev/null"
printf '%s\n' 'proxies: [] # keep this a single line' 'allow-lan: true' "rules: ['MATCH,DIRECT']" >"$out/inline.yaml"
check "YAML retains an empty proxies sequence and strips unknown top-level keys" \
    "cc --config $out/inline.yaml proxy secret >$out/inline-out.yaml && grep -Fxq 'proxies: []' $out/inline-out.yaml && ! grep -q '^allow-lan: true' $out/inline-out.yaml"
printf '%s\n' 'proxies:' 'not a continuation' 'allow-lan: true' >"$out/evil-column.yaml"
check "YAML rejects column-zero non-keys inside a section" \
    "! cc --config $out/evil-column.yaml tun secret >$out/evil-column-out.yaml 2>/dev/null"
printf '%s\n' 'proxies: [' '  {name: node-direct, type : direct}' ']' >"$out/only-direct.yaml"
check "Tor front rejects a multiline subscription with only direct proxies" \
    "! cc --config $out/only-direct.yaml tun secret mihomo >$out/direct-out.yaml 2>$out/direct.err && grep -Fq 'requires at least one non-direct proxy' $out/direct.err"
cat >"$out/flow.yaml" <<'EOF'
proxies: [
  {name: node-multiline, type : socks5, server: 127.0.0.1, port: 1}
]
proxy-groups:
  - {name: Choose, type: select, proxies: [node-multiline]}
rules: ['MATCH,Choose']
EOF
check "multiline flow collection with a spaced type key retains its real proxy" \
    "cc --config $out/flow.yaml tun secret mihomo >$out/front-flow.yaml && grep -q 'name: node-multiline' $out/front-flow.yaml && grep -q 'type: socks5' $out/front-flow.yaml"
for m in tun proxy front front-flow; do
    check "mihomo -t accepts the $m configuration" \
        "timeout 120 $mihomo -t -d $out/state -f $out/$m.yaml >$out/t-$m.log 2>&1 || { tail -3 $out/t-$m.log; false; }"
done

echo 'c3M6Ly9ZV1Z6TFRFeU9DMW5ZMjA2Y0dGemMzZHZjbVE9QDEyNy4wLjAuMToxI25vZGU=' >"$out/links.txt"
cc --config "$out/links.txt" tun 0123secret >"$out/links.yaml"
check "links: a provider of the subscription, everything through it" \
    "grep -q \"url: 'https://sub.example.com/link?token=abc'\" $out/links.yaml && grep -q 'MATCH,Proxy' $out/links.yaml && grep -q '^tun:' $out/links.yaml"
check "mihomo -t accepts the Tor front with a static REJECT and an unpopulated provider" \
    "cc --config $out/links.txt proxy secret mihomo >$out/front-provider.yaml && grep -Fq 'proxies: [REJECT], empty-fallback: REJECT' $out/front-provider.yaml && timeout 120 $mihomo -t -d $out/state -f $out/front-provider.yaml >$out/t-provider.log 2>&1"

# 3. The service, in a namespace of its own with a dummy default route.
ip netns del "$ns" 2>/dev/null
ip netns add "$ns"
ip -n "$ns" link set lo up
ip -n "$ns" link add dummy0 type dummy
ip -n "$ns" addr add 10.99.0.2/24 dev dummy0
ip -n "$ns" link set dummy0 up
ip -n "$ns" route add default via 10.99.0.1
echo "file://$out/clash.yaml" >"$out/state/subscription"
chmod 0770 "$out/state"
ln -s "$out/protected" "$out/state/test.log"
printf '%s\n' untouched >"$out/protected"
mkdir -p "$out/state/ui" "$out/state/providers" "$out/state/runtime"
install -m 0600 /dev/null "$out/state/runtime/cache.db" # Already moved by an older release.
printf '%s\n' dashboard >"$out/state/ui/index.html"
printf '%s\n' legacy >"$out/state/providers/legacy.yaml"
chmod 0700 "$out/state/providers"
chmod 0600 "$out/state/providers/legacy.yaml"
ln -s "$out/protected" "$out/state/providers/link"
ln "$out/protected" "$out/state/providers/hardlink"
chmod 0600 "$out/protected"
rules() { ip -n "$ns" rule show | grep -c -E '^9[0-9]{3}:'; }
up() { ip -n "$ns" link show mihomo >/dev/null 2>&1; }
before=$(ip -n "$ns" rule show | wc -l)
service >"$out/service.log" 2>&1 &
svc=$!
for i in $(seq 60); do up && [ "$(rules)" -gt 0 ] && break; sleep 0.5; done
check "running: its interface and rules ($(rules) rules)" "up && [ \$(rules) -gt 0 ]"
check "legacy state sealed before root opens files; controller and dashboard stay reachable" \
    "[ \$(stat -c %a $out/state) = 750 ] && [ \$(stat -c %a $out/state/runtime) = 770 ] && [ \$(stat -c %a $out/state/config.yaml) = 640 ] && [ -S $out/state/controller.sock ] && grep -qx dashboard $out/state/runtime/ui/index.html && grep -qx untouched $out/protected && [ ! -L $out/state/test.log ]"
check "the daemon can use a previously moved cache and migrate root-only providers without changing linked files" \
    "setpriv --reuid=nobody --regid=2022 --clear-groups -- test -w $out/state/runtime/cache.db && \
     setpriv --reuid=nobody --regid=2022 --clear-groups -- test -w $out/state/runtime/providers/legacy.yaml && \
     setpriv --reuid=nobody --regid=2022 --clear-groups -- grep -qx legacy $out/state/runtime/providers/legacy.yaml && \
     [ \$(stat -c %a $out/protected) = 600 ]"
kill -TERM $svc
wait $svc
check "ended: interface and rules gone" "! up && [ \$(rules) = 0 ] && [ \$(ip -n $ns rule show | wc -l) = $before ]"
service >"$out/service.log" 2>&1 &
svc=$!
for i in $(seq 60); do up && [ "$(rules)" -gt 0 ] && break; sleep 0.5; done
mihomo_pid=$(pgrep -P "$svc" -f -- "$mihomo -d $out/state/runtime" || true)
kill -KILL "$svc"
if [ -n "$mihomo_pid" ]; then kill -KILL "$mihomo_pid" 2>/dev/null || :; fi
for i in $(seq 50); do up || break; sleep 0.1; done
check "killed: its interface and rules are left ($(rules) rules)" "[ \$(rules) -gt 0 ]"
service >"$out/service.log" 2>&1 &
svc=$!
for i in $(seq 60); do up && [ "$(rules)" -gt 0 ] && break; sleep 0.5; done
kill -TERM $svc
wait $svc
check "started again and ended: nothing left" "! up && [ \$(rules) = 0 ]"

# 4. Fail-closed TUN firewall when service_clash is enabled in rc.conf (the
#    network policy loads it: clash-client --enforce is gone).
printf 'service_clash="/usr/local/lib/locachy/clash-client"\nclash_mode="tun"\n' >"$out/rc.conf"
python3 "$src/link/locachy_network.py" reconcile
check "TUN rules reject tailnet traffic outside its interface and keep the link's own traffic" \
    "cc --rules >$out/firewall.nft && grep -q 'oifname.*tailscale0.*accept' $out/firewall.nft && grep -Fxq '        ip daddr 100.64.0.0/10 reject' $out/firewall.nft && grep -Fxq '        ip6 daddr fd7a:115c:a1e0::/48 reject' $out/firewall.nft && grep -q 'icmpv6 type.*nd-neighbor-solicit.*mld2-listener-report' $out/firewall.nft && grep -Fxq '        ip6 daddr fe80::/10 accept' $out/firewall.nft && grep -Fxq '        ip6 daddr ff02::fb udp dport 5353 accept' $out/firewall.nft"
check "DNS exceptions validate, cover only resolver owners on TCP/UDP 53 and follow the MagicDNS reject" \
    "ip netns exec $ns nft -c -f $out/firewall.nft && awk '
       /oifname.*tailscale0.*accept/ { tail=NR }
       /ip daddr 100[.]100[.]100[.]100 reject/ { magic=NR }
       /ip daddr 100[.]64[.]0[.]0\/10 meta skgid 2022 meta l4proto [{] tcp, udp [}] th dport 53 accept/ { group=NR }
       /ip daddr 100[.]64[.]0[.]0\/10 meta skuid 0 meta l4proto [{] tcp, udp [}] th dport 53 accept/ { root=NR }
       /ip daddr 100[.]64[.]0[.]0\/10 reject/ { block=NR }
       END { exit !(tail && tail < magic && magic < group && group < root && root < block) }
     ' $out/firewall.nft"
check "TUN firewall loaded: unprivileged direct TCP is refused while mihomo is down" \
    "ip netns exec $ns nft list table inet locachy-clash >/dev/null 2>&1 && ! ip netns exec $ns setpriv --reuid=1000 --regid=1000 --clear-groups -- python3 -c 'import socket; s=socket.socket(); s.settimeout(1); s.connect((\"10.99.0.7\", 80))' 2>/dev/null"
check "clash-client --enforce is gone (usage of the daemon, never a firewall change of its own)" \
    "! grep -q -- '--enforce' $src/link/clash-client"
: >"$out/rc.conf"
python3 "$src/link/locachy_network.py" reconcile
check "Clash off: TUN firewall removed" "! ip netns exec $ns nft list table inet locachy-clash >/dev/null 2>&1"
check "the timezone lookup goes direct for root only (timezone-client), never a container's" \
    "grep -q 'AND,((UID,0),(DOMAIN,ipinfo.io)),DIRECT' $out/tun.yaml && ! grep -q '^- DOMAIN,ipinfo.io,DIRECT' $out/tun.yaml"
ip netns del "$ns"

[ $fail = 0 ] && echo "ALL PASSED" || { echo "SOME FAILED"; tail -5 "$out/service.log"; }
exit $fail
