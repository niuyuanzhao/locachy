"""Canonical shared helpers for LOCachy's Python system tools in link/.

Installed alongside the other link/locachy_*.py modules in /usr/local/lib/locachy
(on every python3's sys.path via locachy.pth; scripts also prepend their own
directory so source-tree runs work without installation).
"""
from __future__ import annotations

from dataclasses import dataclass
import datetime
import contextlib
import errno
import gettext
import fcntl
from functools import partial
import hashlib
import importlib.machinery
import importlib.util
import json
import os
from pathlib import Path
import pwd
import re
import select
import selectors
import shutil
import signal
import socket
import struct
import stat
import subprocess
import sys
import time
from typing import Any, Callable, Iterable, Optional, Sequence, Union
from urllib.parse import urlsplit

sys.dont_write_bytecode = True
_ = gettext.gettext

LIB_DIR = Path("/usr/local/lib/locachy")
BIN_DIR = Path("/usr/local/bin")
DEFAULT_NETNS = "locachy-net"
NOBODY_ID = 65534  # nobody: uid and gid of a root tool's network clients
PCI_BDF_RE = re.compile(r"^[0-9a-fA-F]{4}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}\.[0-7]$")
NETNS_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$")
BRANCH_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._/-]{0,127}$")
PACKAGE_NAME_RE = re.compile(r"^[A-Za-z0-9@_+][A-Za-z0-9@._+-]*$")
KERNEL_NAME_RE = re.compile(r"linux(?:-[a-z0-9][a-z0-9+._-]*)?(?<!-headers)")
BOARD_KERNEL = "linux-board"  # the one package name of a board's own kernel (locachy_board.py)
BOARD_LAYER = "/var/cache/locachy-pkgs/board"  # its repository, which alone may have that name


def load_helper(name, script_file=None, *, module_name=None, extra_dirs=()):
    """Load from explicit trusted directories before installed locations, even under -I."""
    if Path(name).name != name:
        raise ValueError(f"invalid helper name: {name}")
    dirs = ([Path(script_file).resolve().parent] if script_file is not None else []) + list(map(Path, extra_dirs))
    dirs.append(Path(LIB_DIR))
    if not name.endswith(".py"):
        dirs.append(Path(BIN_DIR))
    filenames = [name] if name.endswith(".py") else [f"{name}.py", name]
    for directory in dirs:
        for filename in filenames:
            path = (directory / filename).resolve()
            if not path.is_file():
                continue
            stem = module_name or Path(name).stem.replace("-", "_")
            # Distinct origins can coexist. A stable name lets dataclasses and
            # other code that looks itself up work during and after execution.
            key = f"{stem}_{hashlib.sha256(os.fsencode(path)).hexdigest()}"
            for known in (sys.modules.get(key), sys.modules.get(stem)):  # the one given before stays the one
                if getattr(known, "__file__", None) and Path(known.__file__).resolve() == path:
                    return known
            loader = importlib.machinery.SourceFileLoader(key, str(path))
            spec = importlib.util.spec_from_loader(key, loader)
            module = sys.modules[key] = importlib.util.module_from_spec(spec)
            try:
                loader.exec_module(module)
            except BaseException:
                sys.modules.pop(key, None)
                raise
            return module
    raise RuntimeError(f"required {name} is not installed")


def env_path(var: str, default: Union[str, os.PathLike[str]], *, must_be_abs=False,
             err_cls=ValueError, strip=True) -> Path:
    """Resolve an environment path; strict callers reject explicit empty or relative overrides."""
    val = os.environ.get(var, os.fspath(default) if must_be_abs else "")
    if strip:
        val = val.strip()
    if must_be_abs and not os.path.isabs(val):
        raise err_cls(_("{name} must be an absolute path: {value!r}").format(name=var, value=val))
    return Path(val) if val else Path(default)


PRIMARY_UID = 1000


def primary_user(uid=PRIMARY_UID):
    """Passwd entry of the primary account, or of an explicitly selected UID."""
    return pwd.getpwuid(uid)


def user_environment(user, *, xdg=False):
    """Clean process environment for a named account, without inherited configuration."""
    env = dict(PATH="/usr/local/sbin:/usr/local/bin:/usr/bin", LANG="C.UTF-8",
               HOME=user.pw_dir, USER=user.pw_name, LOGNAME=user.pw_name)
    if xdg:
        env.update(XDG_CONFIG_HOME=f"{user.pw_dir}/.config", XDG_CACHE_HOME=f"{user.pw_dir}/.cache")
    return env


def user_dirs_restore(user):
    """Give the user those of their standard directories that root made by mistake (the cloud service did
    until 2026-12-26): no program of theirs could keep anything there, compiled shaders and settings
    included. The directories alone, not what is in them. The names given back."""
    given = []
    try:
        with owned_fd(open_checked_dir(user.pw_dir, owner=user.pw_uid, forbidden_mode=0)) as home:
            for name in (".cache", ".config"):
                with contextlib.suppress(FileNotFoundError, NotADirectoryError, PermissionError), \
                        owned_fd(open_checked_dir(name, owner=0, dir_fd=home, forbidden_mode=0)) as fd:
                    os.fchown(fd, user.pw_uid, user.pw_gid)
                    given.append(name)
    except (FileNotFoundError, PermissionError):
        pass
    return given


def setpriv_argv(uid, gid, *, groups=(), nnp=False, env=None):
    """A privilege-drop prefix; env supplies an entire, non-secret environment."""
    groups = ",".join(map(str, groups))
    return [*(["env", "-i", *(f"{k}={v}" for k, v in env.items())] if env is not None else []),
            "setpriv", f"--reuid={uid}", f"--regid={gid}",
            f"--groups={groups}" if groups else "--clear-groups", *(["--no-new-privs"] if nnp else []), "--"]


def subid_ranges(path: str | os.PathLike[str]) -> list[tuple[str, int, int]]:
    """Read valid owner, start and count entries from a subordinate ID file."""
    try:
        lines = Path(path).read_text(encoding="utf-8").splitlines()
    except FileNotFoundError:
        return []
    ranges = []
    for raw in lines:
        if match := re.fullmatch(r"([^#:][^:]*):([0-9]+):([0-9]+)", raw.strip()):
            who, low, length = match.groups()
            try:
                start, count = int(low), int(length)
            except ValueError:  # An overlong integer is not a valid entry either.
                continue
            if count:
                ranges.append((who, start, count))
    return ranges


def operator_subid_bounds(uid: int, kind: str, *, path: str | os.PathLike[str] | None = None) -> list[tuple[int, int]]:
    """Return half-open subordinate ID intervals for this account name or UID."""
    owners = {str(uid)}
    with contextlib.suppress(KeyError):
        owners.add(pwd.getpwuid(uid).pw_name)
    return [(start, start + count) for who, start, count in subid_ranges(path or f"/etc/sub{kind}") if who in owners]


def machines_dir(root: Union[str, os.PathLike[str]] = "/") -> Path:
    """Active machine profiles directory (LOCACHY_MACHINES_DIR, else <root>/usr/local/share/locachy/machines)."""
    return env_path("LOCACHY_MACHINES_DIR", Path(root) / "usr/local/share/locachy/machines")


def read_rc_layered(key: str | None = None, *, root: Union[str, os.PathLike[str]] = "/",
                    rc: Optional[Union[str, os.PathLike[str]]] = None,
                    mdir: Optional[Union[str, os.PathLike[str]]] = None) -> str | dict[str, str]:
    """Read a key (empty if absent), or the whole layered rc.conf when key is None."""
    import locachy_config
    values = locachy_config.read_rc(
        Path(rc) if rc is not None else Path(root) / "etc/locachy/rc.conf",
        machine_dir=Path(mdir) if mdir is not None else machines_dir(root),
    )
    return values if key is None else values.get(key, "")


def write_rc_key(key: str, value: Optional[str], *, root: Union[str, os.PathLike[str]] = "/",
                 rc: Optional[Union[str, os.PathLike[str]]] = None) -> None:
    """Update or remove KEY="VALUE" in rc.conf atomically under rc.conf.lock."""
    import locachy_config
    locachy_config.update(os.path.abspath(rc if rc is not None else Path(root) / "etc/locachy/rc.conf"), [(key, value)])


