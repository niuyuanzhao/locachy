#!/usr/bin/env python3
"""The guest half of tools/test-update-vm.sh: updates take effect by
themselves, on the booted test image, with process 1 as it runs there.

It runs as a service of process 1's (rc.conf service_NAME, root), from the
user's Documents (test-root-boot.sh's ROOT_BOOT_FILES). Beside it runs the
dummy service (../update-dummy/dummy.sh). Once the program the driver opens
(PROGRAM) is open, it changes the installed system as an update does and asks
process 1 to look (update-scan on its power socket), then judges what process
1 did by the processes, /proc/1/exe, /run/locachy/update-state and process 1's
kernel log lines. Each check is one line in the kernel log, which reaches the
serial port:
  update-vm: PASS NAME: what it showed
  update-vm: FAIL NAME: why
  update-vm: summary: N checks, P passed, F failed
Every check in CHECKS gets exactly one line, also when it cannot run. Once the
kernel step no longer waits for the program, it asks the driver to close it
("update-vm: close the program now"). After the summary it stays (a service
that ended would be started again).
"""
import errno
import os
from pathlib import Path
import re
import select
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import time
import traceback

sys.dont_write_bytecode = True  # nothing written beside the installed helpers

LIB = Path("/usr/local/lib/locachy")
INIT = LIB / "init"                        # process 1, as make.sh installs it
SOURCE = Path("/usr/local/src/locachy")    # make-root.sh's sources stage
POWER_SOCK = "/run/locachy/power.sock"
STATE = Path("/run/locachy/update-state")
BOOT_TARGET = Path("/var/lib/locachy/boot-target")
SWAP_MARK = Path("/var/lib/locachy/kernel-swap")
RC_CONF = Path("/etc/locachy/rc.conf")
CGROUP = Path("/sys/fs/cgroup")
KEXEC = "/usr/bin/kexec"
UKI = "/efi/EFI/locachy/locachy.efi"       # the image on the test image's ESP
PROGRAM = "/usr/local/bin/term"            # what the driver opens from home
HERE = Path(os.path.abspath(__file__)).parent
DUMMY = HERE.parent / "update-dummy" / "dummy.sh"
DUMMY_LIB = DUMMY.with_name("lib.sh")
BROKEN_SAYS = "deliberately broken process 1 (update acceptance)"
PROGRAM_WAIT = 300   # s from the probe's start: boot, unlock and opening the program
SCAN_WAIT = 60       # s: a scan (process 1 kills one after 30 s) and the 10 s between re-execs

CHECKS = [
    ("baseline", "a scan of the freshly booted system finds nothing to do"),
    ("init-replaced", "a byte-different process 1 replaces the running one in place"),
    ("init-handover-services", "every service process survives the replacement"),
    ("init-handover-programs", "every open program's process survives the replacement"),
    ("init-broken-refused", "a binary failing --check-reexec is refused with its reason"),
    ("init-restored", "a good binary again: replaced in place, everything kept"),
    ("service-script-restart", "a service whose script was replaced restarts on the new script"),
    ("service-no-repeat", "the restarted service is not restarted again by the next scan"),
    ("service-sibling-restart", "a service whose script loads a replaced file restarts"),
    ("kernel-waits-for-program", "another kernel waits while a program is open"),
    ("kernel-manual-when-services", "update_apply=services: no restart even with nothing open"),
    ("kernel-restored", "the boot target naming the running kernel again: nothing pending"),
]
results = {}
close_safe = True   # closing the program cannot start a full restart
close_asked = False


class Failure(Exception):
    """What a check found wrong, in words."""


def say(text):
    """One line in the kernel log, as process 1 writes its own (base/say.c)."""
    line = ("<6>update-vm: " + " ".join(str(text).split()))[:900] + "\n"
    fd = os.open("/dev/kmsg", os.O_WRONLY | os.O_CLOEXEC)
    try:
        os.write(fd, line.encode("utf-8", "replace"))
    finally:
        os.close(fd)


def report(name, ok, detail):
    if name in results:
        return
    results[name] = ok
    say(f"{'PASS' if ok else 'FAIL'} {name}: {detail}")


def check(name, problems, detail):
    report(name, not problems, "; ".join(problems) if problems else detail)


