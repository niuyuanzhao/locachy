#!/usr/bin/env python3
"""Authenticated, explicitly selected rescue Ethernet cable (live medium only).

The UI owns the password prompt. start reads exact password bytes from stdin;
no action prints them. The service owns sshd's cgroup and private shadow mount.
Only this service's network interface and files are cleaned up, never targets.
"""
import contextlib
from gettext import gettext as _
import ipaddress
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import time

sys.dont_write_bytecode = True
sys.path[:0] = [
    d for d in (str(Path(__file__).resolve().parent.parent / "link"), "/usr/local/lib/locachy",
                "/usr/local/src/locachy/link") if d not in sys.path and os.path.isdir(d)
]
import locachy_config  # noqa: E402
import locachy_sys as lsys  # noqa: E402

ROOT = Path("/run/locachy-rescue/link")
STATE = ROOT / "state.json"
NETNS = "locachy-rescue-link"
SERVICE = "locachy-rescue-link.service"
PORT = 2222
ENV = {"PATH": "/usr/bin:/usr/sbin", "LC_ALL": "C", "LANG": "C"}


class LinkError(Exception):
    pass


def command(args, *, data=None, timeout=15, check=True):
    try:
        result = subprocess.run(args, input=data, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, env=ENV, timeout=timeout)
    except (OSError, subprocess.TimeoutExpired):
        raise LinkError("Command unavailable or timed out: " + args[0]) from None
    if check and result.returncode:
        # Never relay child diagnostics or arguments to the UI or journal.
        raise LinkError(_("Command failed: {command} (status {status})").format(command=args[0], status=result.returncode))
    return result


def text(args, **kwargs):
    return command(args, **kwargs).stdout.decode("utf-8", "replace").strip()


def ip(*args, ns=False, check=True):
    return command(["ip", *(["-n", NETNS] if ns else []), *args], check=check)


def secure_directory(path, *, uid=0, exact=False, error=None, create=True):
    error = error or LinkError("Unsafe rescue runtime directory")
    try:
        fd = lsys.open_checked_dir(path, owner=uid, forbidden_mode=0o077, create_mode=0o700 if create else None)
    except PermissionError as exc:
        raise error from exc
    try:
        if exact and stat.S_IMODE(os.fstat(fd).st_mode) != 0o700:
            raise error
    except BaseException:
        os.close(fd)
        raise
    return fd


@contextlib.contextmanager
def locked(name):
    os.close(secure_directory(ROOT.parent))
    with (lsys.owned_fd(secure_directory(ROOT)) as dir_fd,
          lsys.flock_at(dir_fd, name, lsys.LockSpec(owners=frozenset({0}), forbidden_mode=0o7177))):
        yield


def save(record, **changes):
    record.update(changes)
    with lsys.owned_fd(secure_directory(STATE.parent, create=False)) as dir_fd:
        locachy_config.write_json_record(STATE.name, record, locked=False, err_cls=LinkError,
                                         indent=None, sort_keys=False, dir_fd=dir_fd)


def load():
    try:
        dir_fd = secure_directory(STATE.parent, create=False)
    except FileNotFoundError:
        return None
    with lsys.owned_fd(dir_fd):
        return locachy_config.read_json_record(STATE.name, dir_fd=dir_fd, default=None, expect_dict=True,
            err_cls=LinkError, policy=locachy_config.RecordPolicy(1 << 20, frozenset({0}), 0o077))


def valid_name(name):
    return bool(re.fullmatch(r"[A-Za-z0-9_.-]{1,15}", name)) and name not in (".", "..")


def interfaces():
    found = []
    for path in sorted(Path("/sys/class/net").iterdir()):
        try:
            if (not valid_name(path.name) or not (path / "device").exists()
                    or (path / "wireless").exists() or (path / "phy80211").exists()
                    or (path / "type").read_text().strip() != "1"
                    or (path / "master").exists()):
                continue
            address = (path / "address").read_text().strip()
            try:
                carrier = (path / "carrier").read_text().strip() == "1"
            except OSError:
                carrier = False
            found.append({"name": path.name, "address": address, "carrier": carrier})
        except OSError:
            continue
    return found


def validate_password(password):
    if not 12 <= len(password) <= 256:
        raise LinkError("The session password must contain 12 to 256 bytes")
    if any(c in password for c in (b"\x00", b"\n", b"\r")):
        raise LinkError("The session password cannot contain NUL or line breaks")


