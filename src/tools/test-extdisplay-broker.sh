#!/bin/sh
# The extended-display broker's tests (tools/EXTDISPLAY.md), Linux only:
#   build    the broker with the production flags;
#   code     pairing-code encoding and canonical decoding;
#   tls      the cable TLS profile on loopback, through the broker's own
#            server context against Python's ssl; code also runs the pump's own
#            cases (a partial record, pairing, a view with pictures of the
#            largest size beside a display session);
#   lease    the broker itself through its control socket, in a user and
#            network namespace of the test's own, with a veth pair as the
#            cable and compile-time fixtures (driver name, namespace path,
#            state directory, attempt timeout, pump probes): lease, session
#            namespace contents, pairing, refusal, cancel, timeout, carrier
#            loss, control EOF, protocol errors, a killed broker, a device
#            that took the name meanwhile, the pump's sandbox, remembering a
#            cable session guest through locachy-pair, a paired host's view of
#            this computer's screen (send on, viewer-drop, TXT o), send mode
#            (send now: held views, choose, the changes between the three, a new
#            computer paired by the cable's code, one instance), and a second
#            broker that waits for the first one's end;
#   lan      discovery, paired TLS, live policy and link changes, cable priority,
#            wired and wireless publications on one segment (a fixture tree
#            stands in for the sysfs wireless marks), idle rotation and the
#            real inbound filter in isolated namespaces;
#            pairing by code with the real Linux sender (window, wrong codes,
#            limit, stale nonce, decline, timeout, lan stop, live peers); a view
#            over the LAN; send mode on wired interfaces without the option.
# usage: test-extdisplay-broker.sh [WORK_DIRECTORY]
# Without a directory a temporary one is used and removed. Nothing is
# installed, and nothing outside the test's own namespaces is changed.
set -eu
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
if [ $# -ge 1 ]; then
    mkdir -p "$1"
    out=$(CDPATH= cd -- "$1" && pwd)
else
    out=$(mktemp -d "${TMPDIR:-/tmp}/locachy-extdisplay-broker.XXXXXX")
    trap 'rm -rf "$out"' EXIT
fi
if [ "$(uname -s)" != Linux ]; then
    echo "SKIP: extdisplay-broker needs Linux (rtnetlink, namespaces, Landlock, seccomp)"
    exit 77
fi
if ! pkg-config --exists openssl avahi-core json-c botan-3; then
    echo "SKIP: OpenSSL, Avahi, json-c and Botan 3 development files are not installed"
    exit 77
fi
# The base library (tools/base-library.sh), which every program and test here
# links; the programs with the flags make.sh gives them.
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
cflags="-O2 -Wall -Wextra -Werror -D_GNU_SOURCE $BASE_SEC $BASE_LTO -I$src/base/include -I$src/base -I$BASE_TEST_PROTO $BASE_CFLAGS"
pkgs="openssl json-c botan-3"
broker_src="$src/progs/extdisplay-broker.c $src/progs/extdisplay-broker-net.c $src/progs/extdisplay-broker-pump.c $src/progs/extdisplay-broker-tls.c $src/progs/extdisplay-discovery.c $src/progs/extdisplay-pair.c $src/progs/extdisplay-protocol.c"
fails=0
note() { # PASS|FAIL text
    echo "$1: $2"
    [ "$1" != FAIL ] || fails=$((fails + 1))
}

# build
if gcc $cflags $(pkg-config --cflags $pkgs) -o "$out/extdisplay-broker" $broker_src $BASE_TEST_LINK $(pkg-config --libs $pkgs) \
    2>"$out/build.log"; then
    note PASS "build: extdisplay-broker builds with the production flags"
else
    note FAIL "build: extdisplay-broker does not build: $(head -c 400 "$out/build.log" | tr '\n' ' ')"
fi
# The port the firewall opens comes from the broker itself (network-client).
want_port=$(sed -n 's/^#define EXTDISPLAY_BROKER_PORT \([0-9][0-9]*\).*/\1/p' "$src/progs/extdisplay-broker-protocol.h")
got_port=$("$out/extdisplay-broker" --print-port 2>&1) || got_port="exit $?: $got_port"
if [ -n "$want_port" ] && [ "$got_port" = "$want_port" ]; then
    note PASS "port: --print-port prints EXTDISPLAY_BROKER_PORT ($got_port)"
else
    note FAIL "port: --print-port printed '$got_port', the header has '$want_port'"
fi
gcc $cflags $(pkg-config --cflags $pkgs) -DEXTDISPLAY_BROKER_TEST_LOOPBACK \
    -o "$out/test-extdisplay-broker-tls" "$src/tools/test-extdisplay-broker-tls.c" \
    "$src/progs/extdisplay-broker-tls.c" "$src/progs/extdisplay-broker-pump.c" "$src/progs/extdisplay-pair.c" \
    "$src/progs/extdisplay-protocol.c" $BASE_TEST_LINK $(pkg-config --libs $pkgs)
LOCACHY_BASE_LIB="${LOCACHY_BASE_LIB:-$out/base-lib}" sh "$src/tools/test-extdisplay-discovery.sh" --build-only "$out"
gcc $cflags -o "$out/test-extdisplay-broker-ctl" "$src/tools/test-extdisplay-broker-ctl.c" $BASE_TEST_LINK
# The real Linux sender (as make.sh builds it, software video only) pairs by
# code in the lan group.
sender_pkgs="libavcodec libavutil libswscale libavfilter libva egl glesv2 json-c openssl botan-3 avahi-core xkbcommon wayland-client"
if [ -n "$BASE_WAYLAND" ] && pkg-config --exists $sender_pkgs; then
    if gcc $cflags $(pkg-config --cflags $sender_pkgs) -o "$out/locachy-extdisplay-send" \
        "$src/progs/extdisplay-sender.c" "$src/progs/extdisplay-encode.c" "$src/progs/extdisplay-audio.c" "$src/progs/extdisplay-broker-tls.c" \
        "$src/progs/extdisplay-protocol.c" "$src/progs/extdisplay-pair.c" "$src/progs/extdisplay-setup.c" \
        $BASE_TEST_LINK $(pkg-config --libs $sender_pkgs) \
        2>"$out/sender-build.log"; then
        note PASS "build: locachy-extdisplay-send builds with the production flags"
    else
        note FAIL "build: locachy-extdisplay-send does not build: $(head -c 400 "$out/sender-build.log" | tr '\n' ' ')"
    fi
else
    echo "SKIP: pairing by code: the Linux sender needs Wayland, xkbcommon, FFmpeg, libglvnd, json-c, OpenSSL and Botan 3"
fi

# code
code_rc=0
"$out/test-extdisplay-broker-tls" code >"$out/code.log" 2>&1 || code_rc=$?
grep -E '^(PASS|FAIL): ' "$out/code.log" || cat "$out/code.log"
code_fails=$(awk '/^FAIL: /{n++} END{print n+0}' "$out/code.log")
code_passes=$(awk '/^PASS: /{n++} END{print n+0}' "$out/code.log")
fails=$((fails + code_fails))
if [ "$code_rc" -ne 0 ] && [ "$code_fails" -eq 0 ]; then
    note FAIL "code: test-extdisplay-broker-tls exited $code_rc: $(tail -n 5 "$out/code.log" | tr '\n' ' ')"
elif [ "$code_passes" -eq 0 ]; then
    note FAIL "code: no PASS lines produced (exit $code_rc)"
elif [ "$code_fails" -eq 0 ] && ! grep -q '^code: 0 failure' "$out/code.log"; then
    note FAIL "code: the code cases did not all run"
fi

# tls
if ! python3 -I -c 'import ssl, sys; sys.exit(0 if hasattr(ssl.SSLContext, "set_psk_client_callback") else 1)' \
    2>/dev/null; then
    echo "SKIP: tls and lease: python3 has no TLS PSK client support (Python 3.13 or newer is needed)"
    echo "extdisplay-broker tests: $fails failed"
    [ "$fails" -eq 0 ]
    exit
fi
cat >"$out/tls-client.py" <<'EOF'
# Loopback TLS peer. argv: PORT KEY_HEX IDENTITY ALPN CIPHER VERSION MODE
# ALPN or CIPHER "-": not set. MODE: hs (handshake), twice (resumption).
import socket
import ssl
import sys

port, key_hex, identity, alpn, cipher, version, mode = sys.argv[1:8]
key = bytes.fromhex(key_hex)


def context():
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    tls = ssl.TLSVersion.TLSv1_2 if version == "1.2" else ssl.TLSVersion.TLSv1_3
    ctx.minimum_version = ctx.maximum_version = tls
    if cipher != "-":
        ctx.set_ciphers(cipher)
    ctx.set_psk_client_callback(lambda hint: (identity, key))
    if alpn != "-":
        ctx.set_alpn_protocols([alpn])
    return ctx


def connect(ctx, session=None):
    raw = socket.create_connection(("::1", int(port)), timeout=10)
    return ctx.wrap_socket(raw, session=session)


ctx = context()
try:
    if mode == "twice":
        first = connect(ctx)
        session = first.session
        first.close()
        second = connect(ctx, session)
        print("CLIENT second reused=" + str(second.session_reused))
        second.close()
    else:
        conn = connect(ctx)
        print("CLIENT handshake " + conn.version() + " " + conn.cipher()[0])
        conn.close()
except (ssl.SSLError, OSError) as error:
    print("CLIENT error " + type(error).__name__ + ": " + str(error))
EOF
key=00112233445566778899aabbccddeeff
wrong=ffeeddccbbaa99887766554433221100
id=locachy-session
alpn=locachy-extdisplay-v2
suite=ECDHE-PSK-CHACHA20-POLY1305
profile="PROFILE version=TLSv1.2 cipher=$suite alpn=$alpn"
paired=$(python3 -I - "$key" <<'PYV2'
import hmac
import sys
nonce = bytes(range(16))
print("p" + nonce.hex() + hmac.digest(bytes.fromhex(sys.argv[1]), b"locachy-extdisplay-identity" + nonce, "sha256")[:16].hex())
PYV2
)
port=$((30000 + $$ % 20000))
tls_case() { # NAME COUNT EXPECT(refused|paired|ok|twice) TEXT CLIENT-ARGS...
    name=$1 count=$2 expect=$3 text=$4
    shift 4
    port=$((port + 1))
    log="$out/tls-$name.server"
    timeout 40 "$out/test-extdisplay-broker-tls" serve "$port" "$key" "$count" >"$log" 2>&1 &
    server=$!
    i=0
    while [ $i -lt 50 ] && ! grep -q READY "$log"; do
        sleep 0.1
        i=$((i + 1))
    done
    client_rc=0
    client=$(timeout 30 python3 -I "$out/tls-client.py" "$port" "$@" 2>&1) || client_rc=$?
    server_rc=0
    wait "$server" || server_rc=$?
    ok=0
    if [ "$client_rc" -eq 0 ] && [ "$server_rc" -eq 0 ]; then
        case $expect in
        refused)
            grep -q '^HANDSHAKE refused' "$log" && ! grep -q '^HANDSHAKE ok' "$log" &&
                echo "$client" | grep -q '^CLIENT error' && ok=1 ;;
        ok|paired)
            peer_index=-2
            if [ "$expect" = paired ]; then peer_index=0; fi
            grep -Fxq "$profile peer=$peer_index reused=0" "$log" &&
                printf '%s\n' "$client" | grep -Fxq "CLIENT handshake TLSv1.2 $suite" && ok=1 ;;
        twice)
            [ "$(grep -Fxc "$profile peer=-2 reused=0" "$log")" -eq 2 ] &&
                echo "$client" | grep -qx 'CLIENT second reused=False' && ok=1 ;;
        esac
    fi
    if [ $ok -eq 1 ]; then
        note PASS "tls: $text"
    else
        note FAIL "tls: $text (client_rc=$client_rc server_rc=$server_rc) -- server: $(tr '\n' ' ' <"$log") client: $(echo "$client" | tr '\n' ' ')"
    fi
}
tls_case tls13 1 refused "a TLS 1.3 peer is refused" "$key" "$id" "$alpn" - 1.3 hs
tls_case nonpsk 1 refused "a peer offering only a certificate suite is refused" \
    "$key" "$id" "$alpn" ECDHE-RSA-AES128-GCM-SHA256 1.2 hs
tls_case oldsuite 1 refused "a peer offering only the v1 suite is refused" "$key" "$id" "$alpn" PSK-AES128-GCM-SHA256 1.2 hs
tls_case suites 1 ok "a peer offering several suites negotiates only v2" "$key" "$id" "$alpn" \
    "PSK-AES256-GCM-SHA384:PSK-AES128-GCM-SHA256:$suite" 1.2 hs
tls_case paired 1 paired "a derived paired identity authenticates peer index 0" "$key" "$paired" "$alpn" "$suite" 1.2 hs
tls_case badmac 1 refused "a wrong paired identity HMAC is refused" "$key" "${paired%?}0" "$alpn" "$suite" 1.2 hs
tls_case shortid 1 refused "a short paired identity is refused" "$key" "${paired%?}" "$alpn" "$suite" 1.2 hs
tls_case longid 1 refused "a long paired identity is refused" "$key" "${paired}0" "$alpn" "$suite" 1.2 hs
tls_case uppercase 1 refused "uppercase hex in a paired identity is refused" "$key" "${paired%?}B" "$alpn" "$suite" 1.2 hs
tls_case badhex 1 refused "non-hex in a paired identity is refused" "$key" "${paired%?}Z" "$alpn" "$suite" 1.2 hs
tls_case wrongkey 1 refused "a wrong key is refused" "$wrong" "$id" "$alpn" "$suite" 1.2 hs
tls_case alpnv1 1 refused "v1 ALPN is refused" "$key" "$id" locachy-extdisplay-v1 "$suite" 1.2 hs
tls_case alpnnone 1 refused "a peer without ALPN is refused" "$key" "$id" - "$suite" 1.2 hs
tls_case twice 2 twice "a second connection offering the first session is not resumed" \
    "$key" "$id" "$alpn" "$suite" 1.2 twice

# lease: the broker itself, through its control socket (test-extdisplay-broker-ctl),
# inside a user and network namespace of the test's own. The cable is a veth
# pair: extdisplay0 is the leased end, extdisplaypeer the sender's end, which stays in the
# test's namespace. dum0 is a device of another driver. Fixtures are
# compile-time: the driver name, the home namespace path, the state directory,
# the attempt timeout, and the pump's sandbox probes. LAN uses the same broker
# with a macvlan endpoint and the sender in a separate network namespace.
if ! unshare --user --map-auto --map-root-user --net --mount true >/dev/null 2>&1; then
    echo "SKIP: lease: unprivileged user and network namespaces with --map-auto are not available"
else
    lw="$out/lease"
    mkdir -p "$lw"
    cat >"$lw/driver.py" <<'PYEOF'
# Scratch driver for the lease scenarios (not part of the repository).
# Runs inside `unshare --user --map-auto --map-root-user --net --mount --uts`.
# argv: WORK TCP_PORT MDNS_PORT ATTEMPT_SECONDS REFRESH_MS PAIR_SECONDS SCENARIOS...
import base64
import concurrent.futures
import contextlib
import hmac
import json
import os
import queue
import select as io_select
import shutil
import signal
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.environ["LOCACHY_TEST_LINK"])
from locachy_config import exchange_paths

W, PORT, MDNS_PORT, ATTEMPT_SECONDS, REFRESH_MS, PAIR_SECONDS = sys.argv[1:7]
ATTEMPT_SECONDS, REFRESH_MS, PAIR_SECONDS = int(ATTEMPT_SECONDS), int(REFRESH_MS), int(PAIR_SECONDS)
CTL = W + "/test-extdisplay-broker-ctl"
BROKER = W + "/extdisplay-broker-test"
PEERS = os.path.join(W, "peers", "peers")
SENDER = W + "/locachy-extdisplay-send"
SENDER_PEERS = W + "/sender-peers"
PAIR_TOOL = W + "/locachy-pair"
PAIR_ARGV = W + "/pair-argv.log"
RECEIVER_NAME = "extdisplay-test-rx"  # this namespace's host name: hello's host and the pairing name
# A valid P-256 point (the generator) as a pairing share, uncompressed.
SHARE = ("04" + "6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296"
         + "4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5")
RECORDS = [("ab" * 8, bytes(range(16)), 'Host "A" \\ display'),
           ("cd" * 8, bytes(range(16, 32)), "Host B")]
LAN_ADDR = "fe80::101"
LAN_WIRELESS_ADDR = "fe80::104"  # lan1 in lan_wireless
LAN_GLOBAL_SOURCE = "fd00::102"
WIRELESS_SYSFS = W + "/wireless-sysfs"  # EXTDISPLAY_BROKER_TEST_WIRELESS_DIR
results = []
brokers = []
sender_ns = None


