#!/usr/bin/env python3
"""Pure fixture checks for the real-image boot driver's input and evidence.
  python3 -B tools/test-root-boot-unit.py SCRATCH_PARENT
"""
import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location("root_boot", Path(__file__).with_name("test-root-boot.py"))
boot = importlib.util.module_from_spec(spec)
spec.loader.exec_module(boot)
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "link"))
import locachy_sys as lsys  # noqa: E402


class RootBoot(unittest.TestCase):
    def test_fixture_password_and_terminal_command_are_keyboard_representable(self):
        for char in boot.PASSWORD + "echo boot-test-terminal-ok >/dev/kmsg":
            self.assertTrue(boot.keys_for(char))
        self.assertEqual(boot.keys_for("L"), ["shift", "l"])
        self.assertEqual(boot.keys_for(">"), ["shift", "dot"])
        with self.assertRaises(ValueError):
            boot.keys_for("中")

    def test_screenshot_needs_a_complete_rendered_ui(self):
        with tempfile.TemporaryDirectory(prefix="root-shot-", dir=SCRATCH) as temp:
            path = Path(temp) / "screen.ppm"
            path.write_bytes(b"P6\n320 200\n255\n" + b"\0" * 320 * 200 * 3)
            with self.assertRaisesRegex(RuntimeError, "no rendered UI"):
                boot.screenshot_pixels(path)
            path.write_bytes(b"P6\n320 200\n255\n" + (b"\0\0\0\x20\x30\x48\xff\xff\xff" * (320 * 200 // 3 + 1))[:320 * 200 * 3])
            evidence = boot.screenshot_pixels(path)
            self.assertEqual(evidence["width"], 320)
            self.assertGreater(evidence["non_background_pixels"], 1000)
            path.write_bytes(path.read_bytes()[:-1])
            with self.assertRaisesRegex(RuntimeError, "Incomplete"):
                boot.screenshot_pixels(path)

    def test_boot_image_command_line_from_rc_conf(self):
        """locachy-boot's own lines: settings' Boot rows (rc.conf) each time."""
        link = Path(__file__).resolve().parents[1] / "link"
        script = (link / "locachy-boot").read_text()
        block = script.split("rc=/etc/locachy/rc.conf\n", 1)[1].split('mkdir -p "$boot"', 1)[0]
        with tempfile.TemporaryDirectory(prefix="boot-cmdline-", dir=SCRATCH) as temp:
            rc = Path(temp) / "rc.conf"

            def cmdline(text, machines=None):
                if text is None:
                    rc.unlink(missing_ok=True)
                else:
                    rc.write_text(text)
                mdir = Path(temp) / "machines"
                if machines is not None:
                    mdir.mkdir(exist_ok=True)
                    for name, content in machines.items():
                        (mdir / name).write_text(content)
                env = dict(os.environ)
                env["LOCACHY_MACHINES_DIR"] = str(mdir)
                run = subprocess.run(["sh", "-euc", 'rc="$1"\nlib="$2"\n' + block + 'printf "%s\\n" "$cmdline"',
                                      str(link / "locachy-boot"), str(rc), str(link)],
                                     capture_output=True, text=True, env=env)
                self.assertEqual(run.returncode, 0, run.stderr)
                return run.stdout.strip(), run.stderr

            # With what this machine's architecture adds (test-boot-kernel.py has each one's).
            own = " ".join(filter(None, ("printk.devkmsg=on net.ifnames=0", lsys.arch_info()["cmdline_extra"])))
            quiet = "quiet loglevel=0 vt.global_cursor_default=0 " + own
            self.assertEqual(cmdline(None), (quiet, ""))
            self.assertEqual(cmdline('hibernate_after="30"\n')[0], quiet)
            self.assertEqual(cmdline('boot_verbose="1"\n')[0], "loglevel=7 " + own)
            self.assertEqual(cmdline('boot_cmdline="i915.enable_psr=0 mitigations=off"\n')[0],
                             quiet + " i915.enable_psr=0 mitigations=off")
            self.assertEqual(cmdline('boot_cmdline="i915.force_probe=!4688 xe.force_probe=4688"\n')[0],
                             quiet + " i915.force_probe=!4688 xe.force_probe=4688")
            self.assertEqual(cmdline('boot_cmdline="a"\nboot_cmdline="b=1"\n')[0], quiet + " b=1")
            self.assertEqual(
                cmdline('machine="hp-omen-17-ck1"\n',
                        machines={"hp-omen-17-ck1.conf": 'boot_cmdline="nouveau.modeset=0 i915.force_probe=!4688 xe.force_probe=4688"\n'})[0],
                quiet + " nouveau.modeset=0 i915.force_probe=!4688 xe.force_probe=4688",
            )
            self.assertEqual(
                cmdline('machine="hp-omen-17-ck1"\nboot_cmdline="override=1"\n',
                        machines={"hp-omen-17-ck1.conf": 'boot_cmdline="from_machine=1"\n'})[0],
                quiet + " override=1",
            )
            self.assertEqual(cmdline('gpu_unlock_targets="all"\n')[0], quiet + " gpu_unlock.targets=all")
            self.assertEqual(cmdline('gpu_unlock_targets="0000:01:00.0"\n')[0],
                             quiet + " gpu_unlock.targets=0000:01:00.0")
            self.assertEqual(cmdline('gpu_unlock_targets="off"\n')[0], quiet)
            line, err = cmdline('gpu_unlock_targets="bad;target"\n')
            self.assertEqual(line, quiet)
            self.assertIn("left out", err)
            line, err = cmdline('boot_cmdline="x; rm -rf /"\n')
            self.assertEqual(line, quiet)
            self.assertIn("left out", err)
            self.assertEqual(cmdline('boot_cmdline="$(id)"\n')[0], quiet)

    def test_initramfs_modules_are_packed_indexed_and_loaded_by_device(self):
        """locachy-boot's module packing on this machine's real kernel, then the
        initramfs's coldplug (modload, test-init-initramfs.c) over that image:
        a disk and a USB keyboard get their packed drivers; a GPU gets nothing
        (its driver is not in the image; where no built-in driver shows the
        firmware's screen, this machine's own may be: test-boot-kernel.py); a
        driver modprobe.d blacklists stays out: a UAS disk's, or an I2C
        keyboard's where the kernel has that one built in (Arch Linux ARM's)."""
        release = os.uname().release
        modules = Path("/usr/lib/modules") / release
        tools = [shutil.which(t) for t in ("depmod", "modprobe", "cc")]
        if not (modules / "modules.dep").is_file() or not all(tools):
            self.skipTest("needs a Linux kernel's modules, kmod and cc (harness on the build host)")
        builtin = {Path(line).name.split(".")[0].replace("-", "_")
                   for line in (modules / "modules.builtin").read_text().split()}
        kept_out, kept_out_alias = (("uas", "usb:v174Cp55AAd0100dc00dsc00dp00ic08isc06ip62in00") if "uas" not in builtin
                                    else ("i2c_hid_acpi", "acpi:PNP0C50:"))
        source = Path(__file__).resolve().parents[1]
        script = (source / "link/locachy-boot").read_text()
        functions = script[script.index("\nresolve_module() {"):script.index("# intel_iommu=on")]
        block = script[script.index("    # The kernel's modules in the image"):script.index("\nfi\n# The key table")]
        with tempfile.TemporaryDirectory(prefix="initramfs-modules-", dir=SCRATCH) as temp:
            temp = Path(temp)
            conf = temp / "modprobe.d"
            conf.mkdir()
            (conf / "keep-out.conf").write_text(f"blacklist {kept_out}\n")
            body = block.replace("/etc/modprobe.d", str(conf)) \
                        .replace("/usr/local/lib/modprobe.d", str(temp / "none-1")) \
                        .replace("/usr/lib/modprobe.d", str(temp / "none-2"))

            def pack(work, luks, required=()):
                work.mkdir()
                (work / "initramfs.list").write_text("")
                (work / "req.list").write_text("".join(r + "\n" for r in required))
                run = subprocess.run(["sh", "-euc", 'version="$1"; work="$2"; want_luks="$3"; dtbs=\n' + functions + body,
                                      "sh", release, str(work), luks], capture_output=True, text=True, timeout=300)
                return run

            work = temp / "work"
            run = pack(work, "1")
            self.assertEqual(run.returncode, 0, run.stderr)
            entries = (work / "initramfs.list").read_text().splitlines()
            packed = {Path(line.split()[1]).name.split(".")[0].replace("-", "_") for line in entries
                      if line.startswith("file /usr/lib/modules/") and ".ko" in line}
            self.assertTrue(packed, "no module packed")
            if os.uname().machine == "x86_64" or "/gpu/drm/sysfb/" in (modules / "modules.builtin").read_text():
                self.assertFalse([e for e in entries if "/kernel/drivers/gpu/" in e], "a GPU driver was packed")
            self.assertTrue([e for e in entries if "/kernel/drivers/hid/" in e], "no keyboard (HID) driver packed")
            skipped = [e for e in entries if "/kernel/drivers/usb/host/" in e and
                       any(s in e.replace("-", "_") for s in ("_cs.", "sl811_hcd", "isp116x_hcd"))]
            self.assertFalse(skipped, "mkinitcpio's usb/host filter was not applied")
            self.assertIn(f"file {conf}/keep-out.conf {conf}/keep-out.conf 0644 0 0", entries)
            for index in ("modules.dep", "modules.alias", "modules.dep.bin", "modules.devname"):
                self.assertIn(f"file /usr/lib/modules/{release}/{index} {work}/modules/usr/lib/modules/{release}/"
                              f"{index} 0644 0 0", entries)
            # The image root as the cpio list lays it out: the index and modules
            # (already in the stage), modprobe.d at its own path.
            image = work / "modules"
            (image / "etc/modprobe.d").mkdir(parents=True)
            shutil.copy(conf / "keep-out.conf", image / "etc/modprobe.d/keep-out.conf")
            # Devices by their modaliases: an NVMe controller, a USB disk's
            # interface (UAS and Bulk-Only), a GPU; the one kept out.
            aliases = {
                "nvme": "pci:v0000144Dd0000A808sv0000144Dsd0000A801bc01sc08i02",
                "kept-out": kept_out_alias,
                "bot": "usb:v174Cp55AAd0100dc00dsc00dp00ic08isc06ip50in01",
                "gpu": "pci:v000010DEd00002520sv0000103Csd000088D1bc03sc00i00",
                "keyboard": "usb:v046DpC31Cd6400dc00dsc00dp00ic03isc01ip01in00",
                "hid": "hid:b0003g0001v0000046Dp0000C31C",
            }
            sysfs = temp / "sysfs"
            for name, alias in aliases.items():
                (sysfs / "devices" / name).mkdir(parents=True)
                (sysfs / "devices" / name / "modalias").write_text(alias + "\n")
            (sysfs / "cmdline").write_text("quiet\n")
            harness = temp / "initramfs-coldplug"
            # Linked with the base library as every C test (tools/base-library.sh:
            # the runner's LOCACHY_BASE_LIB, else one built here).
            link = subprocess.run(["sh", "-c", 'src=$0; . "$src/tools/base-library.sh" && base_for_tests "$1" >&2 && '
                                   'printf "%s" "$BASE_TEST_LINK"', str(source), str(temp / "base-lib")],
                                  check=True, capture_output=True, text=True, timeout=1800).stdout.split()
            subprocess.run(["cc", "-O2", "-flto=auto", "-Wall", "-Wextra", "-Werror", "-D_GNU_SOURCE",
                            f"-I{source}/base/include", f"-I{source}/base", str(source / "tools/test-init-initramfs.c"),
                            *link, "-o", str(harness)],
                           check=True, timeout=600)

            def coldplug():
                out = subprocess.run([str(harness), str(image), str(sysfs)], capture_output=True, text=True, timeout=60)
                self.assertEqual(out.returncode, 0, out.stdout + out.stderr)
                return {line.split()[1] for line in out.stdout.splitlines() if line.startswith("loaded ")}

            def wants(alias):
                out = subprocess.run(["modprobe", "-S", release, "-R", alias], capture_output=True, text=True)
                return {m.replace("-", "_") for m in out.stdout.split()}

            loaded = coldplug()
            blacklisted = {kept_out} & wants(kept_out_alias) & packed  # the driver keep-out.conf names
            self.assertTrue(blacklisted, f"this kernel packs no {kept_out} module for {kept_out_alias}")
            self.assertTrue(wants(aliases["keyboard"]) & (packed | builtin), "no driver for a USB keyboard")
            self.assertTrue(loaded <= packed, loaded - packed)
            for name in ("nvme", "bot", "keyboard", "hid"):
                for module in (wants(aliases[name]) & packed) - blacklisted:
                    self.assertIn(module, loaded, f"{name}: its packed driver {module} was not loaded")
            self.assertFalse(wants(aliases["gpu"]) & loaded, "a GPU driver was loaded in the initramfs")
            self.assertFalse(blacklisted & loaded, "a driver modprobe.d blacklists was loaded")
            # Without the blacklist the same device gets that driver: the
            # blacklist is what kept it out.
            (image / "etc/modprobe.d/keep-out.conf").unlink()
            self.assertTrue(blacklisted <= coldplug())

            # Without LUKS2 no device-mapper or crypto module is packed; a
            # required driver this kernel cannot provide stops the build.
            plain = temp / "plain"
            run = pack(plain, "0")
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertNotIn("/kernel/drivers/md/", (plain / "initramfs.list").read_text())
            self.assertNotIn("/kernel/drivers/hid/", (plain / "initramfs.list").read_text())
            run = pack(temp / "missing", "0", required=["pci:v0000FFFFd0000FFFFsv0000FFFFsd0000FFFFbcFFscFFiFF"])
            self.assertNotEqual(run.returncode, 0)
            self.assertIn("the boot image is not made", run.stderr)

    def test_harness_boots_built_esp_without_host_network_or_disks(self):
        text = Path(__file__).with_name("test-root-boot.sh").read_text()
        self.assertNotIn(" -kernel ", text.split("timeout --signal=TERM", 1)[1])
        self.assertIn("::/EFI/BOOT/BOOTX64.EFI", text)
        self.assertIn("ukify build", text)
        self.assertIn("console=ttyS0", text)
        self.assertIn("-nic none", text)
        self.assertEqual(text.count("format=raw,snapshot=on"), 2)
        self.assertIn('test directory', text.lower())
        self.assertIn("exit 77", text)
        self.assertNotIn('kill -USR2 1', text)


if __name__ == "__main__":
    unittest.main()
