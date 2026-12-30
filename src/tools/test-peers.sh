#!/bin/sh
# Tests for the shared once-forever peer store (locachy-pair / locachy_peers.py),
# extdisplay-broker persistent peer PSK authentication, and Thunderbolt
# shared-link decoupling (extdisplay + compute concurrent over one link).
# Linux only; runs inside unprivileged user/net/mount namespaces; nothing installed.
set -eu
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
if [ "$(uname -s)" != Linux ]; then
    echo "SKIP: test-peers.sh requires Linux"
    exit 77
fi
if ! pkg-config --exists openssl avahi-core json-c; then
    echo "SKIP: OpenSSL, Avahi and json-c development files are not installed"
    exit 77
fi
if [ $# -ge 1 ]; then
    mkdir -p "$1"
    out=$(CDPATH= cd -- "$1" && pwd)
else
    out=$(mktemp -d "${TMPDIR:-/tmp}/locachy-peers.XXXXXX")
    trap 'rm -rf "$out"' EXIT
fi

fails=0
note() {
    echo "$1: $2"
    [ "$1" != FAIL ] || fails=$((fails + 1))
}

# 1. Peer store CLI & permission invariants
peers_dir="$out/peers"
client_dir="$out/client-mac"
client2_dir="$out/client-mac2"
export LOCACHY_PEERS_DIR="$peers_dir"

status_init=$(python3 "$src/link/locachy-pair" status --json)
if echo "$status_init" | grep -q '"initialized": false' && echo "$status_init" | grep -q '"peer_count": 0'; then
    note PASS "peers: default state is uninitialized with 0 paired peers"
else
    note FAIL "peers: unexpected default status: $status_init"
fi

token=$(python3 "$src/link/locachy-pair" add --yes --name "MacBook Pro" --token)
if echo "$token" | grep -q '^locachy-pair-v1:'; then
    note PASS "peers: locachy-pair add generates one-time pairing token"
else
    note FAIL "peers: token missing prefix: $token"
fi

python3 "$src/link/locachy-pair" export-client --token "$token" --out-dir "$client_dir" >/dev/null
dir_mode=$(stat -c '%a' "$peers_dir")
host_mode=$(stat -c '%a' "$peers_dir/host.json")
key_mode=$(stat -c '%a' "$peers_dir/host-key.pem")
peer_file=$(ls "$peers_dir/peers/"*.json | head -n 1)
peer_mode=$(stat -c '%a' "$peer_file")
if [ "$dir_mode" = 700 ] && [ "$host_mode" = 600 ] && [ "$key_mode" = 600 ] && [ "$peer_mode" = 600 ]; then
    note PASS "peers: store permissions enforced (0700 dir, 0600 files)"
else
    note FAIL "peers: unexpected modes dir=$dir_mode host=$host_mode key=$key_mode peer=$peer_mode"
fi

# Host peer file must NEVER retain the client's private key.
if grep -q 'PRIVATE KEY' "$peer_file"; then
    note FAIL "peers: host peer record leaked client private key"
else
    note PASS "peers: host peer record does not store client private key"
fi

# Client dir must contain host-cert.pem, client-cert.pem, client-key.pem, peer.json all 0600.
if [ "$(stat -c '%a' "$client_dir/client-key.pem")" = 600 ] && [ -s "$client_dir/host-cert.pem" ] && [ -s "$client_dir/peer.json" ]; then
    note PASS "peers: export-client writes 0600 client bundle"
else
    note FAIL "peers: export-client bundle missing or wrong mode"
fi

# Without --out-dir the credentials go where the peripheral service reads
# them (client/PEER_ID in the store), and every directory from the store down
# ends up private under a permissive umask, an existing loose one included.
peer_id=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["peer_id"])' "$client_dir/peer.json")
mkdir -m 755 "$peers_dir/client"
saved=$(umask 022; python3 "$src/link/locachy-pair" export-client --token - <<EOF
$token
EOF
)
default_dir="$peers_dir/client/$peer_id"
if [ -s "$default_dir/peer.json" ] && [ "$(stat -c '%a' "$peers_dir")" = 700 ] \
        && [ "$(stat -c '%a' "$peers_dir/client")" = 700 ] && [ "$(stat -c '%a' "$default_dir")" = 700 ] \
        && [ "$(stat -c '%a' "$default_dir/peer.json")" = 600 ] && echo "$saved" | grep -q "peer $peer_id"; then
    note PASS "peers: export-client without --out-dir saves to client/PEER_ID with private directories"
else
    note FAIL "peers: default export-client location or modes wrong: $saved $(ls -ld "$peers_dir" "$peers_dir/client" "$default_dir" 2>&1)"
fi

# Without --force, re-running export-client into an existing directory must fail.
if python3 "$src/link/locachy-pair" export-client --token "$token" --out-dir "$client_dir" >/dev/null 2>"$out/overwrite.err"; then
    note FAIL "peers: export-client silently overwrote existing client credentials"
elif grep -q 'already exist' "$out/overwrite.err"; then
    note PASS "peers: export-client refuses silent overwrite without --force"