def host_resources():
    """Host memory in bytes and online CPU count."""
    return max(0, os.sysconf("SC_PHYS_PAGES") * os.sysconf("SC_PAGESIZE")), max(1, os.sysconf("SC_NPROCESSORS_ONLN"))


def host_hash(short=False):
    """Canonical SHA-256 of `pacman -Q`, in full or as a 16-character prefix."""
    digest = hashlib.sha256(subprocess.check_output(["pacman", "-Q"])).hexdigest()
    return digest[:16] if short else digest


def installed_pkg_version(name: str, *, root: Union[str, os.PathLike[str]] = "/") -> str:
    """Return installed version for package name in local pacman DB, or ''."""
    import locachy_stack
    return locachy_stack.local_db_records(Path(root) / "var/lib/pacman/local", name=name).get(name, {}).get("version", "")


def update_manifest(*, add: Iterable[str] = (), remove: Iterable[str] = (), header: str = "",
                    root: Union[str, os.PathLike[str]] = "/") -> bool:
    """Edit /etc/locachy/packages through the shared locked transaction."""
    import locachy_config
    return locachy_config.update_package_manifest(os.path.abspath(Path(root) / "etc/locachy/packages"),
                                                  add=add, remove=remove, header=header)


def valid_mirror_url(url: str, *, schemes=("https",)) -> str:
    """Validate a mirror URL without rewriting pacman's variables."""
    if not isinstance(url, str) or not url.startswith(tuple(f"{scheme}://" for scheme in schemes)):
        raise ValueError(_("mirror URL must use an allowed scheme: {schemes}").format(schemes=", ".join(schemes)))
    if any(ch.isspace() or ord(ch) <= 0x20 or ord(ch) == 0x7f or ch in "#?\"'\\=" for ch in url):
        raise ValueError(_("mirror URL contains whitespace, a control character or a forbidden delimiter"))
    try:
        parsed = urlsplit(url)
        parsed.port  # Reject malformed ports and unbracketed IPv6 hosts.
    except ValueError as exc:
        raise ValueError(_("invalid mirror URL authority: {error}").format(error=exc)) from exc
    if not parsed.hostname or not re.fullmatch(r"[A-Za-z0-9._:@\[\]-]+", parsed.netloc):
        raise ValueError(_("mirror URL requires a host and an ASCII authority"))
    return url


def filter_pacman_mirrorlist(text: str, *, schemes=("https",)) -> list[str]:
    """Return unique validated Server URLs, in input order."""
    urls = {}
    for line in text.split("\n"):
        match = re.fullmatch(r"[ \t]*Server[ \t]*=[ \t]*(.+?)[ \t]*\r?", line)
        if match:
            try:
                urls[valid_mirror_url(match[1], schemes=schemes)] = None
            except ValueError:
                continue
    return list(urls)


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
    return [*setpriv_argv(NOBODY_ID, NOBODY_ID, nnp=True), *map(str, cmd)]


def run_cmd(cmd: Iterable[Any], *, check: bool = True, **kwargs):
    """Echo '+ cmd...' and run subprocess.run."""
    argv = [str(c) for c in cmd]
    print("+", " ".join(argv), flush=True)
    return subprocess.run(argv, check=check, **kwargs)


class OutputLimitExceeded(subprocess.SubprocessError):
    def __init__(self, limit):
        self.limit = limit
        super().__init__(_("command output exceeded {limit} bytes").format(limit=limit))


def capture_command(argv, *, input_data=None, stdout=None, stderr_limit=8192, max_output=None,
                    deadline=None, timeout=None, merge=False, env=None, cwd=None, pass_fds=(), check=True, text=False):
    """Run quietly with bounded stderr and optional stdout byte limit.

    None/PIPE captures stdout; a descriptor/file redirects it (with the limit
    still enforced), and a callback consumes bytes. DEVNULL discards. `text`
    decodes captured streams as UTF-8. `deadline` is absolute monotonic time;
    `timeout` is relative seconds.
    """
    argv = [str(arg) for arg in argv]
    if timeout is not None:
        if deadline is not None:
            raise ValueError(_("specify only one command timeout"))
        deadline = time.monotonic() + timeout
    if stderr_limit < 0 or (max_output is not None and max_output < 0):
        raise ValueError(_("negative command output limit"))
    if isinstance(input_data, str):
        input_data = input_data.encode("utf-8")
    pending = memoryview(b"" if input_data is None else input_data)
    out, err, total = bytearray(), bytearray(), 0
    capture = stdout in (None, subprocess.PIPE)

    def remaining():
        if deadline is None:
            return None
        wait = deadline - time.monotonic()
        if wait <= 0:
            raise subprocess.TimeoutExpired(argv, 0)
        return wait

    remaining()
    with selectors.DefaultSelector() as sel, subprocess.Popen(
        argv, stdin=subprocess.PIPE if pending else subprocess.DEVNULL,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT if merge else subprocess.PIPE,
        env=env, cwd=cwd, pass_fds=pass_fds, start_new_session=True,
    ) as proc:
        try:
            for stream, event in ((proc.stdout, selectors.EVENT_READ), (proc.stderr, selectors.EVENT_READ),
                                  (proc.stdin, selectors.EVENT_WRITE)):
                if stream is not None:
                    os.set_blocking(stream.fileno(), False)
                    sel.register(stream, event)
            while sel.get_map():
                for key, event in sel.select(remaining()):
                    stream = key.fileobj
                    if event == selectors.EVENT_WRITE:
                        try:
                            pending = pending[os.write(key.fd, pending[:65536]):]
                        except BlockingIOError:
                            continue
                        except BrokenPipeError:
                            pass  # The command stopped reading input.
                        else:
                            if pending:
                                continue
                    else:
                        try:
                            chunk = os.read(key.fd, 65536)
                        except BlockingIOError:
                            continue
                        if chunk:
                            if stream is proc.stderr:
                                err.extend(chunk[:stderr_limit - len(err)])
                            else:
                                total += len(chunk)
                                if max_output is not None and total > max_output:
                                    raise OutputLimitExceeded(max_output)
                                if capture:
                                    out.extend(chunk)
                                elif callable(stdout):
                                    stdout(chunk)
                                elif stdout != subprocess.DEVNULL:
                                    if isinstance(stdout, int):
                                        write_all(stdout, chunk)
                                    elif stdout.write(chunk) != len(chunk):
                                        raise OSError(_("short command output write"))
                            continue
                    sel.unregister(stream)
                    stream.close()
            status = proc.wait(timeout=remaining())
        except BaseException:
            # A wrapper's child can keep the pipes open after the wrapper exits.
            with contextlib.suppress(ProcessLookupError):
                os.killpg(proc.pid, signal.SIGKILL)
            raise

    decode = partial(bytearray.decode, encoding="utf-8", errors="replace") if text else bytes
    result = subprocess.CompletedProcess(argv, status, decode(out) if capture else None, None if merge else decode(err))
    if check:
        result.check_returncode()
    return result


def command_detail(result) -> str:
    """A diagnostic from a completed command or exception; never prints."""
    if isinstance(result, BaseException) and not isinstance(result, subprocess.CalledProcessError):
        return str(result)
    for value in (result.stderr, result.stdout):
        if isinstance(value, bytes):
            value = value.decode("utf-8", errors="replace")
        if value and value.strip():
            return value.strip()
    return _("exit {status}").format(status=result.returncode)


def run_english(cmd, **kwargs):
    """subprocess.run of a query whose output is read: captured as text, untranslated, with no input."""
    return subprocess.run(cmd, stdin=subprocess.DEVNULL, capture_output=True, text=True,
                          env=dict(os.environ, LC_ALL="C"), **kwargs)


