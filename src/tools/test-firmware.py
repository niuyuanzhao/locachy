#!/usr/bin/env python3
"""Unit and contract tests for locachy-firmware (fwupd, BIOS settings, flashrom).
  python3 -B tools/test-firmware.py [SCRATCH_PARENT]
"""
import contextlib
import hashlib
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
import unittest
from unittest import mock

sys.dont_write_bytecode = True
SOURCE = Path(__file__).resolve().parents[1]
loader = importlib.machinery.SourceFileLoader("locachy_firmware", str(SOURCE / "link/locachy-firmware"))
spec = importlib.util.spec_from_loader(loader.name, loader)
fw = importlib.util.module_from_spec(spec)
loader.exec_module(fw)
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None


class FirmwareHelperTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="test-fw-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        # Offline unless a test says otherwise; the fixed paths, injected here.
        for name, value in (("route_mutation", mock.Mock(return_value=(None, "offline"))),
                            ("FIRMWARE_LOCK_PATH", str(self.root / "firmware.lock")),
                            ("SNAPSHOT_DIR", str(self.root / "snapshots")),
                            ("JOB_DIR", str(self.root / "jobs")),
                            ("SPOOL_OWNER", os.getuid())):
            p = mock.patch.object(fw, name, value)
            p.start()
            self.addCleanup(p.stop)

    def make_script(self, name: str, body: str) -> Path:
        p = self.root / name
        p.write_text("#!/usr/bin/env python3\n" + body, encoding="utf-8")
        p.chmod(0o755)  # as the programs it stands in for: any user runs it (curl runs as nobody under root)
        return p

    @staticmethod
    def netns_stand_in(elsewhere, seen=None):
        """lsys.netns_argv as it answers with locachy-net another namespace (elsewhere) or not
        (this process in it, or none: the live medium); seen gets (ns, required, disable_env)."""
        def netns_argv(cmd, ns=fw.lsys.DEFAULT_NETNS, *, required, disable_env=None):
            if seen is not None:
                seen.append((ns, required, disable_env))
            argv = [str(c) for c in cmd]
            return ["ip", "netns", "exec", ns, *argv] if elsewhere else argv
        return netns_argv

    def power_supply_ac(self, status, word, stderr="", name="power-supply-ac"):
        """A power-supply-ac double: prints word, stderr to stderr, writes its
        environment to NAME.env, exits status (0 online, 1 offline, 2 unknown,
        3 unreadable: progs/power-supply-ac.c)."""
        p = self.root / name
        p.write_text("#!/bin/sh\n"
                     f"/usr/bin/env > '{p}.env'\n"
                     f"echo '{word}'\n"
                     + (f"echo '{stderr}' >&2\n" if stderr else "")
                     + f"exit {status}\n", encoding="utf-8")
        p.chmod(0o755)
        return p

    def test_fwupd_devices_and_releases(self):
        mock_fwupd = self.make_script("fwupdmgr", """
import json, sys
args = sys.argv[1:]
if "get-devices" in args:
    print(json.dumps({"Devices": [{
        "DeviceId": "dev-sys-01",
        "Name": "System Firmware",
        "Vendor": "LENOVO",
        "Version": "0.1.27",
        "Flags": ["updatable", "can-verify"],
        "Children": [{
            "DeviceId": "dev-nvme-02",
            "Name": "NVMe SSD",
            "Vendor": "Samsung",
            "Version": "2B2QEXM7",
            "Flags": ["updatable", "locked"]
        }]
    }]}))
elif "get-updates" in args:
    print(json.dumps({"Devices": [{
        "DeviceId": "dev-sys-01",
        "Releases": [{"Version": "0.1.29"}]
    }]}))
elif "get-releases" in args:
    print(json.dumps({"Releases": [
        {"Version": "0.1.29", "RemoteId": "lvfs", "Locations": ["https://example.org/029.cab"], "Description": "<p>Fix S3 resume</p>"},
        {"Version": "0.1.27", "RemoteId": "lvfs", "Locations": ["https://example.org/027.cab"], "Description": "<p>Current</p>"},
        {"Version": "0.1.25", "RemoteId": "lvfs", "Locations": ["https://example.org/025.cab"], "Description": "<p>Older</p>"}
    ]}))
""")
        with mock.patch.object(fw, "FWUPD_BIN_PATH", str(mock_fwupd)):
            buf = io.StringIO()
            with mock.patch("sys.stdout", buf):
                self.assertEqual(fw.cmd_fwupd_devices(None), 0)
            lines = buf.getvalue().strip().splitlines()
            self.assertEqual(len(lines), 2)
            self.assertIn("dev-sys-01\tSystem Firmware\tLENOVO\t0.1.27\t0.1.29\tupdate:0.1.29,verifiable", lines[0])
            self.assertIn("dev-nvme-02\tNVMe SSD\tSamsung\t2B2QEXM7\t\tupdatable,locked", lines[1])

            rbuf = io.StringIO()
            rargs = type("A", (), {"device_id": "dev-sys-01", "current_version": "0.1.27"})()
            with mock.patch("sys.stdout", rbuf):
                self.assertEqual(fw.cmd_fwupd_releases(rargs), 0)
            rlines = rbuf.getvalue().strip().splitlines()
            self.assertEqual([l.split("\t")[1] for l in rlines], ["upgrade", "reinstall", "downgrade"])
            self.assertIn("Fix S3 resume", rlines[0])

    def test_network_actions_run_in_locachy_net(self):
        """A system job runs in the root namespace (lo alone): fwupd's
        downloads go into locachy-net, with the rest of its action; what
        needs no network (and the daemon, the devices) stays as it is."""
        calls = self.root / "calls"
        stand_in = self.make_script("fwupdmgr", f"""
import sys
open({str(calls)!r}, "a").write(" ".join(sys.argv[1:]) + "\\n")
print("{{}}")
""")

        class Exec(Exception):
            pass

        def execvp(file, argv):
            raise Exec(file, argv)

        def action(name):
            args = type("A", (), {"action": name, "target": "dev-sys-01", "extra": "https://example.org/029.cab"})()
            with mock.patch("sys.stdout", io.StringIO()):
                return fw.cmd_fwupd_action(args)

        argv = ["/usr/local/bin/locachy-firmware", "fwupd-action", "refresh"]
        seen = []
        with mock.patch.object(fw, "FWUPD_BIN_PATH", str(stand_in)), \
                mock.patch.object(fw.os, "execvp", execvp), mock.patch.object(fw.sys, "argv", argv):
            with mock.patch.object(fw.lsys, "netns_argv", self.netns_stand_in(True, seen)):
                for name in ("refresh", "update", "install-release"):
                    with self.assertRaises(Exec) as e:
                        action(name)
                    self.assertEqual(e.exception.args, ("ip", ["ip", "netns", "exec", "locachy-net", sys.executable,
                                                               "-I", os.path.abspath(fw.__file__)] + argv[1:]), name)
                # The shared netns_argv, never required: without locachy-net the action runs as it is.
                self.assertEqual(seen, [("locachy-net", False, None)] * 3)
                self.assertFalse(calls.exists(), "fwupdmgr ran outside locachy-net")
                for name in ("verify", "unlock"):
                    self.assertEqual(action(name), 0)
                self.assertEqual(len(seen), 3, "an action without network was moved")
                self.assertEqual(calls.read_text(), "verify dev-sys-01\nunlock dev-sys-01 --assume-yes\n")
            calls.unlink()
            # netns_argv leaves the command as it is (in locachy-net already: the re-executed one; or no
            # locachy-net: no network service yet): fwupdmgr itself, nothing else.
            with mock.patch.object(fw.lsys, "netns_argv", self.netns_stand_in(False)):
                self.assertEqual(action("refresh"), 0)
                self.assertEqual(action("update"), 0)
            self.assertEqual(calls.read_text(), "get-remotes --json\nrefresh --force\n"
                                                "update --assume-yes --no-reboot-check\n")

    def test_bios_attributes_read_and_write(self):
        attrs = self.root / "attributes"
        sc = attrs / "SecurityChip"
        sc.mkdir(parents=True)
        # write_sysfs_attr writes at offset 0 without truncating (a sysfs store takes the whole
        # buffer); a plain fixture file keeps any longer old tail, so the seeded value is the shorter.
        (sc / "current_value").write_text("Active\n")
        (sc / "possible_values").write_text("Active;Inactive;Disable\n")
        (sc / "type").write_text("enumeration\n")
        (sc / "display_name").write_text("Security Chip (TPM)\n")
        (attrs / "save_settings").write_text("single\n")
        (attrs / "pending_reboot").write_text("1\n")

        with mock.patch.object(fw, "BIOS_ATTRS_OVERRIDE", str(attrs)):
            buf = io.StringIO()
            with mock.patch("sys.stdout", buf):
                self.assertEqual(fw.cmd_bios_list(None), 0)
            self.assertEqual(
                buf.getvalue().strip(),
                "SecurityChip\tActive\tActive;Inactive;Disable\tenumeration\tSecurity Chip (TPM)"
            )
            out = io.StringIO()
            with mock.patch("sys.stdout", out):
                rc = fw.cmd_bios_set(type("A", (), {"name": "SecurityChip", "value": "Inactive"})())
            self.assertEqual(rc, 0)
            self.assertEqual((sc / "current_value").read_bytes(), b"Inactive\n")
            self.assertIn("next reboot", out.getvalue())

    def test_bios_set_refuses_graphics_interlocked_attributes(self):
        """gpu_mux_mode and dgpu_disable carry locachy-gpu-graphics' interlocks (pending
        reboot, eGPU, internal panel): bios-set refuses them with status 2, writes nothing
        and submits no job, whatever the value."""
        attrs = self.root / "attributes"
        for name in ("gpu_mux_mode", "dgpu_disable"):
            (attrs / name).mkdir(parents=True)
            (attrs / name / "current_value").write_text("0\n")
        (attrs / "pending_reboot").write_text("0\n")
        with mock.patch.object(fw, "BIOS_ATTRS_OVERRIDE", str(attrs)), \
                mock.patch.object(fw, "run_mutation") as mutate, \
                mock.patch("sys.stdout", io.StringIO()), mock.patch("sys.stderr", io.StringIO()) as err:
            for name in ("gpu_mux_mode", "dgpu_disable"):
                for value in ("0", "1"):
                    with self.subTest(name=name, value=value):
                        self.assertEqual(fw.cmd_bios_set(type("A", (), {"name": name, "value": value})()), 2)
            # The command line returns the same status (main's value is the exit status).
            with mock.patch.object(sys, "argv", ["locachy-firmware", "bios-set", "dgpu_disable", "1"]):
                self.assertEqual(fw.main(), 2)
            self.assertIn("use locachy-gpu-graphics", err.getvalue())
        mutate.assert_not_called()
        for name in ("gpu_mux_mode", "dgpu_disable"):
            self.assertEqual((attrs / name / "current_value").read_text(), "0\n")

    def test_sysfs_write_never_creates_or_follows_a_link(self):
        target = self.root / "target"
        target.write_text("kept\n")
        link = self.root / "link"
        link.symlink_to(target)
        with self.assertRaises(OSError):
            fw.write_sysfs_attr(link, "changed\n")
        self.assertEqual(target.read_text(), "kept\n")
        missing = self.root / "absent/current_value"
        with self.assertRaises(FileNotFoundError):
            fw.write_sysfs_attr(missing, "Active\n")
        self.assertFalse(missing.parent.exists())
        attr = self.root / "current_value"
        attr.write_text("Active\n")
        fw.write_sysfs_attr(attr, "Inactive\n")
        self.assertEqual(attr.read_bytes(), b"Inactive\n")

    def test_spi_programmers_probe_3x_backup_and_write_guards(self):
        usb = self.root / "usb/1-2"
        usb.mkdir(parents=True)
        (usb / "idVendor").write_text("1a86\n")
        (usb / "idProduct").write_text("5512\n")

        state_file = self.root / "flaky"
        mock_fr = self.make_script("flashrom", f"""
import os, sys
from pathlib import Path
args = sys.argv[1:]
if "-r" in args:
    out = Path(args[args.index("-r") + 1])
    flaky = Path({str(state_file)!r})
    if flaky.exists():
        n = int(flaky.read_text() or "0") + 1
        flaky.write_text(str(n))
        out.write_bytes((b"A" * 4095) + bytes([n]))
    else:
        out.write_bytes(b"CONSISTENT_ROM" * 512)
    sys.exit(0)
if "-w" in args:
    sys.exit(0)
if "-L" in args:
    print("Supported USB devices for the ft2232_spi programmer:")
    print("Vendor   Device                              USB IDs    Status")
    print("FTDI     FT2232H                             0403:6010  OK")
    print("FTDI     FT232H                              0403:6014  OK")
    print("")
    print("Supported devices for the serprog programmer:")
    print("All programmer devices speaking the serprog protocol")
    print("")
    print("Supported USB devices for the ch341a_spi programmer:")
    print("Vendor            Device   USB IDs    Status")
    print("Winchiphead (WCH) CH341A   1a86:5512  OK")
    print("Supported USB devices for the nv_sma_spi programmer:")
    print("Vendor     Device      USB IDs    Status")
    print("Nvidia SMA USB To SPI  0955:cf11  OK")
    sys.exit(0)
print('FREG0: Flash Descriptor region (0x00000000-0x00000fff) is read-only.')
print('FREG1: BIOS region (0x00500000-0x00bfffff) is read-write.')
print('FREG2: Management Engine region (0x00003000-0x004fffff) is locked.')
print('FREG3: Gigabit Ethernet region (0x00001000-0x00002fff) is read-write.')
print('Found Winbond flash chip "W25Q64.V" (8192 kB, SPI) on ch341a_spi.')
""")
        seams = {"FLASHROM_BIN_PATH": str(mock_fr), "USB_SYSFS_DIR": str(self.root / "usb"),
                 "ITCO_GUARD": False, "POWER_SUPPLY_AC": str(self.power_supply_ac(1, "offline"))}
        with contextlib.ExitStack() as stack:
            for name, value in seams.items():
                stack.enter_context(mock.patch.object(fw, name, value))
            pbuf = io.StringIO()
            with mock.patch("sys.stdout", pbuf):
                fw.cmd_spi_programmers(None)
            # flashrom -L's own table: the connected one first, with its name; the others undetected.
            self.assertEqual(pbuf.getvalue().splitlines(), [
                "internal\t1\tInternal mainboard SPI controller",
                "ch341a_spi\t1\tWinchiphead (WCH) CH341A",
                "ft2232_spi\t0\tFTDI FT2232H (+1 more)",
                "nv_sma_spi\t0\tNvidia SMA USB To SPI",
            ])

            prbuf = io.StringIO()
            with mock.patch("sys.stdout", prbuf):
                rc = fw.cmd_spi_probe(type("A", (), {"programmer": "ch341a_spi", "chip": ""})())
            self.assertEqual(rc, 0)
            self.assertIn("CHIP\tW25Q64.V\t8388608\tfd,bios,gbe", prbuf.getvalue())

            # 1) Flaky reads MUST fail and leave zero backup files behind
            bdir = self.root / "backups"
            state_file.write_text("0")
            rc = fw.cmd_spi_backup(type("A", (), {
                "programmer": "ch341a_spi", "out_dir": str(bdir), "chip": "", "regions": ""
            })())
            self.assertEqual(rc, 2)
            self.assertEqual(list(bdir.glob("*.bin")), [])

            # 2) Consistent 3x reads save verified .bin and .sha256
            state_file.unlink()
            rc = fw.cmd_spi_backup(type("A", (), {
                "programmer": "ch341a_spi", "out_dir": str(bdir), "chip": "", "regions": "fd,gbe,bios"
            })())
            self.assertEqual(rc, 0)
            bins = list(bdir.glob("*.bin"))
            self.assertEqual(len(bins), 1)
            expect_sha = hashlib.sha256(b"CONSISTENT_ROM" * 512).hexdigest()
            self.assertIn(expect_sha, Path(str(bins[0]) + ".sha256").read_text())

            # 3) Write guards: offline AC rejected on internal; wrong size rejected
            img = bins[0]
            with mock.patch("sys.stderr", io.StringIO()):
                self.assertEqual(fw.cmd_spi_write(type("A", (), {
                    "programmer": "internal", "image": str(img), "chip": "", "regions": "", "expected_size": 0
                })()), 3)
            self.assertEqual(fw.cmd_spi_write(type("A", (), {
                "programmer": "ch341a_spi", "image": str(img), "chip": "", "regions": "", "expected_size": 8388608
            })()), 4)
            self.assertEqual(fw.cmd_spi_write(type("A", (), {
                "programmer": "ch341a_spi", "image": str(img), "chip": "", "regions": "",
                "expected_size": img.stat().st_size
            })()), 0)
    def test_spi_write_consumes_a_private_copy_not_the_path_it_was_given(self):
        """A writer that replaces the given image while the request runs cannot
        change what is flashed: flashrom reads the job's own copy."""
        original = self.root / "image.bin"
        original.write_bytes(b"ORIGINAL" * 1024)
        seen = self.root / "seen.bin"
        mock_fr = self.make_script("flashrom", f"""
import sys
from pathlib import Path
args = sys.argv[1:]
target = Path(args[args.index("-w") + 1])
Path({str(original)!r}).write_bytes(b"REPLACED" * 1024)
Path({str(seen)!r}).write_bytes(target.read_bytes())
sys.exit(0)
""")
        seams = {"FLASHROM_BIN_PATH": str(mock_fr), "ITCO_GUARD": False}
        with contextlib.ExitStack() as stack:
            for name, value in seams.items():
                stack.enter_context(mock.patch.object(fw, name, value))
            with mock.patch("sys.stdout", io.StringIO()):
                rc = fw.cmd_spi_write(type("A", (), {"programmer": "ch341a_spi", "image": str(original), "chip": "",
                                                      "regions": "", "expected_size": 0})())
        self.assertEqual(rc, 0)
        self.assertEqual(seen.read_bytes(), b"ORIGINAL" * 1024)
        self.assertEqual(original.read_bytes(), b"REPLACED" * 1024)
        self.assertEqual(list((self.root / "snapshots").glob("firmware-input-*")), [])  # removed after use

    def test_spi_backup_options_pass_to_the_job_in_their_checked_form(self):
        args = type("A", (), {"programmer": "ch341a_spi", "out_dir": "/var/x", "chip": "W25Q64", "regions": "bios"})()
        self.assertEqual(fw.spi_job_args(args, [args.programmer, args.out_dir]),
                         ["ch341a_spi", "/var/x", "--chip", "W25Q64", "--regions", "bios"])
        bare = type("A", (), {"programmer": "internal"})()
        self.assertEqual(fw.spi_job_args(bare, ["internal"]), ["internal"])

    def test_production_backends_take_no_lock_flasher_or_guard_from_the_environment(self):
        self.assertNotIn("os.environ", (SOURCE / "link/locachy-firmware").read_text())
        efi = (SOURCE / "link/locachy-efi").read_text()
        self.assertNotIn("LOCACHY_EFI_LOCK", efi)
        self.assertIn('EFI_LOCK_PATH = "/run/locachy/efi.lock"', efi)

    def job_write(self, image):
        """cmd_spi_write as job 7's runner runs it: its status, what flashrom read."""
        seen = self.root / "seen.bin"
        seen.unlink(missing_ok=True)
        mock_fr = self.make_script("flashrom", f"""
import sys
from pathlib import Path
args = sys.argv[1:]
Path({str(seen)!r}).write_bytes(Path(args[args.index("-w") + 1]).read_bytes())
""")
        with mock.patch.object(fw, "route_mutation", return_value=(None, "job")), \
                mock.patch.object(fw, "job_number", lambda: "7"), \
                mock.patch.object(fw, "FLASHROM_BIN_PATH", str(mock_fr)), mock.patch.object(fw, "ITCO_GUARD", False), \
                mock.patch("sys.stdout", io.StringIO()), mock.patch("sys.stderr", io.StringIO()):
            rc = fw.cmd_spi_write(type("A", (), {"programmer": "ch341a_spi", "image": str(image), "chip": "",
                                                  "regions": "", "expected_size": 0})())
        return rc, (seen.read_bytes() if seen.exists() else None)

    def accept(self, content, number="7", digest=None, size=None):
        """What the jobs service leaves when it accepts job NUMBER: its copy
        (JOB_DIR/NUMBER.input) and its record (JOB_DIR/NUMBER.state)."""
        jobs = self.root / "jobs"
        jobs.mkdir(exist_ok=True)
        copy = jobs / f"{number}.input"
        copy.write_bytes(content)
        copy.chmod(0o600)
        (jobs / f"{number}.state").write_text(
            "kind=spi-write\n"
            f"image_sha256={digest or hashlib.sha256(content).hexdigest()}\n"
            f"image_size={len(content) if size is None else size}\n")
        return copy

    def test_a_job_flashes_only_its_accepted_copy_with_the_recorded_digest_and_size(self):
        content = b"ACCEPTED" * 512
        copy = self.accept(content)
        self.assertEqual(self.job_write(copy), (0, content))
        # Refused, nothing flashed: another digest or size recorded, no record,
        # the same bytes elsewhere, another job's copy, a link to the copy, a
        # copy others may write.
        self.accept(content, digest="0" * 64)
        self.assertEqual(self.job_write(copy), (1, None))
        self.accept(content, size=1)
        self.assertEqual(self.job_write(copy), (1, None))
        self.accept(content)
        (self.root / "jobs/7.state").unlink()
        self.assertEqual(self.job_write(copy), (1, None))
        copy = self.accept(content)
        elsewhere = self.root / "image.bin"
        elsewhere.write_bytes(content)
        self.assertEqual(self.job_write(elsewhere), (1, None))
        other = self.accept(content, number="8")
        self.assertEqual(self.job_write(other), (1, None))
        link = self.root / "link.input"
        link.symlink_to(copy)
        self.assertEqual(self.job_write(link), (1, None))
        copy.chmod(0o666)
        self.assertEqual(self.job_write(copy), (1, None))

    # --- SPI backups belong to the folder's owner, whoever that is ---

    def backup_with_owner(self, out_dir, owner=(4321, 4321), fchown_error=None, chown_error=None):
        """cmd_spi_backup into out_dir with the nearest existing ancestor owned
        by owner (a user who is not uid 1000); (status, chown calls, stderr)."""
        mock_fr = self.make_script("flashrom", """
import sys
from pathlib import Path
args = sys.argv[1:]
Path(args[args.index("-r") + 1]).write_bytes(b"ROM" * 1024)
""")
        calls = []

        def chown(path, uid, gid, follow_symlinks=True):
            calls.append(("dir", str(path), uid, gid, follow_symlinks))
            if chown_error:
                raise chown_error

        def fchown(fd, uid, gid):
            calls.append(("file", os.readlink(f"/proc/self/fd/{fd}"), uid, gid))
            if fchown_error:
                raise fchown_error

        err = io.StringIO()
        with mock.patch.object(fw, "FLASHROM_BIN_PATH", str(mock_fr)), mock.patch.object(fw, "ITCO_GUARD", False), \
                mock.patch.object(fw, "backup_owner", return_value=owner), \
                mock.patch.object(fw.os, "chown", chown), mock.patch.object(fw.os, "fchown", fchown), \
                mock.patch("sys.stdout", io.StringIO()), mock.patch("sys.stderr", err):
            rc = fw.cmd_spi_backup(type("A", (), {"programmer": "ch341a_spi", "out_dir": str(out_dir),
                                                  "chip": "", "regions": ""})())
        return rc, calls, err.getvalue()

    def test_spi_backup_files_go_to_the_folders_owner_not_uid_1000(self):
        home = self.root / "home-of-4321"
        home.mkdir()
        rc, calls, _ = self.backup_with_owner(home)
        self.assertEqual(rc, 0)
        [image] = home.glob("spi-*.bin")
        files = sorted((os.path.realpath(c[1]), c[2], c[3]) for c in calls if c[0] == "file")
        real = os.path.realpath(image)
        self.assertEqual(files, [(real, 4321, 4321), (real + ".sha256", 4321, 4321)])
        self.assertFalse([c for c in calls if c[0] == "dir"])  # the folder was there: left as it was
        self.assertEqual(stat.S_IMODE(image.stat().st_mode), 0o600)
        self.assertEqual(stat.S_IMODE(Path(str(image) + ".sha256").stat().st_mode), 0o644)
        self.assertEqual(list((self.root / "snapshots").iterdir()), [])  # the reads are gone
        print("PASS firmware: SPI backup files are given to the folder's owner (4321), not uid 1000", flush=True)

    def test_spi_backup_makes_each_missing_folder_its_owners(self):
        home = self.root / "home"
        home.mkdir()
        out = home / "Firmware" / "spi"
        rc, calls, _ = self.backup_with_owner(out, owner=(2001, 2002))
        self.assertEqual(rc, 0)
        dirs = [c for c in calls if c[0] == "dir"]
        self.assertEqual(dirs, [("dir", str(home / "Firmware"), 2001, 2002, False),
                                ("dir", str(out), 2001, 2002, False)])
        self.assertTrue(all(c[2:4] == (2001, 2002) for c in calls if c[0] == "file"))
        self.assertEqual(len(list(out.glob("spi-*.bin"))), 1)
        print("PASS firmware: every folder a backup makes (~/Firmware, its subfolder) is its owner's", flush=True)

    def test_spi_backup_owner_is_the_nearest_existing_ancestors(self):
        home = self.root / "someone"
        home.mkdir()
        st = home.stat()
        self.assertEqual(fw.backup_owner(home / "Firmware" / "a" / "b"), (st.st_uid, st.st_gid))
        self.assertEqual(fw.backup_owner(home), (st.st_uid, st.st_gid))

    def test_spi_backup_that_cannot_be_given_fails_visibly(self):
        home = self.root / "home"
        home.mkdir()
        rc, _, err = self.backup_with_owner(home, fchown_error=PermissionError(1, "Operation not permitted"))
        self.assertEqual(rc, 1)
        self.assertIn("could not give", err)
        self.assertEqual(list(home.glob("spi-*")), [])  # nothing left behind as root's
        rc, _, err = self.backup_with_owner(home / "Firmware", chown_error=PermissionError(1, "Operation not permitted"))
        self.assertEqual(rc, 1)
        self.assertIn("could not give it to 4321:4321", err)
        self.assertIn("nothing read", err)

    def test_spi_backup_never_follows_a_link_at_the_backup_name(self):
        home = self.root / "home"
        home.mkdir()
        victim = self.root / "victim"
        victim.write_text("kept\n")
        with mock.patch.object(fw.time, "strftime", return_value="20260101-000000"):
            (home / "spi-ch341a_spi-20260101-000000.bin.sha256").symlink_to(victim)
            rc, _, err = self.backup_with_owner(home, owner=(os.getuid(), os.getgid()))
        self.assertEqual(rc, 1)
        self.assertEqual(victim.read_text(), "kept\n")
        self.assertIn("was not saved", err)

    # --- AC power before internal flashing: power-supply-ac's verdict ---
    # The rule itself (USB-PD online=2, scope=Device, unreadable online) is
    # base/power-supply.c's, tested by test-battery-adaptive.c.

    def test_ac_power_is_power_supply_acs_verdict(self):
        cases = [
            ("online (exit 0)", (0, "online", ""), True, ["AC power online"]),
            ("offline (exit 1)", (1, "offline", ""), False, ["offline", "Connect the AC adapter"]),
            # fwupd's fu_power_state_is_ac: any state but battery is AC (a desktop lists no supply).
            ("unknown (exit 2)", (2, "unknown", ""), True, ["no system power input reports online or offline",
                                                            "treated as AC power"]),
            ("unreadable (exit 3)", (3, "unknown", "power-supply-ac: cannot read /sys/class/power_supply: "
                                                   "Permission denied"),
             False, ["cannot be read (power-supply-ac: cannot read /sys/class/power_supply: Permission denied)",
                     "external programmer"]),
            ("another status", (9, "", "bad"), False, ["failed (status 9) (bad)"]),
        ]
        for i, (what, (status, word, stderr), expected, says) in enumerate(cases):
            stub = self.power_supply_ac(status, word, stderr, f"ac{i}")
            with self.subTest(what), mock.patch.object(fw, "POWER_SUPPLY_AC", str(stub)), \
                    mock.patch.dict(os.environ, {"LOCACHY_POWER_SUPPLY_DIR": str(self.root / "elsewhere")}):
                ok, why = fw.ac_power_ok()
                self.assertEqual(ok, expected, why)
                for text in says:
                    self.assertIn(text, why)
                # The caller's environment never selects the supplies it reads.
                self.assertNotIn("LOCACHY_POWER_SUPPLY_DIR", Path(f"{stub}.env").read_text())
        not_run = self.root / "not-executable"
        not_run.write_text("#!/bin/sh\nexit 0\n")
        for what, path, says in (("missing", self.root / "absent", "is missing"),
                                 ("not executable", not_run, "did not run")):
            with self.subTest(what), mock.patch.object(fw, "POWER_SUPPLY_AC", str(path)):
                ok, why = fw.ac_power_ok()
                self.assertFalse(ok, why)
                self.assertIn(says, why)
        print("PASS firmware: internal flashing on power-supply-ac online (0) or unknown (2, as fwupd); offline, "
              "unreadable, another status, missing or not runnable refused with the reason; no environment passed",
              flush=True)

    def test_internal_write_flashes_on_ac_or_unknown_and_refuses_battery_or_unreadable(self):
        img = self.root / "img.bin"
        img.write_bytes(b"X" * 4096)
        calls = self.root / "flashrom-calls"
        mock_fr = self.make_script("flashrom", f"import sys\nopen({str(calls)!r}, 'a').write(' '.join(sys.argv[1:]) + '\\n')\n")
        args = lambda: type("A", (), {"programmer": "internal", "image": str(img), "chip": "", "regions": "",
                                      "expected_size": 0})()
        with mock.patch.object(fw, "FLASHROM_BIN_PATH", str(mock_fr)), mock.patch.object(fw, "ITCO_GUARD", False), \
                mock.patch("sys.stdout", io.StringIO()) as out, mock.patch("sys.stderr", io.StringIO()) as err:
            for status, word in ((0, "online"), (2, "unknown")):
                with mock.patch.object(fw, "POWER_SUPPLY_AC", str(self.power_supply_ac(status, word, name=word))):
                    self.assertEqual(fw.cmd_spi_write(args()), 0)
            self.assertEqual(len(calls.read_text().splitlines()), 2)
            for status, word, stderr in ((1, "offline", ""),
                                         (3, "unknown", "power-supply-ac: cannot read /sys/class/power_supply: EIO")):
                with mock.patch.object(fw, "POWER_SUPPLY_AC",
                                       str(self.power_supply_ac(status, word, stderr, name=f"refused{status}"))):
                    self.assertEqual(fw.cmd_spi_write(args()), 3)
        self.assertEqual(len(calls.read_text().splitlines()), 2)  # nothing flashed after a refusal
        self.assertIn("Power check: AC power online.", out.getvalue())
        self.assertIn("Power check: no system power input reports online or offline", out.getvalue())
        self.assertIn("internal SPI flashing refused, nothing written: AC power is offline", err.getvalue())
        self.assertIn("cannot be read (power-supply-ac: cannot read /sys/class/power_supply: EIO)", err.getvalue())
        print("PASS firmware: an internal write runs flashrom on AC or an unknown state (logged); on battery or "
              "an unreadable state it is refused with the reason and writes nothing", flush=True)

    # --- install-release by address: HTTPS only, within fwupd's size, with its checksum ---

    def release_fixture(self, payload, checksum=None, size=None, uri="https://fwupd.example/r/029.cab"):
        """fwupdmgr and curl doubles: the release fwupd lists at uri; (calls, curl argv log).
        As root the helper runs curl as nobody (FETCH_USER): the fake is reachable and readable
        by every user, as /usr/bin/curl is, and keeps its record where any user may write."""
        if os.geteuid() == 0:
            closed = [str(d) for d in self.root.parents if not d.stat().st_mode & stat.S_IXOTH]
            if closed:
                self.fail(f"{', '.join(closed)}: not searchable by other users, so uid {fw.FETCH_USER} cannot "
                          "reach the fake curl; give the scratch parent o+x")
            self.root.chmod(0o711)  # searched, not listed
        record = self.root / "curl-record"  # the fake's record: written by the uid curl runs as
        record.mkdir(exist_ok=True)
        if os.geteuid() == 0:
            os.chown(record, fw.FETCH_USER, fw.FETCH_USER)
        record.chmod(0o700)
        calls, curl_log = self.root / "fw-calls", record / "argv"
        for f in (calls, curl_log):
            f.unlink(missing_ok=True)
        rel = {"Version": "0.1.29", "Locations": [uri], "RemoteId": "lvfs"}
        if checksum is not None:
            rel["Checksum"] = checksum
        if size is not None:
            rel["Size"] = size
        fwupd = self.make_script("fwupdmgr", f"""
import json, sys
open({str(calls)!r}, "a").write(" ".join(sys.argv[1:]) + "\\n")
if sys.argv[1] == "get-releases":
    print(json.dumps({{"Releases": [{json.dumps(rel)!s}]}}))
""")
        payload_file = self.root / "payload.bin"
        payload_file.write_bytes(payload)
        payload_file.chmod(0o644)
        curl = self.make_script("curl", f"""
import os, sys
open({str(curl_log)!r}, "a").write(" ".join(sys.argv[1:]) + "\\n"
                                   + f"as {{os.getuid()}}:{{os.getgid()}} groups {{os.getgroups()}}\\n")
sys.stdout.buffer.write(open({str(payload_file)!r}, "rb").read())
""")
        return fwupd, curl, calls, curl_log

    def install_release(self, fwupd, curl, uri="https://fwupd.example/r/029.cab"):
        args = type("A", (), {"action": "install-release", "target": "dev-sys-01", "extra": uri})()
        err = io.StringIO()
        with mock.patch.object(fw, "FWUPD_BIN_PATH", str(fwupd)), mock.patch.object(fw, "CURL_BIN", str(curl)), \
                mock.patch.object(fw.lsys, "netns_argv", self.netns_stand_in(False)), \
                mock.patch("sys.stdout", io.StringIO()), mock.patch("sys.stderr", err):
            rc = fw.cmd_fwupd_action(args)
        return rc, err.getvalue()

    def installed(self, calls):
        return [l for l in (calls.read_text().splitlines() if calls.exists() else []) if l.startswith("local-install")]

    def test_install_release_installs_only_what_fwupds_checksum_names(self):
        payload = b"CABINET" * 100
        good = hashlib.sha256(payload).hexdigest()
        fwupd, curl, calls, curl_log = self.release_fixture(payload, [hashlib.sha1(payload).hexdigest(), good],
                                                            len(payload))
        rc, _ = self.install_release(fwupd, curl)
        self.assertEqual(rc, 0)
        [line] = self.installed(calls)
        self.assertRegex(line, r"^local-install \S+/firmware\.cab dev-sys-01 --allow-reinstall --allow-older")
        argv = curl_log.read_text()
        # Fetched as the uid the download runs as: nobody under root (setpriv), this user otherwise.
        uid, gid = (fw.FETCH_USER, fw.FETCH_USER) if os.geteuid() == 0 else (os.getuid(), os.getgid())
        self.assertIn(f"as {uid}:{gid} groups", argv)
        for option in ("--proto =https", "--proto-redir =https", f"--max-redirs {fw.FETCH_MAX_REDIRS}",
                       f"--max-filesize {len(payload)}", "--tlsv1.2", "-- https://fwupd.example/r/029.cab"):
            self.assertIn(option, argv)
        print("PASS firmware: install-release fetches over HTTPS only, within fwupd's size, and installs "
              "only with fwupd's SHA-256", flush=True)

    def test_install_release_refuses_a_checksum_mismatch(self):
        fwupd, curl, calls, _ = self.release_fixture(b"TAMPERED", ["0" * 64], 8)
        rc, err = self.install_release(fwupd, curl)
        self.assertEqual(rc, 1)
        self.assertEqual(self.installed(calls), [])
        self.assertIn("sha256 mismatch", err)
        self.assertIn("expected " + "0" * 64, err)
        # No checksum listed at all: refused as well (fail closed).
        fwupd, curl, calls, curl_log = self.release_fixture(b"CAB", None, 3)
        rc, err = self.install_release(fwupd, curl)
        self.assertEqual(rc, 1)
        self.assertEqual(self.installed(calls), [])
        self.assertFalse(curl_log.exists())
        self.assertIn("lists no checksum", err)
        print("PASS firmware: install-release refuses a checksum mismatch and a release with no checksum", flush=True)

    def test_install_release_refuses_more_than_fwupds_size(self):
        payload = b"A" * 4096
        fwupd, curl, calls, _ = self.release_fixture(payload, [hashlib.sha256(payload).hexdigest()], 100)
        rc, err = self.install_release(fwupd, curl)
        self.assertEqual(rc, 1)
        self.assertEqual(self.installed(calls), [])
        self.assertIn("download exceeded size limit (100 bytes)", err)
        # A release larger than the cap is not fetched at all.
        fwupd, curl, calls, curl_log = self.release_fixture(payload, [hashlib.sha256(payload).hexdigest()],
                                                            fw.FETCH_MAX_BYTES + 1)
        rc, err = self.install_release(fwupd, curl)
        self.assertEqual(rc, 1)
        self.assertFalse(curl_log.exists())
        print("PASS firmware: install-release refuses an archive larger than fwupd's size or the cap", flush=True)

    def test_install_release_refuses_http_and_unlisted_addresses(self):
        payload = b"CAB"
        for uri in ("http://fwupd.example/r/029.cab", "ftp://fwupd.example/r/029.cab"):
            with self.subTest(uri=uri):
                fwupd, curl, calls, curl_log = self.release_fixture(payload, [hashlib.sha256(payload).hexdigest()],
                                                                    3, uri=uri)
                rc, err = self.install_release(fwupd, curl, uri)
                self.assertEqual(rc, 1)
                self.assertFalse(curl_log.exists())
                self.assertEqual(self.installed(calls), [])
                self.assertIn("only https://", err)
        fwupd, curl, calls, curl_log = self.release_fixture(payload, [hashlib.sha256(payload).hexdigest()], 3)
        rc, err = self.install_release(fwupd, curl, "https://elsewhere.example/evil.cab")
        self.assertEqual(rc, 1)
        self.assertFalse(curl_log.exists())
        self.assertIn("is not a release fwupd lists", err)
        print("PASS firmware: install-release refuses http://, other schemes and addresses fwupd does not list",
              flush=True)

    # --- fwupd failures are reported, not shown as "nothing there" ---

    def test_fwupd_errors_are_reported_not_empty(self):
        failing = self.make_script("fwupdmgr", """
import json, sys
print(json.dumps({"Error": {"Domain": "FwupdError", "Code": 14, "Message": "daemon is broken"}}))
sys.exit(1)
""")
        with mock.patch.object(fw, "FWUPD_BIN_PATH", str(failing)), \
                mock.patch.object(fw, "BIOS_ATTRS_OVERRIDE", str(self.root / "no-attributes")), \
                mock.patch("sys.stdout", io.StringIO()) as out, mock.patch("sys.stderr", io.StringIO()) as err:
            self.assertEqual(fw.cmd_bios_list(None), 1)
            with mock.patch.object(sys, "argv", ["locachy-firmware", "fwupd-devices"]):
                self.assertEqual(fw.main(), 1)
            with mock.patch.object(sys, "argv", ["locachy-firmware", "fwupd-releases", "dev"]):
                self.assertEqual(fw.main(), 1)
        self.assertEqual(out.getvalue(), "")
        self.assertEqual(err.getvalue().count("daemon is broken"), 3)
        nothing = self.make_script("fwupdmgr", """
import json
print(json.dumps({"Error": {"Domain": "FwupdError", "Code": 9, "Message": "No releases"}}))
""")
        with mock.patch.object(fw, "FWUPD_BIN_PATH", str(nothing)), mock.patch("sys.stdout", io.StringIO()) as out:
            self.assertEqual(fw.cmd_fwupd_releases(type("A", (), {"device_id": "d", "current_version": "1"})()), 0)
        self.assertEqual(out.getvalue(), "")
        print("PASS firmware: fwupd failures reach the caller with fwupd's reason; nothing-to-do is no rows",
              flush=True)

    def test_no_driver_names_or_module_loading_in_the_helper(self):
        text = (SOURCE / "link/locachy-firmware").read_text()
        for name in ("think-lmi", "dell-wmi-sysman", "hp-bioscfg", "asus-armoury", "samsung-galaxybook",
                     "ch341a", "urllib", "os.chown(dest, 1000"):
            self.assertNotIn(name, text)


if __name__ == "__main__":
    unittest.main()
