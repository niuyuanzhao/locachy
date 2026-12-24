#!/usr/bin/env python3
"""The installation medium's kernels and how it is found: installer/medium-boards on a small signed repository, with
the real tools; the initramfs hook installer/initcpio/hooks/locachy_medium on real images and disks (as root); the
medium's GRUB files, and its own GRUB (installer/grub-embed.cfg) in a virtual machine.
  python3 -B tools/test-medium-boards.py [SCRATCH_PARENT]
"""
import gzip
import io
import json
import os
from pathlib import Path
import re
import select
import shutil
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest
from unittest import mock

sys.dont_write_bytecode = True
SOURCE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SOURCE / "link"))
import locachy_board as board  # noqa: E402
import locachy_sys as lsys  # noqa: E402

repository = lsys.load_helper("test-board-kernel.py", __file__)
boot = repository.boot
try:
    import libfdt  # noqa: F401
    medium = lsys.load_helper("medium-boards", SOURCE / "installer/medium-boards")
except ImportError:
    medium = None
SCRATCH = repository.SCRATCH
# The repository's fixtures without its tests.
Repository = type("Repository", (repository.Board,), {name: None for name in dir(repository.Board) if name.startswith("test_")})


@unittest.skipUnless(medium, "needs libfdt (dtc)")
class Kernels(Repository):
    def setUp(self):
        super().setUp()
        self.root, self.record = self.d / "live", self.d / "record.json"
        self.root.mkdir()

    def kernel(self, name, trees, **more):
        """A kernel package whose DeviceTrees are {file name: compatible}."""
        files = repository.kernel_files(f"7.3.7-{name}", (), **more)
        files.pop(f"usr/lib/modules/7.3.7-{name}/kernel/drivers/a.ko.zst")  # no real module, for depmod
        files.update((f"boot/dtbs/chips/{file}.dtb", boot.device_tree(compatible)) for file, compatible in trees.items())
        return self.apk(f"linux-{name}", "7.3.7-r0", files)

    def device(self, name, patterns, kernel, *says, depend=()):
        text = "".join(f'deviceinfo_{line}\n' for line in (f'dtb="{patterns}"', *says))
        self.apk(f"device-acme-{name}", "1-r0", {f"usr/share/deviceinfo/device-acme-{name}": text.encode()}, depend=[kernel, *depend])

    def make(self):
        self.publish()
        self.accept()
        with mock.patch("sys.stdout", io.StringIO()) as said:
            self.assertEqual(medium.main(["kernels", str(self.root), str(self.record)]), 0)
        return said.getvalue()

    def names(self, pattern):
        return {str(path.relative_to(self.root)) for path in self.root.glob(pattern)}

    def test_the_medium_has_the_kernels_of_boards_that_start_from_a_stick_and_no_other(self):
        slate = "acme,slate-rev2\0acme,slate\0chips,c100"
        self.kernel("slate", {"c100-slate": slate, "c100-slate-pen": slate, "c100-both": "acme,both\0chips,c100", "c100-else": "acme,else"})
        self.kernel("book", {"c200-book": "acme,book\0chips,c200", "c100-both": "acme,both\0chips,c100"})
        for name in ("phone", "tv", "router"):
            self.kernel(name, {"c300-" + name: "acme," + name})
        self.device("slate", "chips/c100-slate* chips/c100-both", "linux-slate", 'generate_depthcharge_image="true"')
        self.device("book", "chips/c200-* chips/c100-both", "linux-book", depend=["soc-c200"])
        self.apk("soc-c200", "1-r0", {"usr/share/a": b"a"}, depend=["systemd-boot"])
        self.apk("systemd-boot", "1-r0", {"usr/share/b": b"b"})
        self.device("phone", "chips/c300-phone", "linux-phone", 'flash_method="fastboot"', depend=["systemd-boot"])
        self.device("tv", "chips/c300-tv", "linux-tv", 'generate_bootimg="true"', depend=["systemd-boot"])
        self.device("router", "chips/c300-router", "linux-router")
        said = self.make()
        # The board that two kernels have, the variant and the board of no device package are left to the generic one.
        self.assertEqual(self.names("boot/*") | self.names("boot/dtb-*/*"), {
            "boot/vmlinuz-slate", "boot/vmlinuz-book", "boot/dtb-slate", "boot/dtb-book",
            "boot/dtb-slate/acme,slate-rev2.dtb.gz", "boot/dtb-book/acme,book.dtb.gz"})
        self.assertIn("several kernels, so the generic one: acme,both\n", said)
        self.assertEqual(gzip.decompress((self.root / "boot/dtb-slate/acme,slate-rev2.dtb.gz").read_bytes()), boot.device_tree(slate))
        self.assertEqual((self.root / "boot/vmlinuz-slate").read_bytes(), boot.efi_program())
        # The modules are the live system's; no package has them, and none of its kernel names is on them.
        self.assertEqual(self.names("usr/lib/modules/*"), {"usr/lib/modules/7.3.7-slate", "usr/lib/modules/7.3.7-book"})
        modules = self.root / "usr/lib/modules/7.3.7-slate"
        self.assertEqual((modules / "pkgbase").read_text(), "slate\n")
        self.assertIsNone(lsys.KERNEL_NAME_RE.fullmatch("slate"))
        self.assertTrue((modules / "modules.dep.bin").is_file())
        self.assertFalse((modules / "vmlinuz").exists())
        self.assertTrue((modules / "dtbs/chips/c100-else.dtb").is_file())
        self.assertEqual(json.loads(self.record.read_text())["kernels"]["slate"], {
            "package": "linux-slate", "version": "7.3.7-r0", "release": "7.3.7-slate", "boards": ["acme,slate-rev2"]})
        self.assertFalse([name for name in self.requests if name.startswith(("linux-phone", "linux-tv", "linux-router"))])

    def test_without_the_accepted_key_or_a_usable_kernel_there_is_no_medium(self):
        self.kernel("slate", {"c100-slate": "acme,slate-rev2\0chips,c100"}, image=gzip.compress(b"not an EFI program"))
        self.device("slate", "chips/c100-slate", "linux-slate", 'generate_depthcharge_image="true"')
        self.publish()
        with mock.patch("sys.stdout", io.StringIO()) as said:
            self.assertEqual(medium.main(["kernels", str(self.root), str(self.record)]), 3)
        self.assertIn(f"Source key to trust: linux-board {board.offered_key().fingerprint.upper()}\n", said.getvalue())
        with self.assertRaisesRegex(board.BoardError, "not an EFI program"):
            self.make()
        self.assertFalse(self.record.exists())
        self.assertEqual(self.names("**/*"), set())

    def test_the_generic_kernel_has_every_board_whose_name_says_which_devicetree_is_right(self):
        live, files = self.root / "usr/lib/modules", self.d / "boot"
        for release, name in (("7.4.0-1", ""), ("7.3.7-slate", "slate")):
            (live / release).mkdir(parents=True)
            (live / release / "modules.order").touch()
            if name:
                (live / release / "pkgbase").write_text(name)
        (files / "dtbs/chips").mkdir(parents=True)
        plain, other = boot.device_tree("acme,pad\0chips,c1"), boot.device_tree("acme,pad\0chips,c1\0acme,camera")
        for name, tree in (("pad", plain), ("pad-camera", other),  # one board, and it with an option
                           ("tv-a", boot.device_tree("acme,tv")), ("tv-b", boot.device_tree("acme,tv")),  # neither is plain
                           ("box", boot.device_tree("acme,box")),  # different models
                           ("box-pro", boot.device_tree("acme,box").replace(b"Acme\0", b"Pro!\0"))):
            (files / f"dtbs/chips/{name}.dtb").write_bytes(tree)
        (files / "Image").write_bytes(b"kernel")
        (files / "vmlinuz-slate").touch()
        (files / "initramfs-linux.img").touch()
        with mock.patch("sys.stdout", io.StringIO()) as said, self.assertRaisesRegex(RuntimeError, "made no initramfs-slate.img"):
            medium.generic(files, self.root)
        self.assertIn("medium-boards: 7.4.0-1: 1 boards; the firmware's own DeviceTree for 2 whose name several different ones have: acme,box acme,tv\n", said.getvalue())
        self.assertEqual({path.name for path in (files / "dtb-linux").iterdir()}, {"acme,pad.dtb.gz"})
        self.assertEqual(gzip.decompress((files / "dtb-linux/acme,pad.dtb.gz").read_bytes()), plain)
        self.assertEqual((files / "vmlinuz-linux").read_bytes(), b"kernel")
        self.assertEqual(len(list((live / "7.4.0-1/dtbs/chips").iterdir())), 6)  # where locachy_board looks
        self.assertFalse((live / "7.4.0-1/pkgbase").exists())  # the package's: running_kernel() asks pacman
        self.assertFalse((files / "dtbs").exists())