def capture_tool(cmd, *, input_data=None, text=False, check=True, timeout=300, err_cls=RuntimeError, env=None):
    """Run a system tool under LC_ALL=C, reporting the command on failure."""
    argv = [str(arg) for arg in cmd]
    try:
        return capture_command(argv, input_data=input_data, env={**os.environ, **(env or {}), "LC_ALL": "C"},
                               text=text, timeout=timeout, check=check)
    except FileNotFoundError as exc:
        raise err_cls(_("required tool not found: {tool}").format(tool=argv[0])) from exc
    except subprocess.TimeoutExpired as exc:
        raise err_cls(_("command timed out ({timeout}s): {cmd}").format(timeout=timeout, cmd=" ".join(argv))) from exc
    except subprocess.CalledProcessError as exc:
        raise err_cls(f"{' '.join(argv)}: {command_detail(exc)}") from exc


def run_domain_cmd(cmd: Iterable[Any], *, check: bool = True, **kwargs):
    """Run cmd, forwarding any inherited package-domain lock fds."""
    import locachy_transaction
    fds = locachy_transaction.inherited_domain_fds()
    if fds:
        kwargs["pass_fds"] = fds
    return run_cmd(cmd, check=check, **kwargs)


def inotify_open(paths, mask):
    """Return a nonblocking Linux watch descriptor, or None if unavailable."""
    import ctypes
    try:
        libc = ctypes.CDLL(None, use_errno=True)
        add = libc.inotify_add_watch
        fd = libc.inotify_init1(os.O_CLOEXEC | os.O_NONBLOCK)
    except (OSError, AttributeError):
        return None
    if fd < 0:
        return None
    try:
        if all(add(fd, os.fsencode(path), mask) >= 0 for path in paths):
            return fd
    except BaseException:
        os.close(fd)
        raise
    os.close(fd)
    return None


@contextlib.contextmanager
def owned_fd(fd):
    """Own a raw descriptor for the lifetime of the context."""
    try:
        yield fd
    finally:
        os.close(fd)


@contextlib.contextmanager
def SignalWakeup(handlers):
    """Install handlers and yield the nonblocking signal pipe's read fd."""
    reader, writer = os.pipe2(os.O_NONBLOCK | os.O_CLOEXEC)
    with owned_fd(reader), owned_fd(writer), contextlib.ExitStack() as restore:
        previous = signal.set_wakeup_fd(writer, warn_on_full_buffer=False)
        restore.callback(signal.set_wakeup_fd, previous)
        for sig, handler in handlers.items():
            restore.callback(signal.signal, sig, signal.signal(sig, handler))
        yield reader


def file_identity(path, *, with_meta=False):
    """Device and inode, optionally with mtime and size; None if missing."""
    try:
        info = os.stat(path)
    except FileNotFoundError:
        return None
    return (info.st_dev, info.st_ino, info.st_mtime_ns, info.st_size) if with_meta else (info.st_dev, info.st_ino)


def unix_peer(sock):
    """Linux UNIX peer credentials (PID, UID, GID)."""
    return struct.unpack("3i", sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize("3i")))


def seqpacket_request(path, payload, *, timeout=5.0, limit=65536):
    """Exchange a single UNIX seqpacket; never accept a truncated reply."""
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as conn:
        conn.settimeout(timeout)
        conn.connect(os.fspath(path))
        conn.sendall(payload)
        data = conn.recv(limit + 1)
    if len(data) > limit:
        raise OSError(errno.EMSGSIZE, "control response too large", path)
    return data


@contextlib.contextmanager
def seqpacket_listen(path, mode, *, owner=None, backlog=8, timeout=None):
    """Bind and clean up a service socket in its private, locked directory."""
    path = Path(path)
    path.unlink(missing_ok=True)
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as srv:
        srv.bind(os.fspath(path))
        try:
            if owner is not None:
                os.chown(path, *owner)
            path.chmod(mode)
            srv.listen(backlog)
            srv.settimeout(timeout)
            yield srv
        finally:
            path.unlink(missing_ok=True)


def connect_unix_socket(path, *, timeout, expected_uid=None):
    """Pin an AF_UNIX stream socket without following its leaf, then connect to that inode."""
    p = Path(path)
    if not p.is_absolute():
        raise ValueError(f"socket path must be absolute: {path!r}")
    with owned_fd(open_dir_nofollow(p.parent, search_ancestors=True)) as parent:
        before = os.stat(p.name, dir_fd=parent, follow_symlinks=False)
        if not stat.S_ISSOCK(before.st_mode):
            raise OSError(errno.ENOTSOCK, "not a socket (a symlink or another file there is refused)", path)
        fd = os.open(p.name, os.O_PATH | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=parent)
    with owned_fd(fd):
        current = os.fstat(fd)
        if not stat.S_ISSOCK(current.st_mode) or not os.path.samestat(before, current):
            raise OSError(f"socket changed before connect: {path}")
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            sock.settimeout(timeout)
            sock.connect(f"/proc/self/fd/{fd}")
            if expected_uid is not None and hasattr(socket, "SO_PEERCRED") and unix_peer(sock)[1] != expected_uid:
                raise OSError(f"control socket peer uid mismatch: {path}")
            return sock
        except BaseException:
            sock.close()
            raise


def sync_directory(path: Union[str, os.PathLike[str], int], *, nofollow=False, ignore_errno=()) -> None:
    """fsync a directory, or borrow an already-open directory descriptor."""
    try:
        if isinstance(path, int):
            os.fsync(path)
            return
        flags = os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC
        fd = os.open(path, flags | (os.O_NOFOLLOW if nofollow else 0))
        try:
            os.fsync(fd)
        finally:
            os.close(fd)
    except OSError as exc:
        if exc.errno not in ignore_errno:
            raise


LOCACHY_INIT = "/usr/local/lib/locachy/init"


def is_host_init_root(*, job_id=None):
    """Check the LOCachy host. With a job check, return the strict routing mode."""
    try:
        same_root = os.path.samestat(os.stat("/"), os.stat("/proc/1/root" if job_id is not None else "/proc/1/root/"))
        if same_root and job_id is not None and job_id() is not None:
            return "job"
        host = same_root and os.readlink("/proc/1/exe").removesuffix(" (deleted)") in (LOCACHY_INIT, "/init")
    except OSError:
        if job_id is not None:
            raise  # An unknown host/job boundary must not permit inline work.
        host = False
    return ("queue" if host else "offline") if job_id is not None else host


def is_real_host_root(min_range=65536) -> bool:
    """Root with an identity UID mapping covering at least min_range IDs."""
    if os.geteuid() != 0:
        return False
    try:
        for line in Path("/proc/self/uid_map").read_text(encoding="utf-8").splitlines():
            parts = line.split()
            if len(parts) == 3 and parts[:2] == ["0", "0"]:
                try:
                    if int(parts[2]) >= min_range:
                        return True
                except ValueError:
                    continue
    except OSError:
        pass
    return False


def open_dir_nofollow(base, *parts, err_cls=OSError, search_ancestors=False, path_only=False) -> int:
    """Pin an absolute directory component by component; caller owns the fd.

    search_ancestors skips listing permission for ancestors within base.
    path_only also skips it for the last directory; the fd supports *at operations but not listing or fsync.
    """
    path = Path(base)
    if not path.is_absolute():
        raise err_cls(f"directory path must be absolute: {path}")
    if ".." in path.parts or any(p in ("", ".", "..") or "/" in p for p in parts):
        raise err_cls(f"refusing parent traversal in {path.joinpath(*parts)}")
    flags = os.O_DIRECTORY | os.O_CLOEXEC | os.O_NOFOLLOW
    components = parts if search_ancestors else (*path.parts[1:], *parts)
    try:
        fd = os.open(path if search_ancestors else path.anchor,
                     flags | (os.O_PATH if path_only or (search_ancestors and components) else os.O_RDONLY))
        for index, part in enumerate(components, 1):
            try:
                mode = os.O_PATH if path_only or (search_ancestors and index < len(components)) else os.O_RDONLY
                opened = os.open(part, flags | mode, dir_fd=fd)
            finally:
                os.close(fd)
            fd = opened
        return fd
    except OSError as exc:
        if err_cls is not OSError and exc.errno in (errno.ELOOP, errno.ENOTDIR):
            raise err_cls(f"refusing symlink or non-directory component in {path.joinpath(*parts)}") from exc
        raise


