#!/usr/bin/env python3
"""The boot and kernel side of updates that take effect by themselves, on
private files: process 1's boot target file (locachy_rc.sh's
locachy_boot_target, as locachy-boot and locachy-tpm run it), the running
kernel's modules kept across a package transaction (locachy-modules-preserve
and its pacman hooks, over a fixture modules tree), and make.sh's installs
(install_file, install_tree: an unchanged file keeps its inode; process 1 with
init.prev), its --reuse (the installer's second run compiles nothing that would
come out the same) and its update-scan request (over a private socket). Nothing
outside its scratch directory (and one short-lived socket folder under TMPDIR)
is written. One PASS or FAIL line per case.
  python3 -B tools/test-update-boot.py [SCRATCH]
"""
import fnmatch
import importlib.machinery
import importlib.util
import os
from pathlib import Path
import re
import shutil
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import traceback
from unittest import mock

sys.dont_write_bytecode = True
SOURCE = Path(__file__).resolve().parents[1]
LINK = SOURCE / "link"
SCRATCH = sys.argv[1] if len(sys.argv) > 1 else None
RELEASE = "6.18.2-1-cachyos"
VERSION = "#1 SMP PREEMPT_DYNAMIC Tue, 16 Dec 2025 08:00:00 +0000"
UKI = "/efi/EFI/locachy/locachy.efi"
CMDLINE = "quiet loglevel=0 printk.devkmsg=on net.ifnames=0 intel_iommu=on i915.enable_psr=0"
failures = []


def case(name):
    """Run the decorated function at once as one case: PASS, or FAIL with why."""
    def run(fn):
        with tempfile.TemporaryDirectory(prefix="update-boot-", dir=SCRATCH) as tmp:
            try:
                fn(Path(tmp))
            except Exception:  # noqa: BLE001 - every failure is a FAIL line with its traceback
                failures.append(name)
                detail = traceback.format_exc().strip().splitlines()
                print(f"FAIL {name}: {detail[-1]}", flush=True)
                print("\n".join("    " + line for line in detail), flush=True)
                return fn
        print(f"PASS {name}", flush=True)
        return fn
    return run


def expect(condition, message):
    if not condition:
        raise AssertionError(message)


# --- The boot target writer -------------------------------------------------

def status_tool(tmp, json_text=None, *, error=None, name="locachy-tpm"):
    """A locachy-tpm double for status --json: prints json_text, or fails with error on stderr."""
    tool = tmp / name
    body = '#!/bin/sh\n[ "$*" = "status --json" ] || { echo "unexpected arguments: $*" >&2; exit 2; }\n'
    if error is not None:
        body += f"cat >&2 <<'EOF'\n{error}\nEOF\nexit 1\n"
    else:
        body += f"cat <<'EOF'\n{json_text}\nEOF\n"
    tool.write_text(body)
    tool.chmod(0o755)
    return tool


def writer(target, tool, *args, dtb=""):
    """locachy_boot_target as its callers run it: locachy_rc.sh sourced, its file and tool here; dtb: the
    DeviceTrees locachy-boot put in the image."""
    script = '. "$1"; LOCACHY_BOOT_TARGET=$2; LOCACHY_TPM_TOOL=$3; shift 3; locachy_boot_target "$@"'
    return subprocess.run(["bash", "-c", script, "test", str(LINK / "locachy_rc.sh"), str(target), str(tool), *args],
                          env=dict(os.environ, LOCACHY_BOOT_DTB=dtb), capture_output=True, text=True, timeout=120)


def written(target):
    return dict(line.split("=", 1) for line in target.read_text().splitlines())


SEALED_SIGNED = '{"enrolled": {"/dev/sda2": [{"type": "systemd-tpm2", "pcrs": [7], "signed_pcrs": [11]}]}}'
SEALED_DIRECT = '{"enrolled": {"/dev/sda2": [{"type": "systemd-tpm2", "pcrs": [7, 11], "signed_pcrs": []}]}}'
FIRMWARE_ONLY = '{"enrolled": {"/dev/sda2": [{"type": "systemd-tpm2", "pcrs": [0, 7], "signed_pcrs": []}]}}'


@case("boot target: release, version, uki, cmdline, kexec=1 and an empty reason, in that order, mode 0644, without a PCR 11 binding")
def _(tmp):
    target = tmp / "boot-target"
    r = writer(target, status_tool(tmp, FIRMWARE_ONLY), RELEASE, VERSION, UKI, CMDLINE)
    expect(r.returncode == 0, r.stdout + r.stderr)
    expect(target.read_text() == f"release={RELEASE}\nversion={VERSION}\nuki={UKI}\ncmdline={CMDLINE}\nkexec=1\nkexec_reason=\n",
           target.read_text())
    expect(stat.S_IMODE(target.stat().st_mode) == 0o644, oct(target.stat().st_mode))


@case("boot target: kexec=1 with no TPM binding at all (no disk, or passphrase only)")
def _(tmp):
    target = tmp / "boot-target"
    for status in ('{"enrolled": {}}', '{"enrolled": {"/dev/sda2": []}}'):
        r = writer(target, status_tool(tmp, status), RELEASE, VERSION, UKI, CMDLINE)
        expect(r.returncode == 0, r.stdout + r.stderr)
        expect(written(target)["kexec"] == "1" and written(target)["kexec_reason"] == "", target.read_text())


@case("boot target: kexec=0 with the reason when the unlock is sealed to the signed PCR 11 policy")
def _(tmp):
    target = tmp / "boot-target"
    r = writer(target, status_tool(tmp, SEALED_SIGNED), RELEASE, VERSION, UKI, CMDLINE)
    expect(r.returncode == 0, r.stdout + r.stderr)
    values = written(target)
    expect(values["kexec"] == "0", target.read_text())
    expect("PCR 11" in values["kexec_reason"] and "firmware restart" in values["kexec_reason"], values["kexec_reason"])
    expect((values["release"], values["uki"], values["cmdline"]) == (RELEASE, UKI, CMDLINE), target.read_text())


@case("boot target: kexec=0 when PCR 11 is bound directly")
def _(tmp):
    target = tmp / "boot-target"
    r = writer(target, status_tool(tmp, SEALED_DIRECT), RELEASE, VERSION, UKI, CMDLINE)
    expect(r.returncode == 0 and written(target)["kexec"] == "0", r.stdout + r.stderr + target.read_text())


