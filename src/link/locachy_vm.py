"""Shared QEMU, OVMF, QMP, virtiofsd, swtpm and qcow2 helpers for LOCachy.

Used as a Python module by locachy-winmaint and locachy-compute, and via CLI
subcommands by shell launchers (locachy-app).
"""
from __future__ import annotations

import argparse
from contextlib import ExitStack
import fnmatch
import gettext
import json
import os
from pathlib import Path
import re
import shutil
import signal
import socket
import stat
import subprocess
import sys
import time
from typing import Iterable, Optional, Sequence, Union

sys.dont_write_bytecode = True
# python3 -I omits the script's directory: the shared package is beside this file
# (source tree) or in /usr/local/lib/locachy (installed).
sys.path[:0] = [d for d in (str(Path(__file__).resolve().parent), "/usr/local/lib/locachy") if d not in sys.path]
import locachy_config as config  # noqa: E402  (the one atomic writer)
import locachy_sys  # noqa: E402  (the one CLI error wrapper)

_ = gettext.gettext

HYPERV_CPU = (
    "host,hv-relaxed,hv-vapic,hv-spinlocks=0x1fff,hv-time,hv-vpindex,hv-synic,"
    "hv-stimer,hv-stimer-direct,hv-reset,hv-frequencies,hv-tlbflush,hv-ipi"
)
OVMF_FIRMWARE_DIRS = ("/etc/qemu/firmware", "/usr/share/qemu/firmware")
OVMF_CODE_CANDIDATES = (
    "/usr/share/edk2/x64/OVMF_CODE.secboot.4m.fd",
    "/usr/share/edk2/x64/OVMF_CODE.4m.fd",
    "/usr/share/edk2-ovmf/x64/OVMF_CODE.4m.fd",
    "/usr/share/OVMF/x64/OVMF_CODE.secboot.4m.fd",
    "/usr/share/OVMF/x64/OVMF_CODE.4m.fd",
    "/usr/share/edk2/x64/OVMF_CODE.fd",
)
OVMF_VARS_CANDIDATES = (
    "/usr/share/edk2/x64/OVMF_VARS.4m.fd",
    "/usr/share/edk2-ovmf/x64/OVMF_VARS.4m.fd",
    "/usr/share/OVMF/x64/OVMF_VARS.4m.fd",
    "/usr/share/edk2/x64/OVMF_VARS.fd",
)
VIRTIOFSD_CANDIDATES = ("/usr/lib/virtiofsd", "/usr/libexec/virtiofsd", "/usr/bin/virtiofsd")
_SOCK_PATH_RE = re.compile(r"/[A-Za-z0-9._/-]+")
_QEMU_HELP_CACHE: dict[tuple[str, str], list[str]] = {}
PathLike = Union[str, os.PathLike[str]]


def pick_first_existing(paths: Iterable[PathLike]) -> Optional[str]:
    """Return the first readable regular file in paths, or None."""
    return next((os.fspath(p) for p in paths if os.path.isfile(os.fspath(p)) and os.access(os.fspath(p), os.R_OK)),
                None)


def qemu_binary(explicit: Optional[str] = None) -> str:
    raw = (explicit or os.environ.get("LOCACHY_QEMU_BIN", "")).strip() or "qemu-system-x86_64"
    return shutil.which(raw) or raw


def qemu_help_lines(flag: str, qemu_bin: Optional[str] = None) -> list[str]:
    bin_path = qemu_binary(qemu_bin)
    key = (bin_path, flag)
    if key not in _QEMU_HELP_CACHE:
        try:
            res = subprocess.run([bin_path, flag, "help"], stdout=subprocess.PIPE,
                                 stderr=subprocess.STDOUT, text=True, timeout=30, check=False)
            _QEMU_HELP_CACHE[key] = res.stdout.splitlines()
        except (OSError, subprocess.SubprocessError):
            _QEMU_HELP_CACHE[key] = []
    return _QEMU_HELP_CACHE[key]


def q35_machine_type(qemu_bin: Optional[str] = None) -> Optional[str]:
    """The versioned machine that plain q35 aliases on this QEMU (e.g. pc-q35-11.1)."""
    for line in qemu_help_lines("-machine", qemu_bin=qemu_bin):
        m = re.match(r"\s*q35\s.*\(alias of (pc-q35-[0-9.]+)\)", line)
        if m:
            return m.group(1)
    return None


def qemu_device_names(qemu_bin: Optional[str] = None) -> set[str]:
    """Device names supported by this QEMU binary (`-device help`)."""
    return {m.group(1) for line in qemu_help_lines("-device", qemu_bin=qemu_bin)
            for m in [re.match(r'\s*name "([^"]+)"', line)] if m}


def choose_netdev(qemu_bin: Optional[str] = None) -> str:
    """Return 'passt' when passt is on PATH and QEMU supports it, else 'user'."""
    if shutil.which("passt") and "passt" in {ln.strip() for ln in qemu_help_lines("-netdev", qemu_bin=qemu_bin)}:
        return "passt"
    return "user"


