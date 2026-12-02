"""Shared QEMU, OVMF, QMP, virtiofsd, swtpm and qcow2 helpers for LOCachy.

Used as a Python module by locachy-winmaint and locachy-compute, and via CLI
subcommands by shell launchers (locachy-app).
"""
from __future__ import annotations

import argparse
import fnmatch
import json
import os
from pathlib import Path
import re
import shutil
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


def prepare_ovmf_vars(state_dir: PathLike, template: PathLike,
                      *, filename: str = "ovmf-vars.fd", mode: int = 0o600) -> Path:
    """Copy the OVMF VARS template once into state_dir/filename (locachy_config.atomic_write_bytes)."""
    dest = Path(os.fspath(state_dir)) / filename
    if not dest.is_file():
        config.atomic_write_bytes(dest, Path(os.fspath(template)).read_bytes(), mode)
    return dest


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
                log_fd: Optional[int] = None) -> None:
    """Wait until sock_path appears, raising if the owning process exits early or times out
    (quoting the start of log_fd, the helper's open log, when given)."""
    p = Path(os.fspath(sock_path))
    deadline = time.monotonic() + float(timeout)
    while True:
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


def stop_helpers(procs: Sequence[subprocess.Popen], sock_paths: Sequence[PathLike] = (),
                 *, timeout: float = 5.0) -> None:
    """Terminate helper subprocesses (SIGTERM -> wait -> SIGKILL) and unlink their sockets."""
    live = [p for p in procs if p is not None and p.poll() is None]
    for proc in live:
        try:
            proc.terminate()
        except OSError:
            pass
    deadline = time.monotonic() + float(timeout)
    for proc in live:
        try:
            proc.wait(timeout=max(0.0, deadline - time.monotonic()))
        except subprocess.TimeoutExpired:
            try:
                proc.kill()
                proc.wait(timeout=2.0)
            except (OSError, subprocess.TimeoutExpired):
                pass
    for sp in sock_paths:
        try:
            Path(os.fspath(sp)).unlink(missing_ok=True)
        except OSError:
            pass