else
    note FAIL "peers: export-client overwrite error unclear: $(cat "$out/overwrite.err")"
fi
if python3 "$src/link/locachy-pair" export-client --token "$token" --out-dir "$client_dir" --force >/dev/null 2>&1; then
    note PASS "peers: export-client --force permits explicit overwrite"
else
    note FAIL "peers: export-client --force failed"
fi

# Trailing newline in peer_id must be rejected (fullmatch, not match).
if python3 -B - "$src" <<'PYEOF'
import sys
from pathlib import Path
sys.path.insert(0, str(Path(sys.argv[1]) / "link"))
import locachy_peers as peers

for bad_id in ("0123456789abcdef\n", "0123456789abcdef\r"):
    try:
        peers.add_peer("Newline Test", ("extdisplay",), peer_id=bad_id, generate_client_cert=False)
    except peers.PeerStoreError:
        pass
    else:
        raise AssertionError(f"peer_id with newline was accepted: {bad_id!r}")
try:
    peers.add_peer("Bad\nName", ("extdisplay",), generate_client_cert=False)
except peers.PeerStoreError:
    pass
else:
    raise AssertionError("name with newline was accepted")
PYEOF
then
    note PASS "peers: trailing newline in peer_id and name rejected"
else
    note FAIL "peers: trailing newline validation failed"
fi

# List must not print secrets.
psk_hex=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["extdisplay_psk_hex"])' "$client_dir/peer.json")
list_out=$(python3 "$src/link/locachy-pair" list --json)
if echo "$list_out" | grep -q '"MacBook Pro"' && ! echo "$list_out" | grep -q "$psk_hex"; then
    note PASS "peers: list shows peer metadata without leaking PSK"
else
    note FAIL "peers: list leaked secret or missed peer"
fi

# Add a second peer, then revoke it and confirm removal.
python3 "$src/link/locachy-pair" add --name "Refused Mac" --scope compute >/dev/null 2>&1 </dev/null && note FAIL "peers: pairing without confirmation was not refused" || note PASS "peers: pairing without --yes or a terminal is refused"

# The compact URI is the extended display sender's: export-client refuses it
# with its reason instead of failing on missing fields.
uri=$(python3 "$src/link/locachy-pair" add --yes --name "URI Mac" --scope extdisplay --no-client-cert --uri)
if python3 "$src/link/locachy-pair" export-client --token "$uri" --out-dir "$out/uri-client" 2>"$out/uri.err"; then
    note FAIL "peers: export-client accepted a locachy-pair:// URI"
elif grep -q 'export-client needs the locachy-pair-v1: token' "$out/uri.err" && [ ! -e "$out/uri-client/peer.json" ]; then
    note PASS "peers: export-client refuses a locachy-pair:// URI with its reason, writes nothing"
else
    note FAIL "peers: export-client URI refusal unclear: $(cat "$out/uri.err")"
fi
python3 "$src/link/locachy-pair" revoke "URI Mac" >/dev/null
second_out=$(python3 "$src/link/locachy-pair" add --yes --name "Second Mac" --scope extdisplay --no-client-cert --out-dir "$client2_dir")
if echo "$second_out" | grep -q '^Sender URI:    locachy-pair://'; then
    note PASS "peers: the pairing summary labels the extended display URI by its role (sender), not by a machine"
else
    note FAIL "peers: pairing summary lacks the sender URI line: $second_out"
fi
python3 "$src/link/locachy-pair" revoke "Second Mac" >/dev/null
if ! python3 "$src/link/locachy-pair" list --json | grep -q '"Second Mac"'; then
    note PASS "peers: revoke removes peer immediately"
else
    note FAIL "peers: revoked peer still present"
fi

# --psk-stdin (the extended-display broker's save path): the PSK comes as one
# stdin line and never on the command line; anything else is refused with
# its reason and stores nothing.
if python3 -B - "$src" <<'PYEOF'
import json
import os
from pathlib import Path
import subprocess
import sys

src, store = Path(sys.argv[1]), Path(os.environ["LOCACHY_PEERS_DIR"])
psk = "00112233445566778899AABBCCDDEEFF"


def add(peer, data, *extra):
    argv = [sys.executable, str(src / "link/locachy-pair"), "add", "--yes", "--name", "Stdin " + peer[:4],
            "--scope", "extdisplay", "--no-client-cert", "--peer-id", peer, "--psk-stdin", "--json", *extra]
    return argv, subprocess.run(argv, input=data, capture_output=True, timeout=30)


