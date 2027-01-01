"""Shared QEMU, OVMF, QMP, virtiofsd, swtpm and qcow2 helpers for LOCachy.

Used as a Python module by locachy-winmaint and locachy-compute, and via CLI
subcommands by shell launchers (locachy-app).
"""
from __future__ import annotations

import argparse, fnmatch, gettext, json, math, os, re, select, shutil, signal, socket, stat, subprocess, sys, time
from contextlib import ExitStack, suppress
from functools import partial
from pathlib import Path
from typing import Optional, Sequence, Union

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
# What differs between the guests' architectures (locachy_sys.py names QEMU's
# machine type for each): the UEFI files tried without a firmware descriptor, and what
# the machine has. A PC has a BIOS, a keyboard, AHCI and TPM on ISA of its own;
# "virt" has none of them.
GUESTS = {
    "x86_64": {
        "code": (
            "/usr/share/edk2/x64/OVMF_CODE.secboot.4m.fd",
            "/usr/share/edk2/x64/OVMF_CODE.4m.fd",
            "/usr/share/edk2-ovmf/x64/OVMF_CODE.4m.fd",
            "/usr/share/OVMF/x64/OVMF_CODE.secboot.4m.fd",
            "/usr/share/OVMF/x64/OVMF_CODE.4m.fd",
            "/usr/share/edk2/x64/OVMF_CODE.fd",
        ),
        "vars": (
            "/usr/share/edk2/x64/OVMF_VARS.4m.fd",
            "/usr/share/edk2-ovmf/x64/OVMF_VARS.4m.fd",
            "/usr/share/OVMF/x64/OVMF_VARS.4m.fd",
            "/usr/share/edk2/x64/OVMF_VARS.fd",
        ),
        "bios": True, "smm": True, "tcg_cpu": "max", "windows_cpu": HYPERV_CPU,
        "2d": "virtio-vga", "gl": "virtio-vga-gl", "input": ("usb-tablet",), "tpm": "tpm-tis",
        "controller": "", "disk": "ide-hd,drive={drive},bus=ide.0", "cdrom": "ide-cd,drive={drive},bus={bus}",
    },
    "aarch64": {
        "code": ("/usr/share/edk2/aarch64/QEMU_EFI.fd", "/usr/share/AAVMF/AAVMF_CODE.fd"),
        "vars": ("/usr/share/edk2/aarch64/QEMU_VARS.fd", "/usr/share/AAVMF/AAVMF_VARS.fd"),
        "bios": False, "smm": False, "tcg_cpu": "cortex-a57", "windows_cpu": "host",
        "2d": "virtio-gpu-pci", "gl": "virtio-gpu-gl-pci", "input": ("usb-kbd", "usb-tablet"), "tpm": "tpm-tis-device",
        "controller": "virtio-scsi-pci,id=scsi0", "disk": "scsi-hd,drive={drive},bus=scsi0.0",
        "cdrom": "scsi-cd,drive={drive},bus=scsi0.0",
    },
}
VIRTIOFSD_CANDIDATES = ("/usr/lib/virtiofsd", "/usr/libexec/virtiofsd", "/usr/bin/virtiofsd")
_SOCK_PATH_RE = re.compile(r"/[A-Za-z0-9._/-]+")
_QEMU_HELP_CACHE: dict[tuple[str, str], list[str]] = {}
PathLike = Union[str, os.PathLike[str]]
DISK_DEVICES = {
    "virtio": "virtio-blk-pci,drive={drive},iothread={thread}{discard}",
    "nvme": "nvme,drive={drive}", "sata": "",  # sata: the guest's own (GUESTS)
}
NIC_MODELS = {"virtio": "virtio-net-pci", "e1000e": "e1000e"}
DISPLAY_FLAGS = {False: ("-display", "{display}"), True: ("-display", "none", "-vnc", "{vnc}")}
NETDEV_FLAGS = {
    "none": ("-nic", "none"), "user": ("-nic", "user,model={nic}{forward}"),
    "device": ("-netdev", "{net},id=net0", "-device", "{nic},netdev=net0"),
    "stream": ("-netdev", "stream,id=net0,server=off,addr.type=unix,addr.path={sock}",
               "-device", "{nic},netdev=net0"),
}
WINMAINT_OPTIONS = {"vm_" + k.replace("-", "_"): "--" + k for k in
                    ("memory", "cpus", "iso", "virtio-iso", "nic", "disk-bus")}
VM_DEFAULTS = {"vm_memory": "4096", "vm_cpus": "4", "vm_os": "linux", "vm_gpu": "2d",
               "vm_audio": "0", "vm_share_home": "0"}
VM_SHARED = {"vm_kind", "vm_freeze", "vm_display", "vm_attach", "vm_detach"}
VM_KIND_KEYS = {
    "winmaint": WINMAINT_OPTIONS.keys(), "compute": {"vm_name"},
    "custom": WINMAINT_OPTIONS.keys() | VM_DEFAULTS.keys() | {"vm_base", "vm_disk", "vm_uefi", "vm_tpm"},
}
VM_KEYS = VM_SHARED.union(*VM_KIND_KEYS.values())
VM_PATHS = {"vm_base", "vm_disk", "vm_iso", "vm_virtio_iso"}
VM_DOMAINS = {"vm_os": ("linux", "windows"), "vm_nic": tuple(NIC_MODELS),
              "vm_gpu": ("2d", "gl"), "vm_freeze": ("qmp", "none"),
              **dict.fromkeys(("vm_uefi", "vm_tpm", "vm_audio", "vm_share_home"), ("0", "1"))}


def qemu_command(qemu: Optional[str] = None) -> str:
    """The QEMU to run: qemu, else LOCACHY_QEMU_BIN's, else this machine's architecture's."""
    return (qemu or os.environ.get("LOCACHY_QEMU_BIN", "")).strip() or locachy_sys.arch_info()["qemu_bin"]


def guest_arch(qemu: str) -> dict:
    """The architecture qemu emulates (arch_info), by its name; this machine's for any other name."""
    return locachy_sys.arch_info(next(
        (name for name, entry in locachy_sys.ARCH_TABLE.items() if entry["qemu_bin"] == os.path.basename(qemu)), None))


def _qemu_help_lines(flag: str, qemu_bin: Optional[str] = None) -> list[str]:
    raw = qemu_command(qemu_bin)
    key = (shutil.which(raw) or raw, flag)
    if key not in _QEMU_HELP_CACHE:
        try:
            _QEMU_HELP_CACHE[key] = locachy_sys.capture_command(
                [key[0], flag, "help"], merge=True, text=True, timeout=30, check=False).stdout.splitlines()
        except (OSError, subprocess.SubprocessError):
            _QEMU_HELP_CACHE[key] = []
    return _QEMU_HELP_CACHE[key]


qemu_device_names = lambda qemu_bin=None: {
    m.group(1) for line in _qemu_help_lines("-device", qemu_bin=qemu_bin)
    if (m := re.match(r'\s*name "([^"]+)"', line))
}
choose_netdev = lambda qemu_bin=None: (
    "passt" if shutil.which("passt") and "stream" in {ln.strip() for ln in _qemu_help_lines("-netdev", qemu_bin=qemu_bin)}
    else "user"
)


