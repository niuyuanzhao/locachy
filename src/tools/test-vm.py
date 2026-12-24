#!/usr/bin/env python3
"""locachy_vm.py's QEMU command lines for each guest architecture, the UEFI files
it finds for them, what a VM app's configuration asks for, and how a session
ends. No QEMU runs: doubles answer "-machine help" and qemu-img's info.
  python3 -B tools/test-vm.py [SCRATCH_PARENT]
"""
import importlib.util
import io
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import types
import unittest
from unittest import mock

sys.dont_write_bytecode = True
SOURCE = Path(__file__).resolve().parents[1]
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None
spec = importlib.util.spec_from_file_location("locachy_vm", SOURCE / "link/locachy_vm.py")
vm = importlib.util.module_from_spec(spec)
spec.loader.exec_module(vm)

# What the architectures' command lines differ in; the rest is written once in the cases.
OWN = {
    "x86_64": dict(
        machine="q35", smm=",smm=on", tcg="max", windows=vm.HYPERV_CPU, scsi="", disk="ide-hd,drive=hd0,bus=ide.0",
        cd0="ide-cd,drive=cd0,bus=ide.1", cd1="ide-cd,drive=cd1,bus=ide.2", seed="",
        gpu="virtio-vga", gl="virtio-vga-gl", keyboard="", tpm="tpm-tis"),
    "aarch64": dict(
        machine="virt", smm="", tcg="cortex-a57", windows="host", scsi="-device virtio-scsi-pci,id=scsi0",
        disk="scsi-hd,drive=hd0,bus=scsi0.0", cd0="scsi-cd,drive=cd0,bus=scsi0.0", cd1="scsi-cd,drive=cd1,bus=scsi0.0",
        seed=",if=none,id=ci0 -device scsi-cd,drive=ci0,bus=scsi0.0",
        gpu="virtio-gpu-pci", gl="virtio-gpu-gl-pci", keyboard="-device usb-kbd,bus=xhci.0", tpm="tpm-tis-device"),
}
FLASH = ("-drive if=pflash,format=raw,unit=0,readonly=on,file=/code.fd "
         "-drive if=pflash,format=raw,unit=1,file=/vars.fd ")


def machine(arch):
    """This process as on a machine of arch (its uname)."""
    return mock.patch.object(os, "uname", lambda: os.uname_result(("Linux", "fixture", "1", "1", arch)))


def devices(argv):
    return [argv[index + 1] for index, arg in enumerate(argv) if arg == "-device"]