argv, ok = add("a1" * 16, (psk + "\n").encode())
assert ok.returncode == 0, ok.stderr
record = json.loads((store / "peers" / ("a1" * 16 + ".json")).read_text())
assert record["extdisplay_psk_hex"] == psk.lower() == json.loads(ok.stdout)["extdisplay_psk_hex"], record
assert not any(psk.lower() in arg.lower() for arg in argv)
print("PASS: peers: --psk-stdin stores the PSK from one stdin line, with nothing of it in argv", flush=True)
for n, (data, extra, reason) in enumerate((
        (b"", (), "no PSK on stdin"),
        (psk[:31].encode() + b"\n", (), "exactly one line of 32 hex characters"),
        (b"zz" + psk[2:].encode() + b"\n", (), "exactly one line of 32 hex characters"),
        ((psk + "\n" + psk + "\n").encode(), (), "exactly one line of 32 hex characters"),
        ((psk + "\r\n").encode(), (), "exactly one line of 32 hex characters"),
        ((psk + "\n").encode(), ("--psk-hex", psk), "cannot be used together"))):
    peer = f"b{n}" * 16
    _, refused = add(peer, data, *extra)
    assert refused.returncode == 1 and reason in refused.stderr.decode(), (data, extra, refused.stderr)
    assert not (store / "peers" / (peer + ".json")).exists(), (data, extra)
print("PASS: peers: --psk-stdin refuses empty, short, non-hex, CRLF, extra input and --psk-hex with the reason",
      flush=True)
result = subprocess.run([sys.executable, str(src / "link/locachy-pair"), "revoke", "a1" * 16],
                        capture_output=True, timeout=30)
assert result.returncode == 0, result.stderr
PYEOF
then
    :
else
    note FAIL "peers: --psk-stdin checks failed"
fi

if python3 -B - "$src" "$client_dir" <<'PYEOF'
import json
import os
from pathlib import Path
import stat
import subprocess
import sys

src, client = map(Path, sys.argv[1:])
sys.path.insert(0, str(src / "link"))
import locachy_peers as peers


def pair(*args):
    return subprocess.run([sys.executable, str(src / "link/locachy-pair"), *args],
                          stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=30)


def show(*args):
    result = pair(*args, "--json")
    assert result.returncode == 0, result.stderr
    return json.loads(result.stdout)


meta = json.loads((client / "peer.json").read_text())
assert peers.DEFAULT_SCOPES == ("extdisplay", "compute")
assert meta["scopes"] == show("show", meta["peer_id"])["scopes"] == ["extdisplay", "compute"]
print("PASS: peer defaults grant extdisplay and compute only")

hid, bundle = peers.add_peer("HID test", ("hid",))
camera = show("add", "--yes", "--name", "Camera test", "--scopes", "camera", "--scope", "camera")
assert hid["scopes"] == ["hid"] and camera["scopes"] == ["camera"]
for peer, scope in ((hid, "hid"), (camera, "camera")):
    assert len(peer["client_cert_sha256"]) == 64
    assert peers.cert_fingerprint_sha256(peer["client_cert_pem"]) == peer["client_cert_sha256"]
    assert [row["peer_id"] for row in show("list", "--scope", scope)] == [peer["peer_id"]]
assert "client_key_pem" not in hid and bundle["client_key_pem"] and camera["client_key_pem"]
assert show("status")["camera_peers"] == 1 and show("status")["hid_peers"] == 1
result = pair("add", "--yes", "--name", "No certificate", "--scope", "hid", "--no-client-cert")
assert result.returncode and "client certificate" in result.stderr and peers.get_peer("No certificate") is None
print("PASS: HID and camera are opt-in and require pinned client certificates")

before = peers.get_peer("HID test")
assert before == hid
record = Path(os.environ["LOCACHY_PEERS_DIR"]) / "peers" / f"{hid['peer_id']}.json"
old_inode = record.stat().st_ino
updated = peers.set_peer_scopes("HID test", ("extdisplay,hid", "camera", "hid"))
assert updated == {**before, "scopes": ["extdisplay", "hid", "camera"]}
assert peers.get_peer(hid["peer_id"]) == updated
assert record.stat().st_ino != old_inode and stat.S_IMODE(record.stat().st_mode) == 0o600
for invalid in ((), ("unknown",)):
    try:
        peers.set_peer_scopes(hid["peer_id"], invalid)
    except peers.PeerStoreError:
        pass
    else:
        raise AssertionError("invalid scopes were stored")
    assert peers.get_peer(hid["peer_id"]) == updated
print("PASS: set_peer_scopes atomically replaces scopes and preserves credentials")

result = pair("scopes", hid["peer_id"], "compute")
assert result.returncode and "without --yes" in result.stderr and peers.get_peer(hid["peer_id"]) == updated
changed = show("scopes", "HID test", "compute", "hid", "--yes")
assert changed["scopes"] == ["compute", "hid"] and changed["client_cert_sha256"] == hid["client_cert_sha256"]
assert "client_cert_pem" not in changed and "extdisplay_psk_hex" not in changed
a, _ = peers.add_peer("Display only", ("extdisplay",))
result = pair("scopes", a["peer_id"], "camera", "--yes")
assert result.returncode and "no valid pinned client certificate" in result.stderr
assert peers.get_peer(a["peer_id"]) == a
print("PASS: scope CLI requires confirmation and refuses mTLS scopes without a valid certificate")

