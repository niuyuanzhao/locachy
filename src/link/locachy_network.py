#!/usr/bin/python3
"""locachy_network.py: fail-closed transitions of the full-system network
layers of locachy-net (layer 1 Tor, layer 2 Clash; network-layers in
tor-client and clash-client). A short synchronous request, not a service:
it never waits for a daemon.

  set [--tor off|mihomo|bridges] [--clash off|tun|proxy]
        the target policy (an omitted layer stays as configured); a layer
        that is on needs its program (mihomo; tor; lyrebird for bridges),
        else the request is refused (exit 2)
  reconcile   enforce what rc.conf says (network-client, the daemons)
  status [--text]   desired / applied / phase / error, and the daemons
  lan         refresh Tor's local networks (tor-client)
  daemon claim tor|clash               print a generation token
  daemon release tor|clash TOKEN [--failed MESSAGE]

Every transition, under the stable STATE/policy.lock:
  1. a transition table blocks all output and forwarding but loopback and
     DHCP (locachy-transition, priority -250, before every other table);
  2. both layers' tables are replaced in one nft batch (one transaction);
  3. rc.conf is committed once, all keys together (locachy_config);
  4. only then the transition table goes.
A failure at any step leaves the transition table: nothing leaves until a
later set or reconcile succeeds. A failed request that was not committed is
not silently replaced by the older configuration: reconcile keeps the block
until set is run again (retry, or another choice).

Lock order: policy.lock, then rc.conf.lock. Daemon lifetimes have their own
STATE/LAYER.lifecycle.lock, taken by tor-client and clash-client for their
whole run (inherited by tor and mihomo, which die with them: pdeathsig);
policy.lock is never held while a daemon starts or stops.

Exit status: 0 applied (or queued: no locachy-net yet); 1 failed, the network
blocked; 2 usage or a refused request, nothing changed; 3 a stale daemon
generation, nothing touched; 4 failed and the block could not be loaded.
"""
import argparse
import contextlib
from dataclasses import dataclass
import errno
import gettext
import hashlib
import hmac
import ipaddress
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import sys
import time
import uuid

sys.dont_write_bytecode = True
import locachy_config  # noqa: E402 (after the bytecode switch: nothing cached in the library)
import locachy_sys  # noqa: E402 (netns_argv: the one way into a network namespace)

HERE = Path(__file__).resolve().parent
LIB_DIR = Path("/usr/local/lib/locachy")
RC = Path(os.environ.get("LOCACHY_NETWORK_RC", "/etc/locachy/rc.conf"))
STATE = Path(os.environ.get("LOCACHY_NETWORK_STATE", "/var/lib/locachy/network"))
NS = os.environ.get("LOCACHY_NETWORK_NETNS", "locachy-net")
TOR_ENFORCE = os.environ.get("LOCACHY_TOR_ENFORCE", str(HERE / "tor-enforce"))
CLASH_CLIENT = os.environ.get("LOCACHY_CLASH_CLIENT", str(HERE / "clash-client"))
TOR_RUN = Path(os.environ.get("LOCACHY_TOR_RUN", "/run/locachy/tor"))
TOR_SERVICE = "/usr/local/lib/locachy/tor-client"
CLASH_SERVICE = "/usr/local/lib/locachy/clash-client"
FRONTS = ("mihomo", "bridges")
MODES = ("tun", "proxy")
TRANSITION = "locachy-transition"
_SHARED = None
_ = gettext.gettext


def _sibling(name):
    """A data file beside this module (source tree) or in LOCachy's library."""
    for directory in (HERE, LIB_DIR):
        candidate = directory / name
        if candidate.is_file():
            return candidate
    raise RuntimeError(f"{name} is not installed")


def shared(name):
    """A network-layer number of locachy_rc.sh (LOCACHY_*), the one place the
    shell scripts and this helper take them from: mihomo's table, rules and
    interface, Tor's ports."""
    global _SHARED
    if _SHARED is None:
        _SHARED = locachy_config.read_rc(_sibling("locachy_rc.sh"))
    try:
        return _SHARED[name]
    except KeyError:
        raise RuntimeError(f"locachy_rc.sh has no {name}") from None

def drain_fd(fd, bufsize=65536):
    """Read a non-blocking wakeup pipe or inotify descriptor until it is empty.
    EAGAIN and EINTR end the drain; any other error is raised, never hidden
    (the shared drain of the link/ services: gestures, rclone-client)."""
    while True:
        try:
            if not os.read(fd, bufsize):
                break
        except BlockingIOError:
            break
        except OSError as exc:
            if exc.errno in (errno.EAGAIN, errno.EWOULDBLOCK, errno.EINTR):
                break
            raise