class CommandLines(unittest.TestCase):
    maxDiff = None

    def test_every_architecture_is_described(self):
        self.assertEqual((set(OWN), set(vm.GUESTS)), (set(vm.locachy_sys.ARCH_TABLE),) * 2)

    def test_a_linux_guest_with_a_window_media_and_a_tpm(self):
        for arch, own in OWN.items():
            qemu = "qemu-system-" + arch
            with self.subTest(arch=arch):
                argv = vm.build_vm_argv("guest", qemu=qemu, memory_mib=2048, cpus=2, disk_path="/d.qcow2", disk_fmt="qcow2",
                                        ovmf_code="/code.fd", ovmf_vars="/vars.fd", iso="/i.iso", cloud_init="/c.img",
                                        display="gtk", net="user", tpm_sock="/r/tpm", qmp_sock="/r/qmp", enable_kvm=False)
                self.assertEqual(argv, (
                    "{qemu} -name locachy-vm[guest] -machine {machine},accel=tcg -cpu {tcg} -smp 2 -m 2048 " + FLASH +
                    "-object iothread,id=io0 {scsi} "
                    "-drive file=/d.qcow2,format=qcow2,if=none,id=hd0,cache=none,aio=io_uring,discard=unmap "
                    "-device virtio-blk-pci,drive=hd0,iothread=io0 "
                    "-drive file=/i.iso,media=cdrom,readonly=on,if=none,id=cd0 -device {cd0},bootindex=1 "
                    "-drive file=/c.img,format=raw,media=cdrom,readonly=on{seed} "
                    "-device {gpu} -device qemu-xhci,id=xhci {keyboard} -device usb-tablet,bus=xhci.0 "
                    "-display gtk,gl=off,window-close=off -qmp unix:/r/qmp,server=on,wait=off -nic user,model=virtio-net-pci "
                    "-chardev socket,id=chrtpm,path=/r/tpm -tpmdev emulator,id=tpm0,chardev=chrtpm -device {tpm},tpmdev=tpm0"
                ).format(qemu=qemu, **own).split())

    def test_a_windows_guest_on_a_sata_disk_over_vnc_with_a_share(self):
        for arch, own in OWN.items():
            qemu = "qemu-system-" + arch
            with self.subTest(arch=arch):
                argv = vm.build_vm_argv("guest", qemu=qemu, os_kind="windows", memory_mib=2048, cpus=2, disk_path="/d.raw",
                                        disk_bus="sata", disk_serial="S1", ovmf_code="/code.fd", ovmf_vars="/vars.fd",
                                        virtio_iso="/v.iso", rng=True, vnc="127.0.0.1:1", gpu="std",
                                        share_sockets=[("home", "/r/vfs")], enable_kvm=True)
                self.assertEqual(argv, (
                    "{qemu} -name locachy-vm[guest] -enable-kvm -machine {machine}{smm},memory-backend=mem -cpu {windows} "
                    "-smp 2 -m 2048 -object memory-backend-memfd,id=mem,size=2048M,share=on " + FLASH + "{scsi} "
                    "-drive file=/d.raw,format=raw,if=none,id=hd0,cache=none,aio=io_uring,discard=unmap -device {disk} "
                    "-object rng-builtin,id=rng0 -device virtio-rng-pci,rng=rng0 "
                    "-drive file=/v.iso,media=cdrom,readonly=on,if=none,id=cd1 -device {cd1} "
                    "-device qemu-xhci,id=xhci {keyboard} -device usb-tablet,bus=xhci.0 "
                    "-display none -vnc 127.0.0.1:1 -nic none "
                    "-chardev socket,id=vfs0,path=/r/vfs -device vhost-user-fs-pci,queue-size=1024,chardev=vfs0,tag=home"
                ).format(qemu=qemu, **own).split())

    def test_smm_and_the_display_devices_are_what_the_machine_has(self):
        for arch, own in OWN.items():
            qemu = "qemu-system-" + arch
            with self.subTest(arch=arch):
                def build(**options):
                    return vm.build_vm_argv("guest", qemu=qemu, disk_path="/d.raw", ovmf_code="/code.fd", ovmf_vars="/vars.fd",
                                            **options)
                with mock.patch.object(vm.os, "access", lambda *args, **kw: True):  # /dev/kvm there
                    argv = build(smm=True)
                self.assertEqual([argv[argv.index(flag) + 1] for flag in ("-machine", "-cpu")],
                                 [f"{own['machine']},accel=kvm{own['smm']}", "host"])
                disk = "virtio-blk-pci,drive=hd0,iothread=io0"
                self.assertEqual(devices(argv), [disk])  # no window, no media: no display, controller or USB
                self.assertIn(own["gl"], devices(build(display="gtk", gpu="gl")))
                argv = build(gpu="virtio-vga")
                self.assertEqual((argv[argv.index("-vga") + 1], devices(argv)), ("none", [disk, own["gpu"]]))

    def test_the_guest_is_the_machines_architecture_or_the_named_qemus(self):
        for arch in OWN:
            with self.subTest(arch=arch), machine(arch), mock.patch.dict(os.environ):
                os.environ.pop("LOCACHY_QEMU_BIN", None)
                self.assertEqual(vm.qemu_command(), "qemu-system-" + arch)
                self.assertEqual(vm.guest_arch("/opt/another-name")["arch"], arch)
                for other in OWN:
                    os.environ["LOCACHY_QEMU_BIN"] = f"/opt/qemu-system-{other}"
                    self.assertEqual(vm.guest_arch(vm.qemu_command())["arch"], other)