def check(name, ok, detail=""):
    results.append(bool(ok))
    print(("PASS" if ok else "FAIL") + ": " + name + ("" if ok or not detail else " -- " + detail))
    sys.stdout.flush()


def sh(*argv):
    """Run a host-side command in this (test) namespace; returns (rc, stdout)."""
    done = subprocess.run(list(argv), capture_output=True, text=True, timeout=30)
    return done.returncode, done.stdout + done.stderr


def run(*argv):
    rc, text = sh(*argv)
    if rc:
        raise RuntimeError(f"{argv} exited {rc}: {text}")
    return text


def pump_of(pid):
    """The discovery child is also a direct child; select the TLS pump by its
    /proc comm rather than assuming it was forked first."""
    rc, out = sh("pgrep", "-P", str(pid))
    if rc != 0:
        return None
    try:
        expected = open("/proc/" + str(pid) + "/comm").read().strip()
    except OSError:
        return None
    for child in out.split():
        try:
            comm = open("/proc/" + child + "/comm").read().strip()
        except OSError:
            continue
        if comm == expected:
            return child
    return None


def in_session(broker, *argv):
    proc = f"/proc/{broker}"
    home = os.readlink(proc + "/ns/net")
    namespaces = {}
    for name in os.listdir(proc + "/fd"):
        path = proc + "/fd/" + name
        try:
            target = os.readlink(path)
        except FileNotFoundError:  # a transient broker fd may already have closed
            continue
        if target.startswith("net:[") and target != home:
            namespaces[target] = path
    assert len(namespaces) == 1, namespaces
    return sh("nsenter", "--net=" + next(iter(namespaces.values())), "--", *argv)


def reader(stream, q):
    for line in stream:
        q.put(line.rstrip("\n"))
    q.put(None)


class Broker:
    def __init__(self):
        self.p = subprocess.Popen([CTL, BROKER], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, text=True, bufsize=1)
        brokers.append(self)
        self.out, self.err = queue.Queue(), queue.Queue()
        self.stderr_lines = []
        threading.Thread(target=reader, args=(self.p.stdout, self.out), daemon=True).start()
        threading.Thread(target=reader, args=(self.p.stderr, self.err), daemon=True).start()
        self.pid = int(self.expect("pid ")[4:])

    def choose(self, slot):
        self.send(f"choose {slot}")
        lines = self.collect("< paired")
        assert lines[-1] == "< paired +fd", lines
        return lines

    def choose_session(self):
        candidate = self.expect("< candidate ").split()
        assert candidate[3:] == ["cable", "session"], candidate
        slot = int(candidate[2])
        self.choose(slot)
        return slot

    def send(self, text):
        self.p.stdin.write("> " + text + "\n")
        self.p.stdin.flush()

    def plain(self, text, stream="plain"):
        self.p.stdin.write(stream + " " + text + "\n")
        self.p.stdin.flush()

    def line(self, timeout=10):
        try:
            item = self.out.get(timeout=timeout)
        except queue.Empty:
            raise TimeoutError("no line")
        if item is None:
            raise EOFError("control stream closed")
        return item

    def expect(self, prefix, timeout=10):
        deadline = time.monotonic() + timeout
        while True:
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError("waiting for " + prefix)
            line = self.line(left)
            if line.startswith("< code ") or (prefix == "< ready " and line.startswith("< paired")):
                raise RuntimeError("broker sent credentials or paired before ready")
            if line.startswith(prefix):
                return line

    def collect(self, end, timeout=10):
        lines = []
        deadline = time.monotonic() + timeout
        while True:
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError(f"waiting for {end}, received {lines}")
            try:
                line = self.expect("", left)
            except TimeoutError:
                raise TimeoutError(f"waiting for {end}, received {lines}") from None
            lines.append(line)
            if line.startswith(end):
                return lines

    def during(self, seconds):
        lines = []
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            try:
                lines.append(self.line(max(0, deadline - time.monotonic())))
            except TimeoutError:
                break
        return lines

    def stderr_drain(self):
        while True:
            try:
                item = self.err.get_nowait()
            except queue.Empty:
                return
            if item is not None:
                self.stderr_lines.append(item)

    def wait_exit(self, timeout=10):
        try:
            return self.p.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            return None

    def cleanup(self):
        self.p.stdin.close()
        if self.wait_exit(timeout=5) is None:
            self.p.kill()  # the harness's parent-death signal also stops its broker
            self.p.wait(timeout=5)
        self.stderr_drain()


def home_has(name):
    return sh("ip", "-o", "link", "show", "dev", name)[0] == 0


def scenario_lease():
    b = Broker()
    b.send("snapshot")
    listing = b.collect("< end")
    names = [x.split()[2] for x in listing if x.startswith("< iface ")]
    check("scan lists the fixture devices only", names == ["extdisplay0", "extdisplaypeer"], str(listing))
    b.send("pair dum0 1 02:00:00:00:00:01")
    reply = b.expect("< ")
    check("non-fixture driver refused", reply == "< error not a Thunderbolt/USB4 network interface", reply)
    check("refused pair leaves the device alone", home_has("dum0"))
    select(b, listing=listing)
    before = b.collect("< ready ")
    ready = before[-1]
    check("with no paired host, the frontend is told only that a new host may pair",
          [x for x in before if x.startswith("< host ")] == ["< host code"], str(before))
    parts = ready.split()
    check("ready names device, link-local and port",
          len(parts) == 5 and parts[2] == "extdisplay0" and parts[3].startswith("fe80:") and parts[4] == PORT, ready)
    code = discovery_code(parts[3], parts[4])
    check("DNS-SD code has 26 symbols in groups", len(code.replace("-", "")) == 26 and code.count("-") == 6)
    check("device left the home namespace", not home_has("extdisplay0"))
    check("pump process found", pump_of(b.pid) is not None)
    rc, addrs = in_session(b.pid, "ip", "-o", "addr", "show", "dev", "extdisplay0")
    check("session namespace: only link-local addresses", rc == 0 and addrs and
          all("inet6 fe80:" in x for x in addrs.splitlines()), addrs)
    rc, routes = in_session(b.pid, "ip", "-6", "route", "show", "table", "all")
    rc4, routes4 = in_session(b.pid, "ip", "-4", "route", "show", "table", "all")
    lines = [x for x in (routes + routes4).splitlines() if x.strip()]
    kernel = [x for x in lines if x.startswith(("local ", "multicast ", "fe80::/64 "))]
    check("session namespace: no default route, only kernel link-local routes",
          rc == 0 and rc4 == 0 and len(kernel) == len(lines) and
          not any(x.startswith(("default", "::/0")) for x in lines), routes + routes4)
    rc, ra = in_session(b.pid, "cat", "/proc/sys/net/ipv6/conf/extdisplay0/accept_ra")
    check("session namespace: accept_ra is 0", rc == 0 and ra.strip() == "0", ra)
    rc, links = in_session(b.pid, "ip", "-j", "link", "show")
    check("session namespace: only loopback and the leased cable",
          rc == 0 and {x["ifname"] for x in json.loads(links)} == {"lo", "extdisplay0"}, links)
    b.send("cancel")
    check("cancel answers ended cancelled", b.expect("< ended ") == "< ended cancelled")
    check("cancel with carrier keeps the lease in the session namespace", not home_has("extdisplay0"))
    b.send("release")
    check("release answers ended released", b.expect("< ended ") == "< ended released")
    check("broker exits after release", b.expect("exit ") == "exit 0")
    check("release returns the kept lease to the home namespace", home_has("extdisplay0"))
    time.sleep(0.3)
    b.stderr_drain()
    probe = [x for x in b.stderr_lines if "pump probe" in x]
    want = ["socket=denied", "open-netns=denied", "open-file=denied", "fork=denied", "setuid0=denied",
            "unshare=denied", "caps=none", "uid=65534"]
    check("pump namespace: only loopback", any("pump probe netns=loopback-only" in x for x in probe), " | ".join(probe))
    check("pump probes: no socket, netns, file, fork, root or unshare; no capabilities; uid nobody",
          sum(all(w in x for w in want) for x in probe) == 1, " | ".join(probe))
    b.p.stdin.close()
    try:
        b.p.wait(timeout=5)
    except subprocess.TimeoutExpired:
        b.p.kill()
    print("   broker log: " + " | ".join(b.stderr_lines[-6:]))


def decode_code(code):
    return base64.b32decode(code.replace("-", "") + "======")


@contextlib.contextmanager
def sender_network():
    # setns affects only this thread; the reader threads do not open sockets.
    with open("/proc/thread-self/ns/net", "rb") as home, open(sender_ns, "rb") as sender:
        os.setns(sender, os.CLONE_NEWNET)
        try:
            yield
        finally:
            os.setns(home, os.CLONE_NEWNET)


def raw_connect(addr, port, source=None, iface="extdisplaypeer"):
    network = sender_network() if sender_ns else contextlib.nullcontext()
    with contextlib.ExitStack() as cleanup:
        with network:
            scope = socket.if_nametoindex(iface)
            raw = cleanup.enter_context(socket.socket(socket.AF_INET6, socket.SOCK_STREAM))
            raw.settimeout(5)
            if source:
                raw.bind((source, 0, 0, scope))
            raw.connect((addr, int(port), 0, scope))
        cleanup.pop_all()
        return raw


def tls_connect(addr, port, key, identity="locachy-session", source=None, iface="extdisplaypeer"):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    ctx.minimum_version = ctx.maximum_version = ssl.TLSVersion.TLSv1_2
    ctx.set_ciphers("ECDHE-PSK-CHACHA20-POLY1305")
    ctx.set_alpn_protocols(["locachy-extdisplay-v2"])
    ctx.set_psk_client_callback(lambda hint: (identity, key))
    with raw_connect(addr, port, source, iface) as raw:
        return ctx.wrap_socket(raw)


def connect_peer(record, addr, port, iface="extdisplaypeer", kind="p"):
    """A paired host that shows its picture here (p) or views this computer's screen (v)."""
    _, key, _ = record
    nonce = os.urandom(16)
    identity = kind + nonce.hex() + hmac.digest(key, b"locachy-extdisplay-identity" + nonce, "sha256")[:16].hex()
    return tls_connect(addr, port, key, identity, iface=iface)


def read_frame(conn):
    def read_exact(size):
        data = bytearray()
        while len(data) < size:
            chunk = conn.recv(size - len(data))
            if not chunk:
                raise EOFError("TLS stream closed mid-frame")
            data.extend(chunk)
        return data
    size = struct.unpack("!I", read_exact(4))[0]
    assert 0 < size < 32768, size
    return bytes(read_exact(size))


def frame(payload):
    return struct.pack("!I", len(payload)) + payload


def tls_closed(conn, **how):
    """In a thread of its own: OpenSSL can leave a dead connection's error in the
    thread's queue, and the next read of a healthy one would raise that."""
    with concurrent.futures.ThreadPoolExecutor(1) as alone:
        return alone.submit(tls_ended, conn, **how).result()


def tls_ended(conn, drain=False, probe=None):
    timeout = conn.gettimeout()
    deadline = time.monotonic() + 5
    try:
        if probe is not None:
            conn.settimeout(max(0, deadline - time.monotonic()))
            conn.sendall(frame(probe))
        while (left := deadline - time.monotonic()) > 0:
            conn.settimeout(left)
            data = conn.recv(4096 if drain else 1)
            if not data:
                return True
            if not drain:
                return False
    except (ConnectionError, ssl.SSLEOFError):  # the pump closes abortively (SO_LINGER 0)
        return True
    except TimeoutError:
        pass
    finally:
        conn.settimeout(timeout)
    return False


def active_session(b, addr, port, code):
    conn = tls_connect(addr, port, decode_code(code))
    slot = b.choose_session()
    conn.sendall(b"from-host")
    check("plaintext from the peer reaches the frontend", b.expect("plain< ") == "plain< from-host")
    return slot, conn


def expect_frame(conn, kind):
    while True:
        payload = json.loads(read_frame(conn))
        if payload["type"] == kind:
            return payload
        assert payload["type"] == "held", payload


def select(b, name="extdisplay0", listing=None):
    if listing is None:
        b.send("snapshot")
        listing = b.collect("< end")
    fields = next(x.split() for x in listing if x.startswith("< iface " + name + " "))
    b.send("pair " + " ".join((name, fields[5], fields[6])))


def advertised(iface, seconds):
    prefix = ("nsenter", "--net=" + sender_ns, "--") if sender_ns else ()
    return run(*prefix, W + "/discovery-peer", "lookup", iface, str(seconds))


def does_until(iface, want, seconds=12):
    """(TXT o or None, instance) on iface, once o is WANT or the time is up."""
    deadline = time.monotonic() + seconds
    while True:
        try:
            lines = [x.split(" ", 1) for x in advertised(iface, 3).splitlines() if " " in x]
        except RuntimeError:  # between the goodbye and the new announcement
            lines = []
        found = tuple(next((x[1] for x in lines if x[0] == word), None) for word in ("DOES", "INSTANCE"))
        if (found[1] and found[0] == want) or time.monotonic() > deadline:
            return found
        time.sleep(0.3)


def discovery_offer(iface, addr, port, seconds=5):
    reply = advertised(iface, seconds)
    fields = next((x.split() for x in reply.splitlines() if x.startswith("FOUND ")), [])
    if len(fields) < 5 or fields[1:3] != [addr, port]:
        raise RuntimeError("no matching advertisement in scoped DNS-SD: " + reply)
    instance = next((x.split(" ", 1)[1] for x in reply.splitlines() if x.startswith("INSTANCE ")), "")
    pair = next((x.split(" ", 1)[1] for x in reply.splitlines() if x.startswith("PAIR ")), None)
    return instance, fields[3], fields[4], "".join(fields[5:]), pair


def publications(iface, seconds=4):
    """Every advertisement the scoped DNS-SD peer resolves on iface within seconds."""
    prefix = ("nsenter", "--net=" + sender_ns, "--") if sender_ns else ()
    reply = run(*prefix, W + "/discovery-peer", "browse", iface, str(seconds))
    found = []
    for line in reply.splitlines():
        if line.startswith("FOUND "):
            words = line.split()
            found.append(dict(address=words[1], code=words[3], nonce=words[4], tags="".join(words[5:]),
                              wireless=False, instance=None))
        elif line == "WIRELESS" and found:
            found[-1]["wireless"] = True
        elif line.startswith("INSTANCE ") and found:
            found[-1]["instance"] = line.split(" ", 1)[1]
    return found


def discovery_code(addr, port):
    _, code, _, _, _ = discovery_offer("extdisplaypeer", addr, port)
    if code == "-":
        raise RuntimeError("no cable pairing code in scoped DNS-SD")
    return code


def lease_and_code(b):
    select(b)
    _, _, _, addr, port = b.expect("< ready ").split()
    return addr, port, discovery_code(addr, port)


def scenario_pair():
    b = Broker()
    addr, port, code = lease_and_code(b)
    slot, conn = active_session(b, addr, port, code)
    with conn:
        check("peer completes the cable profile handshake", conn.version() == "TLSv1.2" and
              conn.cipher()[0] == "ECDHE-PSK-CHACHA20-POLY1305" and conn.selected_alpn_protocol() == "locachy-extdisplay-v2")
        b.plain('{"type":"test"}')
        check("plaintext from the device reaches the peer", expect_frame(conn, "test") == {"type": "test"})
        conn.unwrap().close()
    check("peer close ends only the session", b.expect("< session-ended ") == f"< session-ended {slot} peer-closed")
    check("a closed session with carrier keeps the lease", not home_has("extdisplay0"))
    b.send("release")
    check("release answers ended released", b.expect("< ended ") == "< ended released")
    check("broker exits after release", b.expect("exit ") == "exit 0")
    check("release returns the kept lease", home_has("extdisplay0"))
    b.p.stdin.close()


def finish(b, device=None):
    b.send("release")
    check("release answers ended released", b.expect("< ended ") == "< ended released")
    check("broker exits after release", b.expect("exit ") == "exit 0")
    if device:
        check("release returns " + device + " to the home namespace", home_has(device))
    b.p.stdin.close()