def private_auth(password):
    # OpenSSL's random salt and stdin interface need neither a plaintext
    # password file nor the global account lock.
    auth = ROOT / "auth"
    for path in (auth, auth / "etc"):
        os.close(secure_directory(path))
    rows = Path("/etc/shadow").read_bytes().splitlines()
    if sum(row.startswith(b"root:") for row in rows) != 1:
        raise LinkError("The live root account is not uniquely defined")
    hashed = command(["openssl", "passwd", "-6", "-stdin"], data=password + b"\n").stdout.strip()
    if not re.fullmatch(rb"\$6\$[./A-Za-z0-9]{1,16}\$[./A-Za-z0-9]{86}", hashed):
        raise LinkError("The private session password was not hashed")
    # No inherited aging policy may prevent this temporary rescue account.
    replacement = b"root:" + hashed + b":::::::\n"
    locachy_config.atomic_write_bytes(auth / "etc/shadow", b"".join(
        replacement if row.startswith(b"root:") else row + b"\n" for row in rows), mode=0o600, parent_nofollow=True)


def ssh_config(address, interface):
    return f"""Port {PORT}
AddressFamily inet6
ListenAddress [{address}%{interface}]:{PORT}
HostKey {ROOT}/host_ed25519
PidFile {ROOT}/sshd.pid
UsePAM no
PermitRootLogin yes
AllowUsers root
AuthenticationMethods password
PasswordAuthentication yes
PermitEmptyPasswords no
KbdInteractiveAuthentication no
PubkeyAuthentication no
HostbasedAuthentication no
GSSAPIAuthentication no
AuthorizedKeysFile none
DisableForwarding yes
PermitTunnel no
PermitUserRC no
PermitUserEnvironment no
X11Forwarding no
UseDNS no
LoginGraceTime 30
MaxAuthTries 3
MaxStartups 2:30:4
MaxSessions 4
ClientAliveInterval 30
ClientAliveCountMax 3
PrintMotd no
LogLevel ERROR
Subsystem sftp internal-sftp
"""


def service_active(unit=SERVICE):
    return command(["systemctl", "is-active", "--quiet", unit], check=False).returncode == 0