class Firmware(unittest.TestCase):
    """QEMU's names (doubles), and a UEFI for each with the descriptor its package has, side by side."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="vm-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.bin, descriptors = self.root / "bin", self.root / "firmware"
        for directory in (self.bin, descriptors):
            directory.mkdir()
        self.qemu, self.uefi = {}, {}
        for arch, help_line, machines in (
                ("x86_64", "q35                  Standard PC (Q35 + ICH9, 2009) (alias of pc-q35-10.1)", "pc-q35-*"),
                ("aarch64", "virt                 QEMU 10.1 ARM Virtual Machine (alias of virt-10.1)", "virt-*")):
            self.qemu[arch] = self.double("qemu-system-" + arch, f'[ "$*" = "-machine help" ] && echo "{help_line}"')
            code, template = self.uefi[arch] = [self.root / f"{arch}-{part}.fd" for part in ("code", "vars")]
            code.write_text("code of " + arch)
            template.write_text("variables of " + arch)
            (descriptors / f"60-{arch}.json").write_text(json.dumps({
                "interface-types": ["uefi"], "features": [], "targets": [{"architecture": arch, "machines": [machines]}],
                "mapping": {"device": "flash", "executable": {"filename": str(code), "format": "raw"},
                            "nvram-template": {"filename": str(template), "format": "raw"}}}))
        patch = mock.patch.object(vm, "OVMF_FIRMWARE_DIRS", (descriptors,))
        patch.start()
        self.addCleanup(patch.stop)

    def double(self, name, body):
        path = self.bin / name
        path.write_text("#!/bin/sh\n" + body + "\n")
        path.chmod(0o755)
        return str(path)

    def test_a_guest_without_a_bios_always_starts_its_own_uefi(self):
        for arch, qemu in self.qemu.items():
            code, template = self.uefi[arch]

            def build(**options):
                return vm.build_vm_argv("guest", qemu=qemu, disk_path="/d.raw", enable_kvm=False, **options)
            with self.subTest(arch=arch):
                argv = build()  # not asked for: a PC starts its BIOS
                self.assertEqual("-bios" in argv, arch == "aarch64")
                self.assertTrue(arch == "x86_64" or argv[argv.index("-bios") + 1] == str(code), argv)
                self.assertNotIn("pflash", " ".join(argv))
                state = self.root / ("state-" + arch)
                state.mkdir()
                argv = build(uefi=True, state_dir=str(state))
                self.assertEqual([a for a in argv if "pflash" in a],
                                 [f"if=pflash,format=raw,unit=0,readonly=on,file={code}",
                                  f"if=pflash,format=raw,unit=1,file={state / 'ovmf-vars.fd'}"])
                self.assertNotIn("-bios", argv)
                self.assertEqual((state / "ovmf-vars.fd").read_text(), template.read_text())
                with mock.patch.object(vm, "OVMF_FIRMWARE_DIRS", ()), mock.patch.dict(vm.GUESTS[arch], code=(), vars=()), \
                        self.assertRaisesRegex(RuntimeError, rf"\(edk2\) for {arch} virtual machines is not installed"):
                    build(**({} if arch == "aarch64" else {"uefi": True, "state_dir": str(state)}))

    def test_a_vm_apps_configuration_asks_for_uefi_where_there_is_no_bios(self):
        self.double("qemu-img", 'echo \'{"format": "raw"}\'')
        disk = self.root / "disk.raw"
        disk.write_bytes(b"\0" * 512)
        real, asked = vm.locachy_sys.capture_command, []

        def capture(command, **options):
            if "custom-argv" not in command:
                return real(command, **options)
            asked.append(json.loads(command[command.index("custom-argv") + 2]))
            return subprocess.CompletedProcess(command, 0, b"qemu\0", b"")

        for number, (arch, choice, uefi) in enumerate((("x86_64", None, False), ("x86_64", "1", True),
                                                       ("aarch64", None, True), ("aarch64", "0", False))):
            conf = {"vm_kind": "custom", "vm_disk": str(disk), "vm_display": "none"}
            conf.update({} if choice is None else {"vm_uefi": choice})
            snapshot = "".join(f"{key}\0{value}\0" for key, value in conf.items()).encode()
            state = self.root / "vmstate" / str(number)
            args = types.SimpleNamespace(name="guest", config=str(self.root / "guest.conf"), qmp="/r/qmp", want_net="0",
                                         state_dir=str(state), uid=os.getuid(), pulse="/r/none", prefix_count=0, launch=[])
            with self.subTest(arch=arch, vm_uefi=choice), \
                    mock.patch.dict(os.environ, PATH=str(self.bin) + os.pathsep + os.environ["PATH"],
                                    LOCACHY_QEMU_BIN=self.qemu[arch]), \
                    mock.patch.object(sys, "stdin", types.SimpleNamespace(buffer=io.BytesIO(snapshot))), \
                    mock.patch.object(vm.locachy_sys, "capture_command", capture):
                self.assertEqual(vm._prepare_vm(args), ["0", "0", "", "qemu"])
                given = asked[-1]
                self.assertEqual(given["qemu"], self.qemu[arch])
                self.assertEqual((given["uefi"], given["state_dir"]), (uefi, str(state) if uefi else None), given)


class Session(unittest.TestCase):
    def test_a_failed_start_ends_only_once_qemu_is_gone(self):
        """A killed QEMU with much memory or a passed-through device outlives stop_processes' limit."""
        started = []

        def ready(_qemu, _helpers):
            raise RuntimeError("not ready")
        with mock.patch.object(vm, "stop_processes"), self.assertRaisesRegex(RuntimeError, "not ready"):
            vm.run_vm_session(["sleep", "0.5"], ready=ready, on_start=started.append)
        self.assertEqual([qemu.returncode for qemu in started], [0])

    def test_a_signal_before_qemu_ends_the_helpers_and_starts_none(self):
        def helpers_ready(_helpers):
            os.kill(os.getpid(), signal.SIGTERM)
        before = signal.getsignal(signal.SIGTERM)
        with self.assertRaises(SystemExit) as stopped:
            vm.run_vm_session(["sleep", "9"], on_helpers=helpers_ready, on_start=self.fail, abort_on_signal=True)
        self.assertEqual((stopped.exception.code, signal.getsignal(signal.SIGTERM)), (143, before))


if __name__ == "__main__":
    unittest.main()