def ensure_dir(path, mode, *, owner=None):
    """Create a directory and set its ownership/mode without following its leaf."""
    path = Path(path).absolute()
    path.mkdir(mode=mode, parents=True, exist_ok=True)
    with owned_fd(open_checked_dir(path, owner=None, forbidden_mode=0)) as fd:
        if owner is not None:
            os.fchown(fd, *owner)
        os.fchmod(fd, mode)


def open_checked_dir(name, *, owner, dir_fd=None, forbidden_mode=0o022, create_mode=None, new=False) -> int:
    """Open a no-follow directory and verify ownership/mode without repairing it.

    With dir_fd, name must be one leaf. owner=None skips the UID check.
    create_mode requests mkdir (honoring umask); new refuses an existing name.
    The caller owns the descriptor.
    """
    name = os.fsdecode(name)
    if dir_fd is not None and (name in ("", ".", "..") or "/" in name):
        raise ValueError(_("not a directory name: {name!r}").format(name=name))
    if create_mode is not None:
        try:
            os.mkdir(name, create_mode, dir_fd=dir_fd)
        except FileExistsError:
            if new:
                raise
    fd = os.open(name, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC | os.O_NOFOLLOW, dir_fd=dir_fd)
    try:
        info = os.fstat(fd)
        mode = stat.S_IMODE(info.st_mode)
        if owner is not None and info.st_uid != owner:
            raise PermissionError(errno.EPERM, _("unexpected directory owner uid {uid}").format(uid=info.st_uid), name)
        if mode & forbidden_mode:
            raise PermissionError(errno.EPERM, _("unsafe directory mode {mode:04o}").format(mode=mode), name)
        return fd
    except BaseException:
        os.close(fd)
        raise


def check_trusted_path(path, *, want_dir=False, owners=(0,), forbid_mode=0o022, err_cls=ValueError,
                       label="path", diagnostic=None, gid=None):
    """Check a path without following its leaf, or inspect an already-open fd."""
    info = os.fstat(path) if isinstance(path, int) else os.lstat(path)
    mode = stat.S_IMODE(info.st_mode)
    if stat.S_ISLNK(info.st_mode):
        reason = _("must not be a symlink")
    elif not (stat.S_ISDIR if want_dir else stat.S_ISREG)(info.st_mode):
        reason = _("is not a directory") if want_dir else _("is not a regular file")
    elif info.st_uid not in owners:
        reason = _("is owned by untrusted uid {uid}").format(uid=info.st_uid)
    elif gid is not None and info.st_gid != gid:
        reason = _("has gid {actual}, expected {expected}").format(actual=info.st_gid, expected=gid)
    elif mode & forbid_mode:
        reason = _("has forbidden permission bits (mode {mode:04o}, forbidden {mask:04o})").format(
            mode=mode, mask=forbid_mode)
    else:
        return info
    raise err_cls(diagnostic(info) if diagnostic else f"{label}: {reason}" if isinstance(path, int) else f"{label} {path}: {reason}")


def remove_path(path, *, missing_ok=True):
    """Remove a tree or unlink a non-directory without following a leaf symlink."""
    try:
        if stat.S_ISDIR(os.lstat(path).st_mode):
            shutil.rmtree(path)
        else:
            os.unlink(path)
    except FileNotFoundError:
        if not missing_ok or os.path.lexists(path):
            raise


@dataclass(frozen=True)
class LockSpec:
    mode: int = 0o600
    owners: frozenset[int] | None = None
    shared: bool = False
    create: bool = True
    writable: bool = True
    single_link: bool = True
    forbidden_mode: int = 0


class LockedFD:
    """Own a locked open file description without unlocking other references."""

    def __init__(self, fd, info):
        self.fd = fd
        self.stat = info

    def detach(self) -> int:
        if self.fd < 0:
            raise ValueError(_("lock descriptor is closed"))
        fd, self.fd = self.fd, -1
        return fd

    def close(self):
        if self.fd >= 0:
            os.close(self.detach())

    def unlock(self):
        fcntl.flock(self.fd, fcntl.LOCK_UN)

    def __enter__(self):
        return self

    def __exit__(self, *_exc):
        self.close()


def flock_wait(fd: int, *, shared: bool = False, deadline: float | None = None):
    """Lock an already open descriptor. An expired deadline still tries once."""
    op = fcntl.LOCK_SH if shared else fcntl.LOCK_EX
    if deadline is None:
        fcntl.flock(fd, op)
        return
    while True:
        try:
            fcntl.flock(fd, op | fcntl.LOCK_NB)
            return
        except BlockingIOError:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise
            time.sleep(min(remaining, 0.05))
            if time.monotonic() >= deadline:
                raise


def flock_at(dirfd: int | None, name, spec: LockSpec, *, deadline: float | None = None,
             mode=None, owner=None, write_pid=False) -> LockedFD:
    """Lock a stable regular file, then optionally chown, chmod and record our PID.

    spec.mode only controls creation; mode sets the exact permissions afterward.
    PID writes require an exclusive, writable lock.
    """
    if write_pid and (spec.shared or not spec.writable):
        raise ValueError(_("writing the PID requires an exclusive, writable lock"))
    leaf = os.fsdecode(name)
    if dirfd is not None and (leaf in ("", ".", "..") or "/" in leaf):
        raise ValueError(_("not a file name: {name!r}").format(name=name))
    flags = os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK
    flags |= os.O_RDWR if spec.writable else os.O_RDONLY
    if spec.create:
        flags |= os.O_CREAT
    fd = os.open(name, flags, spec.mode, dir_fd=dirfd)
    try:
        for locked in (False, True):
            info = os.fstat(fd)
            if (not stat.S_ISREG(info.st_mode) or (spec.single_link and info.st_nlink != 1)
                    or (spec.owners is not None and info.st_uid not in spec.owners)
                    or info.st_mode & spec.forbidden_mode):
                raise OSError(errno.EINVAL, _("unsafe lock file"), name)
            if not locked:
                flock_wait(fd, shared=spec.shared, deadline=deadline)
        try:
            current = os.stat(name, dir_fd=dirfd, follow_symlinks=False)
        except FileNotFoundError as exc:
            raise OSError(errno.ESTALE, _("lock file changed while acquiring it"), name) from exc
        if not os.path.samestat(info, current):
            raise OSError(errno.ESTALE, _("lock file changed while acquiring it"), name)
        if owner is not None:
            os.fchown(fd, *owner)
        if mode is not None and (owner is not None or stat.S_IMODE(info.st_mode) != mode):
            os.fchmod(fd, mode)
        if write_pid:
            write_lock_pid(fd, os.getpid())
        return LockedFD(fd, os.fstat(fd) if owner is not None or mode is not None or write_pid else info)
    except BaseException:
        os.close(fd)
        raise


def write_lock_pid(fd: int, pid: int) -> None:
    """Replace a held lock's diagnostic PID without replacing the lock inode."""
    data = f"{pid}\n".encode("ascii")
    os.lseek(fd, 0, os.SEEK_SET)
    write_all(fd, data)
    os.ftruncate(fd, len(data))
    os.lseek(fd, 0, os.SEEK_SET)


_CGROUP_GONE = (errno.ENOENT, errno.ENODEV)


def _read_cgroup_events(fd):
    os.lseek(fd, 0, os.SEEK_SET)
    values = {}
    for line in os.read(fd, 4096).decode("ascii").splitlines():
        name, value = line.split()
        if name in values:
            raise ValueError(_("duplicate cgroup event field: {name}").format(name=name))
        values[name] = int(value)
    if values.get("populated") not in (0, 1):
        raise ValueError(_("cgroup.events has no valid populated state"))
    return values