def find_ovmf_pair(*, secure_boot: bool = True, qemu_bin: Optional[str] = None) -> tuple[Optional[str], Optional[str]]:
    """Discover the guest architecture's UEFI (code, vars_template) pair using QEMU firmware descriptors first."""
    arch = guest_arch(qemu_command(qemu_bin))
    guest = GUESTS[arch["arch"]]
    alias = re.compile(rf"\s*{re.escape(arch['qemu_machine'])}\s.*\(alias of ([a-z0-9-]+-[0-9.]+)\)")
    machine = next((m.group(1) for line in _qemu_help_lines("-machine", qemu_bin=qemu_bin)
                    if (m := alias.match(line))), None)
    by_name: dict[str, Path] = {}
    for d in reversed(OVMF_FIRMWARE_DIRS) if machine is not None else ():  # the first directory's file of a name counts
        by_name.update((entry.name, entry) for entry in Path(d).glob("*.json") if entry.is_file())
    candidates: list[tuple[int, str, str, str]] = []
    for name, path in sorted(by_name.items()):
        try:
            desc = json.loads(path.read_text(encoding="utf-8"))
            mapping, features = desc["mapping"], set(desc.get("features") or ())
            exe, nvram = mapping["executable"], mapping["nvram-template"]
            code_path, vars_path = exe["filename"], nvram["filename"]
            usable = (mapping["device"] == "flash" and "uefi" in desc["interface-types"]
                      and exe.get("format", "raw") == nvram.get("format", "raw") == "raw"
                      and os.path.isfile(code_path) and os.path.isfile(vars_path)
                      and any(fnmatch.fnmatchcase(machine, m) for t in desc["targets"]
                              if t["architecture"] == arch["arch"] for m in t["machines"])
                      and not any(f.startswith(("amd-sev", "intel-tdx")) or f == "stateless" for f in features)
                      and (secure_boot or not features & {"requires-smm", "secure-boot"}))
        except (OSError, ValueError, KeyError, TypeError, AttributeError):
            continue  # unreadable, of another form, or no flash pair (its mapping lacks one)
        if not usable:
            continue
        has_secboot, has_enrolled = "secure-boot" in features, "enrolled-keys" in features
        rank = (0 if (has_secboot and has_enrolled) else (1 if has_secboot else 2)) if secure_boot else 0
        candidates.append((rank, name, code_path, vars_path))
    if candidates:
        return min(candidates)[2:]
    readable = lambda paths: next((p for p in paths if os.path.isfile(p) and os.access(p, os.R_OK)), None)
    return readable(p for p in guest["code"] if secure_boot or "secboot" not in os.path.basename(p)), readable(guest["vars"])


def ensure_ovmf_vars(state_dir: PathLike, template: PathLike, *, filename: str = "ovmf-vars.fd") -> Path:
    """Copy OVMF VARS once without overwriting a concurrently created file."""
    dest = Path(state_dir) / filename
    if not os.path.lexists(dest):
        with suppress(FileExistsError):
            config.atomic_write_bytes(dest, Path(template).read_bytes(), 0o600, exclusive=True)
    if not stat.S_ISREG(dest.lstat().st_mode):
        raise ValueError(_("OVMF variables are not a regular file: {path}").format(path=dest))
    return dest


def _validate_qemu_opt_path(path: PathLike, label: str = "path") -> str:
    """Reject commas and control chars in paths embedded in QEMU/helper comma-separated options."""
    s = os.fspath(path)
    if not s or "," in s or any(ord(c) < 32 or ord(c) == 127 for c in s):
        raise ValueError(f"invalid {label} {s!r}: must not be empty or contain commas or control characters")
    return s


def validate_sock_path(path: PathLike, label: str = "socket") -> str:
    """Validate an AF_UNIX socket path safe for QEMU -qmp/-chardev (no commas, <=100 bytes)."""
    s = os.fspath(path)
    if not os.path.isabs(s) or not _SOCK_PATH_RE.fullmatch(s) or len(s) > 100:
        raise ValueError(f"invalid {label} path {s!r}: absolute, [A-Za-z0-9._/-], at most 100 bytes")
    return s


def qmp_command(sock_path: PathLike, command: str, timeout: float = 5.0, *, expected_uid=None,
                cancel_fd=None, signal_fd=None, checkpoint=None):
    """Send one QMP command (greeting -> qmp_capabilities -> command) and return its 'return' value."""
    if not math.isfinite(timeout) or timeout <= 0:
        raise ValueError("QMP timeout must be positive and finite")
    # The timeout is for the whole exchange, not each read: QMP can send
    # unsolicited events, and a peer can drip-feed a single reply.
    deadline = time.monotonic() + timeout
    pending = bytearray()

    def message(sock):
        if (left := deadline - time.monotonic()) <= 0:
            raise TimeoutError("QMP exchange timed out")
        while (end := pending.find(b"\n")) < 0:
            if len(pending) == 65536:
                raise RuntimeError("QMP message exceeds 64 KiB")
            if cancel_fd is not None or signal_fd is not None:
                if (left := deadline - time.monotonic()) <= 0:
                    raise TimeoutError("QMP exchange timed out")
                poll = select.poll()
                for fd in (sock, cancel_fd, signal_fd):
                    if fd is not None:
                        poll.register(fd, select.POLLIN)
                for fd, _event in poll.poll(math.ceil(left * 1000)):
                    if fd == cancel_fd:
                        raise _StartupError(143, _("VM startup cancelled by stop"))
                    if fd == signal_fd:
                        with suppress(BlockingIOError):
                            os.read(fd, 65536)
                        if checkpoint is not None:
                            checkpoint()
            if (left := deadline - time.monotonic()) <= 0:
                raise TimeoutError("QMP exchange timed out")
            sock.settimeout(left)
            chunk = sock.recv(min(4096, 65536 - len(pending)))
            if not chunk:
                raise RuntimeError("QMP closed the connection")
            pending.extend(chunk)
        msg = json.loads(pending[:end])
        del pending[:end + 1]
        if not isinstance(msg, dict):
            raise RuntimeError("unexpected QMP message")
        return msg

    if (left := deadline - time.monotonic()) <= 0:
        raise TimeoutError("QMP exchange timed out")
    with locachy_sys.connect_unix_socket(sock_path, timeout=left, expected_uid=expected_uid) as sock:
        if "QMP" not in message(sock):
            raise RuntimeError("unexpected QMP greeting")
        for request, failure in (("qmp_capabilities", "capabilities rejected"), (command, f"{command} failed")):
            if (left := deadline - time.monotonic()) <= 0:
                raise TimeoutError("QMP exchange timed out")
            sock.settimeout(left)
            sock.sendall((json.dumps({"execute": request}) + "\n").encode("utf-8"))
            while "return" not in (msg := message(sock)):
                if "error" in msg:
                    raise RuntimeError(f"QMP {failure}: {msg['error']}")
        return msg["return"]


def qmp_shutdown(
    sock_path: PathLike, *, wait_s: float = 15.0, quit_after: bool = True,
    powerdown_only: bool = False, timeout: float = 5.0, expected_uid=None,
) -> None:
    """Cleanly shut down a QEMU instance via QMP (system_powerdown -> wait -> optional quit)."""
    sock = Path(os.fspath(sock_path))
    if not sock.exists():
        return
    try:
        qmp_command(sock, "system_powerdown", timeout=timeout, expected_uid=expected_uid)
    except (OSError, RuntimeError, ValueError) as exc:
        if not powerdown_only and not sock.exists():
            return
        raise RuntimeError(f"QMP system_powerdown failed on {sock}: {exc}") from None
    if powerdown_only:
        return
    deadline = time.monotonic() + float(wait_s)
    while sock.exists() and time.monotonic() < deadline:
        time.sleep(0.2)
    quit_err: Optional[Exception] = None
    if quit_after:
        try:
            qmp_command(sock, "quit", timeout=timeout, expected_uid=expected_uid)
        except (OSError, RuntimeError, ValueError) as exc:
            quit_err = exc
    quit_deadline = time.monotonic() + (min(float(timeout), 5.0) if quit_after else 0.0)
    while True:
        try:
            with locachy_sys.connect_unix_socket(sock, timeout=1.0, expected_uid=expected_uid):
                pass
        except (FileNotFoundError, ConnectionRefusedError):
            return
        except OSError:
            pass
        if time.monotonic() >= quit_deadline:
            break
        time.sleep(0.1)
    if quit_err is not None:
        raise RuntimeError(f"QMP quit failed on {sock}: {quit_err}") from None
    reason = "after QMP quit" if quit_after else f"within {wait_s}s after QMP system_powerdown"
    raise RuntimeError(f"QEMU did not exit {reason} ({sock} is still active)")


def find_virtiofsd(*, missing_msg: Optional[str] = None) -> str:
    """Locate virtiofsd: LOCACHY_VIRTIOFSD, then PATH, then standard install paths."""
    override = os.environ.get("LOCACHY_VIRTIOFSD", "").strip()
    for candidate in [override] if override else ["virtiofsd", *VIRTIOFSD_CANDIDATES]:
        if found := shutil.which(candidate):
            return found
    raise RuntimeError(f"LOCACHY_VIRTIOFSD is not executable: {override!r}" if override else
                       missing_msg or "virtiofsd is required for VM shares (install the virtiofsd package)")


