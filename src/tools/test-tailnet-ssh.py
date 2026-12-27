#!/usr/bin/python3 -I
"""Run as PID 1 in a disposable Linux VM with the native OpenSSH tools installed.

Use init=/path/to/test-tailnet-ssh.py locachy.tailnet-ssh-test=1 at boot.
The guest needs a writable throwaway root (not the initial ramfs), cgroup v2,
veth, nftables, sudo, PAM with OpenSSH's sshd service and the client's
(/etc/pam.d/locachy-tailnet-ssh), a static /usr/bin/busybox, and the installed
locachy-compute with the compute module's Podman and crun. The test creates a
guest-only sudoers file and rc.conf.
The runner attaches an isolated virtio NIC to exercise physical-driver
classification; a real Tailscale account is not needed.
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
import signal
import socket
import subprocess
import sys
import tarfile
import time
import traceback

CLIENT = "/usr/local/lib/locachy/tailnet-ssh-client"
GROUP = Path("/sys/fs/cgroup/locachy-tailnet-ssh")
DAEMON = GROUP / "daemon"
SESSIONS = GROUP / "sessions"
SESSION_CGROUP = "0::/locachy-tailnet-ssh/sessions\n"
RC = Path("/etc/locachy/rc.conf")
SSH_ON = f'service_tailnet_ssh="{CLIENT}"\n'
SSH_OFF = 'ssh_listen="tailscale"\n'  # settings' switch off removes the service key
NET = Path("/run/netns/locachy-net")
SERVER4 = "100.64.17.1"
SERVER6 = "fd7a:115c:a1e0::17"
LAN4 = "192.0.2.1"
PHYSICAL_LAN4 = "198.51.100.17"
NEXT4 = "100.64.17.3"
HOST = Path("/etc/locachy/tailnet-ssh/ssh_host_ed25519_key")
ACL = HOST.parent / "authorized_keys"
RESOLVER = Path("/etc/netns/locachy-net/resolv.conf")
WORK = Path("/tmp/ssh-test")
COMPUTE = "/usr/local/bin/locachy-compute"
COMPUTE_CONTROL = Path("/run/locachy/compute/control")
CGROUP_ROOT = Path("/sys/fs/cgroup")
COMPUTE_ROOT = CGROUP_ROOT / "locachy-compute"
# The shared group every Podman client of locachy-compute runs in (an env's start
# and exec run in its launcher), and so where Podman's pause process stays.
COMPUTE_CLIENTS_CGROUP = "0::/locachy-compute/podman\n"
GATES = Path("/home/sshfixture/compute-gates")
# One env per case, each with its own instance and writable root, and the exact
# exit its work ends with. The last one's background work is ended by the guest's
# own kill: the host keeps no per-process control in a guest (rule 4.4).
COMPUTE_ENVS = (("ssh-ok", 0), ("ssh-fail", 37), ("ssh-kill", 43))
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

    [nic] = [p for p in Path("/sys/class/net").iterdir() if (p / "device/driver").is_symlink()]
    ip("link", "set", "dev", nic.name, "name", "physical-lan")
    ip("link", "set", "dev", "physical-lan", "netns", "locachy-net")
    in_ip("link", "set", "dev", "physical-lan", "up")
    in_ip("address", "add", f"{PHYSICAL_LAN4}/24", "dev", "physical-lan")
    check(not Path("/sys/class/net/physical-lan").exists(), "moved physical LAN is absent from host sysfs")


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
    check(Path(f"/proc/{pid}/cgroup").read_text() == SESSION_CGROUP,
          "ordinary detached SSH process stays in the sessions cgroup")
    return pid


def procs(group):
    return (group / "cgroup.procs").read_text().split()


def populated(group):
    return "populated 1" in (group / "cgroup.events").read_text().splitlines()


def pty_session(addr):
    """An interactive session whose remote shell prints its pid and waits in read."""
    tty = subprocess.Popen((*ssh_args(addr, "sshfixture", "allowed", "-tt"), "echo $$; stty -echo; read line; echo got:$line"),
                           stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    check(bool(select.select([tty.stdout], [], [], 5)[0]), f"PTY via {addr} reports its process ID")
    return tty, int(tty.stdout.readline().strip())


def session_answers(tty, word):
    """The remote shell, still waiting in read, answers WORD over its open connection."""
    tty.stdin.write(f"{word}\n")
    tty.stdin.flush()
    return bool(select.select([tty.stdout], [], [], 5)[0]) and tty.stdout.readline().strip() == f"got:{word}"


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
    for name, _ in COMPUTE_ENVS:
        env = json.loads(compute_ssh(SERVER6, "env", "create", name, "--image", "ssh-fixture",
                                     "--net", "none", "--mount", f"{GATES}:/gates:ro"))
        check(env.get("init") == "/sbin/init", f"{name}: env create takes the image's own init")


def compute_run(addr, env, command):
    """compute run over SSH: one direct exec in the env's instance (started when none
    runs), with the command's exact exit status, stdout and stderr."""
    return subprocess.run((*ssh_args(addr), shlex.join(("sudo", "-n", COMPUTE, "run", env, "--", "/bin/sh", "-c", command))),
                          stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=18)


