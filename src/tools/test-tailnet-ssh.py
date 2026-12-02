#!/usr/bin/python3 -I
"""Run as PID 1 in a disposable Linux VM with the native OpenSSH tools installed.

Use init=/path/to/test-tailnet-ssh.py locachy.tailnet-ssh-test=1 at boot.
The guest needs a writable throwaway root (not the initial ramfs), cgroup v2,
veth, nftables, sudo, a static /usr/bin/busybox, and the installed
locachy-compute with the compute module's Podman and crun. The test creates a
guest-only sudoers file.
No physical or emulated network card or real Tailscale account is needed.
"""
import ctypes
import hashlib
import json
import os
from pathlib import Path
import re
import select
import shlex
import shutil
import socket
import subprocess
import sys
import tarfile
import time
import traceback

CLIENT = "/usr/local/lib/locachy/tailnet-ssh-client"
GROUP = Path("/sys/fs/cgroup/locachy-tailnet-ssh")
NET = Path("/run/netns/locachy-net")
SERVER4 = "100.64.17.1"
SERVER6 = "fd7a:115c:a1e0::17"
LAN4 = "192.0.2.1"
NEXT4 = "100.64.17.3"
HOST = Path("/etc/locachy/tailnet-ssh/ssh_host_ed25519_key")
ACL = HOST.parent / "authorized_keys"
RESOLVER = Path("/etc/netns/locachy-net/resolv.conf")
WORK = Path("/tmp/ssh-test")
COMPUTE = "/usr/local/bin/locachy-compute"
COMPUTE_CONTROL = Path("/run/locachy/compute/control")
CGROUP_ROOT = Path("/sys/fs/cgroup")
COMPUTE_ROOT = CGROUP_ROOT / "locachy-compute"
GATES = Path("/home/sshfixture/compute-gates")
# The host cannot cancel one Podman exec session (job stop refuses it), so the last
# job ends by the guest's own kill and records the workload's exit status.
COMPUTE_JOBS = (("ssh-ok", "succeeded", 0), ("ssh-fail", "failed", 37), ("ssh-kill", "failed", 43))
GUEST_KILL = "ssh-kill"
SSH_OPTS = ["-F", "/dev/null", "-o", "StrictHostKeyChecking=yes", "-o", "ConnectTimeout=2",
            "-o", "ConnectionAttempts=1", "-o", f"UserKnownHostsFile={WORK}/known_hosts",
            "-o", "GlobalKnownHostsFile=/dev/null", "-o", "LogLevel=ERROR",
            "-o", "BatchMode=yes", "-o", "IdentitiesOnly=yes"]


def run(*args, timeout=10, **kwargs):
    return subprocess.run(args, check=True, timeout=timeout, **kwargs)


def ip(*args):
    return run("ip", *args)


def in_net(*args):
    return run("nsenter", f"--net={NET}", "--", *args, capture_output=True, text=True)


def in_ip(*args):
    return in_net("ip", *args)


def check(condition, description):
    if not condition:
        raise AssertionError(description)
    print(f"PASS: {description}", flush=True)


def eventually(condition, description):
    deadline = time.monotonic() + 8
    while True:
        if condition():
            check(True, description)
            return
        if time.monotonic() >= deadline:
            raise AssertionError(description)
        time.sleep(0.05)


def write(path, text, mode=0o644):
    path = Path(path)
    path.write_text(text)
    path.chmod(mode)