def virtiofsd_argv(host_dir: PathLike, sock_path: PathLike, *, binary: Optional[str] = None,
                   readonly: bool = False, sandbox: Optional[str] = None) -> list[str]:
    """Build Rust virtiofsd command line (validating socket path and sandbox mode)."""
    vfs_bin = binary or find_virtiofsd()
    sock = validate_sock_path(sock_path, "virtiofs socket")
    host = _validate_qemu_opt_path(host_dir, "virtiofs shared dir")
    env_sb = "" if locachy_sys.is_host_init_root() else os.environ.get("LOCACHY_VIRTIOFSD_SANDBOX", "")
    sb = (sandbox if sandbox is not None else (env_sb or "namespace")).strip() or "namespace"
    if sb not in ("namespace", "chroot", "none"):
        raise ValueError(f"invalid LOCACHY_VIRTIOFSD_SANDBOX: {sb!r}")
    return [vfs_bin, f"--socket-path={sock}", f"--shared-dir={host}", f"--sandbox={sb}",
            "--cache=auto", *(["--readonly"] if readonly else [])]


def swtpm_argv(state_dir: PathLike, sock_path: PathLike, *, binary: Optional[str] = None) -> list[str]:
    return [
        binary or os.environ.get("LOCACHY_SWTPM", "").strip() or "swtpm",
        "socket", "--tpm2", "--tpmstate", f"dir={_validate_qemu_opt_path(state_dir, 'swtpm state dir')}",
        "--ctrl", f"type=unixio,path={validate_sock_path(sock_path, 'swtpm socket')}",
    ]


passt_argv = lambda sock_path, *, binary=None: [
    binary or os.environ.get("LOCACHY_PASST", "").strip() or "passt",
    "-q", "-f", "--socket", validate_sock_path(sock_path, "passt socket"),
]


def _pid_gone(pid: Optional[int]) -> bool:
    """True once pid has exited or is a zombie (None: no pid to watch)."""
    if pid is None:
        return False
    try:
        fields = Path(f"/proc/{pid}/stat").read_text(encoding="ascii", errors="replace").rsplit(")", 1)[1].split()
        return bool(fields) and fields[0] in ("Z", "X")
    except (FileNotFoundError, ProcessLookupError):
        return True
    except OSError:  # hidden from this user, so it is there
        return False


class _StartupError(RuntimeError):
    def __init__(self, status, detail):
        super().__init__(detail)
        self.status = status if status > 0 else 128 - status if status < 0 else 1


def wait_socket(sock_path: PathLike, proc: Optional[subprocess.Popen] = None,
                *, pid: Optional[int] = None, timeout: float = 5.0, require_socket_mode: bool = False, label: str = "helper",
                log_fd: Optional[int] = None, checkpoint=None, run_fd=None, signal_fd=None, helpers=(),
                cancel_fd=None, qmp=False) -> None:
    """Wait for the helper's socket binding or process exit (never consume its connection)."""
    p = Path(sock_path)
    with ExitStack() as stack:
        directory = p.parent if run_fd is None else f"/proc/self/fd/{run_fd}"
        notify = locachy_sys.inotify_open([directory], 0x180)  # IN_CREATE | IN_MOVED_TO
        if notify is None:
            raise RuntimeError(f"cannot watch {directory} for {label} socket creation")
        stack.enter_context(locachy_sys.owned_fd(notify))
        wait = [fd for fd in (notify, signal_fd, cancel_fd) if fd is not None]
        target = proc.pid if proc is not None else pid
        for child in [*(p.pid for p in helpers), *([] if target is None else [target])]:
            try:
                wait.append(stack.enter_context(locachy_sys.owned_fd(os.pidfd_open(child))))
            except ProcessLookupError:
                pass  # poll below will report that it is gone
        poll = select.poll()
        for fd in wait:
            poll.register(fd, select.POLLIN)
        # A finite timeout remains only for callers specifying a readiness limit.
        deadline = None if timeout is None else time.monotonic() + float(timeout)
        while True:
            if checkpoint is not None:
                checkpoint()
            for child, name, log in ((proc, label, log_fd), *((h, h.label, h.log_fd) for h in helpers)):
                if child is not None and child.poll() is not None:
                    detail = os.pread(log, 65536, 0).decode("utf-8", "replace").strip() if log is not None else ""
                    raise _StartupError(child.returncode, f"{name} exited ({child.returncode}) "
                                        + (f"before it made {p}" if child is proc else "during VM startup")
                                        + (f": {detail.splitlines()[-1]}" if detail else ""))
            if _pid_gone(pid):
                raise RuntimeError(f"{label} ended before it made {p}")
            with suppress(FileNotFoundError):
                info = os.stat(p if run_fd is None else p.name, dir_fd=run_fd, follow_symlinks=False)
                if require_socket_mode and not stat.S_ISSOCK(info.st_mode):
                    raise RuntimeError(f"{label} did not bind a socket at {p}")
                if not qmp:
                    return
                try:
                    qmp_command(p, "query-status", cancel_fd=cancel_fd, signal_fd=signal_fd, checkpoint=checkpoint,
                                expected_uid=info.st_uid)
                    return
                except (ConnectionRefusedError, FileNotFoundError):
                    # Linux reports the listening transition in /proc/net/unix
                    # but does not notify readers there. Retry the actual QMP
                    # handshake while the process is alive, never on a deadline.
                    pass
                except (OSError, RuntimeError, ValueError):
                    if proc is None or proc.poll() is None:
                        raise
                    continue  # report the actual exit status and QEMU log
            left = None if deadline is None else deadline - time.monotonic()
            if left is not None and left <= 0:
                raise RuntimeError(f"{label} socket did not appear: {p}")
            retry = 10 if qmp and p.is_socket() else None
            delay = retry if left is None else min(math.ceil(left * 1000), retry or math.inf)
            for fd, _event in poll.poll(delay):
                if fd == cancel_fd:
                    raise _StartupError(143, _("VM startup cancelled by stop"))
                if fd in (notify, signal_fd):
                    with suppress(BlockingIOError):
                        os.read(fd, 65536)


def stop_processes(targets: Sequence[Union[subprocess.Popen, int]], *, grace: float = 2.0,
                   unlink: Sequence[Optional[PathLike]] = ()) -> None:
    """Terminate Popen/int PIDs (SIGTERM -> grace -> SIGKILL), then unlink paths."""
    for signum, wait in ((signal.SIGTERM, grace), (signal.SIGKILL, 2.0)):
        alive = [x for x in targets
                 if (x.poll() is None if isinstance(x, subprocess.Popen) else x > 0 and not _pid_gone(x))]
        for target in alive:
            with suppress(OSError):
                target.send_signal(signum) if isinstance(target, subprocess.Popen) else os.kill(target, signum)
        deadline = time.monotonic() + float(wait)
        while time.monotonic() < deadline and any(
                x.poll() is None if isinstance(x, subprocess.Popen) else x > 0 and not _pid_gone(x) for x in targets):
            time.sleep(0.02)
    for path in filter(None, unlink):
        with suppress(OSError):
            Path(path).unlink(missing_ok=True)


def resolve_virtiofs_shares(shares, *, tag_pattern=r"[A-Za-z0-9_.-]+", label="share"):
    """Validate directory exports; each is given at its real path."""
    seen, resolved = set(), []
    for share in shares:
        host = _validate_qemu_opt_path(share["host"], "virtiofs shared dir")
        tag = share["tag"]
        if not os.path.isabs(host) or not os.path.isdir(host):
            raise ValueError(f"{label} needs an absolute existing directory: {host!r}")
        if not isinstance(tag, str) or not re.fullmatch(tag_pattern, tag):
            raise ValueError(f"invalid {label} tag {tag!r}: expected {tag_pattern}")
        if share.get("mode", "rw") not in ("ro", "rw"):
            raise ValueError(f"invalid {label} mode {share['mode']!r}; expected ro or rw")
        if tag in seen:
            raise ValueError(f"duplicate {label} tag: {tag}")
        seen.add(tag)
        resolved.append(dict(share, host=os.path.realpath(host)))
    return resolved


virtiofs_endpoints = lambda shares, run_dir, prefix: [
    (share["tag"], validate_sock_path(Path(run_dir) / f"{prefix}-{idx}.sock", "virtiofs socket"))
    for idx, share in enumerate(shares)
]


class VMSession:
    """Signal and child state for one launch. Ownership transfers only after readiness."""

    def __init__(self):
        self.qemu = None
        self.pending_signal = None
        self.cleaning = False

    def forward_stop(self, signum, _frame):
        if self.cleaning:
            return
        self.pending_signal = signum
        if self.qemu is not None and self.qemu.poll() is None:
            with suppress(OSError):
                self.qemu.send_signal(signal.SIGTERM)

    def checkpoint(self):
        if self.pending_signal is not None:
            raise SystemExit(128 + self.pending_signal)