class Failed(Exception):
    """The transition failed with the block in place."""


class Unprotected(Exception):
    """Not even the block could be loaded."""


def run(argv, text=None):
    return subprocess.run([str(a) for a in argv], input=text, text=True, capture_output=True,
                          timeout=30, check=True)


def in_ns(*argv, text=None):
    return run(locachy_sys.netns_argv(argv, NS, required=True), text)


def https_argv(url, *, curl="curl", max_bytes=None, max_time=None, max_redirs=0,
               connect_timeout=None, display=("--silent", "--show-error"),
               netns_policy=None, drop=False, transfer=(), fixture_file=False):
    """Build a curl transfer; callers still own validation, digest and output FDs.

    netns_policy wraps argv outside any privilege drop (e.g. netns_argv).
    Only an explicitly enabled local fixture may use file:; redirects stay HTTPS.
    """
    cmd = [curl, "--disable", "--fail", *display, "--proto", "=file" if fixture_file else "=https",
           "--proto-redir", "=https", "--tlsv1.2"]
    if max_redirs > 0:
        cmd += ["--location", "--max-redirs", str(max_redirs)]
    for flag, value in (("--connect-timeout", connect_timeout), ("--max-time", max_time),
                        ("--max-filesize", max_bytes)):
        if value is not None:
            cmd += [flag, str(value)]
    cmd += [*transfer, "--", url]
    if drop:
        cmd = locachy_sys.nobody_argv(cmd)
    return netns_policy(cmd) if netns_policy is not None else cmd


@dataclass(frozen=True)
class HttpsPolicy:
    curl: str = "curl"
    max_bytes: int | None = None
    max_time: float | None = None
    deadline: float | None = None
    max_redirs: int = 0
    connect_timeout: float | None = None
    netns_policy: object = None
    drop: bool = False
    fixture_file: bool = False
    cwd: str | None = None
    stderr_limit: int = 8192

    def argv(self, url, max_bytes):
        return https_argv(url, curl=self.curl, max_bytes=max_bytes, max_time=self.max_time,
                          max_redirs=self.max_redirs, connect_timeout=self.connect_timeout,
                          netns_policy=self.netns_policy, drop=self.drop, fixture_file=self.fixture_file,
                          transfer=("-o", "-"))


@dataclass(frozen=True)
class TransferResult:
    size: int
    hexdigest: str | None


class TransferError(RuntimeError):
    pass


def stream_https(url, out_fd_or_file, *, policy: HttpsPolicy, expected_size=None,
                 digest=None, progress=None) -> TransferResult:
    """Stream into caller-owned staging. digest is (hashlib name, expected hex).

    progress receives the cumulative bytes written. The destination must not
    block indefinitely (normally a staged regular file); this never publishes.
    """
    deadline = policy.deadline
    if deadline is None:
        deadline = time.monotonic() + (120 if policy.max_time is None else policy.max_time)
    limits = [limit for limit in (policy.max_bytes, expected_size) if limit is not None]
    limit = min(limits) if limits else None
    if limit is not None and limit < 0:
        raise ValueError(_("negative transfer size limit"))
    hasher = hashlib.new(digest[0]) if digest is not None else None
    total = 0

    def write(chunk):
        nonlocal total
        if isinstance(out_fd_or_file, int):
            locachy_sys.write_all(out_fd_or_file, chunk)
        elif out_fd_or_file.write(chunk) != len(chunk):
            raise OSError(_("short write while staging downloaded artifact"))
        total += len(chunk)
        if hasher is not None:
            hasher.update(chunk)
        if progress is not None:
            progress(total)

    try:
        locachy_sys.capture_command(policy.argv(url, limit), stdout=write, max_output=limit,
                                    stderr_limit=policy.stderr_limit, cwd=policy.cwd,
                                    deadline=deadline)
    except locachy_sys.OutputLimitExceeded as exc:
        msg = (_("download exceeded expected size ({limit} bytes)") if limit == expected_size
               else _("download exceeded size limit ({limit} bytes)"))
        raise TransferError(msg.format(limit=exc.limit)) from exc
    except subprocess.TimeoutExpired as exc:
        raise TransferError(_("download timed out")) from exc
    except subprocess.CalledProcessError as exc:
        detail = locachy_sys.command_detail(exc).splitlines()[-1]
        raise TransferError(_("download failed ({detail})").format(detail=detail)) from exc
    if expected_size is not None and total != expected_size:
        raise TransferError(_("size mismatch (got {total}, expected {expected})").format(total=total, expected=expected_size))
    actual = hasher.hexdigest() if hasher is not None else None
    if digest is not None and not hmac.compare_digest(actual, digest[1]):
        raise TransferError(_("{algorithm} mismatch (got {actual}, expected {expected})").format(
            algorithm=digest[0], actual=actual, expected=digest[1]))
    return TransferResult(total, actual)


