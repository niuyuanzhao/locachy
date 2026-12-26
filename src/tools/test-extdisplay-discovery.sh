#!/bin/sh
# Exercise real scoped DNS-SD without a system daemon or a physical interface.
set -eu
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
if [ "$(uname -s)" != Linux ] || ! pkg-config --exists avahi-core; then
    printf '%s\n' 'SKIP: discovery requires Linux and avahi-core'
    exit 77
fi
build_only=
if [ "${1:-}" = --build-only ]; then
    build_only=1
    shift
fi
if [ "$#" -gt 0 ]; then
    mkdir -p "$1"
    out=$(CDPATH= cd -- "$1" && pwd)
else
    out=$(mktemp -d "${TMPDIR:-/tmp}/locachy-discovery.XXXXXX")
    trap 'rm -rf "$out"' EXIT
fi
# The base library (tools/base-library.sh), which both link; the helper with
# the flags make.sh gives it.
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
flags="-O2 -Wall -Wextra -Werror -D_GNU_SOURCE $BASE_SEC $BASE_LTO -I$src/base/include -I$src/base -I$BASE_TEST_PROTO $BASE_CFLAGS"
gcc $flags $(pkg-config --cflags avahi-core) "$src/progs/extdisplay-advertise.c" \
    $BASE_TEST_LINK $(pkg-config --libs avahi-core) -o "$out/extdisplay-advertise"
gcc $flags -I"$src/progs" -DEXTDISPLAY_DISCOVERY_PATH=\"$out/extdisplay-advertise\" \
    "$src/tools/test-extdisplay-discovery.c" "$src/progs/extdisplay-discovery.c" \
    $(pkg-config --cflags avahi-core) $BASE_TEST_LINK $(pkg-config --libs avahi-core) -o "$out/discovery-peer"
if [ -n "$build_only" ]; then exit 0; fi
printf '%s\n' 'PASS: scoped DNS-SD production helper and peer build'
if ! unshare --user --map-auto --map-root-user --net --mount true >/dev/null 2>&1; then
    printf '%s\n' 'SKIP: scoped discovery needs unprivileged user/network namespaces and subordinate IDs'
    exit 77
fi
unshare --user --map-auto --map-root-user --net --mount python3 -I - "$out" <<'PY'
import hashlib
import hmac
import json
from pathlib import Path
import queue
import shutil
import subprocess
import sys
import threading

work = Path(sys.argv[1])
peer = str(work / 'discovery-peer')
processes = []

def run(*args):
    result = subprocess.run(args, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=10)
    if result.returncode:
        raise RuntimeError(repr(args) + ': ' + result.stdout)
    return result.stdout

def launch(args, **kwargs):
    p = subprocess.Popen(args, **kwargs)
    processes.append(p)
    return p

def lines(p):
    q = queue.Queue()
    def reader():
        for line in p.stdout:
            q.put(line.rstrip())
        q.put(None)
    threading.Thread(target=reader, daemon=True).start()
    return q

def expect(q, prefix, timeout=10):
    while True:
        line = q.get(timeout=timeout)
        if line is None:
            raise RuntimeError('process exited while waiting for ' + prefix)
        if line.startswith(prefix):
            return line