def run_vm_session(argv, *, shares=(), share_sockets=(), run_fd=None, prefix=(),
                   virtiofs_binary=None, sandbox=None, tpm=None, tpm_binary=None, tpm_require_socket_mode=True,
                   passt: Optional[PathLike] = None, helper_error=None,
                   signals=(signal.SIGTERM, signal.SIGINT), abort_on_signal=False, cleanup_paths=(),
                   qemu_options=None, on_helpers=None, on_start=None,
                   ready=None, qmp_ready=None, detach=False, qemu_grace=0.0, helper_grace=5.0, socket_owner=None, cancel_fd=None,
                   signals_after_helpers=None):  # the last release's tools, until the rebuild: ignored
    """Start helpers (virtiofsd/swtpm/passt) and QEMU under prefix; foreground returns exit code, detach returns (qemu, helpers)."""
    if shares and run_fd is None:
        raise ValueError(_("virtiofs shares require a validated run directory descriptor"))
    if detach and ready is None and not qmp_ready:
        raise ValueError(_("a detached VM requires a readiness check"))
    session = VMSession()
    helpers: list[subprocess.Popen] = []
    sockets: list[tuple[Path, int | None]] = []
    keep = False
    def checkpoint():
        if cancel_fd is not None and locachy_sys.pidfd_exited(cancel_fd):
            raise _StartupError(143, _("VM startup cancelled by stop"))
        if abort_on_signal and not detach:
            session.checkpoint()

    # No preexec_fn: a caller with threads must run no Python between fork and exec.
    def start_helper(label, command, sock, *, log_fd=None, require_socket_mode=True, directory=None, activation=None, ready_path=None):
        fd = run_fd if directory is not None and directory == sock.parent else None
        for path in (sock,) if ready_path is None else (sock, ready_path):
            with suppress(FileNotFoundError):
                os.unlink(path if fd is None else path.name, dir_fd=fd)
            sockets.append((path, fd))
        with ExitStack() as stack:
            inherited = ()
            if activation is not None:
                listener = stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_STREAM))
                listener.bind(os.fspath(sock))
                if socket_owner is not None:
                    os.chown(sock if fd is None else sock.name, *socket_owner, dir_fd=fd, follow_symlinks=False)
                listener.listen(1)
                inherited = (listener.fileno(),)
                command[activation] = ("--fd=" if activation == 1 else "type=unixio,fd=") + str(inherited[0])
            helpers.append(subprocess.Popen([*prefix, *command], stdin=subprocess.DEVNULL, stdout=log_fd,
                                            stderr=None if log_fd is None else subprocess.STDOUT,
                                            pass_fds=inherited, start_new_session=detach))
            helpers[-1].label, helpers[-1].log_fd = label, log_fd  # what a later wait says when it has ended
        wait_socket(ready_path or sock, proc=helpers[-1], require_socket_mode=require_socket_mode, label=label,
                    log_fd=log_fd, checkpoint=checkpoint, run_fd=fd, signal_fd=signal_fd, timeout=None,
                    helpers=helpers[:-1], cancel_fd=cancel_fd)

    with ExitStack() as sig_stack:
        signal_fd = sig_stack.enter_context(locachy_sys.SignalWakeup(dict.fromkeys(signals, session.forward_stop))) if not detach else None
        try:
            try:
                if tpm is not None:
                    state_dir, sock = Path(tpm[0]), Path(validate_sock_path(tpm[1], "swtpm socket"))
                    with locachy_sys.owned_fd(locachy_sys.open_checked_dir(state_dir, owner=os.geteuid(), create_mode=0o700)):
                        start_helper("swtpm", swtpm_argv(state_dir, sock, binary=tpm_binary), sock,
                                     require_socket_mode=tpm_require_socket_mode, directory=state_dir.parent,
                                     activation=-1 if tpm_require_socket_mode else None)
                # Daemon N writes virtiofsd-N.log through run_fd (O_EXCL, no-follow).
                vfs_bin = (virtiofs_binary or find_virtiofsd()) if shares else None
                for idx, (share, raw_sock) in enumerate(zip(shares, share_sockets, strict=True)):
                    checkpoint()
                    sock = Path(validate_sock_path(raw_sock, "virtiofs socket"))
                    log = f"virtiofsd-{idx}.log"
                    try:
                        with suppress(FileNotFoundError):
                            os.unlink(log, dir_fd=run_fd)
                        log_fd = os.open(log, os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC,
                                         0o644, dir_fd=run_fd)
                    except OSError as exc:
                        raise RuntimeError(f"cannot make {log} afresh for the virtiofsd of {share['tag']!r}: "
                                           f"{exc.strerror or exc} (an entry put there meanwhile is refused)") from exc
                    sig_stack.enter_context(locachy_sys.owned_fd(log_fd))
                    start_helper(f"virtiofsd for {share['tag']!r}", virtiofsd_argv(
                        share["host"], sock, binary=vfs_bin, readonly=share.get("mode") == "ro", sandbox=sandbox),
                        sock, log_fd=log_fd, directory=sock.parent, activation=1)
                if passt is not None:
                    checkpoint()
                    sock = Path(validate_sock_path(passt, "passt socket"))
                    # passt creates its PID file after tap_backend_init listens.
                    pid_file = sock.with_suffix(".pid")
                    start_helper("passt", [*passt_argv(sock), "--pid", str(pid_file)], sock,
                                 require_socket_mode=False, ready_path=pid_file)
            except (OSError, RuntimeError, ValueError) as exc:
                if helper_error is not None:
                    raise helper_error(str(exc)) from exc
                raise
            if on_helpers is not None:
                on_helpers(helpers)
            checkpoint()
            options = dict(qemu_options or {})
            if detach:
                options.setdefault("start_new_session", True)
            qemu = session.qemu = subprocess.Popen([*prefix, *argv], **options)
            if on_start is not None:
                on_start(qemu)
            if session.pending_signal is not None:
                session.forward_stop(session.pending_signal, None)
            if qmp_ready:
                output = options.get("stdout")
                wait_socket(qmp_ready, proc=qemu, require_socket_mode=True, label="QEMU", timeout=None,
                            log_fd=output.fileno() if hasattr(output, "fileno") else None,
                            qmp=True, helpers=helpers, signal_fd=signal_fd, cancel_fd=cancel_fd, checkpoint=checkpoint)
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
                    if (qemu := session.qemu) is not None:
                        stop_processes([qemu], grace=qemu_grace)
                        qemu.wait()  # a killed QEMU keeps its disks and devices until it is gone, which can take seconds
                finally:
                    stop_processes(helpers, grace=helper_grace, unlink=cleanup_paths)
                    for sock, fd in sockets:
                        with suppress(FileNotFoundError):
                            os.unlink(sock if fd is None else sock.name, dir_fd=fd)


_BACKING_UNSPECIFIED = object()


def detect_disk_format(path: PathLike, *, backing=_BACKING_UNSPECIFIED, force_format=None) -> str:
    """Identify a supported image, enforcing a backing policy only when supplied."""
    qemu_img = shutil.which("qemu-img")
    if not qemu_img:
        raise RuntimeError("qemu-img is required")
    fixed = ["-f", force_format] if force_format else []
    res = locachy_sys.capture_command([qemu_img, "info", "--output=json", *fixed, os.fspath(path)],
                                      text=True, timeout=30, check=False)
    if res.returncode != 0:
        raise RuntimeError(f"not an image qemu-img can read: {path}: {locachy_sys.command_detail(res)}")
    try:
        info = json.loads(res.stdout)
        fmt = info["format"]
    except (ValueError, KeyError, TypeError) as exc:
        raise RuntimeError(f"not an image qemu-img can read: {path}") from exc
    if fmt not in ("raw", "qcow2"):
        raise RuntimeError(f"has format {fmt}: only raw and qcow2 are taken")
    if fmt == "qcow2":
        data = info.get("format-specific", {}).get("data", {})
        if "data-file" in data or data.get("data-file-raw"):
            raise RuntimeError(f"{path}: qcow2 images with an external data file are refused")
        attached = info.get("full-backing-filename") or info.get("backing-filename")
        if backing is not _BACKING_UNSPECIFIED:
            try:
                matches = not attached if backing is None else bool(attached) and os.path.samefile(attached, backing)
            except OSError:
                matches = False
            if not matches:
                raise RuntimeError(_("{path}: qcow2 image has an unexpected backing file").format(path=path))
    return fmt