def cgroup_events(path, *, missing="error", _deadline=None) -> dict[str, int] | None:
    """Read a cgroup's state, or None if it vanished and missing='gone'."""
    if missing not in ("gone", "error"):
        raise ValueError(_("invalid cgroup missing policy: {policy}").format(policy=missing))
    try:
        fd = os.open(Path(path) / "cgroup.events", os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW | os.O_NONBLOCK)
        try:
            if not stat.S_ISREG(os.fstat(fd).st_mode):
                raise ValueError(_("cgroup.events is not a regular file"))
            if _deadline is None:
                return _read_cgroup_events(fd)
            poller = select.poll()
            poller.register(fd, select.POLLPRI)
            while True:
                values = _read_cgroup_events(fd)
                left = _deadline - time.monotonic()
                if not values["populated"] or left <= 0:
                    return values
                # A kernfs change wakes POLLPRI (and can also set POLLERR).
                # Regular fixture files do not produce this event.
                poller.poll(min(int(left * 1000) + 1, 2_147_483_647))
        finally:
            os.close(fd)
    except OSError as exc:
        if missing == "gone" and exc.errno in _CGROUP_GONE:
            return None
        raise


def cgroup_wait_empty(path, *, deadline: float, missing="error") -> bool:
    """Wait for populated 0 (or permitted removal) until a monotonic deadline."""
    events = cgroup_events(path, missing=missing, _deadline=deadline)
    return events is None or events["populated"] == 0


CGROUP_STOP_GRACE = 2.0  # Time for TERM to be handled before cgroup.kill.


def pidfd_exited(fd):
    """True once the pinned process has exited."""
    poller = select.poll()
    poller.register(fd, select.POLLIN)
    return bool(poller.poll(0))


def pidfd_stop(pidfd, timeout):
    """TERM+CONT, then KILL a pinned process; the caller still owns the fd."""
    poller = select.poll()
    poller.register(pidfd, select.POLLIN)
    with contextlib.suppress(ProcessLookupError):
        for sig, wait in ((signal.SIGTERM, timeout), (signal.SIGKILL, 2.0)):
            signal.pidfd_send_signal(pidfd, sig)
            if sig == signal.SIGTERM:
                signal.pidfd_send_signal(pidfd, signal.SIGCONT)
            if poller.poll(int(wait * 1000)):
                return
        raise OSError(errno.EBUSY, "process is still running")


def cgroup_terminate(cg: Path, timeout: float, comm: str | None = None) -> bool:
    """SIGTERM a cgroup tree's processes, or only those named comm, through pidfds; whether they ended in time."""
    waiting, pending = select.poll(), set()
    with contextlib.ExitStack() as fds:
        for top, _dirs, _files in os.walk(cg):
            procs, opened = Path(top) / "cgroup.procs", {}
            try:
                with contextlib.ExitStack() as group_fds:
                    for pid in set(map(int, procs.read_text(encoding="ascii").split())):
                        with contextlib.suppress(ProcessLookupError):
                            opened[pid] = group_fds.enter_context(owned_fd(os.pidfd_open(pid)))
                    # Recheck membership only after pinning the process identities.
                    for pid in set(map(int, procs.read_text(encoding="ascii").split())) & opened.keys():
                        fd = opened[pid]
                        with contextlib.suppress(ProcessLookupError, FileNotFoundError, PermissionError):
                            if comm is not None:
                                actual = Path(f"/proc/{pid}/comm").read_text(encoding="utf-8", errors="replace").rstrip("\n")
                                if actual != comm[:15] or pidfd_exited(fd):
                                    continue
                            signal.pidfd_send_signal(fd, signal.SIGTERM)
                            signal.pidfd_send_signal(fd, signal.SIGCONT)
                            if timeout:
                                kept = fds.enter_context(owned_fd(os.dup(fd)))
                                waiting.register(kept, select.POLLIN)
                                pending.add(kept)
            except OSError as exc:
                if exc.errno not in _CGROUP_GONE:
                    raise
        deadline = time.monotonic() + timeout
        while pending and (left := deadline - time.monotonic()) > 0:
            for fd, _ev in waiting.poll(int(left * 1000) + 1):
                waiting.unregister(fd)
                pending.remove(fd)
        return not pending


def cgroup_kill(cg, *, missing="error"):
    """SIGKILL an entire cgroup subtree; `gone` permits a concurrent removal."""
    try:
        write_sysfs_attr(Path(cg) / "cgroup.kill", "1\n")
    except OSError as exc:
        if missing != "gone" or exc.errno not in _CGROUP_GONE:
            raise


def cgroup_terminate_and_remove(cg: Path, timeout: float, *, comm: str | None = None) -> None:
    """Stop and reap a cgroup tree: SIGTERM and a grace period to end, then cgroup.kill."""
    deadline, grace = None, CGROUP_STOP_GRACE
    while True:
        if not cgroup_wait_empty(cg, deadline=time.monotonic(), missing="gone"):
            if grace:
                cgroup_terminate(cg, 0, comm)
            if not cgroup_wait_empty(cg, deadline=time.monotonic() + grace, missing="gone"):
                cgroup_kill(cg, missing="gone")
                if not cgroup_wait_empty(cg, deadline=time.monotonic() + timeout, missing="gone"):  # a group that is gone counts as empty
                    raise OSError(errno.EBUSY, f"processes are still in {cg} {timeout:g} s after cgroup.kill")
        grace = 0
        try:
            for child in sorted(p for p in cg.iterdir() if not p.is_symlink() and p.is_dir()):
                cgroup_terminate_and_remove(child, timeout)
            cg.rmdir()
            return
        except OSError as exc:
            if exc.errno in _CGROUP_GONE:
                return
            if deadline is None:
                deadline = time.monotonic() + timeout
            if exc.errno != errno.EBUSY or time.monotonic() >= deadline:
                raise
        time.sleep(0.05)


def active_subtrees(root, *, prefix=(), missing="error", fixture_active=None) -> list[str]:
    """List matching populated direct children, including activity in descendants.

    Only a caller that has identified a non-kernfs fixture may supply a procs
    fallback. The fallback is never consulted on permission or parse errors.
    """
    if missing not in ("gone", "error"):
        raise ValueError(_("invalid cgroup missing policy: {policy}").format(policy=missing))
    names = []
    try:
        with os.scandir(root) as entries:
            for entry in entries:
                if (prefix and not entry.name.startswith(prefix)) or not entry.is_dir(follow_symlinks=False):
                    continue
                group = Path(entry.path)
                events = cgroup_events(group, missing="gone" if fixture_active else missing)
                if (events is not None and events["populated"]) or (fixture_active and fixture_active(group)):
                    names.append(entry.name)
    except OSError as exc:
        if missing != "gone" or exc.errno not in _CGROUP_GONE:
            raise
    return sorted(names)


def subtrees_active(root, **options) -> bool:
    """The last release's locachy_storage calls it while an update replaces the modules; not in the next one."""
    return bool(active_subtrees(root, **options))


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
              err_msg: str = "short write", filename: str | None = None) -> None:
    """Write every byte of data to fd, retrying EINTR."""
    view = memoryview(data)
    while view:
        try:
            n = os.write(fd, view)
        except InterruptedError:
            continue
        if n <= 0:
            if err_cls is OSError:
                raise OSError(errno.EIO, err_msg, filename)
            raise err_cls(err_msg)
        view = view[n:]


def copy_sha256(read, write, *, size=None, source="source"):
    """Hash bytes as they are copied into caller-owned staging, optionally to an exact size."""
    digest = hashlib.sha256()
    while size is None or size > 0:
        if not (chunk := read(1 << 20 if size is None else min(size, 1 << 20))):
            if size is not None:
                raise EOFError(f"{source} became shorter while reading it")
            break
        write(chunk)
        digest.update(chunk)
        if size is not None:
            size -= len(chunk)
    return digest.hexdigest()


@contextlib.contextmanager
def secret_pipe(secret):
    """Yield a private EOF-terminated stdin pipe, at most one Linux PIPE_BUF."""
    data = secret.encode("utf-8") if isinstance(secret, str) else secret
    if data is not None and not 0 < len(data) <= 4096:
        raise RuntimeError("passphrase must be 1..4096 UTF-8 bytes")
    if data is None:
        yield None
        return
    reader, writer = os.pipe()
    try:
        try:
            write_all(writer, data, err_cls=RuntimeError, err_msg="incomplete passphrase input")
        finally:
            os.close(writer)
        yield reader
    finally:
        os.close(reader)