def step(names, fn, *args):
    """Run one step; the checks it did not report fail with its reason."""
    try:
        fn(*args)
        why = "the step ended without judging it"
    except Failure as e:
        why = str(e)
    except Exception as e:  # a fault of the probe itself: said, then the next step
        where = traceback.extract_tb(e.__traceback__)[-1]
        why = f"probe error {type(e).__name__}: {e} (line {where.lineno})"
    for name in names:
        report(name, False, "not checked: " + why)


class Kmsg:
    """The kernel log from a mark on, line by line (/dev/kmsg records)."""

    def __init__(self):
        self.fd = os.open("/dev/kmsg", os.O_RDONLY | os.O_NONBLOCK | os.O_CLOEXEC)
        self.mark()

    def mark(self):
        os.lseek(self.fd, 0, os.SEEK_END)
        self.lines, self.cursor = [], 0

    def _read(self, until):
        while True:
            try:
                record = os.read(self.fd, 8192)
            except BlockingIOError:
                left = until - time.monotonic()
                if left <= 0:
                    return False
                select.select([self.fd], [], [], min(left, 1.0))
                continue
            except OSError as e:
                if e.errno == errno.EPIPE:  # overwritten before it was read
                    continue
                raise
            message = record.decode("utf-8", "replace").partition(";")[2]
            self.lines.append(message.split("\n", 1)[0])
            return True

    def wait(self, pattern, timeout):
        """The first line after the last one waited for that matches, or None."""
        expression = re.compile(pattern)
        until = time.monotonic() + timeout
        while True:
            while self.cursor < len(self.lines):
                self.cursor += 1
                match = expression.search(self.lines[self.cursor - 1])
                if match:
                    return match
            if not self._read(until):
                return None

    def seen(self, pattern):
        """Every line since the mark that matches."""
        while self._read(time.monotonic()):
            pass
        return [line for line in self.lines if re.search(pattern, line)]

    def said(self):
        """Process 1's last update lines, for a reason."""
        lines = self.seen(r"^init: (update|replaced|took over|cannot|service)")[-3:]
        return f" (process 1 said: {' | '.join(lines)})" if lines else " (process 1 said nothing about it)"


def read_state():
    try:
        text = STATE.read_text()
    except FileNotFoundError:
        return {}
    state = {}
    for line in text.splitlines():
        key, eq, value = line.partition("=")
        if eq and key:
            state[key] = value
    return state


def brief(state):
    keys = ("state", "restarted", "stale_programs", "kernel", "restart_why", "method", "method_reason",
            "blockers", "error")
    return " ".join(f"{k}={state[k]}" for k in keys if k in state) or "(no state file)"


def items(value):
    return [x for x in (value or "").split(",") if x]


def wait_state(test, timeout, what):
    until = time.monotonic() + timeout
    while True:
        state = read_state()
        if test(state):
            return state
        if time.monotonic() >= until:
            raise Failure(f"{what} not in the state file within {timeout} s: {brief(state)}")
        time.sleep(0.2)


def settled(state):
    return state.get("state") in ("idle", "services")


def update_scan():
    """update-scan on process 1's root-only power socket, as make.sh asks."""
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET | socket.SOCK_CLOEXEC) as s:
            s.settimeout(5)
            s.connect(POWER_SOCK)
            s.send(b"update-scan")
            reply = s.recv(128).decode("utf-8", "replace") or "connection closed"
    except OSError as e:
        reply = str(e)
    if reply != "ok":
        raise Failure(f"update-scan on {POWER_SOCK}: {reply}")


def scan(k):
    """update-scan, then process 1's "update check" line."""
    k.mark()
    update_scan()
    match = k.wait(r"^init: update check: .*", SCAN_WAIT)
    if not match:
        raise Failure(f"no update check within {SCAN_WAIT} s of update-scan" + k.said())
    return match.group(0)


def read_text(path):
    try:
        return Path(path).read_text().strip()
    except OSError:
        return ""


def managed():
    """The processes in a service's (svc-NAME) or a program's (pN) cgroup:
    pid -> (cgroup, parent, start time, command name)."""
    out = {}
    for d in CGROUP.iterdir():
        if not (d.name.startswith("svc-") or re.fullmatch(r"p[0-9]+", d.name)):
            continue
        for pid in map(int, read_text(d / "cgroup.procs").split()):
            text, cgroup = read_text(f"/proc/{pid}/stat"), read_text(f"/proc/{pid}/cgroup")
            if ")" not in text or f"0::/{d.name}" not in cgroup.splitlines():
                continue
            fields = text[text.rindex(")") + 2:].split()  # field 3 (state) on; 22 is the start
            out[pid] = ("/" + d.name, int(fields[1]), int(fields[19]), read_text(f"/proc/{pid}/comm"))
    return out


