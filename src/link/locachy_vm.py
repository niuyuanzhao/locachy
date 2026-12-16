"""Shared QEMU, OVMF, QMP, virtiofsd, swtpm and qcow2 helpers for LOCachy.

Used as a Python module by locachy-winmaint and locachy-compute, and via CLI
subcommands by shell launchers (locachy-app).
"""
from __future__ import annotations

import argparse
from contextlib import ExitStack, suppress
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


def _qemu_help_lines(flag: str, qemu_bin: Optional[str] = None) -> list[str]:
    raw = (qemu_bin or os.environ.get("LOCACHY_QEMU_BIN", "")).strip() or "qemu-system-x86_64"
    bin_path = shutil.which(raw) or raw
    key = (bin_path, flag)
    if key not in _QEMU_HELP_CACHE:
        try:
            res = locachy_sys.capture_command([bin_path, flag, "help"], merge=True, text=True, timeout=30, check=False)
            _QEMU_HELP_CACHE[key] = res.stdout.splitlines()
        except (OSError, subprocess.SubprocessError):
            _QEMU_HELP_CACHE[key] = []
    return _QEMU_HELP_CACHE[key]


def qemu_device_names(qemu_bin: Optional[str] = None) -> set[str]:
    """Device names supported by this QEMU binary (`-device help`)."""
    return {m.group(1) for line in _qemu_help_lines("-device", qemu_bin=qemu_bin)
            for m in [re.match(r'\s*name "([^"]+)"', line)] if m}


def choose_netdev(qemu_bin: Optional[str] = None) -> str:
    """Return 'passt' when passt is on PATH and QEMU supports the stream netdev, else 'user'."""
    if shutil.which("passt") and "stream" in {ln.strip() for ln in _qemu_help_lines("-netdev", qemu_bin=qemu_bin)}:
        return "passt"
    return "user"


def find_ovmf_pair(
    *,
    secure_boot: bool = True,
    firmware_dirs: Optional[Sequence[PathLike]] = None,
    code_candidates: Optional[Sequence[str]] = None,
    vars_candidates: Optional[Sequence[str]] = None,
    prefer_descriptors: bool = True,
    qemu_bin: Optional[str] = None,
) -> tuple[Optional[str], Optional[str]]:
    """Discover an x86_64 UEFI OVMF (code, vars_template) pair using QEMU firmware descriptors first."""
    if prefer_descriptors:
        machine = next((m.group(1) for line in _qemu_help_lines("-machine", qemu_bin=qemu_bin)
                        for m in [re.match(r"\s*q35\s.*\(alias of (pc-q35-[0-9.]+)\)", line)] if m), None)
        by_name: dict[str, Path] = {}
        if machine is not None:
            for d in (OVMF_FIRMWARE_DIRS if firmware_dirs is None else firmware_dirs):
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
        if candidates:
            _, _, code, vars_tpl = min(candidates)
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
        dest.lstat()
    except FileNotFoundError:
        with suppress(FileExistsError):
            config.atomic_write_bytes(dest, Path(template).read_bytes(), mode, exclusive=True)
    if not stat.S_ISREG(dest.lstat().st_mode):
        raise ValueError(_("OVMF variables are not a regular file: {path}").format(path=dest))
    return dest


def validate_sock_path(path: PathLike, label: str = "socket") -> str:
    """Validate an AF_UNIX socket path safe for QEMU -qmp/-chardev (no commas, <=100 bytes)."""
    s = os.fspath(path)
    if not os.path.isabs(s) or not _SOCK_PATH_RE.fullmatch(s) or len(s) > 100:
        raise ValueError(f"invalid {label} path {s!r}: absolute, [A-Za-z0-9._/-], at most 100 bytes")
    return s