FIRMWARE_ATTRIBUTES = Path("/sys/class/firmware-attributes")


def firmware_attribute_dirs(root=FIRMWARE_ATTRIBUTES):
    """List Linux firmware-attributes drivers in order; inspect their directories lazily."""
    return (attrs for driver in sorted(root.iterdir()) if (attrs := driver / "attributes").is_dir())


def read_text_or(path: Union[str, os.PathLike[str]], default: str = "") -> str:
    """Read and strip a small UTF-8 file, returning default on OSError."""
    try:
        return Path(path).read_text(encoding="utf-8", errors="replace").strip()
    except OSError:
        return default


def detect_nvidia_pci(pci_dir="/sys/bus/pci/devices") -> list[dict[str, str]]:
    """Scan pci_dir for NVIDIA (0x10de) display/3D controllers."""
    pci = Path(pci_dir)
    if not pci.is_dir():
        return []
    gpus: list[dict[str, str]] = []
    for dev in sorted(pci.iterdir()):
        bdf = dev.name.lower()
        if not PCI_BDF_RE.fullmatch(bdf):
            continue
        try:
            vendor_id, device, cls = ((dev / f).read_text(encoding="utf-8").strip().lower() for f in ("vendor", "device", "class"))
        except OSError:
            continue
        if vendor_id == "0x10de" and cls.startswith("0x03"):
            drv_link = dev / "driver"
            gpus.append({"bdf": bdf, "vendor": vendor_id, "device": device, "class": cls,
                         "driver": os.path.basename(os.readlink(drv_link)) if drv_link.is_symlink() else ""})
    return gpus


def valid_branch_name(name: str) -> bool:
    """True when name is one plain Git branch name safe as a fetch argument."""
    return bool(name and BRANCH_RE.fullmatch(name) and ".." not in name
                and "//" not in name and not name.endswith(("/", ".", ".lock")))


def unescape_mount_path(raw: str) -> str:
    return re.sub(r"\\([0-7]{3})", lambda m: chr(int(m.group(1), 8)), raw)


def mountinfo_entries(path=None, *, strict=True, env_var=None, err_cls=OSError) -> list[dict[str, Any]]:
    """Parse proc mountinfo; explicit paths take precedence over an optional fixture variable."""
    if path is None:
        path = os.environ.get(env_var, "/proc/self/mountinfo") if env_var else "/proc/self/mountinfo"
    try:
        lines = Path(path).read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError as exc:
        if strict:
            raise err_cls(_("cannot read mountinfo {path}: {error}").format(path=path, error=exc)) from exc
        return []
    entries = []
    for line in lines:
        left, sep, right = line.partition(" - ")
        fields, fs = left.split(), right.split()
        if sep and len(fields) >= 5 and len(fs) >= 2:
            entries.append(dict(mount_id=fields[0], parent_id=fields[1], majmin=fields[2],
                                root=unescape_mount_path(fields[3]), mountpoint=unescape_mount_path(fields[4]),
                                mount_opts=fields[5] if len(fields) > 5 else "", opt_fields=fields[6:],
                                fstype=fs[0], source=unescape_mount_path(fs[1]),
                                super_opts=fs[2] if len(fs) > 2 else ""))
    return entries


def mountinfo_for(path, *, exact=False, mountinfo=None, strict=True, resolve=True,
                  env_var=None, err_cls=OSError) -> dict[str, Any] | None:
    """Find an exact or deepest containing mount; resolve=False avoids following symlinks."""
    target = os.path.realpath(path) if resolve and not exact else os.path.normpath(path)
    found, best = None, 0
    for entry in mountinfo_entries(mountinfo, strict=strict, env_var=env_var, err_cls=err_cls):
        mp = os.path.normpath(entry["mountpoint"])
        if len(mp) >= best and (mp == target or (not exact and target.startswith(mp.rstrip("/") + "/"))):
            found, best = entry, len(mp)
    return found


def findmnt_json(columns, *, mountpoint=None, output=None):
    """Read an explicit mountpoint or the flat mount table from findmnt."""
    args = ["findmnt", "--json", *(["--list"] if mountpoint is None else ["--mountpoint", str(mountpoint)]),
            "--output", columns]
    return json.loads(output(args) if output is not None else capture_tool(args, timeout=30).stdout)


def findmnt_mount(path, *, output=None, err_cls=RuntimeError):
    """Return exactly one explicit mount, never an ancestor or ambiguous stack."""
    mounts = findmnt_json("TARGET,SOURCE,FSTYPE,OPTIONS,MAJ:MIN", mountpoint=path, output=output).get("filesystems", [])
    if len(mounts) != 1 or Path(mounts[0]["target"]) != path:
        raise err_cls(f"{path}: an explicit filesystem mount is required")
    return mounts[0]


def luks_dump_json(device, *, run=None, default=None):
    """Read LUKS2 metadata; return default for unsuccessful or empty output."""
    result = (capture_tool if run is None else run)(
        ["cryptsetup", "luksDump", "--dump-json-metadata", device], check=False)
    return json.loads(result.stdout) if result.returncode == 0 and result.stdout.strip() else default


def lsblk_devices(columns, *devices, options=("--bytes", "--paths"), fixture=None, output=None) -> list[dict[str, Any]] | None:
    """Get the lsblk tree for the given columns/options, or load a JSON fixture.

    output(argv) can supply a caller's existing command/error policy. None
    from that callback means the probe is unavailable (not an empty device list).
    """
    if fixture:
        data = json.loads(Path(fixture).read_text(encoding="utf-8"))
        if not isinstance(data, dict):
            return list(data)
    else:
        args = ["lsblk", "--json", *options, "--output", columns, *map(str, devices)]
        result = (capture_command(args, text=True, timeout=30, env=dict(os.environ, LC_ALL="C")).stdout
                  if output is None else output(args))
        if result is None:
            return None
        data = json.loads(result)
    return list(data.get("blockdevices") or [])


def _probe(args, output) -> str:
    """What a read-only probe prints: through the caller's output(argv), else run here ("" when it fails)."""
    if output is not None:
        return output(args)
    r = capture_command(args, text=True, timeout=15, check=False, env=dict(os.environ, LC_ALL="C"))
    return r.stdout if r.returncode == 0 else ""


def probe_blkid(path, *, tag=None, direct=True, output=None):
    """Read a blkid property (str), or all exported properties (dict).

    direct bypasses the blkid cache. The output callback receives argv and
    returns text (empty for no match); the default uses blkid's exit status.
    """
    args = ["blkid", *(["-p"] if direct else []),
            *(["-s", tag, "-o", "value"] if tag is not None and direct
              else ["-o", "value", "-s", tag] if tag is not None else ["-o", "export"]),
            str(path)]
    raw = _probe(args, output)
    if tag is not None:
        return raw.strip()
    return {k.strip(): v.strip() for k, sep, v in (line.partition("=") for line in raw.splitlines()) if sep}


def flatten_blockdevices(tree):
    """Flatten lsblk nodes, annotating their disk, parent and mountpoints."""
    flat, pending = [], [(node, "", "") for node in reversed(tree)]
    while pending:
        node, disk, parent = pending.pop()
        path = str(node.get("path") or node.get("name") or "")
        if node.get("type") == "disk" or not disk:
            disk = path
        item = dict(node, path=path, _top_disk=disk, _parent_path=parent)
        children = item.pop("children", None) or []
        mps = item.get("mountpoints")
        item["mountpoints"] = [mp for mp in (mps if mps is not None else [item.get("mountpoint")]) if mp]
        flat.append(item)
        pending.extend((child, disk, path) for child in reversed(children))
    return flat


