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

Exit status: 0 applied (or queued: no locachy-net yet); 1 failed, existing
protection kept or a block installed; 2 usage or refusal; 3 a stale daemon
generation, nothing touched; 4 failed and the block could not be loaded.
"""
import argparse
import contextlib
from dataclasses import dataclass
import errno
from functools import partial
import gettext
import hashlib
import hmac
import ipaddress
import json
import os
from pathlib import Path
import re
import select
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
RC = Path(os.environ.get("LOCACHY_NETWORK_RC", locachy_config.RC_CONF))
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
_REPORTED_SYSFS_MISMATCHES = set()
_ = gettext.gettext


def shared(name):
    """A network-layer number of locachy_rc.sh (LOCACHY_*), the one place the
    shell scripts and this helper take them from: mihomo's table, rules and
    interface, Tor's ports."""
    global _SHARED
    if _SHARED is None:
        src = next((d / "locachy_rc.sh" for d in (HERE, LIB_DIR) if (d / "locachy_rc.sh").is_file()), None)
        if src is None:
            raise RuntimeError("locachy_rc.sh is not installed")
        _SHARED = locachy_config.read_rc(src)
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
        except OSError as exc:
            if exc.errno in (errno.EAGAIN, errno.EWOULDBLOCK, errno.EINTR):
                break
            raise


class Failed(Exception):
    """The policy failed without removing active protections."""


class Unprotected(Exception):
    """Not even the block could be loaded."""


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
    curl_max_bytes: int | None = None
    allowed_status: tuple[int, ...] = (0,)
    transfer: tuple[str, ...] = ()

    def argv(self, url, max_bytes, *, drop=None):
        return https_argv(url, curl=self.curl, max_bytes=max_bytes if self.curl_max_bytes is None else self.curl_max_bytes,
                          max_time=self.max_time,
                          max_redirs=self.max_redirs, connect_timeout=self.connect_timeout,
                          netns_policy=self.netns_policy, drop=self.drop if drop is None else drop, fixture_file=self.fixture_file,
                          transfer=self.transfer or ("-o", "-"))


@dataclass(frozen=True)
class TransferResult:
    size: int
    hexdigest: str | None


class TransferError(RuntimeError):
    pass


class TransferTooLarge(TransferError):
    """A transfer exceeded its byte budget and should not be retried."""


def _https_capture(cmd, policy, limit, deadline, *, stdout=None):
    try:
        result = locachy_sys.capture_command(
            cmd, stdout=stdout, cwd=policy.cwd, max_output=limit, deadline=deadline,
            check=False, stderr_limit=policy.stderr_limit)
        if result.returncode in policy.allowed_status:
            return result.stdout
        if result.returncode == 63 and limit is not None:  # curl's CURLE_FILESIZE_EXCEEDED
            raise locachy_sys.OutputLimitExceeded(limit)
        raise TransferError(locachy_sys.command_detail(result).splitlines()[-1])
    except locachy_sys.OutputLimitExceeded as exc:
        raise TransferTooLarge(_("more than {limit} bytes").format(limit=exc.limit)) from exc