def qmp_command(sock_path: PathLike, command: str, arguments: Optional[dict] = None, timeout: float = 5.0):
    """Send one QMP command (greeting -> qmp_capabilities -> command) and return its 'return' value."""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s, s.makefile("rb") as stream:
        s.settimeout(float(timeout))
        s.connect(os.fspath(sock_path))
        greeting = stream.readline()
        if not greeting:
            raise RuntimeError("QMP closed the connection")
        if "QMP" not in json.loads(greeting):
            raise RuntimeError("unexpected QMP greeting")
        req = {"execute": command, **({"arguments": arguments} if arguments is not None else {})}
        for request, failure in (({"execute": "qmp_capabilities"}, "capabilities rejected"), (req, f"{command} failed")):
            s.sendall((json.dumps(request) + "\n").encode("utf-8"))
            for line in stream:
                msg = json.loads(line)
                if "return" in msg:
                    break
                if "error" in msg:
                    raise RuntimeError(f"QMP {failure}: {msg['error']}")
            else:
                raise RuntimeError("QMP closed the connection")
        return msg["return"]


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

    def listening() -> bool:
        if not sock.exists():
            return False
        try:
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                s.settimeout(1.0)
                s.connect(str(sock))
            return True
        except (FileNotFoundError, ConnectionRefusedError):
            return False
        except OSError:
            return True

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
    quit_err: Optional[Exception] = None
    if quit_after:
        try:
            qmp_command(sock, "quit", timeout=timeout)
        except (OSError, RuntimeError, ValueError) as exc:
            quit_err = exc
        quit_deadline = time.monotonic() + min(float(timeout), 5.0)
        while listening() and time.monotonic() < quit_deadline:
            time.sleep(0.1)
    if not listening():
        return
    if quit_err is not None:
        raise RuntimeError(f"QMP quit failed on {sock}: {quit_err}") from None
    reason = "after QMP quit" if quit_after else f"within {wait_s}s after QMP system_powerdown"
    raise RuntimeError(f"QEMU did not exit {reason} ({sock} is still active)")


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


def passt_argv(sock_path: PathLike, *, binary: Optional[str] = None) -> list[str]:
    exe = binary or os.environ.get("LOCACHY_PASST", "").strip() or "passt"
    return [exe, "-q", "-f", "--socket", validate_sock_path(sock_path, "passt socket")]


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
    unlink: Sequence[Optional[PathLike]] = (),
) -> None:
    """Terminate Popen/int PIDs or PIDs listed in a pidfile (SIGTERM -> grace -> SIGKILL), unlinking pidfile and paths."""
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
        with suppress(OSError):
            target.terminate() if isinstance(target, subprocess.Popen) else os.kill(target, signal.SIGTERM)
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
        with suppress(OSError):
            os.kill(pid, signal.SIGKILL)
    for sp in ((pidfile,) if pidfile is not None else ()) + tuple(unlink):
        if sp is not None:
            with suppress(OSError):
                Path(os.fspath(sp)).unlink(missing_ok=True)


def virtiofs_endpoints(shares: Sequence[dict], run_dir: PathLike, prefix: str) -> list[tuple[str, str]]:
    """Pair each share tag with its validated socket name, in launch order."""
    return [(share["tag"], validate_sock_path(Path(run_dir) / f"{prefix}-{idx}.sock", "virtiofs socket"))
            for idx, share in enumerate(shares)]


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
            with suppress(OSError):
                self.qemu.send_signal(signal.SIGTERM)

    def checkpoint(self):
        if self.pending_signal is not None:
            raise SystemExit(128 + self.pending_signal)