assert "update" in peers.VALID_SCOPES and peers._MTLS_SCOPES == ("compute", "hid", "camera")
assert not a["client_cert_sha256"] and not a["client_cert_pem"]
pid = a["peer_id"]
assert show("scopes", pid, "extdisplay,update", "--yes")["scopes"] == ["extdisplay", "update"]
assert peers.get_peer(pid) == {**a, "scopes": ["extdisplay", "update"]}
assert [p["peer_id"] for p in show("list", "--scope", "update")] == [pid]
invalid = pair("scopes", pid, "extdisplay,invalid", "--yes")
assert invalid.returncode == 1 and "unknown scope 'invalid'" in invalid.stderr
assert peers.get_peer(pid) == {**a, "scopes": ["extdisplay", "update"]}
assert show("scopes", pid, "--remove", "update", "--yes")["scopes"] == ["extdisplay"]
assert peers.get_peer(pid) == a
refused = pair("scopes", pid, "--add", "update")
assert refused.returncode == 1 and "without --yes" in refused.stderr and peers.get_peer(pid) == a
assert show("scopes", pid, "--add", "update", "--yes")["scopes"] == ["extdisplay", "update"]
assert show("scopes", pid, "--add", "update", "--yes")["scopes"] == ["extdisplay", "update"]
assert show("scopes", pid, "--remove", "update", "--yes")["scopes"] == ["extdisplay"]
assert peers.get_peer(pid) == a
print("PASS: update is opt-in and explicit scope changes preserve PSK credentials without a client certificate")
for peer in (hid, camera, a):
    peers.revoke_peer(peer["peer_id"])
alias, _ = peers.add_peer(pid, ("extdisplay",))
try:
    peers.change_peer_scopes(pid, add=("update",))
except peers.PeerStoreError:
    pass
else:
    raise AssertionError("scope delta used a revoked ID as a different peer's name")
assert pair("scopes", pid, "--add", "update", "--yes").returncode == 1
assert peers.get_peer(alias["peer_id"]) == alias
peers.revoke_peer(alias["peer_id"])
print("PASS: update permission never falls through from a revoked ID to a peer name")
PYEOF
then
    :
else
    note FAIL "peers: peripheral scope checks failed"
fi

. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
cflags="-O2 -Wall -Wextra -Werror -D_GNU_SOURCE $BASE_SEC $BASE_LTO -I$src/base/include -I$src/base -I$BASE_TEST_PROTO $BASE_CFLAGS"

# Exercise the actual JSON reader with a CLI-generated PSK-only record.
update_peer=0000000000000001
python3 "$src/link/locachy-pair" add --yes --name "Update test" --scope extdisplay,update \
    --no-client-cert --peer-id "$update_peer" >/dev/null
cat >"$out/read-peer.c" <<'EOF'
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "peers.h"

int main(int argc, char **argv)
{
    if (argc != 4 || !base_peer_id_valid(argv[2])) return 2;
    char file[BASE_PEER_ID_SIZE + sizeof ".json"];
    snprintf(file, sizeof file, "%s.json", argv[2]);
    int dir = base_peer_records_open(argv[1]);
    if (dir < 0) { perror("open peer store"); return 2; }
    struct base_peer_record record;
    uint8_t psk[BASE_PEER_PSK_SIZE];
    int ok = base_peer_record_read(dir, file, argv[2], BASE_PEER_PSK, &record, psk, sizeof psk);
    int error = errno;
    close(dir);
    if (!strcmp(argv[3], "reject")) return !(ok < 0 && error == EINVAL);
    return ok != 0 || record.scopes != (BASE_PEER_EXTDISPLAY | BASE_PEER_UPDATE);
}
EOF
gcc $cflags -o "$out/read-peer" "$out/read-peer.c" $BASE_TEST_LINK
if "$out/read-peer" "$peers_dir" "$update_peer" accept; then
    note PASS "peers: C PSK reader preserves extdisplay and update scope bits without a client certificate"
else
    note FAIL "peers: C PSK reader did not preserve extdisplay and update scope bits"
fi
python3 "$src/link/locachy-pair" scopes "$update_peer" update --yes >/dev/null
if "$out/read-peer" "$peers_dir" "$update_peer" reject; then
    note PASS "peers: update scope alone does not authorize a PSK record"
else
    note FAIL "peers: C PSK reader accepted a peer missing extdisplay scope"
fi
python3 "$src/link/locachy-pair" revoke "$update_peer" >/dev/null

# 2. Broker persistent PSK identity + shared-netns Thunderbolt decoupling test
if ! python3 -I -c 'import ssl, sys; sys.exit(0 if hasattr(ssl.SSLContext, "set_psk_client_callback") else 1)' 2>/dev/null; then
    echo "SKIP: broker persistent-peer test requires Python 3.13+ TLS PSK support"
elif ! unshare --user --map-auto --map-root-user --net --mount true >/dev/null 2>&1; then
    echo "SKIP: broker persistent-peer test requires unprivileged user/net/mount namespaces"
elif ! pkg-config --exists botan-3; then
    echo "SKIP: broker persistent-peer test: Botan 3 development files (botan) are not installed"