@case("boot target: kexec=0, saying why, while the image has a DeviceTree: locachy-tpm's call keeps it, an image without one ends it")
def _(tmp):
    target, tool = tmp / "boot-target", status_tool(tmp, FIRMWARE_ONLY)
    r = writer(target, tool, RELEASE, VERSION, UKI, CMDLINE, dtb="/boot/dtbs/acme/rev1.dtb\n/boot/dtbs/acme/rev2.dtb")
    expect(r.returncode == 0, r.stdout + r.stderr)
    before, values = target.read_text(), written(target)
    expect(values["kexec"] == "0" and "carries a DeviceTree" in values["kexec_reason"], before)
    r = writer(target, tool)
    expect(r.returncode == 0 and target.read_text() == before, r.stdout + r.stderr + target.read_text())
    r = writer(target, tool, RELEASE, VERSION, UKI, CMDLINE)
    values = written(target)
    expect(r.returncode == 0 and (values["kexec"], values["kexec_reason"]) == ("1", ""), r.stdout + r.stderr + target.read_text())


@case("boot target: kexec=0, saying why, when the bindings cannot be read")
def _(tmp):
    target = tmp / "boot-target"
    lines = "Traceback (most recent call last):\nRuntimeError: cannot read LUKS metadata from /dev/sda2"
    for tool, why in ((status_tool(tmp, error=lines, name="failing"), "cannot read LUKS metadata from /dev/sda2"),
                      (tmp / "absent-tool", str(tmp / "absent-tool")),
                      (status_tool(tmp, "not json", name="garbled"), "gave no binding list")):
        r = writer(target, tool, RELEASE, VERSION, UKI, CMDLINE)
        expect(r.returncode == 0, r.stdout + r.stderr)
        values = written(target)
        expect(values["kexec"] == "0" and why in values["kexec_reason"], target.read_text())
        expect("\n" not in values["kexec_reason"], values["kexec_reason"])


@case("boot target: replaced by a rename under its lock, never rewritten in place")
def _(tmp):
    target = tmp / "boot-target"
    tool = status_tool(tmp, FIRMWARE_ONLY)
    expect(writer(target, tool, "6.18.1-1-cachyos", VERSION, UKI, CMDLINE).returncode == 0, "first write")
    before = target.read_text()
    with open(target) as reader:
        inode = os.fstat(reader.fileno()).st_ino
        r = writer(target, tool, RELEASE, VERSION, UKI, CMDLINE)
        expect(r.returncode == 0, r.stdout + r.stderr)
        # A reader that had the file open still has the whole old file.
        expect(reader.read() == before, "the open file changed in place")
    expect(target.stat().st_ino != inode, "same inode: written in place")
    expect(written(target)["release"] == RELEASE, target.read_text())
    expect(sorted(p.name for p in tmp.iterdir()) == ["boot-target", "boot-target.lock", "locachy-tpm"],
           sorted(p.name for p in tmp.iterdir()))


@case("boot target: locachy-tpm's call (no arguments) rewrites only the kexec lines")
def _(tmp):
    target = tmp / "boot-target"
    expect(writer(target, status_tool(tmp, FIRMWARE_ONLY), RELEASE, VERSION, UKI, CMDLINE).returncode == 0, "first write")
    r = writer(target, status_tool(tmp, SEALED_SIGNED))
    expect(r.returncode == 0, r.stdout + r.stderr)
    values = written(target)
    expect((values["release"], values["version"], values["uki"], values["cmdline"], values["kexec"]) ==
           (RELEASE, VERSION, UKI, CMDLINE, "0"), target.read_text())
    r = writer(target, status_tool(tmp, FIRMWARE_ONLY))
    expect(r.returncode == 0 and written(target)["kexec"] == "1", r.stdout + r.stderr + target.read_text())


@case("boot target: an image that does not tell its build has an empty version=, and no other image's stays")
def _(tmp):
    target, tool = tmp / "boot-target", status_tool(tmp, FIRMWARE_ONLY)
    for version in (VERSION, ""):
        r = writer(target, tool, RELEASE, version, UKI, CMDLINE)
        expect(r.returncode == 0 and written(target)["version"] == version, r.stdout + r.stderr)


@case("boot target: a file from before version= and cmdline= gets all six lines in order; locachy-tpm's call adds none")
def _(tmp):
    target = tmp / "boot-target"
    old = f"release=6.18.1-1-cachyos\nuki={UKI}\nkexec=1\nkexec_reason=\n"
    target.write_text(old)
    r = writer(target, status_tool(tmp, SEALED_SIGNED))
    expect(r.returncode == 0, r.stdout + r.stderr)
    expect([line.split("=", 1)[0] for line in target.read_text().splitlines()] == ["release", "uki", "kexec", "kexec_reason"],
           target.read_text())
    values = written(target)
    expect((values["release"], values["uki"], values["kexec"]) == ("6.18.1-1-cachyos", UKI, "0"), target.read_text())
    r = writer(target, status_tool(tmp, FIRMWARE_ONLY), RELEASE, VERSION, UKI, CMDLINE)
    expect(r.returncode == 0, r.stdout + r.stderr)
    expect(target.read_text() == f"release={RELEASE}\nversion={VERSION}\nuki={UKI}\ncmdline={CMDLINE}\nkexec=1\nkexec_reason=\n",
           target.read_text())


@case("boot target: without a file and without arguments nothing is written")
def _(tmp):
    target = tmp / "boot-target"
    r = writer(target, status_tool(tmp, SEALED_SIGNED))
    expect(r.returncode == 0, r.stdout + r.stderr)
    expect(not target.exists() and "no " in r.stdout, r.stdout)


@case("boot target: wrong arguments are refused and the file stays as it was")
def _(tmp):
    target = tmp / "boot-target"
    tool = status_tool(tmp, FIRMWARE_ONLY)
    expect(writer(target, tool, RELEASE, VERSION, UKI, CMDLINE).returncode == 0, "first write")
    before = target.read_text()
    for args in ((RELEASE,), (RELEASE, UKI), ("6.18 2", VERSION, UKI, CMDLINE), ("", VERSION, UKI, CMDLINE),
                 (RELEASE, VERSION, "EFI/locachy/locachy.efi", CMDLINE), (RELEASE, "#1\n#2", UKI, CMDLINE),
                 (RELEASE, VERSION, UKI, "quiet\nrd.break"), (RELEASE, VERSION, UKI, CMDLINE, "x")):
        r = writer(target, tool, *args)
        expect(r.returncode != 0 and "give RELEASE" in r.stderr, f"{args}: {r.returncode} {r.stderr}")
        expect(target.read_text() == before, f"{args}: changed")


@case("boot target: a file that cannot be written fails, saying why")
def _(tmp):
    blocker = tmp / "var"
    blocker.write_text("a file where the directory should be\n")
    r = writer(blocker / "boot-target", status_tool(tmp, FIRMWARE_ONLY), RELEASE, VERSION, UKI, CMDLINE)
    expect(r.returncode == 1 and "not written" in r.stderr, f"{r.returncode} {r.stderr}")