def fetch_https(url, *, policy: HttpsPolicy, text=False, attempts=1, retry_delay=0, clock=time,
                privilege_policy=None) -> bytes | str:
    """Fetch bounded metadata, returning bytes or decoded UTF-8 text.

    The policy controls namespace and timing, and can cap the whole
    retry budget with deadline. By default root fetches run as nobody; callers
    with an existing privilege/namespace wrapper can supply privilege_policy. Callers own
    authority validation and fallback policy.
    """
    limit = policy.max_bytes
    if limit is None or limit <= 0 or attempts < 1 or retry_delay < 0:
        raise ValueError(_("metadata fetch needs a positive byte limit and attempt budget"))
    try:
        if privilege_policy is not None:
            cmd = privilege_policy(policy.argv(url, limit))
        else:
            cmd = policy.argv(url, limit, drop=policy.drop or os.geteuid() == 0)
    except OSError as exc:
        raise TransferError(str(exc)) from exc
    max_time = 120 if policy.max_time is None else policy.max_time
    per_attempt = max_time + (2 if policy.max_time is not None else 0)
    for attempt in range(attempts):
        if attempt and retry_delay:
            if policy.deadline is not None and clock.monotonic() + retry_delay >= policy.deadline:
                break
            clock.sleep(retry_delay)
        now = clock.monotonic()
        deadline = now + per_attempt if policy.deadline is None else min(now + per_attempt, policy.deadline)
        try:
            data = _https_capture(cmd, policy, limit, deadline)
            return data.decode("utf-8") if text else data
        except TransferTooLarge:
            raise
        except TransferError as exc:
            error = exc
        except subprocess.TimeoutExpired:
            error = TransferError(_("no answer in {seconds:g} s").format(seconds=max_time))
        except OSError as exc:
            raise TransferError(str(exc)) from exc
        if policy.deadline is not None and clock.monotonic() >= policy.deadline:
            break
    raise error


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
        _https_capture(policy.argv(url, limit), policy, limit, deadline, stdout=write)
    except TransferTooLarge as exc:
        msg = (_("download exceeded expected size ({limit} bytes)") if limit == expected_size
               else _("download exceeded size limit ({limit} bytes)"))
        raise TransferError(msg.format(limit=limit)) from exc
    except subprocess.TimeoutExpired as exc:
        raise TransferError(_("download timed out")) from exc
    except TransferError as exc:
        raise TransferError(_("download failed ({detail})").format(detail=exc)) from exc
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
    link_type: str = ""
    master: str = ""


def is_lan_interface(entry: InterfaceAddress) -> bool:
    """Identify an active, independent physical LAN link by kernel attributes."""
    return (entry.link_type == "ether" and {"UP", "LOWER_UP", "MULTICAST"} <= entry.link_flags
            and not ({"LOOPBACK", "POINTOPOINT", "NOARP"} & entry.link_flags)
            and not entry.master and bool(entry.driver) and entry.driver != "thunderbolt-net")


def interface_addresses(*, prefix=(), family=socket.AF_UNSPEC, deadline=None,
                        sys_net=None) -> tuple[InterfaceAddress, ...]:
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
    sys_net = Path("/sys/class/net" if sys_net is None else sys_net)
    for link in links:
        if not isinstance(link, dict):
            raise ValueError(_("invalid ip link record"))
        name = link.get("ifname", "")
        if not re.fullmatch(r"[A-Za-z0-9._:+-]{1,15}", name) or name in (".", ".."):
            continue
        if prefix and not name.startswith(prefix):
            continue
        index = int(link.get("ifindex", 0))
        driver = ""
        sys_link = sys_net / name
        try:
            sys_index = int((sys_link / "ifindex").read_text(encoding="ascii"))
            if index > 0 and sys_index == index:
                driver = os.path.basename(os.readlink(sys_link / "device/driver"))
            elif name not in _REPORTED_SYSFS_MISMATCHES:
                _REPORTED_SYSFS_MISMATCHES.add(name)
                print(_("{name}: ignoring device facts: sysfs ifindex {sys_index} does not match network ifindex {index}")
                      .format(name=name, sys_index=sys_index, index=index), file=sys.stderr)
        except FileNotFoundError:
            pass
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
            result.append(InterfaceAddress(name, index, addr, af, info.get("scope", ""), driver, link_flags, flags,
                                           link.get("link_type", ""), link.get("master", "")))
    return tuple(result)


def select_interface_addresses(*, family=socket.AF_UNSPEC, prefix=(), scopes=None, require_up=False,
                               predicate=None, sys_net=None) -> tuple[InterfaceAddress, ...]:
    """Discover usable addresses in kernel order, with no fallback or wildcard.

    Callers choose their interfaces and whether link-local addresses are useful
    via predicate. Unspecified addresses and incomplete/failed DAD never match.
    sys_net may name the network namespace's privately mounted sysfs net class.
    """
    return tuple(entry for entry in interface_addresses(prefix=prefix, family=family, sys_net=sys_net)
                 if not entry.address.is_unspecified and not entry.flags & {"tentative", "dadfailed"}
                 and (scopes is None or entry.scope in scopes) and (not require_up or "UP" in entry.link_flags)
                 and (predicate is None or predicate(entry)))