def start(interface, password):
    validate_password(password)
    with locked("control.lock"):
        if load() is not None or service_active():
            raise LinkError("A rescue cable session already exists; stop it first")
        if interface not in {row["name"] for row in interfaces()}:
            raise LinkError("Select a physical, unenslaved Ethernet port")
        if Path("/run/netns", NETNS).exists():
            raise LinkError("The rescue network namespace is already owned")
        path = Path("/sys/class/net") / interface
        link = json.loads(ip("-j", "address", "show", "dev", interface).stdout)[0]
        # A device with existing unmanaged L3 state cannot be faithfully rebuilt
        # from only a profile UUID. Refuse it instead of silently losing routes.
        nm = service_active("NetworkManager.service")
        fields = ("GENERAL.NM-MANAGED", "GENERAL.CON-UUID", "GENERAL.STATE", "GENERAL.AUTOCONNECT")
        if nm:
            output = text(["nmcli", "--terse", "--mode", "multiline", "--fields", ",".join(fields),
                           "device", "show", interface])
            lines = [line.partition(":") for line in output.splitlines()]
            rows = {key: value for key, sep, value in lines if sep}
            if len(lines) != len(fields) or set(rows) != set(fields):
                raise LinkError(_("The port's NetworkManager state is unavailable"))
            nm_managed, uuid, nm_state, autoconnect = (rows[field] for field in fields)
        else:
            nm_managed, uuid, nm_state, autoconnect = "no", "", "", "no"
        if (nm_managed not in ("yes", "no") or
                (nm_managed == "yes" and (not re.match(r"^[0-9]+\b", nm_state) or autoconnect not in ("yes", "no")))):
            raise LinkError(_("The port's NetworkManager state is unavailable"))
        managed = nm_managed == "yes"
        uuid = uuid if managed and uuid != "--" else ""
        nm_active = managed and bool(re.match(r"^100\b", nm_state))
        if not managed and link.get("addr_info"):
            raise LinkError("The unmanaged port has configured addresses; release it first")
        if managed and nm_active and not uuid:
            raise LinkError("The connected port has no restorable NetworkManager profile")
        if uuid and not re.fullmatch(r"[a-fA-F0-9-]{36}", uuid):
            raise LinkError("The port's NetworkManager connection identity is invalid")
        state = {"interface": interface, "device": str((path / "device").resolve()),
                 "ifindex": link["ifindex"], "mac": link["address"],
                 "up": "UP" in link.get("flags", []), "nm_running": nm,
                 "nm_managed": managed, "nm_uuid": uuid, "nm_active": nm_active,
                 "nm_autoconnect": autoconnect if managed else "no",
                 "address": "", "fingerprint": "", "state": "preparing",
                 "detached": False, "namespace": False, "moved": False}
        save(state)  # All subsequent side effects have a rollback record.
        try:
            private_auth(password)
            command(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", str(ROOT / "host_ed25519")])
            fingerprint = text(["ssh-keygen", "-l", "-E", "sha256", "-f", str(ROOT / "host_ed25519.pub")])
            save(state, fingerprint=fingerprint.split()[1])
            if managed:
                save(state, detached=True)
                command(["nmcli", "device", "set", interface, "autoconnect", "no"])
                command(["nmcli", "device", "set", interface, "managed", "no"])
            ip("netns", "add", NETNS)
            save(state, namespace=True)
            # Namespace defaults must be set before the physical interface moves in.
            ipv6 = "net.ipv6.conf."
            sysctl = ["ip", "netns", "exec", NETNS, "sysctl", "-q", "-w"]
            command([*sysctl, "net.ipv4.ip_forward=0", ipv6 + "all.forwarding=0", ipv6 + "default.accept_ra=0",
                     ipv6 + "default.autoconf=0", ipv6 + "default.disable_ipv6=0"])
            ip("link", "set", "dev", interface, "down")
            ip("link", "set", "dev", interface, "netns", NETNS)
            save(state, moved=True)
            ip("address", "flush", "dev", interface, ns=True)
            ip("-6", "address", "flush", "dev", interface, ns=True)
            # Toggling IPv6 regenerates only the kernel link-local address, with DAD.
            command([*sysctl, *(f"{ipv6}{interface}.{key}={value}" for key, value in (
                ("accept_ra", 0), ("autoconf", 0), ("forwarding", 0), ("disable_ipv6", 0),
                ("use_tempaddr", 0), ("addr_gen_mode", 0), ("disable_ipv6", 1), ("disable_ipv6", 0)))])
            ip("link", "set", "dev", "lo", "up", ns=True)
            ip("link", "set", "dev", interface, "up", ns=True)
            deadline = time.monotonic() + 12
            while time.monotonic() < deadline and not state["address"]:
                row = json.loads(ip("-j", "address", "show", "dev", interface, ns=True).stdout)[0]
                for item in row.get("addr_info", []):
                    flags = item.get("flags", [])
                    if item.get("dadfailed") or "dadfailed" in flags:
                        raise LinkError("The rescue port's IPv6 duplicate-address check failed")
                    tentative = item.get("tentative") or "tentative" in flags
                    if (item.get("family") == "inet6" and item.get("scope") == "link"
                            and not tentative and ipaddress.ip_address(item["local"]).is_link_local):
                        save(state, address=item["local"])
                        break
                if not state["address"]:
                    time.sleep(0.1)
            if not state["address"]:
                raise LinkError("No usable IPv6 link-local address; check the selected cable")
            locachy_config.atomic_write_bytes(ROOT / "sshd_config", ssh_config(state["address"], interface).encode(),
                                              mode=0o600, parent_nofollow=True)
            command(["ip", "netns", "exec", NETNS, "sshd", "-t", "-f", str(ROOT / "sshd_config")])
            save(state, state="starting")
            command(["systemctl", "start", SERVICE], timeout=25)
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                if not service_active():
                    break
                ss = command(["ip", "netns", "exec", NETNS, "ss", "-H", "-lnt", "sport", "=", str(PORT)], check=False)
                if ss.returncode == 0 and ss.stdout.strip():
                    save(state, state="active")
                    return "Authenticated rescue cable enabled"
                time.sleep(0.1)
            raise LinkError("The rescue SSH service did not start listening")
        except Exception:
            command(["systemctl", "stop", SERVICE], check=False, timeout=25)
            cleanup()
            raise


def interface_by_identity(state):
    for path in Path("/sys/class/net").iterdir():
        device = path / "device"
        if device.exists() and str(device.resolve()) == state["device"]:
            return path.name
    return None


def cleanup():
    # This runs in the host netns, including ExecStopPost. Never hold the
    # control lock here: a stop request waits for ExecStopPost synchronously.
    with locked("cleanup.lock"):
        state = load()
        if state is None:
            return "No rescue cable session to clean up"
        save(state, state="stopping")
        if Path("/run/netns", NETNS).exists() and state["namespace"]:
            pids = text(["ip", "netns", "pids", NETNS]).split()
            if pids:
                raise LinkError("Rescue processes remain; stop the service before cleanup")
            # Destroying an empty named netns returns physical devices to their
            # initial namespace. Do not depend on the caller's PID namespace.
            ip("netns", "delete", NETNS)
        # Namespace destruction returns physical devices asynchronously. Wait
        # for udev/sysfs rather than confusing that handoff with unplugging.
        deadline = time.monotonic() + 5
        interface = interface_by_identity(state)
        while interface is None and time.monotonic() < deadline:
            time.sleep(0.1)
            interface = interface_by_identity(state)
        if interface is None:
            raise LinkError("The selected rescue port disappeared; reconnect it and retry cleanup")
        if state["moved"]:
            ip("link", "set", "dev", interface, "down")
            ip("address", "flush", "dev", interface)
            ip("-6", "address", "flush", "dev", interface)
            ip("link", "set", "dev", interface, "address", state["mac"])
            save(state, moved=False)
        if state["detached"]:
            if not service_active("NetworkManager.service"):
                raise LinkError("NetworkManager is unavailable; retry cleanup after it returns")
            command(["nmcli", "device", "set", interface, "autoconnect", "no"])
            command(["nmcli", "device", "set", interface, "managed", "yes"])
            if state.get("nm_active") and state["nm_uuid"]:
                command(["nmcli", "--wait", "10", "connection", "up", "uuid", state["nm_uuid"],
                         "ifname", interface], timeout=15)
            command(["nmcli", "device", "set", interface, "autoconnect", state["nm_autoconnect"]])
            save(state, detached=False)
        if state["up"] and not state.get("nm_active"):
            ip("link", "set", "dev", interface, "up")
        for path in ROOT.iterdir():
            if path.name in ("control.lock", "cleanup.lock", "state.json"):
                continue
            lsys.remove_path(path, missing_ok=False)
        STATE.unlink()
        return "Rescue cable stopped; the selected port was restored"


def stop():
    with locked("control.lock"):
        command(["systemctl", "stop", SERVICE], timeout=25)
        if service_active():
            raise LinkError("The rescue SSH service is still active")
        return cleanup()


def serve():
    state = load()
    if not state or state["state"] not in ("starting", "active"):
        raise LinkError("No prepared rescue cable session")
    # Verify the unit really installed the private bind before accepting logins.
    if not os.path.samefile("/etc/shadow", ROOT / "auth/etc/shadow"):
        raise LinkError("The private authentication mount is missing")
    namespace = os.open("/run/netns/" + NETNS, os.O_RDONLY)
    try:
        if hasattr(os, "setns"):
            os.setns(namespace, 0)
        else:
            import ctypes
            libc = ctypes.CDLL(None, use_errno=True)
            if libc.setns(namespace, 0) != 0:
                raise LinkError("Cannot enter the rescue network namespace")
    finally:
        os.close(namespace)
    executable = shutil.which("sshd", path=ENV["PATH"])
    if not executable:
        raise LinkError("OpenSSH server is unavailable")
    os.execve(executable, [executable, "-D", "-e", "-f", str(ROOT / "sshd_config")], ENV)


def main():
    output, error = "", ""
    try:
        if sys.platform != "linux" or os.geteuid() != 0:
            raise LinkError("The rescue cable helper requires Linux live root")
        os.umask(0o077)
        action = sys.argv[1] if len(sys.argv) > 1 else ""
        if action == "start" and len(sys.argv) == 3:
            password = sys.stdin.buffer.read(257)
            output = start(sys.argv[2], password)
        elif len(sys.argv) == 2 and action in ("stop", "cleanup", "serve", "status", "interfaces"):
            if operation := {"stop": stop, "cleanup": cleanup, "serve": serve}.get(action):
                output = operation() or ""
        else:
            raise LinkError("Usage: rescue-link.py status|interfaces|start INTERFACE|stop|serve|cleanup")
    except Exception as exc:
        error = str(exc) if isinstance(exc, LinkError) else "Rescue cable operation failed"
    default_link = {"active": False, "interface": "", "address": "", "port": PORT, "fingerprint": "", "state": "off"}
    link = default_link.copy()
    try:
        if sys.platform == "linux" and os.geteuid() == 0:
            state = load()
            if state:
                link.update({key: state.get(key, "") for key in ("interface", "address", "fingerprint", "state")})
                ss = command(["ip", "netns", "exec", NETNS, "ss", "-H", "-lnt", "sport", "=", str(PORT)], check=False)
                link["active"] = state["state"] == "active" and service_active() and ss.returncode == 0 and bool(ss.stdout.strip())
                if state["state"] == "active" and not link["active"]:
                    link["state"] = "failed"
        ports = interfaces() if sys.platform == "linux" else []
    except Exception:
        link = dict(default_link, state="failed")
        ports = []
        error = error or "Cannot read rescue cable state"
    print(json.dumps({"ok": not bool(error), "link": link, "interfaces": ports,
                      "output": output, "error": error}))
    return 1 if error else 0


if __name__ == "__main__":
    sys.exit(main())