def scenario_refuse():
    b = Broker()
    addr, port, code = lease_and_code(b)
    key = decode_code(code)
    wrong = bytes(x ^ 0x5A for x in key)
    source = "fe80::aabb"
    rc, detail = sh("ip", "-6", "addr", "add", source + "/64", "dev", "extdisplaypeer", "nodad")
    assert rc == 0, detail
    try:
        with raw_connect(addr, port, source) as raw:
            raw.sendall(b"garbage handshake\n")
            raw.shutdown(socket.SHUT_WR)
            try:
                while raw.recv(256):
                    pass
            except ConnectionResetError:
                pass
        refused = 0
        for _ in range(2):
            try:
                tls_connect(addr, port, wrong, source=source).close()
            except OSError:
                refused += 1
        check("a wrong PSK is refused twice", refused == 2)
        # Wait for the pump to account for all three failures before dialing again.
        failures = []
        deadline = time.monotonic() + 5
        while len(failures) < 3 and time.monotonic() < deadline:
            try:
                line = b.err.get(timeout=max(0.01, deadline - time.monotonic()))
            except queue.Empty:
                break
            if line is None:
                break
            if "pump slot" in line and " gone: " in line:
                failures.append(line)
        check("garbage and wrong PSK each close only their slot", len(failures) == 3, " | ".join(failures))
        with raw_connect(addr, port, source) as raw:
            check("a fourth connection from the failing address is closed at accept", tls_closed(raw))
        sh("ip", "-6", "addr", "del", source + "/64", "dev", "extdisplaypeer")
        slot, conn = active_session(b, addr, port, code)
        conn.close()
        check("failed handshakes do not end the attempt or block a different source",
              b.expect("< session-ended ") == f"< session-ended {slot} peer-closed" and not home_has("extdisplay0"))
        b.send("cancel")
        check("the same attempt remains cancellable", b.expect("< ended ") == "< ended cancelled")
        _, _, code2 = lease_and_code(b)
        check("the next pairing over the kept lease shows a new code", code2 != code)
        b.send("cancel")
        check("cancel of an open attempt: ended cancelled", b.expect("< ended ") == "< ended cancelled")
        finish(b, "extdisplay0")
    finally:
        sh("ip", "-6", "addr", "del", source + "/64", "dev", "extdisplaypeer")


def scenario_cancel_paired():
    b = Broker()
    addr, port, code = lease_and_code(b)
    _, conn = active_session(b, addr, port, code)
    with conn:
        b.send("cancel")
        check("cancel while paired: ended cancelled", b.expect("< ended ") == "< ended cancelled")
        try:
            while conn.recv(1024):
                pass
        except (ConnectionError, ssl.SSLEOFError):
            pass
        check("the peer sees the stream end", True)
    check("cancel while paired keeps the lease", not home_has("extdisplay0"))
    finish(b, "extdisplay0")


@contextlib.contextmanager
def peer_records(records):
    os.makedirs(PEERS, mode=0o700, exist_ok=True)
    os.chmod(os.path.dirname(PEERS), 0o700)
    paths = []
    try:
        for peer, key, name in records:
            path = os.path.join(PEERS, peer + ".json")
            with open(path, "x") as fp:
                paths.append(path)
                os.fchmod(fp.fileno(), 0o600)
                json.dump(dict(version=1, peer_id=peer, extdisplay_identity="locachy-peer-" + peer,
                               extdisplay_psk_hex=key.hex(), name=name, scopes=["extdisplay"]), fp)
        yield
    finally:
        for path in paths:
            with contextlib.suppress(FileNotFoundError):  # a scenario forgot the host
                os.unlink(path)


def candidate_slot(line, link, record):
    peer, _, name = record
    slot = int(line.split()[2])
    assert line == f"< candidate {slot} {link} {peer} {name}", line
    return slot


def way_to(cable):
    """LINK, the sender's interface and the listener: the cable's (its address and port), or the wired LAN's."""
    return ("cable", "extdisplaypeer", cable) if cable else ("lan", "lanpeer", (LAN_ADDR, PORT))


def open_peer(stack, b, record, cable=None):
    link, iface, endpoint = way_to(cable)
    conn = stack.enter_context(connect_peer(record, *endpoint, iface=iface))
    line = b.expect("< candidate ")
    slot = candidate_slot(line, link, record)
    check(f"paired peer is announced on {link} by its stored id and name", True)
    return slot, conn


def scenario_lobby():
    records = RECORDS
    with peer_records(records):
        b = Broker()
        addr, port, code = lease_and_code(b)
        with contextlib.ExitStack() as stack:
            a, c1 = open_peer(stack, b, records[0], (addr, port))
            d, c2 = open_peer(stack, b, records[1], (addr, port))
            check("two peers have separate candidates", a != d)
            check("initial held frames arrive before any choose, with an empty showing name",
                  json.loads(read_frame(c1)) == json.loads(read_frame(c2)) == {"type": "held", "showing": ""})
            # Neither held connection should age past the empty-lobby deadline.
            time.sleep(ATTEMPT_SECONDS + 0.5)
            b.send(f"choose {a}")
            check("the lobby and held peers survive the idle deadline", b.expect("< paired") == "< paired +fd")
            b.plain('{"type":"hello"}')
            check("the chosen peer receives the frontend's control frame", json.loads(read_frame(c1)) == {"type": "hello"})
            c1.sendall(b"first-host")
            check("the chosen peer's data reaches the frontend", b.expect("plain< ") == "plain< first-host")
            check("held names reflect the active peer and are JSON escaped",
                  json.loads(read_frame(c2)) == {"type": "held", "showing": records[0][2]})

            req = frame(b'{"type":"request"}')
            c2.sendall(req[:7])
            c2.sendall(req[7:])
            check("a held request reaches the frontend", b.expect("< candidate-request ") == f"< candidate-request {d}")
            b.send(f"choose {d}")
            replies = b.collect("< paired")
            check("takeover announces session-ended replaced before the replacement fd",
                  [x for x in replies if x.startswith("< ")] == [f"< session-ended {a} replaced", "< paired +fd"], str(replies))
            check("the old peer receives replaced with the new host's name",
                  json.loads(read_frame(c1)) == {"type": "replaced", "by": records[1][2]} and tls_closed(c1))
            b.plain('{"type":"hello"}')
            check("the replacement fd reaches the new peer", json.loads(read_frame(c2)) == {"type": "hello"})
            b.send(f"drop {d} released")
            check("release ends the chosen session without ending the attempt", b.expect("< session-ended ") == f"< session-ended {d} released")
            check("release closes the peer without a replacement frame", tls_closed(c2))

            # Invalid payload of the exact request length, then an oversize
            # length without a payload. Neither may survive as a candidate.
            for invalid in (frame(b'{"type":"badtest"}'), struct.pack("!I", 65)):
                bad = stack.enter_context(tls_connect(addr, port, decode_code(code)))
                slot = int(b.expect("< candidate ").split()[2])
                check("new guest is immediately held with no active name", json.loads(read_frame(bad)) == {"type": "held", "showing": ""})
                bad.sendall(invalid)
                check("any held message other than request closes the candidate", b.expect("< candidate-gone ") == f"< candidate-gone {slot}")
                check("the invalid held peer sees a close", tls_closed(bad))
                b.send(f"choose {slot}")  # known stale; must not end the attempt or send a stream
                b.send(f"drop {slot} released")
        with contextlib.ExitStack() as stack:
            slots = set()
            for _ in range(16):
                peer = stack.enter_context(tls_connect(addr, port, decode_code(code)))
                slots.add(int(b.expect("< candidate ").split()[2]))
                assert json.loads(read_frame(peer))["type"] == "held"
            check("all sixteen slots can be held", len(slots) == 16)
            with raw_connect(addr, port) as extra:
                check("the seventeenth connection is immediately closed", tls_closed(extra))
            check("capacity refusal leaves discovery up", discovery_code(addr, port) == code)
            finish(b, "extdisplay0")


def open_view(stack, b, record, cable=None):
    """A view that is accepted: its slot, the connection and the broker's lines up to it."""
    link, iface, endpoint = way_to(cable)
    conn = stack.enter_context(connect_peer(record, *endpoint, iface=iface, kind="v"))
    lines = b.collect("< viewer ")
    slot = int(lines[-1].split()[2])
    assert lines[-1] == f"< viewer {slot} {link} {record[0]} {record[2]} +fd", lines
    assert json.loads(read_frame(conn)) == {"type": "viewing"}
    return slot, conn, lines


def hold_view(stack, b, record, cable=None, showing=None):
    """A view that waits with send now, SHOWING (if any) having the picture: its slot and the connection."""
    link, iface, endpoint = way_to(cable)
    conn = stack.enter_context(connect_peer(record, *endpoint, iface=iface, kind="v"))
    slot = candidate_slot(b.expect("< candidate "), link, record)
    held = json.loads(read_frame(conn))
    assert held == ({"type": "held", "showing": showing} if showing else {"type": "held"}), held
    return slot, conn


def choose_view(b, slot, conn, link, record):
    """The broker's lines up to the chosen view's stream, whose viewer is told viewing."""
    b.send(f"choose {slot}")
    lines = [x for x in b.collect("< viewer ") if x.startswith("< ")]
    assert lines[-1] == f"< viewer {slot} {link} {record[0]} {record[2]} +fd", lines
    assert expect_frame(conn, "viewing") == {"type": "viewing"}
    return lines


def view_refused(record, endpoint, reason):
    with connect_peer(record, *endpoint, kind="v") as conn:
        return json.loads(read_frame(conn)) == {"type": "refused", "reason": reason} and tls_closed(conn)


def view_closing(conn):
    return expect_frame(conn, "closing") == {"type": "closing"} and tls_closed(conn)


def check_view(b, conn, what):
    conn.sendall(frame(b'{"type":"frameShown"}'))
    heard = b.expect("view< ") == 'view< {"type":"frameShown"}'
    b.plain('{"type":"test"}', "view")
    check(what, heard and json.loads(read_frame(conn)) == {"type": "test"})


def scenario_view():
    guest = ("ef" * 8, bytes(range(32, 48)), "Host C")
    with peer_records(RECORDS + [guest]), saved_hosts():
        b = Broker()
        addr, port, code = lease_and_code(b)
        cable = (addr, port)
        with contextlib.ExitStack() as stack:
            # A held host keeps the empty lobby's deadline away until a view does.
            kept, keeper = open_peer(stack, b, RECORDS[1], cable)
            does, instance = does_until("extdisplaypeer", None)
            check("without send the advertisement has no o", does is None and instance)
            check("a view is refused while send is off", view_refused(RECORDS[0], cable, "off"))
            b.send("send on")
            check("send on: the same cable offer says o=ds", does_until("extdisplaypeer", "ds") == ("ds", instance) and
                  discovery_code(addr, port) == code)
            remember_slot, conn = remember_guest(b, addr, port, code, "New Viewer")
            with conn:
                assert b.expect("< remember ") == f"< remember name {remember_slot} New Viewer"
                b.send(f"remember accept {remember_slot}")
                saved = b.expect("< remember ", timeout=30)
                peer = expect_frame(conn, "remembered")["peer"]
                assert saved == f"< remember saved {remember_slot} {peer} New Viewer", saved
            assert b.expect("< candidate-gone ") == f"< candidate-gone {remember_slot}"
            stored = check_saved("send on", peer, "New Viewer")
            after = discovery_offer("extdisplaypeer", addr, port)
            check("send on: the cable offer has the new host's tag under the same instance and code",
                  after[:2] == (instance, code) and tag_in(after, bytes.fromhex(stored["extdisplay_psk_hex"])), repr(after))
            slot, first, lines = open_view(stack, b, RECORDS[0], cable)
            check("a view goes to the frontend with its stream after viewing, never held and never a candidate",
                  not any("candidate" in x for x in lines), str(lines))
            check_view(b, first, "a view's frames pass both ways between the viewer and its engine")
            keeper.close()
            assert b.expect("< candidate-gone ") == f"< candidate-gone {kept}"
            events = [x for x in b.during(ATTEMPT_SECONDS + 0.5) if x.startswith("< ")]
            check("an open view keeps the attempt alive past the idle deadline", not events, str(events))
            check("another host is refused while one views", view_refused(RECORDS[1], cable, "busy"))
            shown, host = open_peer(stack, b, RECORDS[0], cable)
            assert expect_frame(host, "held")["showing"] == ""
            b.choose(shown)
            check_stream(b, host)
            check_view(b, first, "the viewing host shows its own picture at the same time")

            again, second, lines = open_view(stack, b, RECORDS[0], cable)
            check("a newer view of the same host replaces the older one, whose end is reported first",
                  [x for x in lines if x.startswith("< ")][:-1] == [f"< viewer-ended {slot} replaced"], str(lines))
            check("the replaced viewer gets closing", view_closing(first))
            b.send(f"viewer-drop {slot}")  # stale: the newer view stays
            check_view(b, second, "the newer view works, and a viewer-drop of the old slot does nothing")
            b.send(f"viewer-drop {again}")
            line = b.expect("< viewer-ended ")
            check("viewer-drop ends the view: released, with closing for the viewer",
                  line == f"< viewer-ended {again} released" and view_closing(second), line)
            check_stream(b, host)

            slot, conn, _ = open_view(stack, b, guest, cable)
            # Replace the watched directory with a fully populated snapshot;
            # it must stay watched for later revocations, not just a one-time check.
            shutil.copytree(PEERS, PEERS + ".next")
            # Atomically exchange directories so there is no missing-record window.
            exchange_paths(PEERS, PEERS + ".next")
            try:
                check_view(b, conn, "view holds on directory replacement with the same record")
                os.unlink(os.path.join(PEERS, guest[0] + ".json"))
                line = b.expect("< viewer-ended ")
                check("revocation in the replacement directory ends the view", line == f"< viewer-ended {slot} unpaired" and view_closing(conn), line)
            finally:
                shutil.rmtree(PEERS + ".next")
            with connect_peer(guest, addr, port, kind="v") as conn:
                check("a forgotten host's view closes without an answer", tls_closed(conn))
            with connect_peer(guest, addr, port) as conn:
                check("a forgotten host's display auth also closes without an answer", tls_closed(conn))
            slot, conn, _ = open_view(stack, b, RECORDS[1], cable)
            b.send("send off")
            line = b.expect("< viewer-ended ")
            check("send off ends the view: off, with closing for the viewer", line == f"< viewer-ended {slot} off" and view_closing(conn), line)
            check("after send off the advertisement has no o again", does_until("extdisplaypeer", None) == (None, instance))
            check_stream(b, host)
            host.close()
            b.expect("< session-ended ")

            waiting = stack.enter_context(connect_peer(RECORDS[1], addr, port))
            held = candidate_slot(b.expect("< candidate "), "cable", RECORDS[1])
            check("a host that offers a picture is held", json.loads(read_frame(waiting)) == {"type": "held", "showing": ""})
            b.send("send on")
            slot, conn, lines = open_view(stack, b, RECORDS[0], cable)
            check("a view opens beside a held host", held != slot and not any("candidate" in x for x in lines), str(lines))
            b.send("cancel")
            lines = b.collect("< ended ")
            check("the lease's end ends the view first: peer-closed", [x for x in lines if x.startswith("< ")] ==
                  [f"< viewer-ended {slot} peer-closed", "< ended cancelled"], str(lines))
            check("the viewer sees the end", tls_closed(conn, drain=True))
        finish(b, "extdisplay0")