def create_qcow2_overlay(base_disk: PathLike, overlay: PathLike, *, dir_fd: Optional[int] = None,
                         backing_format: Optional[str] = None, replace: bool = False,
                         prefix: Sequence[str] = ()) -> Path:
    """Create a qcow2 overlay (O_CREAT|O_EXCL|O_NOFOLLOW via dir_fd) backed by absolute base_disk."""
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
            with suppress(FileNotFoundError):
                os.stat(out.name, dir_fd=dfd, follow_symlinks=False)
                return out
        fmt = backing_format or detect_disk_format(base_disk)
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


qemu_gtk_display = lambda spec: (
    spec if spec != "gtk" and not spec.startswith("gtk,")
    else (s := "gtk,gl=off" if spec == "gtk" and os.environ.get("WAYLAND_DISPLAY") else spec)
         + ("" if "window-close=" in s else ",window-close=off")
)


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
    serial_sock: Optional[str] = None,
    tpm_sock: Optional[str] = None,
    share_sockets: Sequence[tuple[str, str]] = (),
    qmp_sock: Optional[str] = None, sandbox: bool = True,
    enable_kvm: Optional[bool] = None,
    iothread_id: str = "io0", monitor_sock: Optional[str] = None,
    cloud_init: Optional[str] = None,
) -> list[str]:
    """Canonical QEMU argv builder for all LOCachy VMs (custom, winmaint, compute)."""
    for label, val, choices in (("disk bus", disk_bus, DISK_DEVICES),
                                ("NIC", nic, NIC_MODELS),
                                ("netdev", net, ("none", "user", "passt")),
                                ("GPU", gpu, ("2d", "virtio-vga", "gl", "std"))):
        if val not in choices:
            raise ValueError(f"unknown {label} {val!r}")

    raw_qemu = qemu_command(qemu)
    qemu_bin = qemu or (shutil.which(raw_qemu) or raw_qemu)
    arch = guest_arch(raw_qemu)
    guest = GUESTS[arch["arch"]]
    kvm = os.access("/dev/kvm", os.R_OK | os.W_OK) if enable_kvm is None else bool(enable_kvm)
    use_uefi = bool(uefi or (ovmf_code and ovmf_vars))
    use_smm = guest["smm"] and ((os_kind == "windows" and use_uefi) if smm is None else bool(smm))
    cpu = (guest["windows_cpu"] if os_kind == "windows" else "host") if kvm else guest["tcg_cpu"]
    accel = None if enable_kvm is True else ("kvm" if kvm else "tcg")
    machine = (arch["qemu_machine"] + (f",accel={accel}" if accel else "") + (",smm=on" if use_smm else "")
               + (",memory-backend=mem" if share_sockets else ""))
    tag = f"{tag_prefix}[{name}]" if name else tag_prefix
    argv = [qemu_bin, "-name", tag, *(["-enable-kvm"] if enable_kvm is True else []),
            "-machine", machine, "-cpu", cpu, "-smp", str(int(cpus)), "-m", str(int(memory_mib))]
    if share_sockets:
        argv += ["-object", f"memory-backend-memfd,id=mem,size={int(memory_mib)}M,share=on"]

    if not (ovmf_code and ovmf_vars) and (uefi or not guest["bios"]):
        if uefi and not state_dir:
            raise ValueError("state_dir is required when uefi=True")
        code, vars_tpl = find_ovmf_pair(secure_boot=(os_kind == "windows"), qemu_bin=qemu_bin)
        if not code or (uefi and not vars_tpl):
            raise RuntimeError(f"UEFI firmware (edk2) for {arch['arch']} virtual machines is not installed")
        if uefi:
            ovmf_code, ovmf_vars = code, ensure_ovmf_vars(state_dir, vars_tpl)
        else:  # nothing else would start this machine; its UEFI variables are not kept
            argv += ["-bios", code]
    if ovmf_code and ovmf_vars:
        argv += ["-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={_validate_qemu_opt_path(ovmf_code, 'OVMF code')}",
                 "-drive", f"if=pflash,format=raw,unit=1,file={_validate_qemu_opt_path(ovmf_vars, 'OVMF vars')}"]

    if sandbox:
        spawn_policy = "allow" if (net == "passt" and not passt_sock) else "deny"
        argv += ["-sandbox", f"on,obsolete=deny,elevateprivileges=deny,spawn={spawn_policy},resourcecontrol=deny"]

    disk_path = _validate_qemu_opt_path(disk_path, "disk path")
    drive = f"file={disk_path},format={disk_fmt},if=none,id={disk_drive_id},cache=none,aio={aio}" + (",discard=unmap" if discard_drive else "")
    if disk_bus == "virtio":
        argv += ["-object", f"iothread,id={iothread_id}"]
    if guest["controller"] and (disk_bus == "sata" or iso or virtio_iso or cloud_init):
        argv += ["-device", guest["controller"]]
    dev = (DISK_DEVICES[disk_bus] or guest["disk"]).format(
        drive=disk_drive_id, thread=iothread_id, discard=",discard=on" if discard_device else "")
    if disk_serial and disk_bus != "sata":
        dev += f",serial={disk_serial}"
    argv += ["-drive", drive, "-device", dev]

    if rng:
        argv += ["-object", "rng-builtin,id=rng0", "-device", "virtio-rng-pci,rng=rng0"]
    for media_path, drive_id, ide_bus, boot in ((iso, "cd0", iso_bus, iso_boot), (virtio_iso, "cd1", virtio_bus, False)):
        if media_path:
            media_path = _validate_qemu_opt_path(media_path, "CD-ROM image")
            argv += ["-drive", f"file={media_path},format=raw,media=cdrom,readonly=on,if=none,id={drive_id}",
                     "-device", guest["cdrom"].format(drive=drive_id, bus=ide_bus) + (",bootindex=1" if boot else "")]
    if cloud_init:
        cloud_init = _validate_qemu_opt_path(cloud_init, "cloud-init image")
        argv += ["-drive", f"file={cloud_init},format=raw,media=cdrom,readonly=on"
                 + (",if=none,id=ci0" if guest["controller"] else "")]
        if guest["controller"]:
            argv += ["-device", guest["cdrom"].format(drive="ci0")]

    has_window = bool(vnc) or display != "none"
    if gpu == "virtio-vga":
        argv += ["-vga", "none", "-device", guest["2d"]]
    elif has_window and gpu != "std":
        argv += ["-device", guest["gl" if gpu == "gl" else "2d"]]

    if has_window or seed or rng:
        argv += ["-device", "qemu-xhci,id=xhci"]
    if has_window or rng:
        argv += [arg for device in guest["input"] for arg in ("-device", device + ",bus=xhci.0")]
    if seed:
        seed = _validate_qemu_opt_path(seed, "seed image")
        argv += ["-drive", f"file={seed},format=raw,readonly=on,if=none,id={seed_id}",
                 "-device", f"usb-storage,drive={seed_id},bus=xhci.0,removable=on"]

    if not vnc:
        if display in ("gtk", "sdl") and gpu in ("2d", "gl"):
            display += f",gl={'on' if gpu == 'gl' else 'off'},window-close=off"
        elif display.startswith("gtk"):
            display = qemu_gtk_display(display)
        elif display.partition(",")[0] == "sdl" and "window-close=" not in display:
            display += ",window-close=off"
    argv += [flag.format(display=display, vnc=vnc) for flag in DISPLAY_FLAGS[bool(vnc)]]

    if serial_sock:
        argv += ["-chardev", f"socket,id=ser0,path={validate_sock_path(serial_sock, 'serial socket')},server=on,wait=off",
                 "-serial", "chardev:ser0"]
    for flag, sock, label in (("-monitor", monitor_sock, "monitor socket"), ("-qmp", qmp_sock, "QMP socket")):
        if sock:
            argv += [flag, f"unix:{validate_sock_path(sock, label)},server=on,wait=off"]

    net_mode, sock, forward = net, "", ""
    if net == "user" and ssh_port is not None and (port := int(ssh_port)) > 0:
        if not 1024 <= port <= 65535:
            raise ValueError(f"invalid VM ssh_port: {port}")
        forward = f",hostfwd=tcp:127.0.0.1:{port}-:22"
    elif net == "passt" and passt_sock:
        net_mode, sock = "stream", validate_sock_path(passt_sock, "passt socket")
    elif net == "passt" or (net == "user" and rng):
        net_mode = "device"
    argv += [flag.format(net=net, nic=NIC_MODELS[nic], sock=sock, forward=forward)
             for flag in NETDEV_FLAGS[net_mode]]

    if audio:
        argv += ["-audiodev", "pa,id=snd0", "-device", "ich9-intel-hda", "-device", "hda-duplex,audiodev=snd0"]
    if tpm_sock:
        argv += ["-chardev", f"socket,id=chrtpm,path={validate_sock_path(tpm_sock, 'TPM socket')}",
                 "-tpmdev", "emulator,id=tpm0,chardev=chrtpm", "-device", f"{guest['tpm']},tpmdev=tpm0"]
    for idx, (sh_tag, sock) in enumerate(share_sockets):
        argv += ["-chardev", f"socket,id=vfs{idx},path={validate_sock_path(sock, 'virtiofs socket')}",
                 "-device", f"vhost-user-fs-pci,queue-size=1024,chardev=vfs{idx},tag={sh_tag}"]
    return argv