else
    # As tools/test-extdisplay-broker.sh builds them: with the flags make.sh
    # gives them, linking the base library (tools/base-library.sh), and json-c
    # for the store.
    broker_src="$src/progs/extdisplay-broker.c $src/progs/extdisplay-broker-net.c $src/progs/extdisplay-broker-pump.c $src/progs/extdisplay-broker-tls.c $src/progs/extdisplay-discovery.c $src/progs/extdisplay-pair.c $src/progs/extdisplay-protocol.c"
    lw="$out/broker-shared"
    mkdir -p "$lw"
    rc_file="$lw/rc.conf"
    cat >"$rc_file" <<'EOF'
extdisplay_tb_shared="1"
EOF
    LOCACHY_BASE_LIB="${LOCACHY_BASE_LIB:-$out/base-lib}" sh "$src/tools/test-extdisplay-discovery.sh" --build-only "$lw"
    gcc $cflags $(pkg-config --cflags openssl json-c botan-3) \
        -DEXTDISPLAY_DISCOVERY_PATH=\"$lw/extdisplay-advertise\" \
        -DEXTDISPLAY_BROKER_TEST_DRIVER=\"veth\" \
        -DEXTDISPLAY_BROKER_TEST_HOME_NETNS=\"$lw/home\" \
        -DEXTDISPLAY_BROKER_TEST_STATE_DIR=\"$lw/state\" \
        -DEXTDISPLAY_BROKER_TEST_PEERS_DIR=\"$peers_dir\" \
        -DEXTDISPLAY_BROKER_TEST_RC_CONF=\"$rc_file\" \
        -DEXTDISPLAY_BROKER_TEST_ATTEMPT_SECONDS=12 \
        -o "$lw/extdisplay-broker" $broker_src $BASE_TEST_LINK $(pkg-config --libs openssl json-c botan-3)
    gcc $cflags -o "$lw/test-extdisplay-broker-ctl" "$src/tools/test-extdisplay-broker-ctl.c" $BASE_TEST_LINK

    cat >"$lw/shared-driver.py" <<'PYEOF'
import hashlib
import hmac
import json
import os
import queue
import socket
import ssl
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

W, SRC, PEERS_DIR, CLIENT_DIR, LAN_LL = sys.argv[1:]
CTL = W + "/test-extdisplay-broker-ctl"
BROKER = W + "/extdisplay-broker"
COMPUTE = SRC + "/link/locachy-compute"
PAIR = SRC + "/link/locachy-pair"
fails = 0


def check(name, ok, detail=""):
    global fails
    print(("PASS" if ok else "FAIL") + ": " + name + ("" if ok or not detail else " -- " + detail), flush=True)
    if not ok:
        fails += 1


def sh(*argv):
    r = subprocess.run(list(argv), capture_output=True, text=True, timeout=30)
    return r.returncode, r.stdout + r.stderr


def reader(stream, q):
    for line in stream:
        q.put(line.rstrip("\n"))
    q.put(None)


class Broker:
    def __init__(self, extra_args=None):
        # Run test-extdisplay-broker-ctl or spawn broker directly with extra flags.
        self.p = subprocess.Popen([CTL, BROKER], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, text=True, bufsize=1)
        self.out, self.err = queue.Queue(), queue.Queue()
        threading.Thread(target=reader, args=(self.p.stdout, self.out), daemon=True).start()
        threading.Thread(target=reader, args=(self.p.stderr, self.err), daemon=True).start()
        self.pid = int(self.expect("pid ")[4:])

    def send(self, text):
        self.p.stdin.write("> " + text + "\n")
        self.p.stdin.flush()

    def plain(self, text):
        self.p.stdin.write("plain " + text + "\n")
        self.p.stdin.flush()

    def choose(self, meta):
        fields = self.expect("< candidate ").split(maxsplit=5)
        assert fields[3:] == ["cable", meta["peer_id"], "MacBook Pro"], fields
        slot = int(fields[2])
        self.send(f"choose {slot}")
        assert self.expect("< paired") == "< paired +fd"
        return slot


    def expect(self, prefix, timeout=15):
        deadline = time.time() + timeout
        while True:
            left = deadline - time.time()
            if left <= 0:
                raise TimeoutError("waiting for " + prefix)
            line = self.out.get(timeout=left)
            if line is None:
                raise EOFError("broker closed while waiting for " + prefix)
            if line.startswith("< code ") or (prefix == "< ready " and line.startswith("< paired")):
                raise RuntimeError("broker sent credentials or paired before ready")
            if line.startswith(prefix):
                return line

    def pair(self):
        self.send("snapshot")
        fields = self.expect("< iface extdisplay0 ").split()
        self.expect("< end")
        self.send("pair " + " ".join((fields[2], fields[5], fields[6])))
        # Who may connect (the paired hosts' names, the code) comes before ready.
        self.hosts = []
        while not (line := self.expect("< ")).startswith("< ready "):
            if line.startswith("< paired"):
                raise RuntimeError("broker sent paired before ready")
            if line.startswith("< host "):
                self.hosts.append(line[len("< host "):])
        _, _, _, addr, port = line.split()
        return addr, port