@dataclass(frozen=True)
class InterfaceAddress:
    ifname: str
    ifindex: int
    address: ipaddress.IPv4Address | ipaddress.IPv6Address
    family: socket.AddressFamily
    scope: str
    driver: str
    link_flags: frozenset[str]
    flags: frozenset[str]


def interface_addresses(*, prefix=(), family=socket.AF_UNSPEC, deadline=None,
                        sys_net=Path("/sys/class/net")) -> tuple[InterfaceAddress, ...]:
    """Discover addresses without policy filtering or wildcard fallback.

    Prefixes match interface names; link and address flags stay separate.
    Driver links missing for virtual or concurrently removed devices are normal.
    """
    if family not in (socket.AF_UNSPEC, socket.AF_INET, socket.AF_INET6):
        raise ValueError(_("unsupported address family: {family}").format(family=family))
    proc = locachy_sys.capture_command(("ip", "-j", "address", "show"), max_output=8 * 1024 * 1024,
                                       deadline=time.monotonic() + 5 if deadline is None else deadline)
    links = json.loads(proc.stdout.decode("utf-8"))
    if not isinstance(links, list):
        raise ValueError(_("ip address output is not a list"))
    result = []
    for link in links:
        if not isinstance(link, dict):
            raise ValueError(_("invalid ip link record"))
        name = link.get("ifname", "")
        if not re.fullmatch(r"[A-Za-z0-9._:+-]{1,15}", name) or name in (".", ".."):
            continue
        if prefix and not name.startswith(prefix):
            continue
        index = int(link.get("ifindex", 0))
        try:
            driver = os.path.basename(os.readlink(Path(sys_net) / name / "device/driver"))
        except FileNotFoundError:
            driver = ""
        link_flags = frozenset(link.get("flags", ()))
        for info in link.get("addr_info", ()):
            try:
                addr = ipaddress.ip_address(info["local"])
            except (KeyError, ValueError):
                continue
            af = socket.AF_INET if addr.version == 4 else socket.AF_INET6
            if family not in (socket.AF_UNSPEC, af):
                continue
            flags = frozenset(info.get("flags", ())) | {key for key in ("tentative", "dadfailed") if info.get(key)}
            result.append(InterfaceAddress(name, index, addr, af, info.get("scope", ""), driver, link_flags, flags))
    return tuple(result)


def configured():
    """The policy rc.conf has, as the daemons read it (tor-client, clash-client,
    locachy_rc.sh): a layer is on when its service line has a command."""
    values = locachy_config.read_rc(RC)
    tor = "off"
    if values.get("service_tor", ""):
        tor = values.get("tor_front") if values.get("tor_front") in FRONTS else "none"
    clash = "off"
    if values.get("service_clash", ""):
        clash = "proxy" if values.get("clash_mode") == "proxy" else "tun"
    return {"tor": tor, "clash": clash}


def installed(variable, default):
    """Is the program there that settings checks before it offers its layer:
    the same path, and the override the daemons take (clash-client's
    LOCACHY_MIHOMO, tor-client's LOCACHY_TOR and LOCACHY_LYREBIRD)."""
    return os.access(os.environ.get(variable, default), os.X_OK)


def refused(target):
    """Why the target is refused; None when it is allowed."""
    if target["tor"] == "none":
        return "Tor needs a way out: mihomo or bridges"
    if target["tor"] == "mihomo" and target["clash"] == "off":
        return "Clash is Tor's front: put Tor through bridges or off first, or both off together"
    # A layer that is on needs its program: settings offers a layer only then
    # (settings.c: clash_installed, tor_installed, and lyrebird_installed for
    # the bridges front). Off needs nothing.
    if target["clash"] != "off" and not installed("LOCACHY_MIHOMO", "/usr/bin/mihomo"):
        return "Clash is on, but mihomo is not installed: install it in settings first"
    if target["tor"] != "off" and not installed("LOCACHY_TOR", "/usr/bin/tor"):
        return "Tor is on, but tor is not installed: install it in settings first"
    if target["tor"] == "bridges" and not installed("LOCACHY_LYREBIRD", "/usr/bin/lyrebird"):
        return "the bridges need lyrebird, which is not installed: install it in settings first"
    return None