def scenario_now():
    """Send mode: views are held and chosen, and the changes between send off, on and now."""
    host_a, host_b = RECORDS
    guest = ("ef" * 8, bytes(range(32, 48)), "Host C")

    def answers(count):
        return [b.expect("< ") for _ in range(count)]

    with peer_records(RECORDS + [guest]):
        b = Broker()
        addr, port, code = lease_and_code(b)
        cable = (addr, port)
        with contextlib.ExitStack() as stack:
            shown, host = open_peer(stack, b, host_a, cable)
            b.choose(shown)
            # This one stays to the end, and with it the attempt.
            offer, waiting = open_peer(stack, b, host_b, cable)
            offered = f"< candidate {offer} cable {host_b[0]} {host_b[2]}"
            assert expect_frame(waiting, "held")["showing"] == host_a[2]
            _, instance = does_until("extdisplaypeer", None)
            b.send("send now")
            lines = sorted(answers(2))
            check("send now ends the session that is shown and withdraws the candidate for one",
                  lines == [f"< candidate-gone {offer}", f"< session-ended {shown} released"] and tls_closed(host, drain=True),
                  str(lines))
            check("the withdrawn host stays held", expect_frame(waiting, "held")["showing"] == "")
            does, opening = does_until("extdisplaypeer", "sn")
            check("send now: the cable offer says o=sn under an instance of this opening, and keeps its code",
                  does == "sn" and opening != instance and discovery_code(addr, port) == code, repr((does, instance, opening)))
            b.send(f"choose {offer}")  # withdrawn: must not start a session
            lines = [x for x in b.during(0.5) if x.startswith("< ")]
            check("a host that offers a picture cannot be chosen", not lines, str(lines))

            first, one = hold_view(stack, b, host_a, cable)
            second, two = hold_view(stack, b, host_b, cable)
            check("views are held and announced as candidates, also of a host that is held for its picture",
                  len({offer, first, second}) == 3)
            lines = choose_view(b, first, one, "cable", host_a)
            check("choose opens that view and says nothing else", len(lines) == 1, str(lines))
            check_view(b, one, "the chosen view's frames pass both ways")
            check("the view that waits is told who has the picture",
                  json.loads(read_frame(two)) == {"type": "held", "showing": host_a[2]})
            lines = choose_view(b, second, two, "cable", host_b)
            check("choosing another one ends the open view first, with closing",
                  lines[:-1] == [f"< viewer-ended {first} replaced"] and view_closing(one), str(lines))
            check_view(b, two, "the view chosen second works")
            back, one = hold_view(stack, b, host_a, cable, showing=host_b[2])  # the replaced viewer dials again
            for spoken in (True, False):  # it speaks; its host is forgotten
                slot, conn = hold_view(stack, b, guest, cable, showing=host_b[2])
                if spoken:
                    conn.sendall(frame(b'{"type":"hello"}'))
                else:
                    os.unlink(os.path.join(PEERS, guest[0] + ".json"))
                line = b.expect("< candidate-gone ")
                check("a held viewer that speaks before viewing is closed without an answer" if spoken else
                      "forgetting the host ends its held view, with closing",
                      line == f"< candidate-gone {slot}" and (tls_closed(conn) if spoken else view_closing(conn)), line)

            b.send("send on")
            lines = answers(2)
            check("from now to on: a view that waits is refused busy while one is open, a host held for its picture is a candidate again",
                  lines == [f"< candidate-gone {back}", offered] and
                  expect_frame(one, "refused") == {"type": "refused", "reason": "busy"} and tls_closed(one), str(lines))
            check_view(b, two, "from now to on: the open view stays")
            check("from now to on: the same offer says o=ds", does_until("extdisplaypeer", "ds") == ("ds", opening))
            b.send("send now")
            lines = answers(1)
            check("from on to now: the candidate is withdrawn", lines == [f"< candidate-gone {offer}"], str(lines))
            check_view(b, two, "from on to now: the open view stays")
            does, again = does_until("extdisplaypeer", "sn")
            check("the next opening has another instance", does == "sn" and again not in (instance, opening), repr((does, again)))
            b.send(f"viewer-drop {second}")
            line = b.expect("< viewer-ended ")
            check("viewer-drop ends the chosen view", line == f"< viewer-ended {second} released" and view_closing(two), line)

            back, one = hold_view(stack, b, host_a, cable)
            b.send("send on")
            lines = [x for x in b.collect("< viewer ") if x.startswith("< ")]
            check("from now to on with no view open: the one that waits is opened", lines ==
                  [f"< candidate-gone {back}", offered, f"< viewer {back} cable {host_a[0]} {host_a[2]} +fd"] and
                  expect_frame(one, "viewing") == {"type": "viewing"}, str(lines))
            b.send("send now")
            assert answers(1) == [f"< candidate-gone {offer}"]
            again = does_until("extdisplaypeer", "sn")[1]
            second, two = hold_view(stack, b, host_b, cable, showing=host_a[2])
            b.send("send off")
            lines = answers(3)
            check("from now to off: the open view ends with closing, one that waits is refused off",
                  lines == [f"< viewer-ended {back} off", f"< candidate-gone {second}", offered] and view_closing(one) and
                  expect_frame(two, "refused") == {"type": "refused", "reason": "off"} and tls_closed(two), str(lines))
            check("from now to off: the offer has no o", does_until("extdisplaypeer", None) == (None, again))
        finish(b, "extdisplay0")


def scenario_now_pair():
    """Send mode and a computer that is not paired: the cable's code pairs it, nothing else."""
    sh("ip", "link", "set", "dev", "extdisplay0", "up")
    sh("ip", "link", "set", "dev", "extdisplaypeer", "up")
    with saved_hosts():
        b = Broker()
        b.send("send now")
        addr, port, code = lease_and_code(b)
        does, instance = does_until("extdisplaypeer", "sn")
        check("send mode's cable offer carries the code", does == "sn", str(does))
        slot, conn = remember_guest(b, addr, port, code, "New Viewer")
        assert b.expect("< remember ") == f"< remember name {slot} New Viewer"
        b.send(f"remember decline {slot}")
        line = b.expect("< ")
        check("a declined guest is released, to dial again", line == f"< candidate-gone {slot}" and tls_closed(conn), line)
        slot, conn = remember_guest(b, addr, port, code, "New Viewer")
        assert b.expect("< remember ") == f"< remember name {slot} New Viewer"
        os.rename(PAIR_TOOL, PAIR_TOOL + ".off")
        try:
            b.send(f"remember accept {slot}")
            lines = [b.expect("< ", timeout=30) for _ in range(2)]
        finally:
            os.rename(PAIR_TOOL + ".off", PAIR_TOOL)
        check("so is one that could not be saved, after the reason", lines[0].startswith(f"< remember failed {slot} ") and
              lines[1] == f"< candidate-gone {slot}" and tls_closed(conn), str(lines))
        slot, conn = remember_guest(b, addr, port, code, "New Viewer")
        line = b.expect("< remember ")
        check("and it can be asked again when it has dialed again", line == f"< remember name {slot} New Viewer", line)
        b.send(f"choose {slot}")
        lines = [x for x in b.during(0.5) if x.startswith("< ")]
        check("but not chosen: it is no view and no session", not lines, str(lines))
        b.send(f"remember accept {slot}")
        remembered = expect_frame(conn, "remembered")
        record = (remembered["peer"], bytes.fromhex(remembered["psk"]), "New Viewer")
        conn.close()
        # At once, on the offer it knows, before that has the new host's tag.
        with connect_peer(record, addr, port, kind="v") as view:
            line = b.expect("< remember ", timeout=30)
            check("the guest is saved", line == f"< remember saved {slot} {record[0]} New Viewer", line)
            lines = sorted(b.expect("< candidate") for _ in range(2))
            new = candidate_slot(lines[0], "cable", record)
            check("it leaves as a guest and is held as a paired viewer", lines[1] == f"< candidate-gone {slot}", str(lines))
            choose_view(b, new, view, "cable", record)
            check_view(b, view, "the newly paired computer's view works on the same cable")
        b.expect("< viewer-ended ")
        after = discovery_offer("extdisplaypeer", addr, port)
        check("the cable offer has the new host's tag, under the same instance and code",
              after[:2] == (instance, code) and tag_in(after, record[1]), repr(after))
        check("nobody dials: the attempt times out", b.expect("< ended ", timeout=25) == "< ended timeout")
        _, _, other = lease_and_code(b)
        does, later = does_until("extdisplaypeer", "sn")
        check("the next attempt on the cable has a new code under the same instance",
              other != code and (does, later) == ("sn", instance), repr((does, instance, later)))
        finish(b, "extdisplay0")


def scenario_handover():
    """One broker at a time: the next one waits until the last has put everything back."""
    sh("ip", "link", "set", "dev", "extdisplay0", "up")
    sh("ip", "link", "set", "dev", "extdisplaypeer", "up")
    first = Broker()
    lease_and_code(first)
    second = Broker()
    second.send("snapshot")
    line = second.expect("< ")
    check("a second broker says that it waits, and does nothing yet", line == "< waiting" and not second.during(0.5), line)
    left = Broker()
    assert left.expect("< ") == "< waiting"
    left.p.stdin.close()
    check("a waiting broker whose frontend leaves ends at once", left.expect("exit ") == "exit 0")
    first.p.stdin.close()
    listing = second.collect("< end")
    check("once the first has ended the second answers, the cable's interface back in its place",
          any(x.startswith("< iface extdisplay0 ") for x in listing) and first.expect("exit ") == "exit 0", str(listing))
    finish(second)


def scenario_timeout():
    b = Broker()
    lease_and_code(b)
    check("no peer: the attempt times out", b.expect("< ended ", timeout=25) == "< ended timeout")
    check("a timeout with carrier keeps the lease", not home_has("extdisplay0"))
    finish(b, "extdisplay0")


def scenario_carrier():
    b = Broker()
    addr, port, code = lease_and_code(b)
    _, conn = active_session(b, addr, port, code)
    rc, text = in_session(b.pid, "ip", "link", "set", "extdisplay0", "down")
    check("the link goes down inside the session namespace", rc == 0, text)
    check("link down ends the session: ended carrier-lost",
          b.expect("< ended ", timeout=15) == "< ended carrier-lost")
    check("device returned after carrier loss", home_has("extdisplay0"))
    conn.close()
    finish(b)


def scenario_eof():
    b = Broker()
    lease_and_code(b)
    b.p.stdin.close()
    check("control EOF: the broker exits 0", b.expect("exit ", timeout=15) == "exit 0")
    check("control EOF: the device is back in the home namespace", home_has("extdisplay0"))


def scenario_protocol():
    b = Broker()
    b.send("cancel")
    b.send("snapshot")
    listing = b.collect("< end")
    check("cancel while idle gets no reply", listing[0].startswith("< iface "), str(listing))
    for command in ("bogus", "scan", "watch"):
        b.send(command)
        check(command + ": unknown command is refused", b.expect("< ") == "< error unknown command")
    b.send("pair extdisplay0")
    check("name-only pair is refused", b.expect("< ") == "< error invalid pair request")
    lease_and_code(b)
    fields = next(x.split() for x in listing if x.startswith("< iface extdisplaypeer "))
    b.send("pair " + " ".join((fields[2], fields[5], fields[6])))
    check("second pair while leased: error retry busy", b.expect("< ") == "< error retry busy")
    b.send("snapshot")
    check("scan while leased: error retry busy", b.expect("< ") == "< error retry busy")
    b.send("x" * 600)
    check("an overlong line is refused", b.expect("< ") == "< error line too long")
    b.send("cancel")
    check("cancel: ended cancelled", b.expect("< ended ") == "< ended cancelled")
    finish(b, "extdisplay0")


def mac_of(name):
    rc, text = sh("ip", "-o", "link", "show", "dev", name)
    words = text.split()
    return words[words.index("link/ether") + 1] if rc == 0 and "link/ether" in words else None


def scenario_kill():
    b = Broker()
    addr, port, code = lease_and_code(b)
    pump = pump_of(b.pid)
    _, conn = active_session(b, addr, port, code)
    records = [f for f in os.listdir(W + "/state") if f.startswith("lease-") and not f.endswith(".new")]
    check("one lease record exists while leased", len(records) == 1, str(records))
    record = W + "/state/" + records[0]
    mac = [x.split()[1] for x in open(record).read().splitlines() if x.startswith("address ")][0]
    os.kill(b.pid, 9)
    check("the broker is killed", b.expect("signal ") == "signal 9")
    b.p.stdin.close()
    conn.close()
    time.sleep(0.5)
    check("the pump dies with the broker", sh("kill", "-0", pump)[0] != 0)
    check("the leased device is gone with its namespace", not home_has("extdisplay0"))
    check("the record stays after an unclean end", os.path.exists(record))
    b2 = Broker()
    b2.send("snapshot")
    b2.collect("< end")
    time.sleep(0.3)
    b2.stderr_drain()
    check("a new broker reports the unfinished lease",
          any("did not end cleanly" in x and "not back in locachy-net yet" in x for x in b2.stderr_lines),
          " | ".join(b2.stderr_lines))
    rc, text = sh("ip", "link", "add", "extdisplay0", "address", mac, "type", "veth", "peer", "name", "extdisplaypeer")
    check("the device comes back with the same address", rc == 0, text)
    sh("ip", "link", "set", "extdisplay0", "up")
    sh("ip", "link", "set", "extdisplaypeer", "up")
    b2.send("snapshot")
    b2.collect("< end")
    time.sleep(0.3)
    b2.stderr_drain()
    check("the returned device settles the record",
          not os.path.exists(record) and any("back in locachy-net: settled" in x or "back in locachy-net" in x
                                             for x in b2.stderr_lines), " | ".join(b2.stderr_lines))
    addr2, port2, code2 = lease_and_code(b2)
    check("the device can be leased again", addr2.startswith("fe80:"), addr2)
    b2.send("cancel")
    check("cancel after the new lease", b2.expect("< ended ") == "< ended cancelled")
    finish(b2, "extdisplay0")


def scenario_watch():
    # The carrier-loss case deliberately returned an administratively down link.
    sh("ip", "link", "set", "dev", "extdisplay0", "up")
    sh("ip", "link", "set", "dev", "extdisplaypeer", "up")
    b = Broker()
    b.send("snapshot")
    listing = b.collect("< end")
    lines = [x.split() for x in listing if x.startswith("< iface ")]
    check("watch snapshots include kernel index and hardware identity", len(lines) == 2 and
          all(len(x) == 7 and int(x[5]) > 0 and ":" in x[6] for x in lines), str(listing))
    b.send("pair extdisplay0 2147483647 02:00:00:00:00:ff")
    check("stale identity cannot lease a same-name interface", b.expect("< error ").startswith("< error the selected interface changed"))
    check("stale identity leaves the interface at home", home_has("extdisplay0"))
    sh("ip", "link", "set", "extdisplaypeer", "down")
    check("carrier change is reported without manual scan", b.expect("< changed") == "< changed")
    b.send("snapshot")
    listing = b.collect("< end")
    fields = next(x.split() for x in listing if x.startswith("< iface extdisplay0 "))
    check("snapshot sees the carrier change", fields[4] == "down", str(fields))
    b.send("pair " + fields[2] + " " + fields[5] + " " + fields[6])
    progress = b.expect("< preparing ")
    check("carrier wait is explicit", progress == "< preparing extdisplay0 carrier", progress)
    started = time.monotonic()
    b.send("cancel")
    check("carrier preparation is cancellable without the old ten-second wait", b.expect("< ended ") == "< ended cancelled" and
          time.monotonic() - started < 2)
    check("cancel returns the waiting interface", home_has("extdisplay0"))
    try:
        extra = b.line(timeout=0.3)
    except TimeoutError:
        extra = None
    check("own lease return does not trigger a connection notification", extra is None, str(extra))
    # Moving a veth back resets administrative state; a real returned device
    # is brought up by NetworkManager. Model that policy before the new cable.
    sh("ip", "link", "set", "dev", "extdisplay0", "up")
    sh("ip", "link", "set", "dev", "extdisplaypeer", "up")
    check("new physical-link event is noticed after cancel", b.expect("< changed") == "< changed")
    finish(b)


def scenario_rename():
    b = Broker()
    mac = mac_of("extdisplay0")
    addr, port, code = lease_and_code(b)
    _, conn = active_session(b, addr, port, code)
    rc, text = sh("ip", "link", "add", "extdisplay0", "address", "02:00:00:00:00:99", "type", "dummy")
    check("another device takes the name in the home namespace", rc == 0, text)
    b.send("cancel")
    check("cancel with carrier keeps the lease: ended cancelled", b.expect("< ended ") == "< ended cancelled")
    conn.close()
    finish(b)
    check("the device that took the name is untouched", mac_of("extdisplay0") == "02:00:00:00:00:99", str(mac_of("extdisplay0")))
    lines = [x for x in sh("ip", "-o", "link")[1].splitlines() if mac in x]
    name = lines[0].split(":")[1].strip().split("@")[0] if len(lines) == 1 else ""
    check("release returns the leased device under a free name", len(lines) == 1 and name not in ("", "extdisplay0"), str(lines))
    check("its record is gone", not [f for f in os.listdir(W + "/state") if f.startswith("lease-")])
    sh("ip", "link", "del", "extdisplay0")
    if name:
        sh("ip", "link", "set", "dev", name, "down")
        sh("ip", "link", "set", "dev", name, "name", "extdisplay0")
        sh("ip", "link", "set", "dev", "extdisplay0", "up")