def stable(skip):
    """What process 1 hands over: each service's and program's own process
    (process 1's child) and their children, there in two looks 2 s apart
    (helpers that come and go are left out), less the cgroups in skip."""
    first = managed()
    time.sleep(2)
    both = {p: v for p, v in managed().items() if p in first and first[p][:3] == v[:3] and v[0] not in skip}
    mains = {p for p, v in both.items() if v[1] == 1}
    return {p: v for p, v in both.items() if p in mains or v[1] in mains}


def lost(kept):
    """The processes of kept that are not there now as they were."""
    now = managed()
    return [f"{p} {v[3]} in {v[0]}" for p, v in sorted(kept.items()) if p not in now or now[p][:3] != v[:3]]


def handover(kept, prefix):
    part = {p: v for p, v in kept.items() if v[0].startswith(prefix)}
    gone = lost(part)
    names = ", ".join(sorted({f"{v[3]} ({v[0]})" for v in part.values()}))
    return part, gone, names


def identity(path):
    st = os.stat(path)  # /proc/1/exe: the file process 1 runs, named or not
    return st.st_dev, st.st_ino


def install_init(source):
    """Process 1 installed as make.sh installs it: base-library.sh's
    install_file --keep-prev (init.new, the old one kept as init.prev, mv -f)."""
    library = SOURCE / "tools" / "base-library.sh"
    if not library.is_file():
        raise Failure(f"{library} is missing (make-root.sh's sources stage)")
    run = subprocess.run(["sh", "-c", '. "$src/tools/base-library.sh" && install_file --keep-prev 755 "$1" "$2"',
                          "sh", str(source), str(INIT)], env=dict(os.environ, src=str(SOURCE)),
                         stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=120)
    if run.returncode:
        raise Failure(f"install_file --keep-prev {INIT}: status {run.returncode}: {run.stderr.strip()[-300:]}")
    return identity(INIT)


def replace_file(path, old, new):
    """path with old changed to new as an update replaces a file: a new file
    beside it renamed over it (as install_file does)."""
    text = path.read_text()
    if old not in text:
        raise Failure(f"{path} has no {old!r}")
    st = path.stat()
    staged = path.with_name(path.name + ".new")
    staged.write_text(text.replace(old, new, 1))
    os.chown(staged, st.st_uid, st.st_gid)
    os.chmod(staged, stat.S_IMODE(st.st_mode))
    os.replace(staged, path)


def program_frame():
    """PROGRAM's process in a program's cgroup: (pid, cgroup), or None."""
    for pid, v in managed().items():
        if re.fullmatch(r"/p[0-9]+", v[0]) and v[1] == 1:
            try:
                if os.readlink(f"/proc/{pid}/exe") == PROGRAM:
                    return pid, v[0]
            except OSError:
                pass
    return None


def service_main(cgroup):
    return next((p for p, v in managed().items() if v[0] == cgroup and v[1] == 1), None)


def dummy_service():
    """The dummy's service: its name (rc.conf's, tools/test-update-vm.sh) and
    its own process."""
    for pid, v in managed().items():
        try:
            args = Path(f"/proc/{pid}/cmdline").read_bytes().decode("utf-8", "replace").split("\0")
        except OSError:
            continue
        if v[0].startswith("/svc-") and str(DUMMY) in args and service_main(v[0]):
            return v[0][len("/svc-"):], service_main(v[0])
    raise Failure(f"no service runs {DUMMY}")


def baseline(k):
    line = scan(k)
    state = wait_state(settled, 15, "state idle or services")
    problems = [f"process 1 logged {line!r}"] if line != "init: update check: done" else []
    problems += [f"{key}={state[key]}" for key in ("restarted", "stale_programs", "kernel", "error") if state.get(key)]
    check("baseline", problems, f"{line}; {brief(state)}")