def run_vm_session(argv, *, shares=(), share_sockets=(), run_fd=None, prefix=(),
                   virtiofs_binary=None, sandbox=None, tpm=None, tpm_binary=None,
                   tpm_timeout=5.0, tpm_require_socket_mode=True,
                   passt: Optional[PathLike] = None, passt_binary: Optional[str] = None,
                   passt_timeout: float = 5.0, helper_error=None,
                   signals=(signal.SIGTERM, signal.SIGINT), signals_after_helpers=False,
                   cleanup_paths=(), qemu_options=None, on_helpers=None, on_start=None,
                   ready=None, detach=False, abort_on_signal=False,
                   qemu_grace=0.0, helper_grace=5.0):
    """Start helpers and QEMU with the caller's identity/cgroup prefix.

    argv is a sequence or a no-argument builder called after virtiofs startup.
    share_sockets are paths (not tag/path pairs); helpers log through the
    borrowed, validated run_fd. tpm is an optional (state directory, socket);
    passt is an optional AF_UNIX socket path for a sibling passt helper.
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
    helpers: list[subprocess.Popen] = []
    sockets: list[Path] = []
    keep = False
    checkpoint = session.checkpoint if abort_on_signal and not detach else None

    with ExitStack() as sig_stack:
        if not detach and not signals_after_helpers:
            for sig in signals:
                sig_stack.callback(signal.signal, sig, signal.signal(sig, session.forward_stop))
        try:
            try:
                if shares:
                    # Daemon N writes virtiofsd-N.log through run_fd (O_EXCL, no-follow).
                    # No preexec_fn runs: a caller with threads must run no Python between fork and exec.
                    vfs_bin = virtiofs_binary or find_virtiofsd()
                    for idx, (share, raw_sock) in enumerate(zip(shares, share_sockets, strict=True)):
                        if checkpoint is not None:
                            checkpoint()
                        sock_path = Path(validate_sock_path(raw_sock, "virtiofs socket"))
                        with suppress(FileNotFoundError):
                            os.unlink(sock_path.name, dir_fd=run_fd)
                        vfs_cmd = virtiofsd_argv(share["host"], sock_path, binary=vfs_bin,
                                                 readonly=share.get("mode") == "ro", sandbox=sandbox)
                        log = f"virtiofsd-{idx}.log"
                        try:
                            with suppress(FileNotFoundError):
                                os.unlink(log, dir_fd=run_fd)
                            log_fd = os.open(log, os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC,
                                             0o644, dir_fd=run_fd)
                        except OSError as exc:
                            raise RuntimeError(f"cannot make {log} afresh for the virtiofsd of {share['tag']!r}: "
                                               f"{exc.strerror or exc} (an entry put there meanwhile is refused)") from exc
                        try:
                            proc = subprocess.Popen([*prefix, *vfs_cmd], stdin=subprocess.DEVNULL, stdout=log_fd,
                                                    stderr=subprocess.STDOUT, start_new_session=detach)
                            helpers.append(proc)
                            sockets.append(sock_path)
                            wait_socket(sock_path, proc=proc, timeout=5.0, label=f"virtiofsd for {share['tag']!r}",
                                        log_fd=log_fd, checkpoint=checkpoint)
                        finally:
                            os.close(log_fd)
                cmd = argv() if callable(argv) else argv
                if checkpoint is not None:
                    checkpoint()
                for label, spec, binary, timeout, require_socket in (
                    ("swtpm", tpm, tpm_binary, tpm_timeout, tpm_require_socket_mode),
                    ("passt", passt, passt_binary, passt_timeout, True),
                ):
                    if spec is None:
                        continue
                    if checkpoint is not None:
                        checkpoint()
                    if label == "swtpm":
                        state_dir, spec = spec
                        Path(state_dir).mkdir(mode=0o700, exist_ok=True)
                    sock = Path(validate_sock_path(spec, f"{label} socket"))
                    sock.unlink(missing_ok=True)
                    sockets.append(sock)
                    helper = (swtpm_argv(state_dir, sock, binary=binary) if label == "swtpm"
                              else passt_argv(sock, binary=binary))
                    proc = subprocess.Popen([*prefix, *helper], stdin=subprocess.DEVNULL, start_new_session=detach)
                    helpers.append(proc)
                    wait_socket(sock, proc=proc, timeout=timeout, require_socket_mode=require_socket,
                                label=label, checkpoint=checkpoint)
            except (RuntimeError, ValueError) as exc:
                if helper_error is not None:
                    raise helper_error(str(exc)) from exc
                raise
            if on_helpers is not None:
                on_helpers(helpers)
            if checkpoint is not None:
                checkpoint()
            if not detach and signals_after_helpers:
                for sig in signals:
                    sig_stack.callback(signal.signal, sig, signal.signal(sig, session.forward_stop))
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
                    stop_processes(helpers, grace=helper_grace, unlink=[*sockets, *cleanup_paths])


def detect_disk_format(path: PathLike, *, allowed: Sequence[str] = ("raw", "qcow2"),
                       prefix: Sequence[str] = ()) -> str:
    """Detect disk image format via `qemu-img info --output=json` (run under prefix, as
    create_qcow2_overlay's qemu-img)."""
    qemu_img = shutil.which("qemu-img")
    if not qemu_img:
        raise RuntimeError("qemu-img is required")
    res = locachy_sys.capture_command([*prefix, qemu_img, "info", "--output=json", os.fspath(path)],
                                      text=True, timeout=30, check=False)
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
                with suppress(FileNotFoundError):
                    os.unlink(out.name, dir_fd=dfd)
            fd = os.open(out.name, os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600,
                         dir_fd=dfd)
        except OSError as exc:
            raise RuntimeError(f"cannot make {out} afresh: {exc.strerror or exc} (an entry put there meanwhile "
                               "is refused, never followed)") from exc
        try:
            if os.geteuid() == 0:
                os.fchown(fd, os.fstat(dfd).st_uid, -1)
            proc = locachy_sys.capture_command([*prefix, qemu_img, "create", "-f", "qcow2", "-F", fmt, "-b", os.fspath(base_disk),
                                                f"/proc/self/fd/{fd}"], pass_fds=(fd,), text=True, timeout=30, check=False)
            if proc.returncode != 0:
                raise RuntimeError(f"qemu-img overlay creation failed: {proc.stderr.strip()}")
        except BaseException:
            # Only remove the incomplete overlay while the name still refers to its inode.
            with suppress(OSError):
                if os.path.samestat(os.fstat(fd), os.stat(out.name, dir_fd=dfd, follow_symlinks=False)):
                    os.unlink(out.name, dir_fd=dfd)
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
        out = locachy_sys.capture_tool(["qemu-img", "map", "--output=json", "-f", fmt, os.fspath(path)], timeout=30).stdout
        data = [e for e in json.loads(out) if e.get("data") and not e.get("zero")]
    except (OSError, RuntimeError, ValueError):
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
    passt_sock: Optional[str] = None,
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
    for label, val, choices in (("disk bus", disk_bus, ("virtio", "nvme", "sata")),
                                ("NIC", nic, ("virtio", "e1000e")),
                                ("netdev", net, ("none", "user", "passt")),
                                ("GPU", gpu, ("2d", "virtio-vga", "gl", "std"))):
        if val not in choices:
            raise ValueError(f"unknown {label} {val!r}")

    raw_qemu = (qemu or os.environ.get("LOCACHY_QEMU_BIN", "")).strip() or "qemu-system-x86_64"
    qemu_bin = qemu or (shutil.which(raw_qemu) or raw_qemu)
    kvm = os.access("/dev/kvm", os.R_OK | os.W_OK) if enable_kvm is None else bool(enable_kvm)
    use_uefi = bool(uefi or (ovmf_code and ovmf_vars))
    use_smm = (os_kind == "windows" and use_uefi) if smm is None else bool(smm)
    cpu = (HYPERV_CPU if os_kind == "windows" else "host") if kvm else "max"
    accel = None if enable_kvm is True else ("kvm" if kvm else "tcg")
    machine = ("q35" + (f",accel={accel}" if accel else "") + (",smm=on" if use_smm else "")
               + (",memory-backend=mem" if share_sockets else ""))
    tag = f"{tag_prefix}[{name}]" if name else tag_prefix
    argv = [qemu_bin, "-name", tag, *(["-enable-kvm"] if enable_kvm is True else []),
            "-machine", machine, "-cpu", cpu, "-smp", str(int(cpus)), "-m", str(int(memory_mib))]
    if share_sockets:
        argv += ["-object", f"memory-backend-memfd,id=mem,size={int(memory_mib)}M,share=on"]

    if uefi and not (ovmf_code and ovmf_vars):
        if not state_dir:
            raise ValueError("state_dir is required when uefi=True")
        code, vars_tpl = find_ovmf_pair(secure_boot=(os_kind == "windows"), qemu_bin=qemu_bin)
        if not code or not vars_tpl:
            raise RuntimeError('UEFI requested (vm_uefi="1") but OVMF firmware is not installed')
        ovmf_code, ovmf_vars = code, ensure_ovmf_vars(state_dir, vars_tpl)
    if ovmf_code and ovmf_vars:
        argv += ["-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={ovmf_code}",
                 "-drive", f"if=pflash,format=raw,unit=1,file={ovmf_vars}"]

    if sandbox:
        spawn_policy = "allow" if (net == "passt" and not passt_sock) else "deny"
        argv += ["-sandbox", f"on,obsolete=deny,elevateprivileges=deny,spawn={spawn_policy},resourcecontrol=deny"]

    drive = f"file={disk_path},format={disk_fmt},if=none,id={disk_drive_id},cache=none,aio={aio}" + (",discard=unmap" if discard_drive else "")
    serial = f",serial={disk_serial}" if disk_bus != "sata" and disk_serial else ""
    if disk_bus == "virtio":
        argv += ["-object", f"iothread,id={iothread_id}"]
        dev = f"virtio-blk-pci,drive={disk_drive_id},iothread={iothread_id}" + (",discard=on" if discard_device else "")
    elif disk_bus == "nvme":
        dev = f"nvme,drive={disk_drive_id}"
    else:
        dev = f"ide-hd,drive={disk_drive_id},bus=ide.0"
    argv += ["-drive", drive, "-device", dev + serial]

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
    else:
        if display in ("gtk", "sdl") and gpu in ("2d", "gl"):
            gl_opt = f",gl={'on' if gpu == 'gl' else 'off'}" if display_gl else ""
            display = f"{display}{gl_opt},window-close=off"
        elif display.startswith("gtk"):
            display = qemu_gtk_display(display)
        elif (display == "sdl" or display.startswith("sdl,")) and "window-close=" not in display:
            display += ",window-close=off"
        argv += ["-display", display]

    if serial_stdio:
        argv += ["-serial", "mon:stdio"]
    if serial_sock:
        argv += ["-chardev", f"socket,id=ser0,path={validate_sock_path(serial_sock, 'serial socket')},server=on,wait=off",
                 "-serial", "chardev:ser0"]
    for flag, sock, label in (("-monitor", monitor_sock, "monitor socket"), ("-qmp", qmp_sock, "QMP socket")):
        if sock:
            argv += [flag, f"unix:{validate_sock_path(sock, label)},server=on,wait=off"]

    nic_model = "e1000e" if nic == "e1000e" else "virtio-net-pci"
    if net == "none":
        argv += ["-nic", "none"]
    elif net == "user" and ssh_port is not None and (port := int(ssh_port)) > 0:
        if not 1024 <= port <= 65535:
            raise ValueError(f"invalid VM ssh_port: {port}")
        argv += ["-nic", f"user,model={nic_model},hostfwd=tcp:127.0.0.1:{port}-:22"]
    elif net == "passt" or rng:
        backend = f"{net},id=net0"
        if net == "passt" and passt_sock:
            backend = f"stream,id=net0,server=off,addr.type=unix,addr.path={validate_sock_path(passt_sock, 'passt socket')}"
        argv += ["-netdev", backend, "-device", f"{nic_model},netdev=net0"]
    else:
        argv += ["-nic", f"user,model={nic_model}"]

    if audio:
        argv += ["-audiodev", "pa,id=snd0", "-device", "ich9-intel-hda", "-device", "hda-duplex,audiodev=snd0"]
    if tpm_sock:
        argv += ["-chardev", f"socket,id=chrtpm,path={tpm_sock}",
                 "-tpmdev", "emulator,id=tpm0,chardev=chrtpm", "-device", "tpm-tis,tpmdev=tpm0"]
    for idx, (sh_tag, sock) in enumerate(share_sockets):
        argv += ["-chardev", f"socket,id=vfs{idx},path={sock}",
                 "-device", f"vhost-user-fs-pci,queue-size=1024,chardev=vfs{idx},tag={sh_tag}"]
    return argv


def _cli(args: argparse.Namespace) -> int:
    if args.cmd == "helpers-stop" and args.pid_file:
        stop_processes(args.pid_file, grace=args.grace)
    result = args.func(args)
    if args.cmd.endswith("-argv"):
        sys.stdout.buffer.write(b"".join(a.encode("utf-8") + b"\0" for a in result))
    return result if args.cmd == "disk-blank" else 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(prog="locachy_vm", description="Shared LOCachy VM helper CLI.")
    locachy_sys.add_subcommands(parser.add_subparsers(dest="cmd", required=True), {
        "qmp": {"args": [("sock",), ("command",), ("timeout", {"nargs": "?", "type": float, "default": 5.0})],
                "func": lambda a: qmp_command(a.sock, a.command, timeout=a.timeout)},
        "qmp-shutdown": {"args": [
            ("sock",), ("--wait", {"type": float, "default": 15.0}), ("--timeout", {"type": float, "default": 5.0}),
            ("--quit-after", {"action": "store_true"}), ("--powerdown-only", {"action": "store_true"}),
        ], "func": lambda a: qmp_shutdown(a.sock, wait_s=a.wait, quit_after=a.quit_after,
                                          powerdown_only=a.powerdown_only, timeout=a.timeout)},
        "helpers-stop": {"args": [
            ("--pid-file", {"default": None}), ("--grace", {"type": float, "default": 2.0}),
            ("--unlink", {"action": "append", "default": []}), ("pids", {"nargs": "*", "type": int}),
        ], "func": lambda a: stop_processes(a.pids, grace=a.grace, unlink=a.unlink)},
        "find-virtiofsd": {"func": lambda a: print(find_virtiofsd())},
        "virtiofsd-argv": {"args": [
            ("--host-dir", {"required": True}), ("--sock", {"required": True}), ("--readonly", {"action": "store_true"}),
        ], "func": lambda a: virtiofsd_argv(a.host_dir, a.sock, readonly=a.readonly)},
        "swtpm-argv": {"args": [("--state-dir", {"required": True}), ("--sock", {"required": True})],
                       "func": lambda a: swtpm_argv(a.state_dir, a.sock)},
        "wait-socket": {"args": [
            ("sock",), ("--pid", {"type": int, "default": None}), ("--timeout", {"type": float, "default": 5.0}),
            ("--label", {"default": "a helper"}),
        ], "func": lambda a: wait_socket(a.sock, pid=a.pid, timeout=a.timeout, require_socket_mode=True, label=a.label)},
        "disk-format": {"args": [("path",)], "func": lambda a: print(detect_disk_format(a.path))},
        "qcow2-overlay": {"args": [
            ("base",), ("overlay",), ("--backing-format", {"default": None}), ("--replace", {"action": "store_true"}),
        ], "func": lambda a: print(create_qcow2_overlay(a.base, a.overlay, backing_format=a.backing_format, replace=a.replace))},
        "disk-blank": {"args": [("path",), ("format",)], "func": lambda a: int(not disk_is_blank(a.path, a.format))},
        "custom-argv": {"args": [
            *[(f, {"required": True}) for f in ("--name", "--qemu", "--display", "--disk-path", "--disk-fmt", "--disk-bus", "--qmp-sock")],
            ("--memory", {"type": int, "required": True}), ("--cpus", {"type": int, "required": True}),
            ("--os", {"dest": "os_kind", "default": "linux"}), ("--gpu", {"default": "2d"}), ("--nic", {"default": "virtio"}),
            *[(f, {"action": "store_true"}) for f in ("--want-net", "--uefi", "--no-iso-boot", "--audio")],
            *[(f, {"default": None}) for f in ("--state-dir", "--iso", "--virtio-iso", "--seed", "--tpm-sock", "--vfs-sock")],
        ], "func": lambda a: build_vm_argv(
            a.name, qemu=a.qemu, os_kind=a.os_kind, memory_mib=a.memory, cpus=a.cpus,
            display=a.display, gpu=a.gpu, disk_path=a.disk_path, disk_fmt=a.disk_fmt,
            disk_bus=a.disk_bus, disk_serial=f"locachy-{a.name}" if a.disk_bus == "nvme" else None,
            qmp_sock=a.qmp_sock, net="user" if a.want_net else "none", nic=a.nic,
            uefi=a.uefi, state_dir=a.state_dir, iso=a.iso or None, iso_boot=not a.no_iso_boot,
            virtio_iso=a.virtio_iso or None, seed=a.seed or None, audio=a.audio,
            tpm_sock=a.tpm_sock or None, share_sockets=[("home", a.vfs_sock)] if a.vfs_sock else (),
        )},
    })
    raise SystemExit(locachy_sys.run_cli("locachy_vm", _cli, parser.parse_args(),
                                         exc_types=(OSError, ValueError, RuntimeError)))