def scenario_hotplug():
    # Cable unplugged while leased (interface destroyed inside session netns),
    # then replugged with the same MAC at a different sysfs device path and
    # interface name/ifindex. Must settle any record, announce "changed", and
    # pair again on the same broker without restarting or rebooting.
    sh("ip", "link", "set", "dev", "extdisplay0", "up")
    sh("ip", "link", "set", "dev", "extdisplaypeer", "up")
    mac = mac_of("extdisplay0")
    b = Broker()
    b.send("snapshot")
    listing = b.collect("< end")
    select(b, listing=listing)
    _, _, _, addr, port = b.expect("< ready ").split()
    code = discovery_code(addr, port)
    _, conn = active_session(b, addr, port, code)
    records = [f for f in os.listdir(W + "/state") if f.startswith("lease-") and not f.endswith(".new")]
    check("hotplug: lease record written", len(records) == 1, str(records))
    record = W + "/state/" + records[0]
    # Simulate a physical USB4/Thunderbolt device with a different sysfs device
    # path before replug (e.g. a different port or dock).
    if os.path.exists(record):
        with open(record, "r+") as rf:
            body = rf.read() + "device /sys/devices/pci0000:00/0000:00:0d.2/domain0/0-0/0-1\n"
            rf.seek(0)
            rf.write(body)
            rf.truncate()
    # Cable pull destroys the thunderbolt-net interface inside the session netns.
    rc, text = in_session(b.pid, "ip", "link", "del", "extdisplay0")
    check("hotplug: leased device destroyed on cable pull", rc == 0, text)
    check("hotplug: session ends with carrier-lost", b.expect("< ended ", timeout=15) == "< ended carrier-lost")
    conn.close()
    b.send("snapshot")
    empty = b.collect("< end")
    check("hotplug: no extdisplay0 after unplug",
          not any(x.startswith("< iface extdisplay0 ") for x in empty), str(empty))
    # Replug: same MAC returns under a new interface name/ifindex and different
    # sysfs device path ("-" vs the earlier PCI path in the record if any stayed).
    rc, text = sh("ip", "link", "add", "extdisplay1", "address", mac, "type", "veth", "peer", "name", "extdisplaypeer")
    check("hotplug: device returns with same MAC and new name", rc == 0, text)
    sh("ip", "link", "set", "extdisplay1", "up")
    sh("ip", "link", "set", "extdisplaypeer", "up")
    try:
        ev = b.expect("< changed", timeout=5)
    except TimeoutError:
        ev = "timeout"
    check("hotplug: broker announces changed on replug", ev == "< changed", ev)
    b.send("snapshot")
    listing2 = b.collect("< end")
    f2 = next((x.split() for x in listing2 if x.startswith("< iface extdisplay1 ")), None)
    check("hotplug: returning interface visible with carrier up",
          f2 is not None and f2[4] == "up" and f2[6] == mac, str(listing2))
    check("hotplug: no stale lease record blocks replug", not os.path.exists(record))
    # Re-pair on the same broker without restarting it.
    def wait_lease_or_error(br, timeout=10):
        deadline = time.time() + timeout
        while True:
            left = deadline - time.time()
            if left <= 0:
                return "timeout"
            line = br.expect("< ", timeout=left)
            if line.startswith("< preparing ") or line.startswith("< host "):
                continue
            return line

    if f2 is not None:
        b.send("pair " + f2[2] + " " + f2[5] + " " + f2[6])
        reply2 = wait_lease_or_error(b, timeout=10)
        if reply2.startswith("< ready "):
            lease2 = reply2.split()
            pair_ok = len(lease2) == 5 and lease2[2] == "extdisplay1" and lease2[3].startswith("fe80:")
        else:
            lease2, pair_ok = [reply2], False
        check("hotplug: second lease succeeds without broker restart", pair_ok, str(lease2))
        if pair_ok:
            code2 = discovery_code(lease2[3], lease2[4])
            slot, conn2 = active_session(b, lease2[3], lease2[4], code2)
            with conn2:
                b.plain('{"type":"test"}')
                check("hotplug: plaintext flows after replug", expect_frame(conn2, "test") == {"type": "test"})
            check("hotplug: second session closes cleanly", b.expect("< session-ended ") == f"< session-ended {slot} peer-closed")
            b.send("cancel")
            b.expect("< ended ")
    # Also verify kill-recovery when the device returns at a different sysfs path.
    if home_has("extdisplay1"):
        sh("ip", "link", "set", "extdisplay1", "up")
        sh("ip", "link", "set", "extdisplaypeer", "up")
    b.send("snapshot")
    listing3 = b.collect("< end")
    f3 = next((x.split() for x in listing3 if x.startswith("< iface extdisplay1 ")), None)
    check("hotplug: the closed session's lease and record are kept while carrier stays",
          f3 is not None and not home_has("extdisplay1") and os.path.exists(record), str(listing3))
    if f3 is not None:
        b.send("pair " + f3[2] + " " + f3[5] + " " + f3[6])
        b.expect("< ready ")
        records = [f for f in os.listdir(W + "/state") if f.startswith("lease-") and not f.endswith(".new")]
        record = W + "/state/" + records[0] if records else ""
        if record and os.path.exists(record):
            with open(record, "r+") as rf:
                body = rf.read() + "device /sys/devices/pci0000:00/0000:00:0d.3/domain1/1-0/1-1\n"
                rf.seek(0)
                rf.write(body)
                rf.truncate()
        os.kill(b.pid, 9)
        b.expect("signal ")
        b.p.stdin.close()
        time.sleep(0.5)
        check("hotplug: record stays after unclean broker kill", bool(record) and os.path.exists(record))
        b3 = Broker()
        b3.send("snapshot")
        b3.collect("< end")
        check("hotplug: record stays while device is still absent", os.path.exists(record))
        rc, text = sh("ip", "link", "add", "extdisplay0", "address", mac, "type", "veth", "peer", "name", "extdisplaypeer")
        check("hotplug: device returns at a different sysfs path after kill", rc == 0, text)
        sh("ip", "link", "set", "extdisplay0", "up")
        sh("ip", "link", "set", "extdisplaypeer", "up")
        try:
            ev3 = b3.expect("< changed", timeout=5)
        except TimeoutError:
            ev3 = "timeout"
        check("hotplug: broker announces returning device after kill", ev3 == "< changed", ev3)
        # Note: returning link event settles stale record even before scan.
        time.sleep(0.1)
        check("hotplug: stale record settled on return before rescan", not os.path.exists(record))
        b3.send("snapshot")
        l4 = b3.collect("< end")
        f4 = next((x.split() for x in l4 if x.startswith("< iface extdisplay0 ")), None)
        if f4 is not None:
            b3.send("pair " + f4[2] + " " + f4[5] + " " + f4[6])
            reply4 = wait_lease_or_error(b3, timeout=10)
            l_ok = reply4.startswith("< ready extdisplay0 ")
            check("hotplug: pair succeeds after different-path kill recovery", l_ok, reply4)
            if l_ok:
                b3.send("cancel")
                b3.expect("< ended ")
        finish(b3)
    else:
        finish(b)


def scenario_carrier_kick():
    # Stalled carrier (peer down, link administratively UP without IFF_LOWER_UP):
    # the broker must bounce the leased link DOWN -> UP to re-trigger tbnet_open,
    # then progress automatically once carrier comes up.
    sh("ip", "link", "set", "dev", "extdisplay0", "up")
    sh("ip", "link", "set", "dev", "extdisplaypeer", "down")
    b = Broker()
    b.send("snapshot")
    listing = b.collect("< end")
    fields = next(x.split() for x in listing if x.startswith("< iface extdisplay0 "))
    check("carrier_kick: starts with carrier down", fields[4] == "down", str(fields))
    b.send("pair " + fields[2] + " " + fields[5] + " " + fields[6])
    check("carrier_kick: enters carrier wait", b.expect("< preparing ") == "< preparing extdisplay0 carrier")
    # Three bounces at 600 ms spacing (+150 ms each), then none while the peer stays silent.
    time.sleep(3.0)
    b.stderr_drain()
    bounces = [x for x in b.stderr_lines if "bouncing extdisplay0 to restart ThunderboltIP login" in x]
    check("carrier_kick: broker bounced the stalled link to restart ThunderboltIP login",
          any("(attempt 1)" in x for x in bounces), " | ".join(b.stderr_lines))
    check("carrier_kick: bounces stop after three per lease",
          len(bounces) == 3 and not any("(attempt 4)" in x for x in bounces), " | ".join(bounces))
    # Bring peer up; the next carrier event must advance to ready and advertise the code.
    sh("ip", "link", "set", "dev", "extdisplaypeer", "up")
    _, _, _, addr, port = b.expect("< ready extdisplay0 ", timeout=10).split()
    check("carrier_kick: recovers to ready once carrier returns", addr.startswith("fe80:"))
    check("carrier_kick: advertises pairing code after recovery", bool(discovery_code(addr, port)))
    b.send("cancel")
    check("carrier_kick: cancel ends cleanly", b.expect("< ended ") == "< ended cancelled")
    finish(b, "extdisplay0")
    sh("ip", "link", "set", "dev", "extdisplay0", "up")
    sh("ip", "link", "set", "dev", "extdisplaypeer", "up")


def scenario_tb_pm():
    import shutil
    import signal
    pci_dir = os.path.join(W, "tb-pci")
    bus_dir = os.path.join(W, "tb-bus")
    dev_dir = os.path.join(W, "tb-dev")
    for d in (pci_dir, bus_dir, dev_dir):
        shutil.rmtree(d, ignore_errors=True)
        os.makedirs(d, exist_ok=True)

    def mkctrl(base, rel, val):
        p = os.path.join(base, rel, "power")
        os.makedirs(p, exist_ok=True)
        f = os.path.join(p, "control")
        with open(f, "w") as fp:
            fp.write(val + "\n")
        return f

    def rd(path):
        return open(path).read().strip()

    # PCI NHI devices (real sysfs layout: symlinks into devices/)
    nhi_auto = mkctrl(dev_dir, "0000:07:00.0", "auto")
    open(os.path.join(dev_dir, "0000:07:00.0", "config"), "wb").write(b"\x86\x80\xd2\x15")
    os.symlink(os.path.join(dev_dir, "0000:07:00.0"), os.path.join(pci_dir, "0000:07:00.0"))

    nhi_on = mkctrl(dev_dir, "0000:08:00.0", "on")
    open(os.path.join(dev_dir, "0000:08:00.0", "config"), "wb").write(b"\x86\x80\xd2\x15")
    os.symlink(os.path.join(dev_dir, "0000:08:00.0"), os.path.join(pci_dir, "0000:08:00.0"))

    # Driver-dir non-device entries must be ignored.
    open(os.path.join(pci_dir, "bind"), "w").write("")
    mod_ctrl = mkctrl(pci_dir, "module", "auto")

    # Thunderbolt bus devices: host router 0-0 held; downstream 0-1 and domain0 untouched.
    host_ctrl = mkctrl(dev_dir, "0-0", "auto")
    os.symlink(os.path.join(dev_dir, "0-0"), os.path.join(bus_dir, "0-0"))
    peer_ctrl = mkctrl(dev_dir, "0-1", "auto")
    os.symlink(os.path.join(dev_dir, "0-1"), os.path.join(bus_dir, "0-1"))
    dom_ctrl = mkctrl(dev_dir, "domain0", "auto")
    os.symlink(os.path.join(dev_dir, "domain0"), os.path.join(bus_dir, "domain0"))

    try:
        b = Broker()
        # Synchronize past startup (tb_pm_hold + enter_home).
        b.send("snapshot")
        listing = b.collect("< end")
        check("tb_pm: PCI NHI in auto is held on while broker runs", rd(nhi_auto) == "on", rd(nhi_auto))
        check("tb_pm: host router 0-0 in auto is held on while broker runs", rd(host_ctrl) == "on", rd(host_ctrl))
        check("tb_pm: PCI NHI already on stays on", rd(nhi_on) == "on", rd(nhi_on))
        check("tb_pm: driver non-device entry (module) untouched", rd(mod_ctrl) == "auto", rd(mod_ctrl))
        check("tb_pm: downstream peer router 0-1 untouched", rd(peer_ctrl) == "auto", rd(peer_ctrl))
        check("tb_pm: domain0 entry untouched", rd(dom_ctrl) == "auto", rd(dom_ctrl))

        # Forking and cancelling a pump/discovery attempt must not release the hold early.
        select(b, listing=listing)
        b.expect("< ready extdisplay0 ")
        b.send("cancel")
        b.expect("< ended ")
        check("tb_pm: hold survives pump/discovery child exit",
              rd(nhi_auto) == "on" and rd(host_ctrl) == "on",
              f"nhi={rd(nhi_auto)} host={rd(host_ctrl)}")

        # Clean release restores auto for held devices and preserves user-configured on.
        finish(b)
        b.wait_exit(timeout=10)
        check("tb_pm: release restores PCI NHI to auto", rd(nhi_auto) == "auto", rd(nhi_auto))
        check("tb_pm: release restores host router 0-0 to auto", rd(host_ctrl) == "auto", rd(host_ctrl))
        check("tb_pm: release preserves pre-existing on", rd(nhi_on) == "on", rd(nhi_on))

        # Signal termination (SIGTERM) also restores auto cleanly.
        b2 = Broker()
        b2.send("snapshot")
        b2.collect("< end")
        check("tb_pm: second run holds on again",
              rd(nhi_auto) == "on" and rd(host_ctrl) == "on",
              f"nhi={rd(nhi_auto)} host={rd(host_ctrl)}")
        os.kill(b2.pid, signal.SIGTERM)
        ex = b2.expect("exit ", timeout=10)
        b2.p.stdin.close()
        b2.wait_exit(timeout=10)
        check("tb_pm: SIGTERM exits cleanly", ex == "exit 0", ex)
        check("tb_pm: SIGTERM restores PCI NHI to auto", rd(nhi_auto) == "auto", rd(nhi_auto))
        check("tb_pm: SIGTERM restores host router 0-0 to auto", rd(host_ctrl) == "auto", rd(host_ctrl))
        check("tb_pm: SIGTERM preserves pre-existing on", rd(nhi_on) == "on", rd(nhi_on))
    finally:
        for d in (pci_dir, bus_dir, dev_dir):
            shutil.rmtree(d, ignore_errors=True)


def remember_guest(b, addr, port, code, answer):
    """A cable session-code guest, held, asked to be remembered; it answers with ANSWER."""
    conn = tls_connect(addr, port, decode_code(code))
    words = b.expect("< candidate ").split()
    assert words[3:] == ["cable", "session"], words
    slot = int(words[2])
    assert json.loads(read_frame(conn))["type"] == "held"
    b.send(f"remember {slot}")
    assert expect_frame(conn, "remember") == {"type": "remember"}
    conn.sendall(frame(json.dumps({"type": "remember-name", "name": answer}, separators=(",", ":")).encode()))
    return slot, conn


def scenario_remember():
    # A device moved back home comes back administratively down (scenario_watch).
    sh("ip", "link", "set", "dev", "extdisplay0", "up")
    sh("ip", "link", "set", "dev", "extdisplaypeer", "up")
    with saved_hosts():
        b = Broker()
        addr, port, code = lease_and_code(b)
        slot, conn = remember_guest(b, addr, port, code, "Cable Guest")
        line = b.expect("< remember ")
        check("remember asks the held session guest, whose name reaches the frontend",
              line == f"< remember name {slot} Cable Guest", line)
        b.send(f"remember accept {slot}")
        saved = b.expect("< remember ", timeout=30).split()
        peer = saved[4] if len(saved) >= 7 else ""
        check("accept saves the guest: remember saved SLOT PEERID NAME",
              saved[:4] == ["<", "remember", "saved", str(slot)] and saved[5:] == ["Cable", "Guest"], str(saved))
        stored = check_saved("remember", peer, "Cable Guest")
        with open(os.path.join(os.path.dirname(PEERS), "host.json")) as fp:
            host = json.load(fp)["host_id"]
        remembered = expect_frame(conn, "remembered")
        check("the guest receives remembered: the stored host id, peer id and PSK, and the receiver's name",
              remembered == {"type": "remembered", "host": host, "peer": peer, "psk": stored["extdisplay_psk_hex"],
                             "name": RECEIVER_NAME}, str(remembered))
        b.choose(slot)
        b.plain('{"type":"hello"}')
        check("the remembered connection stays a session-code connection and is shown as usual",
              expect_frame(conn, "hello") == {"type": "hello"})
        conn.close()
        b.expect("< session-ended ")
        # The pump learned the saved host with live peers: it is a paired host at once.
        with connect_peer((peer, bytes.fromhex(stored["extdisplay_psk_hex"]), "Cable Guest"), addr, port):
            line = b.expect("< candidate ")
            check("the remembered host authenticates with its paired identity in the same attempt",
                  line.split()[3:] == ["cable", peer, "Cable", "Guest"], line)
            again = int(line.split()[2])
            b.send(f"remember {again}")
            line = b.expect("< remember ")
            check("a paired host is not remembered again, with the reason",
                  line == f"< remember failed {again} only a new host on the cable can be remembered", line)
        b.expect("< candidate-gone ")
        slot, conn = remember_guest(b, addr, port, code, "Declined Guest")
        line = b.expect("< remember ")
        check("a second guest's name reaches the frontend", line == f"< remember name {slot} Declined Guest", line)
        b.send(f"remember decline {slot}")
        b.choose(slot)
        b.plain('{"type":"hello"}')
        check("a declined guest gets no further frame and is shown as usual", expect_frame(conn, "hello") == {"type": "hello"})
        rc, listed = pair_store("list", "--json")
        check("nothing is saved for a declined guest",
              rc == 0 and not any(x["name"] == "Declined Guest" for x in json.loads(listed)), listed)
        conn.close()
        b.expect("< session-ended ")
        slot, conn = remember_guest(b, addr, port, code, "")
        line = b.expect("< remember ")
        check("a guest that cannot store a credential gets remember failed with the reason",
              line == f"< remember failed {slot} the host cannot store a pairing", line)
        b.send(f"remember {slot}")
        line = b.expect("< remember ")
        check("a second remember on one connection is answered, with the reason", line ==
              f"< remember failed {slot} it was asked already, and can be again once it reconnects", line)
        conn.close()
        b.expect("< candidate-gone ")
        b.send("cancel")
        check("the remember checks end with the attempt: ended cancelled", b.expect("< ended ") == "< ended cancelled")
        finish(b, "extdisplay0")