def init_swap(k, tmp, original, own):
    kept = stable({own})
    before = identity("/proc/1/exe")
    variant = tmp / "init-variant-1"
    variant.write_bytes(original + b"\nupdate acceptance: process 1, variant 1\n")  # past the ELF's segments
    new = install_init(variant)
    k.mark()
    update_scan()
    if not k.wait(r"^init: replaced in place at ", SCAN_WAIT):
        raise Failure(f"process 1 was not replaced within {SCAN_WAIT} s{k.said()}; state: {brief(read_state())}")
    line = k.wait(r"^init: update check: .*", SCAN_WAIT)
    state = wait_state(settled, 15, "state idle or services")
    time.sleep(3)  # a program that lost its control socket in the re-exec is ended at once
    running = identity("/proc/1/exe")
    problems = [] if running == new else [f"/proc/1/exe is {running}, the installed file {new}"]
    problems += ["/proc/1/exe did not change"] if running == before else []
    problems += [] if line else ["the new process 1 logged no update check"]
    problems += [f"{key}={state[key]} (only process 1 changed)" for key in ("restarted", "stale_programs", "error")
                 if state.get(key)]
    check("init-replaced", problems, f"/proc/1/exe {before} -> {running}; {brief(state)}")
    for name, prefix in (("init-handover-services", "/svc-"), ("init-handover-programs", "/p")):
        part, gone, names = handover(kept, prefix)
        problems = [f"not kept: {', '.join(gone)}"] if gone else []
        problems += [] if part else ["nothing was there to keep"]
        check(name, problems, f"{len(part)} processes kept: {names}")


def init_broken(k, tmp):
    before = identity("/proc/1/exe")
    broken = tmp / "init-broken"
    broken.write_text(f"#!/bin/sh\necho '{BROKEN_SAYS}' >&2\nexit 1\n")
    install_init(broken)
    k.mark()
    update_scan()
    refused = k.wait(r"^init: update: the new process 1 .* did not run", SCAN_WAIT)
    state = wait_state(lambda s: s.get("state") == "failed", 15, "state failed")
    problems = [] if refused else [f"process 1 logged no refusal{k.said()}"]
    problems += [] if identity("/proc/1/exe") == before else ["/proc/1/exe changed"]
    problems += ["process 1 was replaced"] if k.seen(r"^init: replaced in place") else []
    problems += [] if BROKEN_SAYS in state.get("error", "") else [f"error= does not carry the binary's reason: {state.get('error')!r}"]
    check("init-broken-refused", problems, f"error={state.get('error')}")


def init_restored(k, tmp, original, own):
    kept = stable({own})
    variant = tmp / "init-variant-2"
    variant.write_bytes(original + b"\nupdate acceptance: process 1, variant 2\n")
    new = install_init(variant)
    say("note: init.prev is now the binary that failed --check-reexec (install_file --keep-prev keeps the file it replaces)")
    k.mark()
    update_scan()
    if not k.wait(r"^init: replaced in place at ", SCAN_WAIT):
        raise Failure(f"process 1 was not replaced within {SCAN_WAIT} s{k.said()}; state: {brief(read_state())}")
    state = wait_state(lambda s: settled(s) and not s.get("error"), 15, "state idle or services without error")
    time.sleep(3)
    running = identity("/proc/1/exe")
    gone = lost(kept)
    problems = [] if running == new else [f"/proc/1/exe is {running}, the installed file {new}"]
    problems += [f"not kept: {', '.join(gone)}"] if gone else []
    check("init-restored", problems, f"/proc/1/exe {running}; {len(kept)} processes kept; {brief(state)}")


def service_restarts(k, own):
    name, first = dummy_service()
    cgroup = "/svc-" + name
    kept = stable({own, cgroup})
    replace_file(DUMMY, "script_version=1", "script_version=2")
    line = scan(k)
    state = wait_state(lambda s: name in items(s.get("restarted")), 15, f"restarted={name}")
    started = k.wait(r"^update-vm-dummy: running script 2, library 1 \(pid [0-9]+\)", SCAN_WAIT)
    second = service_main(cgroup)
    gone = lost(kept)
    problems = [] if started else [f"the dummy did not start on script 2 within {SCAN_WAIT} s"]
    problems += [] if second and second != first else [f"its process is {second}, was {first}"]
    problems += [] if k.seen(rf"^init: update: service {re.escape(name)} runs replaced files \(.*/dummy\.sh\)") else \
        ["process 1 did not name dummy.sh as replaced"]
    problems += [f"not kept: {', '.join(gone)}"] if gone else []
    check("service-script-restart", problems, f"{line}; pid {first} -> {second}; {len(kept)} other processes kept")

    line = scan(k)
    state = wait_state(lambda s: settled(s) and name not in items(s.get("restarted")), 15,
                       f"state idle or services without restarted={name}")
    time.sleep(6)  # a restart would start it again 5 s after it ended
    now = service_main(cgroup)
    problems = [f"process 1 logged {line!r}"] if name in line else []
    problems += [] if now == second else [f"its process is {now}, was {second}"]
    check("service-no-repeat", problems, f"{line}; pid {now}; {brief(state)}")

    replace_file(DUMMY_LIB, "library_version=1", "library_version=2")
    line = scan(k)
    wait_state(lambda s: name in items(s.get("restarted")), 15, f"restarted={name}")
    started = k.wait(r"^update-vm-dummy: running script 2, library 2 \(pid [0-9]+\)", SCAN_WAIT)
    third = service_main(cgroup)
    gone = lost(kept)
    problems = [] if started else [f"the dummy did not start on library 2 within {SCAN_WAIT} s"]
    problems += [] if third and third != second else [f"its process is {third}, was {second}"]
    problems += [] if k.seen(rf"^init: update: service {re.escape(name)} runs replaced files \(.*/lib\.sh\)") else \
        ["process 1 did not name lib.sh as replaced"]
    problems += [f"not kept: {', '.join(gone)}"] if gone else []
    check("service-sibling-restart", problems, f"{line}; pid {second} -> {third}")