def load_tpm():
    loader = importlib.machinery.SourceFileLoader("tpm_tool", str(LINK / "locachy-tpm"))
    spec = importlib.util.spec_from_loader(loader.name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


@case("locachy-tpm: its boot_target runs the shared writer through bash and keeps release=, uki= and cmdline=")
def _(tmp):
    tpm = load_tpm()
    lib = tmp / "lib"
    lib.mkdir()
    for name in ("locachy_config.py", "locachy_sys.py"):
        shutil.copyfile(LINK / name, lib / name)
    target = tmp / "boot-target"
    tool = status_tool(tmp, SEALED_SIGNED)
    text = (LINK / "locachy_rc.sh").read_text()
    text = re.sub(r'(?m)^LOCACHY_BOOT_TARGET=.*$', f'LOCACHY_BOOT_TARGET="{target}"', text)
    text = re.sub(r'(?m)^LOCACHY_TPM_TOOL=.*$', f'LOCACHY_TPM_TOOL="{tool}"', text)
    (lib / "locachy_rc.sh").write_text(text)
    target.write_text(f"release={RELEASE}\nversion={VERSION}\nuki={UKI}\ncmdline={CMDLINE}\nkexec=1\nkexec_reason=\n")
    boot = tmp / "locachy-boot"
    with mock.patch.object(tpm, "RC_LIBRARY", lib / "locachy_rc.sh"), mock.patch.object(tpm, "LOCACHY_BOOT", boot):
        # Without locachy-boot there is no image and no boot target: nothing runs.
        with mock.patch.object(tpm.subprocess, "run", side_effect=AssertionError("ran")):
            expect(tpm.boot_target() == 0, "no locachy-boot: not 0")
        boot.write_text("fixture")
        expect(tpm.boot_target() == 0, "the writer failed")
    values = written(target)
    expect((values["release"], values["uki"], values["cmdline"], values["kexec"]) == (RELEASE, UKI, CMDLINE, "0"), target.read_text())
    expect(tpm.RC_LIBRARY == LINK / "locachy_rc.sh", f"a source checkout's library first: {tpm.RC_LIBRARY}")


# --- The running kernel's modules -------------------------------------------

class Modules:
    """A fixture /usr/lib/modules with the helper pointed at it: RELEASE runs."""

    def __init__(self, tmp, *, running_root=True):
        self.tmp = tmp
        self.modules = tmp / "modules"
        self.live = self.modules / RELEASE
        self.keep = self.modules / ".locachy-preserve"
        bin_dir = tmp / "bin"
        bin_dir.mkdir()
        (bin_dir / "uname").write_text(f'#!/bin/sh\n[ "$1" = -r ] && echo {RELEASE}\n')
        (bin_dir / "uname").chmod(0o755)
        self.env = dict(os.environ, PATH=f"{bin_dir}{os.pathsep}{os.environ['PATH']}")
        other = tmp / "elsewhere"
        other.mkdir()
        text = (LINK / "locachy-modules-preserve").read_text()
        expect(text.count("modules=/usr/lib/modules\n") == 1 and text.count("/proc/1/root") == 1, "helper layout")
        text = text.replace("modules=/usr/lib/modules\n", f"modules={self.modules}\n")
        self.previous = tmp / "locachy-prev.efi"
        text = text.replace("/efi/EFI/locachy/locachy-prev.efi", str(self.previous))
        text = text.replace("/proc/1/root", "/" if running_root else str(other))
        self.script = tmp / "locachy-modules-preserve"
        self.script.write_text(text)

    def tree(self, release, *, image=True):
        """A kernel's tree as its package and depmod leave it (image: vmlinuz is in it, not in /boot)."""
        root = self.modules / release
        (root / "kernel/drivers/net").mkdir(parents=True)
        (root / "kernel/drivers/net/nic.ko.zst").write_bytes(b"module of " + release.encode())
        if image:
            (root / "vmlinuz").write_bytes(b"kernel " + release.encode())
        (root / "modules.order").write_text("kernel/drivers/net/nic.ko.zst\n")
        (root / "modules.alias").write_text("alias pci:v* nic\n")
        return root

    def remove_package(self, root):
        """What pacman removes of a kernel package: its files, not depmod's."""
        for rel in ("vmlinuz", "modules.order", "kernel/drivers/net/nic.ko.zst"):
            (root / rel).unlink(missing_ok=rel == "vmlinuz")
        for rel in ("kernel/drivers/net", "kernel/drivers", "kernel"):
            (root / rel).rmdir()

    def run(self, *args):
        return subprocess.run(["sh", str(self.script), *args], env=self.env, capture_output=True, text=True,
                              timeout=60)


@case("modules pre: the running kernel's tree is kept as hard links, the tree itself untouched")
def _(tmp):
    m = Modules(tmp)
    live = m.tree(RELEASE)
    r = m.run("pre")
    expect(r.returncode == 0, r.stdout + r.stderr)
    kept = m.keep / RELEASE / "kernel/drivers/net/nic.ko.zst"
    expect(kept.stat().st_ino == (live / "kernel/drivers/net/nic.ko.zst").stat().st_ino, "not a hard link")
    expect((m.keep / RELEASE / "vmlinuz").is_file() and (live / "vmlinuz").is_file(), "tree changed")
    expect(not (m.keep / f"{RELEASE}.new").exists(), "staging left behind")


@case("modules post: an upgrade that removed the running kernel's files puts them back, marked")
def _(tmp):
    m = Modules(tmp)
    live = m.tree(RELEASE)
    expect(m.run("pre").returncode == 0, "pre")
    m.remove_package(live)
    new = m.tree("6.18.3-1-cachyos")
    r = m.run("post")
    expect(r.returncode == 0, r.stdout + r.stderr)
    expect((live / "kernel/drivers/net/nic.ko.zst").read_bytes() == b"module of " + RELEASE.encode(), "module")
    expect((live / "vmlinuz").is_file() and (live / "modules.order").is_file(), "package files")
    expect((live / ".locachy-preserved").is_file(), "no marker")
    expect(not m.keep.exists(), "copy left behind")
    expect((new / "vmlinuz").is_file() and not (new / ".locachy-preserved").exists(), "the new kernel's tree changed")


@case("modules post: a removal of the running kernel's package (another kernel chosen) is put back too")
def _(tmp):
    m = Modules(tmp)
    live = m.tree(RELEASE)
    expect(m.run("pre").returncode == 0, "pre")
    m.remove_package(live)
    (live / "modules.alias").unlink()
    live.rmdir()  # depmod's hook may have removed the rest already
    r = m.run("post")
    expect(r.returncode == 0 and (live / "vmlinuz").is_file() and (live / ".locachy-preserved").is_file(),
           r.stdout + r.stderr)


@case("modules post: a transaction that left the running kernel's files drops the copy")
def _(tmp):
    m = Modules(tmp)
    live = m.tree(RELEASE)
    expect(m.run("pre").returncode == 0, "pre")
    r = m.run("post")
    expect(r.returncode == 0, r.stdout + r.stderr)
    expect(not m.keep.exists() and not (live / ".locachy-preserved").exists(), "copy or marker left")
    expect((live / "kernel/drivers/net/nic.ko.zst").is_file(), "tree changed")


@case("modules: a kernel whose image is in /boot: modules.order alone says the package's tree is there")
def _(tmp):
    m = Modules(tmp)
    live = m.tree(RELEASE, image=False)
    for step, kept in (("pre", True), ("post", False), ("pre", True)):
        r = m.run(step)
        expect(r.returncode == 0 and (m.keep / RELEASE / "modules.order").is_file() == kept, f"{step}: {r.stdout}{r.stderr}")
        expect(not (live / ".locachy-preserved").exists(), f"{step}: a tree left whole was marked")
    m.remove_package(live)
    r = m.run("post")
    expect(r.returncode == 0 and (live / "kernel/drivers/net/nic.ko.zst").is_file() and
           (live / "modules.order").is_file() and (live / ".locachy-preserved").is_file(), r.stdout + r.stderr)
    expect(not (live / "vmlinuz").exists() and not m.keep.exists(), "an image appeared, or the copy stayed")


@case("modules post: trees kept for kernels that no longer run go; package trees and the running one stay")
def _(tmp):
    m = Modules(tmp)
    live = m.tree(RELEASE)
    (live / ".locachy-preserved").write_text("")
    old = m.tree("6.17.9-1-cachyos")
    (old / ".locachy-preserved").write_text("")
    other = m.tree("6.12.60-1-lts")
    for stale in (m.keep / "6.17.8-1-cachyos", m.keep / f"{RELEASE}.new"):
        stale.mkdir(parents=True)
        (stale / "vmlinuz").write_text("old")
    r = m.run("post")
    expect(r.returncode == 0, r.stdout + r.stderr)
    expect(not old.exists(), "a tree kept for a kernel no longer running stayed")
    expect(other.is_dir() and live.is_dir(), "a package tree or the running kernel's tree went")
    expect(not m.keep.exists(), f"stale copies stayed: {list(m.keep.iterdir()) if m.keep.exists() else ''}")


@case("modules post: a kept tree stays while its kernel is in the previous boot image, and goes with it")
def _(tmp):
    m = Modules(tmp)
    m.tree(RELEASE)
    old = m.tree("6.17.9-1-cachyos")
    (old / ".locachy-preserved").write_text("")
    for release, kept in (("6.17.9-1-cachyos", True), (RELEASE, False)):
        m.previous.write_bytes(b"MZ\0\xff.uname\0" + release.encode() + b"\0\xfe")
        r = m.run("post")
        expect(r.returncode == 0 and (old / "kernel/drivers/net/nic.ko.zst").is_file() == kept, f"{release}: {r.stdout}{r.stderr}")


@case("modules pre: a tree restored here (marked) is not copied again: pacman does not own it")
def _(tmp):
    m = Modules(tmp)
    live = m.tree(RELEASE)
    (live / ".locachy-preserved").write_text("")
    r = m.run("pre")
    expect(r.returncode == 0 and not m.keep.exists(), r.stdout + r.stderr)


@case("modules pre: after a transaction that did not complete, the copy kept before stays and post restores it")
def _(tmp):
    m = Modules(tmp)
    live = m.tree(RELEASE)
    expect(m.run("pre").returncode == 0, "pre")
    m.remove_package(live)  # the transaction stopped here: no post hook
    r = m.run("pre")
    expect(r.returncode == 0 and "stays" in r.stdout, r.stdout + r.stderr)
    expect((m.keep / RELEASE / "kernel/drivers/net/nic.ko.zst").is_file(), "the good copy was replaced")
    r = m.run("post")
    expect(r.returncode == 0 and (live / "kernel/drivers/net/nic.ko.zst").is_file(), r.stdout + r.stderr)


@case("modules: no tree for the running kernel (not a package's kernel): nothing kept, nothing restored")
def _(tmp):
    m = Modules(tmp)
    m.tree("6.18.3-1-cachyos")
    for step in ("pre", "post"):
        r = m.run(step)
        expect(r.returncode == 0 and not m.keep.exists() and not m.live.exists(), f"{step}: {r.stdout}{r.stderr}")


@case("modules: on a root process 1 does not run from (a chroot), nothing changes")
def _(tmp):
    m = Modules(tmp, running_root=False)
    live = m.tree(RELEASE)
    r = m.run("pre")
    expect(r.returncode == 0 and not m.keep.exists(), r.stdout + r.stderr)
    (m.keep / RELEASE).mkdir(parents=True)
    (m.keep / RELEASE / "vmlinuz").write_text("kept")
    m.remove_package(live)
    r = m.run("post")
    expect(r.returncode == 0 and (m.keep / RELEASE).is_dir() and not (live / "vmlinuz").exists(), r.stdout + r.stderr)


@case("modules: a wrong argument is refused")
def _(tmp):
    r = Modules(tmp).run("restore")
    expect(r.returncode == 2 and "usage" in r.stderr, f"{r.returncode} {r.stderr}")


def hook(name):
    """A pacman hook's sections: {section: [(key, value), ...]} (keys repeat)."""
    sections, current = {}, None
    for line in (LINK / name).read_text().splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        if line.startswith("["):
            current = sections.setdefault(line.strip("[]"), [])
        else:
            key, _, value = line.partition("=")
            current.append((key.strip(), value.strip()))
    return sections


@case("modules hooks: pre before a kernel's install, upgrade or removal; post after every transaction; install-pkg-tools puts them in place before the host's packages")
def _(tmp):
    pre, post = hook("10-locachy-modules-pre.hook"), hook("10-locachy-modules-post.hook")
    ops = [("Operation", "Install"), ("Operation", "Upgrade"), ("Operation", "Remove")]
    expect(pre["Trigger"] == [("Type", "Path"), *ops, ("Target", "usr/lib/modules/*/vmlinuz"),
                              ("Target", "usr/lib/modules/*/modules.order")], pre["Trigger"])
    expect(dict(pre["Action"])["When"] == "PreTransaction", pre["Action"])
    expect(dict(pre["Action"])["Exec"] == "/usr/local/lib/locachy/locachy-modules-preserve pre", pre["Action"])
    expect("AbortOnFail" not in dict(pre["Action"]), "a failure to keep must not stop the update")
    expect(post["Trigger"] == [("Type", "Package"), *ops, ("Target", "*")], post["Trigger"])
    expect(dict(post["Action"])["When"] == "PostTransaction", post["Action"])
    expect(dict(post["Action"])["Exec"] == "/usr/local/lib/locachy/locachy-modules-preserve post", post["Action"])
    # An older keeper removes the tree of a kernel that comes back: pacman may write over it only beside this one.
    text = (SOURCE / "link/install-pkg-tools").read_text()
    for line in ('install_file 755 "$src/link/locachy-modules-preserve" "$lib/locachy-modules-preserve"\n',
                 "for hook in 10-locachy-modules-pre 10-locachy-modules-post; do\n",
                 '    install_file 644 "$src/link/$hook.hook" "/etc/pacman.d/hooks/$hook.hook"\n'):
        expect(line in text, line)


@case("boot hook: every file a package puts into the boot image starts it, whatever the architecture, and only those")
def _(tmp):
    targets = [value for key, value in hook("90-locachy-boot.hook")["Trigger"] if key == "Target"]
    for path, wanted in ((f"usr/lib/modules/{RELEASE}/vmlinuz", True), (f"usr/lib/modules/{RELEASE}/modules.order", True),
                         ("boot/dtbs/acme/tablet.dtb", True),
                         ("boot/intel-ucode.img", True), ("usr/lib/systemd/boot/efi/linuxx64.efi.stub", True),
                         ("usr/lib/systemd/boot/efi/linuxaa64.efi.stub", True),
                         (f"usr/lib/modules/{RELEASE}/modules.dep", False), ("boot/grub/grub.cfg", False),
                         ("usr/lib/systemd/boot/efi/systemd-bootaa64.efi", False)):
        expect(any(fnmatch.fnmatchcase(path, target) for target in targets) == wanted, f"{path}: {targets}")


# --- make.sh: process 1's file and the update-scan request ------------------

def make_text():
    return (SOURCE / "make.sh").read_text()


def block(start_marker, end_marker, text=None):
    """The text (make.sh's by default) from start_marker up to and including end_marker after it."""
    text = make_text() if text is None else text
    start = text.index(start_marker)
    return text[start:text.index(end_marker, start) + len(end_marker)]


LIBRARY = SOURCE / "tools/base-library.sh"


def routines():
    """install_file and install_tree, as tools/base-library.sh defines them for make.sh and install-pkg-tools."""
    text = LIBRARY.read_text()
    return block('install_owner="$(id -u):$(id -g)"', "\n}\n# install_tree", text).rsplit("# install_tree", 1)[0] + \
        block("install_tree() {", "\n}\n", text)


def shell(tmp, body, *args):
    script = tmp / "make-part.sh"
    script.write_text("set -eu\n" + routines() + body)
    return subprocess.run(["sh", str(script), *args], capture_output=True, text=True, timeout=60)


def state(path):
    info = path.stat()
    return info.st_ino, info.st_ctime_ns


@case("make.sh install_file: a new file gets the bytes and mode, in one rename, nothing left beside it")
def _(tmp):
    (tmp / "src").write_text("program v1\n")
    r = shell(tmp, 'install_file 755 "$1" "$2"\n', str(tmp / "src"), str(tmp / "dest/sub/prog"))
    expect(r.returncode == 0, r.stderr)
    dest = tmp / "dest/sub/prog"
    expect(dest.read_text() == "program v1\n" and stat.S_IMODE(dest.stat().st_mode) == 0o755, oct(dest.stat().st_mode))
    expect(sorted(p.name for p in dest.parent.iterdir()) == ["prog"], list(dest.parent.iterdir()))


@case("make.sh install_file: the same bytes, mode and owner leave the installed file as it is (inode, ctime)")
def _(tmp):
    (tmp / "src").write_text("same\n")
    expect(shell(tmp, 'install_file 644 "$1" "$2"\n', str(tmp / "src"), str(tmp / "dest")).returncode == 0, "first")
    before = state(tmp / "dest")
    r = shell(tmp, 'install_file 644 "$1" "$2"\ninstall_file 0644 "$1" "$2"\n', str(tmp / "src"), str(tmp / "dest"))
    expect(r.returncode == 0, r.stderr)
    expect(state(tmp / "dest") == before, "an unchanged file was replaced")


@case("make.sh install_file: other bytes, another mode, or a symlink in its place are replaced by a rename")
def _(tmp):
    src, dest = tmp / "src", tmp / "dest"
    src.write_text("v1\n")
    expect(shell(tmp, 'install_file 644 "$1" "$2"\n', str(src), str(dest)).returncode == 0, "first")
    first = dest.stat().st_ino
    with open(dest) as reader:
        src.write_text("v2\n")
        expect(shell(tmp, 'install_file 644 "$1" "$2"\n', str(src), str(dest)).returncode == 0, "bytes")
        expect(reader.read() == "v1\n", "written over in place")
    expect(dest.read_text() == "v2\n" and dest.stat().st_ino != first, "not replaced")
    second = dest.stat().st_ino
    expect(shell(tmp, 'install_file 755 "$1" "$2"\n', str(src), str(dest)).returncode == 0, "mode")
    expect(stat.S_IMODE(dest.stat().st_mode) == 0o755 and dest.stat().st_ino != second, "mode not applied")
    target = tmp / "arch-os-release"
    target.write_text("NAME=Arch\n")
    dest.unlink()
    dest.symlink_to(target)
    expect(shell(tmp, 'install_file 644 "$1" "$2"\n', str(src), str(dest)).returncode == 0, "symlink")
    expect(not dest.is_symlink() and dest.read_text() == "v2\n" and target.read_text() == "NAME=Arch\n",
           "the symlink (or its target) was handled wrongly")


@case("make.sh install_file --keep-prev: the one replaced stays as .prev; unchanged leaves both alone")
def _(tmp):
    src, init, prev = tmp / "src", tmp / "init", tmp / "init.prev"
    src.write_text("first")
    run = lambda: shell(tmp, 'install_file --keep-prev 755 "$1" "$2"\n', str(src), str(init))
    expect(run().returncode == 0 and init.read_text() == "first" and not prev.exists(), "very first install")
    first = init.stat().st_ino
    with open(init) as running:  # the file process 1 runs from
        src.write_text("second")
        r = run()
        expect(r.returncode == 0, r.stderr)
        expect(running.read() == "first", "the running file was written over")
    expect(init.read_text() == "second" and prev.stat().st_ino == first, "init.prev is not the one before")
    expect(not (tmp / "init.new").exists(), "init.new left")
    unchanged = state(init), state(prev)
    expect(run().returncode == 0 and (state(init), state(prev)) == unchanged, "an unchanged init touched init or init.prev")
    # A run stopped between the link and the rename leaves init.prev and init one file.
    prev.unlink()
    os.link(init, prev)
    src.write_text("third")
    r = run()
    expect(r.returncode == 0 and init.read_text() == "third" and prev.read_text() == "second", r.stderr)


@case("make.sh install_tree: a folder copied, what the source lacks removed, unchanged files kept; --keep prunes nothing")
def _(tmp):
    src, dest = tmp / "src", tmp / "dest"
    (src / "queries/c").mkdir(parents=True)
    (src / "queries/c/highlights.scm").write_text("(identifier) @variable\n")
    (src / "languages.json").write_text("{}\n")
    (dest / "old-dir").mkdir(parents=True)
    (dest / "old-dir/x").write_text("x")
    (dest / "stale.json").write_text("stale")
    r = shell(tmp, 'install_tree "$1" "$2"\n', str(src), str(dest))
    expect(r.returncode == 0, r.stderr)
    names = sorted(str(p.relative_to(dest)) for p in dest.rglob("*"))
    expect(names == ["languages.json", "queries", "queries/c", "queries/c/highlights.scm"], names)
    before = state(dest / "queries/c/highlights.scm")
    (src / "languages.json").write_text('{"c": {}}\n')
    expect(shell(tmp, 'install_tree "$1" "$2"\n', str(src), str(dest)).returncode == 0, "second")
    expect(state(dest / "queries/c/highlights.scm") == before, "an unchanged file was replaced")
    expect((dest / "languages.json").read_text() == '{"c": {}}\n', "a changed file was not")
    (dest / "others.mo").write_text("another package's")
    expect(shell(tmp, 'install_tree --keep "$1" "$2"\n', str(src), str(dest)).returncode == 0, "keep")
    expect((dest / "others.mo").exists(), "--keep removed a file of others")


@case("make.sh build: a program is linked into $b/stage and listed; build objects stay in $b")
def _(tmp):
    b = tmp / "b"
    b.mkdir()
    body = ('b="$1"; check=; reuse=; POOL_FAILED=\n: >"$b/staged"\n'
            'pool_run() { printf "%s\\n" "$@" >>"$b/pool"; }\n'
            + block("build() {", "\n}\n") +
            'build cc -o /usr/local/bin/home home.c\nbuild cc -c -o "$b/files-prog.o" files.c\n')
    r = shell(tmp, body, str(b))
    expect(r.returncode == 0, r.stderr)
    expect((b / "staged").read_text() == "/usr/local/bin/home\n", (b / "staged").read_text())
    pool = (b / "pool").read_text().splitlines()
    expect(pool == ["home", "cc", "-o", f"{b}/stage/usr/local/bin/home", "home.c",
                    "files-prog.o", "cc", "-c", "-o", f"{b}/files-prog.o", "files.c"], pool)
    expect((b / "stage/usr/local/bin").is_dir(), "stage folder not made")


@case("make.sh: each staged program into its place, process 1 with init.prev, failed builds left out")
def _(tmp):
    b, lib, bin_dir = tmp / "b", tmp / "lib", tmp / "bin"
    for d in (b / f"stage{lib}", b / f"stage{bin_dir}", lib, bin_dir):
        d.mkdir(parents=True)
    (lib / "init").write_text("old init")
    old = (lib / "init").stat().st_ino
    (bin_dir / "home").write_text("home")
    (bin_dir / "home").chmod(0o755)
    home = state(bin_dir / "home")
    for dest, text in ((lib / "init", "new init"), (bin_dir / "home", "home"), (bin_dir / "files", "broken")):
        (b / f"stage{dest}").write_text(text)
    (b / "staged").write_text(f"{lib}/init\n{bin_dir}/home\n{bin_dir}/files\n")
    loop = block("while IFS= read -r _dest; do", 'done <"$b/staged"\n')
    r = shell(tmp, 'b="$1"; lib="$2"; failed=" files"\n' + loop, str(b), str(lib))
    expect(r.returncode == 0, r.stderr)
    expect((lib / "init").read_text() == "new init" and (lib / "init.prev").stat().st_ino == old, "process 1")
    expect(state(bin_dir / "home") == home, "an unchanged program was replaced")
    expect(not (bin_dir / "files").exists(), "a failed build was installed")


class Compiles:
    """make.sh's --reuse blocks over a private source, gcc, package database and programs."""

    def __init__(self, tmp):
        self.tmp, self.runs, self.record = tmp, 0, tmp / "state/programs"
        for name in ("locachy_install_state.py", "locachy_upstream.py", "locachy_config.py", "locachy_sys.py"):
            self.write(f"src/link/{name}", (LINK / name).read_text())
        self.write("src/base/include/config.h", "1")
        self.write("src/pkgbuilds/labwc-locachy/locachy-vout.h", "1")
        self.gcc("15.1")
        self.package("gcc-15.1-1", "usr/bin/gcc", "usr/lib/gcc/x86_64-pc-linux-gnu/15/cc1")
        self.package("json-c-0.18-2", "usr/include/", "usr/include/json-c/json.h", "usr/lib/libjson-c.so.5")
        self.package("firefox-140-1", "usr/lib/firefox/libxul.so")

    def write(self, name, text):
        path = self.tmp / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)
        return path

    def gcc(self, version, status=0):
        self.write("tools/gcc", f'#!/bin/sh\necho preprocessed\necho "gcc version {version} $*" >&2\nexit {status}\n').chmod(0o755)

    def package(self, name, *files, build="1"):
        self.write(f"db/{name}/files", "%FILES%\nusr/\nusr/lib/\n" + "".join(f + "\n" for f in files))
        self.write(f"db/{name}/mtree", f"{name} build {build}\n")

    def run(self, boot=0, march="x86-64-v3", flags="-DCONFIG_JSONC"):
        """One run: whether it compiled, and its output. Compiling makes home and, with boot, init."""
        self.runs += 1
        b = self.tmp / f"b{self.runs}"
        b.mkdir()
        body = (f'PATH="{self.tmp}/tools:$PATH"; export PATH\n'
                f'b="{b}" src="{self.tmp}/src" lib="{self.tmp}/lib" record="{self.record}"\n'
                f'reuse= boot_mode={boot} march={march} BASE_CFLAGS="{flags}" BASE_LIBS=-lm IME_CFLAGS= IME_LIBS=\n'
                + block("compile_inputs() (", "\nfi\n").replace("/var/lib/pacman/local", f"{self.tmp}/db") +
                'echo "reuse=$reuse"\n: >"$b/staged"\nmkdir -p "$lib"\n'
                f'[ -n "$reuse" ] || for p in home {"init" if boot else ""}; do\n'
                '    echo "$p" >"$lib/$p"; echo "$lib/$p" >>"$b/staged"\ndone\n'
                + block('if [ -n "$record" ] && [ -z "$reuse" ]; then', "\nfi\n"))
        r = shell(self.tmp, body)
        expect(r.returncode == 0, r.stdout + r.stderr)
        return "reuse=1\n" not in r.stdout, r.stdout + r.stderr