def rc_conf(enabled, tor=False, rename=False):
    path = W + "/rc.conf"
    target = path + ".new" if rename else path
    value = "tor-client" if tor else ""
    with open(target, "w") as fp:
        fp.write(f'extdisplay_lan="{int(enabled)}"\nservice_tor="{value}"\n')
    if rename:
        os.replace(target, path)


def lan_nft():
    elements = []
    for proto in ("tcp", "udp"):
        text = run("nft", "-j", "-n", "list", "set", "inet", "locachy-filter", "extdisplay_lan_" + proto)
        entry = next(x["set"] for x in json.loads(text)["nftables"] if "set" in x)
        elements.append(entry.get("elem", []))
    return elements


def check_lan_firewall(name, opened):
    sets = lan_nft()
    expected = [[("lan0", LAN_ADDR, int(PORT))], [("lan0", int(MDNS_PORT))]] if opened else [[], []]
    actual = [[tuple(item["elem"]["val"]["concat"]) for item in items] for items in sets]
    check(name, actual == expected, str(sets))


def lan_listening(b):
    lines = b.collect("< lan ", timeout=12)
    assert lines[-1] == "< lan listening lan0", lines
    return lines


def lan_offer(seconds=5):
    return discovery_offer("lanpeer", LAN_ADDR, PORT, seconds)


def tag_in(offer, psk):
    """Whether the offer (discovery_offer) names the host that has this key."""
    tag = hmac.digest(psk, b"locachy-extdisplay-tag" + bytes.fromhex(offer[2]), "sha256")[:8].hex()
    return tag in [offer[3][i:i + 16] for i in range(0, len(offer[3]), 16)]


def lan_interface(stack, name, address):
    """One more LAN interface on the segment, for as long as the stack."""
    # The same address for the same interface name in every scenario: the peer may still know the last one's.
    mac = "02:00:00:00:00:" + address.rsplit(":", 1)[1].zfill(4)[-2:]
    run("ip", "link", "add", "link", "lanlink", "name", name, "address", mac, "type", "macvlan", "mode", "bridge")
    stack.callback(sh, "ip", "link", "del", name)
    run("ip", "link", "set", "dev", name, "addrgenmode", "none")
    run("ip", "link", "set", "dev", name, "up")
    run("ip", "-6", "address", "add", address + "/64", "dev", name, "nodad")


def check_stream(b, conn):
    b.plain('{"type":"test"}')
    check("chosen peer still receives control frames", expect_frame(conn, "test") == {"type": "test"})
    conn.sendall(b"from-host")
    check("chosen peer still reaches the frontend", b.expect("plain< ") == "plain< from-host")


def scenario_lan_listen():
    with peer_records(RECORDS), contextlib.ExitStack() as stack:
        b = Broker()
        b.send("lan start")
        lines = lan_listening(b)
        check("LAN-only readiness names just the qualifying interface", not any(x.startswith("< ready ") for x in lines), str(lines))
        check("paired host names precede LAN readiness, with no code host", sorted(x for x in lines if x.startswith("< host ")) ==
              sorted("< host peer " + name for _, _, name in RECORDS), str(lines))
        check_lan_firewall("LAN TCP and mDNS firewall elements exist at readiness", True)
        instance, code, nonce, tags, pair = lan_offer()
        expected = {hmac.digest(key, b"locachy-extdisplay-tag" + bytes.fromhex(nonce), "sha256")[:8].hex()
                    for _, key, _ in RECORDS}
        check("scoped DNS-SD carries pv=4, exactly the paired tags, and no code or pairing",
              instance.startswith("LOCachy-") and code == "-" and pair is None and len(tags) == 16 * len(RECORDS) and
              {tags[i:i + 16] for i in range(0, len(tags), 16)} == expected, repr((instance, code, nonce, tags, pair)))
        _, peer = open_peer(stack, b, RECORDS[0])
        check("LAN pump holds a paired peer", json.loads(read_frame(peer)) == {"type": "held", "showing": ""})
        b.stderr_drain()
        check("LAN pump starts in a loopback-only namespace",
              any("pump probe netns=loopback-only" in x for x in b.stderr_lines), " | ".join(b.stderr_lines))
        # Put a real accepted code on the cable while trying it against LAN.
        _, _, cable_code = lease_and_code(b)
        try:
            tls_connect(LAN_ADDR, PORT, decode_code(cable_code), iface="lanpeer").close()
        except (ssl.SSLError, ConnectionError):
            refused = True
        else:
            refused = False
        check("LAN TLS rejects the current cable session identity and key", refused)
        # A sender with a ULA or SLAAC address next to its link-local one:
        # Avahi sources its multicast queries from that address, so discovery
        # must still answer, while a TCP dial from it stays dropped.
        enter = ("nsenter", "--net=" + sender_ns, "--")
        source = LAN_GLOBAL_SOURCE + "/64"
        route = LAN_GLOBAL_SOURCE + "/128"
        with contextlib.ExitStack() as cleanup:
            run(*enter, "ip", "-6", "address", "add", source, "dev", "lanpeer", "nodad")
            cleanup.callback(run, *enter, "ip", "-6", "address", "del", source, "dev", "lanpeer")
            run("ip", "-6", "route", "add", route, "dev", "lan0")
            cleanup.callback(run, "ip", "-6", "route", "del", route, "dev", "lan0")
            try:
                raw_connect(LAN_ADDR, PORT, LAN_GLOBAL_SOURCE, "lanpeer").close()
            except TimeoutError:
                filtered = True
            else:
                filtered = False
            try:
                again = lan_offer()[0] == instance
            except RuntimeError as e:
                again, why = False, str(e)
            else:
                why = ""
        check("production firewall drops a non-link-local source on LAN", filtered)
        check("LAN discovery answers a same-link query sourced from a global address", again, why)
        # Prove the LAN path is still reachable after the negative dial.
        with raw_connect(LAN_ADDR, PORT, iface="lanpeer"):
            pass
        check("neither refused connection is announced as a candidate",
              not any(x.startswith("< candidate ") for x in b.during(0.3)))
        finish(b, "extdisplay0")
        check_lan_firewall("release flushes both LAN firewall sets", False)


def scenario_lan_wireless():
    """A second LAN interface on the same segment, lan1, which the test build's
    stand-in for the sysfs wireless marks calls wireless; one paired host on
    both is one candidate on its better link, lan0."""
    shutil.rmtree(WIRELESS_SYSFS, ignore_errors=True)
    phy = os.path.join(WIRELESS_SYSFS, "lan1", "phy80211")
    with peer_records(RECORDS), contextlib.ExitStack() as stack:
        stack.callback(shutil.rmtree, WIRELESS_SYSFS, True)
        os.makedirs(os.path.join(WIRELESS_SYSFS, "phy0"))
        os.makedirs(os.path.dirname(phy))
        os.symlink("../phy0", phy)
        # The cable's interface is marked too: its advertisement never asks.
        os.makedirs(os.path.join(WIRELESS_SYSFS, "extdisplay0", "wireless"))
        lan_interface(stack, "lan1", LAN_WIRELESS_ADDR)
        b = Broker()
        b.send("lan start")
        lines = b.collect("< lan ", timeout=12)
        check("both LAN interfaces on the segment listen", lines[-1] == "< lan listening lan0 lan1", str(lines))
        # A host held on lan0 for the whole scenario keeps the idle deadline
        # (and with it offer rotation and the cable timeout) disarmed.
        _, keeper = open_peer(stack, b, RECORDS[1])
        assert expect_frame(keeper, "held") == {"type": "held", "showing": ""}
        sets = lan_nft()
        actual = [sorted(tuple(item["elem"]["val"]["concat"]) for item in items) for items in sets]
        check("the firewall opens both LAN interfaces",
              actual == [[("lan0", LAN_ADDR, int(PORT)), ("lan1", LAN_WIRELESS_ADDR, int(PORT))],
                         [("lan0", int(MDNS_PORT)), ("lan1", int(MDNS_PORT))]], str(sets))

        def check_publications(mark):
            found = publications("lanpeer")
            wired = [x for x in found if x["address"] == LAN_ADDR]
            wireless = [x for x in found if x["address"] == LAN_WIRELESS_ADDR]
            ok = len(found) == 2 and len(wired) == 1 and len(wireless) == 1
            if ok:
                wired, wireless = wired[0], wireless[0]
                ok = (not wired["wireless"] and wireless["wireless"] and wired["instance"] != wireless["instance"] and
                      wired["code"] == wireless["code"] == "-" and
                      (wired["nonce"], wired["tags"]) == (wireless["nonce"], wireless["tags"]))
            check(f"{mark}: on one segment the wired interface publishes without w and the wireless one with w=1, "
                  "each under its own instance, with the same nonce and tags and no code", ok, repr(found))
            return (wired["instance"], wireless["instance"]) if ok else None

        first = check_publications("phy80211 mark")
        record = RECORDS[0]
        # One host, ranked cable > wired > wireless, as the sender moves it.
        with contextlib.ExitStack() as peers:
            wireless = peers.enter_context(connect_peer(record, LAN_WIRELESS_ADDR, PORT, iface="lanpeer"))
            held = candidate_slot(b.expect("< candidate "), "wlan", record)
            check("a paired host reaches the receiver at the wireless interface's address, announced as wlan",
                  expect_frame(wireless, "held") == {"type": "held", "showing": ""})
            again = peers.enter_context(connect_peer(record, LAN_WIRELESS_ADDR, PORT, iface="lanpeer"))
            lines = b.collect("< candidate ")
            check("the same host connecting again on the same interface takes its held slot's place",
                  [x for x in lines if x.startswith("< candidate")] == [f"< candidate-gone {held}", lines[-1]] and
                  tls_closed(wireless), str(lines))
            wireless, held = again, candidate_slot(lines[-1], "wlan", record)
            assert expect_frame(wireless, "held")["showing"] == ""
            wired = peers.enter_context(connect_peer(record, LAN_ADDR, PORT, iface="lanpeer"))
            lines = b.collect("< candidate ")
            better = candidate_slot(lines[-1], "lan", record)
            check("the same host's held wireless slot is removed before its wired candidate",
                  [x for x in lines if x.startswith("< candidate")] == [f"< candidate-gone {held}", lines[-1]], str(lines))
            check("the superseded wireless connection closes without a frame", tls_closed(wireless))
            assert expect_frame(wired, "held")["showing"] == ""
            with connect_peer(record, LAN_WIRELESS_ADDR, PORT, iface="lanpeer") as redundant:
                check("a wireless auth from a host held on the wired interface is dropped", tls_closed(redundant))
            check("the dropped wireless auth publishes no candidate",
                  not any(x.startswith("< candidate ") for x in b.during(0.3)))
            wired.close()
            assert b.expect("< candidate-gone ") == f"< candidate-gone {better}"
        with contextlib.ExitStack() as peers:
            before = peers.enter_context(connect_peer(record, LAN_WIRELESS_ADDR, PORT, iface="lanpeer"))
            shown = candidate_slot(b.expect("< candidate "), "wlan", record)
            b.choose(shown)
            wireless = peers.enter_context(connect_peer(record, LAN_WIRELESS_ADDR, PORT, iface="lanpeer"))
            active = candidate_slot(b.expect("< candidate "), "wlan", record)
            lines = b.choose(active)
            check("a shown host connecting again on the same interface keeps its session until its new slot is chosen",
                  [x for x in lines if x.startswith(("< session-ended ", "< paired"))] ==
                  [f"< session-ended {shown} replaced", "< paired +fd"] and
                  expect_frame(before, "held")["showing"] == "" and
                  expect_frame(before, "replaced") == {"type": "replaced", "by": record[2]} and tls_closed(before), str(lines))
            wired = peers.enter_context(connect_peer(record, LAN_ADDR, PORT, iface="lanpeer"))
            better = candidate_slot(b.expect("< candidate "), "lan", record)
            check("a host shown over the wireless interface keeps its session while its wired candidate is announced",
                  not any(x.startswith("< session-ended ") for x in b.during(0.3)))
            lines = b.choose(better)
            check("choosing the same host's wired slot reports replaced before the new fd",
                  [x for x in lines if x.startswith(("< session-ended ", "< paired"))] ==
                  [f"< session-ended {active} replaced", "< paired +fd"], str(lines))
            check("the wireless connection receives replaced and closes",
                  expect_frame(wireless, "replaced") == {"type": "replaced", "by": record[2]} and tls_closed(wireless))
            check_stream(b, wired)
            wired.close()
            assert b.expect("< session-ended ") == f"< session-ended {better} peer-closed"
        # The other kernel mark, read when lan1 leaves and rejoins the set.
        os.unlink(phy)
        os.mkdir(os.path.join(WIRELESS_SYSFS, "lan1", "wireless"))
        run("ip", "-6", "address", "del", LAN_WIRELESS_ADDR + "/64", "dev", "lan1")
        lines = b.collect("< lan ", timeout=12)
        check("lan1 without its address leaves the listening set", lines[-1] == "< lan listening lan0", str(lines))
        run("ip", "-6", "address", "add", LAN_WIRELESS_ADDR + "/64", "dev", "lan1", "nodad")
        lines = b.collect("< lan ", timeout=12)
        check("lan1 with its address back rejoins the set", lines[-1] == "< lan listening lan0 lan1", str(lines))
        second = check_publications("wireless mark")
        check("restarting the advertiser keeps both instance names", first and second == first, repr((first, second)))
        addr, _, _ = lease_and_code(b)
        cable = publications("extdisplaypeer")
        check("the cable advertisement never carries w, even on an interface with a wireless mark",
              len(cable) == 1 and cable[0]["address"] == addr and cable[0]["code"] != "-" and not cable[0]["wireless"],
              repr(cable))
        finish(b, "extdisplay0")


def scenario_lan_cable():
    record = RECORDS[0]
    with peer_records([record]), contextlib.ExitStack() as stack:
        b = Broker()
        b.send("lan start")
        lan_listening(b)
        active, first = open_peer(stack, b, record)
        b.choose(active)
        pump = pump_of(b.pid)
        addr, port, _ = lease_and_code(b)
        check_stream(b,first)
        rc, detail = in_session(b.pid, "ip", "link", "set", "dev", "extdisplay0", "down")
        assert rc == 0, detail
        lines = b.collect("< ended ", timeout=15)
        check("cable carrier loss ends only the cable, before the LAN continues",
              lines[-1] == "< ended carrier-lost" and not any(x.startswith("< session-ended ") for x in lines), str(lines))
        check("adding and losing the cable does not replace the LAN pump", pump is not None and pump_of(b.pid) == pump)
        check_stream(b,first)
        first.close()
        assert b.expect("< session-ended ") == f"< session-ended {active} peer-closed"

        run("ip", "link", "set", "dev", "extdisplay0", "up")
        held, lan = open_peer(stack, b, record)
        assert expect_frame(lan, "held") == {"type": "held", "showing": ""}
        addr, port, _ = lease_and_code(b)
        cable = stack.enter_context(connect_peer(record, addr, port))
        lines = b.collect("< candidate ")
        candidate_slot(lines[-1], "cable", record)
        check("same peer's held LAN slot is removed before its cable candidate",
              [x for x in lines if x.startswith("< candidate")] == [f"< candidate-gone {held}", lines[-1]], str(lines))
        check("superseded held LAN peer gets no replacement frame", tls_closed(lan))
        assert expect_frame(cable, "held")["showing"] == ""
        with connect_peer(record, LAN_ADDR, PORT, iface="lanpeer") as redundant:
            check("LAN auth from a peer already held on cable is dropped", tls_closed(redundant))
        check("the dropped LAN auth publishes no candidate", not any(x.startswith("< candidate ") for x in b.during(0.3)))
        cable.close()
        assert b.expect("< candidate-gone ") == f"< candidate-gone {lines[-1].split()[2]}"

        active, lan = open_peer(stack, b, record)
        b.choose(active)
        cable_slot, cable = open_peer(stack, b, record, (addr, port))
        lines = b.choose(cable_slot)
        check("same-host cable takeover reports replaced before the new fd",
              [x for x in lines if x.startswith(("< session-ended ", "< paired"))] ==
              [f"< session-ended {active} replaced", "< paired +fd"], str(lines))
        check("old LAN peer receives replaced and closes",
              expect_frame(lan, "replaced") == {"type": "replaced", "by": record[2]} and tls_closed(lan))
        check_stream(b,cable)
        with connect_peer(record, LAN_ADDR, PORT, iface="lanpeer") as redundant:
            check("LAN auth from a peer active on cable is dropped", tls_closed(redundant))
        check("the dropped LAN auth again publishes no candidate", not any(x.startswith("< candidate ") for x in b.during(0.3)))
        # The lobby still has LAN, so even a cable-only cancel orders its slot
        # removal before the source event.
        b.send("cancel")
        lines = b.collect("< ended ")
        check("cable-only cancel reports its active slot before ended",
              [x for x in lines if x.startswith(("< session-ended ", "< ended "))] ==
              [f"< session-ended {cable_slot} peer-closed", "< ended cancelled"], str(lines))
        with connect_peer(record, LAN_ADDR, PORT, iface="lanpeer") as lan_again:
            candidate_slot(b.expect("< candidate "), "lan", record)
            check("LAN keeps accepting paired peers after cancel", expect_frame(lan_again, "held")["showing"] == "")
        finish(b, "extdisplay0")