def rc_changes(target):
    changes = {}
    if target["tor"] == "off":
        changes["service_tor"] = None
    else:
        changes.update(service_tor=TOR_SERVICE, tor_front=target["tor"])
    if target["clash"] == "off":
        changes["service_clash"] = None
    else:
        changes.update(service_clash=CLASH_SERVICE, clash_mode=target["clash"])
    return changes


def locked():
    return locachy_config.file_lock(STATE / "policy.lock")


def boot_id():
    try:
        return Path("/proc/sys/kernel/random/boot_id").read_text().strip()
    except OSError:
        return ""


def load_state():
    try:
        state = json.loads((STATE / "status.json").read_text())
    except (FileNotFoundError, ValueError):
        state = {}
    for key, value in (("desired", None), ("applied", None), ("applied_boot", ""), ("phase", "unknown"),
                       ("error", ""), ("generation", ""), ("guard", False), ("daemons", {})):
        state.setdefault(key, value)
    return state


def save_state(state):
    payload = (json.dumps(state, sort_keys=True) + "\n").encode("utf-8")
    locachy_config.transaction(STATE / "status.json", lambda _original: payload)


def have_ns():
    return Path("/run/netns", NS).exists()


def drop_table(name):
    # Declaring it first makes the delete valid whether or not it is there,
    # inside the same batch.
    return f"table inet {name}\ndelete table inet {name}\n"


GUARD = drop_table(TRANSITION) + f"""table inet {TRANSITION} {{
    chain output {{
        type filter hook output priority -250; policy drop;
        oif lo accept
        udp sport 68 udp dport 67 accept
        udp sport 546 udp dport 547 accept
    }}
    chain forward {{
        type filter hook forward priority -250; policy drop;
    }}
}}
"""


def target_rules(target):
    """One batch: both layers' tables as the target has them."""
    if target["tor"] != "off":
        env = dict(os.environ, LOCACHY_TOR_NETNS=NS)
        tor = subprocess.run(["bash", TOR_ENFORCE, "rules", target["tor"]], env=env, text=True,
                             capture_output=True, timeout=30, check=True).stdout
        return tor + drop_table("locachy-clash")
    if target["clash"] == "tun":
        return drop_table("locachy-tor") + run(["bash", CLASH_CLIENT, "--rules"]).stdout
    return drop_table("locachy-tor") + drop_table("locachy-clash")


def detail(error):
    return (getattr(error, "stderr", "") or str(error)).strip().replace("\n", " ")[:400]


def transition(target, commit):
    """Enforce target (and commit it to rc.conf). Holds policy.lock."""
    state = load_state()
    # The phase as the last transition left it, before this one's.
    if commit or state["desired"] is None or state["phase"] != "failed":
        state["desired"] = target
    state.update(generation=uuid.uuid4().hex, phase="applying", error="")
    pending = state["desired"]
    save_state(state)
    step = "the transition block"
    try:
        if have_ns():
            in_ns("nft", "-f", "-", text=GUARD)
            state["guard"] = True
        if pending != target:
            # A failed set that never reached rc.conf: keep blocking rather
            # than fall back to the older choice silently.
            raise Failed(f"the request {json.dumps(pending, sort_keys=True)} failed and is not applied: "
                         "set it again, or choose another")
        if have_ns():
            step = "the layers' rules"
            in_ns("nft", "-f", "-", text=target_rules(target))
        if commit:
            step = str(RC)
            locachy_config.update(RC, rc_changes(target))
        if have_ns():
            step = "removing the transition block"
            in_ns("nft", "-f", "-", text=drop_table(TRANSITION))
            state.update(guard=False, applied=target, applied_boot=boot_id(), phase="applied")
        else:
            state.update(applied=None, applied_boot="", phase="queued")
        save_state(state)
        return state
    except Failed as error:
        state.update(phase="failed", error=str(error))
        save_state(state)
        raise
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        state.update(phase="failed", error=f"{step}: {detail(error)}")
        save_state(state)
        if not state["guard"] and have_ns():
            raise Unprotected(state["error"]) from error
        raise Failed(state["error"]) from error


