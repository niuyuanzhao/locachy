"""Canonical shared helpers for LOCachy's Python system tools in link/.

Installed alongside the other link/locachy_*.py modules in /usr/local/lib/locachy
(on every python3's sys.path via locachy.pth; scripts also prepend their own
directory so source-tree runs work without installation).
"""
from __future__ import annotations

from contextlib import contextmanager
import datetime
import errno
import fcntl
import importlib
import importlib.machinery
import importlib.util
import json
import os
from pathlib import Path
import pwd
import re
import stat
import subprocess
import sys
from typing import Any, Callable, Iterable, Optional, Union

sys.dont_write_bytecode = True

LIB_DIR = Path("/usr/local/lib/locachy")
BIN_DIR = Path("/usr/local/bin")
DEFAULT_NETNS = "locachy-net"
NOBODY_ID = 65534  # nobody: uid and gid of a root tool's network clients
PCI_BDF_RE = re.compile(r"^[0-9a-fA-F]{4}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}\.[0-7]$")
NETNS_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$")
BRANCH_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._/-]{0,127}$")
PACKAGE_NAME_RE = re.compile(r"^[A-Za-z0-9@_+][A-Za-z0-9@._+-]*$")


def ensure_lib_path(script_file: Optional[Union[str, os.PathLike[str]]] = None) -> None:
    """Put script_file's directory (if given) and /usr/local/lib/locachy on sys.path."""
    dirs: list[str] = []
    if script_file is not None:
        dirs.append(os.path.dirname(os.path.realpath(script_file)))
    dirs.append(str(LIB_DIR))
    sys.path[:0] = [d for d in dirs if d not in sys.path]


def load_helper(
    name: str,
    script_file: Optional[Union[str, os.PathLike[str]]] = None,
    *,
    extra_dirs: Iterable[Union[str, os.PathLike[str]]] = (),
):
    """Load a LOCachy sibling helper module (.py) or extensionless script tool.

    Plain Python modules (locachy_*.py) import through importlib once sys.path
    includes the script's directory and /usr/local/lib/locachy; extensionless
    tools (e.g. locachy-tpm, locachy-security, locachy-repos, locachy-winmaint)
    use SourceFileLoader and cache in sys.modules only if already plain modules.
    """
    if not name.startswith("locachy-") and not name.endswith(".py") and not extra_dirs:
        ensure_lib_path(script_file)
        return importlib.import_module(name)
    mod_name = Path(name).stem.replace("-", "_")
    dirs: list[Path] = []
    if script_file is not None:
        dirs.append(Path(os.fspath(script_file)).resolve().parent)
    dirs.extend(Path(os.fspath(d)) for d in extra_dirs)
    dirs.append(LIB_DIR)
    if name.startswith("locachy-") or not name.endswith(".py"):
        dirs.append(BIN_DIR)
    filenames = [name] if name.endswith(".py") else ([name] if name.startswith("locachy-") else [f"{name}.py", name])
    seen: set[Path] = set()
    for d in dirs:
        if d in seen:
            continue
        seen.add(d)
        for fname in filenames:
            cand = d / fname
            if not cand.is_file():
                continue
            if cand.suffix == ".py":
                spec = importlib.util.spec_from_file_location(mod_name, str(cand))
            else:
                loader = importlib.machinery.SourceFileLoader(mod_name, str(cand))
                spec = importlib.util.spec_from_loader(mod_name, loader)
            if spec is None or spec.loader is None:
                continue
            module = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(module)
            return module
    raise RuntimeError(f"required {name} is not installed")


def env_path(var: str, default: Union[str, os.PathLike[str]]) -> Path:
    """Return Path from non-empty environment override var, else Path(default)."""
    val = os.environ.get(var, "").strip()
    return Path(val) if val else Path(default)


def env_str(var: str, default: str) -> str:
    """Return string from environment override var, else default."""
    return os.environ.get(var, default)