def _vm_state_dir(path, uid):
    """Create the operator's leaf under a pinned, root-owned state directory."""
    with locachy_sys.owned_fd(locachy_sys.open_dir_nofollow(path.parent.parent, path_only=True)) as parent:
        with locachy_sys.owned_fd(locachy_sys.open_checked_dir(
                path.parent.name, dir_fd=parent, owner=os.geteuid(), create_mode=0o711)) as root:
            # A restrictive launch umask must not block the operator's traversal.
            os.fchmod(root, os.fstat(root).st_mode & 0o777 | 0o111)
            open_leaf = partial(locachy_sys.open_checked_dir, path.name, dir_fd=root, forbidden_mode=0o077)
            try:
                fd = open_leaf(owner=os.geteuid(), create_mode=0o700, new=True)
            except FileExistsError:
                with locachy_sys.owned_fd(open_leaf(owner=uid)):
                    return
            with locachy_sys.owned_fd(fd):
                os.fchown(fd, uid, -1)


def _bind_home(args):
    """Open the sources as the app user; mount the pinned inodes as root, in order.

    args.shares holds HOW SOURCE TARGET triples: bind, recursive (a slave of the source's mounts),
    or canonical (refused when a symlink is on the way).
    """
    import ctypes
    from locachy_storage import MS_BIND, MS_REC, StorageError, _syscall_mount

    uid = args.uid
    shares = list(zip(*[iter(args.shares)] * 3, strict=True))
    gid = locachy_sys.primary_user(uid).pw_gid
    libc = ctypes.CDLL(None, use_errno=True)
    groups = os.getgroups()
    with ExitStack() as stack:
        os.setgroups([])
        previous_gid, previous_uid = libc.setfsgid(gid), libc.setfsuid(uid)
        try:
            if libc.setfsuid(-1) != uid or libc.setfsgid(-1) != gid:
                raise PermissionError(_("cannot open the shared directory as the app user"))
            sources = []
            for how, path, _target in shares:
                source = Path(path).resolve(strict=True)
                if how == "canonical" and source != Path(path):
                    raise ValueError(_("shared directory goes through a symlink: {path}").format(path=path))
                sources.append(stack.enter_context(locachy_sys.owned_fd(locachy_sys.open_dir_nofollow(source, path_only=True))))
        finally:
            libc.setfsuid(previous_uid)
            libc.setfsgid(previous_gid)
            os.setgroups(groups)
        for src, (how, path, target) in zip(sources, shares):
            with locachy_sys.owned_fd(locachy_sys.open_dir_nofollow(target, path_only=True)) as dst:
                try:
                    _syscall_mount(f"/proc/self/fd/{src}", f"/proc/self/fd/{dst}", None,
                                   MS_BIND | (MS_REC if how == "recursive" else 0))
                except StorageError as exc:
                    raise RuntimeError(_("cannot share {source} at {target}: {error}").format(
                        source=path, target=target, error=exc)) from exc
            if how == "recursive":
                subprocess.run(["mount", "--make-rslave", "--", target], check=True)


def _remove_state(args):
    path = args.path
    with suppress(FileNotFoundError), locachy_sys.owned_fd(
            locachy_sys.open_dir_nofollow(path.parent, path_only=True)) as parent:
        # shutil.rmtree uses fd-relative, no-follow recursion on Linux.
        if stat.S_ISDIR(os.stat(path.name, dir_fd=parent, follow_symlinks=False).st_mode):
            shutil.rmtree(path.name, dir_fd=parent)
        else:
            os.unlink(path.name, dir_fd=parent)


def _prepare_vm(args: argparse.Namespace) -> list[str]:
    """Turn the locked launch snapshot into argv; keep the last launcher's record for one release."""
    name, path = args.name, Path(args.config)
    fields = sys.stdin.buffer.read().decode("utf-8").split("\0")
    if fields.pop() or len(fields) % 2 or "" in fields[::2]:
        raise ValueError(f"{name}: incomplete VM configuration snapshot")
    conf = dict(zip(fields[::2], fields[1::2]))
    kind = conf.get("vm_kind") or "custom"
    if kind not in VM_KIND_KEYS:
        raise ValueError(f'{name}: unknown vm_kind "{kind}" (expected winmaint, compute, or custom)')
    unknown = sorted(key for key in conf if key.startswith("vm_") and key not in VM_KEYS)
    if unknown:
        raise ValueError(f"{name}: unknown {unknown[0]} in {path} (the vm_* keys are a closed set: see VM-APPS.md)")
    for key in sorted((VM_KEYS - VM_SHARED - VM_KIND_KEYS[kind]).intersection(conf)):
        if not conf[key]:
            continue
        if key == "vm_name":
            reason = "applies to vm_kind compute only"
        elif kind == "compute" and key in ("vm_memory", "vm_cpus", "vm_iso"):
            reason = "does not apply to vm_kind compute (the VM keeps its own hardware)"
        else:
            reason = f"is for vm_kind custom only (vm_kind is {kind})"
        raise ValueError(f"{name}: {key} {reason}")
    vname = conf.get("vm_name") or name
    if kind == "compute" and not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9_.-]{0,63}", vname):
        raise ValueError(f"{name}: invalid vm_name ({vname})")
    if not 0 <= args.prefix_count <= len(args.launch):
        raise ValueError(f"{name}: invalid VM command prefix length")
    prefix, override = args.launch[:args.prefix_count], args.launch[args.prefix_count:]
    opts = {k: v for k in VM_KEYS if (v := conf.get(k, "").rstrip("\n"))}
    display = opts.get("vm_display", "gtk")
    saved = conf.get("command", "").rstrip("\n")
    declarative = kind == "custom" and not (override or saved)
    state_dir = Path(args.state_dir)

    warn = partial(print, f"locachy-app: {name}:", file=sys.stderr)

    for key, value in sorted(opts.items()):
        choices = VM_DOMAINS.get(key)
        if key == "vm_display" and declarative:
            choices = ("gtk", "sdl", "none")
        if key == "vm_disk_bus":
            choices = tuple(DISK_DEVICES) if kind == "custom" else ("virtio", "nvme")
        if choices and value not in choices:
            if choices == ("0", "1"):
                raise ValueError(f"{name}: {key} must be 0 or 1")
            suffix = " for winmaint" if kind == "winmaint" else ""
            expected = " or ".join(choices) if len(choices) == 2 else ", ".join(choices[:-1]) + f", or {choices[-1]}"
            raise ValueError(f'{name}: unknown {key} "{value}"{suffix} (expected {expected})')
        pattern = {"vm_memory": r"[1-9][0-9]*", "vm_cpus": r"[1-9][0-9]*",
                   "vm_display": r"[A-Za-z0-9][A-Za-z0-9_,=.-]{0,63}"}.get(key)
        if pattern and not re.fullmatch(pattern, value):
            raise ValueError(f"{name}: invalid {key} ({value})")
        if key in VM_PATHS and not declarative:
            _validate_vm_path(name, state_dir, args.uid, key, value, kind=kind, prefix=prefix)

    _vm_state_dir(state_dir, args.uid if prefix else os.geteuid())
    compat = getattr(args, "cmd", "prepare-vm") == "prepare-vm"
    no_helpers = ["0", "0", ""] if compat else ["0"]
    if override:
        return no_helpers + override
    winmaint = os.environ.get("LOCACHY_WINMAINT_TOOL") or "/usr/local/bin/locachy-winmaint"
    if kind != "custom":
        tool = winmaint if kind == "winmaint" else os.environ.get("LOCACHY_COMPUTE_TOOL") or "/usr/local/bin/locachy-compute"
        if not os.access(tool, os.X_OK):
            raise RuntimeError(f"{name}: {tool} is not installed")
        argv = [tool, "vm", *(["run", vname] if kind == "compute" else []),
                "--display", display, "--qmp-sock", args.qmp]
        if kind == "winmaint":
            if args.want_net != "1":
                argv.append("--no-net")
            for key, flag in WINMAINT_OPTIONS.items():
                if value := opts.get(key):
                    argv += [flag, value]
        return no_helpers + argv

    base, disk = opts.get("vm_base"), opts.get("vm_disk")
    if saved:
        if base or disk:
            raise ValueError(f"{name}: command= is exclusive with vm_base and vm_disk (command= is a launcher, not a disk)")
        # Match the launcher's read -r -a: only the first line and shell IFS.
        argv = re.findall(r"[^ \t]+", (saved + " " + conf.get("arguments", "").rstrip("\n")).split("\n", 1)[0])
        if not argv:
            raise ValueError(f"{name} has no command (command= in {path})")
        return no_helpers + argv
    if not (base or disk):
        raise ValueError(f"{name}: custom VM needs command=, vm_base=, or vm_disk= in {path}")
    if base and disk:
        raise ValueError(f"{name}: set either vm_base= (overlay) or vm_disk= (direct image), not both")
    if opts.get("vm_audio") == "1" and not Path(args.pulse).is_socket():
        raise RuntimeError(f'{name}: vm_audio="1" needs the sound server (no restricted socket at {args.pulse})')
    plan_args = [name, args.qmp, args.want_net, args.state_dir, args.uid, opts]
    if prefix:
        result = locachy_sys.capture_command([*prefix, sys.executable, "-I", __file__, "plan-custom"],
                                             input_data=json.dumps(plan_args).encode(), check=False,
                                             timeout=450, stderr_limit=65536)
        if result.stderr:
            sys.stderr.buffer.write(result.stderr)
        if result.returncode:
            raise RuntimeError(f"{name}: cannot prepare its VM: {locachy_sys.command_detail(result)}")
        tpm, vfs_dir, record, command = json.loads(result.stdout)
    else:
        tpm, vfs_dir, record, command = _plan_custom(*plan_args)
    if record:
        changed = f"{name}: {path} changed during VM preparation; start it again"
        try:
            config.transaction(path, lambda original: config.edit_conf_bytes(original, record)
                               if original is not None and config.parse_conf_text(original.decode("utf-8")) == conf
                               else (_unused for _unused in ()).throw(ValueError(changed)))
        except config.ConflictError:
            raise ValueError(changed) from None
        warn("recorded " + " ".join(f'{k}="{v}"' for k, v in record.items()) + f" in {path}")
    if compat:
        return [tpm, str(int(bool(vfs_dir))), vfs_dir, *command]
    return ["1", sys.executable, "-I", __file__, "run-custom", str(state_dir), args.qmp, tpm, vfs_dir, "--", *command]