def set_update_apply(k, value):
    """rc.conf's update_apply through the shared configuration transaction,
    then SIGHUP to process 1 (as settings does); its settings line confirms."""
    import locachy_config
    k.mark()
    locachy_config.update(RC_CONF, {"update_apply": value})
    os.kill(1, signal.SIGHUP)
    if not k.wait(rf"^init: settings: .*update_apply {value},", 30):
        raise Failure(f"process 1 did not read update_apply={value} within 30 s" + k.said())


def ask_close(k):
    """The driver closes the program (and types in it first)."""
    global close_asked
    close_asked = True
    say("close the program now")
    until = time.monotonic() + 120
    while program_frame() and time.monotonic() < until:
        time.sleep(0.5)
    if program_frame():
        raise Failure("the program was not closed within 120 s")


def kernel_waits(k, running, fake, kexec_expected):
    line = scan(k)
    state = wait_state(lambda s: s.get("state") == "waiting_restart", 15, "state waiting_restart")
    want = "program:" + Path(PROGRAM).name
    problems = [] if line.startswith("init: update check: restart for kernel") else [f"process 1 logged {line!r}"]
    problems += [] if state.get("restart_why") == "kernel" else [f"restart_why={state.get('restart_why')!r}"]
    problems += [] if state.get("kernel") == f"{running} {fake}" else [f"kernel={state.get('kernel')!r}"]
    if kexec_expected:
        problems += [] if (state.get("method"), state.get("method_reason")) == ("kexec", "") else \
            [f"method={state.get('method')!r} method_reason={state.get('method_reason')!r}, kexec expected"]
    elif state.get("method") != "reboot" or not state.get("method_reason"):
        problems.append(f"method={state.get('method')!r} method_reason={state.get('method_reason')!r}: "
                        f"{KEXEC} or {UKI} is not there, so a firmware restart with its reason was expected")
    problems += [] if want in items(state.get("blockers")) else [f"blockers={state.get('blockers')!r} lacks {want}"]
    problems += [f"error={state['error']}"] if state.get("error") else []
    time.sleep(5)
    later = read_state()
    problems += [] if later.get("state") == "waiting_restart" else [f"5 s later: {brief(later)}"]
    problems += [f"{SWAP_MARK} was written"] if SWAP_MARK.exists() else []
    problems += [f"process 1 began a restart: {' | '.join(started)}"] if (started := k.seen(r"^init: update: nothing is open")) else []
    check("kernel-waits-for-program", problems, f"update_apply=all, still waiting 5 s later; {brief(state)}")


def kernel_manual(k):
    global close_safe
    set_update_apply(k, "services")
    close_safe = True
    if not k.wait(r"^init: update check: restart for kernel", SCAN_WAIT):
        raise Failure("process 1 did not look again after update_apply changed" + k.said())
    want = "program:" + Path(PROGRAM).name
    wait_state(lambda s: s.get("state") == "waiting_restart" and want in items(s.get("blockers")), 15,
               f"state waiting_restart with {want}")
    ask_close(k)
    state = wait_state(lambda s: s.get("state") == "waiting_restart" and not s.get("blockers"), 20,
                       "state waiting_restart with no blockers")
    time.sleep(5)
    later = read_state()
    problems = [] if later.get("state") == "waiting_restart" and not later.get("blockers") else [f"5 s later: {brief(later)}"]
    problems += [f"{SWAP_MARK} was written"] if SWAP_MARK.exists() else []
    swaps = k.seen(r"^init: update: (nothing is open|.*restarting by kexec|.*restarting through the firmware)")
    problems += [f"process 1 began a restart: {' | '.join(swaps)}"] if swaps else []
    check("kernel-manual-when-services", problems, f"the program closed, nothing restarts; {brief(state)}")