def make_image(directory, name, marker):
    """An image as mkarchiso makes it: files, and an EFI partition after them."""
    tree, efi, out = directory / name, directory / f"{name}.efi", directory / f"{name}.iso"
    (tree / "boot").mkdir(parents=True)
    (tree / marker.lstrip("/")).touch()
    (tree / "data").write_bytes(os.urandom(3 << 20))
    repository.run("mkfs.fat", "-C", efi, "1440")
    repository.run("mmd", "-i", efi, "::/EFI", "::/EFI/BOOT")
    repository.run("mcopy", "-i", efi, tree / marker.lstrip("/"), "::/EFI/BOOT/BOOTAA64.EFI")
    repository.run("xorriso", "-no_rc", "-as", "mkisofs", "-quiet", "-R", "-partition_offset", "16", "-append_partition", "2",
                   "C12A7328-F81F-11D2-BA4B-00A0C93EC93B", efi, "-appended_part_as_gpt", "-o", out, tree)
    return out


class Menu(unittest.TestCase):
    @unittest.skipUnless(shutil.which("grub-script-check"), "needs grub-script-check")
    def test_grub_reads_its_files(self):
        for name in ("grub/grub.cfg", "grub/loopback.cfg", "grub-embed.cfg"):
            text = (SOURCE / "installer" / name).read_text()
            result = subprocess.run(["grub-script-check"], input=text, capture_output=True, text=True)
            self.assertEqual((result.returncode, result.stderr), (0, ""), name)