def subid_ranges(path: str | os.PathLike[str]) -> list[tuple[str, int, int]]:
    """Read valid owner, start and count entries from a subordinate ID file."""
    ranges = []
    try:
        lines = Path(path).read_text(encoding="utf-8").splitlines()
    except FileNotFoundError:
        return ranges
    for line in lines:
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        fields = line.split(":")
        if len(fields) != 3 or not fields[0]:
            continue
        who, raw_start, raw_count = fields
        if not all(field.isascii() and field.isdecimal() for field in (raw_start, raw_count)):
            continue
        try:
            start, count = int(raw_start), int(raw_count)
        except ValueError:
            continue
        if count > 0:
            ranges.append((who, start, count))
    return ranges


def operator_subid_bounds(
    uid: int, kind: str, *, path: str | os.PathLike[str] | None = None,
) -> list[tuple[int, int]]:
    """Return half-open subordinate ID intervals for this account name or UID."""
    uid_text = str(uid)
    try:
        name = pwd.getpwuid(uid).pw_name
    except KeyError:
        name = uid_text
    return [(start, start + count) for who, start, count in subid_ranges(path or f"/etc/sub{kind}")
            if who in (name, uid_text)]


def machines_dir(root: Union[str, os.PathLike[str]] = "/") -> Path:
    """Active machine profiles directory (LOCACHY_MACHINES_DIR, else <root>/usr/local/share/locachy/machines)."""
    return env_path("LOCACHY_MACHINES_DIR", Path(root) / "usr/local/share/locachy/machines")


def read_rc_layered(
    key: str,
    *,
    root: Union[str, os.PathLike[str]] = "/",
    rc: Optional[Union[str, os.PathLike[str]]] = None,
    mdir: Optional[Union[str, os.PathLike[str]]] = None,
) -> str:
    """Read key from rc.conf layered over the active machine profile."""
    import locachy_config
    rc_p = Path(rc) if rc is not None else Path(root) / "etc/locachy/rc.conf"
    m_p = Path(mdir) if mdir is not None else machines_dir(root)
    return locachy_config.read_rc(rc_p, machine_dir=m_p).get(key, "")


def write_rc_key(
    key: str,
    value: Optional[str],
    *,
    root: Union[str, os.PathLike[str]] = "/",
    rc: Optional[Union[str, os.PathLike[str]]] = None,
) -> None:
    """Update or remove KEY="VALUE" in rc.conf atomically under rc.conf.lock."""
    import locachy_config
    rc_p = Path(rc) if rc is not None else Path(root) / "etc/locachy/rc.conf"
    rc_p.parent.mkdir(parents=True, exist_ok=True)
    locachy_config.update(os.path.abspath(rc_p), [(key, value)])


def installed_pkg_version(name: str, *, root: Union[str, os.PathLike[str]] = "/",
                          db_path: Optional[Union[str, os.PathLike[str]]] = None) -> str:
    """Return installed version for package name in local pacman DB, or ''."""
    import locachy_stack
    db = Path(db_path) if db_path is not None else Path(root) / "var/lib/pacman/local"
    return locachy_stack.installed_pkg_version(name, db)


def load_manifest_names(
    *,
    root: Union[str, os.PathLike[str]] = "/",
    path: Optional[Union[str, os.PathLike[str]]] = None,
) -> set[str]:
    """Return the set of package names declared in /etc/locachy/packages."""
    import locachy_config
    mf = Path(path) if path is not None else Path(root) / "etc/locachy/packages"
    if not mf.is_file():
        return set()
    return set(locachy_config.manifest_names(mf.read_text(encoding="utf-8", errors="replace")))


def update_manifest(
    *,
    add: Iterable[str] = (),
    remove: Iterable[str] = (),
    header: str = "",
    root: Union[str, os.PathLike[str]] = "/",
    path: Optional[Union[str, os.PathLike[str]]] = None,
) -> bool:
    """Edit /etc/locachy/packages through the shared locked transaction."""
    import locachy_config
    mf = Path(path) if path is not None else Path(root) / "etc/locachy/packages"
    return locachy_config.update_package_manifest(
        os.path.abspath(mf), add=add, remove=remove, header=header
    )