def ovmf_from_firmware_descriptors(
    dirs: Optional[Sequence[PathLike]] = None,
    *,
    secure_boot: bool = True,
    qemu_bin: Optional[str] = None,
) -> tuple[Optional[str], Optional[str]]:
    """Discover an x86_64 UEFI OVMF (code, vars_template) pair from QEMU's
    firmware JSON descriptors (/etc/qemu/firmware, /usr/share/qemu/firmware)."""
    machine = q35_machine_type(qemu_bin=qemu_bin)
    if machine is None:
        return None, None
    by_name: dict[str, Path] = {}
    for d in (OVMF_FIRMWARE_DIRS if dirs is None else dirs):
        try:
            entries = sorted(Path(d).iterdir(), key=lambda p: p.name) if Path(d).is_dir() else []
        except OSError:
            continue
        for entry in entries:
            if entry.suffix == ".json" and entry.name not in by_name and entry.is_file():
                by_name[entry.name] = entry
    candidates: list[tuple[int, str, str, str]] = []
    for name in sorted(by_name):
        try:
            desc = json.loads(by_name[name].read_text(encoding="utf-8"))
        except (OSError, ValueError):
            continue
        if not isinstance(desc, dict) or not isinstance(desc.get("interface-types"), list) or "uefi" not in desc["interface-types"]:
            continue
        mapping = desc.get("mapping")
        if not isinstance(mapping, dict) or mapping.get("device") != "flash":
            continue
        exe, nvram = mapping.get("executable"), mapping.get("nvram-template")
        if not (isinstance(exe, dict) and isinstance(nvram, dict)):
            continue
        if exe.get("format", "raw") != "raw" or nvram.get("format", "raw") != "raw":
            continue
        code_path, vars_path = exe.get("filename"), nvram.get("filename")
        if not (isinstance(code_path, str) and isinstance(vars_path, str)
                and os.path.isfile(code_path) and os.path.isfile(vars_path)):
            continue
        targets = desc.get("targets")
        if not isinstance(targets, list) or not any(
            isinstance(t, dict) and t.get("architecture") == "x86_64"
            and isinstance(t.get("machines"), list)
            and any(isinstance(m, str) and fnmatch.fnmatchcase(machine, m) for m in t["machines"])
            for t in targets
        ):
            continue
        raw_features = desc.get("features")
        features = {f for f in raw_features if isinstance(f, str)} if isinstance(raw_features, list) else set()
        if any(f.startswith(("amd-sev", "intel-tdx")) or f == "stateless" for f in features):
            continue
        has_secboot, has_enrolled = "secure-boot" in features, "enrolled-keys" in features
        if not secure_boot and ("requires-smm" in features or has_secboot):
            continue
        rank = (0 if (has_secboot and has_enrolled) else (1 if has_secboot else 2)) if secure_boot else 0
        candidates.append((rank, name, code_path, vars_path))
    if not candidates:
        return None, None
    candidates.sort(key=lambda item: (item[0], item[1]))
    return candidates[0][2], candidates[0][3]


def find_ovmf_pair(
    *,
    secure_boot: bool = True,
    firmware_dirs: Optional[Sequence[PathLike]] = None,
    code_candidates: Optional[Sequence[str]] = None,
    vars_candidates: Optional[Sequence[str]] = None,
    prefer_descriptors: bool = True,
    qemu_bin: Optional[str] = None,
) -> tuple[Optional[str], Optional[str]]:
    """Discover an OVMF (code, vars_template) pair using QEMU firmware descriptors first."""
    if prefer_descriptors:
        code, vars_tpl = ovmf_from_firmware_descriptors(firmware_dirs, secure_boot=secure_boot, qemu_bin=qemu_bin)
        if code and vars_tpl:
            return code, vars_tpl
    if code_candidates is None:
        code_candidates = (OVMF_CODE_CANDIDATES if secure_boot
                           else tuple(p for p in OVMF_CODE_CANDIDATES if "secboot" not in os.path.basename(p)))
    return pick_first_existing(code_candidates), pick_first_existing(OVMF_VARS_CANDIDATES if vars_candidates is None else vars_candidates)


def ensure_ovmf_vars(state_dir: PathLike, template: PathLike,
                     *, filename: str = "ovmf-vars.fd", mode: int = 0o600) -> Path:
    """Copy OVMF VARS once without overwriting a concurrently created file."""
    dest = Path(state_dir) / filename
    try:
        if stat.S_ISREG(dest.lstat().st_mode):
            return dest
    except FileNotFoundError:
        try:
            config.atomic_write_bytes(dest, Path(template).read_bytes(), mode, exclusive=True)
            return dest
        except FileExistsError:
            if stat.S_ISREG(dest.lstat().st_mode):
                return dest
    raise ValueError(_("OVMF variables are not a regular file: {path}").format(path=dest))


def validate_sock_path(path: PathLike, label: str = "socket") -> str:
    """Validate an AF_UNIX socket path safe for QEMU -qmp/-chardev (no commas, <=100 bytes)."""
    s = os.fspath(path)
    if not os.path.isabs(s) or not _SOCK_PATH_RE.fullmatch(s) or len(s) > 100:
        raise ValueError(f"invalid {label} path {s!r}: absolute, [A-Za-z0-9._/-], at most 100 bytes")
    return s


def qmp_command(sock_path: PathLike, command: str, arguments: Optional[dict] = None, timeout: float = 5.0):
    """Send one QMP command (greeting -> qmp_capabilities -> command) and return its 'return' value."""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(float(timeout))
        s.connect(os.fspath(sock_path))
        buf = b""

        def next_msg():
            nonlocal buf
            while b"\n" not in buf:
                chunk = s.recv(4096)
                if not chunk:
                    raise RuntimeError("QMP closed the connection")
                buf += chunk
            line, buf = buf.split(b"\n", 1)
            return json.loads(line.decode("utf-8"))

        if "QMP" not in next_msg():
            raise RuntimeError("unexpected QMP greeting")
        req: dict = {"execute": command, **({"arguments": arguments} if arguments is not None else {})}
        for payload, what in ((b'{"execute":"qmp_capabilities"}\n', "capabilities"),
                              ((json.dumps(req) + "\n").encode("utf-8"), command)):
            s.sendall(payload)
            while True:
                msg = next_msg()
                if "return" in msg:
                    break
                if "error" in msg:
                    raise RuntimeError(f"QMP capabilities rejected: {msg['error']}" if what == "capabilities"
                                       else f"QMP {command} failed: {msg['error']}")
        return msg["return"]


def qmp_is_listening(sock_path: PathLike, timeout: float = 1.0) -> bool:
    """Return True if a QMP monitor is still listening on sock_path."""
    p = Path(os.fspath(sock_path))
    if not p.exists():
        return False
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(float(timeout))
            s.connect(str(p))
        return True
    except (FileNotFoundError, ConnectionRefusedError):
        return False
    except OSError:
        return True


def qmp_shutdown(
    sock_path: PathLike,
    *,
    wait_s: float = 15.0,
    quit_after: bool = True,
    powerdown_only: bool = False,
    timeout: float = 5.0,
) -> None:
    """Cleanly shut down a QEMU instance via QMP (system_powerdown -> wait -> optional quit)."""
    sock = Path(os.fspath(sock_path))
    if not sock.exists():
        return
    try:
        qmp_command(sock, "system_powerdown", timeout=timeout)
    except (OSError, RuntimeError, ValueError) as exc:
        if not powerdown_only and not sock.exists():
            return
        raise RuntimeError(f"QMP system_powerdown failed on {sock}: {exc}") from None
    if powerdown_only:
        return
    deadline = time.monotonic() + float(wait_s)
    while sock.exists() and time.monotonic() < deadline:
        time.sleep(0.2)
    if not sock.exists():
        return
    if quit_after:
        quit_err: Optional[Exception] = None
        try:
            qmp_command(sock, "quit", timeout=timeout)
        except (OSError, RuntimeError, ValueError) as exc:
            quit_err = exc
        quit_deadline = time.monotonic() + min(float(timeout), 5.0)
        while qmp_is_listening(sock) and time.monotonic() < quit_deadline:
            time.sleep(0.1)
        if not qmp_is_listening(sock):
            return
        if quit_err is not None:
            raise RuntimeError(f"QMP quit failed on {sock}: {quit_err}") from None
        raise RuntimeError(f"QEMU did not exit after QMP quit ({sock} is still active)")
    if qmp_is_listening(sock):
        raise RuntimeError(f"QEMU did not exit within {wait_s}s after QMP system_powerdown ({sock} is still active)")