NM = "org.freedesktop.NetworkManager"
NM_PATH = "/org/freedesktop/NetworkManager"
NM_CONNECTING, NM_CONNECTED = 40, 50  # NMState: from 50 on there is a connection, 60 and 70 say how far it reaches
NM_PORTAL, NM_FULL = 2, 4  # NMConnectivityState


def bus_call(dest, path, method, *args):
    """What a method on the system bus answers, as gdbus prints it; "" when nobody does."""
    return subprocess.run(["gdbus", "call", "--system", "--dest", dest, "--object-path", path, "--method", method, *args],
                          stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                          text=True, check=False).stdout


def nm_state():
    """NetworkManager now: owner (its name on the system bus, new with every start),
    State, Connectivity and Startup (its first connections are still being made).
    {} without one."""
    try:
        owner = re.search(r":[0-9.]+", bus_call("org.freedesktop.DBus", "/org/freedesktop/DBus",
                                                "org.freedesktop.DBus.GetNameOwner", NM))
        said = bus_call(owner[0], NM_PATH, "org.freedesktop.DBus.Properties.GetAll", NM) if owner else ""
    except OSError:
        return {}
    found = dict(re.findall(r"'(State|Connectivity|Startup)': <(?:uint32 )?(\w+)>", said))
    return {"owner": owner[0], "State": int(found["State"]), "Connectivity": int(found["Connectivity"]),
            "Startup": found["Startup"] == "true"} if len(found) == 3 else {}


def wait_restored(before, state_file, since):
    """After an install: wait until process 1 has restarted the services whose files that replaced
    (it says so in state_file; what is there from the time since on counts), and then until the
    network is again what it was (before: nm_state()). "" then, or why it is not waited for.
    Both are waited for by their events (the file's replacement, NetworkManager's signals), for as
    long as they take: what ends it early is a state that no longer leads there, never a time."""
    if not before:
        return ""  # nothing here to wait for
    if before["State"] < NM_CONNECTED:
        return "there was no network before either"
    run = Path(state_file).parent
    restarted = lambda: set(locachy_config.read_kv_file(state_file).get("restarted", "").split(","))
    look = partial(locachy_sys.file_identity, state_file, with_meta=True)
    watch = locachy_sys.inotify_open([run, run / "jobs"], 0x180)  # IN_CREATE | IN_MOVED_TO
    if watch is None:
        return f"{run} cannot be watched"
    with locachy_sys.owned_fd(watch), subprocess.Popen(
            ["gdbus", "monitor", "--system", "--dest", NM, "--object-path", NM_PATH],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL) as monitor:
        try:
            # Asked once more: this look comes after everything the install replaced, whoever asked before.
            seen, scanned = look(), False
            names = restarted() if seen and seen[2] >= since * 1e9 else set()
            if locachy_sys.seqpacket_request(run / "power.sock", b"update-scan") != b"ok":
                return "process 1 did not look at what was installed"
            while not (run / "jobs/drain").exists():
                if not scanned and look() != seen:
                    scanned, names = True, names | restarted()
                now = nm_state() if scanned else {}
                if now and not ("network" in names and now["owner"] == before["owner"]):  # else the old one is still there
                    if now["State"] >= before["State"]:
                        return ""
                    if now["State"] < NM_CONNECTING and not now["Startup"]:
                        return "the network did not come back"
                    reach = now["Connectivity"]
                    if now["State"] >= NM_CONNECTED and (not now["Startup"] or before["Startup"]):
                        # Nothing more comes up (a cable without DHCP says for good that something does), and before its check it does not know how far it reaches:
                        # this answers when that is done. State follows a full one; none is a manager that has gone.
                        said = re.search(r"uint32 (\d+)", bus_call(now["owner"], NM_PATH, NM + ".CheckConnectivity"))
                        reach = int(said[1]) if said else NM_FULL
                        if reach not in (NM_PORTAL, NM_FULL):
                            return "the network is back, but not the internet"
                    if reach == NM_PORTAL:
                        return "the network asks for a login first"
                elif scanned and not now and not locachy_config.read_rc(RC).get("service_network"):
                    return "the network service is off"
                ready = select.select([watch, monitor.stdout], [], [])[0]
                if watch in ready:
                    drain_fd(watch)
                if monitor.stdout in ready and not os.read(monitor.stdout.fileno(), 65536):
                    return "NetworkManager cannot be watched"
            return "the computer is being shut down"
        except OSError as e:
            return str(e)
        finally:
            monitor.terminate()