@case("make.sh --reuse: a second run, with --boot or without, compiles nothing for the same source, compiler, libraries "
      "and programs, also after packages no compile reads were added or updated (DKMS, a kernel's headers, a browser)")
def _(tmp):
    made = Compiles(tmp)
    compiled, out = made.run(boot=1)
    expect(compiled and "again" not in out, out)
    expect("firefox" not in made.record.read_text() and "json-c-0.18-2" in made.record.read_text(), made.record.read_text())
    before = state(made.record)
    compiled, out = made.run()
    expect(not compiled and "nothing is compiled" in out, out)
    made.package("dkms-3.2-1", "usr/bin/dkms", "usr/lib/dkms/common.postinst")
    made.package("linux-aarch64-headers-6.18-1", "usr/lib/modules/6.18/build/include/linux/fs.h",
                 "usr/lib/modules/6.18/build/usr/include/linux/types.h", "usr/lib/modules/6.18/build/lib/lib.a")
    made.package("firefox-141-1", "usr/lib/firefox/libxul.so")
    for boot in (0, 1):
        compiled, out = made.run(boot=boot)
        expect(not compiled, out)
    expect(state(made.record) == before, "a run that compiled nothing wrote the record")


@case("make.sh --reuse: everything is compiled, once, after any change of what a compile reads or of a program, and what changed is said")
def _(tmp):
    made = Compiles(tmp)
    made.run()
    lib = tmp / "lib"
    changes = {
        "a header of the base library": (lambda: made.write("src/base/include/config.h", "2"), "source "),
        "a header outside base, init and progs": (lambda: made.write("src/pkgbuilds/labwc-locachy/locachy-vout.h", "2"), "source "),
        "a new source file": (lambda: made.write("src/progs/new.c", ""), "source "),
        "the compiler": (lambda: made.gcc("15.2"), "gcc version 15.2"),
        "a library built again under the same version": (
            lambda: made.package("json-c-0.18-2", "usr/include/json-c/json.h", build="2"), "json-c-0.18-2/mtree"),
        "another version of a library": (lambda: (tmp / "db/json-c-0.18-2").rename(tmp / "db/json-c-0.19-1"), "json-c-0.19-1/mtree"),
        "a new package with a header": (lambda: made.package("libwebp-1-1", "usr/include/webp/decode.h"), "libwebp-1-1/mtree"),
        "a new package with a library": (lambda: made.package("lua-5-1", "usr/lib/liblua.so.5.4"), "lua-5-1/mtree"),
        "a new package with a .pc file": (lambda: made.package("xorgproto-1-1", "usr/share/pkgconfig/xproto.pc"), "xorgproto-1-1/mtree"),
        "a part of musl": (lambda: made.package("musl-1-1", "usr/lib/musl/lib/musl-gcc.specs"), "musl-1-1/mtree"),
        "a package removed": (lambda: shutil.rmtree(tmp / "db/libwebp-1-1"), "libwebp-1-1/mtree"),
        "an installed program changed": (lambda: (lib / "home").write_text("another\n"), f"{lib}/home: FAILED"),
        "an installed program gone": (lambda: (lib / "home").unlink(), f"{lib}/home: FAILED"),
    }
    for what, (change, said) in changes.items():
        change()
        compiled, out = made.run()
        expect(compiled and "everything is compiled again" in out and said in out, f"{what}: {out}")
        compiled, out = made.run()
        expect(not compiled, f"after {what}: {out}")
    for options in ({"march": "znver4"}, {"flags": "-DCONFIG_JSONC -DCONFIG_PNG"}):
        compiled, out = made.run(**options)
        expect(compiled, f"{options}: {out}")