def scenario_lan_view():
    with peer_records(RECORDS), contextlib.ExitStack() as stack:
        b = Broker()
        for command in ("send on", "lan start"):
            b.send(command)
        lan_listening(b)
        does, instance = does_until("lanpeer", "ds")
        check("the LAN offer says o=ds for a computer that does both", does == "ds", str(does))
        slot, conn, _ = open_view(stack, b, RECORDS[0])
        check_view(b, conn, "a view works over the LAN, on link lan")
        b.send("send now")
        does, opening = does_until("lanpeer", "sn")
        check("send now renews the LAN offer silently", does == "sn" and opening != instance, repr((does, instance, opening)))
        check_view(b, conn, "publishing the offer again leaves the view alone")
        b.send("lan stop")
        lines = b.collect("< lan ")
        check("lan stop ends the view before lan off",
              [x for x in lines if x.startswith("< ")] == [f"< viewer-ended {slot} peer-closed", "< lan off"], str(lines))
        check("the viewer sees the LAN end", tls_closed(conn, drain=True))
        finish(b)


def scenario_lan_now():
    """Send mode over the network with the option off: wired interfaces only. lan1 is a wireless one."""
    host_a, host_b = RECORDS
    rc_conf(False)
    shutil.rmtree(WIRELESS_SYSFS, ignore_errors=True)
    with peer_records(RECORDS), saved_hosts(), contextlib.ExitStack() as stack:
        stack.callback(shutil.rmtree, WIRELESS_SYSFS, True)
        os.makedirs(os.path.join(WIRELESS_SYSFS, "lan1", "wireless"))
        lan_interface(stack, "lan1", LAN_WIRELESS_ADDR)
        b = Broker()
        b.send("send now")
        b.send("lan start wired")
        lan_listening(b)
        check_lan_firewall("lan start wired with the option off opens the wired interface, not the wireless one", True)
        instance = lan_offer()[0]
        slot, conn = hold_view(stack, b, host_a)
        choose_view(b, slot, conn, "lan", host_a)
        check_view(b, conn, "a chosen view works over a wired network with the option off")
        rc_conf(True, rename=True)
        lines = b.collect("< lan ", timeout=12)
        check("the option switched on adds the wireless interface, live", lines[-1] == "< lan listening lan0 lan1", str(lines))
        found = {x["address"]: x["instance"] for x in publications("lanpeer")}
        mark, _, token = instance.partition("-")
        check("every interface publishes this opening's instance, the wireless one its complement",
              found == {LAN_ADDR: instance, LAN_WIRELESS_ADDR: mark + "-" + bytes(0xff - x for x in bytes.fromhex(token)).hex()},
              repr((instance, found)))
        wireless = stack.enter_context(connect_peer(host_b, LAN_WIRELESS_ADDR, PORT, iface="lanpeer", kind="v"))
        held = candidate_slot(b.expect("< candidate "), "wlan", host_b)
        rc_conf(False)
        lines = b.collect("< lan ", timeout=12)
        check("the option switched off removes it and the view that waits there",
              lines == [f"< candidate-gone {held}", "< lan listening lan0"] and tls_closed(wireless, drain=True), str(lines))
        check_view(b, conn, "the view over the wired interface goes on through both")

        rc_conf(False, tor=True)
        lines = [x for x in b.collect("< lan ", timeout=12) if x.startswith("< ")]
        check("full-system Tor ends the view and the wired network too",
              lines == [f"< viewer-ended {slot} peer-closed", "< lan refused tor"], str(lines))
        check_lan_firewall("refused for Tor, no interface is open", False)
        rc_conf(False)
        lan_listening(b)
        before = lan_offer()
        events = b.during(ATTEMPT_SECONDS + 0.5)
        after = lan_offer()
        check("the offer that comes back, and the one after an idle rotation, keep the instance", not events and
              before[0] == after[0] == instance and before[2] != after[2], repr((instance, events, before, after)))

        run("ip", "-6", "address", "del", LAN_ADDR + "/64", "dev", "lan0")
        line = b.expect("< lan ", timeout=12)
        b.send("pair open")
        why = b.expect("< pair ")
        check("without a wired network it waits, and pair open says what is missing", line == "< lan waiting" and why ==
              "< pair failed not listening on the local network: no wired network with IPv6 is available, "
              "and wireless ones are not allowed", line + " " + why)
        run("ip", "-6", "address", "add", LAN_ADDR + "/64", "dev", "lan0", "nodad")
        lan_listening(b)
        if os.path.exists(SENDER):
            pairing = pair_sender("New Viewer", open_window(b, published=True))
            line = b.expect("< pair ", timeout=20)
            b.send("pair accept")
            saved = b.expect("< pair ", timeout=30).split()
            rc, text = end_sender(pairing)
            check("a new computer pairs by code in send mode", line == "< pair name New Viewer" and rc == 0 and
                  saved[:3] == ["<", "pair", "saved"], f"{line} {saved} sender rc={rc}: {text}")
            with open(os.path.join(PEERS, saved[3] + ".json")) as fp:
                record = (saved[3], bytes.fromhex(json.load(fp)["extdisplay_psk_hex"]), "New Viewer")
            slot, conn = hold_view(stack, b, record)
            choose_view(b, slot, conn, "lan", record)
            check_view(b, conn, "and its view works at once")
            offer = lan_offer_until(lambda x: x[4] is None and tag_in(x, record[1]), "the new host's tag")
            check("pairing renews the offer under the same instance", offer[0] == instance, repr((instance, offer)))
        else:
            print("SKIP: lan_now: pairing by code: the Linux sender was not built", flush=True)
        finish(b)


def scenario_lan_wired():
    """As many wireless interfaces as there are listeners, all before the one wired interface."""
    rc_conf(False)
    shutil.rmtree(WIRELESS_SYSFS, ignore_errors=True)
    with contextlib.ExitStack() as stack:
        stack.callback(shutil.rmtree, WIRELESS_SYSFS, True)
        os.makedirs(os.path.join(WIRELESS_SYSFS, "lan0", "wireless"))
        for i in range(1, 4):
            os.makedirs(os.path.join(WIRELESS_SYSFS, f"radio{i}", "wireless"))
            lan_interface(stack, f"radio{i}", f"fe80::11{i}")
        lan_interface(stack, "wired0", "fe80::120")
        b = Broker()
        b.send("lan start wired")
        line = b.expect("< lan ", timeout=12)
        check("wireless interfaces that are not wanted take no listener from a wired one", line == "< lan listening wired0", line)
        finish(b)


def check_lan_removal(b, state, active, held):
    lines = b.collect("< lan ", timeout=12)
    removals = [x for x in lines[:-1] if x.startswith(("< session-ended ", "< candidate-gone "))]
    check(f"LAN removal reports held and active slots before {state}",
          lines[-1] == "< " + state and sorted(removals) ==
          sorted([f"< session-ended {active} peer-closed", f"< candidate-gone {held}"]), str(lines))
    check_lan_firewall(f"{state} is reported only after both sets are flushed", False)


def lan_lobby(stack, b):
    active, shown = open_peer(stack, b, RECORDS[0])
    assert expect_frame(shown, "held")["showing"] == ""
    b.choose(active)
    held, waiting = open_peer(stack, b, RECORDS[1])
    assert expect_frame(waiting, "held")["showing"] == RECORDS[0][2]
    return active, shown, held, waiting


def scenario_lan_iface():
    with peer_records(RECORDS), contextlib.ExitStack() as stack:
        b = Broker()
        b.send("lan start")
        lan_listening(b)
        active, shown, held, waiting = lan_lobby(stack, b)
        lease_and_code(b)
        run("ip", "-6", "address", "del", LAN_ADDR + "/64", "dev", "lan0")
        check_lan_removal(b, "lan waiting", active, held)
        run("ip", "-6", "address", "add", LAN_ADDR + "/64", "dev", "lan0", "nodad")
        lan_listening(b)
        check_lan_firewall("restoring the LAN address restores both sets", True)
        # Address removal can suppress the original FIN. Probe the old TCP
        # connections after restoring the address to detect a reset as well.
        shown_closed = tls_closed(shown, drain=True, probe=b'{"type":"release"}')
        waiting_closed = tls_closed(waiting, drain=True, probe=b'{"type":"request"}')
        check("address loss closes the active and held LAN connections", shown_closed and waiting_closed,
              f"active closed={shown_closed}; held closed={waiting_closed}")
        finish(b, "extdisplay0")


def scenario_lan_tor():
    rc_conf(True, tor=True)
    with peer_records(RECORDS), contextlib.ExitStack() as stack:
        b = Broker()
        b.send("lan start")
        check("configured Tor refuses LAN at start", b.expect("< lan ") == "< lan refused tor")
        check_lan_firewall("initial Tor refusal leaves both sets empty", False)
        rc_conf(True)
        lan_listening(b)
        active, shown, held, waiting = lan_lobby(stack, b)
        lease_and_code(b)
        rc_conf(True, tor=True)
        check_lan_removal(b, "lan refused tor", active, held)
        shown_closed = tls_closed(shown, drain=True)
        waiting_closed = tls_closed(waiting, drain=True)
        check("Tor teardown closes the active and held LAN connections", shown_closed and waiting_closed,
              f"active closed={shown_closed}; held closed={waiting_closed}")
        rc_conf(True, rename=True)
        lan_listening(b)
        check_lan_firewall("disabling configured Tor resumes LAN without a new command", True)
        # No rc.conf, link, address, or frontend trigger accompanies this table.
        run("nft", "add", "table", "inet", "locachy-tor")
        try:
            check("refresh detects even an empty runtime Tor table",
                  b.expect("< lan ", timeout=REFRESH_MS / 1000 + 5) == "< lan refused tor")
            check_lan_firewall("runtime Tor refusal flushes both sets", False)
        finally:
            run("nft", "delete", "table", "inet", "locachy-tor")
        # REFUSED has no timer. A configuration event rechecks the now-absent table.
        rc_conf(True, rename=True)
        lan_listening(b)
        check_lan_firewall("LAN resumes after a policy event with the runtime table gone", True)
        finish(b, "extdisplay0")


def scenario_lan_kill():
    def crash():
        b = Broker()
        b.send("lan start")
        lan_listening(b)
        check_lan_firewall("broker opens both sets before its unclean exit", True)
        os.kill(b.pid, signal.SIGKILL)
        check("LAN broker was killed", b.expect("signal ") == f"signal {signal.SIGKILL}")
        b.p.stdin.close()
        return lan_nft()

    entries = crash()
    remaining = [x["elem"].get("expires", 0) for items in entries for x in items]
    check("unclean exit leaves both elements with an expiry", len(remaining) == 2 and all(t > 0 for t in remaining), str(entries))
    until = time.monotonic() + 62  # real 60-second element lifetime plus observation slack
    while time.monotonic() < until and any(lan_nft()):
        time.sleep(1)
    check_lan_firewall("both elements expire within the timeout with no broker to clean up", False)
    entries = crash()
    check("stale elements exist before the subsequent broker starts", all(entries), str(entries))
    b = Broker()
    b.send("snapshot")
    b.collect("< end")
    check_lan_firewall("new broker flushes stale elements before answering snapshot", False)
    finish(b)


def scenario_lan_rotate():
    with peer_records(RECORDS), contextlib.ExitStack() as stack:
        b = Broker()
        b.send("lan start")
        lan_listening(b)
        first = lan_offer()
        slot, peer = open_peer(stack, b, RECORDS[0])
        assert expect_frame(peer, "held")["showing"] == ""
        events = b.during(ATTEMPT_SECONDS + 0.5)
        check("a held LAN slot blocks offer rotation past the idle deadline",
              not events and lan_offer() == first, str(events))
        peer.close()
        assert b.expect("< candidate-gone ") == f"< candidate-gone {slot}"
        events = b.during(ATTEMPT_SECONDS + 0.5)
        second = lan_offer()
        check("LAN silently rotates to a new DNS-SD instance and nonce when idle",
              not events and first[0] and second[0] and second[0] != first[0] and second[2] != first[2],
              repr((events, first, second)))
        open_peer(stack, b, RECORDS[0])
        finish(b)


def scenario_lan_setting():
    rc_conf(False)
    b = Broker()
    b.send("lan start")
    check("LAN setting defaults to off in the test configuration", b.expect("< lan ") == "< lan off")
    rc_conf(True, rename=True)
    lan_listening(b)
    check_lan_firewall("enabling LAN live opens both firewall sets", True)
    rc_conf(False)
    check("disabling LAN live reports off", b.expect("< lan ") == "< lan off")
    check_lan_firewall("setting off flushes both sets", False)
    rc_conf(True)
    lan_listening(b)
    for text in ("lan stop tears down active LAN", "lan stop acknowledges off even when already off"):
        b.send("lan stop")
        check(text, b.expect("< lan ") == "< lan off")
    rc_conf(False, rename=True)
    rc_conf(True)
    events = b.during(REFRESH_MS / 1000 + 3)
    check("after stop, changing the setting does not restart LAN",
          not any(x.startswith("< lan ") for x in events), str(events))
    check_lan_firewall("LAN stays closed after a setting toggle following stop", False)
    b.send("lan start")
    lan_listening(b)
    check_lan_firewall("explicit lan start resumes after stop", True)
    b.p.stdin.close()
    check("LAN broker exits cleanly on control EOF", b.expect("exit ") == "exit 0")
    check_lan_firewall("control EOF clears both sets", False)


@contextlib.contextmanager
def saved_hosts():
    """Hosts the broker saves through locachy-pair in a scenario go with it."""
    os.makedirs(PEERS, mode=0o700, exist_ok=True)
    os.chmod(os.path.dirname(PEERS), 0o700)
    before = set(os.listdir(PEERS))
    try:
        yield
    finally:
        for name in set(os.listdir(PEERS)) - before:
            os.unlink(os.path.join(PEERS, name))


def pair_store(*args):
    done = subprocess.run([PAIR_TOOL, "--dir", os.path.dirname(PEERS), *args], capture_output=True, text=True, timeout=30)
    return done.returncode, done.stdout


def check_saved(what, peer, name):
    """The saved host as locachy-pair keeps it, and how the broker called it."""
    rc, text = pair_store("list", "--json")
    listed = [x for x in json.loads(text) if x["peer_id"] == peer] if rc == 0 else []
    with open(os.path.join(PEERS, peer + ".json")) as fp:
        record = json.load(fp)
    check(f"{what}: locachy-pair lists the saved host by its name, with only the extdisplay scope",
          len(listed) == 1 and listed[0]["name"] == name and listed[0]["scopes"] == ["extdisplay"], text)
    with open(PAIR_ARGV) as fp:
        lines = [x for x in fp.read().splitlines() if " add " in f" {x} " and peer in x.split()]
    check(f"{what}: the broker saved through locachy-pair add --psk-stdin, the PSK never in its command line",
          len(lines) == 1 and "--psk-stdin" in lines[0].split() and record["extdisplay_psk_hex"] not in lines[0], str(lines))
    return record


@contextlib.contextmanager
def sender_address(address):
    """An extra link-local source on the sender's LAN end, for one probe."""
    enter = ("nsenter", "--net=" + sender_ns, "--")
    run(*enter, "ip", "-6", "address", "add", address + "/64", "dev", "lanpeer", "nodad")
    try:
        yield
    finally:
        sh(*enter, "ip", "-6", "address", "del", address + "/64", "dev", "lanpeer")


def start_sender(label, *args, data=""):
    """The real Linux sender, in the sender's namespace, dialing the LAN listener."""
    log = open(os.path.join(W, "sender-" + label + ".log"), "w+")
    proc = subprocess.Popen(["nsenter", "--net=" + sender_ns, "--", SENDER, f"[{LAN_ADDR}%lanpeer]:{PORT}", *args],
                            stdin=subprocess.PIPE, stdout=log, stderr=subprocess.STDOUT, text=True)
    proc.stdin.write(data)
    proc.stdin.close()
    return proc, log