def vm_freeze_qmp(sock_path: PathLike, timeout: float = 5.0) -> None:
    """Pause guest CPUs via QMP stop."""
    qmp_command(sock_path, "stop", timeout=timeout)


def vm_resume_qmp(sock_path: PathLike, timeout: float = 5.0) -> None:
    """Resume guest CPUs via QMP cont."""
    qmp_command(sock_path, "cont", timeout=timeout)


def find_virtiofsd(*, missing_msg: Optional[str] = None) -> str:
    """Locate virtiofsd: LOCACHY_VIRTIOFSD, then PATH, then standard install paths."""
    override = os.environ.get("LOCACHY_VIRTIOFSD", "").strip()
    if override:
        found = override if (os.path.isfile(override) and os.access(override, os.X_OK)) else shutil.which(override)
        if not found:
            raise RuntimeError(f"LOCACHY_VIRTIOFSD is not executable: {override!r}")
        return found
    found = shutil.which("virtiofsd") or next(
        (c for c in VIRTIOFSD_CANDIDATES if os.path.isfile(c) and os.access(c, os.X_OK)), None)
    if found:
        return found
    raise RuntimeError(missing_msg or "virtiofsd is required for VM shares (install the virtiofsd package)")


def virtiofsd_argv(host_dir: PathLike, sock_path: PathLike, *, binary: Optional[str] = None,
                   readonly: bool = False, sandbox: Optional[str] = None, cache: str = "auto") -> list[str]:
    """Build Rust virtiofsd command line (validating socket path and sandbox mode)."""
    vfs_bin = binary or find_virtiofsd()
    sock = validate_sock_path(sock_path, "virtiofs socket")
    sb = (sandbox if sandbox is not None else os.environ.get("LOCACHY_VIRTIOFSD_SANDBOX", "namespace")).strip() or "namespace"
    if sb not in ("namespace", "chroot", "none"):
        raise ValueError(f"invalid LOCACHY_VIRTIOFSD_SANDBOX: {sb!r}")
    return [vfs_bin, f"--socket-path={sock}", f"--shared-dir={os.fspath(host_dir)}", f"--sandbox={sb}",
            f"--cache={cache}", *(["--readonly"] if readonly else [])]


def swtpm_argv(state_dir: PathLike, sock_path: PathLike, *, binary: Optional[str] = None) -> list[str]:
    exe = binary or os.environ.get("LOCACHY_SWTPM", "").strip() or "swtpm"
    return [exe, "socket", "--tpm2", "--tpmstate", f"dir={os.fspath(state_dir)}", "--ctrl", f"type=unixio,path={os.fspath(sock_path)}"]


def _pid_gone(pid: Optional[int]) -> bool:
    """True once pid has exited or is a zombie (None: no pid to watch)."""
    if pid is None:
        return False
    try:
        fields = Path(f"/proc/{pid}/stat").read_text(encoding="ascii", errors="replace").rsplit(")", 1)[1].split()
        return bool(fields) and fields[0] in ("Z", "X")
    except FileNotFoundError:
        return True
    except OSError:
        pass
    try:
        os.kill(pid, 0)
        return False
    except ProcessLookupError:
        return True
    except PermissionError:
        return False


def wait_socket(sock_path: PathLike, proc: Optional[subprocess.Popen] = None,
                *, pid: Optional[int] = None, timeout: float = 5.0, poll_interval: float = 0.05,
                require_socket_mode: bool = False, label: str = "helper",
                log_fd: Optional[int] = None, checkpoint=None) -> None:
    """Wait until sock_path appears, raising if the owning process exits early or times out
    (quoting the start of log_fd, the helper's open log, when given)."""
    p = Path(os.fspath(sock_path))
    deadline = time.monotonic() + float(timeout)
    while True:
        if checkpoint is not None:
            checkpoint()
        try:
            st = os.lstat(p)
            if not require_socket_mode or stat.S_ISSOCK(st.st_mode):
                return
        except OSError:
            pass
        exited = proc is not None and proc.poll() is not None
        if not exited and _pid_gone(pid):
            raise RuntimeError(f"{label} ended before it made {p}")
        if exited or time.monotonic() >= deadline:
            try:
                err = os.pread(log_fd, 65536, 0).decode("utf-8", "replace").strip() if log_fd is not None else ""
            except OSError:
                err = ""
            raise RuntimeError(f"{label} exited ({proc.returncode})" + (f": {err}" if err else "") if exited
                               else f"{label} socket did not appear: {p}" + (f" ({err})" if err else ""))
        time.sleep(poll_interval)


def stop_processes(
    procs_or_pidfile: Union[PathLike, Sequence[Union[subprocess.Popen, int, None]]],
    *,
    grace: float = 2.0,
) -> None:
    """Terminate Popen/int PIDs or PIDs listed in a pidfile (SIGTERM -> grace -> SIGKILL), unlinking any pidfile."""
    procs: list[subprocess.Popen] = []
    pids: list[int] = []
    pidfile = Path(os.fspath(procs_or_pidfile)) if isinstance(procs_or_pidfile, (str, os.PathLike)) else None
    if pidfile is not None:
        try:
            for line in pidfile.read_text(encoding="utf-8", errors="replace").splitlines():
                tok = line.strip().split(None, 1)
                if tok and tok[0].isdigit() and int(tok[0]) > 0:
                    pids.append(int(tok[0]))
        except OSError:
            pass
    else:
        for item in procs_or_pidfile:
            if isinstance(item, subprocess.Popen) and item.poll() is None:
                procs.append(item)
            elif isinstance(item, int) and item > 0:
                pids.append(item)
    for target in (*procs, *pids):
        try:
            target.terminate() if isinstance(target, subprocess.Popen) else os.kill(target, signal.SIGTERM)
        except OSError:
            pass
    deadline = time.monotonic() + max(0.0, float(grace))
    for proc in procs:
        try:
            proc.wait(timeout=max(0.0, deadline - time.monotonic()))
        except subprocess.TimeoutExpired:
            try:
                proc.kill()
                proc.wait(timeout=2.0)
            except (OSError, subprocess.TimeoutExpired):
                pass
    live = [pid for pid in pids if not _pid_gone(pid)]
    while live and time.monotonic() < deadline:
        time.sleep(0.05)
        live = [pid for pid in live if not _pid_gone(pid)]
    for pid in live:
        try:
            os.kill(pid, signal.SIGKILL)
        except OSError:
            pass
    if pidfile is not None:
        try:
            pidfile.unlink(missing_ok=True)
        except OSError:
            pass