def start_virtiofs_daemons(shares: Sequence[dict], sock_paths: Sequence[PathLike],
                           log_dir: Union[PathLike, int], *, binary: Optional[str] = None,
                           prefix: Sequence[str] = (), detach: bool = False,
                           timeout: float = 5.0) -> tuple[list[subprocess.Popen], list[Path]]:
    """Spawn one virtiofsd per share, wait for each socket, and clean up on failure.

    Daemon N writes virtiofsd-N.log in log_dir (a directory path, or an open
    directory fd the caller keeps). The name is removed and the log made afresh
    through the directory's fd (O_EXCL, no-follow), so an entry another uid that
    may write the directory put there is refused, never followed or truncated.
    prefix goes before each virtiofsd argv: a command that sets the daemon up and
    execs the rest in the same process (locachy-compute's _enter-cgroup, which
    moves it into the VM's cgroup, and setpriv to the VM's uid), so the pid waited
    on is the daemon's. No preexec_fn runs: a caller with threads must run no
    Python between fork and exec."""
    if not shares:
        return [], []
    vfs_bin = binary or find_virtiofsd()
    dfd = log_dir if isinstance(log_dir, int) else os.open(log_dir, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    procs: list[subprocess.Popen] = []
    socks: list[Path] = []
    try:
        for idx, (share, raw_sock) in enumerate(zip(shares, sock_paths)):
            sock_path = Path(validate_sock_path(raw_sock, "virtiofs socket"))
            sock_path.unlink(missing_ok=True)
            argv = virtiofsd_argv(share["host"], sock_path, binary=vfs_bin, readonly=share.get("mode") == "ro")
            log = f"virtiofsd-{idx}.log"
            try:
                try:
                    os.unlink(log, dir_fd=dfd)
                except FileNotFoundError:
                    pass
                log_fd = os.open(log, os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC, 0o644,
                                 dir_fd=dfd)
            except OSError as exc:
                raise RuntimeError(f"cannot make {log} afresh for the virtiofsd of {share['tag']!r}: "
                                   f"{exc.strerror or exc} (an entry put there meanwhile is refused)") from exc
            try:
                proc = subprocess.Popen([*prefix, *argv], stdin=subprocess.DEVNULL, stdout=log_fd,
                                        stderr=subprocess.STDOUT, start_new_session=detach)
                procs.append(proc)
                socks.append(sock_path)
                wait_socket(sock_path, proc=proc, timeout=timeout, label=f"virtiofsd for {share['tag']!r}",
                            log_fd=log_fd)
            finally:
                os.close(log_fd)
        return procs, socks
    except Exception:
        stop_helpers(procs, socks, timeout=2.0)
        raise
    finally:
        if not isinstance(log_dir, int):
            os.close(dfd)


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
    return argv + (qemu_memfd_args(memory_mib) if (shared_mem if memfd is None else memfd) else [])


def qemu_pflash_args(ovmf_code: str, ovmf_vars: str) -> list[str]:
    return ["-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={ovmf_code}",
            "-drive", f"if=pflash,format=raw,unit=1,file={ovmf_vars}"]


def qemu_memfd_args(memory_mib: int, *, obj_id: str = "mem") -> list[str]:
    return ["-object", f"memory-backend-memfd,id={obj_id},size={int(memory_mib)}M,share=on"]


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


def qemu_media_args(path: str, drive_id: str, *, ide_bus: Optional[str] = None, boot: bool = False) -> list[str]:
    """A read-only medium: an IDE CD-ROM on ide_bus (bootindex 1 when boot), else a removable raw USB disk."""
    if ide_bus:
        return ["-drive", f"file={path},media=cdrom,readonly=on,if=none,id={drive_id}",
                "-device", f"ide-cd,drive={drive_id},bus={ide_bus}" + (",bootindex=1" if boot else "")]
    return ["-drive", f"file={path},format=raw,readonly=on,if=none,id={drive_id}",
            "-device", f"usb-storage,drive={drive_id},bus=xhci.0,removable=on"]


def qemu_tpm_args(tpm_sock: str) -> list[str]:
    return ["-chardev", f"socket,id=chrtpm,path={tpm_sock}",
            "-tpmdev", "emulator,id=tpm0,chardev=chrtpm", "-device", "tpm-tis,tpmdev=tpm0"]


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


def build_custom_vm_argv(
    name: str, *, qemu: str, os_kind: str, memory_mib: int, cpus: int, display: str, gpu: str,
    disk_path: str, disk_fmt: str, disk_bus: str, qmp_sock: str, want_net: bool = False,
    nic: str = "virtio", uefi: bool = False, state_dir: Optional[str] = None,
    iso: Optional[str] = None, iso_boot: bool = True, virtio_iso: Optional[str] = None,
    seed: Optional[str] = None, audio: bool = False, tpm_sock: Optional[str] = None,
    vfs_sock: Optional[str] = None, vfs_tag: str = "home", aio: str = "io_uring",
) -> list[str]:
    """Build QEMU argv for a declarative custom VM (locachy-app vm_kind=custom)."""
    kvm_ok = os.access("/dev/kvm", os.R_OK | os.W_OK)
    display_arg = f"{display},gl={'on' if gpu == 'gl' else 'off'},window-close=off" if display in ("gtk", "sdl") else display
    argv = qemu_head(qemu, vm_name_tag("locachy-vm", name), accel="kvm" if kvm_ok else "tcg",
                     smm=os_kind == "windows" and uefi, shared_mem=bool(vfs_sock),
                     cpu=(HYPERV_CPU if os_kind == "windows" else "host") if kvm_ok else "max",
                     cpus=cpus, memory_mib=memory_mib)
    if uefi:
        if not state_dir:
            raise ValueError("state_dir is required when uefi=True")
        code, vars_tpl = find_ovmf_pair(secure_boot=(os_kind == "windows"), qemu_bin=qemu)
        if not code or not vars_tpl:
            raise RuntimeError('UEFI requested (vm_uefi="1") but OVMF firmware is not installed')
        argv += qemu_pflash_args(code, str(prepare_ovmf_vars(state_dir, vars_tpl)))
    argv += qemu_disk_args(disk_path, disk_fmt, bus=disk_bus, aio=aio, drive_id="hd0", iothread_id="io0",
                           serial=f"locachy-{name}" if disk_bus == "nvme" else None)
    if iso:
        argv += qemu_media_args(iso, "cd0", ide_bus="ide.1", boot=iso_boot)
    if virtio_iso:
        argv += qemu_media_args(virtio_iso, "cd1", ide_bus="ide.2")
    if display != "none":
        argv += ["-device", "virtio-vga-gl" if gpu == "gl" else "virtio-vga"]
    if display != "none" or seed:
        argv += ["-device", "qemu-xhci,id=xhci"]
    if display != "none":
        argv += ["-device", "usb-tablet,bus=xhci.0"]
    if seed:
        argv += qemu_media_args(seed, "drv0")
    argv += ["-display", display_arg, *qemu_qmp_args(qmp_sock),
             "-nic", f"user,model={'e1000e' if nic == 'e1000e' else 'virtio-net-pci'}" if want_net else "none"]
    if audio:
        argv += ["-audiodev", "pa,id=snd0", "-device", "ich9-intel-hda", "-device", "hda-duplex,audiodev=snd0"]
    if tpm_sock:
        argv += qemu_tpm_args(tpm_sock)
    if vfs_sock:
        argv += qemu_virtiofs_args([(vfs_tag, vfs_sock)])
    return argv


def _run_subcommand(args: argparse.Namespace) -> int:
    """One CLI subcommand; NUL-separated argv for the *-argv ones (read by locachy-app)."""
    out: Optional[list[str]] = None
    if args.cmd == "qmp":
        qmp_command(args.sock, args.command, timeout=args.timeout)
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
        out = build_custom_vm_argv(
            args.name, qemu=args.qemu, os_kind=args.os_kind, memory_mib=args.memory, cpus=args.cpus,
            display=args.display, gpu=args.gpu, disk_path=args.disk_path, disk_fmt=args.disk_fmt,
            disk_bus=args.disk_bus, qmp_sock=args.qmp_sock, want_net=args.want_net, nic=args.nic,
            uefi=args.uefi, state_dir=args.state_dir, iso=args.iso or None, iso_boot=not args.no_iso_boot,
            virtio_iso=args.virtio_iso or None, seed=args.seed or None, audio=args.audio,
            tpm_sock=args.tpm_sock or None, vfs_sock=args.vfs_sock or None,
        )
    if out is not None:
        sys.stdout.buffer.write(b"".join(a.encode("utf-8") + b"\0" for a in out))
    return 0


def _cli(argv: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(prog="locachy_vm", description="Shared LOCachy VM helper CLI.")
    sub = parser.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("qmp")
    p.add_argument("sock"); p.add_argument("command"); p.add_argument("timeout", nargs="?", type=float, default=5.0)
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
