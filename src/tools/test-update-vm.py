#!/usr/bin/env python3
"""Updates take effect by themselves, on the real system: the driver of
tools/test-update-vm.sh, run by test-root-boot.sh (ROOT_BOOT_DRIVER).

The guest's probe (tools/update-vm/update-probe/probe.py, a service of
process 1's) changes the installed system as an update does and judges what
process 1 did; this side drives the person's part with the emulated keyboard:
the real PAM unlock, term opened from home and kept open while process 1 is
replaced in place (twice) and while a new kernel waits, then, when the probe
asks, keys typed into term (they reach it after the replacements) and term
closed. The verdict is the probe's PASS/FAIL lines on the serial port, with
process 1's own lines there as independent evidence.
  test-update-vm.py TEST_DIRECTORY TIMEOUT_SECONDS
"""
import importlib.util
import json
from pathlib import Path
import re
import sys

_spec = importlib.util.spec_from_file_location("root_boot", Path(__file__).with_name("test-root-boot.py"))
root_boot = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(root_boot)

CHECK = re.compile(rb"update-vm: (PASS|FAIL) ([^:\r\n ]+): ([^\r\n]*)")
SUMMARY = re.compile(rb"update-vm: summary: ([0-9]+) checks, ([0-9]+) passed, ([0-9]+) failed")
TYPED = "update-vm-keys-reached-term"  # typed into term after process 1 was replaced
# Process 1's own lines (init/init.c) for what the probe did.
REQUIRED = [
    (br"init: replaced in place at ", 2, "process 1 replaced in place twice"),
    (br"init: took over: ", 2, "the new process 1 took over twice"),
    (br"init: update: the new process 1 \(/usr/local/lib/locachy/init\) did not run: status 1", 1,
     "the broken binary refused"),
    (br"init: update: service \S+ runs replaced files \(\S*/update-dummy/dummy\.sh\): restarting it", 1,
     "the dummy restarted for its script"),
    (br"init: update: service \S+ runs replaced files \(\S*/update-dummy/lib\.sh\): restarting it", 1,
     "the dummy restarted for the file it loads"),
    (br"update-vm-dummy: running script 2, library 2 ", 1, "the dummy running both new files"),
    (TYPED.encode(), 1, "keys typed into term after the replacements"),
    (br"update-vm: probe started ", 1, "the probe started"),
]
FORBIDDEN = [br"Kernel panic", br"init: cannot take over from the previous process 1",
             br"init: restarting the computer cleanly", br"lost its control socket in the re-exec",
             br"init: update: nothing is open", br"restarting by kexec", br"init: cannot run",
             br"AddressSanitizer", br"screen: none"]


def main():
    if len(sys.argv) != 3:
        raise SystemExit("Usage: test-update-vm.py TEST_DIRECTORY TIMEOUT_SECONDS")
    out = Path(sys.argv[1]).resolve()
    guest, shots, phase = None, {}, "the lock screen"
    try:
        guest = root_boot.Guest(out, float(sys.argv[2]))
        guest.wait_for(br"init: locking")
        guest.wait_for(br"init: started lock \(pid [0-9]+\)")
        guest.pump(1.5)
        guest.type(root_boot.PASSWORD)
        guest.key("ret")
        phase = "the unlock"
        guest.wait_for(br"init: unlocked")
        guest.wait_for(br"home> ")
        phase = "opening term"
        # graphical-session and files are the two builtins before term; right
        # steps linearly across tiles regardless of grid columns.
        guest.key("right")
        guest.key("right")
        guest.key("ret")
        guest.wait_for(br"term: started /bin/bash")
        guest.wait_for(br"term: shown 1")
        guest.pump(0.5)
        shots["term"] = guest.shot("term")
        phase = "the probe's request to close term"
        guest.wait_for(br"update-vm: close the program now")
        shots["term-after-updates"] = guest.shot("term-after-updates")
        phase = "keys typed into term after process 1 was replaced"
        guest.type(f"echo {TYPED} >/dev/kmsg")
        guest.key("ret")
        guest.wait_for(TYPED.encode())
        phase = "closing term"
        guest.type("exit")
        guest.key("ret")
        guest.wait_for(br"home: ended /usr/local/bin/term 0")
        phase = "the probe's summary"
        # It may already have come: look in the whole log, not only past what was waited for.
        while not SUMMARY.search((out / "serial.log").read_bytes()):
            if not guest.alive:
                raise RuntimeError("guest ended")
            guest.pump(min(0.5, guest.remaining()))
        phase = "the power-off from home"
        guest.key("end")
        guest.key("ret")
        guest.key("y")
        guest.wait_for(br"init: power off")
        while guest.alive:
            guest.pump(min(0.2, guest.remaining()))
    except (OSError, ValueError, RuntimeError) as error:
        print(f"FAIL update boot: {phase}: {error}", file=sys.stderr)
        failed_early = True
    else:
        failed_early = False
    finally:
        if guest is not None:
            guest.close()
    log = (out / "serial.log").read_bytes() if (out / "serial.log").exists() else b""
    checks = [(m[0].decode(), m[1].decode(), m[2].decode(errors="replace")) for m in CHECK.findall(log)]
    for verdict, name, detail in checks:
        print(f"{verdict} {name}: {detail}")
    failures = [f"{name}: {detail}" for verdict, name, detail in checks if verdict == "FAIL"]
    names = [name for _, name, _ in checks]
    failures += [f"{name} reported more than once" for name in sorted(set(names)) if names.count(name) > 1]
    summary = SUMMARY.search(log)
    if not summary:
        failures.append("the probe printed no summary")
    elif int(summary[1]) == 0 or int(summary[1]) != len(checks) or int(summary[2]) != int(summary[1]):
        failures.append(f"summary {summary[0].decode()!r} against {len(checks)} check lines")
    for pattern, least, what in REQUIRED:
        count = len(re.findall(pattern, log))
        if count < least:
            failures.append(f"{what}: {count} lines {pattern.decode()!r}, at least {least} expected")
    if len(re.findall(br"update-vm: probe started ", log)) > 1:
        failures.append("the probe started more than once (process 1 restarted it)")
    failures += ["unexpected " + repr(p) for p in FORBIDDEN if re.search(p, log)]
    if failed_early:
        failures.insert(0, "the driven flow did not finish")
    (out / "result.json").write_text(json.dumps({
        "passed": not failures, "checks": [{"verdict": v, "name": n, "detail": d} for v, n, d in checks],
        "screenshots": shots, "failures": failures,
        "scope": "real PAM unlock, term open across two in-place replacements of process 1, a refused broken "
                 "binary, a script service restarted for its script and for a file it loads, a new kernel "
                 "waiting for term and not started with update_apply=services; kexec itself not exercised"},
        indent=2) + "\n")
    if failures:
        print("FAIL update boot: " + "; ".join(failures), file=sys.stderr)
        return 1
    print(f"PASS guest: {len(checks)} update checks; process 1 replaced in place twice with term, home and the "
          "services kept, a broken binary refused, a script service restarted for its files, a new kernel "
          "waiting while term was open and not restarting by itself with update_apply=services")
    return 0


if __name__ == "__main__":
    sys.exit(main())