def probe_sfdisk_parts(path, *, output=None):
    """Read partition UUIDs, names and types directly from the disk before udev."""
    if not path or not os.path.exists(path):
        return {}
    try:
        parts = (json.loads(_probe(["sfdisk", "--json", str(path)], output)).get("partitiontable") or {}).get("partitions") or []
    except ValueError:
        return {}
    return {str(p["node"]): {"partuuid": str(p.get("uuid") or ""), "partlabel": str(p.get("name") or ""),
                             "parttype": str(p.get("type") or "").lower()}
            for p in parts if p.get("node")}


def enrich_blockdevices(tree, *, blkid=probe_blkid, sfdisk=probe_sfdisk_parts, sys_block="/sys/class/block"):
    """Fill metadata missing from lsblk before udev, without replacing populated fields."""
    cache, pending = {}, [(node, "") for node in reversed(tree)]
    part_fields = ("partuuid", "partlabel", "parttype")
    while pending:
        node, disk = pending.pop()
        path = str(node.get("path") or node.get("name") or "")
        if node.get("type") == "disk":
            disk = path
        pending.extend((child, disk) for child in reversed(node.get("children") or []))
        if not path.startswith("/dev/"):
            continue
        kind = node.get("type")
        if (kind == "part" and any(not node.get(k) for k in ("uuid", "fstype", *part_fields))
                or kind in ("disk", "crypt") and not node.get("children") and not (node.get("uuid") or node.get("fstype"))):
            props = blkid(path)
            for k, prop in (("uuid", "UUID"), ("fstype", "TYPE"), ("label", "LABEL"),
                            ("partuuid", "PART_ENTRY_UUID"), ("partlabel", "PART_ENTRY_NAME"), ("parttype", "PART_ENTRY_TYPE")):
                if not node.get(k) and props.get(prop):
                    node[k] = props[prop].lower() if k == "parttype" else props[prop]
        if kind != "part":
            continue
        if disk and any(not node.get(k) for k in part_fields):
            if disk not in cache:
                cache[disk] = sfdisk(disk)
            props = cache[disk].get(path) or {}
            for k in part_fields:
                if not node.get(k) and props.get(k):
                    node[k] = props[k].lower() if k == "parttype" else props[k]
        if not node.get("partlabel"):
            kname = str(node.get("kname") or os.path.basename(path))
            for line in read_text_or(Path(sys_block) / kname / "uevent").splitlines():
                if line.startswith("PARTNAME="):
                    if label := line.split("=", 1)[1].strip():
                        node["partlabel"] = label
                    break
    return tree


def partition_path(disk: str, number: int = 1) -> str:
    """Partition node of disk's partition number (/dev/sda1, /dev/nvme0n1p1, /dev/mmcblk0p1)."""
    return f"{disk}{'p' if re.search(r'[0-9]$', disk) else ''}{number}"


def utc_now() -> str:
    """Current UTC timestamp in ISO-8601 Z form."""
    return datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def format_kv(values):
    """Plain single-line KEY=VALUE fields, in mapping order."""
    return "".join(f"{key}={value}\n" for key, value in values.items())


def clean_tsv(val: Any) -> str:
    """Format val as a single-line tab-free TSV field."""
    if val is None:
        return ""
    return re.sub(r"[\t\r\n\v\f]", " ", str(val)).strip()


def print_json(obj: Any, *, indent: Optional[int] = 2, sort_keys: bool = True) -> None:
    """Serialize obj to stdout as JSON."""
    print(json.dumps(obj, indent=indent, sort_keys=sort_keys))


def emit_status(data, args, lines, *, tsv_rows=None, indent: Optional[int] = 2, sort_keys: bool = False) -> None:
    """Print JSON, TSV field sequences, or human-readable lines, in that order."""
    if getattr(args, "json", False):
        print_json(data, indent=indent, sort_keys=sort_keys)
    elif getattr(args, "tsv", False) and tsv_rows is not None:
        for row in tsv_rows:
            print("\t".join(map(clean_tsv, row)))
    else:
        for line in (lines,) if isinstance(lines, str) else lines:
            print(line)


def format_bytes(num: int) -> str:
    """Human-readable binary byte size (B, KiB, MiB, GiB, TiB)."""
    val = float(max(0, int(num)))
    for unit in ("B", "KiB", "MiB", "GiB", "TiB"):
        if val < 1024.0 or unit == "TiB":
            return f"{int(val)} B" if unit == "B" else f"{val:.1f} {unit}"
        val /= 1024.0


def add_subcommands(subparsers, specs):
    """Register {name: spec}, returning parsers by name."""
    parsers = {}
    for name, spec in specs.items():
        options = dict(spec)
        arguments, children = options.pop("args", ()), options.pop("subcommands", None)
        sub_options, json_flag = options.pop("subparser_options", {}), options.pop("json", False)
        func, defaults = options.pop("func", None), dict(options.pop("defaults", {}))
        parser = parsers[name] = subparsers.add_parser(name, **options)
        if json_flag:
            parser.add_argument("--json", action="store_true")
        for arg in arguments:
            parser.add_argument(*arg[:-1], **arg[-1]) if isinstance(arg[-1], dict) else parser.add_argument(*arg)
        if func is not None:
            defaults["func"] = func
        parser.set_defaults(**defaults)
        if children is not None:
            add_subcommands(parser.add_subparsers(**{"dest": f"{name}_cmd", "required": True, **sub_options}), children)
    return parsers


def run_cli(prog: str, func: Callable[..., int], *args: Any,
            exc_types: tuple[type[BaseException], ...] = (OSError, ValueError, RuntimeError, subprocess.SubprocessError)) -> int:
    """Invoke CLI command handler, formatting caught errors to stderr."""
    try:
        return func(*args)
    except exc_types as exc:
        print(f"{prog}: {exc}", file=sys.stderr, flush=True)
        return 1


# What a machine's architecture (uname -m) decides, for every tool: the shell
# scripts read it with "locachy_sys.py arch". The levels are the packages' CPU
# levels, the first its baseline, which gcc calls baseline_march. base_* adapt
# the packages list, which is written for the first entry.
ARCH_TABLE: dict[str, dict[str, Any]] = {
    "x86_64": {
        "levels": ["x86-64", "x86-64-v2", "x86-64-v3", "x86-64-v4"],
        "baseline_march": "x86-64", "rust_baseline_cpu": "x86-64",
        "ld_so": "/usr/lib/ld-linux-x86-64.so.2", "efi_fallback": "BOOTX64.EFI",
        "default_kernel": "linux-cachyos-bore", "cmdline_extra": "intel_iommu=on",
        "repo_sections": ["core", "extra", "multilib"], "keyrings": ["archlinux", "cachyos"],
        "bootstrap_packages": ["cachyos-keyring", "cachyos-mirrorlist"],
        "assume_installed": ["initramfs"], "base_replace": {}, "base_drop": [],
        "has_cachyos": True, "has_alhp": True, "has_multilib": True, "has_winmaint": True,
        "qemu_bin": "qemu-system-x86_64", "qemu_machine": "q35",
    },
    "aarch64": {
        "levels": ["aarch64"],
        "baseline_march": "armv8-a", "rust_baseline_cpu": "generic",
        "ld_so": "/usr/lib/ld-linux-aarch64.so.1", "efi_fallback": "BOOTAA64.EFI",
        "default_kernel": "linux-aarch64", "cmdline_extra": "",
        "repo_sections": ["core", "extra", "alarm", "aur"], "keyrings": ["archlinuxarm"],
        "bootstrap_packages": ["archlinuxarm-keyring"],
        "assume_installed": ["initramfs", "mkinitcpio=99"],  # the generator its kernel package asks for
        "base_replace": {"linux-cachyos-bore": "linux-aarch64", "linux": "linux-aarch64",
                         "archlinux-keyring": "archlinuxarm-keyring"},
        "base_drop": ["intel-ucode", "amd-ucode", "cachyos-keyring", "cachyos-mirrorlist", "reflector",
                      "hyperv", "open-vm-tools", "syslinux", "virtualbox-guest-utils-nox"],  # the medium's
        "has_cachyos": False, "has_alhp": False, "has_multilib": False, "has_winmaint": False,
        "qemu_bin": "qemu-system-aarch64", "qemu_machine": "virt",
    },
}