try:
    ns = launch(['unshare', '--net', 'sh', '-c', 'printf ready; exec sleep 120'], stdout=subprocess.PIPE)
    assert ns.stdout.read(5) == b'ready'
    netns = '/proc/' + str(ns.pid) + '/ns/net'
    enter = ['nsenter', '-t', str(ns.pid), '-n', '--']
    for rx, tx, suffix in [('rx', 'tx', '1'), ('other', 'txother', '2')]:
        run('ip', 'link', 'add', rx, 'type', 'veth', 'peer', 'name', tx)
        run('ip', 'link', 'set', rx, 'netns', str(ns.pid))
        run(*enter, 'ip', 'link', 'set', rx, 'up')
        run(*enter, 'ip', '-6', 'addr', 'replace', 'fe80::' + suffix + '/64', 'dev', rx, 'nodad')
        run('ip', 'link', 'set', 'dev', tx, 'up')
        run('ip', '-6', 'addr', 'replace', 'fe80::' + suffix + '0/64', 'dev', tx, 'nodad')
    index = json.loads(run(*enter, 'ip', '-j', 'link', 'show', 'rx'))[0]['ifindex']
    if shutil.which('tcpdump'):
        packet_log = (work / 'packets.log').open('w')
        launch(['tcpdump', '-i', 'tx', '-n', '-vv', '-l', 'udp', 'port', '5353'],
               stdout=packet_log, stderr=subprocess.DEVNULL)
    visible = launch([peer, 'browse', 'tx', '30'], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    hidden = launch([peer, 'browse', 'txother', '30'], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    vq, hq = lines(visible), lines(hidden)
    expect(vq, 'BROWSING')
    expect(hq, 'BROWSING')
    advert_log = (work / 'advertise.log').open('w')
    nonce = bytes(range(16))
    tags = [hmac.new(bytes([i]) * 16, b'locachy-extdisplay-tag' + nonce, hashlib.sha256).hexdigest()[:16]
            for i in range(32)]
    advert = launch([peer, 'advertise', netns, str(index), 'fe80::1', nonce.hex(), *tags],
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=advert_log, text=True)
    aq = lines(advert)
    ready = expect(aq, 'READY ')
    child = int(ready.split()[1])
    status = Path('/proc/' + str(child) + '/status').read_text()
    fields = dict(line.split(':', 1) for line in status.splitlines() if ':' in line)
    assert fields['Uid'].split() == ['65534'] * 4, fields['Uid']
    assert fields['NoNewPrivs'].strip() == '1'
    assert fields['Seccomp'].strip() == '2'
    assert int(fields['CapEff'].strip(), 16) == 0
    print('PASS: DNS-SD responder is nobody, capability-free, no_new_privs and seccomp filtered', flush=True)
    match = expect(vq, 'FOUND ').split()
    assert match[:2] == ['FOUND', 'fe80::1'] and match[3:5] == ['AAAA-AAAA-AAAA-AAAA-AAAA-AAAA-AA', nonce.hex()], match
    assert match[5:] == [''.join(tags[:15]), ''.join(tags[15:30]), ''.join(tags[30:])], match
    extra = []
    while True:
        instance = vq.get(timeout=10)
        if instance is None or instance.startswith('INSTANCE '):
            break
        extra.append(instance)
    assert instance == 'INSTANCE LOCachy-0102030405060708', instance
    assert extra == [], extra  # neither PAIR, DOES nor WIRELESS on the cable
    print('PASS: DNS-SD pv=4 carries exactly n, code and the 32 tags in 15/15/2 groups, with no hostid, no o and no w', flush=True)
    advert.stdin.write('stop\n')
    advert.stdin.flush()
    expect(aq, 'STOPPED')
    assert advert.wait(timeout=5) == 0, (work / 'advertise.log').read_text()
    expect(vq, 'REMOVED')
    print('PASS: stopping the pairing advertisement sends a DNS-SD goodbye', flush=True)
    assert hidden.wait(timeout=35) == 0, hidden.stderr.read()
    hidden_result = expect(hq, 'RESULT ')
    assert 'found=0' in hidden_result and 'invalid=0' in hidden_result, hidden_result
    print('PASS: no advertisement is visible on the unselected interface', flush=True)
    assert visible.wait(timeout=5) == 0, visible.stderr.read()

    def lookup(iface):
        return launch([peer, 'lookup', iface, '12'], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

    restarted = launch(advert.args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=advert_log, text=True)
    rq = lines(restarted)
    expect(rq, 'READY ')
    output, error = lookup('tx').communicate(timeout=13)
    assert instance in output.splitlines() and ' '.join(match) in output.splitlines(), (output, error)
    restarted.stdin.write('stop\n')
    restarted.stdin.flush()
    expect(rq, 'STOPPED')
    assert restarted.wait(timeout=5) == 0
    print('PASS: restarting discovery with the same offer preserves the service instance and TXT', flush=True)

    other_index = json.loads(run(*enter, 'ip', '-j', 'link', 'show', 'other'))[0]['ifindex']
    dual = launch([*advert.args[:6], '--second-wireless', str(other_index), 'fe80::2', '--does', 'sn', *tags],
                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=advert_log, text=True)
    dq = lines(dual)
    expect(dq, 'READY ')
    # The wireless interface publishes under its own name: the offer's token
    # complemented (01..08 -> fe..f7).
    wireless_instance = 'INSTANCE LOCachy-' + bytes(0xff - b for b in range(1, 9)).hex()
    for iface, address, wireless, want in [('tx', 'fe80::1', False, instance),
                                           ('txother', 'fe80::2', True, wireless_instance)]:
        output, error = lookup(iface).communicate(timeout=13)
        reply = output.splitlines()
        found = next((x for x in reply if x.startswith('FOUND ')), '')
        assert found.split() == ['FOUND', address, match[2], '-', *match[4:]], (found, error)
        assert ('WIRELESS' in reply) == wireless, (iface, reply)
        assert [x for x in reply if x.startswith('DOES ')] == ['DOES sn'], (iface, reply)
        assert [x for x in reply if x.startswith('INSTANCE ')] == [want], (reply, want)
    dual.stdin.write('stop\n')
    dual.stdin.flush()
    expect(dq, 'STOPPED')
    assert dual.wait(timeout=5) == 0
    print('PASS: one responder advertises the matching link-local address on each interface without a code', flush=True)
    print('PASS: only the wireless interface publishes w=1, under its own instance and host name', flush=True)
    print('PASS: o is published on every interface as the offer has it, and not at all without it', flush=True)
    print('PASS: scoped discovery lifecycle (no system daemon, unicast DNS or default route)', flush=True)
except Exception:
    if (work / 'packets.log').exists():
        print((work / 'packets.log').read_text(), flush=True)
    if (work / 'advertise.log').exists():
        print((work / 'advertise.log').read_text(), flush=True)
    for p in processes:
        print('PROCESS', p.args, 'exit', p.poll(), flush=True)
        if p.poll() is not None and p.stderr:
            print(p.stderr.read(), flush=True)
    raise
finally:
    for p in reversed(processes):
        if p.poll() is None:
            p.terminate()
        try:
            p.wait(timeout=3)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait(timeout=3)
PY