def stop_helpers(procs: Sequence[subprocess.Popen], sock_paths: Sequence[PathLike] = (),
                 *, timeout: float = 5.0) -> None:
    """Terminate helper subprocesses (SIGTERM -> wait -> SIGKILL) and unlink their sockets."""
    stop_processes(procs, grace=timeout)
    for sp in sock_paths:
        if sp is not None:
            try:
                Path(os.fspath(sp)).unlink(missing_ok=True)
            except OSError:
                pass


def virtiofs_endpoints(shares: Sequence[dict], run_dir: PathLike, prefix: str) -> list[tuple[str, str]]:
    """Pair each share tag with its validated socket name, in launch order."""
    return [(share["tag"], validate_sock_path(Path(run_dir) / f"{prefix}-{idx}.sock", "virtiofs socket"))
            for idx, share in enumerate(shares)]


def start_virtiofs_daemons(shares: Sequence[dict], sock_paths: Sequence[PathLike],
                           log_dir: int, *, binary: Optional[str] = None,
                           prefix: Sequence[str] = (), sandbox: Optional[str] = None,
                           detach: bool = False, timeout: float = 5.0,
                           checkpoint=None) -> tuple[list[subprocess.Popen], list[Path]]:
    """Spawn one virtiofsd per share, wait for each socket, and clean up on failure.

    Daemon N writes virtiofsd-N.log through log_dir, the caller's validated
    directory fd. The name is removed and the log made afresh (O_EXCL, no-follow),
    so an entry another uid that
    may write the directory put there is refused, never followed or truncated.
    prefix goes before each virtiofsd argv: a command that sets the daemon up and
    execs the rest in the same process (locachy-compute's _enter-cgroup, which
    moves it into the VM's cgroup, and setpriv to the VM's uid), so the pid waited
    on is the daemon's. No preexec_fn runs: a caller with threads must run no
    Python between fork and exec."""
    if not shares:
        return [], []
    vfs_bin = binary or find_virtiofsd()
    procs: list[subprocess.Popen] = []
    socks: list[Path] = []
    try:
        for idx, (share, raw_sock) in enumerate(zip(shares, sock_paths, strict=True)):
            if checkpoint is not None:
                checkpoint()
            sock_path = Path(validate_sock_path(raw_sock, "virtiofs socket"))
            try:
                os.unlink(sock_path.name, dir_fd=log_dir)
            except FileNotFoundError:
                pass
            argv = virtiofsd_argv(share["host"], sock_path, binary=vfs_bin,
                                  readonly=share.get("mode") == "ro", sandbox=sandbox)
            log = f"virtiofsd-{idx}.log"
            try:
                try:
                    os.unlink(log, dir_fd=log_dir)
                except FileNotFoundError:
                    pass
                log_fd = os.open(log, os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC, 0o644,
                                 dir_fd=log_dir)
            except OSError as exc:
                raise RuntimeError(f"cannot make {log} afresh for the virtiofsd of {share['tag']!r}: "
                                   f"{exc.strerror or exc} (an entry put there meanwhile is refused)") from exc
            try:
                proc = subprocess.Popen([*prefix, *argv], stdin=subprocess.DEVNULL, stdout=log_fd,
                                        stderr=subprocess.STDOUT, start_new_session=detach)
                procs.append(proc)
                socks.append(sock_path)
                wait_socket(sock_path, proc=proc, timeout=timeout, label=f"virtiofsd for {share['tag']!r}",
                            log_fd=log_fd, checkpoint=checkpoint)
            finally:
                os.close(log_fd)
        return procs, socks
    except BaseException:
        stop_helpers(procs, socks, timeout=2.0)
        raise


class VMSession:
    """Signal and child state for one launch. Ownership transfers only after readiness."""

    def __init__(self):
        self.qemu = None
        self.pending_signal = None
        self.cleaning = False

    def forward_stop(self, signum, _frame):
        if self.cleaning:
            return
        if self.qemu is None:
            self.pending_signal = signum
        elif self.qemu.poll() is None:
            try:
                self.qemu.send_signal(signal.SIGTERM)
            except OSError:
                pass

    def checkpoint(self):
        if self.pending_signal is not None:
            raise SystemExit(128 + self.pending_signal)