def kernel_restore(k, original):
    """The boot target as it was; nothing pending once process 1 looked."""
    import locachy_config
    global close_safe
    problems = []
    if not close_safe:  # stopped before update_apply=services: no restart may start when the program closes
        try:
            set_update_apply(k, "services")
            close_safe = True
        except Failure as e:
            problems.append(str(e))
    if original is None:
        locachy_config.remove(BOOT_TARGET)
    else:
        locachy_config.transaction(BOOT_TARGET, lambda _old: original, mode=0o644)
    line = scan(k)
    state = wait_state(lambda s: settled(s) and "kernel" not in s and "restart_why" not in s, 15,
                       "state idle or services with no kernel pending")
    close_safe = True  # process 1 no longer waits for a full restart
    check("kernel-restored", problems,
          f"boot target {'removed' if original is None else 'as it was'}; {line}; {brief(state)}")


def kernel_restart(k):
    """A boot target naming another kernel: a full restart waits while a
    program is open (update_apply=all, the default), and does not start by
    itself with update_apply=services even once nothing is open, so no swap
    happens in this run; kexec itself is not exercised."""
    global close_safe
    sys.path.insert(0, str(LIB))
    import locachy_config
    running = os.uname().release
    fake = running + "-update-acceptance"
    cmdline = Path("/proc/cmdline").read_text().strip()
    original = BOOT_TARGET.read_bytes() if BOOT_TARGET.exists() else None
    kexec_expected = os.access(KEXEC, os.X_OK) and os.access(UKI, os.R_OK)
    text = f"release={fake}\nuki={UKI}\ncmdline={cmdline}\nkexec=1\nkexec_reason=\n".encode()
    os.makedirs(BOOT_TARGET.parent, 0o755, exist_ok=True)
    close_safe = False
    try:
        locachy_config.transaction(BOOT_TARGET, lambda _old: text, mode=0o644)
        step(["kernel-waits-for-program"], kernel_waits, k, running, fake, kexec_expected)
        step(["kernel-manual-when-services"], kernel_manual, k)
    finally:
        step(["kernel-restored"], kernel_restore, k, original)


def main():
    k = Kmsg()
    say(f"probe started (pid {os.getpid()})")
    own = next((line[3:] for line in read_text("/proc/self/cgroup").splitlines() if line.startswith("0::")), "")
    why = None
    try:
        until = time.monotonic() + PROGRAM_WAIT
        while not program_frame() and time.monotonic() < until:
            time.sleep(1)
        if not program_frame():
            why = f"{PROGRAM} was not open within {PROGRAM_WAIT} s"
        else:
            time.sleep(3)  # its screen handed over
            tmp = Path(tempfile.mkdtemp(prefix="update-vm.", dir="/run"))
            original = INIT.read_bytes()
            step(["baseline"], baseline, k)
            step(["init-replaced", "init-handover-services", "init-handover-programs"], init_swap, k, tmp, original, own)
            step(["init-broken-refused"], init_broken, k, tmp)
            step(["init-restored"], init_restored, k, tmp, original, own)
            step(["service-script-restart", "service-no-repeat", "service-sibling-restart"], service_restarts, k, own)
            step(["kernel-waits-for-program", "kernel-manual-when-services", "kernel-restored"], kernel_restart, k)
    except Exception as e:
        why = f"probe error {type(e).__name__}: {e}"
    finally:
        if not close_asked and close_safe:
            try:
                ask_close(k)
            except Failure as e:
                say(f"note: {e}")
        elif not close_safe:
            say("note: the program is left open: a full restart could start once it closes")
        for name, _ in CHECKS:
            report(name, False, "not run: " + (why or "the probe stopped before it"))
        passed = sum(results.values())
        say(f"summary: {len(CHECKS)} checks, {passed} passed, {len(CHECKS) - passed} failed")
    while True:  # a service that ended would be started again
        signal.pause()


if __name__ == "__main__":
    main()