@case("make.sh --reuse: process 1 is compiled where the run before (without --boot) made none")
def _(tmp):
    made = Compiles(tmp)
    made.run()
    compiled, out = made.run(boot=1)
    expect(compiled and "not every program" in out and (tmp / "lib/init").exists(), out)
    compiled, out = made.run(boot=1)
    expect(not compiled, out)


@case("make.sh --reuse: what a compile reads cannot be listed: everything is compiled, that is said, and the record is left as it was")
def _(tmp):
    made = Compiles(tmp)
    made.run()
    before = state(made.record)
    helper = tmp / "src/link/locachy_upstream.py"
    text = helper.read_text()
    spoiled = {
        "a package without its checksums": (lambda: (tmp / "db/json-c-0.18-2/mtree").rename(tmp / "mtree"),
                                            lambda: (tmp / "mtree").rename(tmp / "db/json-c-0.18-2/mtree")),
        "gcc fails": (lambda: made.gcc("15.1", status=1), lambda: made.gcc("15.1")),
        "the source's checksum fails": (lambda: helper.write_text("raise SystemExit(1)\n"), lambda: helper.write_text(text)),
        "no package database": (lambda: (tmp / "db").rename(tmp / "db-away"), lambda: (tmp / "db-away").rename(tmp / "db")),
    }
    for what, (spoil, mend) in spoiled.items():
        spoil()
        for _again in range(2):
            compiled, out = made.run()
            expect(compiled and "could not all be listed" in out, f"{what}: {out}")
        expect(state(made.record) == before, f"{what}: the record was written")
        mend()
    compiled, out = made.run()
    expect(not compiled, out)