def advertise(b, addr, port, paired_only):
    rc, reply = sh(W + "/discovery-peer", "lookup", "extdisplaypeer", "5")
    fields = next((x.split() for x in reply.splitlines() if x.startswith("FOUND ")), [])
    check("shared-tb: scoped DNS-SD %s a code" % ("omits" if paired_only else "offers"),
          rc == 0 and len(fields) == 6 and fields[1:3] == [addr, port] and (fields[3] == "-") == paired_only)
    nonce = bytes.fromhex(fields[4]) if len(fields) == 6 else b""
    expected = hmac.new(bytes.fromhex(meta["extdisplay_psk_hex"]), b"locachy-extdisplay-tag" + nonce,
                        hashlib.sha256).digest()[:8].hex()
    check("shared-tb: pv=4 contains only the expected known peer tag and no hostid",
          len(nonce) == 16 and fields[5:] == [expected], str(fields[4:]))
    want = ["peer MacBook Pro"] + ([] if paired_only else ["code"])
    check("shared-tb: the frontend is told the paired host by name%s" % ("" if paired_only else " and that a new host may pair"),
          b.hosts == want, str(b.hosts))
    return nonce


def tls_connect(addr, ifname, port, key_hex, identity=None):
    key = bytes.fromhex(key_hex)
    if identity is None:
        nonce = os.urandom(16)
        mac = hmac.new(key, b"locachy-extdisplay-identity" + nonce, hashlib.sha256).digest()[:16]
        identity = "p" + nonce.hex() + mac.hex()
    scope = socket.if_nametoindex(ifname)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    ctx.minimum_version = ctx.maximum_version = ssl.TLSVersion.TLSv1_2
    ctx.set_ciphers("ECDHE-PSK-CHACHA20-POLY1305")
    ctx.set_psk_client_callback(lambda hint: (identity, key))
    ctx.set_alpn_protocols(["locachy-extdisplay-v2"])
    raw = socket.socket(socket.AF_INET6, socket.SOCK_STREAM)
    raw.settimeout(10)
    raw.connect((addr, int(port), 0, scope))
    return ctx.wrap_socket(raw)


meta = json.loads((Path(CLIENT_DIR) / "peer.json").read_text())

# Start compute daemon bound to the SAME TB veth interface (extdisplay0) in home netns!
env_comp = dict(os.environ)
env_comp["LOCACHY_PEERS_DIR"] = PEERS_DIR
env_comp["LOCACHY_COMPUTE_BASE"] = W + "/compute-base"
env_comp["LOCACHY_COMPUTE_RUN"] = W + "/compute-run"
env_comp["LOCACHY_COMPUTE_ALLOW_NO_CGROUP"] = "1"
ready_file = W + "/compute-ready.json"
# Wait until extdisplay0 has a non-tentative fe80:: address
tb_ll = ""
for _ in range(50):
    rc, out = sh("ip", "-j", "-6", "addr", "show", "dev", "extdisplay0")
    if rc == 0:
        for item in json.loads(out):
            for ai in item.get("addr_info", []):
                if ai.get("local", "").startswith("fe80:") and not ai.get("tentative"):
                    tb_ll = ai["local"]
                    break
    if tb_ll:
        break
    time.sleep(0.1)
check("shared-tb: veth link-local ready", bool(tb_ll), tb_ll)