MACHINE = {  # GRUB's name, its file on a disk, QEMU's machine, firmware and its variables
    "x86_64": ("x86_64-efi", "BOOTX64.EFI", "q35", "/usr/share/edk2/x64/OVMF_CODE.4m.fd", "/usr/share/edk2/x64/OVMF_VARS.4m.fd"),
    "aarch64": ("arm64-efi", "BOOTAA64.EFI", "virt,gic-version=host", "/usr/share/edk2/aarch64/QEMU_EFI.fd", "/usr/share/edk2/aarch64/QEMU_VARS.fd"),
}.get(os.uname().machine)
QEMU = f"qemu-system-{os.uname().machine}"
MISSING = ["a machine it knows"] if not MACHINE else [
    *(tool for tool in (QEMU, "grub-mkstandalone", "xorriso", "mkfs.fat", "mmd", "mcopy", "mkfs.ext4") if not shutil.which(tool)),
    *(path for path in (f"/usr/lib/grub/{MACHINE[0]}", *MACHINE[3:]) if not Path(path).exists()),
    *([] if os.access("/dev/kvm", os.R_OK | os.W_OK) else ["/dev/kvm"])]


@unittest.skipIf(MISSING, f"needs {', '.join(MISSING)}")
class Loader(unittest.TestCase):
    """The medium's own GRUB, with mkarchiso's modules, beside an installed Linux system's disk."""
    ID = "/boot/0a1b2c3d-0000-4000-8000-000000000001.uuid"
    LIMIT = 30  # seconds for the search
    ENTRIES = 6000  # in /usr/bin and /usr/lib each: the search in all folders of all disks then takes far longer

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="medium-loader-", dir=SCRATCH)
        self.addCleanup(tmp.cleanup)
        self.d = Path(tmp.name)
        embed = self.d / "embed.cfg"
        embed.write_text((SOURCE / "installer/grub-embed.cfg").read_text().replace("%ARCHISO_SEARCH_FILENAME%", self.ID))
        patched = "".join(line[1:] + "\n" for line in (SOURCE / "installer/archiso-readonly-seed.patch").read_text().splitlines()
                          if line[:1] in (" ", "+"))
        modules = re.search(r"grubmodules=\((all_video.*?)\)", patched, re.S)[1].replace("\\", " ").split()
        self.grub = self.d / "grub.efi"
        repository.run("grub-mkstandalone", "-O", MACHINE[0], "--locales=", "--themes=", "-o", self.grub, "--modules=" + " ".join(
            name for name in modules if Path(f"/usr/lib/grub/{MACHINE[0]}/{name}.mod").exists()), f"boot/grub/grub.cfg={embed}")
        # /bin and /lib lead to folders with thousands of entries, each of which a search in all folders opens.
        root = self.d / "root"
        for name in ("bin", "lib"):
            (root / "usr" / name).mkdir(parents=True)
            for link in ({"bin": ("bin", "sbin"), "lib": ("lib", "lib64")}[name]):
                (root / link).symlink_to(f"usr/{name}")
            for number in range(self.ENTRIES):
                (root / "usr" / name / f"{name}{number}").touch()
        self.system = self.d / "system.img"
        repository.run("mkfs.ext4", "-q", "-N", str(3 * self.ENTRIES), "-d", root, self.system, "256M")

    def start(self, *files):
        """A stick with GRUB as its boot program and files [(source, folders and name)]: what GRUB says to the end of its search."""
        stick = self.d / "stick.img"
        repository.run("mkfs.fat", "-F", "32", "-C", stick, "131072")
        repository.run("mmd", "-i", stick, "::/EFI", "::/EFI/BOOT")
        repository.run("mcopy", "-i", stick, self.grub, f"::/EFI/BOOT/{MACHINE[1]}")
        for source, target in files:
            folders = [str(folder) for folder in Path(target).parents][-2::-1]
            if folders:
                repository.run("mmd", "-i", stick, *(f"::/{folder}" for folder in folders))
            repository.run("mcopy", "-i", stick, source, f"::/{target}")
        variables = shutil.copy(MACHINE[4], self.d / "variables.fd")
        disks = [("if=pflash,readonly=on", MACHINE[3]), ("if=pflash", variables), ("if=none,id=system", self.system), ("if=none,id=stick", stick)]
        command = [QEMU, "-machine", MACHINE[2], "-accel", "kvm", "-cpu", "host", "-m", "1G", "-nodefaults", "-display", "none", "-serial", "stdio",
                   *(word for options, path in disks for word in ("-drive", f"{options},format=raw,file={path}")),
                   # The firmware shows only disks that are in its boot order.
                   "-device", "virtio-blk-pci,drive=stick,bootindex=1", "-device", "virtio-blk-pci,drive=system,bootindex=2"]
        said, deadline = "", time.monotonic() + 60
        with subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as machine:
            try:
                while (left := deadline - time.monotonic()) > 0 and not re.search(r"Found .*\.iso|this firmware shows:\s+\(.*\(hd\d.*\n", said, re.I):
                    if select.select([machine.stdout], [], [], left)[0]:
                        if not (data := os.read(machine.stdout.fileno(), 65536)):
                            break
                        searching = "Looking for" in said
                        said += re.sub(r"\x1b\[[0-9;?]*[A-Za-z]|\r", "", data.decode(errors="replace"))
                        if "Looking for" in said and not searching:
                            deadline = time.monotonic() + self.LIMIT
            finally:
                machine.kill()
        self.assertIn("Looking for this medium's image file ...", said)
        return said

    def test_the_image_two_folders_down_is_found_beside_an_installed_system(self):
        said = self.start((make_image(self.d, "other", "/boot/another.uuid"), "a.iso"), (make_image(self.d, "right", self.ID), "a folder/in (it)/My (2).iso"))
        self.assertRegex(said, r"Found \(hd\d\)/a folder/in \(it\)/My \(2\)\.iso", f"not within {self.LIMIT} s")

    def test_an_image_that_is_not_there_is_said_beside_an_installed_system(self):
        said = self.start((make_image(self.d, "other", "/boot/another.uuid"), "a folder/a.iso"))
        self.assertIn("This medium was not found:", said, f"not within {self.LIMIT} s")
        self.assertRegex(said.partition("this firmware shows:")[2], r"\(hd0\).*\(hd1\)")  # the system's disk was there to be searched
        self.assertNotIn("Found (", said)