@case("make.sh --reuse: then neither the base library nor a program is compiled; only the installer's two runs use it")
def _(tmp):
    text = make_text()
    body = ('b="$1" check= reuse=1 POOL_FAILED= failed=\n'
            'pool_run() { echo "compiled $*"; }\npool_wait() { echo waited; }\n'
            + block("build() {", "\n}\nbuild_wait() {").rsplit("build_wait() {", 1)[0]
            + block("build_wait() {", "\n}\n") + 'build cc -o /usr/local/bin/home home.c\nbuild_wait\n')
    r = shell(tmp, body, str(tmp))
    expect(r.returncode == 0 and r.stdout + r.stderr == "" and not (tmp / "stage").exists(), r.stdout + r.stderr)
    for name in ("base_build", "base_build_musl"):
        expect(re.findall(rf'^.*\b{name} "\$b" .*$', text, re.M) ==
               re.findall(rf'^\[ -n "\$reuse" \] \|\| {name} "\$b" .*$', text, re.M) != [], f"{name} runs whatever $reuse")
    # Every compile of a program is a build: no other line starts a compiler with $CC or $MUSL_CC.
    expect(not re.search(r"^\s*(?!.*\bbuild \$)[^#\n]*(?<!\w)\$(MUSL_)?CC ", text, re.M), "a compile outside build")
    record = "/.locachy-installer/programs"
    expect(f'make.sh --boot --reuse {record} "$level" "$cpu"' in (SOURCE / "make-root.sh").read_text(), "the first run")
    expect(f'make.sh", "--reuse", "{record}", level, cpu]' in (LINK / "locachy-install").read_text(), "the second run")
    expect("--reuse" not in (LINK / "locachy-pkg").read_text(), "a running system's rebuild")
    expect("werror=-Werror record=\n" in text, "--check with a record")


