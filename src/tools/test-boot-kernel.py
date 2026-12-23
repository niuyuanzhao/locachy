#!/usr/bin/env python3
"""Boot selection and publication using private paths and executable doubles."""
import gzip
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

sys.dont_write_bytecode = True
SOURCE = Path(__file__).resolve().parents[1]
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None
sys.path.insert(0, str(SOURCE / "link"))
import locachy_sys as lsys  # noqa: E402

LIMIT = 120  # seconds, for one run or one barrier: it only ends a run that hangs (a slow machine needs over 15)


def machine_facts(directory, arch):
    """locachy_sys.py in directory, as a machine of arch (its uname) runs it."""
    text = (SOURCE / "link/locachy_sys.py").read_text()
    assert text.count("\nimport os\n") == 1
    (directory / "locachy_sys.py").write_text(text.replace(
        "\nimport os\n", f'\nimport os\nos.uname = lambda: os.uname_result(("Linux", "fixture", "1", "1", "{arch}"))\n'))


def device_tree(*compatibles):
    """A DeviceTree (.dtb) whose root has the first compatible, and a node for each other one."""
    def cells(*numbers):
        return b"".join(number.to_bytes(4, "big") for number in numbers)

    def padded(data):
        return data + b"\0" * (-len(data) % 4)

    def compatible(text):
        return cells(3, len(text) + 1, len(names) - len(b"compatible\0")) + padded(text.encode() + b"\0")

    names = b"model\0compatible\0"
    nodes = b"".join(cells(1) + padded(b"node\0") + compatible(text) + cells(2) for text in compatibles[1:])
    body = cells(1, 0, 3, 5, 0) + padded(b"Acme\0") + compatible(compatibles[0]) + nodes + cells(2, 9)
    return cells(0xd00dfeed, 40 + len(body) + len(names), 40, 40 + len(body), 40, 17, 16, 0,
                 len(names), len(body)) + body + names