def run_vm_session(argv, *, shares=(), share_sockets=(), run_fd=None, prefix=(),
                   virtiofs_binary=None, sandbox=None, tpm=None, tpm_binary=None,
                   tpm_timeout=5.0, tpm_require_socket_mode=True, helper_error=None,
                   signals=(signal.SIGTERM, signal.SIGINT), signals_after_helpers=False,
                   cleanup_paths=(), qemu_options=None, on_helpers=None, on_start=None,
                   ready=None, detach=False, abort_on_signal=False,
                   qemu_grace=0.0, helper_grace=5.0):
    """Start helpers and QEMU with the caller's identity/cgroup prefix.

    argv is a sequence or a no-argument builder called after virtiofs startup.
    share_sockets are paths (not tag/path pairs); helpers log through the
    borrowed, validated run_fd. tpm is an optional (state directory, socket).
    on_helpers(list) runs before QEMU, on_start(qemu) after spawn, and
    ready(qemu, helpers) may wait for QMP or apply a caller's readiness policy.
    A foreground launch returns QEMU's shell status. A detached launch must
    supply ready and returns (qemu, helpers) for the caller to own and reap.
    qemu_options are Popen kwargs, e.g. inherited lock fds or log streams;
    cleanup_paths belong to the caller's VM, not to another process/session.
    """
    if shares and run_fd is None:
        raise ValueError(_("virtiofs shares require a validated run directory descriptor"))
    if detach and ready is None:
        raise ValueError(_("a detached VM requires a readiness check"))
    session = VMSession()
    helpers, sockets = [], []
    keep = False
    checkpoint = session.checkpoint if abort_on_signal and not detach else None

    def _install_signals(sig_stack):
        for sig in signals:
            sig_stack.callback(signal.signal, sig, signal.signal(sig, session.forward_stop))

    with ExitStack() as sig_stack:
        if not detach and not signals_after_helpers:
            _install_signals(sig_stack)
        try:
            if shares:
                try:
                    helpers, sockets = start_virtiofs_daemons(
                        shares, share_sockets, run_fd, binary=virtiofs_binary,
                        prefix=prefix, sandbox=sandbox, detach=detach, checkpoint=checkpoint,
                    )
                except (RuntimeError, ValueError) as exc:
                    if helper_error is not None:
                        raise helper_error(str(exc)) from exc
                    raise
            cmd = argv() if callable(argv) else argv
            if checkpoint is not None:
                checkpoint()
            if tpm is not None:
                try:
                    state_dir, tpm_socket = tpm
                    Path(state_dir).mkdir(mode=0o700, exist_ok=True)
                    tpm_socket = Path(validate_sock_path(tpm_socket, "swtpm socket"))
                    tpm_socket.unlink(missing_ok=True)
                    sockets.append(tpm_socket)
                    proc = subprocess.Popen([*prefix, *swtpm_argv(state_dir, tpm_socket, binary=tpm_binary)],
                                            stdin=subprocess.DEVNULL, start_new_session=detach)
                    helpers.append(proc)
                    wait_socket(tpm_socket, proc=proc, timeout=tpm_timeout,
                                require_socket_mode=tpm_require_socket_mode,
                                label="swtpm", checkpoint=checkpoint)
                except (RuntimeError, ValueError) as exc:
                    if helper_error is not None:
                        raise helper_error(str(exc)) from exc
                    raise
            if on_helpers is not None:
                on_helpers(helpers)
            if checkpoint is not None:
                checkpoint()
            if not detach and signals_after_helpers:
                _install_signals(sig_stack)
            options = dict(qemu_options() if callable(qemu_options) else (qemu_options or {}))
            if detach:
                options.setdefault("start_new_session", True)
            qemu = session.qemu = subprocess.Popen([*prefix, *cmd], **options)
            if on_start is not None:
                on_start(qemu)
            if session.pending_signal is not None:
                session.forward_stop(session.pending_signal, None)
            if ready is not None:
                ready(qemu, helpers)
            if detach:
                keep = True
                return qemu, helpers
            status = qemu.wait()
            return status if status >= 0 else 128 - status
        finally:
            session.cleaning = True
            if not keep:
                try:
                    qemu = session.qemu
                    if qemu is not None and qemu.poll() is None:
                        if qemu_grace > 0:
                            stop_processes([qemu], grace=qemu_grace)
                        else:
                            qemu.kill()
                            qemu.wait()
                finally:
                    stop_helpers(helpers, [*sockets, *cleanup_paths], timeout=helper_grace)


def detect_disk_format(path: PathLike, *, allowed: Sequence[str] = ("raw", "qcow2"),
                       prefix: Sequence[str] = ()) -> str:
    """Detect disk image format via `qemu-img info --output=json` (run under prefix, as
    create_qcow2_overlay's qemu-img)."""
    qemu_img = shutil.which("qemu-img")
    if not qemu_img:
        raise RuntimeError("qemu-img is required")
    res = subprocess.run([*prefix, qemu_img, "info", "--output=json", os.fspath(path)],
                         capture_output=True, text=True, timeout=30, check=False)
    try:
        if res.returncode != 0:
            raise ValueError
        fmt = json.loads(res.stdout)["format"]
    except (ValueError, KeyError, TypeError) as exc:
        raise RuntimeError(f"not an image qemu-img can read: {path}") from exc
    if allowed and fmt not in allowed:
        raise RuntimeError(f"has format {fmt}: only {' and '.join(allowed)} are taken")
    return str(fmt)