@case("make.sh: every file it installs goes through install_file; the PAM file of the SSH server is one")
def _(tmp):
    text = make_text()
    for pattern in (r'install -D -m "\$_mode"', r'install -D -m 644 "\$src/link/', r'install -m 755 "\$src/link/',
                    r'>"\$lib/(level|cpu|built-host)"',
                    r'rm -f /etc/os-release', r'"\$lib/keytable" [^\n]*/usr/local/share/locachy/keymap'):
        expect(not re.search(pattern, text), f"still installed directly: {pattern}")
    expect('"644:pam.d/locachy-tailnet-ssh:/etc/pam.d/locachy-tailnet-ssh"' in text, "tailnet-ssh PAM file")
    # What install-pkg-tools installs is installed there alone.
    for name in ("92-locachy-runtime.hook", "93-locachy-ime-deploy.hook", " locachy-runtime-hook ",
                 " locachy-ime-deploy "):
        expect(name not in block("# Scripts installed into $lib", 'install_file "$_mode"'), f"{name} installed twice")
    expect('build $MUSL_CC -o "$lib/init" "$src/init/init.c"' in text, "process 1 not built")
    expect('install_file --keep-prev 755 "$b/stage$_dest" "$_dest"' in text, "process 1 without init.prev")


@case("install routines: one definition (tools/base-library.sh); install-pkg-tools installs every file through it")
def _(tmp):
    library = LIBRARY.read_text()
    expect(library.count("\ninstall_file() {") == 1 and library.count("\ninstall_tree() {") == 1, "not defined once")
    for path in [SOURCE / "make.sh", *LINK.iterdir()]:
        if path.is_file() and path.name != "__pycache__":
            body = path.read_text(errors="replace")
            expect("install_file() {" not in body and "install_tree() {" not in body, f"a second copy in {path.name}")
    tools = (LINK / "install-pkg-tools").read_text()
    expect('. "$src/tools/base-library.sh"' in tools, "install-pkg-tools does not source the library")
    expect('"$src"/link/locachy_*.py' in tools, "the helper modules glob")
    # Plain install is left for folders and for the manifest it writes only once.
    plain = [line.strip() for line in tools.splitlines() if re.search(r"(^|[\s;|&])install (-D )?-m", line)]
    expect(plain == ['[ -e /etc/locachy/packages ] || install -m 644 "$src/packages" /etc/locachy/packages'], plain)
    for dest in ('"/usr/local/bin/$tool"', '"$lib/${module##*/}"', '"$site/locachy.pth"', '"$lib/local-package-gate"',
                 '"$lib/locachy-runtime-hook"', "/etc/pacman.d/hooks/92-locachy-runtime.hook",
                 '"$lib/locachy-ime-deploy"', "/etc/pacman.d/hooks/93-locachy-ime-deploy.hook"):
        expect(re.search(r"install_file \d+ \S+ " + re.escape(dest), tools), f"not through install_file: {dest}")
    # Sourcing the library needs no compiler (install-pkg-tools builds nothing): the archiver is checked
    # where the base library is archived.
    expect("command -v gcc-ar" not in library, "the archiver is still checked when the library is sourced")
    expect('command -v "$_ar"' in block("_base_archive() {", "\n}\n", library), "the archiver is not checked at all")
    r = subprocess.run(["sh", "-c", 'src=$1; . "$src/tools/base-library.sh" && install_file 644 "$2" "$3" && cat "$3"',
                        "sh", str(SOURCE), str(LINK / "92-locachy-runtime.hook"), str(tmp / "hook")],
                       capture_output=True, text=True, timeout=30)
    expect(r.returncode == 0 and r.stdout == (LINK / "92-locachy-runtime.hook").read_text(), r.stdout + r.stderr)