def guest_work(env):
    """The processes of env's background work, in its instance's cgroup."""
    return [pid for pid in cgroup_pids(COMPUTE_ROOT / f"env-{env}") if f"/tmp/{env}.out" in cmdline(pid)]


def guest_output(addr, env):
    result = compute_run(addr, env, f"while read -r line; do echo \"$line\"; done < /tmp/{env}.out")
    return result.stdout if result.returncode == 0 else ""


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


def podman_pauses():
    """Rootless Podman's pause processes with their cgroups, found as Podman finds
    one (pkg/rootless isPauseProcess): _PODMAN_PAUSE=1 in its environment."""
    found = {}
    for entry in Path("/proc").iterdir():
        if entry.name.isdigit():
            try:
                if b"_PODMAN_PAUSE=1" in (entry / "environ").read_bytes().split(b"\0"):
                    found[int(entry.name)] = (entry / "cgroup").read_text()
            except OSError:
                pass
    return found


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
        write(RC, SSH_ON + 'ssh_listen="lan"\n')
        service.send_signal(signal.SIGHUP)
        eventually(lambda: ss_ready(PHYSICAL_LAN4), "LAN mode listens on the moved physical link but not veth")
        with subprocess.Popen((CLIENT, "--receive-key", "sshfixture", "--timeout", "10"), stdout=subprocess.PIPE,
                              text=True) as enrollment:
            try:
                ready = select.select([enrollment.stdout], [], [], 5)[0]
                check(ready and enrollment.stdout.readline().startswith(f"READY\thttp://{PHYSICAL_LAN4}:"),
                      "LAN key enrollment discovers the same moved physical link")
            finally:
                enrollment.terminate()
        write(RC, SSH_ON)
        service.send_signal(signal.SIGHUP)
        eventually(ss_ready, "returning to tailnet mode closes the LAN listener")
        in_ip("address", "add", f"{SERVER4}/24", "dev", "tailscale0")
        in_ip("-6", "address", "add", f"{SERVER6}/64", "dev", "tailscale0", "nodad")
        eventually(lambda: ss_ready(SERVER4, SERVER6), "listens only on exact late tailnet IPv4 and IPv6 addresses")
        check(not procs(GROUP) and procs(DAEMON) and all("sshd" in cmdline(int(pid)) for pid in procs(DAEMON))
              and not populated(SESSIONS), "the listener runs in daemon/, the parent holds no process, no session is open")
        # Its own source address: OpenSSH's per-source penalty for a connection that never authenticates.
        with socket.create_connection((SERVER4, 22), timeout=5, source_address=("100.64.17.16", 0)) as probe:
            check(probe.recv(64).startswith(b"SSH-2.0-") and len(procs(DAEMON)) > 1 and not populated(SESSIONS),
                  "a connection still authenticating stays in daemon/ and is not a session")
        check(HOST.stat().st_mode & 0o777 == 0o600, "opt-in creates a private host key")
        check(refused((*ssh_args(), "true"), "host key verification failed|no .* host key is known"),
              "unknown host key is not trusted")
        pub = run("ssh-keygen", "-y", "-f", str(HOST), capture_output=True, text=True).stdout
        write(WORK / "known_hosts", f"{SERVER4},{SERVER6},{NEXT4} {pub}")
        for addr in (SERVER4, SERVER6):
            out = run(*ssh_args(addr), "id -u; cat /etc/resolv.conf; cat /proc/self/cgroup",
                      capture_output=True, text=True).stdout
            check(out.startswith("1000\n# tailnet-only test resolver\n")
                  and out.endswith(SESSION_CGROUP), f"pubkey exec as regular user in the sessions cgroup via {addr}")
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
        # A command run over SSH gives back its exact exit status, stdout and stderr.
        # Background work is an ordinary guest process: started by one connection, it
        # waits for a release from a later one (its gate, or the guest's own kill), so
        # it outlives the connection and sshd's rebind. No job record, log, supervisor
        # or per-job host cgroup is kept for it (rule 4.4).
        for env, code in COMPUTE_ENVS:
            result = compute_run(SERVER6, env, f"echo {env}-stdout; echo {env}-stderr >&2; exit {code}")
            check(result.returncode == code and result.stdout == f"{env}-stdout\n"
                  and result.stderr.endswith(f"{env}-stderr\n"),
                  f"{env}: run over SSH gives exact exit {code}, stdout and stderr")
            if env == GUEST_KILL:
                work = (f"echo $$ > /tmp/{env}.pid; trap 'echo {env}-stderr >> /tmp/{env}.out; exit {code}' TERM; "
                        f"echo {env}-stdout > /tmp/{env}.out; while :; do sleep 0.05; done")
            else:
                work = (f"while [ ! -e /gates/{env} ]; do sleep 0.05; done; "
                        f"echo {env}-stdout > /tmp/{env}.out; echo {env}-stderr >> /tmp/{env}.out")
            started = compute_run(SERVER6, env, f"/bin/sh -c {shlex.quote(work)} </dev/null >/dev/null 2>&1 & echo started")
            check(started.returncode == 0 and started.stdout == "started\n",
                  f"{env}: background work starts and the run returns at once")
            eventually(lambda: guest_work(env), f"{env}: its background work runs in the instance's cgroup")
        check(not (COMPUTE_ROOT / "supervisors").exists()
              and not any(any((COMPUTE_ROOT / f"env-{env}").rglob("job-*")) for env, _ in COMPUTE_ENVS),
              "no job supervisor or per-job host cgroup")
        # Without systemd, rootless Podman leaves its pause process (catatonit -P, which
        # keeps the operator's user namespace) in the cgroup of the client that made it:
        # here the image import over SSH. It must not keep sessions/ populated.
        pauses = podman_pauses()
        print(f"Podman pause processes: {pauses or 'none'}", flush=True)
        check(all(line == COMPUTE_CLIENTS_CGROUP for line in pauses.values()),
              f"each Podman pause process ({len(pauses)} found) runs in compute's Podman client group, "
              "not in the SSH session that made it")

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

        tty, pid = pty_session(SERVER6)
        with tty:
            try:
                check(Path(f"/proc/{pid}/cgroup").read_text() == SESSION_CGROUP and populated(SESSIONS),
                      "PTY runs in the sessions cgroup, which shows it open")
                in_ip("address", "del", f"{SERVER4}/24", "dev", "tailscale0")
                in_ip("address", "add", f"{NEXT4}/24", "dev", "tailscale0")
                eventually(lambda: ss_ready(NEXT4, SERVER6), "rebinds after address replacement")
                # Replacing the listener ends it and connections still authenticating, not sessions.
                check(session_answers(tty, "rebind"), "a PTY session over a kept address outlives the listener's rebind")
                check(tty.wait(timeout=5) == 0, "that session ends when its shell exits")
            finally:
                if tty.poll() is None:
                    tty.kill()
        try:
            eventually(lambda: not populated(SESSIONS), "sessions/ shows no session open once they end")
        except AssertionError:
            for pid in (SESSIONS / "cgroup.procs").read_text().split():
                try:
                    cmd = Path(f"/proc/{pid}/cmdline").read_bytes().replace(b"\0", b" ").decode(errors="replace")
                except OSError as e:
                    cmd = f"({e.strerror})"
                print(f"sessions/ still holds {pid}: {cmd}", flush=True)
            raise
        check(run(*ssh_args(NEXT4), "id -u", capture_output=True, text=True).stdout == "1000\n",
              "new address accepts the same pinned host key")

        for env, code in COMPUTE_ENVS:
            check(guest_work(env), f"{env}: background work survives SSH disconnect and sshd rebind")
            if env == GUEST_KILL:
                # Its first line is written after the TERM trap is armed.
                eventually(lambda: guest_output(NEXT4, env) == f"{env}-stdout\n", f"{env}: work is ready for TERM")
                killed = compute_run(NEXT4, env, f'read pid < /tmp/{env}.pid; kill -TERM "$pid"')
                check(killed.returncode == 0, f"{env}: the guest's own kill, run over SSH, reaches its work")
                release = "the guest's own kill"
            else:
                run(*ssh_args(NEXT4), f"touch {GATES / env}")
                release = "its gate"
            eventually(lambda: not guest_work(env), f"{env}: work ends after {release}, sent over SSH")
            check(guest_output(NEXT4, env) == f"{env}-stdout\n{env}-stderr\n",
                  f"{env}: its output stays in the env's writable root")
        # An env's instance outlives its connections; stopping it over SSH shuts its
        # own init down cleanly and leaves no process in its cgroup tree (kept for
        # the next start).
        for env, _ in COMPUTE_ENVS:
            stopped = json.loads(compute_ssh(NEXT4, "env", "stop", env))
            events = COMPUTE_ROOT / f"env-{env}" / "cgroup.events"
            check(stopped.get("running") is False and stopped.get("guest_exit_code") == 0
                  and (not events.exists() or "populated 0" in events.read_text().splitlines()),
                  f"{env}: env stop over SSH ends the guest init with exit 0 and empties the instance's cgroup")

        # Process 1 stops the service (to restart it after an update) while rc.conf
        # still starts it: SIGTERM to the service's process group. The listener ends;
        # open sessions run on, and the next supervisor's listener leaves them alone.
        write(RC, SSH_ON)
        tty, pid = pty_session(NEXT4)
        with tty:
            try:
                os.killpg(service.pid, 15)
                check(service.wait(timeout=10) == 0, "service stops cleanly while SSH stays on")
                check(ss_ready() and not procs(DAEMON) and populated(SESSIONS)
                      and Path(f"/proc/{pid}/cgroup").read_text() == SESSION_CGROUP,
                      "stopping the service ends the listener only; the open session stays in sessions/")
                service = subprocess.Popen((CLIENT,), start_new_session=True)
                eventually(lambda: ss_ready(NEXT4, SERVER6), "the restarted service listens again")
                check(run(*ssh_args(NEXT4), "cat /proc/self/cgroup", capture_output=True, text=True).stdout == SESSION_CGROUP,
                      "the restarted listener's sessions go to sessions/")
                check(session_answers(tty, "restart"), "a session opened before the restart still answers over its connection")
                check(tty.wait(timeout=5) == 0, "that session ends when its shell exits")
            finally:
                if tty.poll() is None:
                    tty.kill()

        # The person turns SSH off (settings removes service_tailnet_ssh, then process 1
        # stops the service): its open sessions end too, as before the split.
        detached = ssh_detached(NEXT4)
        write(RC, SSH_OFF)
        os.killpg(service.pid, 15)
        check(service.wait(timeout=10) == 0, "service shuts down cleanly")
        check(ss_ready() and not GROUP.exists() and "locachy-tailnet-ssh" not in in_net("nft", "list", "tables").stdout,
              "no remaining SSH listener, cgroup, or firewall table")
        check(process_exited(detached), "turning SSH off kills ordinary detached SSH process")

        # A supervisor from before the daemon/sessions split kept its listener and
        # sessions in the service cgroup itself; one that died uncleanly left them
        # there. The next start ends them, as that supervisor would have.
        GROUP.mkdir()
        stray = subprocess.Popen(("sleep", "90"))
        (GROUP / "cgroup.procs").write_text(f"{stray.pid}\n")
        write(RC, SSH_ON)
        service = subprocess.Popen((CLIENT,), start_new_session=True)
        eventually(lambda: ss_ready(NEXT4, SERVER6), "starts over what an older supervisor left")
        check(stray.wait(timeout=5) == -9 and not procs(GROUP),
              "a process left in the service cgroup itself ends at start; the parent stays empty")
        write(RC, SSH_OFF)
        os.killpg(service.pid, 15)
        check(service.wait(timeout=10) == 0 and not GROUP.exists(), "turning SSH off removes the service's cgroups")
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