def configured(*, missing_ok=True):
    """The policy rc.conf has, as the daemons read it (tor-client, clash-client,
    locachy_rc.sh): a layer is on when its service line has a command."""
    values = locachy_config.read_rc(RC, missing_ok=missing_ok)
    tor = (values.get("tor_front") if values.get("tor_front") in FRONTS else "none") if values.get("service_tor") else "off"
    clash = ("proxy" if values.get("clash_mode") == "proxy" else "tun") if values.get("service_clash") else "off"
    return {"tor": tor, "clash": clash}


def refused(target):
    """Why the target is refused; None when it is allowed."""
    if target["tor"] == "none":
        return "Tor needs a way out: mihomo or bridges"
    if target["tor"] == "mihomo" and target["clash"] == "off":
        return "Clash is Tor's front: put Tor through bridges or off first, or both off together"
    # A layer that is on needs its program (settings.c: clash/tor/lyrebird). Off needs nothing.
    for needed, var, default, msg in (
        (target["clash"] != "off", "LOCACHY_MIHOMO", "/usr/bin/mihomo",
         "Clash is on, but mihomo is not installed: install it in settings first"),
        (target["tor"] != "off", "LOCACHY_TOR", "/usr/bin/tor",
         "Tor is on, but tor is not installed: install it in settings first"),
        (target["tor"] == "bridges", "LOCACHY_LYREBIRD", "/usr/bin/lyrebird",
         "the bridges need lyrebird, which is not installed: install it in settings first"),
    ):
        if needed and not os.access(os.environ.get(var, default), os.X_OK):
            return msg
    return None


# Declaring a table first makes the delete valid whether or not it is there, inside the same batch.
_DROP_TRANSITION = f"table inet {TRANSITION}\ndelete table inet {TRANSITION}\n"
_DROP_TOR = "table inet locachy-tor\ndelete table inet locachy-tor\n"
_DROP_CLASH = "table inet locachy-clash\ndelete table inet locachy-clash\n"