def end_sender(started, timeout=30, stop=False):
    proc, log = started
    if stop:
        proc.terminate()
    try:
        rc = proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        proc.kill()
        rc = proc.wait(timeout=5)
    log.seek(0)
    text = log.read()
    log.close()
    return rc, text.replace("\n", " | ")


def pair_sender(name, digits):
    """locachy-extdisplay-send --pair-code - (the code on stdin)."""
    os.makedirs(SENDER_PEERS, mode=0o700, exist_ok=True)
    return start_sender(name.split()[0].lower(), "--pair-code", "-", "--peers-dir", SENDER_PEERS, "--name", name,
                        data=digits + "\n")


def lan_offer_until(test, what, seconds=12):
    deadline = time.monotonic() + seconds
    offer = None
    while time.monotonic() < deadline:
        try:
            offer = lan_offer(3)
        except RuntimeError:  # between the goodbye and the new announcement
            continue
        if test(offer):
            return offer
        time.sleep(0.3)
    raise RuntimeError(f"the LAN advertisement never showed {what}: {offer!r}")


def open_window(b, published=False):
    b.send("pair open")
    line = b.expect("< pair ", timeout=20)  # the record is Argon2id work
    words = line.split()
    assert words[:3] == ["<", "pair", "code"] and len(words) == 5 and len(words[3]) == 8 and words[3].isdigit() and \
        0 < int(words[4]) <= PAIR_SECONDS, line
    if published:
        lan_offer_until(lambda offer: offer[4] is not None, "pair=1")
    return words[3]


def wrong_code(digits):
    return f"{(int(digits) + 1) % 10 ** 8:08d}"


LAN_PROBE_SOURCE = "fe80::1a1"
LAN_STALE_SOURCE = "fe80::1a2"


def scenario_lan_pair():
    if not os.path.exists(SENDER):
        print("SKIP: lan_pair: the Linux sender was not built", flush=True)
        return
    record = RECORDS[0]
    with peer_records([record]), saved_hosts(), contextlib.ExitStack() as stack:
        b = Broker()
        b.send("lan start")
        lan_listening(b)
        with sender_address(LAN_PROBE_SOURCE):
            closed = []
            for _ in range(3):
                with raw_connect(LAN_ADDR, PORT, LAN_PROBE_SOURCE, "lanpeer") as raw:
                    raw.sendall(struct.pack("!I", 64))  # a pairing frame starts with 0x00
                    closed.append(tls_closed(raw))
            check("a pairing frame with no window open is closed", all(closed), str(closed))
            time.sleep(0.5)
            with raw_connect(LAN_ADDR, PORT, LAN_PROBE_SOURCE, "lanpeer") as raw:
                check("those count toward the per-source limit: the next connection is closed at accept", tls_closed(raw))
        active, shown = open_peer(stack, b, record)
        assert expect_frame(shown, "held")["showing"] == ""
        b.choose(active)
        before = lan_offer()
        digits = open_window(b)
        during = lan_offer_until(lambda offer: offer[4] is not None, "pair=1")
        check("an open window adds pair=1 and the receiver's host name to the LAN TXT, same instance, nonce and tags",
              during[4] == RECEIVER_NAME and during[0] == before[0] and during[2:4] == before[2:4], repr((before, during)))
        with sender_address(LAN_STALE_SOURCE):
            with raw_connect(LAN_ADDR, PORT, LAN_STALE_SOURCE, "lanpeer") as raw:
                raw.sendall(frame(json.dumps({"type": "pair", "n": os.urandom(16).hex(), "share": SHARE},
                                             separators=(",", ":")).encode()))
                try:
                    refused = json.loads(read_frame(raw))
                except (EOFError, OSError, ValueError) as error:
                    refused = repr(error)
        check("a pairing frame with another nonce is refused as stale",
              refused == {"type": "pair-refused", "reason": "stale"}, str(refused))
        rc, text = end_sender(pair_sender("Wrong Sender", wrong_code(digits)))
        line = b.expect("< pair ", timeout=15)
        check("a wrong code fails on the sender and counts once: pair wrong 1", rc != 0 and line == "< pair wrong 1",
              f"{line} sender rc={rc}: {text}")
        check("the window stays open after a wrong code",
              lan_offer_until(lambda offer: offer[4] is not None, "pair=1")[4] == RECEIVER_NAME)
        pairing = pair_sender("Test Sender", digits)
        line = b.expect("< pair ", timeout=20)
        check("the right code asks the person: pair name NAME", line == "< pair name Test Sender", line)
        b.send("pair accept")
        saved = b.expect("< pair ", timeout=30).split()
        rc, text = end_sender(pairing)
        peer = saved[3] if len(saved) >= 5 else ""
        check("accept saves the host (pair saved PEERID NAME) and the sender ends paired",
              saved[:3] == ["<", "pair", "saved"] and saved[4:] == ["Test", "Sender"] and rc == 0,
              f"{saved} sender rc={rc}: {text}")
        stored = check_saved("pairing", peer, "Test Sender")
        after = lan_offer_until(lambda offer: offer[4] is None and offer[2] != before[2], "a new nonce without pair=1")
        check("after the save the LAN TXT has a new nonce, no pair=1 and the new host's tag, on the same instance",
              after[0] == before[0] and tag_in(after, bytes.fromhex(stored["extdisplay_psk_hex"])) and len(after[3]) == 2 * 16,
              repr((before, after)))
        held = start_sender("paired", "--sw", "--synthetic-frames", "2", "--peer", peer, "--peers-dir", SENDER_PEERS)
        try:
            line = b.expect("< candidate ", timeout=20)
        finally:
            rc, text = end_sender(held, timeout=10, stop=True)
        check("the paired sender's new identity is a lan candidate while another host is shown (live peers)",
              line.split()[3:] == ["lan", peer, "Test", "Sender"], f"{line} -- sender: {text}")
        b.expect("< candidate-gone ")
        check_stream(b, shown)
        finish(b)


def scenario_lan_pair_close():
    if not os.path.exists(SENDER):
        print("SKIP: lan_pair_close: the Linux sender was not built", flush=True)
        return
    with saved_hosts():
        b = Broker()
        b.send("lan start")
        lan_listening(b)
        wrong = wrong_code(open_window(b, published=True))
        lines = []
        for _ in range(5):
            end_sender(pair_sender("Wrong Sender", wrong))
            lines.append(b.expect("< pair ", timeout=15))
        check("five wrong codes: pair wrong 1 to 4, then pair closed limit",
              lines == [f"< pair wrong {n}" for n in range(1, 5)] + ["< pair closed limit"], str(lines))
        check("a window closed by the limit leaves the LAN TXT",
              lan_offer_until(lambda offer: offer[4] is None, "no pair=1")[4] is None)
        declining = pair_sender("Declined Sender", open_window(b, published=True))
        line = b.expect("< pair ", timeout=20)
        check("the sender's name is asked first: pair name", line == "< pair name Declined Sender", line)
        b.send("pair decline")
        line = b.expect("< pair ")
        rc, text = end_sender(declining)
        check("decline closes the window and the sender ends unpaired", line == "< pair closed declined" and rc != 0,
              f"{line} sender rc={rc}: {text}")
        rc, listed = pair_store("list", "--json")
        check("nothing is saved for a declined sender",
              rc == 0 and not any(x["name"] == "Declined Sender" for x in json.loads(listed)), listed)
        open_window(b)
        b.send("pair cancel")
        check("pair cancel closes the window: pair closed cancelled", b.expect("< pair ") == "< pair closed cancelled")
        open_window(b)
        started = time.monotonic()
        line = b.expect("< pair ", timeout=PAIR_SECONDS + 5)
        check("an unused window ends after its time: pair closed timeout",
              line == "< pair closed timeout" and time.monotonic() - started > PAIR_SECONDS - 2, line)
        open_window(b)
        b.send("lan stop")
        lines = b.collect("< lan ")
        check("lan stop closes the window before lan off: pair closed lan-off",
              [x for x in lines if x.startswith(("< pair ", "< lan "))] == ["< pair closed lan-off", "< lan off"], str(lines))
        b.send("pair open")
        line = b.expect("< pair ")
        check("pair open while the LAN is off fails with the LAN state",
              line == "< pair failed not listening on the local network: extended display over the network is off", line)
        finish(b)


@contextlib.contextmanager
def lan_fixture():
    global sender_ns
    # Move both sender interfaces away from the broker's input filter.
    # Cable discovery then needs no fixture-specific nft exception.
    sender = subprocess.Popen(["unshare", "--net", "sh", "-c", "printf 'ready\\n'; read -r _ || :"],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE)
    try:
        ready, _, _ = io_select.select([sender.stdout], [], [], 5)
        assert ready and sender.stdout.readline() == b"ready\n", "sender namespace failed to start"
        sender_ns = f"/proc/{sender.pid}/ns/net"
        enter = ("nsenter", "--net=" + sender_ns, "--")
        for iface, address in (("extdisplaypeer", "fe80::103"), ("lanpeer", "fe80::102")):
            run("ip", "link", "set", "dev", iface, "netns", str(sender.pid))
            run(*enter, "ip", "link", "set", "dev", iface, "up")
            run(*enter, "ip", "-6", "address", "replace", address + "/64", "dev", iface, "nodad")
        yield
    finally:
        sender_ns = None
        sender.stdin.close()
        try:
            sender.wait(timeout=5)
        except subprocess.TimeoutExpired:
            sender.kill()
            sender.wait(timeout=5)
        sender.stdout.close()


if __name__ == "__main__":
    names = sys.argv[7:] or ["lease"]
    socket.sethostname(RECEIVER_NAME)  # this run's own UTS namespace
    lan_run = all(name.startswith("lan_") for name in names)
    with lan_fixture() if lan_run else contextlib.nullcontext():
        for name in names:
            print("== " + name, flush=True)
            before = len(results)
            try:
                if lan_run:
                    rc_conf(True)
                    run("ip", "link", "set", "dev", "extdisplay0", "up")
                    run("ip", "-6", "address", "replace", LAN_ADDR + "/64", "dev", "lan0", "nodad")
                globals()["scenario_" + name]()
            except Exception as error:
                check(name, False, repr(error))
            finally:
                for broker in brokers:
                    broker.cleanup()
                if not all(results[before:]):
                    for broker in brokers:
                        print(f"   broker {getattr(broker, 'pid', '?')}: " + " | ".join(broker.stderr_lines[-10:]), flush=True)
                brokers.clear()
    print("SUMMARY: %d PASS, %d FAIL" % (sum(results), len(results) - sum(results)))
    sys.exit(0 if results and all(results) else 1)
PYEOF
    cat >"$lw/inner.sh" <<'SHEOF'
#!/bin/sh
# The home namespace and all fixture interfaces are private to this run.
set -eu
W=$1 SRC=$2 GROUP=$3
shift 3
touch "$W/home"
mount --bind /proc/self/ns/net "$W/home"
printf '%s\n' 'extdisplay_lan="0"' >"$W/rc.conf"
ip link add extdisplay0 type veth peer name extdisplaypeer
ip link set extdisplay0 up
ip link set extdisplaypeer up
ip link add dum0 type dummy
ip link set dum0 up
if [ "$GROUP" = lan ]; then
    # Only the LAN group checks the production inbound filter: its senders
    # live in their own namespace. The cable group's peer end stays in the
    # home namespace, where a drop policy would also eat its own replies.
    awk '/^ip netns exec "\$NS" nft -f - <<.EOF.$/{f=1;next} /^EOF$/{if(f)exit} f' "$SRC/link/network-client" >"$W/locachy-filter.nft"
    test -s "$W/locachy-filter.nft"
    nft -f "$W/locachy-filter.nft"
    ip link add lanlink type veth peer name lanpeer
    ip link set lanlink up
    ip link add link lanlink name lan0 type macvlan mode bridge
    ip link set dev lan0 addrgenmode none
    ip link set dev lan0 up
fi
rm -rf "$W/state"
LOCACHY_TEST_LINK="$SRC/link" exec python3 -I "$W/driver.py" "$W" "$@"
SHEOF
    cp "$out/discovery-peer" "$lw/discovery-peer"
    [ ! -x "$out/locachy-extdisplay-send" ] || cp "$out/locachy-extdisplay-send" "$lw/locachy-extdisplay-send"
    # The broker's one save path is the real locachy-pair; this wrapper only
    # records each command line, so a test can show the PSK is never in it.
    cat >"$lw/locachy-pair" <<EOF
#!/bin/sh
printf '%s\n' "\$*" >>"$lw/pair-argv.log"
exec python3 "$src/link/locachy-pair" "\$@"
EOF
    chmod 755 "$lw/locachy-pair"
    attempt_seconds=8
    refresh_ms=1000
    pair_seconds=12
    mdns_port=$(sed -n 's/^#define EXTDISPLAY_DISCOVERY_PORT \([0-9][0-9]*\).*/\1/p' "$src/progs/extdisplay-broker-protocol.h")
    gcc $cflags $(pkg-config --cflags $pkgs) \
        -DEXTDISPLAY_DISCOVERY_PATH=\"$out/extdisplay-advertise\" \
        -DEXTDISPLAY_BROKER_TEST_DRIVER=\"veth\" -DEXTDISPLAY_BROKER_TEST_HOME_NETNS=\"$lw/home\" \
        -DEXTDISPLAY_BROKER_TEST_STATE_DIR=\"$lw/state\" -DEXTDISPLAY_BROKER_TEST_ATTEMPT_SECONDS="$attempt_seconds" \
        -DEXTDISPLAY_BROKER_TEST_RC_CONF=\"$lw/rc.conf\" -DEXTDISPLAY_BROKER_TEST_REFRESH_MS="$refresh_ms" \
        -DEXTDISPLAY_BROKER_TEST_PEERS_DIR=\"$lw/peers\" -DEXTDISPLAY_BROKER_TEST_PAIR_TOOL=\"$lw/locachy-pair\" \
        -DEXTDISPLAY_BROKER_TEST_PAIR_SECONDS="$pair_seconds" \
        -DEXTDISPLAY_BROKER_TEST_CARRIER_KICK_MS=600 -DEXTDISPLAY_BROKER_TEST_CARRIER_BOUNCE_MS=150 \
        -DEXTDISPLAY_BROKER_TEST_TB_PCI_DIR=\"$lw/tb-pci\" -DEXTDISPLAY_BROKER_TEST_TB_BUS_DIR=\"$lw/tb-bus\" \
        -DEXTDISPLAY_BROKER_TEST_WIRELESS_DIR=\"$lw/wireless-sysfs\" \
        -DEXTDISPLAY_BROKER_TEST_PROBES -o "$lw/extdisplay-broker-test" $broker_src $BASE_TEST_LINK $(pkg-config --libs $pkgs)
    cp "$out/test-extdisplay-broker-ctl" "$lw/test-extdisplay-broker-ctl"
    run_group() {
        group=$1
        shift
        log="$lw/$group.log"
        run_rc=0
        # A UTS namespace of its own: the receiver's name (the host name) is the fixture's.
        unshare --user --map-auto --map-root-user --net --mount --uts --propagation private \
            sh "$lw/inner.sh" "$lw" "$src" "$group" "$want_port" "$mdns_port" "$attempt_seconds" "$refresh_ms" \
            "$pair_seconds" "$@" >"$log" 2>&1 || run_rc=$?
        grep -E '^(== |PASS: |FAIL: |SUMMARY: |   broker )' "$log" || cat "$log"
        run_fails=$(awk '/^FAIL: /{n++} END{print n+0}' "$log")
        run_passes=$(awk '/^PASS: /{n++} END{print n+0}' "$log")
        fails=$((fails + run_fails))
        if [ "$run_rc" -ne 0 ] && [ "$run_fails" -eq 0 ]; then
            note FAIL "$group: the scenario driver exited $run_rc without FAIL lines: $(tail -n 8 "$log" | tr '\n' ' ')"
        elif [ "$run_passes" -eq 0 ] || ! grep -q '^SUMMARY: ' "$log"; then
            note FAIL "$group: the scenario driver did not finish (exit $run_rc): $(tail -n 8 "$log" | tr '\n' ' ')"
        fi
    }
    run_group lease lease pair refuse lobby view now cancel_paired timeout carrier eof protocol watch kill rename hotplug carrier_kick \
        tb_pm remember now_pair handover
    run_group lan lan_listen lan_wireless lan_cable lan_view lan_now lan_wired lan_iface lan_tor lan_rotate lan_setting lan_pair lan_pair_close lan_kill
fi
echo "extdisplay-broker tests: $fails failed"
[ "$fails" -eq 0 ]