def scan_program(path):
    text = make_text()
    start = text.index("python3 -I - <<'PY' || true\n", text.index("update-scan on its root-only power socket"))
    start = text.index("\n", start) + 1
    program = text[start:text.index("\nPY\n", start)]
    expect(program.count('"/run/locachy/power.sock"') == 1, "socket path")
    return program.replace('"/run/locachy/power.sock"', repr(str(path)))


def serve(path, reply):
    """One root-only-style SEQPACKET server: what it was sent, after one request."""
    server = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    server.bind(str(path))
    server.listen(1)
    got = []

    def answer():
        conn, _ = server.accept()
        with conn:
            got.append(conn.recv(65))
            if reply is not None:
                conn.send(reply)
        server.close()
    thread = threading.Thread(target=answer, daemon=True)
    thread.start()
    return got, thread


def short_dir():
    # A Unix socket path has 108 bytes at most: not under a deep scratch directory.
    return Path(tempfile.mkdtemp(prefix="ub-"))


@case("make.sh: update-scan is sent on process 1's power socket and its ok reported")
def _(tmp):
    d = short_dir()
    try:
        path = d / "power.sock"
        got, thread = serve(path, b"ok")
        r = subprocess.run([sys.executable, "-I", "-c", scan_program(path)], capture_output=True, text=True, timeout=30)
        thread.join(10)
        expect(got == [b"update-scan"], got)
        expect(r.returncode == 0 and "process 1 looks at what this install replaced" in r.stdout, r.stdout + r.stderr)
    finally:
        shutil.rmtree(d)


@case("make.sh: a refused or unanswered update-scan is said, with the reason")
def _(tmp):
    d = short_dir()
    try:
        path = d / "power.sock"
        got, thread = serve(path, b"error unknown command")
        r = subprocess.run([sys.executable, "-I", "-c", scan_program(path)], capture_output=True, text=True, timeout=30)
        thread.join(10)
        expect(r.returncode == 1 and "error unknown command" in r.stderr and "next restart" in r.stderr, r.stderr)
        got, thread = serve(d / "closed.sock", None)
        r = subprocess.run([sys.executable, "-I", "-c", scan_program(d / "closed.sock")], capture_output=True,
                           text=True, timeout=30)
        thread.join(10)
        expect(r.returncode == 1 and "connection closed" in r.stderr, r.stderr)
        r = subprocess.run([sys.executable, "-I", "-c", scan_program(d / "absent.sock")], capture_output=True,
                           text=True, timeout=30)
        expect(r.returncode == 1 and "No such file" in r.stderr, r.stderr)
    finally:
        shutil.rmtree(d)


@case("make.sh: update-scan only on the running root, when the socket is there, and never fatal; SIGHUP kept")
def _(tmp):
    text = make_text()
    start = text.index("update-scan on its root-only power socket")
    block = text[start:text.index("\nPY\nfi\n", start)]
    expect("if root_of 1 && " in block and 'root_id=$(stat -L -c %d:%i /)\n' in text and
           'root_of() { [ "$(stat -L -c %d:%i "/proc/$1/root" 2>/dev/null)" = "$root_id" ]; }' in text, "running root check")
    expect("[ -S /run/locachy/power.sock ]" in block and "<<'PY' || true" in block, "socket check or fatal")
    expect(text.rstrip().endswith("PY\nfi"), "not at the end of the install")
    expect("kill -HUP 1" in text, "the SIGHUP for changed services is gone")


if failures:
    print(f"FAIL test-update-boot: {len(failures)} case(s) failed: {'; '.join(failures)}")
    sys.exit(1)
print("PASS test-update-boot: every case")
