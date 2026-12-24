#!/usr/bin/env python3
"""UEFI registration safety without firmware writes; real OVMF is separate.
That the installer registers last, after the images: test-install.py."""
import contextlib
import importlib.machinery
import importlib.util
import io
import json
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import types
import unittest
from unittest import mock

SOURCE = Path(__file__).resolve().parents[1]
loader = importlib.machinery.SourceFileLoader("efi", str(SOURCE / "link/locachy-efi"))
spec = importlib.util.spec_from_loader(loader.name, loader)
efi = importlib.util.module_from_spec(spec)
loader.exec_module(efi)
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None
sys.path.insert(0, str(SOURCE / "link"))
import locachy_sys as lsys  # noqa: E402
GUID = "8129ca5c-784a-47e7-921a-d7a952726599"
P4 = "a1b2c3d4-e5f6-4708-9a0b-c1d2e3f45678"  # the Maintenance Windows ESP
OTHER = "11111111-2222-3333-4444-555555555555"


def row(number="0003", active=True, guid=GUID, loader=efi.LOADER, part=1, label=efi.LABEL):
    return f"Boot{number}{'*' if active else ' '} {label}\tHD({part},GPT,{guid},0x800,0x100000)/File({loader})\n"


class Registration(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="efi-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.esp = self.root / "esp"
        (self.esp / "EFI/locachy").mkdir(parents=True)
        self.image = self.esp / "EFI/locachy/locachy.efi"
        self.image.write_bytes(b"MZ\x00test")
        self.efi = self.root / "firmware"
        self.variables = self.efi / "efivars"
        self.variables.mkdir(parents=True)
        self.device = "/dev/nvme0n1p1"
        self.disk = "/dev/nvme0n1"
        self.fs = {"target": str(self.esp), "source": self.device, "fstype": "vfat", "options": "rw", "maj:min": "8:1"}
        self.part = {"path": self.device, "type": "part", "pkname": self.disk, "partn": 1,
                     "partuuid": GUID, "parttype": efi.ESP_TYPE, "pttype": "gpt", "maj:min": "8:1"}
        self.order = ["0001", "0002"]
        self.records = []
        self.calls = []
        self.fail = None
        self.bootnext = None
        self.part_guids = {1: GUID, 4: P4}
        p = mock.patch.object(efi, "EFI_LOCK_PATH", str(self.root / "efi.lock"))
        p.start()
        self.addCleanup(p.stop)
        patches = [mock.patch.object(efi, "EFI", self.efi), mock.patch.object(efi, "EFIVARS", self.variables),
                   mock.patch.object(efi, "command", self.command), mock.patch.object(efi.os, "stat", self.stat)]
        self.real_stat = os.stat
        # Capture stat before starting the replacement (the os module is shared).
        for p in patches:
            p.start()
            self.addCleanup(p.stop)

    def stat(self, path, *args, **kwargs):
        if str(path) == self.device:
            return types.SimpleNamespace(st_mode=stat.S_IFBLK | 0o600, st_rdev=os.makedev(8, 1))
        return self.real_stat(path, *args, **kwargs)

    def text(self):
        nxt = f"BootNext: {self.bootnext}\n" if self.bootnext else ""
        return "BootCurrent: 0001\n" + nxt + "BootOrder: " + ",".join(self.order) + "\n" + "".join(self.records)

    def command(self, args):
        self.calls.append(args)
        if args[0] == "findmnt":
            target = args[args.index("--mountpoint") + 1]
            fs = self.fs if target == str(self.esp) else {"target": str(self.variables), "fstype": "efivarfs", "options": "rw"}
            return json.dumps({"filesystems": [fs]})
        if args[0] == "lsblk":
            return json.dumps({"blockdevices": [self.part if args[-1] == self.device else {"type": "disk"}]})
        self.assertEqual(args[0], "efibootmgr")
        if args[1:] == ["--verbose"]:
            return self.text()
        if self.fail:
            raise RuntimeError(self.fail)
        if "--create-only" in args:
            num = f"{3 + len(self.records):04X}"
            label = args[args.index("--label") + 1]
            ldr = args[args.index("--loader") + 1]
            part = int(args[args.index("--part") + 1])
            self.records.append(row(num, label=label, loader=ldr, part=part, guid=self.part_guids.get(part, GUID)))
        elif "--active" in args:
            number = args[args.index("--bootnum") + 1]
            self.records = [r.replace("Boot" + number + " ", "Boot" + number + "*") for r in self.records]
        elif "--bootorder" in args:
            self.order = args[-1].split(",")
        elif "--delete-bootnum" in args:
            number = args[args.index("--bootnum") + 1]
            self.records = [r for r in self.records if not r.startswith("Boot" + number)]
        elif "--bootnext" in args:
            self.bootnext = args[-1]
        elif "--delete-bootnext" in args:
            self.bootnext = None
        else:
            self.fail("Unexpected mutation " + repr(args))
        return ""

    def register(self, first=False):
        with contextlib.redirect_stdout(io.StringIO()):
            return efi.register(self.esp, first)

    def mutations(self):
        return [c for c in self.calls if c[0] == "efibootmgr" and c[1:] != ["--verbose"]]

    def test_create_reuses_target_guid_and_partition_and_appends(self):
        self.assertEqual(self.register(), 0)
        self.assertEqual(self.order, ["0001", "0002", "0003"])
        self.assertEqual(self.mutations()[0], ["efibootmgr", "--create-only", "--disk", self.disk, "--part", "1",
                                               "--label", "LOCachy", "--loader", efi.LOADER])
        self.calls.clear()
        self.assertEqual(self.register(), 0)
        self.assertEqual(self.mutations(), [])

    def test_installer_first_preserves_other_entries_and_update_keeps_order(self):
        self.register(True)
        self.assertEqual(self.order, ["0003", "0001", "0002"])
        self.order = ["0002", "0003", "0001"]
        self.calls.clear()
        self.register()
        self.assertEqual(self.order, ["0002", "0003", "0001"])
        self.assertEqual(self.mutations(), [])

    def test_inactive_and_missing_from_order_repaired_without_recreation(self):
        self.records = [row(active=False)]
        self.register()
        self.assertEqual(self.order, ["0001", "0002", "0003"])
        self.assertFalse(any("--create-only" in c for c in self.mutations()))
        self.assertIn(["efibootmgr", "--bootnum", "0003", "--active"], self.mutations())

    def test_persistent_entry_prefers_ordered_duplicate_but_bootnext_prefers_first_exact(self):
        self.records = [row("0007", active=False), row("0008")]
        self.order.append("0008")
        self.assertEqual(self.register(), 0)
        self.assertEqual(self.mutations(), [])
        self.records += [row(n, active=False, guid=P4, loader=efi.WINMAINT_LOADER, part=4,
                             label=efi.WINMAINT_LABEL) for n in ("000A", "000B")]
        self.order.append("000B")
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(efi.set_windows_first(self.disk, 4, P4, esp=self.esp, bootnext=True,
                                                   label=efi.WINMAINT_LABEL), "000A")
        self.assertEqual(self.bootnext, "000A")
        self.assertEqual(self.order, ["0008", "0001", "0002"])  # LOCachy first, no Windows entry in BootOrder
        self.assertEqual(self.mutations(), [["efibootmgr", "--bootorder", "0008,0001,0002"],
                                            ["efibootmgr", "--bootnum", "000A", "--active"],
                                            ["efibootmgr", "--bootnext", "000A"]])

    def test_same_label_elsewhere_is_not_deleted_or_hijacked(self):
        foreign = row("0009", guid="9129ca5c-784a-47e7-921a-d7a952726599")
        self.records = [foreign]
        self.order.append("0009")
        self.register()
        self.assertIn(foreign, self.records)
        self.assertEqual(self.order, ["0001", "0002", "0009", "0004"])
        self.assertFalse(any("--delete-bootnum" in c for c in self.calls))

    def test_previous_entry_is_maintained_beside_current(self):
        prev = self.esp / "EFI/locachy/locachy-prev.efi"
        prev.write_bytes(b"MZ\x00prev")
        self.assertEqual(self.register(True), 0)
        self.assertEqual(self.order, ["0003", "0004", "0001", "0002"])
        _, _, found = efi.parse_entries(self.text())
        self.assertEqual([(i["label"], i["loader"]) for i in found],
                         [(efi.LABEL, efi.LOADER.lower()), (efi.PREV_LABEL, efi.PREV_LOADER.lower())])
        self.calls.clear()
        self.assertEqual(self.register(), 0)
        self.assertEqual(self.mutations(), [])

        # Existing single-entry installation upgraded: Previous is inserted right after LOCachy.
        self.records = [row("0003")]
        self.order = ["0002", "0003", "0001"]
        self.assertEqual(self.register(), 0)
        self.assertEqual(self.order, ["0002", "0003", "0004", "0001"])

        prev.unlink()
        prev.symlink_to(self.image)
        with self.assertRaisesRegex(RuntimeError, "linked boot image"):
            self.register()

    def test_wrong_loader_or_partition_is_not_reused(self):
        self.records = [row("0008", loader=r"\EFI\other.efi"), row("0009", part=2)]
        self.register()
        self.assertTrue(any("--create-only" in c for c in self.mutations()))

    def test_sd_nvme_and_mmc_names_use_metadata_not_string_trimming(self):
        for disk, part in [("/dev/sda", "/dev/sda3"), ("/dev/nvme0n1", "/dev/nvme0n1p3"), ("/dev/mmcblk0", "/dev/mmcblk0p3")]:
            self.device, self.disk = part, disk
            self.fs["source"] = part
            self.part.update(path=part, pkname=disk, partn=3)
            self.assertEqual(efi.esp_target(self.esp), (disk, 3, GUID))

    def test_non_esp_or_identity_mismatch_refused(self):
        for field, bad in [("parttype", "linux"), ("pttype", "dos"), ("type", "crypt"), ("partuuid", "bad"), ("partn", 0), ("maj:min", "8:9")]:
            before = self.part.copy()
            self.part[field] = bad
            with self.assertRaises(RuntimeError):
                self.register()
            self.part = before
        self.assertEqual(self.mutations(), [])

    def test_missing_loader_or_not_a_mount_refused(self):
        self.image.unlink()
        with self.assertRaisesRegex(RuntimeError, "boot image required"):
            self.register()
        self.image.write_text("image")
        self.fs["target"] = str(self.root)
        with self.assertRaisesRegex(RuntimeError, "explicit filesystem mount"):
            self.register()
        self.assertEqual(self.mutations(), [])

    def test_no_uefi_readonly_or_unavailable_variables_do_not_mutate(self):
        with mock.patch.object(efi, "EFI", self.root / "absent"):
            with self.assertRaisesRegex(RuntimeError, "not booted in UEFI"):
                self.register()
        original = self.command
        def readonly(args):
            out = original(args)
            if args[0] == "findmnt" and str(self.variables) in args:
                return out.replace('"rw"', '"ro"')
            return out
        with mock.patch.object(efi, "command", readonly):
            with self.assertRaisesRegex(RuntimeError, "read-only"):
                self.register()
        self.assertEqual(self.mutations(), [])

    def test_variables_mounted_again_only_in_a_private_namespace(self):
        """pacman runs in locachy-net through `ip netns exec`, which mounts a
        sysfs of its own over /sys: its hooks (make.sh --boot, locachy-boot)
        see no efivarfs ("UEFI entry not ready" in every package job). There,
        in that private mount namespace, it is mounted again and the entry
        kept; in process 1's namespace it is never mounted, and said so."""
        mounted = []
        original = self.command

        def command(args):
            if args[0] == "findmnt" and str(self.variables) in args and not mounted:
                self.calls.append(args)
                raise RuntimeError(" ".join(args) + ": status 1")
            if args[0] == "mount":
                self.calls.append(args)
                mounted.append(args)
                return ""
            return original(args)
        with mock.patch.object(efi, "command", command), mock.patch.object(efi, "private_namespace", lambda: False):
            with self.assertRaisesRegex(RuntimeError, "efivarfs is not mounted"):
                self.register()
        self.assertEqual((mounted, self.mutations()), ([], []))
        with mock.patch.object(efi, "command", command), mock.patch.object(efi, "private_namespace", lambda: True):
            self.assertEqual(self.register(), 0)
        self.assertEqual(mounted, [["mount", "-t", "efivarfs", "-o", "nosuid,nodev,noexec", "efivarfs",
                                    str(self.variables)]])
        self.assertEqual(self.order, ["0001", "0002", "0003"])
        # locachy-pkg runs pacman through the shared locachy-net prefix.
        self.assertIn("in_net = lsys.in_net", (SOURCE / "link/locachy-pkg").read_text())
        self.assertIn('["ip", "netns", "exec", ns, *argv]', (SOURCE / "link/locachy_sys.py").read_text())

    def test_command_failure_keeps_boot_image_and_order(self):
        self.fail = "No space left on device"
        with self.assertRaisesRegex(RuntimeError, "No space"):
            self.register()
        self.assertEqual(self.order, ["0001", "0002"])
        self.assertTrue(self.image.is_file())

    def test_partial_firmware_failure_retries_without_another_entry(self):
        original = self.command
        failed = []
        def fail_order(args):
            if "--bootorder" in args and not failed:
                failed.append(True)
                raise RuntimeError("firmware refused BootOrder")
            return original(args)
        with mock.patch.object(efi, "command", fail_order):
            with self.assertRaisesRegex(RuntimeError, "refused BootOrder"):
                self.register()
        self.assertEqual(len(self.records), 1)
        self.calls.clear()
        self.register()
        self.assertFalse(any("--create-only" in c for c in self.mutations()))
        self.assertEqual(self.order, ["0001", "0002", "0003"])

    def test_parse_case_and_full_device_path(self):
        text = "BootOrder: 000a,000B\n" + row("000a", guid=GUID.upper(), loader=efi.LOADER.upper()).replace(
            "HD(", "PciRoot(0x0)/Pci(0x1,0)/HD(")
        order, _, records = efi.parse_entries(text)
        self.assertEqual(order, ["000A", "000B"])
        self.assertEqual(records[0]["guid"], GUID)
        self.assertEqual(records[0]["loader"], efi.LOADER.lower())

    def test_a_device_path_from_a_memory_mapped_or_card_controller_is_recognised(self):
        """U-Boot's EBBR firmware has no PciRoot; both separators efibootmgr prints before the path."""
        for node in ("VenHw(e61d73b9-a384-4acc-aeab-82e828f3628b)/eMMC(0x0)/", "MemoryMapped(0x0,0x11230000,0x1000)/",
                     "SD(0x1)/"):
            for separator in ("\t", "  "):
                with self.subTest(node=node, separator=separator):
                    _, _, records = efi.parse_entries(row().replace("\tHD(", separator + node + "HD("))
                    self.assertEqual([(r["part"], r["guid"], r["loader"]) for r in records],
                                     [(1, GUID, efi.LOADER.lower())])

    def test_a_failed_registration_names_the_architectures_fallback(self):
        for arch, fallback in (("x86_64", "BOOTX64.EFI"), ("aarch64", "BOOTAA64.EFI")):
            self.assertEqual(lsys.arch_info(arch)["efi_fallback"], fallback)
            uname = os.uname_result(("Linux", "fixture", "1", "1", arch))
            with self.subTest(arch=arch), mock.patch.object(sys, "argv", ["locachy-efi", "--esp", str(self.esp)]), \
                    mock.patch.object(efi.os, "geteuid", return_value=0), mock.patch.object(os, "uname", lambda: uname), \
                    mock.patch.object(efi, "register", side_effect=RuntimeError("no variables")), \
                    contextlib.redirect_stderr(io.StringIO()) as err:
                self.assertEqual(efi.main(), 1)
                self.assertIn(f"no variables; fallback EFI/BOOT/{fallback} is retained", err.getvalue())

    def test_efivar_bare_file_path_is_recognised(self):
        text = row().replace("File(" + efi.LOADER + ")", efi.LOADER)
        _, _, records = efi.parse_entries(text)
        self.assertEqual(records[0]["loader"], efi.LOADER.lower())
        _, _, records = efi.parse_entries(text.replace(" LOCachy\t", " LOCachy Backup\t"))
        self.assertEqual([r["label"] for r in records], ["LOCachy Backup"])  # not LOCachy's own

    def test_normal_update_refuses_a_stale_unmounted_efi_directory(self):
        boot = (SOURCE / "link/locachy-boot").read_text()
        start = boot.index('# An old directory under /efi')
        end = boot.index('[ -d "/usr/lib/modules/$version" ]', start)
        block = boot[start:end]
        tools = self.root / "bin"
        tools.mkdir()
        findmnt = tools / "findmnt"
        findmnt.write_text('#!/bin/sh\nexit 1\n')
        findmnt.chmod(0o755)
        env = dict(os.environ, PATH=str(tools) + os.pathsep + os.environ["PATH"])
        command = 'esp="$1/EFI"; boot="$1/image"\n' + block + '\nprintf "UNSAFE-WRITE\\n"\n'
        result = subprocess.run(["sh", "-eu", "-c", command, "sh", str(self.esp)], env=env,
                                text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("no FAT ESP mounted", result.stdout)
        self.assertNotIn("UNSAFE-WRITE", result.stdout)
        self.assertEqual(self.image.read_bytes(), b"MZ\x00test")
        self.assertLess(boot.index('# An old directory under /efi'), boot.index('set -- -p "$esp/locachy/locachy.efi"'))

    def windows_first(self):
        with contextlib.redirect_stdout(io.StringIO()):
            return efi.set_windows_first("/dev/nvme0n1", 4, P4, esp=self.esp)

    def ensure(self, keep):
        with contextlib.redirect_stdout(io.StringIO()):
            return efi.ensure_first(self.esp, winmaint_guid=P4, keep_windows_first=keep)

    def labels(self):
        _, _, found = efi.parse_entries(self.text())
        return {i["number"]: i["label"] for i in found}

    def test_windows_first_and_back_never_remove_locachy(self):
        """boot-default windows puts the (default) entry first and LOCachy second;
        a keeping heal leaves it; Return to LOCachy in Windows (LOCachy added first)
        releases it (exit 3, LOCachy first, entry out of BootOrder); switching back
        from LOCachy heals and deletes it. LOCachy's entry is there at every step."""
        self.records = [row("0001", label="Other OS", part=2, guid=OTHER, loader=r"\EFI\other\grub.efi"),
                        row("0002", label="Windows Boot Manager", part=4, guid=P4, loader=efi.WINMAINT_LOADER),
                        row("0003")]
        self.order = ["0003", "0001", "0002"]
        wf = self.windows_first()
        self.assertEqual(self.labels()[wf], efi.WINFIRST_LABEL)
        self.assertEqual(self.order, [wf, "0003", "0001"])  # Windows' own p4 entry leaves BootOrder
        self.assertEqual(self.labels()["0003"], efi.LABEL)

        self.calls.clear()
        self.assertEqual(self.ensure(keep=True), 0)  # LOCachy's boot-time heal while the mode is set
        self.assertEqual((self.order, self.mutations()), ([wf, "0003", "0001"], []))

        self.order = ["0003", wf, "0001"]  # bcdedit /set {fwbootmgr} displayorder LOCachy /addfirst
        self.assertEqual(self.ensure(keep=True), efi.RELEASED)
        self.assertEqual(self.order, ["0003", "0001"])
        self.assertEqual(self.labels()["0003"], efi.LABEL)

        self.calls.clear()
        self.assertEqual(self.windows_first(), wf)  # the same entry again, not another one
        self.assertFalse(any("--create-only" in c for c in self.mutations()))
        self.assertEqual(self.order, [wf, "0003", "0001"])
        self.assertEqual(self.ensure(keep=False), 0)  # boot-default locachy
        self.assertEqual(self.order, ["0003", "0001"])
        with contextlib.redirect_stdout(io.StringIO()):
            efi.remove_entry(label=efi.WINFIRST_LABEL)
        self.assertNotIn(wf, self.labels())
        self.assertEqual(self.labels()["0003"], efi.LABEL)
        self.assertEqual(self.order, ["0003", "0001"])

    def test_windows_first_keeps_previous_after_locachy_and_exit_status(self):
        prev = self.esp / "EFI/locachy/locachy-prev.efi"
        prev.write_bytes(b"MZ\x00prev")
        wf = self.windows_first()
        by_label = {label: number for number, label in self.labels().items()}
        loc, prv = by_label[efi.LABEL], by_label[efi.PREV_LABEL]
        self.assertEqual(self.order, [wf, loc, prv, "0001", "0002"])
        argv = ["locachy-efi", "--ensure-first", "--keep-windows-first", "--esp", str(self.esp), "--winmaint-guid", P4]
        with mock.patch.object(sys, "argv", argv), mock.patch.object(efi.os, "geteuid", return_value=0), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(efi.main(), 0)
            self.assertEqual(self.order, [wf, loc, prv, "0001", "0002"])
            self.order = [loc, prv, wf, "0001", "0002"]
            self.assertEqual(efi.main(), efi.RELEASED)
        self.assertEqual(self.order, [loc, prv, "0001", "0002"])

    def test_keep_without_a_windows_first_entry_is_released(self):
        self.records = [row("0003")]
        self.order = ["0001", "0003"]
        self.assertEqual(self.ensure(keep=True), efi.RELEASED)
        self.assertEqual(self.order, ["0003", "0001"])

    def test_boot_repair_is_early(self):
        boot = (SOURCE / "link/locachy-boot").read_text()
        self.assertLess(boot.index('= --register-only'), boot.index('kernel=$(pacman'))
        self.assertIn('exec /usr/local/bin/locachy-efi --esp /efi', boot)
        self.assertIn('if ! /usr/local/bin/locachy-efi --esp /efi', boot)

    def test_installed_target_prefix_imports_sibling_lib_under_isolated_python(self):
        prefix = self.root / "target/usr/local"
        (prefix / "bin").mkdir(parents=True)
        (prefix / "lib/locachy").mkdir(parents=True)
        tool = prefix / "bin/locachy-efi"
        tool.write_bytes((SOURCE / "link/locachy-efi").read_bytes())
        for module in ("locachy_config.py", "locachy_sys.py"):
            (prefix / "lib/locachy" / module).write_bytes((SOURCE / "link" / module).read_bytes())
        res = subprocess.run([sys.executable, "-I", str(tool), "--help"], capture_output=True, text=True, check=False)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("--first", res.stdout)


if __name__ == "__main__":
    unittest.main()