TOOLS = [tool for tool in ("xorriso", "mkfs.fat", "mmd", "mcopy", "mkfs.exfat", "mkfs.ext4", "losetup", "blkid", "unshare") if not shutil.which(tool)]


@unittest.skipIf(os.geteuid() or TOOLS, "needs root" + "".join(", " + tool for tool in TOOLS))
class Search(unittest.TestCase):
    """The hook's own code in a mount namespace of its own. archiso's part is what it calls: what it is given is printed."""
    ID = "/boot/0a1b2c3d-0000-4000-8000-000000000001.uuid"

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="medium-search-", dir=SCRATCH)
        self.addCleanup(tmp.cleanup)
        self.d, self.disks = Path(tmp.name), []
        self.image = make_image(self.d, "right", self.ID)

    def disk(self, name, kind, files, partitioned=False):
        """A disk of the kind with files {path: the file it is a copy of, or bytes}, as an unplugged or crashed one is.
        partitioned: the file system is on its first partition, as on a stick for several images."""
        image, at = self.d / name, self.d / "at"
        with open(image, "wb") as disk:
            disk.truncate(64 << 20)
        if partitioned:
            repository.run("sfdisk", "-q", image, input=b"label: gpt\nstart=2048, size=100000, type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7\n")
            loop = repository.run("losetup", "--find", "--show", "--partscan", image).decode().strip()
            repository.run(f"mkfs.{kind}", loop + "p1")
            repository.run("losetup", "-d", loop)
            repository.run("udevadm", "settle")
        else:
            repository.run(f"mkfs.{kind}", image)
        at.mkdir(exist_ok=True)
        repository.run("mount", "-t", "vfat" if kind == "fat" else kind, "-o", f"loop,offset={2048 * 512 * partitioned}", image, at)
        try:
            for path, content in files.items():
                (at / path).parent.mkdir(parents=True, exist_ok=True)
                (at / path).write_bytes(content if isinstance(content, bytes) else content.read_bytes())
            repository.run("sync", "-f", at)
            (at / "removed").touch()
            repository.run("sync", "-f", at)
            shutil.copyfile(image, copy := self.d / f"{name}.disk")
        finally:
            repository.run("umount", at)
        self.disks.append(copy)
        return copy

    def search(self, *disks, wait=1):
        """What the hook says and gives archiso for these disks, in this order. self.ids: each disk's IDs as lsblk has
        them for the installer; self.kept: those the hook leaves for it."""
        loops = [repository.run("losetup", "--find", "--show", "--partscan", disk).decode().strip() for disk in disks]
        try:
            script = textwrap.dedent(f"""
                mount -t tmpfs tmpfs /run
                getarg() {{ echo "${{2:-}}"; }}
                msg() {{ echo "$*"; }}
                launch_interactive_shell() {{ echo "shell"; exit; }}
                archiso_mount_handler() {{ echo "given $archisodevice"; cat "/sys/block/${{archisodevice#/dev/}}/loop/backing_file" 2>/dev/null; }}
                lsblk() {{ case $1 in -lnpo) for disk in {' '.join(loops)}; do echo $disk; ls $disk""p1 2>/dev/null; done ;; -dnrpo) command lsblk "$@" ;; esac; }}
                archisosearchfilename={self.ID}
                . {SOURCE / 'installer/initcpio/hooks/locachy_medium'}
                run_hook; echo "handler $mount_handler"
                getarg() {{ echo {wait}; }}
                "$mount_handler" /new_root
                echo "kept $(cat /run/archiso/medium-disk | tr '\\n' ' ')"
                case " {' '.join(loops)} " in *" $archisodevice "*) ;; *) umount /run/archiso/img_dev; losetup -d "$archisodevice" ;; esac 2>/dev/null; :
            """)
            done = subprocess.run(["unshare", "--mount", "bash", "-c", script], capture_output=True, text=True, timeout=120)
            self.kept = done.stdout.partition("\nkept ")[2].split()
            subprocess.run(["udevadm", "settle"], check=False, capture_output=True)
            self.ids = [repository.run("lsblk", "-dnro", "PTUUID,UUID", loop).decode().split() for loop in loops]
            return done.stdout + done.stderr, loops
        finally:
            for loop in loops:
                subprocess.run(["losetup", "-d", loop], check=False, capture_output=True)
            subprocess.run(["udevadm", "settle"], check=False, capture_output=True)  # it may still look into them

    def test_the_image_started_is_found_among_others_whatever_its_name(self):
        whole = self.image.read_bytes()
        stick = self.disk("stick", "exfat", {
            "._0.iso": b"\0\5\x16\7" + bytes(4092), "0-short.iso": whole[:1 << 20], "1-no-end.iso": whole[:3 << 20] + bytes(len(whole) - (3 << 20)),
            "2-other.iso": make_image(self.d, "other", "/boot/another.uuid"), "3-empty.iso": b"", "a folder/My (2).ISO": self.image})
        said, _ = self.search(stick)
        self.assertIn("handler locachy_medium_mount_handler\n", said)
        self.assertRegex(said, r"Found the medium: /dev/loop\d+ \(a folder/My \(2\)\.ISO\)\n")
        self.assertIn("a folder/My (2).ISO\n", said.split("given /dev/", 1)[1])

    def test_a_disk_made_from_the_image_and_a_copy_of_its_files(self):
        copied = self.disk("copied", "fat", {self.ID.lstrip("/"): b""})
        said, (loop,) = self.search(self.image)
        self.assertIn(f"Found the medium: {loop}\n", said)
        said, (_, loop) = self.search(make_image(self.d, "other", "/boot/another.uuid"), copied)
        self.assertIn(f"Found the medium: {loop}\n", said)

    def test_the_installer_is_told_which_disk_the_medium_is_on(self):
        """By IDs that lsblk shows for the whole disk (live_disks), and that no other disk has."""
        other = self.disk("other", "exfat", {}, partitioned=True)
        for stick, shown in ((self.disk("several", "exfat", {"a (1).iso": self.image}, partitioned=True), "/dev/loop"),  # its partition table's
                             (self.disk("one", "exfat", {"a (1).iso": self.image}), "/dev/loop"),  # a file system on the whole disk
                             (self.image, "")):  # the image written to it
            said, loops = self.search(other, stick)
            self.assertIn(f"Found the medium: {shown or loops[1]}", said)
            self.assertTrue(self.ids[1], said)
            self.assertEqual(set(self.kept) & set(self.ids[1]), set(self.kept), said)
            self.assertTrue(self.kept, said)
            self.assertFalse(set(self.kept) & set(self.ids[0]))

    def test_a_systems_own_disk_is_not_touched_and_a_medium_that_is_not_there_is_said(self):
        system = self.disk("system", "ext4", {"image.iso": self.image})
        self.assertIn(b"needs_recovery", repository.run("dumpe2fs", "-h", system))  # its journal has work left
        before = system.read_bytes()
        said, _ = self.search(system, self.disk("empty", "exfat", {}))
        self.assertIn("ERROR: this medium was not found", said)
        self.assertIn("shell\n", said)
        self.assertEqual(system.read_bytes(), before)

    @unittest.skipUnless(shutil.which("dtc") and shutil.which("strings"), "needs dtc and strings")
    def test_an_initramfs_gets_the_drivers_that_its_boards_devicetrees_name(self):
        # Long property names before "compatible": the last byte of its place in the names is then a letter.
        for length in (1, 64, 100):
            boards, modules = self.d / f"boot{length}/dtb-slate", self.d / f"modules{length}/7.3.7"
            boards.mkdir(parents=True)
            modules.mkdir(parents=True)
            tree = f'/dts-v1/; / {{ {"p" * length}; compatible = "acme,slate"; usb {{ compatible = "acme,usb-phy", "acme,phy"; }}; tv {{ compatible = "acme,tuner"; }}; }};'
            (boards / "acme,slate.dtb.gz").write_bytes(gzip.compress(repository.run("dtc", "-I", "dts", "-O", "dtb", input=tree.encode())))
            (modules / "pkgbase").write_text("slate\n")
            (modules / "modules.alias").write_text("".join(f"alias {alias} {module}\n" for alias, module in (
                ("of:N*T*Cacme,usb-phy", "phy_acme"), ("of:N*T*Cacme,usb-phyC*", "phy_acme"), ("of:N*T*Cacme,phy", "phy_wants_firmware"),
                ("of:N*T*Cacme,tuner", "tuner"), ("of:N*T*Cacme,other", "other"), ("pci:v00001234d*", "pci_card"))))
            script = textwrap.dedent(f"""
                mount --bind {boards.parent} /boot; mount --bind {modules.parent} /usr/lib/modules
                modinfo() {{ case $3 in tuner) echo "filename: /k/drivers/media/$3.ko" ;; *) echo "filename: /k/drivers/phy/$3.ko" ;; esac
                    [ $3 != phy_wants_firmware ] || echo "firmware: a.bin"; }}
                KERNELVERSION=7.3.7; . {SOURCE / 'installer/initcpio/install/locachy_medium'}; _medium_board_modules
            """)
            self.assertEqual(repository.run("unshare", "--mount", "bash", "-c", script).decode(), "phy_acme\n", length)


if __name__ == "__main__":
    unittest.main()