def in_target_netns(ns: str = DEFAULT_NETNS) -> bool:
    """True if /run/netns/<ns> exists and this process is already in it."""
    try:
        a = os.stat(f"/run/netns/{ns}")
        b = os.stat("/proc/self/ns/net")
        return (a.st_dev, a.st_ino) == (b.st_dev, b.st_ino)
    except OSError:
        return False


def netns_argv(cmd: Iterable[Any], ns: str = DEFAULT_NETNS, *, required: bool,
               disable_env: Optional[str] = None) -> list[str]:
    """The one way to run cmd in network namespace ns: cmd itself when this
    process is already in ns, else cmd under ``ip netns exec ns`` (which also
    binds /etc/netns/<ns>/resolv.conf).

    Where ns does not exist, required decides: True fails closed with
    OSError(ENOENT), so nothing runs in the host's namespace; False runs cmd as
    it is, for a system that has no such namespace (the live medium, a build
    root; on an installed system the host's namespace holds only lo).
    disable_env names a variable that, set to "1", runs cmd as it is."""
    argv = [str(c) for c in cmd]
    if disable_env and os.environ.get(disable_env) == "1":
        return argv
    ns_path = f"/run/netns/{ns}"
    if not os.path.exists(ns_path):
        if required:
            raise OSError(errno.ENOENT, f"network namespace {ns} is not active", ns_path)
        return argv
    return argv if in_target_netns(ns) else ["ip", "netns", "exec", ns, *argv]


def in_net(cmd: Iterable[Any], ns: str = DEFAULT_NETNS, *, disable_env: Optional[str] = None) -> list[str]:
    """netns_argv(required=False): a download or sync that runs where the network is."""
    return netns_argv(cmd, ns, required=False, disable_env=disable_env)


def nobody_argv(cmd: Iterable[Any]) -> list[str]:
    """cmd run as nobody (NOBODY_ID) with no groups and no new privileges: how a
    root tool runs its network client (curl). The caller decides when (under root)."""
    return ["setpriv", f"--reuid={NOBODY_ID}", f"--regid={NOBODY_ID}", "--clear-groups", "--no-new-privs", "--",
            *[str(c) for c in cmd]]


def run_cmd(cmd: Iterable[Any], *, check: bool = True, **kwargs):
    """Echo '+ cmd...' and run subprocess.run."""
    argv = [str(c) for c in cmd]
    print("+", " ".join(argv), flush=True)
    return subprocess.run(argv, check=check, **kwargs)


def run_domain_cmd(cmd: Iterable[Any], *, check: bool = True, **kwargs):
    """Run cmd, forwarding any inherited package-domain lock fds."""
    import locachy_transaction
    fds = locachy_transaction.inherited_domain_fds()
    if fds:
        kwargs["pass_fds"] = fds
    return run_cmd(cmd, check=check, **kwargs)


def run_boot_rebuild(boot_cmd: str) -> None:
    """Invoke boot_cmd under the inherited domain lock if it exists."""
    if boot_cmd and os.path.exists(boot_cmd):
        run_domain_cmd([boot_cmd])


def sync_directory(path: Union[str, os.PathLike[str]]) -> None:
    """fsync a directory descriptor."""
    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


@contextmanager
def simple_flock(path: Union[str, os.PathLike[str]], *, check_reg: bool = False):
    """Exclusive flock on a 0600 O_NOFOLLOW lock file (creating parent dir)."""
    p = Path(path)
    p.parent.mkdir(mode=0o755, parents=True, exist_ok=True)
    fd = os.open(p, os.O_RDWR | os.O_CREAT | os.O_CLOEXEC | os.O_NOFOLLOW, 0o600)
    try:
        if check_reg and not stat.S_ISREG(os.fstat(fd).st_mode):
            raise RuntimeError(f"lock is not a regular file: {p}")
        fcntl.flock(fd, fcntl.LOCK_EX)
        yield fd
    finally:
        try:
            fcntl.flock(fd, fcntl.LOCK_UN)
        finally:
            os.close(fd)


