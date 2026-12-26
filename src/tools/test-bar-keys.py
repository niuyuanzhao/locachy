#!/usr/bin/env python3
"""test-bar-keys.py DEVICE... -- PROGRAM [ARG...]: PROGRAM (locachy-bar) with
the keyboards DEVICE... as locachy-seat gives them: a socket at
LOCACHY_BAR_KEYS, a "keys" message with the open devices. PROGRAM keeps this
process's id (the tests signal it); a child holds the other end until
PROGRAM ends, as seat does while it runs, reading what PROGRAM sends on it.
With LOCACHY_TEST_BAR_MESSAGES=FILE, append one line per packet, with fields
separated by spaces."""
import os
import socket
import sys

if "--" not in sys.argv[1:] or sys.argv.index("--") == len(sys.argv) - 1:
    sys.exit(__doc__)
split = sys.argv.index("--")
devices, program = sys.argv[1:split], sys.argv[split + 1:]
ours, theirs = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
fds = [os.open(d, os.O_RDONLY | os.O_NONBLOCK | os.O_CLOEXEC) for d in devices]
messages = os.environ.pop("LOCACHY_TEST_BAR_MESSAGES", "")
if os.fork() == 0:
    theirs.close()
    log = open(messages, "ab", buffering=0) if messages else None
    socket.send_fds(ours, [b"keys"], fds)
    for fd in fds:
        os.close(fd)
    while packet := ours.recv(65536):
        if log is not None:
            log.write(packet.replace(b"\0", b" ").replace(b"\n", b"\\n") + b"\n")
    os._exit(0)
ours.close()
for fd in fds:
    os.close(fd)
os.set_inheritable(theirs.fileno(), True)
os.environ["LOCACHY_BAR_KEYS"] = str(theirs.fileno())
os.execv(program[0], program)