class BootKernel(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="boot-kernel-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.lib = self.root / "lib"
        self.lib.mkdir()
        (self.lib / "init").write_text("fixture")
        (self.lib / "init").chmod(0o755)
        shutil.copyfile(SOURCE / "link/locachy_config.py", self.lib / "locachy_config.py")
        machine_facts(self.lib, "x86_64")
        self.rc = self.root / "rc.conf"
        self.rc.write_text("")
        self.bin = self.root / "bin"
        self.bin.mkdir()
        self.calls = self.root / "calls"
        self.image = self.root / "7.3-lts/vmlinuz"
        self.image.parent.mkdir()
        self.image.write_text("kernel")
        pacman = self.bin / "pacman"
        pacman.write_text('#!/bin/sh\nprintf "%s\\n" "$*" >>"$TEST_CALLS"\n'
                          'case "${TEST_MODE:-one}" in missing) exit 1;; '
                          'two) printf "%s\\n%s\\n" "$TEST_IMAGE" "$TEST_IMAGE";; '
                          '*) printf "%s\\n" "$TEST_IMAGE";; esac\n')
        pacman.chmod(0o755)
        script = (SOURCE / "link/locachy-boot").read_text()
        # Execute the actual selection code only; building and ESP writes are
        # deliberately outside this test process.
        stop = script.index('\nmicrocode=')
        script = '#!/bin/sh\nset -eu\n' + script[script.index('lib=/usr/local/lib/locachy'):stop] + \
            '\nprintf "selected=%s version=%s\\n" "$kernel_package" "$version"\n'
        script = script.replace("lib=/usr/local/lib/locachy", "lib=" + str(self.lib))
        script = script.replace("rc=/etc/locachy/rc.conf", "rc=" + str(self.rc))
        self.script = self.root / "boot"
        shutil.copyfile(SOURCE / "link/locachy_rc.sh", self.root / "locachy_rc.sh")
        self.script.write_text(script)
        self.env = dict(os.environ, PATH=str(self.bin) + os.pathsep + os.environ["PATH"],
                        TEST_CALLS=str(self.calls), TEST_IMAGE=str(self.image), TEST_ROOT=str(self.root))

    def run_boot(self, selection=None, mode="one", *, rc_text=None):
        if rc_text is None:
            rc_text = 'boot_kernel="' + selection + '"\n' if selection is not None else ""
        self.rc.write_text(rc_text)
        return subprocess.run(["sh", str(self.script)], env=dict(self.env, TEST_MODE=mode),
                              capture_output=True, text=True, timeout=LIMIT)

    def test_default_is_the_architectures_kernel(self):
        for arch, info in lsys.ARCH_TABLE.items():
            with self.subTest(arch=arch):
                machine_facts(self.lib, arch)
                r = self.run_boot()
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertIn(f"selected={info['default_kernel']} ", r.stdout)

    def test_selection_controls_the_boot_package(self):
        r = self.run_boot("linux-lts")
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("selected=linux-lts version=7.3-lts", r.stdout)
        self.assertEqual(self.calls.read_text().strip(), "-Qlq linux-lts")

    def test_empty_override_disables_the_profile_selection(self):
        machines = self.root / "machines"
        machines.mkdir()
        (machines / "profile.conf").write_text("boot_kernel=linux-lts\n")
        self.env["LOCACHY_MACHINES_DIR"] = str(machines)
        inherited = self.run_boot(rc_text="machine=profile\n")
        self.assertEqual(inherited.returncode, 0, inherited.stderr)
        self.assertIn("selected=linux-lts", inherited.stdout)
        explicit = self.run_boot(rc_text='machine="profile"\nboot_kernel=\n')
        self.assertEqual(explicit.returncode, 0, explicit.stderr)
        self.assertIn("selected=linux-cachyos-bore", explicit.stdout)

    def test_bad_names_never_reach_pacman(self):
        for value in ("--help", "linux;bad", "linux-headers", "/vmlinuz", "linux foo"):
            with self.subTest(value=value):
                r = self.run_boot(value)
                self.assertNotEqual(r.returncode, 0)
                self.assertFalse(self.calls.exists())

    def test_absent_or_ambiguous_images_fail_without_building(self):
        for mode in ("missing", "two"):
            with self.subTest(mode=mode):
                r = self.run_boot("linux-lts", mode)
                self.assertNotEqual(r.returncode, 0)
                self.assertIn("linux-lts must provide one installed kernel image and its modules", r.stderr)


@unittest.skipUnless(shutil.which("flock"), "requires util-linux flock")
class BootTransaction(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="boot-transaction-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.fs = self.root / "root"
        self.bin = self.root / "bin"
        self.bin.mkdir()
        for name in ("usr/local/lib/locachy/boot", "usr/local/bin", "usr/lib/modules/fixture",
                     "etc/locachy", "efi/EFI/locachy", "boot"):
            (self.fs / name).mkdir(parents=True, exist_ok=True)
        init = self.fs / "usr/local/lib/locachy/init"
        init.write_text("init")
        init.chmod(0o755)
        self.boot = init.parent / "boot"
        (self.fs / "etc/locachy/rc.conf").write_text("")
        (self.fs / "usr/lib/modules/fixture/vmlinuz").write_text("kernel")
        self.current = self.fs / "efi/EFI/locachy/locachy.efi"
        self.previous = self.current.with_name("locachy-prev.efi")
        self.fallback = self.fs / "efi/EFI/BOOT/BOOTX64.EFI"
        self.fallback.parent.mkdir()
        for path in (self.boot / "initramfs.img", self.boot / "locachy.efi", self.current, self.previous, self.fallback):
            path.write_bytes(b"old " + path.name.encode())
        self.original = {p: p.read_bytes() for p in
                         (self.boot / "initramfs.img", self.boot / "locachy.efi", self.current, self.previous, self.fallback)}
        # This suite exercises boot transactions, not installed PID 1 routing.
        # The routing suite checks real socket/descriptor handling separately.
        (self.fs / "usr/local/lib/locachy/locachy_jobs.py").write_text(
            'import sys\nprint("offline transaction fixture", file=sys.stderr)\nsys.exit(100)\n')
        self.lib = init.parent
        shutil.copyfile(SOURCE / "link/locachy_config.py", self.lib / "locachy_config.py")
        machine_facts(self.lib, "x86_64")
        script = (SOURCE / "link/locachy-boot").read_text()
        # One pass, so the root inserted for one prefix is never rewritten for
        # another (a scratch directory under /var/ would be doubled).
        prefixes = re.compile("|".join(map(re.escape, ("/usr/", "/etc/", "/var/", "/efi", "/boot/", "/run/lock",
                                                              "/sys/firmware/devicetree/"))))
        script = prefixes.sub(lambda m: str(self.fs) + m.group(0), script)
        self.script = self.root / "boot.sh"
        self.script.write_text(script)
        # The shared shell library, whose boot target writer runs after publication
        # (its file and locachy-tpm under the private root too).
        (init.parent / "locachy_rc.sh").write_text(
            prefixes.sub(lambda m: str(self.fs) + m.group(0), (SOURCE / "link/locachy_rc.sh").read_text()))
        self.target = self.fs / "var/lib/locachy/boot-target"
        self.kernel_package("/usr/lib/modules/fixture/vmlinuz")
        self.helper = self.root / "double.py"
        self.helper.write_text('''import fnmatch, gzip, os
from pathlib import Path
import sys, time
root = Path(os.environ["TEST_ROOT"])
role = os.environ.get("TEST_ROLE", "A")
tool = sys.argv[1]
args = sys.argv[2:]
def wait(name):
    end = time.monotonic() + float(os.environ["TEST_LIMIT"])
    while not (root / name).exists():
        if time.monotonic() > end:
            raise RuntimeError("barrier timeout: " + name)
        time.sleep(0.01)
if tool == "pacman":
    for name in (root / "kernel-files").read_text().splitlines():
        print(str(root / "root") + name)
elif tool == "gen_init_cpio":
    (root / (role + ".producer")).touch()
    with (root / "producer-paths").open("a") as f:
        f.write(args[0] + "\\n")
    if os.environ.get("TEST_BLOCK"):
        wait(role + ".producer-resume")
    sys.stdout.buffer.write(role.encode() * 65536)
    if os.environ.get("TEST_FAILURE") == "producer":
        sys.exit(42)
elif tool == "zstd":
    if args and args[0] in ("-t", "-tq"):
        with (root / "checks").open("a") as f:
            f.write(args[-1] + "\\n")
        data = Path(args[-1]).read_bytes()
        if os.environ.get("TEST_FAILURE") == "trailing":
            sys.exit(2 if data.endswith(b"garbage") else 0)
        if not data.startswith(b"\\x28\\xb5\\x2f\\xfd"):
            sys.exit(1)
        gzip.decompress(data[4:])
    else:
        data = b"\\x28\\xb5\\x2f\\xfd" + gzip.compress(sys.stdin.buffer.read(), mtime=0)
        if os.environ.get("TEST_FAILURE") == "zstd":
            data = b"invalid zstd"
        elif os.environ.get("TEST_FAILURE") == "trailing":
            data += b"garbage"
        sys.stdout.buffer.write(data)
elif tool == "gzip":
    if args[0] == "-t":
        with (root / "checks").open("a") as f:
            f.write(args[1] + "\\n")
        data = Path(args[1]).read_bytes()
        if os.environ.get("TEST_FAILURE") == "trailing":
            sys.exit(2 if data.endswith(b"garbage") else 0)
        gzip.decompress(data)
    else:
        data = gzip.compress(sys.stdin.buffer.read(), mtime=0)
        if os.environ.get("TEST_FAILURE") == "gzip":
            data = b"invalid gzip"
        elif os.environ.get("TEST_FAILURE") == "trailing":
            data += b"garbage"
        sys.stdout.buffer.write(data)
elif tool == "ukify":
    (root / "ukify-called").touch()
    (root / "ukify-args").write_text("\\n".join(args) + "\\n")
    if os.environ.get("TEST_FAILURE") == "ukify":
        sys.exit(1)
    src = next((a.split("=", 1)[1] for a in args if a.startswith("--initrd=")), "")
    dst = Path(next(a.split("=", 1)[1] for a in args if a.startswith("--output=")))
    dst.write_bytes(Path(src).read_bytes() if src else b"no initrd")
elif tool == "findmnt":
    print(root / "root/efi")
elif tool == "modprobe":  # -S RELEASE -D NAME, or -aD ALIAS...
    base = root / "root/usr/lib/modules/fixture"
    needs = dict(line.split(":") for line in (base / "modules.dep").read_text().splitlines())
    files = {Path(path).stem.replace("-", "_"): path for path in needs}
    aliases = [line.split()[1:] for line in (base / "modules.alias").read_text().splitlines()]
    for want in args[3:]:
        for name in [want.replace("-", "_")] + [name for pattern, name in aliases if fnmatch.fnmatchcase(want, pattern)]:
            for path in (*needs[files[name]].split(), files[name]) if name in files else ():
                print(f"insmod {base}/{path}")
elif tool == "modinfo":  # -F firmware FILE: a fixture module is the names of its firmware
    sys.stdout.write(Path(args[2]).read_text())
elif tool == "depmod":  # -b STAGE RELEASE
    (root / "packed").write_text("".join(sorted(path.stem + "\\n" for path in Path(args[1]).rglob("*.ko"))))
elif tool == "sync":
    pass
elif tool == "efi":
    (root / (role + ".efi")).touch()
    if os.environ.get("TEST_BLOCK"):
        wait(role + ".efi-resume")
else:
    raise RuntimeError(tool)
''')
        for tool in ("pacman", "gen_init_cpio", "ukify", "findmnt", "sync", "efi"):
            self.write_double(tool)
        # sbverify is a plain shell double: it records its arguments and fails when TEST_FAILURE=sbverify.
        sbverify = self.bin / "sbverify"
        sbverify.write_text('#!/bin/sh\nprintf "%s\\n" "$*" >>"$TEST_ROOT/sbverify.log"\n'
                            '[ "${TEST_FAILURE:-}" != sbverify ]\n')
        sbverify.chmod(0o755)
        shutil.copyfile(self.bin / "gen_init_cpio", init.parent / "gen_init_cpio")
        (init.parent / "gen_init_cpio").chmod(0o755)
        shutil.copyfile(self.bin / "efi", self.fs / "usr/local/bin/locachy-efi")
        (self.fs / "usr/local/bin/locachy-efi").chmod(0o755)
        self.env = dict(os.environ, TEST_ROOT=str(self.root), TEST_LIMIT=str(LIMIT),
                        PATH=str(self.bin) + os.pathsep + os.environ["PATH"])

    def write_double(self, tool):
        path = self.bin / tool
        path.write_text('#!/bin/sh\nexec "' + sys.executable + '" -B "' + str(self.helper) + '" ' + tool + ' "$@"\n')
        path.chmod(0o755)

    def kernel_package(self, *files, absent=()):
        """The kernel package pacman lists: files, there but for those of absent."""
        for name in files:
            path = self.fs / name[1:]
            path.parent.mkdir(parents=True, exist_ok=True)
            path.unlink(missing_ok=True) if name in absent else path.write_text("kernel")
        (self.root / "kernel-files").write_text("".join(name + "\n" for name in files))

    def allow_kexec(self):
        """A locachy-tpm whose disks have no binding to PCR 11."""
        tool = self.fs / "usr/local/bin/locachy-tpm"
        tool.write_text('#!/bin/sh\n[ "$*" = "status --json" ] || exit 2\n'
                        'echo \'{"enrolled": {"/dev/root": [{"type": "systemd-tpm2", "pcrs": [0, 7], "signed_pcrs": []}]}}\'\n')
        tool.chmod(0o755)

    def ukify_args(self, option):
        """The values ukify was given for option (--NAME=)."""
        return [arg[len(option):] for arg in (self.root / "ukify-args").read_text().splitlines() if arg.startswith(option)]

    def run_boot(self, *args, **env):
        return subprocess.run(["bash", str(self.script), *args], env=dict(self.env, **env), text=True,
                              capture_output=True, timeout=LIMIT)

    def wait_for(self, name):
        end = time.monotonic() + LIMIT
        while not (self.root / name).exists():
            if time.monotonic() > end:
                self.fail("barrier timeout: " + name)
            time.sleep(0.01)

    def decompress_initramfs(self, data):
        if data.startswith(b"\x28\xb5\x2f\xfd"):
            return subprocess.run(["zstd", "-dc"], input=data, capture_output=True, check=True, timeout=LIMIT).stdout
        return gzip.decompress(data)

    def test_producer_failure_cannot_publish_a_valid_initramfs_of_partial_cpio(self):
        result = self.run_boot(TEST_FAILURE="producer")
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse((self.root / "ukify-called").exists())
        self.assertFalse((self.root / "checks").exists())
        for path, data in self.original.items():
            self.assertEqual(path.read_bytes(), data)
        self.assertEqual(list(self.boot.glob(".work.*")), [])

    def test_invalid_or_trailing_zstd_cannot_reach_ukify_or_publication(self):
        self.write_double("zstd")
        for failure in ("zstd", "trailing"):
            with self.subTest(failure=failure):
                result = self.run_boot(TEST_FAILURE=failure)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse((self.root / "ukify-called").exists())
                for path, data in self.original.items():
                    self.assertEqual(path.read_bytes(), data)
        self.assertEqual(list(self.boot.glob(".work.*")), [])

    def test_ukify_failure_leaves_all_published_images_unchanged(self):
        result = self.run_boot(TEST_FAILURE="ukify")
        self.assertNotEqual(result.returncode, 0)
        for path, data in self.original.items():
            self.assertEqual(path.read_bytes(), data)
        self.assertEqual(list(self.boot.glob(".work.*")), [])

    def test_concurrent_builds_wait_through_esp_registration_and_use_private_stages(self):
        output = []
        processes = []
        try:
            for role in ("A", "B"):
                out, err = self.root / (role + ".out"), self.root / (role + ".err")
                output.append((out, err))
                with out.open("w") as stdout, err.open("w") as stderr:
                    processes.append(subprocess.Popen(["bash", str(self.script)], stdout=stdout, stderr=stderr,
                                     env=dict(self.env, TEST_ROLE=role, TEST_BLOCK="1")))
                if role == "A":
                    self.wait_for("A.producer")
                    lock = self.fs / "run/lock/locachy-boot.lock"
                    inode = lock.stat().st_ino
            # A deterministic failed nonblocking lock proves A owns this inode.
            held = subprocess.run(["flock", "-n", str(lock), "true"], timeout=LIMIT)
            self.assertNotEqual(held.returncode, 0)
            self.assertFalse((self.root / "B.producer").exists())
            (self.root / "A.producer-resume").touch()
            self.wait_for("A.efi")
            self.assertFalse((self.root / "B.producer").exists())
            self.assertEqual(self.decompress_initramfs(self.current.read_bytes()), b"A" * 65536)
            (self.root / "A.efi-resume").touch()
            self.wait_for("B.producer")
            (self.root / "B.producer-resume").touch()
            self.wait_for("B.efi")
            self.assertEqual(self.decompress_initramfs(self.previous.read_bytes()), b"A" * 65536)
            (self.root / "B.efi-resume").touch()
            for process, (out, err) in zip(processes, output):
                self.assertEqual(process.wait(timeout=LIMIT), 0, out.read_text() + err.read_text())
            self.assertEqual(lock.stat().st_ino, inode)
            stages = [Path(p).parent for p in (self.root / "producer-paths").read_text().splitlines()]
            self.assertEqual(len(stages), 2)
            self.assertNotEqual(stages[0], stages[1])
            self.assertTrue(all(p.parent == self.boot for p in stages))
            for path in (self.boot / "initramfs.img", self.boot / "locachy.efi", self.current, self.fallback):
                self.assertEqual(self.decompress_initramfs(path.read_bytes()), b"B" * 65536)
            self.assertEqual(list(self.boot.glob(".work.*")), [])
        finally:
            for process in processes:
                if process.poll() is None:
                    process.kill()
                process.wait(timeout=LIMIT)

    def test_half_keypair_fails_without_building_an_unsigned_image(self):
        sb_dir = self.fs / "var/lib/sbctl/keys/db"
        pcr_dir = self.fs / "etc/systemd"
        cases = [
            ("sb key only", sb_dir / "db.key", sb_dir / "db.pem", "incomplete Secure Boot keypair"),
            ("sb cert only", sb_dir / "db.pem", sb_dir / "db.key", "incomplete Secure Boot keypair"),
            ("pcr key only", pcr_dir / "tpm2-pcr-private-key.pem", pcr_dir / "tpm2-pcr-public-key.pem",
             "incomplete PCR 11 keypair"),
            ("pcr pub only", pcr_dir / "tpm2-pcr-public-key.pem", pcr_dir / "tpm2-pcr-private-key.pem",
             "incomplete PCR 11 keypair"),
        ]
        for label, present, absent, expected_err in cases:
            with self.subTest(case=label):
                for p in (sb_dir / "db.key", sb_dir / "db.pem",
                          pcr_dir / "tpm2-pcr-private-key.pem", pcr_dir / "tpm2-pcr-public-key.pem",
                          self.root / "ukify-called", self.root / "sbverify.log"):
                    p.unlink(missing_ok=True)
                present.parent.mkdir(parents=True, exist_ok=True)
                present.write_text("half\n")
                self.assertFalse(absent.exists())
                result = self.run_boot()
                self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn(expected_err, result.stderr)
                self.assertNotIn("signed for Secure Boot", result.stdout)
                self.assertNotIn("PCR 11 policy signed", result.stdout)
                self.assertFalse((self.root / "ukify-called").exists())
                for path, data in self.original.items():
                    self.assertEqual(path.read_bytes(), data)
                self.assertEqual(list(self.boot.glob(".work.*")), [])

    def test_complete_sb_keypair_verifies_the_signature_before_publishing(self):
        sb_dir = self.fs / "var/lib/sbctl/keys/db"
        sb_dir.mkdir(parents=True, exist_ok=True)
        (sb_dir / "db.key").write_text("key\n")
        cert = sb_dir / "db.pem"
        cert.write_text("cert\n")
        # A bad signature stops publication and leaves the old boot images untouched.
        bad = self.run_boot(TEST_FAILURE="sbverify")
        self.assertNotEqual(bad.returncode, 0, bad.stdout + bad.stderr)
        self.assertIn("Secure Boot signature verification failed", bad.stderr)
        self.assertNotIn("signed for Secure Boot", bad.stdout)
        self.assertIn(f"--cert {cert}", (self.root / "sbverify.log").read_text())
        for path, data in self.original.items():
            self.assertEqual(path.read_bytes(), data)
        self.assertEqual(list(self.boot.glob(".work.*")), [])
        # The image is built with this key and certificate; a good signature publishes it as verified.
        args = (self.root / "ukify-args").read_text().splitlines()
        self.assertIn(f"--secureboot-private-key={sb_dir / 'db.key'}", args)
        self.assertIn(f"--secureboot-certificate={cert}", args)
        self.assertNotIn("--phases=enter-initrd", args)
        # The kernel inside is signed with the same key, for kexec_file_load under lockdown.
        self.assertIn("--sign-kernel", args)
        self.assertNotIn("--no-sign-kernel", args)
        (self.root / "sbverify.log").unlink()
        good = self.run_boot()
        self.assertEqual(good.returncode, 0, good.stdout + good.stderr)
        self.assertIn("locachy-boot: the image is signed for Secure Boot (verified)\n", good.stdout)
        self.assertIn(f"--cert {cert}", (self.root / "sbverify.log").read_text())
        self.assertNotEqual((self.boot / "locachy.efi").read_bytes(), self.original[self.boot / "locachy.efi"])
        # Without sbverify, sbctl verify fallback receives ESP_PATH set to the staging directory.
        (self.bin / "sbverify").unlink()
        sbctl = self.bin / "sbctl"
        sbctl.write_text('#!/bin/sh\nprintf "%s|%s\\n" "${ESP_PATH:-}" "$*" >>"$TEST_ROOT/sbctl.log"\n'
                         'echo "signed"\n')
        sbctl.chmod(0o755)
        fb = self.run_boot()
        self.assertEqual(fb.returncode, 0, fb.stdout + fb.stderr)
        esp_path, argv = (self.root / "sbctl.log").read_text().strip().split("|", 1)
        self.assertTrue(esp_path and argv.startswith("verify " + esp_path + "/locachy.efi"))

    def test_without_keys_the_image_is_reported_unsigned_and_nothing_is_verified(self):
        result = self.run_boot()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("locachy-boot: the image is unsigned\n", result.stdout)
        self.assertNotIn("signed for Secure Boot", result.stdout)
        self.assertFalse((self.root / "sbverify.log").exists())
        self.assertNotIn("--secureboot-private-key", (self.root / "ukify-args").read_text())
        # Nothing to sign the kernel with (ukify refuses --sign-kernel without a key).
        self.assertNotIn("-sign-kernel", (self.root / "ukify-args").read_text())
        self.assertNotEqual((self.boot / "locachy.efi").read_bytes(), self.original[self.boot / "locachy.efi"])

    def test_boot_target_names_the_published_image_and_its_kernel(self):
        # No locachy-tpm in this root: the bindings cannot be read, so kexec is
        # ruled out, with the reason.
        result = self.run_boot()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        # The command line is exactly the one ukify put in the image (kexec -s needs it given).
        cmdline = next(a for a in (self.root / "ukify-args").read_text().splitlines()
                       if a.startswith("--cmdline="))[len("--cmdline="):]
        self.assertIn("net.ifnames=0", cmdline)
        lines = self.target.read_text().splitlines()
        self.assertEqual(lines[:4], ["release=fixture", f"uki={self.current}", f"cmdline={cmdline}", "kexec=0"])
        self.assertTrue(lines[4].startswith("kexec_reason=the disks' TPM unlock could not be read"), lines)
        self.assertEqual(len(lines), 5, lines)
        self.assertEqual(self.target.stat().st_mode & 0o777, 0o644)
        # A root whose disks have no binding to PCR 11 may swap kernels by kexec.
        self.allow_kexec()
        (self.fs / "etc/locachy/rc.conf").write_text('boot_cmdline="i915.enable_psr=0"\n')
        result = self.run_boot()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(cmdline.endswith("intel_iommu=on"), cmdline)
        self.assertEqual(self.target.read_text(),
                         f"release=fixture\nuki={self.current}\ncmdline={cmdline} i915.enable_psr=0\nkexec=1\nkexec_reason=\n")

    def test_image_and_command_line_are_the_architectures(self):
        for arch, fallback, iommu in (("x86_64", "BOOTX64.EFI", True), ("aarch64", "BOOTAA64.EFI", False)):
            with self.subTest(arch=arch):
                machine_facts(self.lib, arch)
                shutil.rmtree(self.fallback.parent)
                result = self.run_boot()
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual([p.name for p in self.fallback.parent.iterdir()], [fallback])
                self.assertEqual((self.fallback.parent / fallback).read_bytes(), self.current.read_bytes())
                self.assertEqual("intel_iommu=on" in self.ukify_args("--cmdline=")[0].split(), iommu)

    ORDER = "/usr/lib/modules/fixture/modules.order"

    def test_a_kernel_image_in_boot_is_taken_with_its_modules_release(self):
        """vmlinuz beside the modules first; else the package's image in /boot (never
        Image.gz, which the stub cannot start), with the release of its modules directory. No DeviceTree in the package: none given."""
        beside = "/usr/lib/modules/fixture/vmlinuz"
        for image, files in ((beside, (beside, self.ORDER, "/boot/Image")),
                             ("/boot/Image", (self.ORDER, "/boot/Image", "/boot/Image.gz", "/boot/vmlinuz-fixture")),
                             ("/boot/vmlinuz-fixture", (self.ORDER, "/boot/Image.gz", "/boot/vmlinuz-fixture"))):
            with self.subTest(files=files):
                self.kernel_package(*files)
                result = self.run_boot()
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual(self.ukify_args("--linux="), [str(self.fs) + image])
                self.assertEqual(self.ukify_args("--uname="), ["fixture"])
                self.assertEqual(self.ukify_args("--devicetree-auto="), [])

    def test_an_ambiguous_or_incomplete_kernel_package_builds_nothing(self):
        for label, files, absent in (
                ("two images", (self.ORDER, "/boot/vmlinuz-a", "/boot/vmlinuz-b"), ()),
                ("compressed only", (self.ORDER, "/boot/Image.gz"), ()),
                ("two releases", (self.ORDER, "/usr/lib/modules/other/modules.order", "/boot/Image"), ()),
                ("no modules", ("/boot/Image",), ()),
                ("no image", (self.ORDER,), ()),
                ("an image that is not there", (self.ORDER, "/boot/Image"), ("/boot/Image",))):
            with self.subTest(label):
                self.kernel_package(*files, absent=absent)
                result = self.run_boot()
                self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn("linux-cachyos-bore must provide one installed kernel image and its modules", result.stderr)
                self.assertFalse((self.root / "ukify-called").exists())
                for path, data in self.original.items():
                    self.assertEqual(path.read_bytes(), data)
                self.assertEqual(list(self.boot.glob(".work.*")), [])

    def test_the_boards_and_the_profiles_devicetrees_go_in_the_image(self):
        """Of the package's DeviceTrees, ukify gets those with the board in them (the first compatible of the
        firmware's own tree) and those the machine profile's boot_devicetree names, each once; without
        either, none. A name the package has nothing for is said. kexec hands the running tree on, so the
        boot target of an image with one says kexec=0, and why."""
        rev1, rev2, phone = (f"/boot/dtbs/acme/{name}.dtb" for name in ("tablet-rev1", "tablet-rev2", "phone"))
        self.kernel_package(self.ORDER, "/boot/Image", rev1, rev2, phone)
        for name, compatible in ((rev1, b"acme,tablet-rev1\0acme,tablet\0"), (rev2, b"acme,tablet-rev2\0acme,tablet\0"),
                                 (phone, b"acme,phone\0")):
            (self.fs / name[1:]).write_bytes(b"\xd0\x0d\xfe\xed\0" + compatible)
        self.allow_kexec()
        (self.fs / "etc/locachy/rc.conf").write_text('machine="acme"\n')
        profile = self.fs / "usr/local/share/locachy/machines/acme.conf"
        board = self.fs / "sys/firmware/devicetree/base/compatible"
        for path in (profile, board):
            path.parent.mkdir(parents=True)
        for compatible, patterns, wanted in (
                (b"acme,tablet-rev2\0acme,tablet\0", "", [rev2]),
                (None, "tablet-*.dtb phone.dtb", [phone, rev1, rev2]),
                (None, "console-*.dtb phone.dtb", [phone]),
                (b"acme,tablet-rev2\0acme,tablet\0", "tablet-*.dtb", [rev1, rev2]),
                (b"acme,tablet-rev3\0acme,tablet\0", "", []),
                (None, "", [])):
            with self.subTest(compatible=compatible, patterns=patterns):
                board.unlink(missing_ok=True) if compatible is None else board.write_bytes(compatible)
                profile.write_text(f'boot_devicetree="{patterns}"\n')
                result = self.run_boot()
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual(self.ukify_args("--devicetree-auto="), [str(self.fs) + name for name in wanted])
                self.assertEqual(self.ukify_args("--linux="), [str(self.fs / "boot/Image")])
                self.assertEqual([line for line in result.stderr.splitlines() if "boot_devicetree" in line],
                                 ["locachy-boot: boot_devicetree: linux-cachyos-bore has no console-*.dtb"]
                                 if "console" in patterns else [])
                values = dict(line.split("=", 1) for line in self.target.read_text().splitlines())
                self.assertEqual(values["kexec"], "0" if wanted else "1", values)
                self.assertEqual("carries a DeviceTree" in values["kexec_reason"], bool(wanted), values)

    def test_the_displays_drivers_go_in_where_no_built_in_driver_shows_the_firmwares_screen(self):
        """The passphrase and "no root" pages need a DRM device. With none built into the kernel for the
        firmware's framebuffer, the initramfs gets the display drivers of this machine's devices and of the
        image's DeviceTrees, with what they need, and no other driver of either; one that names firmware
        stays on the root. With one built in, and on x86-64, no display driver goes in."""
        board = "/boot/dtbs/acme/board.dtb"
        self.kernel_package(self.ORDER, "/boot/Image", board)
        (self.fs / board[1:]).write_bytes(device_tree("acme,board", "acme,display", "acme,pwm", "acme,gpu", "acme,net"))
        machines = self.fs / "usr/local/share/locachy/machines"
        machines.mkdir(parents=True)
        (machines / "acme.conf").write_text('boot_devicetree="board.dtb"\n')
        device = self.fs / "sys/devices/virtual-gpu"
        device.mkdir(parents=True)
        (device / "uevent").write_text("DRIVER=virtual_gpu\nMODALIAS=virtio:d00000010v00001AF4\n")
        modules = self.fs / "usr/lib/modules/fixture"
        dep, alias = "", ""
        for path, needs, pattern, firmware in (
                ("ata/disk", "", "platform:disk", ""), ("net/acme-net", "", "of:N*T*Cacme,net", ""),
                ("gpu/drm/drm-helper", "", "", ""), ("pwm/acme-pwm", "", "of:N*T*Cacme,pwm", ""),
                ("gpu/drm/acme/acme-drm", "gpu/drm/drm-helper", "of:N*T*Cacme,display", ""),
                ("gpu/drm/acme/acme-gpu", "", "of:N*T*Cacme,gpu", "acme/gpu.bin\n"),
                ("gpu/drm/other/other-drm", "", "of:N*T*Cother,display", ""),
                ("gpu/drm/virtual/virtual-gpu", "", "virtio:d00000010v*", "")):
            file = modules / f"kernel/drivers/{path}.ko"
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_text(firmware)
            dep += f"kernel/drivers/{path}.ko:" + (f" kernel/drivers/{needs}.ko" if needs else "") + "\n"
            alias += f"alias {pattern} {file.stem.replace('-', '_')}\n" if pattern else ""
        (modules / "modules.dep").write_text(dep)
        (modules / "modules.alias").write_text(alias)
        for tool in ("modprobe", "modinfo", "depmod"):
            self.write_double(tool)
        for path, text in ((self.bin / "uname", '#!/bin/sh\necho "$TEST_MACHINE"\n'), (self.fs / "usr/bin/kmod", "kmod")):
            path.parent.mkdir(exist_ok=True)
            path.write_text(text)
            path.chmod(0o755)
        # Neither this host's devices nor the drivers of its own root.
        self.script.write_text(self.script.read_text().replace("/sys/devices", str(self.fs / "sys/devices"))
                               .replace("/proc/1/root", str(self.fs / "proc/1/root")))
        helper, builtin = "kernel/drivers/gpu/drm/drm.ko\n", "kernel/drivers/gpu/drm/sysfb/simpledrm.ko\n"
        for arch, built_in, profile, wanted in (
                ("aarch64", helper, "acme", ["acme-drm", "acme-pwm", "disk", "drm-helper", "virtual-gpu"]),
                ("aarch64", helper, "", ["disk", "virtual-gpu"]),
                ("aarch64", helper + builtin, "acme", ["disk"]),
                ("x86_64", helper, "acme", ["disk"])):
            with self.subTest(arch=arch, built_in=built_in, profile=profile):
                machine_facts(self.lib, arch)
                (modules / "modules.builtin").write_text(built_in)
                (self.fs / "etc/locachy/rc.conf").write_text(f'machine="{profile}"\n')
                result = self.run_boot(TEST_MACHINE=arch)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual((self.root / "packed").read_text().split(), wanted)

    def test_a_mediums_kernel_has_every_profiles_devicetrees_and_changes_no_boot_file(self):
        """--medium OUTPUT: the stub, the kernel and the DeviceTrees any profile names, whichever rc.conf
        selects; no initramfs, command line or os-release, which are the medium's boot loader's. Neither
        process 1's program nor the job queue is needed, and the boot files and the ESP stay as they are."""
        rev1, rev2, phone, other = (f"/boot/dtbs/acme/{name}.dtb"
                                    for name in ("tablet-rev1", "tablet-rev2", "phone", "other"))
        self.kernel_package(self.ORDER, "/boot/Image", rev1, rev2, phone, other)
        machines = self.fs / "usr/local/share/locachy/machines"
        machines.mkdir(parents=True)
        for name, text in (("tablet", 'boot_devicetree="tablet-*.dtb"\n'), ("phone", 'boot_devicetree="phone.dtb"\n'),
                           ("laptop", 'brand="Acme"\n')):
            (machines / (name + ".conf")).write_text(text)
        (self.fs / "etc/locachy/rc.conf").write_text('machine="laptop"\n')
        (self.lib / "init").unlink()
        output = self.root / "vmlinuz-linux"
        result = self.run_boot("--medium", str(output))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual((self.root / "ukify-args").read_text().splitlines(), [
            "build", f"--linux={self.fs / 'boot/Image'}",
            *(f"--devicetree-auto={self.fs}{name}" for name in (phone, rev1, rev2)),
            "--os-release=", "--uname=fixture", f"--output={output}"])
        self.assertEqual(output.read_bytes(), b"no initrd")
        self.assertNotIn("offline transaction fixture", result.stderr)
        self.assertIn("DeviceTree: phone.dtb tablet-rev1.dtb tablet-rev2.dtb", result.stdout)
        for path, data in self.original.items():
            self.assertEqual(path.read_bytes(), data)
        self.assertFalse(self.target.exists())
        self.assertEqual(list(self.boot.glob(".work.*")), [])
        self.assertEqual(self.run_boot("--medium").returncode, 2)
        self.assertNotEqual(self.run_boot("--medium", str(output), TEST_FAILURE="ukify").returncode, 0)

    def test_boot_target_is_not_written_without_a_published_image(self):
        for failure in ("ukify", "sbverify"):
            with self.subTest(failure=failure):
                if failure == "sbverify":
                    sb_dir = self.fs / "var/lib/sbctl/keys/db"
                    sb_dir.mkdir(parents=True, exist_ok=True)
                    (sb_dir / "db.key").write_text("key\n")
                    (sb_dir / "db.pem").write_text("cert\n")
                result = self.run_boot(TEST_FAILURE=failure)
                self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertFalse(self.target.exists())
        # An ESP that is not mounted: the image stays in the boot directory (a
        # failure or not, as this host is or is not a running UEFI system), and
        # no target names it.
        (self.bin / "findmnt").write_text("#!/bin/sh\nexit 1\n")
        result = self.run_boot()
        self.assertIn("no FAT ESP mounted at", result.stdout + result.stderr)
        self.assertFalse(self.target.exists())

    def test_sb_and_pcr_keypairs_both_sign_and_both_are_reported(self):
        sb_dir = self.fs / "var/lib/sbctl/keys/db"
        pcr_dir = self.fs / "etc/systemd"
        for path in (sb_dir / "db.key", sb_dir / "db.pem", pcr_dir / "tpm2-pcr-private-key.pem",
                     pcr_dir / "tpm2-pcr-public-key.pem"):
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("fixture\n")
        result = self.run_boot()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("locachy-boot: the image is signed for Secure Boot (verified), PCR 11 policy signed\n",
                      result.stdout)
        args = (self.root / "ukify-args").read_text().splitlines()
        self.assertIn(f"--pcr-private-key={pcr_dir / 'tpm2-pcr-private-key.pem'}", args)
        self.assertIn(f"--pcr-public-key={pcr_dir / 'tpm2-pcr-public-key.pem'}", args)
        self.assertIn("--phases=enter-initrd", args)


if __name__ == "__main__":
    unittest.main()