comp_proc = subprocess.Popen(
    ["python3", COMPUTE, "serve", "--port", "27184", "--bind-tb", "--tb-iface", "extdisplay0", "--ready-file", ready_file],
    env=env_comp,
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
    text=True,
)
try:
    for _ in range(60):
        if os.path.exists(ready_file):
            break
        time.sleep(0.1)
    check("shared-tb: compute daemon bound on TB fe80::", os.path.exists(ready_file))

    # Now start extdisplay-broker in shared-netns mode on the SAME interface!
    b = Broker()
    addr, port = b.pair()
    first_nonce = advertise(b, addr, port, paired_only=False)

    # Crucial: extdisplay0 MUST STILL BE in the home netns (NOT ripped away!)
    check("shared-tb: extdisplay0 remains in home netns during active lease", sh("ip", "-o", "link", "show", "dev", "extdisplay0")[0] == 0)

    # Connect to extdisplay-broker using the per-connection identity derived from the persistent PSK (NO ephemeral code needed!)
    conn = tls_connect(addr, "extdisplaypeer", port, meta["extdisplay_psk_hex"])
    slot = b.choose(meta)
    check("shared-tb: persistent peer PSK authenticates without typing ephemeral code", 0 <= slot < 8)
    conn.sendall(b"persistent-hello")
    check("shared-tb: persistent extdisplay plaintext reaches broker", b.expect("plain< ") == "plain< persistent-hello")

    # WHILE extdisplay TLS session is live over extdisplay0, run a compute mTLS health check over the SAME link!
    r = subprocess.run(
        ["python3", COMPUTE, "remote", "--creds-dir", CLIENT_DIR, "--host", f"{tb_ll}%extdisplaypeer", "--port", "27184", "health"],
        capture_output=True, text=True, timeout=15,
    )
    check("shared-tb: compute mTLS succeeds concurrently with active extdisplay session on same TB link",
          r.returncode == 0 and meta["peer_id"] in r.stdout, r.stdout + r.stderr)

    # Probe TCP without TLS: only a timeout counts as a firewall drop.
    def tcp_probe(addr_ll, port, ifname):
        with socket.socket(socket.AF_INET6, socket.SOCK_STREAM) as s:
            s.settimeout(2)
            try:
                s.connect((addr_ll, port, 0, socket.if_nametoindex(ifname)))
            except TimeoutError:
                return "timeout"
            except OSError as e:
                return str(e)
            return "connected"

    result = tcp_probe(tb_ll, 2222, "extdisplaypeer")
    check("filter: TB link port outside the allow-list is dropped", result == "timeout", result)
    xnet_port = int(port)
    with (
        socket.socket(socket.AF_INET6, socket.SOCK_STREAM) as listener,
        open(W + "/home", "rb") as home,
        open(W + "/lan-peer-net", "rb") as peer,
    ):
        listener.bind((LAN_LL, xnet_port, 0, socket.if_nametoindex("xnet0")))
        listener.listen()

        def lan_probe(expected, condition):
            # A separate sender namespace makes packets enter on xnet0, not lo.
            os.setns(peer.fileno(), os.CLONE_NEWNET)
            try:
                result = tcp_probe(LAN_LL, xnet_port, "xnetpeer")
            finally:
                os.setns(home.fileno(), os.CLONE_NEWNET)
            check("filter: LAN extended-display TCP " + condition, result == expected, result)

        lan_probe("timeout", "is dropped with empty sets")
        ttl = 4
        rc, detail = sh("nft", "add", "element", "inet", "locachy-filter", "extdisplay_lan_tcp",
                        f'{{ "xnet0" . {LAN_LL} . {xnet_port} timeout {ttl}s }}')
        check("filter: LAN TCP timeout element can be installed", rc == 0, detail)
        if rc == 0:
            lan_probe("connected", "is reachable with a matching element")
            time.sleep(ttl)
            lan_probe("timeout", "is dropped after the element expires")

    b.plain('{"type":"persistent-ack"}')
    with conn.makefile("rb") as stream:
        while True:
            length, = struct.unpack("!I", stream.read(4))
            assert 0 < length < 32768, length
            got = json.loads(stream.read(length))
            if got["type"] != "held":
                break
    check("shared-tb: extdisplay stream remains healthy after concurrent compute call",
          got == {"type": "persistent-ack"}, repr(got))
    conn.close()
    check("shared-tb: closing the peer leaves the attempt running",
          b.expect("< session-ended ") == f"< session-ended {slot} peer-closed")
    b.send("release")
    b.expect("< ended ")
    b.expect("exit ")
    b.p.stdin.close()

    # Paired-only mode: ephemeral code MUST be refused while paired peer succeeds.
    Path(W + "/rc.conf").write_text('extdisplay_tb_shared="1"\nextdisplay_paired_only="1"\n')
    b2 = Broker()
    addr2, port2 = b2.pair()
    second_nonce = advertise(b2, addr2, port2, paired_only=True)
    check("shared-tb: each attempt gets a fresh discovery nonce", bool(first_nonce and second_nonce and first_nonce != second_nonce))
    refused = False
    try:
        bad = tls_connect(addr2, "extdisplaypeer", port2, "00" * 16, "locachy-session")
        bad.close()
    except (ssl.SSLError, OSError):
        refused = True
    check("paired-only: ephemeral identity refused when paired_only=1", refused)
    with tls_connect(addr2, "extdisplaypeer", port2, meta["extdisplay_psk_hex"]):
        slot = b2.choose(meta)
        check("paired-only: persistent peer still authenticates in the same attempt", 0 <= slot < 8)
    b2.expect("< session-ended ")
    b2.send("release")
    b2.expect("< ended ")
    b2.expect("exit ")
    b2.p.stdin.close()

    # Revoking a peer mid-session MUST immediately drop its active display slot and block re-auth.
    b3 = Broker()
    addr3, port3 = b3.pair()
    conn3 = tls_connect(addr3, "extdisplaypeer", port3, meta["extdisplay_psk_hex"])
    slot3 = b3.choose(meta)
    check("revoke: paired peer active before revocation", 0 <= slot3 < 8)
    r_rev = subprocess.run(["python3", PAIR, "--dir", PEERS_DIR, "revoke", meta["peer_id"]],
                           capture_output=True, text=True, timeout=15)
    check("revoke: locachy-pair revoke succeeds", r_rev.returncode == 0, r_rev.stderr)
    ended_line = b3.expect("< session-ended ")
    check("revoke: active display session is terminated immediately on revocation",
          ended_line == f"< session-ended {slot3} released", ended_line)
    conn3.close()
    reauth_closed = False
    try:
        c_re = tls_connect(addr3, "extdisplaypeer", port3, meta["extdisplay_psk_hex"])
        c_re.settimeout(3)
        data = c_re.recv(16)
        reauth_closed = (data == b"")
        c_re.close()
    except (ssl.SSLError, OSError):
        reauth_closed = True
    check("revoke: revoked peer cannot re-authenticate for display", reauth_closed)
    b3.send("release")
    b3.expect("< ended ")
    b3.expect("exit ")
    b3.p.stdin.close()

    # Paired-only mode with ZERO peers MUST still fail closed (no code offered or accepted).
    b4 = Broker()
    addr4, port4 = b4.pair()
    rc4, reply4 = sh(W + "/discovery-peer", "lookup", "extdisplaypeer", "5")
    fields4 = next((x.split() for x in reply4.splitlines() if x.startswith("FOUND ")), [])
    check("paired-only-zero-peers: DNS-SD omits code even with 0 peers",
          rc4 == 0 and len(fields4) >= 4 and fields4[3] == "-", repr(fields4))
    check("paired-only-zero-peers: frontend is not told host code", "code" not in b4.hosts, str(b4.hosts))
    refused0 = False
    try:
        bad0 = tls_connect(addr4, "extdisplaypeer", port4, "00" * 16, "locachy-session")
        bad0.close()
    except (ssl.SSLError, OSError):
        refused0 = True
    check("paired-only-zero-peers: ephemeral session identity refused with 0 peers", refused0)
    b4.send("release")
    b4.expect("< ended ")
    b4.expect("exit ")
    b4.p.stdin.close()