GUARD = _DROP_TRANSITION + f"""table inet {TRANSITION} {{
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


def nft(*args, input=None):
    """Read or change the policy tables only in their owning namespace."""
    return subprocess.run(locachy_sys.netns_argv(("nft", *args), NS, required=True),
                          input=input, text=True, capture_output=True, timeout=30, check=True).stdout


def reconcile_target(state, save):
    """Do not mistake missing rc.conf for an explicit request to go direct."""
    try:
        return configured(missing_ok=False)
    except FileNotFoundError:
        off = dict(tor="off", clash="off")
    previous = state["applied"] is not None or state["guard"] or state["desired"] not in (None, off)
    ns_exists = Path("/run/netns", NS).exists()
    tables, detail = set(), ""
    if ns_exists:
        try:
            tables = {item["table"]["name"] for item in json.loads(nft("-j", "list", "tables"))["nftables"]
                      if "table" in item and item["table"]["family"] == "inet"}
        except (OSError, ValueError, TypeError, KeyError, subprocess.SubprocessError) as exc:
            detail = _("; cannot confirm firewall state: {error}").format(error=locachy_sys.command_detail(exc))
    protected = tables & {"locachy-tor", "locachy-clash", TRANSITION}
    if not (previous or protected or detail):
        return off
    error = _("{path} is missing; restore it before reconciling the network policy").format(path=RC) + detail
    state.update(phase="failed", error=error)
    if ns_exists and not protected:
        # After reboot, the persisted state can be all that remains of the policy.
        try:
            nft("-f", "-", input=GUARD)
        except (OSError, ValueError, subprocess.SubprocessError) as exc:
            state.update(guard=False, error=f"{error}; {locachy_sys.command_detail(exc)}")
            save()
            raise Unprotected(state["error"]) from exc
    state["guard"] = ns_exists and (TRANSITION in tables or not protected)
    save()
    raise Failed(error)


def transition(target, commit, *, state, save):
    """Enforce target (and commit it to rc.conf). Holds policy.lock."""
    run = partial(subprocess.run, text=True, capture_output=True, timeout=30, check=True)
    # The phase as the last transition left it, before this one's.
    if commit or state["desired"] is None or state["phase"] != "failed":
        state["desired"] = target
    state.update(generation=uuid.uuid4().hex, phase="applying", error="")
    pending = state["desired"]
    save()
    step = "the transition block"
    try:
        if Path("/run/netns", NS).exists():
            nft("-f", "-", input=GUARD)
            state["guard"] = True
        if pending != target:
            # A failed set that never reached rc.conf: keep blocking rather
            # than fall back to the older choice silently.
            raise Failed(f"the request {json.dumps(pending, sort_keys=True)} failed and is not applied: "
                         "set it again, or choose another")
        if Path("/run/netns", NS).exists():
            step = "the layers' rules"
            if target["tor"] != "off":
                rules = run(["bash", TOR_ENFORCE, "rules", target["tor"]],
                            env=dict(os.environ, LOCACHY_TOR_NETNS=NS)).stdout + _DROP_CLASH
            elif target["clash"] == "tun":
                rules = _DROP_TOR + run(["bash", CLASH_CLIENT, "--rules"]).stdout
            else:
                rules = _DROP_TOR + _DROP_CLASH
            nft("-f", "-", input=rules)
        if commit:
            step = str(RC)
            changes = ({"service_tor": None} if target["tor"] == "off"
                       else {"service_tor": TOR_SERVICE, "tor_front": target["tor"]})
            changes.update({"service_clash": None} if target["clash"] == "off"
                           else {"service_clash": CLASH_SERVICE, "clash_mode": target["clash"]})
            locachy_config.update(RC, changes)
        if Path("/run/netns", NS).exists():
            step = "removing the transition block"
            nft("-f", "-", input=_DROP_TRANSITION)
            state.update(guard=False, applied=target,
                         applied_boot=locachy_sys.read_text_or("/proc/sys/kernel/random/boot_id"), phase="applied")
        else:
            state.update(applied=None, applied_boot="", phase="queued")
        save()
        return state
    except Failed as error:
        state.update(phase="failed", error=str(error))
        save()
        raise
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        err = (getattr(error, "stderr", "") or str(error)).strip().replace("\n", " ")[:400]
        state.update(phase="failed", error=f"{step}: {err}")
        save()
        if not state["guard"] and Path("/run/netns", NS).exists():
            raise Unprotected(state["error"]) from error
        raise Failed(state["error"]) from error


def daemon(args, state, save):
    """Record a daemon generation while the caller holds policy.lock."""
    claim = args.operation == "claim"
    if not claim and state["daemons"].get(args.layer, {}).get("token") != args.token:
        return 3
    # Reconcile the current configuration, not the one this generation started with.
    target = None
    try:
        target = reconcile_target(state, save)
        transition(target, commit=False, state=state, save=save)
    except Failed as error:
        if target is None and claim:
            raise
        # An Unprotected error still aborts; only a validated release can clean up without a target.
        print(f"network policy: daemon {args.operation} {args.layer}: keeping block: {error}", file=sys.stderr)
    if claim:
        token = uuid.uuid4().hex
        state["daemons"][args.layer] = {"token": token, "state": "running", "error": ""}
        save()
    # Clear stale routes of this generation (or a killed predecessor on claim).
    # The lifecycle lock ensures no other daemon is using these rules.
    if args.layer == "clash" and Path("/run/netns", NS).exists():
        table = shared("LOCACHY_CLASH_TABLE")
        first_rule = int(shared("LOCACHY_CLASH_RULE"))
        clash_rules = range(first_rule, first_rule + 100)
        over_tor_rule = int(shared("LOCACHY_CLASH_OVER_TOR_RULE"))
        ip = locachy_sys.netns_argv(("ip",), NS, required=True)
        run = partial(subprocess.run, text=True, capture_output=True, timeout=30, check=True)
        for family in ("-4", "-6"):
            for line in run([*ip, family, "rule", "show"]).stdout.splitlines():
                priority = int(line.split(":", 1)[0])
                if priority in clash_rules or priority == over_tor_rule:
                    run([*ip, family, "rule", "del", "priority", str(priority)])
            with contextlib.suppress(subprocess.CalledProcessError):
                run([*ip, family, "route", "flush", "table", table])
        with contextlib.suppress(subprocess.CalledProcessError):
            run([*ip, "link", "del", shared("LOCACHY_CLASH_DEVICE")])
    elif args.layer == "tor" and not claim:
        (TOR_RUN / "tor.pid").unlink(missing_ok=True)
    if claim:
        print(token)
    else:
        state["daemons"][args.layer] = {"token": "", "state": "failed" if args.failed else "stopped",
                                        "error": args.failed}
        save()
    return 0


def status(text, state):
    state["configured"] = configured()
    if state["applied"] is not None and state["applied_boot"] != locachy_sys.read_text_or("/proc/sys/kernel/random/boot_id"):
        state["applied"] = None  # tables of an earlier boot
        if state["phase"] == "applied":
            state["phase"] = "queued"
    del state["applied_boot"]
    for owner in state["daemons"].values():
        owner.pop("token", None)
    if not text:
        print(json.dumps(state, sort_keys=True))
        return 0
    desired = "none" if state["desired"] is None else f"Tor {state['desired']['tor']}, Clash {state['desired']['clash']}"
    applied = "none" if state["applied"] is None else f"Tor {state['applied']['tor']}, Clash {state['applied']['clash']}"
    parts = [f"{state['phase']}: desired {desired}; applied {applied}"]
    if state["guard"]:
        parts.append("the network is blocked")
    if state["error"]:
        parts.append(state["error"])
    print("; ".join(parts))
    return 0


def main():
    parser = argparse.ArgumentParser(prog="locachy_network.py", description="Fail-closed network policy transitions.")
    locachy_sys.add_subcommands(parser.add_subparsers(dest="command", required=True), {
        "set": {"args": (("--tor", {"choices": ("off",) + FRONTS}), ("--clash", {"choices": ("off",) + MODES}))},
        "reconcile": {},
        "lan": {},
        "status": {"args": (("--text", {"action": "store_true"}),)},
        "daemon": {"args": (("operation", {"choices": ("claim", "release")}), ("layer", {"choices": ("tor", "clash")}),
                            ("token", {"nargs": "?", "default": ""}), ("--failed", {"default": ""}))},
    })
    args = parser.parse_args()
    try:
        with locachy_config.file_lock(STATE / "policy.lock"):
            if args.command == "lan":
                # Refresh Tor's local networks without adding/removing tables.
                if Path("/run/netns", NS).exists() and configured()["tor"] != "off":
                    subprocess.run(["bash", TOR_ENFORCE, "lan-locked"],
                                   env=dict(os.environ, LOCACHY_TOR_NETNS=NS), timeout=30, check=True)
                return 0
            if args.command == "set":
                target = configured()
                for layer in ("tor", "clash"):
                    if getattr(args, layer) is not None:
                        target[layer] = getattr(args, layer)
                if why := refused(target):
                    print(f"network policy: refused: {why}", file=sys.stderr)
                    return 2
            state_path = STATE / "status.json"
            try:
                state = locachy_config.read_json(state_path, {})
            except ValueError:
                state = {}
            state = {"desired": None, "applied": None, "applied_boot": "", "phase": "unknown",
                     "error": "", "generation": "", "guard": False, "daemons": {}, **state}
            if args.command == "status":
                return status(args.text, state)
            save = partial(locachy_config.write_json_atomic, state_path, state, indent=None)
            if args.command == "daemon":
                return daemon(args, state, save)
            commit = args.command == "set"
            transition(target if commit else reconcile_target(state, save), commit=commit, state=state, save=save)
            return 0
    except Failed as error:
        print(f"network policy: failed: {error}", file=sys.stderr)
        return 1
    except Unprotected as error:
        print(f"network policy: failed, and the block could not be loaded: {error}", file=sys.stderr)
        return 4
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        err = (getattr(error, "stderr", "") or str(error)).strip().replace("\n", " ")[:400]
        print(f"network policy: {err}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