def arch_info(arch: Optional[str] = None, *, level: Optional[str] = None) -> dict[str, Any]:
    """ARCH_TABLE's entry of arch (this machine's by default), or of the one level belongs to, with its
    name ("arch") and its baseline level ("default_level")."""
    name = arch or os.uname().machine
    if level:
        name = next((n for n, entry in ARCH_TABLE.items() if level in entry["levels"]), "")
    if name not in ARCH_TABLE:
        raise ValueError(f"unsupported CPU level: {level!r}" if level else f"unsupported architecture: {name!r}")
    return {"arch": name, "default_level": ARCH_TABLE[name]["levels"][0], **ARCH_TABLE[name]}


def filter_base_packages(names: Iterable[str], arch: Optional[str] = None, kernel: str = "") -> list[str]:
    """The base list's packages, or the installation medium's, as arch has them (base_replace, base_drop),
    with kernel in place of the default one."""
    info = arch_info(arch)
    own = (info["base_replace"].get(name, name) for name in names if name not in info["base_drop"])
    return list(dict.fromkeys(kernel if kernel and name == info["default_kernel"] else name for name in own))


def selected_kernel(root: Union[str, os.PathLike[str]] | None = None, *, rc=None, mdir=None) -> str:
    """The kernel package the next start uses: boot_kernel (rc.conf over the machine profile, both of
    read_rc_layered), else the architecture's default. ValueError when boot_kernel names no kernel."""
    name = read_rc_layered("boot_kernel", root=root or "/", rc=rc, mdir=mdir) or arch_info()["default_kernel"]
    if not KERNEL_NAME_RE.fullmatch(name):
        raise ValueError(f"boot_kernel is not a kernel package name: {name!r}")
    return name


def running_kernel() -> str:
    """The package of the kernel that runs now, by the owner of the files in its modules directory that no
    add-on package has (else the name kept there); BOARD_KERNEL for a directory of no package (the
    installation medium's); "" without one."""
    modules = Path("/usr/lib/modules") / os.uname().release
    owners = capture_command(["pacman", "-Qoq", *(modules / name for name in ("modules.order", "modules.builtin"))],
                             text=True, check=False).stdout.split()
    for name in (*owners, read_text_or(modules / "pkgbase")):
        if KERNEL_NAME_RE.fullmatch(name):
            return name
    return BOARD_KERNEL if modules.is_dir() else ""


def board_aliases(root: Union[str, os.PathLike[str]] = "/") -> list[str]:
    """What the firmware calls this machine: "of:" and each compatible string of its DeviceTree, the most
    exact first, then the DMI modalias."""
    tree = read_text_or(Path(root) / "sys/firmware/devicetree/base/compatible").split("\0")
    return [*("of:" + name for name in tree if name), *filter(None, [read_text_or(Path(root) / "sys/class/dmi/id/modalias")])]


def assume_installed_args(arch: Optional[str] = None) -> list[str]:
    """pacman's --assume-installed for what LOCachy makes itself, so no package need bring it."""
    return [arg for item in arch_info(arch)["assume_installed"] for arg in ("--assume-installed", item)]


BOOT_TARGET = Path("/var/lib/locachy/boot-target")
TPM_TOOL = Path("/usr/local/bin/locachy-tpm")


def boot_target(*given, target=None, tool=None):
    """Publish the boot image and its kexec eligibility, or refresh just eligibility."""
    import locachy_config
    target = BOOT_TARGET if target is None else Path(target)
    tool = TPM_TOOL if tool is None else tool
    names = ("release", "version", "uki", "cmdline", "kexec", "kexec_reason")
    devicetree = ("this boot image carries a DeviceTree, which kexec does not replace; "
                  "a firmware restart loads the updated DeviceTree")
    no_target = f"locachy_boot_target: no {target} yet; locachy-boot writes it with its next image"
    if len(given) == 3:  # The last release's tools did not pass VERSION.
        given = (given[0], "", *given[1:])
    if given and (len(given) != 4 or not given[0] or any(c.isspace() for c in given[0])
                  or not os.path.isabs(given[2]) or any(c in value for value in given for c in "\r\n")):
        raise ValueError("give RELEASE (a kernel release), VERSION (its build, or empty), "
                         "UKI (an absolute path) and CMDLINE (one line), or none")
    if not given and not target.exists():
        print(no_target)
        return 0

    def kexec():
        """("1", "") or ("0", why kexec would not do what a firmware restart does)."""
        if given and os.environ.get("LOCACHY_BOOT_DTB"):
            return "0", devicetree
        unread = "the disks' TPM unlock could not be read ({}); a firmware restart keeps any TPM unlock working"
        try:
            p = run_english([tool, "status", "--json"], timeout=120)
        except (OSError, subprocess.SubprocessError) as e:
            return "0", unread.format(f"{tool}: {e}")
        if p.returncode:
            lines = p.stderr.strip().splitlines()
            return "0", unread.format("locachy-tpm status: " + (lines[-1] if lines else f"status {p.returncode}"))
        try:
            tokens = (t for toks in json.loads(p.stdout)["enrolled"].values() for t in toks)
            sealed = any(11 in {int(x) for key in ("pcrs", "signed_pcrs") for x in t.get(key) or ()} for t in tokens)
        except (ValueError, KeyError, TypeError, AttributeError) as e:
            return "0", unread.format(f"locachy-tpm status gave no binding list: {e!r}")
        if sealed:
            return "0", ("a disk's TPM unlock is sealed to PCR 11, which kexec does not reset; "
                         "a firmware restart keeps that unlock working")
        return "1", ""

    allowed, why = kexec()
    why = " ".join(why.split())

    def publish(original):
        nonlocal allowed, why
        if original is None and not given:
            return locachy_config.UNCHANGED
        values = {} if given else locachy_config.parse_kv_text(original.decode("utf-8", errors="replace"))
        if not given and values.get("kexec_reason") == devicetree:
            allowed, why = "0", devicetree
        values.update(zip(names, given))
        values.update(kexec=allowed, kexec_reason=why)
        return format_kv({name: values[name] for name in names if name in values}).encode()

    try:
        if given:
            target.parent.mkdir(mode=0o755, parents=True, exist_ok=True)
        written = locachy_config.transaction(target, publish, mode=0o644)
    except (OSError, ValueError) as exc:
        raise RuntimeError(f"{target} not written: {exc}") from exc
    if not written:
        print(no_target)
    else:
        print(f"locachy_boot_target: {target}: kexec={allowed}" + (f" ({why})" if why else "")
              + "".join(f" {name}={value}" for name, value in zip(names, given) if name != "cmdline"))
    return 0


def _facts_cli(argv: Sequence[str]) -> int:
    """For a shell script: board-aliases, one per line; user-dirs (user_dirs_restore, for the primary user); or
    arch [--level LEVEL] FACT: one fact of this machine's architecture, or LEVEL's; a list as words, a boolean as 1 or 0."""
    if list(argv) == ["board-aliases"]:
        for alias in board_aliases():
            print(alias)
        return 0
    if list(argv) == ["user-dirs"]:
        for name in user_dirs_restore(primary_user()):
            print(f"~/{name} was root's; it is the user's again")
        return 0
    level = argv[2] if len(argv) == 4 and argv[1] == "--level" else None
    if not argv or argv[0] != "arch" or len(argv) != (4 if level else 2):
        raise ValueError("usage: locachy_sys.py board-aliases | user-dirs | arch [--level LEVEL] FACT")
    value = arch_info(level=level)[argv[-1]]
    print(" ".join(value) if isinstance(value, list) else int(value) if isinstance(value, bool) else value)
    return 0


if __name__ == "__main__":
    if sys.argv[1:2] == ["boot-target"] and len(sys.argv) >= 4:
        sys.path.insert(0, str(Path(__file__).resolve().parent))
        sys.exit(run_cli("locachy_boot_target", lambda: boot_target(*sys.argv[4:], target=sys.argv[2], tool=sys.argv[3])))
    sys.exit(run_cli("locachy_sys", _facts_cli, sys.argv[1:], exc_types=(ValueError, KeyError)))