finally:
    comp_proc.terminate()
    try:
        comp_proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        comp_proc.kill()

sys.exit(0 if fails == 0 else 1)
PYEOF

    cat >"$lw/inner.sh" <<'SHEOF'
#!/bin/sh
set -eu
W=$1; SRC=$2; PEERS=$3; CLIENT=$4
touch "$W/home"
mount --bind /proc/self/ns/net "$W/home"
ip link add extdisplay0 type veth peer name extdisplaypeer
ip link set extdisplay0 up
ip link set extdisplaypeer up
# A non-Thunderbolt link (stands in for Ethernet or Wi-Fi) with a separate sender.
touch "$W/lan-peer-net"
unshare --net="$W/lan-peer-net" true
ip link add xnet0 type veth peer name xnetpeer netns "$W/lan-peer-net"
lan_ll=fe80::1
ip link set xnet0 up
ip -6 addr add "$lan_ll/64" dev xnet0 nodad
nsenter --net="$W/lan-peer-net" ip link set xnetpeer up
nsenter --net="$W/lan-peer-net" ip -6 addr add fe80::2/64 dev xnetpeer nodad
# The shipped inbound filter, verbatim from network-client, with the sets that
# sync_tb_filter fills for a verified thunderbolt-net interface.
awk '/^ip netns exec "\$NS" nft -f - <<.EOF.$/{f=1;next} /^EOF$/{if(f)exit} f' "$SRC/link/network-client" >"$W/locachy-filter.nft"
test -s "$W/locachy-filter.nft"
nft -f "$W/locachy-filter.nft"
ext_port=$("$W/extdisplay-broker" --print-port)
mdns_port=$(awk '$1 == "#define" && $2 == "EXTDISPLAY_DISCOVERY_PORT" {print $3; exit}' \
    "$SRC/progs/extdisplay-broker-protocol.h")
nft add element inet locachy-filter tb_ifaces '{ "extdisplay0" }'
nft add element inet locachy-filter tb_tcp_ports "{ $ext_port, 27184 }"
nft add element inet locachy-filter tb_udp_ports "{ $mdns_port }"
# The synthetic Mac-facing end shares this namespace; admit only its mDNS replies.
nft insert rule inet locachy-filter input iifname extdisplaypeer ip6 saddr fe80::/10 ip6 daddr '{ fe80::/10, ff02::fb }' udp dport "$mdns_port" accept
rm -rf "$W/state"
exec python3 "$W/shared-driver.py" "$W" "$SRC" "$PEERS" "$CLIENT" "$lan_ll"
SHEOF

    run_rc=0
    unshare --user --map-auto --map-root-user --net --mount --propagation private \
        sh "$lw/inner.sh" "$lw" "$src" "$peers_dir" "$client_dir" >"$lw/run.log" 2>&1 || run_rc=$?
    grep -E '^(PASS|FAIL): ' "$lw/run.log" || cat "$lw/run.log"
    sub_fails=$(awk '/^FAIL: /{n++} END{print n+0}' "$lw/run.log")
    sub_passes=$(awk '/^PASS: /{n++} END{print n+0}' "$lw/run.log")
    fails=$((fails + sub_fails))
    if [ "$run_rc" -ne 0 ] && [ "$sub_fails" -eq 0 ]; then
        note FAIL "shared-tb: concurrent driver exited $run_rc without FAIL lines: $(tail -n 10 "$lw/run.log" | tr '\n' ' ')"
    elif [ "$sub_passes" -eq 0 ]; then
        note FAIL "shared-tb: concurrent driver printed no PASS lines (exit $run_rc)"
    elif ! grep -q '^PASS: shared-tb: compute mTLS succeeds concurrently' "$lw/run.log"; then
        note FAIL "shared-tb: concurrent driver did not complete: $(tail -n 10 "$lw/run.log" | tr '\n' ' ')"
    fi
fi

echo "peers tests: $fails failed"
[ "$fails" -eq 0 ]
