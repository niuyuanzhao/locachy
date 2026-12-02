#!/usr/bin/env python3
"""The battery sleep hook against the real battery-history daemon.

Usage:
  python3 -I src/tools/test-battery-sleep-hook.py BATTERY_HISTORY_BINARY SCRATCH_DIR

The binary must be named battery-history (the hook checks /proc/PID/comm).
Fixture power_supply, history and rc.conf directories; no device, no root:
  - pre with the service running: release, flush, "ok" acknowledgement, exit 0
  - pre when the release cannot be confirmed: "error" acknowledgement, exit 1
  - pre when the service does not answer (stopped): exit 1 after the limit
  - an rc.conf change reaches the service through its own watch (no SIGHUP)
  - post, usage, and a stopped service (service.pid removed at exit)
"""
import os
from pathlib import Path
import signal
import subprocess
import sys
import time

SOURCE = Path(__file__).resolve().parents[1]
HOOK = SOURCE / "link/battery-sleep-hook"
FAILS = 0


def check(label, ok, detail=""):
    global FAILS
    if ok:
        print(f"PASS: {label}", flush=True)
    else:
        FAILS += 1
        print(f"FAIL: {label}{': ' + detail if detail else ''}", flush=True)


def put(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="ascii")


def wait_for(predicate, seconds=10.0):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if predicate():
            return True
        time.sleep(0.05)
    return predicate()


def charge_status(hist):
    try:
        lines = (hist / "charge-status").read_text(encoding="ascii").splitlines()
    except OSError:
        return []
    return [line.split() for line in lines[1:]]


def run_hook(env, *args):
    return subprocess.run(["sh", str(HOOK), *args], env=env, capture_output=True, text=True, timeout=30)


def main():
    if len(sys.argv) != 3:
        print("usage: test-battery-sleep-hook.py BATTERY_HISTORY_BINARY SCRATCH_DIR", file=sys.stderr)
        return 2
    binary = Path(sys.argv[1]).resolve()
    scratch = Path(sys.argv[2]).resolve()
    if binary.name != "battery-history":
        print("the daemon binary must be named battery-history", file=sys.stderr)
        return 2
    sysfs, hist, rc = scratch / "sys", scratch / "hist", scratch / "rc.conf"
    put(sysfs / "AC/type", "Mains\n")
    put(sysfs / "AC/online", "1\n")
    bat = sysfs / "BAT0"
    for attr, value in (("type", "Battery"), ("present", "1"), ("status", "Charging"),
                        ("manufacturer", "Fixture"), ("model_name", "Pack"), ("serial_number", "4242"),
                        ("energy_now", "25000000"), ("energy_full", "50000000"),
                        ("energy_full_design", "50000000"), ("charge_behaviour", "[auto] inhibit-charge")):
        put(bat / attr, value + "\n")
    put(rc, 'battery_charge_end="80"\n')
    hist.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, LOCACHY_POWER_SUPPLY_DIR=str(sysfs), LOCACHY_BATTERY_HISTORY_DIR=str(hist),
               LOCACHY_RC_CONF=str(rc))
    log = open(scratch / "daemon.log", "w", encoding="utf-8")
    daemon = subprocess.Popen([str(binary)], env=env, stdout=log, stderr=log, stdin=subprocess.DEVNULL)
    try:
        started = wait_for(lambda: (hist / "service.pid").is_file())
        check("the daemon records its pid in service.pid", started and
              (hist / "service.pid").read_text(encoding="ascii").strip() == str(daemon.pid))
        check("the daemon publishes charge-status with the configured limit",
              wait_for(lambda: any(r[3] == "80" for r in charge_status(hist) if len(r) == 6)),
              repr(charge_status(hist)))

        res = run_hook(env, "pre", "suspend")
        ack = (hist / "suspend-ack").read_text(encoding="ascii").split() if (hist / "suspend-ack").is_file() else []
        check("pre: service answers ok and the hook exits 0", res.returncode == 0 and
              ack[:1] == [str(daemon.pid)] and ack[2:] == ["ok"], f"rc={res.returncode} ack={ack} {res.stderr}")

        put(rc, 'battery_charge_end="90"\n')
        check("an rc.conf change reaches the service through its own watch (no SIGHUP)",
              wait_for(lambda: any(r[3] == "90" for r in charge_status(hist) if len(r) == 6)),
              repr(charge_status(hist)))

        # An inhibited pack whose release readback cannot confirm "auto" (a plain
        # file reads back the bare word): the service acknowledges "error".
        put(bat / "charge_behaviour", "auto [inhibit-charge]\n")
        res = run_hook(env, "pre", "hibernate")
        ack = (hist / "suspend-ack").read_text(encoding="ascii").split() if (hist / "suspend-ack").is_file() else []
        check("pre: an unconfirmed release answers error and the hook exits 1",
              res.returncode == 1 and ack[2:] == ["error"] and "could not release" in res.stderr,
              f"rc={res.returncode} ack={ack} {res.stderr}")
        check("pre: the failed slot is marked error in charge-status",
              any(r[0] == "BAT0" and r[2] == "error" for r in charge_status(hist) if len(r) == 6),
              repr(charge_status(hist)))
        put(bat / "charge_behaviour", "[auto] inhibit-charge\n")

        daemon.send_signal(signal.SIGSTOP)
        try:
            res = run_hook(dict(env, LOCACHY_BATTERY_ACK_TIMEOUT_DS="5"), "pre", "suspend")
        finally:
            daemon.send_signal(signal.SIGCONT)
        check("pre: no answer within the limit exits 1 and says so",
              res.returncode == 1 and "no acknowledgement" in res.stderr, f"rc={res.returncode} {res.stderr}")

        res = run_hook(env, "post", "suspend")
        check("post: exits 0", res.returncode == 0, res.stderr)
        res = run_hook(env, "bogus")
        check("an unknown phase is a usage error (exit 2)", res.returncode == 2, res.stderr)
    finally:
        daemon.terminate()
        try:
            daemon.wait(timeout=15)
        except subprocess.TimeoutExpired:
            daemon.kill()
            daemon.wait()
        log.close()
    check("the daemon removes service.pid when it stops", not (hist / "service.pid").exists())
    res = run_hook(env, "pre", "suspend")
    check("pre with the service stopped: nothing to release, exit 0",
          res.returncode == 0 and "not running" in res.stdout, f"rc={res.returncode} {res.stdout}{res.stderr}")

    if FAILS:
        print(f"SUMMARY: {FAILS} failure(s)", file=sys.stderr, flush=True)
        return 1
    print("ALL PASSED", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