def key(path):
    run("ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(path))
    return Path(str(path) + ".pub").read_text()


def ssh_args(addr=SERVER4, user="sshfixture", identity="allowed", *opts):
    return ("ssh", *SSH_OPTS, "-i", str(WORK / identity), *opts, "-l", user, addr)


def refused(args, reason):
    result = subprocess.run(args, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=5)
    return result.returncode != 0 and re.search(reason, result.stderr, re.I) is not None


def listeners():
    return {line.split()[3] for line in in_net("ss", "-Hltn", "sport", "=", ":22").stdout.splitlines()}


def ss_ready(*addresses):
    return listeners() == {f"{x}:22" if ":" not in x else f"[{x}]:22" for x in addresses}


def files():
    WORK.mkdir(mode=0o700)
    ACL.mkdir(parents=True)
    RESOLVER.parent.mkdir(parents=True)
    Path("/run/locachy").mkdir()
    Path("/run/sshd").mkdir(mode=0o755, exist_ok=True)
    for user, uid in (("sshfixture", 1000), ("sshnokey", 1001), ("sshsystem", 999)):
        home = Path(f"/home/{user}")
        home.mkdir(parents=True)
        with Path("/etc/passwd").open("a") as out:
            out.write(f"{user}:x:{uid}:{uid}::{home}:/bin/sh\n")
        with Path("/etc/group").open("a") as out:
            out.write(f"{user}:x:{uid}:\n")
        with Path("/etc/shadow").open("a") as out:
            # Non-locked accounts with impossible password hashes.
            out.write(f"{user}:x:20000:0:99999:7:::\n")
        p = home / ".ssh"
        p.mkdir(mode=0o700)
        os.chown(home, uid, uid)
        os.chown(p, uid, uid)

    write(RESOLVER, "# tailnet-only test resolver\nnameserver 100.100.100.100\n")
    write("/etc/resolv.conf", "# host-only test resolver\n")
    allowed = key(WORK / "allowed")
    key(WORK / "other")
    for user in ("sshfixture", "sshsystem", "root"):
        write(ACL / user, allowed)
    home_file = Path("/home/sshnokey/.ssh/authorized_keys")
    write(home_file, allowed, 0o600)
    os.chown(home_file, 1001, 1001)


def network():
    Path("/run/netns").mkdir(parents=True, exist_ok=True)
    ip("link", "set", "lo", "up")
    ip("netns", "add", "locachy-net")
    in_ip("link", "set", "lo", "up")
    for iface, peer, local, remote in (("tailscale0", "tail-test", "100.64.17.2/24", None),
                                       ("lan0", "lan-test", "192.0.2.2/24", f"{LAN4}/24")):
        ip("link", "add", peer, "type", "veth", "peer", "name", iface, "netns", "locachy-net")
        ip("address", "add", local, "dev", peer)
        ip("link", "set", peer, "up")
        in_ip("link", "set", iface, "up")
        if remote:
            in_ip("address", "add", remote, "dev", iface)
    ip("-6", "address", "add", "fd7a:115c:a1e0::18/64", "dev", "tail-test", "nodad")
    # Distinct source addresses keep OpenSSH's per-source failed-auth penalty
    # from hiding the authorization checks that follow.
    for address in ("100.64.17.10/24", "100.64.17.11/24", "100.64.17.12/24",
                    "100.64.17.13/24", "100.64.17.14/24", "100.64.17.15/24", "100.64.17.16/24"):
        ip("address", "add", address, "dev", "tail-test")
    # Lay down the tailnet path's route, but add no Tailscale address on the
    # server yet. Non-tailnet global addresses on this interface cannot bind.
    in_ip("address", "add", "203.0.113.1/24", "dev", "tailscale0")


def check_local_forward(addr):
    helper = (
        "import socket; "
        "s = socket.socket(); "
        "s.bind(('127.0.0.1', 0)); "
        "s.listen(1); "
        "print(s.getsockname()[1], flush=True); "
        "s.settimeout(5); "
        "c, _ = s.accept(); "
        "c.sendall(b'local-forward-ok\\n'); "
        "c.close(); s.close()"
    )
    target = subprocess.Popen(("nsenter", f"--net={NET}", "--", sys.executable, "-I", "-c", helper),
                              stdout=subprocess.PIPE, text=True)
    forward = None
    try:
        check(bool(select.select([target.stdout], [], [], 5)[0]), "local forward target starts in locachy-net")
        target_port = int(target.stdout.readline().strip())
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            local_port = probe.getsockname()[1]
        forward = subprocess.Popen(
            (*ssh_args(addr, "sshfixture", "allowed", "-o", "ExitOnForwardFailure=yes",
                       "-L", f"127.0.0.1:{local_port}:127.0.0.1:{target_port}"),
             "echo READY; read _ || true"),
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        banner = b""
        if select.select([forward.stdout], [], [], 5)[0] and forward.stdout.readline().strip() == "READY":
            with socket.create_connection(("127.0.0.1", local_port), timeout=5) as conn:
                conn.settimeout(5)
                chunks = []
                while True:
                    chunk = conn.recv(64)
                    if not chunk:
                        break
                    chunks.append(chunk)
                banner = b"".join(chunks)
        forward.stdin.close()
        check(banner == b"local-forward-ok\n", "local forwarding (-L) is allowed")
    finally:
        if forward is not None:
            if forward.stdin and not forward.stdin.closed:
                forward.stdin.close()
            if forward.poll() is None:
                try:
                    forward.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    forward.terminate()
                    forward.wait(timeout=5)
        if target.poll() is None:
            target.terminate()
        target.wait(timeout=5)


def ssh_detached(addr):
    pid = int(run(*ssh_args(addr), "setsid sleep 90 </dev/null >/dev/null 2>&1 & echo $!",
                  capture_output=True, text=True).stdout)
    check(Path(f"/proc/{pid}/cgroup").read_text() == "0::/locachy-tailnet-ssh\n",
          "ordinary detached SSH process stays in the service cgroup")
    return pid


def process_exited(pid):
    try:
        return "\nState:\tZ" in Path(f"/proc/{pid}/status").read_text()
    except FileNotFoundError:
        return True


def compute_ssh(addr, *args):
    try:
        result = run(*ssh_args(addr), shlex.join(("sudo", "-n", COMPUTE, *args)),
                     stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=18)
    except subprocess.CalledProcessError as exc:
        raise AssertionError(f"remote compute {args!r} exited {exc.returncode}: {exc.stderr}") from exc
    return result.stdout


def compute_refused(addr, *args):
    """The stderr of a remote compute command that must fail."""
    result = subprocess.run((*ssh_args(addr), shlex.join(("sudo", "-n", COMPUTE, *args))), stdin=subprocess.DEVNULL,
                            capture_output=True, text=True, timeout=18)
    if result.returncode == 0:
        raise AssertionError(f"remote compute {args!r} succeeded: {result.stdout}")
    return result.stderr


def compute_setup():
    # This fixture is only reachable under the disposable guest's PID 1 guard.
    write("/etc/sudoers", f"sshfixture ALL=(root) NOPASSWD: {COMPUTE}\n", 0o440)
    rootfs = WORK / "compute-rootfs"
    for directory in ("bin", "sbin", "etc", "tmp"):
        (rootfs / directory).mkdir(parents=True)
    shutil.copy2("/usr/bin/busybox", rootfs / "bin/busybox")
    # Every compute connection runs the guest's env -i before its command.
    for tool in ("env", "sh", "sleep"):
        (rootfs / "bin" / tool).symlink_to("busybox")
    # The image's own init, found at import and taken by env create without --init:
    # the instance's PID 1, which exits 0 on Podman's stop signal (TERM, or SIGRTMIN+3,
    # signal 37, in the systemd mode Podman runs a /sbin/init command in).
    write(rootfs / "sbin/init", "#!/bin/sh\ntrap 'exit 0' TERM INT 37\nwhile :; do sleep 1 & wait $!; done\n", 0o755)
    # Images are imported only from a regular archive file with its trusted SHA-256.
    archive = WORK / "compute-rootfs.tar"
    with tarfile.open(archive, "w") as tf:
        tf.add(rootfs, arcname=".")
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    GATES.mkdir()
    os.chown(GATES, 1000, 1000)
    image = json.loads(compute_ssh(SERVER6, "image", "import", "ssh-fixture", str(archive), "--sha256", digest))
    check(image.get("archive_kind") == "rootfs" and image.get("verification") == "user-sha256"
          and image.get("sha256") == digest and image.get("guest_init") == "/sbin/init",
          "compute image import over SSH checks the archive's SHA-256 and finds its own init")
    # Each job runs in its own env, so each has its own instance and writable root.
    for job, _, _ in COMPUTE_JOBS:
        env = json.loads(compute_ssh(SERVER6, "env", "create", job, "--image", "ssh-fixture",
                                     "--net", "none", "--mount", f"{GATES}:/gates:ro"))
        check(env.get("init") == "/sbin/init", f"{job}: env create takes the image's own init")


def compute_status(addr, job):
    return json.loads(compute_ssh(addr, "job", "status", job, "--json"))


def cgroup_line(pid):
    try:
        return Path(f"/proc/{pid}/cgroup").read_text()
    except OSError:
        return ""


def cgroup_pids(group):
    """Every process in group and the groups below it."""
    pids = []
    for procs in group.rglob("cgroup.procs"):
        try:
            pids += [int(pid) for pid in procs.read_text().split()]
        except OSError:
            pass
    return pids


def cmdline(pid):
    try:
        return Path(f"/proc/{pid}/cmdline").read_bytes().replace(b"\0", b" ").decode(errors="replace")
    except OSError:
        return ""


def check_job_running(record):
    """A detached job is a Podman exec session in its env's instance, and no host cgroup
    is made per job or per SSH session: the Podman client and log supervisor run
    in the instance's shared launcher leaf, and the payload runs in the container
    cgroup Podman reports for the instance."""
    job = record["job_id"]
    env = COMPUTE_ROOT / f"env-{job}"
    instance = f"/{env.relative_to(CGROUP_ROOT)}/podman/"
    check(record["state"] == "running" and record["cgroup"].startswith(instance),
          f"{job}: runs in its instance's own cgroup under {instance}")
    launcher = f"0::/{(env / 'podman' / 'launcher').relative_to(CGROUP_ROOT)}\n"
    pid = record["pid"]
    try:
        eventually(lambda: cgroup_line(pid) == launcher, f"{job}: its podman exec client is in the launcher leaf")
    except AssertionError as exc:
        status = Path(record["log"]).with_suffix(".json").read_text()
        log = Path(record["log"]).read_text(errors="replace")
        raise AssertionError(f"{exc}; pid={pid}, cgroup={cgroup_line(pid)!r}, cmdline={cmdline(pid)!r}; "
                             f"status={status}, output={log!r}") from exc
    container = CGROUP_ROOT / record["cgroup"].lstrip("/")
    eventually(lambda: any(f"{job}-stdout" in cmdline(pid) for pid in cgroup_pids(container)),
               f"{job}: its payload runs in the instance's container cgroup, outside the SSH service cgroup")
    check(cgroup_line(record["supervisor"]["pid"]) == launcher
          and not (COMPUTE_ROOT / "supervisors").exists() and not any(env.rglob("job-*")),
          f"{job}: the log supervisor shares the instance launcher; no per-job host cgroup")


def submit_compute(addr, job, command):
    return json.loads(compute_ssh(addr, "run", job, "--detach", "--job-id", job,
                                  "--", "/bin/sh", "-c", command))


def check_job_done(rec, job, state, code, log):
    description = f"{job}: SSH reports {state}, exact exit {code}, stdout and stderr"
    if (rec.get("state") != state or rec.get("exit_code") != code or not rec.get("ended_at")
            or log.splitlines() != [f"{job}-stdout", f"{job}-stderr"]):
        raise AssertionError(f"{description}: status {rec!r}, log {log!r}")
    check(True, description)
    container = CGROUP_ROOT / rec["cgroup"].lstrip("/")
    check(process_exited(rec["pid"]) and not any(f"{job}-stdout" in cmdline(pid) for pid in cgroup_pids(container))
          and not any(key in rec for key in ("launch_error", "supervisor_error", "cleanup_error"))
          and "populated 1" in (COMPUTE_ROOT / f"env-{job}" / "podman" / "cgroup.events").read_text().splitlines(),
          f"{job}: its exec session left the instance before terminal status; the instance keeps running")


def exercise():
    files()
    service = subprocess.Popen((CLIENT,), start_new_session=True)
    compute_service = None
    try:
        time.sleep(0.2)
        check(service.poll() is None and not GROUP.exists(), "waits for network namespace before running sshd")
        network()
        eventually(lambda: GROUP.exists(), "enters the late network namespace")
        check(ss_ready(), "no listeners with only a LAN and non-Tailscale addresses")
        in_ip("address", "add", f"{SERVER4}/24", "dev", "tailscale0")
        in_ip("-6", "address", "add", f"{SERVER6}/64", "dev", "tailscale0", "nodad")
        eventually(lambda: ss_ready(SERVER4, SERVER6), "listens only on exact late tailnet IPv4 and IPv6 addresses")
        check(HOST.stat().st_mode & 0o777 == 0o600, "opt-in creates a private host key")
        check(refused((*ssh_args(), "true"), "host key verification failed|no .* host key is known"),
              "unknown host key is not trusted")
        pub = run("ssh-keygen", "-y", "-f", str(HOST), capture_output=True, text=True).stdout
        write(WORK / "known_hosts", f"{SERVER4},{SERVER6},{NEXT4} {pub}")
        for addr in (SERVER4, SERVER6):
            out = run(*ssh_args(addr), "id -u; cat /etc/resolv.conf; cat /proc/self/cgroup",
                      capture_output=True, text=True).stdout
            check(out.startswith("1000\n# tailnet-only test resolver\n")
                  and out.endswith("0::/locachy-tailnet-ssh\n"), f"pubkey exec as regular user in cgroup via {addr}")
        check(Path("/etc/resolv.conf").read_text() == "# host-only test resolver\n", "resolver bind is private")
        for source, user, identity in (("100.64.17.10", "root", "allowed"),
                                       ("100.64.17.11", "sshsystem", "allowed"),
                                       ("100.64.17.12", "sshnokey", "allowed"),
                                       ("100.64.17.13", "sshfixture", "other")):
            check(refused((*ssh_args(SERVER4, user, identity, "-b", source), "true"), "permission denied"),
                  f"rejects {user} with {identity} key")
        check(refused((*ssh_args(SERVER4, "sshfixture", "allowed", "-o", "PubkeyAuthentication=no",
                                "-o", "PreferredAuthentications=password,keyboard-interactive", "-b", "100.64.17.14"), "true"),
                      r"permission denied \(publickey\)"), "server advertises only public-key authentication")
        acl_file = ACL / "sshfixture"
        acl_file.chmod(0o666)
        check(refused((*ssh_args(), "true"), "permission denied"), "ignores a writable authorization file")
        acl_file.chmod(0o644)
        acl_file.rename(ACL / "saved")
        acl_file.symlink_to(ACL / "saved")
        check(refused((*ssh_args(), "true"), "permission denied"), "ignores a symlink authorization file")
        acl_file.unlink()
        (ACL / "saved").rename(acl_file)

        write(WORK / "sample", "tailnet file transfer\n")
        for args in ((), ("-O",)):
            run("scp", *args, *SSH_OPTS, "-i", str(WORK / "allowed"), str(WORK / "sample"),
                f"sshfixture@{SERVER4}:sample")
            check(Path("/home/sshfixture/sample").read_text() == "tailnet file transfer\n",
                  "legacy SCP transfer" if args else "modern SCP transfer")
        run("sftp", *SSH_OPTS, "-i", str(WORK / "allowed"), "-b", "-", f"sshfixture@{SERVER4}",
            input=f"get sample {WORK}/download\n", text=True)
        check((WORK / "download").read_text() == "tailnet file transfer\n", "SFTP session")

        # Detached compute clients run as the operator and use the real service
        # to enter the launcher cgroup. The host SSH listener is not that service.
        compute_service = subprocess.Popen(("nsenter", f"--net={NET}", "--", COMPUTE, "serve"))
        eventually(COMPUTE_CONTROL.is_socket, "compute service opens its cgroup delegation socket")
        compute_setup()
        # Each workload waits for a release from a later SSH connection (its gate, or
        # the guest's own kill), so none can finish before the submitting session
        # closes and sshd rebinds.
        supervisors = []
        for job, state, code in COMPUTE_JOBS:
            if job == GUEST_KILL:
                command = (f"echo $$ > /tmp/{job}.pid; trap 'echo {job}-stderr >&2; exit {code}' TERM; "
                           f"echo {job}-stdout; while :; do sleep 0.05; done")
            else:
                command = (f"while [ ! -e /gates/{job} ]; do sleep 0.05; done; "
                           f"echo {job}-stdout; echo {job}-stderr >&2; exit {code}")
            record = submit_compute(SERVER6, job, command)
            check_job_running(record)
            supervisors.append(record["supervisor"]["pid"])

        ip("route", "replace", f"{SERVER4}/32", "via", LAN4, "dev", "lan-test")
        check(refused((*ssh_args(), "true"), "timed out|refused"), "blocks same tailnet address via LAN ingress")
        ip("route", "del", f"{SERVER4}/32")
        check(refused((*ssh_args(LAN4), "true"), "refused"), "does not listen on LAN address")
        check(refused(("nsenter", f"--net={NET}", "--", *ssh_args(), "true"), "timed out|refused"),
              "blocks same tailnet address via local loopback ingress")
        check(refused(("nsenter", f"--net={NET}", "--", *ssh_args("127.0.0.1"), "true"), "refused"),
              "does not listen on loopback address")
        check_local_forward(SERVER4)
        check(refused((*ssh_args(SERVER4, "sshfixture", "allowed", "-o", "ExitOnForwardFailure=yes", "-R",
                                 "12345:127.0.0.1:12345"), "true"), "forwarding failed"), "remote forwarding is disabled")

        with subprocess.Popen((*ssh_args(SERVER6, "sshfixture", "allowed", "-tt"), "echo $$; exec sleep 60"),
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as tty:
            try:
                check(select.select([tty.stdout], [], [], 5)[0], "PTY reports its process ID")
                pid = int(tty.stdout.readline().strip())
                check(Path(f"/proc/{pid}/cgroup").read_text() == "0::/locachy-tailnet-ssh\n",
                      "PTY stays in service cgroup")
                in_ip("address", "del", f"{SERVER4}/24", "dev", "tailscale0")
                in_ip("address", "add", f"{NEXT4}/24", "dev", "tailscale0")
                eventually(lambda: ss_ready(NEXT4, SERVER6), "rebinds after address replacement")
                check(tty.wait(timeout=5) != 0, "old PTY session ends on rebind")
            finally:
                if tty.poll() is None:
                    tty.kill()
        check(run(*ssh_args(NEXT4), "id -u", capture_output=True, text=True).stdout == "1000\n",
              "new address accepts the same pinned host key")

        for job, state, code in COMPUTE_JOBS:
            check(compute_status(NEXT4, job).get("state") == "running",
                  f"{job}: detached job survives SSH disconnect and sshd rebind")
            if job == GUEST_KILL:
                # The launch acknowledgement only proves exec succeeded. Wait
                # for the first log line, printed after the TERM trap is armed.
                eventually(lambda: compute_ssh(NEXT4, "job", "log", job) == f"{job}-stdout\n",
                           f"{job}: workload is ready to handle TERM")
                # The host does not cancel a single Podman exec session: job stop says
                # why and leaves it running; the guest's own process control ends it.
                refusal = compute_refused(NEXT4, "job", "stop", job)
                check("guest's process controls" in refusal and compute_status(NEXT4, job).get("state") == "running",
                      f"{job}: job stop refuses an active exec session with the reason and leaves it running")
                compute_ssh(NEXT4, "shell", job, "--", "/bin/sh", "-c",
                            f'read pid < /tmp/{job}.pid; kill -TERM "$pid"')
                release = "the guest's own kill"
            else:
                run(*ssh_args(NEXT4), f"touch {GATES / job}")
                release = "its gate"
            eventually(lambda: compute_status(NEXT4, job).get("state") not in ("starting", "running"),
                       f"{job}: reaches terminal state after {release}, sent over SSH")
            check_job_done(compute_status(NEXT4, job), job, state, code, compute_ssh(NEXT4, "job", "log", job))
        eventually(lambda: all(process_exited(pid) for pid in supervisors), "all detached compute job supervisors exit")
        # An env's instance outlives its connections; stopping it over SSH shuts its
        # own init down cleanly and leaves no process in its cgroup tree (kept for
        # the next start).
        for job, _, _ in COMPUTE_JOBS:
            stopped = json.loads(compute_ssh(NEXT4, "env", "stop", job))
            events = COMPUTE_ROOT / f"env-{job}" / "cgroup.events"
            check(stopped.get("running") is False and stopped.get("guest_exit_code") == 0
                  and (not events.exists() or "populated 0" in events.read_text().splitlines()),
                  f"{job}: env stop over SSH ends the guest init with exit 0 and empties the instance's cgroup")

        detached = ssh_detached(NEXT4)
        # Stop the SSH service after the compute jobs are complete. The service
        # cgroup kill must remove the ordinary detached process too.
        os.killpg(service.pid, 15)
        service.terminate()
        check(service.wait(timeout=10) == 0, "service shuts down cleanly")
        check(ss_ready() and not GROUP.exists() and "locachy-tailnet-ssh" not in in_net("nft", "list", "tables").stdout,
              "no remaining SSH listener, cgroup, or firewall table")
        check(process_exited(detached), "service stop kills ordinary detached SSH process")
    finally:
        if compute_service is not None and compute_service.poll() is None:
            compute_service.terminate()
            compute_service.wait(timeout=10)
        if service.poll() is None:
            service.terminate()
            service.wait(timeout=10)


def poweroff():
    # glibc reboot() supplies the two Linux syscall magic arguments.
    ctypes.CDLL(None).reboot(0x4321FEDC)


def main():
    if (os.getpid() != 1 or not sys.platform.startswith("linux") or os.geteuid() != 0
            or "locachy.tailnet-ssh-test=1" not in Path("/proc/cmdline").read_text().split()):
        raise SystemExit("boot a disposable Linux guest into this test; never run on a host")
    try:
        exercise()
    except Exception:
        traceback.print_exc()
        print("FAIL: tailnet SSH guest test", flush=True)
    else:
        print("PASS: tailnet SSH guest test complete", flush=True)
    finally:
        os.sync()
        poweroff()
        # If reboot is unavailable, leave PID 1 alive for the VM timeout.
        while True:
            time.sleep(60)


if __name__ == "__main__":
    main()