def _validate_vm_path(name, state_dir, uid, key, value, *, kind="custom", prefix=()):
    image = Path(value)
    _validate_qemu_opt_path(value, key)
    if not image.is_absolute():
        raise ValueError(f"{name}: {key} must be an absolute path: {value}")
    if kind == "custom":
        if any(part in (".", "..") for part in value.split("/")):
            raise ValueError(f"{name}: {key} has . or .. in it: {value}")
        root = state_dir.parent
        if image.is_relative_to(root) or image.resolve().is_relative_to(root.resolve()):
            raise ValueError(f"{name}: {key} is inside {root}, which remove deletes: {value}")
        if not image.exists():
            raise ValueError(f"{name}: {key} does not exist: {value}")
    if key in ("vm_iso", "vm_virtio_iso") and not image.is_file():
        raise ValueError(f"{name}: {key} must be a regular file (not a directory or a device): {value}")
    for flag, access in (("-r", "readable"), ("-w", "writable")):
        if flag == "-w" and key != "vm_disk":
            break
        allowed = (subprocess.run([*prefix, "test", flag, value], stdin=subprocess.DEVNULL).returncode == 0
                   if prefix else os.access(value, os.W_OK if flag == "-w" else os.R_OK, effective_ids=True))
        if not allowed:
            raise ValueError(f"{name}: {key} ({value}) is not {access} by uid {uid}")