def write_sysfs_attr(path: Union[str, os.PathLike[str]], text: str, *, encoding: str = "utf-8") -> None:
    """Write text to a sysfs attribute without creating, truncating, or following symlinks."""
    data = text.encode(encoding)
    fd = os.open(path, os.O_WRONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    try:
        written = os.write(fd, data)
        if written != len(data):
            raise OSError(f"incomplete sysfs write ({written} of {len(data)} bytes)")
    finally:
        os.close(fd)


def write_all(fd: int, data: Union[bytes, bytearray, memoryview], *, err_cls: type[Exception] = OSError,
              err_msg: str = "short write") -> None:
    """Write every byte of data to fd, retrying EINTR."""
    view = memoryview(data)
    while view:
        try:
            n = os.write(fd, view)
        except InterruptedError:
            continue
        if n <= 0:
            raise err_cls(err_msg)
        view = view[n:]


def read_text_or(path: Union[str, os.PathLike[str]], default: str = "") -> str:
    """Read and strip a small UTF-8 file, returning default on OSError."""
    try:
        return Path(path).read_text(encoding="utf-8", errors="replace").strip()
    except OSError:
        return default


def detect_nvidia_pci(pci_dir: Union[str, os.PathLike[str]] = "/sys/bus/pci/devices") -> list[dict[str, str]]:
    """Scan pci_dir for NVIDIA (0x10de) display/3D controllers (class 0x03xxxx)."""
    pci = Path(pci_dir)
    if not pci.is_dir():
        return []
    gpus: list[dict[str, str]] = []
    for dev in sorted(pci.iterdir()):
        bdf = dev.name.lower()
        if not PCI_BDF_RE.fullmatch(bdf):
            continue
        try:
            vendor = (dev / "vendor").read_text(encoding="utf-8").strip().lower()
            device = (dev / "device").read_text(encoding="utf-8").strip().lower()
            cls = (dev / "class").read_text(encoding="utf-8").strip().lower()
        except OSError:
            continue
        if vendor != "0x10de" or not cls.startswith("0x03"):
            continue
        drv_link = dev / "driver"
        driver = os.path.basename(os.readlink(drv_link)) if drv_link.is_symlink() else ""
        gpus.append({"bdf": bdf, "vendor": vendor, "device": device, "class": cls, "driver": driver})
    return gpus


def valid_branch_name(name: str) -> bool:
    """True when name is one plain Git branch name safe as a fetch argument."""
    return bool(name and BRANCH_RE.fullmatch(name) and ".." not in name
                and "//" not in name and not name.endswith(("/", ".", ".lock")))


def partition_path(disk: str, number: int = 1) -> str:
    """Partition node of disk's partition number (/dev/sda1, /dev/nvme0n1p1, /dev/mmcblk0p1)."""
    return f"{disk}{'p' if re.search(r'[0-9]$', disk) else ''}{number}"


def utc_now() -> str:
    """Current UTC timestamp in ISO-8601 Z form."""
    return datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def clean_tsv(val: Any) -> str:
    """Format val as a single-line tab-free TSV field."""
    if val is None:
        return ""
    return re.sub(r"\s+", " ", str(val).replace("\t", " ").replace("\r", " ").replace("\n", " ")).strip()


def print_json(obj: Any, *, indent: Optional[int] = 2, sort_keys: bool = True) -> None:
    """Serialize obj to stdout as JSON."""
    print(json.dumps(obj, indent=indent, sort_keys=sort_keys))


def format_bytes(num: int) -> str:
    """Human-readable binary byte size (B, KiB, MiB, GiB, TiB)."""
    val = float(max(0, int(num)))
    for unit in ("B", "KiB", "MiB", "GiB", "TiB"):
        if val < 1024.0 or unit == "TiB":
            return f"{int(val)} B" if unit == "B" else f"{val:.1f} {unit}"
        val /= 1024.0
    return f"{int(num)} B"


def run_cli(prog: str, func: Callable[..., int], args: Any, *,
            exc_types: tuple[type[BaseException], ...] = (OSError, ValueError, RuntimeError, subprocess.SubprocessError)) -> int:
    """Invoke CLI command handler, formatting caught errors to stderr."""
    try:
        return func(args)
    except exc_types as exc:
        print(f"{prog}: {exc}", file=sys.stderr)
        return 1