def clean_routes():
    """What mihomo's auto-route leaves when it is killed; only the current
    generation, with its lifecycle lock held (no other mihomo exists)."""
    if not have_ns():
        return
    table = shared("LOCACHY_CLASH_TABLE")
    first_rule = int(shared("LOCACHY_CLASH_RULE"))
    clash_rules = range(first_rule, first_rule + 100)
    over_tor_rule = int(shared("LOCACHY_CLASH_OVER_TOR_RULE"))
    for family in ("-4", "-6"):
        for line in in_ns("ip", family, "rule", "show").stdout.splitlines():
            priority = int(line.split(":", 1)[0])
            if priority in clash_rules or priority == over_tor_rule:
                in_ns("ip", family, "rule", "del", "priority", str(priority))
        with contextlib.suppress(subprocess.CalledProcessError):
            in_ns("ip", family, "route", "flush", "table", table)
    with contextlib.suppress(subprocess.CalledProcessError):
        in_ns("ip", "link", "del", shared("LOCACHY_CLASH_DEVICE"))


def daemon(args):
    claim = args.operation == "claim"
    with locked():
        if not claim and load_state()["daemons"].get(args.layer, {}).get("token") != args.token:
            return 3
        # Reconcile the current configuration, not the one this generation started with.
        try:
            transition(configured(), commit=False)
        except Failed as error:
            # The guard is holding traffic. An Unprotected error must still abort.
            print(f"network policy: daemon {args.operation} {args.layer}: keeping block: {error}", file=sys.stderr)
        if not claim:
            if args.layer == "clash":
                clean_routes()
            else:
                (TOR_RUN / "tor.pid").unlink(missing_ok=True)
        state = load_state()
        token, error = (uuid.uuid4().hex, "") if claim else ("", args.failed)
        state["daemons"][args.layer] = {"token": token, "state": "running" if claim else "failed" if error else "stopped",
                                        "error": error}
        save_state(state)
        if claim:
            if args.layer == "clash":
                clean_routes()  # a killed predecessor's
            print(token)
    return 0


def refresh_lan():
    """Tor's set of local networks, after they changed; never adds or
    removes a table, so a stale caller cannot undo a newer policy."""
    if not have_ns() or configured()["tor"] == "off":
        return 0
    env = dict(os.environ, LOCACHY_TOR_NETNS=NS)
    subprocess.run(["bash", TOR_ENFORCE, "lan-locked"], env=env, timeout=30, check=True)
    return 0


def status(text):
    state = load_state()
    state["configured"] = configured()
    if state["applied"] is not None and state["applied_boot"] != boot_id():
        state["applied"] = None  # tables of an earlier boot
        if state["phase"] == "applied":
            state["phase"] = "queued"
    del state["applied_boot"]
    for owner in state["daemons"].values():
        owner.pop("token", None)
    if not text:
        print(json.dumps(state, sort_keys=True))
        return 0
    def name(policy):
        return "none" if policy is None else f"Tor {policy['tor']}, Clash {policy['clash']}"
    line = f"{state['phase']}: desired {name(state['desired'])}; applied {name(state['applied'])}"
    if state["guard"]:
        line += "; the network is blocked"
    if state["error"]:
        line += f"; {state['error']}"
    print(line)
    return 0


def main():
    parser = argparse.ArgumentParser(prog="locachy_network.py",
                                     description="Fail-closed network policy transitions.")
    commands = parser.add_subparsers(dest="command", required=True)
    request = commands.add_parser("set")
    request.add_argument("--tor", choices=("off",) + FRONTS)
    request.add_argument("--clash", choices=("off",) + MODES)
    commands.add_parser("reconcile")
    commands.add_parser("lan")
    query = commands.add_parser("status")
    query.add_argument("--text", action="store_true")
    lifecycle = commands.add_parser("daemon")
    lifecycle.add_argument("operation", choices=("claim", "release"))
    lifecycle.add_argument("layer", choices=("tor", "clash"))
    lifecycle.add_argument("token", nargs="?", default="")
    lifecycle.add_argument("--failed", default="")
    args = parser.parse_args()
    try:
        if args.command == "daemon":
            return daemon(args)
        with locked():
            if args.command == "status":
                return status(args.text)
            if args.command == "lan":
                return refresh_lan()
            target = configured()
            if args.command == "set":
                for layer in ("tor", "clash"):
                    if getattr(args, layer) is not None:
                        target[layer] = getattr(args, layer)
                why = refused(target)
                if why:
                    print(f"network policy: refused: {why}", file=sys.stderr)
                    return 2
            transition(target, commit=args.command == "set")
            return 0
    except Failed as error:
        print(f"network policy: failed, the network is blocked: {error}", file=sys.stderr)
        return 1
    except Unprotected as error:
        print(f"network policy: failed, and the block could not be loaded: {error}", file=sys.stderr)
        return 4
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(f"network policy: {detail(error)}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
