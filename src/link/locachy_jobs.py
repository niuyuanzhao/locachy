"""Fixed system-job client, shared by the installed TPM and boot tools.

No shell jobs or environment bypass: inline work is allowed only in an actual
job cgroup or offline (a chroot, or a host not running LOCachy's process 1).
"""
import array
import os
from pathlib import Path
import re
import socket
import sys
import time

sys.dont_write_bytecode = True
_HERE = str(Path(__file__).resolve().parent)
if _HERE not in sys.path:
    sys.path.insert(0, _HERE)

from locachy_sys import LOCACHY_INIT as INIT, is_host_init_root, read_rc_layered, secret_pipe  # noqa: E402

CONTROL = "/run/locachy/jobs/control"
CGROUP = "/sys/fs/cgroup/locachy-jobs"


def job_members(job):
    """The members of a job's cgroup. Under `ip netns exec` (pacman runs in
    locachy-net, so the hooks it runs do too: the guard, the rebuild hook) /sys
    is a fresh sysfs of that network namespace, and /sys/fs/cgroup in it is
    empty. The same file is then read through process 1's root, where the
    hierarchy is. Membership is still checked by pid, as before."""
    path = Path(CGROUP, job, "cgroup.procs")
    try:
        return path.read_text().splitlines()
    except FileNotFoundError:
        if os.readlink("/proc/self/ns/mnt") == os.readlink("/proc/1/ns/mnt"):
            raise
    return Path("/proc/1/root" + str(path)).read_text().splitlines()


def execution_mode():
    return is_host_init_root(job_id=current_job_id)


def current_job_id():
    """Return the verified job cgroup suffix, never an environment claim."""
    for line in Path("/proc/self/cgroup").read_text().splitlines():
        if match := re.fullmatch(r"0::/locachy-jobs/(job-[1-9][0-9]*)", line):
            if str(os.getpid()) in job_members(match[1]):
                return match[1]
            raise RuntimeError("job cgroup membership could not be verified")
    return None


def run_job(kind, args, body, *, lock=None, prepare=None):
    """Submit on the running host; otherwise run body(mode) under any domain lock.

    prepare runs only for queue submission and may supply replacement args or
    submit keyword arguments.
    """
    mode = execution_mode()
    if mode == "queue":
        options = {"wait": True, **(prepare() if prepare is not None else {})}
        return submit(kind, options.pop("args", args), **options)
    if mode not in ("job", "offline"):
        raise RuntimeError("could not determine system job execution mode")
    if lock is None:
        return body(mode)
    from locachy_config import file_lock
    with file_lock(lock):
        return body(mode)


def ask(fields, input_fd=None):
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET | socket.SOCK_CLOEXEC) as s:
        s.settimeout(5)
        s.connect(CONTROL)
        msg = b"\0".join(str(f).encode() for f in fields)
        rights = [] if input_fd is None else [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", [input_fd]))]
        if s.sendmsg([msg], rights) != len(msg):
            raise RuntimeError("job service did not take the complete request")
        reply = s.recv(65536).decode().split("\0")
    if reply == [""]:
        raise ConnectionResetError("job service: it ended without an answer")
    if reply[0] != "ok":
        raise RuntimeError("job service: " + (reply[1] if len(reply) > 1 else "no answer"))
    return reply[1:]


def submit(kind, args=(), secret=None, wait=True, startup_wait=0):
    """Register once, optionally follow output/result. Input is an EOF pipe only.

    Retry only connect failures during startup, never a possibly accepted submit.
    Closing a UI/client does not cancel the registered job.
    """
    with secret_pipe(secret) as fd:
        until = time.monotonic() + startup_wait
        while True:
            try:
                number, position = ask(["submit", kind, *args], fd)
                break
            except (FileNotFoundError, ConnectionRefusedError):
                if time.monotonic() >= until:
                    raise
                time.sleep(0.1)
    print(f"locachy-jobs: job {number} ({kind}), {position} before it", flush=True)
    if not wait:
        return 0
    offset, away = 0, False
    while True:
        try:
            [row] = ask(["status", number])
            away = False
        except OSError as e:
            # A job outlives its service (an update replaces it), and process 1 starts a service that rc.conf
            # names again whenever it ends: it is waited for as long as it is named. Never resubmit an accepted ID.
            if not read_rc_layered("service_jobs"):
                print(f"locachy-jobs: job {number} still registered; rc.conf has no service_jobs any more: {e}", file=sys.stderr)
                return 1
            if not away:
                print(f"locachy-jobs: the job service is away ({e}); job {number} goes on, waiting for the service", flush=True)
            away = True
            time.sleep(0.2)
            continue
        except RuntimeError as e:
            print(f"locachy-jobs: job {number}: {e}; check home jobs", file=sys.stderr)
            return 1
        data = b""
        try:
            with open(f"/run/locachy/jobs/{number}.log", "rb") as log:
                log.seek(offset)
                data = log.read()
                offset += len(data)
        except FileNotFoundError:
            pass # A queued job has no log yet.
        if data:
            sys.stdout.write(data.decode(errors="replace"))
            sys.stdout.flush()
        # A ROW (jobs.h): ID KIND STATE STATUS POSITION FROM ARGS LAST [DOMAIN].
        fields = row.split("\t")
        if fields[2] not in ("queued", "running", "stopping"):
            if fields[2] != "done":
                last = fields[7] if len(fields) > 7 else ""
                print(f"locachy-jobs: job {number} {fields[2]}: {last}", file=sys.stderr)
            return 0 if fields[2] == "done" else 1
        time.sleep(0.2)


def pacman_ancestor(*, target=None) -> int | None:
    """Nearest pacman ancestor, or recheck the exact PID after pidfd_open."""
    pid = os.getppid()
    for _ in range(32):
        if pid <= 1:
            break
        try:
            if (target is None or pid == target) and Path(f"/proc/{pid}/comm").read_text().strip() == "pacman":
                return pid
            tail = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[-1].split()
            pid = int(tail[1])
        except (OSError, ValueError, IndexError):
            break
    return None


def route_application(kind, args):
    """Submit a fixed application job or leave it to the caller's inline path."""
    return submit(kind, args) if execution_mode() == "queue" else 100


def boot_route(args):
    security_update = args == ["--no-prev"]
    if not security_update and args not in ([], ["--luks"], ["--register-only"], ["--winmaint-shrink"]):
        raise RuntimeError("boot accepts only --luks, --register-only or --winmaint-shrink")
    mode = execution_mode()
    # The queued security-policy job runs --no-prev itself: never a plain boot job in its place,
    # nor inline on an environment flag's word.
    if security_update and mode not in ("job", "offline"):
        raise RuntimeError("--no-prev belongs to the security-policy job")
    if mode != "queue":
        if mode == "offline":
            print("locachy-boot: offline root; building inline", file=sys.stderr)
        return 100
    if pacman_ancestor():
        # A PostTransaction hook must not wait while pacman holds its DB lock:
        # submit-only leaves the queue event for after pacman returns.
        ask(["submit", "boot", *args])
        print("locachy-boot: queued from pacman hook; it will run after the transaction", file=sys.stderr)
        return 0
    return submit("boot", args, startup_wait=10)


if __name__ == "__main__":
    try:
        if sys.argv[1:2] != ["boot"]:
            raise RuntimeError("only the fixed boot route is available")
        sys.exit(boot_route(sys.argv[2:]))
    except (OSError, ValueError, RuntimeError) as e:
        print(f"locachy-jobs: {e}; not run outside the queue", file=sys.stderr)
        sys.exit(1)