def create_qcow2_overlay(base_disk: PathLike, overlay: PathLike, *, dir_fd: Optional[int] = None,
                         backing_format: Optional[str] = None, replace: bool = False,
                         prefix: Sequence[str] = ()) -> Path:
    """Create a qcow2 copy-on-write overlay backed by base_disk (an absolute path).

    overlay is a path, or with dir_fd a file name in that open directory (the
    caller keeps it open). An entry already there is kept and returned, unless
    replace removes it by name. The overlay is made O_CREAT|O_EXCL|O_NOFOLLOW
    through the directory's fd, 0600, and given to the directory's owner when root
    makes it; qemu-img writes it through that fd (/proc/self/fd/N), so nothing in
    the directory is resolved by name again and an entry put there meanwhile is
    refused, never followed. qemu-img runs under prefix, a command that execs the
    rest in the same process (setpriv to the directory's owner), so base_disk, its
    backing chain and the format probe (when backing_format is not given) are
    opened with that uid's rights."""
    qemu_img = shutil.which("qemu-img")
    if not qemu_img:
        raise RuntimeError("qemu-img is required for qcow2 overlays")
    if not os.path.isabs(base_disk):
        # qemu-img looks a relative backing file up beside the overlay, which /proc/self/fd/N does not name.
        raise RuntimeError(f"the backing disk of a qcow2 overlay must be an absolute path: {os.fspath(base_disk)}")
    out = Path(os.fspath(overlay))
    dfd = dir_fd if dir_fd is not None else os.open(out.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        if not replace:
            try:
                os.stat(out.name, dir_fd=dfd, follow_symlinks=False)
                return out
            except FileNotFoundError:
                pass
        fmt = backing_format or detect_disk_format(base_disk, prefix=prefix)
        try:
            if replace:
                try:
                    os.unlink(out.name, dir_fd=dfd)
                except FileNotFoundError:
                    pass
            fd = os.open(out.name, os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600,
                         dir_fd=dfd)
        except OSError as exc:
            raise RuntimeError(f"cannot make {out} afresh: {exc.strerror or exc} (an entry put there meanwhile "
                               "is refused, never followed)") from exc
        try:
            if os.geteuid() == 0:
                os.fchown(fd, os.fstat(dfd).st_uid, -1)
            proc = subprocess.run([*prefix, qemu_img, "create", "-f", "qcow2", "-F", fmt, "-b", os.fspath(base_disk),
                                   f"/proc/self/fd/{fd}"], pass_fds=(fd,), capture_output=True, text=True,
                                  timeout=30, check=False)
            if proc.returncode != 0:
                raise RuntimeError(f"qemu-img overlay creation failed: {proc.stderr.strip()}")
        except BaseException:
            try:  # the empty file is no overlay: removed while the name is still it, so a retry makes one
                if os.path.samestat(os.fstat(fd), os.stat(out.name, dir_fd=dfd, follow_symlinks=False)):
                    os.unlink(out.name, dir_fd=dfd)
            except OSError:
                pass
            raise
        finally:
            os.close(fd)
    finally:
        if dir_fd is None:
            os.close(dfd)
    return out


def disk_is_blank(path: PathLike, fmt: str) -> bool:
    """True when `qemu-img map` reports no non-zero data extents on path."""
    try:
        out = subprocess.run(["qemu-img", "map", "--output=json", "-f", fmt, os.fspath(path)],
                             check=True, capture_output=True, text=True, timeout=30).stdout
        data = [e for e in json.loads(out) if e.get("data") and not e.get("zero")]
    except (OSError, subprocess.SubprocessError, ValueError):
        return False
    if not data:
        return True
    if fmt != "raw" or sum(e["length"] for e in data) > (1 << 20):
        return False
    try:
        with open(path, "rb") as f:
            for e in data:
                f.seek(e.get("offset", e["start"]))
                if f.read(e["length"]).strip(b"\0"):
                    return False
    except OSError:
        return False
    return True


def vm_name_tag(prefix: str, name: str = "") -> str:
    """Canonical QEMU -name window tag matching base/open.c open_window_matches."""
    return f"{prefix}[{name}]" if name else prefix


def qemu_head(qemu: str, tag: str, *, cpu: str, cpus: int, memory_mib: int, accel: Optional[str] = None,
              smm: bool = False, shared_mem: bool = False, enable_kvm: bool = False,
              memfd: Optional[bool] = None) -> list[str]:
    """[qemu -name TAG [-enable-kvm] -machine q35[,accel][,smm=on][,memory-backend=mem] -cpu -smp -m],
    then the shared memfd RAM virtiofs needs (memfd: default shared_mem; False when it comes later)."""
    machine = ("q35" + (f",accel={accel}" if accel else "") + (",smm=on" if smm else "")
               + (",memory-backend=mem" if shared_mem else ""))
    argv = [qemu, "-name", tag, *(["-enable-kvm"] if enable_kvm else []), "-machine", machine,
            "-cpu", cpu, "-smp", str(int(cpus)), "-m", str(int(memory_mib))]
    if shared_mem if memfd is None else memfd:
        argv += ["-object", f"memory-backend-memfd,id=mem,size={int(memory_mib)}M,share=on"]
    return argv


def qemu_disk_args(path: str, fmt: str, *, bus: str = "virtio", aio: str = "io_uring",
                   drive_id: str = "hd0", iothread_id: str = "io0", serial: Optional[str] = None,
                   discard_drive: bool = True, discard_device: bool = False) -> list[str]:
    """Standard disk drive + controller arguments (virtio-blk + iothread + io_uring by default)."""
    drive = f"file={path},format={fmt},if=none,id={drive_id},cache=none,aio={aio}" + (",discard=unmap" if discard_drive else "")
    if bus == "virtio":
        dev = f"virtio-blk-pci,drive={drive_id},iothread={iothread_id}" + (",discard=on" if discard_device else "") + (f",serial={serial}" if serial else "")
        return ["-object", f"iothread,id={iothread_id}", "-drive", drive, "-device", dev]
    if bus == "nvme":
        return ["-drive", drive, "-device", f"nvme,drive={drive_id}" + (f",serial={serial}" if serial else "")]
    if bus == "sata":
        return ["-drive", drive, "-device", f"ide-hd,drive={drive_id},bus=ide.0"]
    raise ValueError(f"unknown disk bus {bus!r}")


def qemu_virtiofs_args(share_sockets: Sequence[tuple[str, str]], *, queue_size: int = 1024) -> list[str]:
    return [a for idx, (tag, sock) in enumerate(share_sockets)
            for a in ("-chardev", f"socket,id=vfs{idx},path={sock}",
                      "-device", f"vhost-user-fs-pci,queue-size={queue_size},chardev=vfs{idx},tag={tag}")]


def qemu_qmp_args(qmp_sock: PathLike) -> list[str]:
    return ["-qmp", f"unix:{os.fspath(qmp_sock)},server=on,wait=off"]


def qemu_gtk_display(spec: str) -> str:
    """Apply Wayland gl=off and window-close=off to GTK display specs."""
    if spec != "gtk" and not spec.startswith("gtk,"):
        return spec
    if spec == "gtk" and os.environ.get("WAYLAND_DISPLAY"):
        spec = "gtk,gl=off"
    return spec if "window-close=" in spec else spec + ",window-close=off"


def build_vm_argv(
    name: str, *, tag_prefix: str = "locachy-vm", qemu: Optional[str] = None,
    os_kind: str = "linux", memory_mib: int = 4096, cpus: int = 4,
    disk_path: str, disk_fmt: str = "raw", disk_bus: str = "virtio",
    disk_drive_id: str = "hd0", disk_serial: Optional[str] = None,
    discard_drive: bool = True, discard_device: bool = False, aio: str = "io_uring",
    ovmf_code: Optional[str] = None, ovmf_vars: Optional[str] = None,
    uefi: bool = False, smm: Optional[bool] = None, state_dir: Optional[str] = None,
    iso: Optional[str] = None, iso_bus: str = "ide.1", iso_boot: bool = True,
    virtio_iso: Optional[str] = None, virtio_bus: str = "ide.2",
    seed: Optional[str] = None, seed_id: str = "drv0",
    display: str = "none", vnc: Optional[str] = None, gpu: str = "2d",
    net: str = "none", nic: str = "virtio", ssh_port: Optional[int] = None,
    audio: bool = False, rng: bool = False,
    serial_stdio: bool = False, serial_sock: Optional[str] = None,
    tpm_sock: Optional[str] = None,
    share_sockets: Sequence[tuple[str, str]] = (),
    qmp_sock: Optional[str] = None, sandbox: bool = False,
    enable_kvm: Optional[bool] = None,
    iothread_id: str = "io0", monitor_sock: Optional[str] = None,
    cloud_init: Optional[str] = None,
    display_gl: bool = True,
) -> list[str]:
    """Canonical QEMU argv builder for all LOCachy VMs (custom, winmaint, compute)."""
    if disk_bus not in ("virtio", "nvme", "sata"):
        raise ValueError(f"unknown disk bus {disk_bus!r}")
    if nic not in ("virtio", "e1000e"):
        raise ValueError(f"unknown NIC {nic!r}")
    if net not in ("none", "user", "passt"):
        raise ValueError(f"unknown netdev {net!r}")
    if gpu not in ("2d", "virtio-vga", "gl", "std"):
        raise ValueError(f"unknown GPU {gpu!r}")

    qemu_bin = qemu or qemu_binary()
    kvm = os.access("/dev/kvm", os.R_OK | os.W_OK) if enable_kvm is None else bool(enable_kvm)
    use_uefi = bool(uefi or (ovmf_code and ovmf_vars))
    use_smm = (os_kind == "windows" and use_uefi) if smm is None else bool(smm)
    cpu = (HYPERV_CPU if os_kind == "windows" else "host") if kvm else "max"

    argv = qemu_head(
        qemu_bin, vm_name_tag(tag_prefix, name), cpu=cpu, cpus=cpus, memory_mib=memory_mib,
        accel=None if enable_kvm is True else ("kvm" if kvm else "tcg"),
        smm=use_smm, shared_mem=bool(share_sockets), enable_kvm=(enable_kvm is True),
    )

    if ovmf_code and ovmf_vars:
        argv += ["-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={ovmf_code}",
                 "-drive", f"if=pflash,format=raw,unit=1,file={ovmf_vars}"]
    elif uefi:
        if not state_dir:
            raise ValueError("state_dir is required when uefi=True")
        code, vars_tpl = find_ovmf_pair(secure_boot=(os_kind == "windows"), qemu_bin=qemu_bin)
        if not code or not vars_tpl:
            raise RuntimeError('UEFI requested (vm_uefi="1") but OVMF firmware is not installed')
        argv += ["-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={code}",
                 "-drive", f"if=pflash,format=raw,unit=1,file={prepare_ovmf_vars(state_dir, vars_tpl)}"]

    if sandbox:
        argv += ["-sandbox", "on,obsolete=deny,elevateprivileges=deny,"
                 f"spawn={'allow' if net == 'passt' else 'deny'},resourcecontrol=deny"]

    argv += qemu_disk_args(
        disk_path, disk_fmt, bus=disk_bus, aio=aio, drive_id=disk_drive_id,
        iothread_id=iothread_id, serial=disk_serial,
        discard_drive=discard_drive, discard_device=discard_device,
    )
    if rng:
        argv += ["-object", "rng-builtin,id=rng0", "-device", "virtio-rng-pci,rng=rng0"]
    for media_path, drive_id, ide_bus, boot in ((iso, "cd0", iso_bus, iso_boot), (virtio_iso, "cd1", virtio_bus, False)):
        if media_path:
            argv += ["-drive", f"file={media_path},media=cdrom,readonly=on,if=none,id={drive_id}",
                     "-device", f"ide-cd,drive={drive_id},bus={ide_bus}" + (",bootindex=1" if boot else "")]
    if cloud_init:
        argv += ["-drive", f"file={cloud_init},format=raw,media=cdrom,readonly=on"]

    has_window = bool(vnc) or display != "none"
    if gpu == "virtio-vga":
        argv += ["-vga", "none", "-device", "virtio-vga"]
    elif has_window and gpu != "std":
        argv += ["-device", "virtio-vga-gl" if gpu == "gl" else "virtio-vga"]

    if has_window or seed or rng:
        argv += ["-device", "qemu-xhci,id=xhci"]
    if has_window or rng:
        argv += ["-device", "usb-tablet,bus=xhci.0"]
    if seed:
        argv += ["-drive", f"file={seed},format=raw,readonly=on,if=none,id={seed_id}",
                 "-device", f"usb-storage,drive={seed_id},bus=xhci.0,removable=on"]

    if vnc:
        argv += ["-display", "none", "-vnc", vnc]
    elif display == "none":
        argv += ["-display", "none"]
    elif display in ("gtk", "sdl") and gpu in ("2d", "gl"):
        gl_opt = f",gl={'on' if gpu == 'gl' else 'off'}" if display_gl else ""
        argv += ["-display", f"{display}{gl_opt},window-close=off"]
    elif display.startswith("gtk"):
        argv += ["-display", qemu_gtk_display(display)]
    else:
        argv += ["-display", display]

    if serial_stdio:
        argv += ["-serial", "mon:stdio"]
    if serial_sock:
        argv += ["-chardev", f"socket,id=ser0,path={validate_sock_path(serial_sock, 'serial socket')},server=on,wait=off",
                 "-serial", "chardev:ser0"]
    if monitor_sock:
        argv += ["-monitor", f"unix:{validate_sock_path(monitor_sock, 'monitor socket')},server=on,wait=off"]
    if qmp_sock:
        argv += qemu_qmp_args(validate_sock_path(qmp_sock, "QMP socket"))

    nic_model = "e1000e" if nic == "e1000e" else "virtio-net-pci"
    if net == "none":
        argv += ["-nic", "none"]
    elif net == "passt":
        argv += ["-netdev", "passt,id=net0", "-device", f"{nic_model},netdev=net0"]
    else:
        if ssh_port is not None and int(ssh_port) > 0:
            port = int(ssh_port)
            if port < 1024 or port > 65535:
                raise ValueError(f"invalid VM ssh_port: {port}")
            argv += ["-nic", f"user,model={nic_model},hostfwd=tcp:127.0.0.1:{port}-:22"]
        elif rng:
            argv += ["-netdev", "user,id=net0", "-device", f"{nic_model},netdev=net0"]
        else:
            argv += ["-nic", f"user,model={nic_model}"]

    if audio:
        argv += ["-audiodev", "pa,id=snd0", "-device", "ich9-intel-hda", "-device", "hda-duplex,audiodev=snd0"]
    if tpm_sock:
        argv += ["-chardev", f"socket,id=chrtpm,path={tpm_sock}",
                 "-tpmdev", "emulator,id=tpm0,chardev=chrtpm", "-device", "tpm-tis,tpmdev=tpm0"]
    if share_sockets:
        argv += qemu_virtiofs_args(share_sockets)
    return argv


def _run_subcommand(args: argparse.Namespace) -> int:
    """One CLI subcommand; NUL-separated argv for the *-argv ones (read by locachy-app)."""
    out: Optional[list[str]] = None
    if args.cmd == "qmp":
        qmp_command(args.sock, args.command, timeout=args.timeout)
    elif args.cmd == "qmp-shutdown":
        qmp_shutdown(args.sock, wait_s=args.wait, quit_after=args.quit_after,
                     powerdown_only=args.powerdown_only, timeout=args.timeout)
    elif args.cmd == "helpers-stop":
        if args.pid_file:
            stop_processes(args.pid_file, grace=args.grace)
        if args.pids:
            stop_processes(args.pids, grace=args.grace)
        for sp in args.unlink:
            try:
                Path(sp).unlink(missing_ok=True)
            except OSError:
                pass
    elif args.cmd == "ovmf-pair":
        code, vars_tpl = find_ovmf_pair(secure_boot=args.secure_boot, qemu_bin=args.qemu_bin)
        if not code or not vars_tpl:
            raise RuntimeError("OVMF firmware is not installed")
        sys.stdout.write(f"{code}\n{prepare_ovmf_vars(args.state_dir, vars_tpl)}\n")
    elif args.cmd == "find-virtiofsd":
        sys.stdout.write(find_virtiofsd() + "\n")
    elif args.cmd == "virtiofsd-argv":
        out = virtiofsd_argv(args.host_dir, args.sock, readonly=args.readonly)
    elif args.cmd == "swtpm-argv":
        out = swtpm_argv(args.state_dir, args.sock)
    elif args.cmd == "wait-socket":
        wait_socket(args.sock, pid=args.pid, timeout=args.timeout, require_socket_mode=True, label=args.label)
    elif args.cmd == "disk-format":
        sys.stdout.write(detect_disk_format(args.path) + "\n")
    elif args.cmd == "qcow2-overlay":
        sys.stdout.write(f"{create_qcow2_overlay(args.base, args.overlay, backing_format=args.backing_format, replace=args.replace)}\n")
    elif args.cmd == "disk-blank":
        return 0 if disk_is_blank(args.path, args.format) else 1
    else:  # custom-argv
        out = build_vm_argv(
            args.name, qemu=args.qemu, os_kind=args.os_kind, memory_mib=args.memory, cpus=args.cpus,
            display=args.display, gpu=args.gpu, disk_path=args.disk_path, disk_fmt=args.disk_fmt,
            disk_bus=args.disk_bus, disk_serial=f"locachy-{args.name}" if args.disk_bus == "nvme" else None,
            qmp_sock=args.qmp_sock, net="user" if args.want_net else "none", nic=args.nic,
            uefi=args.uefi, state_dir=args.state_dir, iso=args.iso or None, iso_boot=not args.no_iso_boot,
            virtio_iso=args.virtio_iso or None, seed=args.seed or None, audio=args.audio,
            tpm_sock=args.tpm_sock or None,
            share_sockets=[("home", args.vfs_sock)] if args.vfs_sock else (),
        )
    if out is not None:
        sys.stdout.buffer.write(b"".join(a.encode("utf-8") + b"\0" for a in out))
    return 0


def _cli(argv: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(prog="locachy_vm", description="Shared LOCachy VM helper CLI.")
    sub = parser.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("qmp")
    p.add_argument("sock"); p.add_argument("command"); p.add_argument("timeout", nargs="?", type=float, default=5.0)
    p = sub.add_parser("qmp-shutdown")
    p.add_argument("sock"); p.add_argument("--wait", type=float, default=15.0)
    p.add_argument("--timeout", type=float, default=5.0)
    p.add_argument("--quit-after", action="store_true"); p.add_argument("--powerdown-only", action="store_true")
    p = sub.add_parser("helpers-stop")
    p.add_argument("--pid-file", default=None); p.add_argument("--grace", type=float, default=2.0)
    p.add_argument("--unlink", action="append", default=[])
    p.add_argument("pids", nargs="*", type=int)
    p = sub.add_parser("ovmf-pair")
    p.add_argument("--state-dir", required=True); p.add_argument("--secure-boot", action="store_true"); p.add_argument("--qemu-bin", default=None)
    sub.add_parser("find-virtiofsd")
    p = sub.add_parser("virtiofsd-argv")
    p.add_argument("--host-dir", required=True); p.add_argument("--sock", required=True); p.add_argument("--readonly", action="store_true")
    p = sub.add_parser("swtpm-argv")
    p.add_argument("--state-dir", required=True); p.add_argument("--sock", required=True)
    p = sub.add_parser("wait-socket")
    p.add_argument("sock"); p.add_argument("--pid", type=int, default=None); p.add_argument("--timeout", type=float, default=5.0); p.add_argument("--label", default="a helper")
    p = sub.add_parser("disk-format"); p.add_argument("path")
    p = sub.add_parser("qcow2-overlay")
    p.add_argument("base"); p.add_argument("overlay"); p.add_argument("--backing-format", default=None); p.add_argument("--replace", action="store_true")
    p = sub.add_parser("disk-blank"); p.add_argument("path"); p.add_argument("format")
    p = sub.add_parser("custom-argv")
    for flag in ("--name", "--qemu", "--display", "--disk-path", "--disk-fmt", "--disk-bus", "--qmp-sock"):
        p.add_argument(flag, required=True)
    p.add_argument("--memory", type=int, required=True); p.add_argument("--cpus", type=int, required=True)
    p.add_argument("--os", dest="os_kind", default="linux"); p.add_argument("--gpu", default="2d"); p.add_argument("--nic", default="virtio")
    for flag in ("--want-net", "--uefi", "--no-iso-boot", "--audio"):
        p.add_argument(flag, action="store_true")
    for flag in ("--state-dir", "--iso", "--virtio-iso", "--seed", "--tpm-sock", "--vfs-sock"):
        p.add_argument(flag, default=None)
    return locachy_sys.run_cli("locachy_vm", _run_subcommand, parser.parse_args(argv),
                               exc_types=(OSError, ValueError, RuntimeError))


if __name__ == "__main__":
    raise SystemExit(_cli())