def _plan_custom(name, qmp, want_net, state_dir, uid, opts):
    """Prepare image and firmware state with the same credentials as QEMU."""
    state_dir = Path(state_dir)
    for key in sorted(VM_PATHS & opts.keys()):
        _validate_vm_path(name, state_dir, uid, key, opts[key])
    base, disk = opts.get("vm_base"), opts.get("vm_disk")
    values = {**VM_DEFAULTS, **opts}
    warn = partial(print, f"locachy-app: {name}:", file=sys.stderr)
    os_kind, gpu = values["vm_os"], values["vm_gpu"]
    windows = os_kind == "windows"
    if windows and gpu == "gl":
        raise ValueError(f'{name}: vm_gpu="gl" (virgl) is for Linux guests only')
    qemu = qemu_command()
    for tool in (qemu, "qemu-img"):
        if not shutil.which(tool):
            raise RuntimeError(f"{name}: {tool} is not installed")
    disk_path = str(state_dir / "disk.qcow2") if base else disk
    if base:
        base_format = detect_disk_format(base)
        if not os.path.lexists(disk_path):
            # Best-effort on filesystems without NOCOW, before making an image.
            if chattr := shutil.which("chattr"):
                subprocess.run([chattr, "+C", state_dir], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            create_qcow2_overlay(base, disk_path, backing_format=base_format)
        if not stat.S_ISREG(os.lstat(disk_path).st_mode):
            raise ValueError(f"{name}: overlay is not a regular file: {disk_path}")
        disk_fmt = detect_disk_format(disk_path, backing=base, force_format="qcow2")
    else:
        # Remember the drive format so a guest writing a header to a raw disk
        # cannot make us reinterpret that disk on the next launch.
        format_file = state_dir / "disk-format.json"
        identity = os.stat(disk_path)
        formats = config.read_json_record(format_file, default={}, expect_dict=True)
        key = f"{identity.st_dev}:{identity.st_ino}"
        known = formats.get(key)
        if known not in (None, "raw", "qcow2"):
            raise ValueError(f"{name}: invalid recorded disk format in {format_file}")
        disk_fmt = detect_disk_format(disk_path, force_format=known)
        if known is None:
            config.write_json_record(format_file, {**formats, key: disk_fmt})

    iso, virtio_iso = (opts.get(key) for key in ("vm_iso", "vm_virtio_iso"))
    iso_boot, seed, record = True, None, {}
    if windows:
        blank = False
        try:
            out = locachy_sys.capture_tool(["qemu-img", "map", "--output=json", "-f", disk_fmt, os.fspath(disk_path)], timeout=30).stdout
            data = [e for e in json.loads(out) if e.get("data") and not e.get("zero")]
            if not data:
                blank = True
            elif disk_fmt == "raw" and sum(e["length"] for e in data) <= (1 << 20):
                with open(disk_path, "rb") as f:
                    blank = all(not (f.seek(e.get("offset", e["start"])) and False or f.read(e["length"]).strip(b"\0")) for e in data)
        except (OSError, RuntimeError, ValueError):
            blank = False
        winiso = os.environ.get("LOCACHY_WINISO_TOOL") or "/usr/local/bin/locachy-winiso"
        winmaint = os.environ.get("LOCACHY_WINMAINT_TOOL") or "/usr/local/bin/locachy-winmaint"

        if os.access(winiso, os.X_OK):
            for key, iso_kind in (("vm_iso", "windows"), ("vm_virtio_iso", "virtio-win")):
                if opts.get(key):
                    continue
                result = locachy_sys.capture_command([winiso, "path", iso_kind], timeout=90, text=True, check=False)
                supplied = result.stdout.rstrip("\n")
                if result.returncode == 0:
                    if os.path.isabs(supplied) and "\n" not in supplied and os.path.isfile(supplied):
                        _validate_vm_path(name, state_dir, uid, key, supplied)
                        opts[key] = supplied
                    else:
                        warn(f"locachy-winiso path {iso_kind} gave no usable path: none supplied")
                elif result.returncode != 3:
                    warn(f"locachy-winiso path {iso_kind} failed (status {result.returncode}): none supplied")
        explicit_iso = iso
        iso, virtio_iso = opts.get("vm_iso"), opts.get("vm_virtio_iso")
        if not explicit_iso:
            iso_boot = blank
            if not iso and blank:
                warn("its disk is blank and it has no Windows installation ISO: set vm_iso, or run locachy-winiso fetch windows")
        if virtio_iso:
            seed_path = state_dir / "drivers.img"
            seed_stat = None
            with suppress(FileNotFoundError, NotADirectoryError):
                seed_stat = seed_path.stat()
            if seed_stat and seed_stat.st_size and os.stat(virtio_iso).st_mtime_ns <= seed_stat.st_mtime_ns:
                seed = str(seed_path)
            elif not os.access(winmaint, os.X_OK):
                warn(f"no drivers seed: {winmaint} is not installed")
            else:
                result = locachy_sys.capture_command([winmaint, "driver-seed", "--virtio-iso", virtio_iso,
                                                      "--out", seed_path], text=True, timeout=300, check=False)
                if result.returncode:
                    warn(f"no drivers seed: locachy-winmaint driver-seed failed ({locachy_sys.command_detail(result)})")
                elif result.stdout.rstrip("\n") != str(seed_path) or not seed_path.exists() or not seed_path.stat().st_size:
                    warn(f"no drivers seed: locachy-winmaint driver-seed did not make {seed_path}")
                else:
                    seed = str(seed_path)
        ready = blank and seed
        record = {key: "virtio" if ready else fallback for key, fallback in
                  (("vm_disk_bus", "nvme"), ("vm_nic", "e1000e")) if not opts.get(key)}
        if record and blank and not seed:
            why = ("Windows Setup cannot load the virtio-win drivers by itself (no drivers seed)" if virtio_iso else
                   "virtio-win is not available (no vm_virtio_iso, and locachy-winiso has none: the virtio-win package)")
            warn(f"{why}: NVMe disk and e1000e network, which Windows has drivers for")

    vfs_dir = ""
    if values["vm_share_home"] == "1":
        with suppress(KeyError):
            vfs_dir = locachy_sys.primary_user(uid).pw_dir
        if not vfs_dir or not os.path.isdir(vfs_dir):
            raise ValueError(f'{name}: vm_share_home="1" but uid {uid} has no home directory')
        find_virtiofsd(missing_msg=f'{name}: vm_share_home="1" requires virtiofsd')
    swtpm = os.environ.get("LOCACHY_SWTPM") or "swtpm"
    requested_tpm = values.get("vm_tpm")
    has_tpm = (requested_tpm == "1" or requested_tpm is None and windows) and bool(shutil.which(swtpm))
    tpm = requested_tpm if requested_tpm is not None else str(int(has_tpm))
    if tpm == "1" and not has_tpm:
        raise RuntimeError(f'{name}: vm_tpm="1" requires {swtpm}')
    audio = values["vm_audio"] == "1"
    bus = opts.get("vm_disk_bus") or record.get("vm_disk_bus", "virtio")
    needs_uefi = windows or not GUESTS[guest_arch(qemu)["arch"]]["bios"]
    uefi = values.get("vm_uefi", str(int(needs_uefi))) == "1"
    command = build_vm_argv(
        name, qemu=qemu, os_kind=os_kind, memory_mib=int(values["vm_memory"]), cpus=int(values["vm_cpus"]),
        display=opts.get("vm_display", "gtk"), gpu=gpu, disk_path=disk_path, disk_fmt=disk_fmt, disk_bus=bus,
        disk_serial=f"locachy-{name}" if bus == "nvme" else None, qmp_sock=qmp,
        net="user" if want_net == "1" else "none", nic=opts.get("vm_nic") or record.get("vm_nic", "virtio"),
        uefi=uefi, state_dir=str(state_dir) if uefi else None, iso=iso, iso_boot=iso_boot,
        virtio_iso=virtio_iso, seed=seed, audio=audio, tpm_sock=state_dir / "swtpm.sock" if tpm == "1" else None,
        share_sockets=[("home", str(state_dir / "vfs-home.sock"))] if vfs_dir else [])
    return tpm, vfs_dir, record, command


def _run_custom(args):
    if locachy_sys.is_real_host_root():
        raise ValueError("custom VM session must run as the app user")
    state_dir = Path(args.state_dir)
    tpm = (state_dir / "swtpm", state_dir / "swtpm.sock") if args.tpm == "1" else None
    shares = [{"tag": "home", "host": args.home}] if args.home else []
    ready_fd = int(os.environ.pop("LOCACHY_VM_READY_FD"))

    with locachy_sys.owned_fd(ready_fd):
        try:
            with locachy_sys.owned_fd(locachy_sys.open_dir_nofollow(state_dir, search_ancestors=True)) as fd:
                return run_vm_session(args.launch, shares=shares, share_sockets=[state_dir / "vfs-home.sock"] if shares else [],
                                      run_fd=fd, sandbox="namespace", tpm=tpm, abort_on_signal=True, helper_grace=2.0,
                                      ready=lambda _proc, _helpers: locachy_sys.write_all(ready_fd, b"ready\n"),
                                      qmp_ready=args.qmp)
        except (OSError, RuntimeError, ValueError) as exc:
            status = getattr(exc, "status", 1)
            detail = " ".join(str(exc).splitlines()) or type(exc).__name__
            # Process 1 reads only the final 2047 bytes of the launcher log.
            locachy_sys.write_all(ready_fd, f"error {status} {detail}".encode()[:1900] + b"\n")
            return status


def _cli(args: argparse.Namespace) -> int:
    result = args.func(args)
    if args.cmd.endswith("-argv") or args.cmd in ("prepare-vm", "plan-vm"):
        sys.stdout.buffer.write(b"".join(a.encode("utf-8") + b"\0" for a in result))
    return result if args.cmd == "run-custom" else 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(prog="locachy_vm", description="Shared LOCachy VM helper CLI.")
    plan_spec = {"args": [("name",), ("config",), ("qmp",), ("want_net",), ("state_dir",),
                          ("uid", {"type": int}), ("pulse",), ("prefix_count", {"type": int}),
                          ("launch", {"nargs": "*"})], "func": _prepare_vm}
    locachy_sys.add_subcommands(parser.add_subparsers(dest="cmd", required=True), {
        "qmp": {"args": [("sock",), ("command",), ("timeout", {"nargs": "?", "type": float, "default": 5.0})],
                "func": lambda a: qmp_command(a.sock, a.command, timeout=a.timeout,
                                               expected_uid=None if locachy_sys.is_real_host_root() else os.geteuid())},
        "qmp-shutdown": {"args": [
            ("sock",), ("--wait", {"type": float, "default": 15.0}), ("--timeout", {"type": float, "default": 5.0}),
            ("--quit-after", {"action": "store_true"}),
        ], "func": lambda a: qmp_shutdown(a.sock, wait_s=a.wait, quit_after=a.quit_after, timeout=a.timeout,
                                         expected_uid=None if locachy_sys.is_real_host_root() else os.geteuid())},
        "helpers-stop": {"args": [("--grace", {"type": float, "default": 2.0}), ("pids", {"nargs": "*", "type": int})],
                         "func": lambda a: stop_processes(a.pids, grace=a.grace)},
        "virtiofsd-argv": {"args": [
            ("--host-dir", {"required": True}), ("--sock", {"required": True}), ("--readonly", {"action": "store_true"}),
        ], "func": lambda a: virtiofsd_argv(a.host_dir, a.sock, readonly=a.readonly)},
        "swtpm-argv": {"args": [("--state-dir", {"required": True}), ("--sock", {"required": True})],
                       "func": lambda a: swtpm_argv(a.state_dir, a.sock)},
        "wait-socket": {"args": [
            ("sock",), ("--pid", {"type": int, "default": None}), ("--timeout", {"type": float, "default": 5.0}),
            ("--label", {"default": "a helper"}),
        ], "func": lambda a: wait_socket(a.sock, pid=a.pid, timeout=a.timeout, require_socket_mode=True, label=a.label)},
        # The released launcher still uses prepare-vm and the helper CLI verbs above; remove these compatibility paths next release.
        "prepare-vm": plan_spec, "plan-vm": plan_spec,
        "plan-custom": {"func": lambda _a: json.dump(_plan_custom(*json.load(sys.stdin)), sys.stdout)},
        "run-custom": {"args": [("state_dir",), ("qmp",), ("tpm",), ("home",), ("launch", {"nargs": "+"})],
                       "func": _run_custom},
        "bind-home": {"args": [("uid", {"type": int}), ("shares", {"nargs": "+", "metavar": "HOW SOURCE TARGET"})],
                      "func": _bind_home},
        "remove-state": {"args": [("path", {"type": Path})], "func": _remove_state},
    })
    args = parser.parse_args()
    raise SystemExit(locachy_sys.run_cli("locachy-app" if args.cmd == "prepare-vm" else "locachy_vm", _cli, args))
