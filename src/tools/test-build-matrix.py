#!/usr/bin/env python3
"""The table of architectures and CPU levels (locachy_sys.py) and what is built from
it: make-root.sh's CPU preflight and package manifest, settings' constants.
Without root/network.
  python3 -B tools/test-build-matrix.py SCRATCH_PARENT
"""
import json
from pathlib import Path
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.dont_write_bytecode = True
SOURCE = Path(__file__).resolve().parents[1]
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None
sys.path.insert(0, str(SOURCE / "link"))
import locachy_config as cfg  # noqa: E402
import locachy_sys as lsys  # noqa: E402
import locachy_upstream as upstream  # noqa: E402

BASE = cfg.manifest_names((SOURCE / "packages").read_text())
REPLACED = {"linux-cachyos-bore": "linux-aarch64", "archlinux-keyring": "archlinuxarm-keyring"}
DROPPED = {"intel-ucode", "amd-ucode", "cachyos-keyring", "cachyos-mirrorlist", "reflector"}
X86_MODULES = {"gaming", "howdy", "winmaint"}


class ArchTable(unittest.TestCase):
    def test_a_level_belongs_to_one_architecture(self):
        levels = [level for entry in lsys.ARCH_TABLE.values() for level in entry["levels"]]
        self.assertEqual(levels, ["x86-64", "x86-64-v2", "x86-64-v3", "x86-64-v4", "aarch64"])
        self.assertEqual(len({frozenset(entry) for entry in lsys.ARCH_TABLE.values()}), 1)  # the same facts of each
        for arch, entry in lsys.ARCH_TABLE.items():
            uname = os.uname_result(("Linux", "fixture", "1", "1", arch))
            with self.subTest(arch=arch), mock.patch.object(os, "uname", lambda: uname):
                self.assertEqual(lsys.arch_info(), {"arch": arch, "default_level": entry["levels"][0], **entry})
                for other in lsys.ARCH_TABLE:  # the level decides, whatever the machine
                    for level in lsys.ARCH_TABLE[other]["levels"]:
                        self.assertEqual(lsys.arch_info(level=level), lsys.arch_info(other), level)

    def test_the_base_list_is_the_architectures(self):
        self.assertEqual(lsys.filter_base_packages(BASE, "x86_64"), BASE)
        # Each of these is one the list has; the table's others are the medium's (test-installer-profile.py).
        self.assertLessEqual({*REPLACED, *DROPPED}, set(BASE))
        own = lsys.filter_base_packages(BASE, "aarch64")
        self.assertEqual(own, [REPLACED.get(name, name) for name in BASE if name not in DROPPED])
        self.assertEqual(len(own), len(set(own)))
        self.assertEqual(lsys.filter_base_packages(["linux-aarch64", "base", "linux-cachyos-bore"], "aarch64"),
                         ["linux-aarch64", "base"])  # a replacement that is there already

    def test_modules_are_those_the_architecture_has(self):
        every = json.loads((SOURCE / "link/modules.json").read_text())
        self.assertEqual(upstream.module_definitions(SOURCE, "x86_64"), every)
        self.assertEqual(upstream.module_definitions(SOURCE, "aarch64"),
                         {name: entry for name, entry in every.items() if name not in X86_MODULES})
        for arch in lsys.ARCH_TABLE:
            modules = upstream.module_definitions(SOURCE, arch)
            for name, entry in modules.items():
                self.assertLessEqual(set(entry.get("requires", ())), set(modules), (arch, name))
                self.assertLessEqual(set(entry.get("arch", ())), set(lsys.ARCH_TABLE), name)

    def test_what_locachy_makes_itself_is_assumed_installed(self):
        self.assertEqual(lsys.assume_installed_args("x86_64"), ["--assume-installed", "initramfs"])
        self.assertEqual(lsys.assume_installed_args("aarch64"),
                         ["--assume-installed", "initramfs", "--assume-installed", "mkinitcpio=99"])

    def test_the_command_line_gives_facts_and_refuses_what_it_does_not_know(self):
        def arch(*args):
            p = subprocess.run([sys.executable, "-I", str(SOURCE / "link/locachy_sys.py"), "arch", *args],
                               capture_output=True, text=True)
            return p.returncode, p.stdout, p.stderr
        for args, said in (("x86-64-v3 levels", "x86-64 x86-64-v2 x86-64-v3 x86-64-v4"), ("x86-64-v3 default_level", "x86-64"),
                           ("x86-64-v2 has_alhp", "1"), ("aarch64 has_alhp", "0"), ("aarch64 cmdline_extra", ""),
                           ("aarch64 assume_installed", "initramfs mkinitcpio=99"), ("aarch64 baseline_march", "armv8-a")):
            with self.subTest(args):
                self.assertEqual(arch("--level", *args.split()), (0, said + "\n", ""))
        for args, said in ((("--level", "x86-64-v5", "levels"), "unsupported CPU level: 'x86-64-v5'"),
                           (("--level", "x86-64", "no_such_fact"), "no_such_fact"), ((), "usage: "),
                           (("levels", "arch"), "usage: ")):
            with self.subTest(args):
                status, out, err = arch(*args)
                self.assertEqual((status, out), (1, ""))
                self.assertTrue(err.startswith("locachy_sys: ") and said in err, err)
        with self.assertRaisesRegex(ValueError, "unsupported architecture: 'riscv64'"):
            lsys.arch_info("riscv64")

    def test_settings_constants_are_the_tables(self):
        """settings is compiled for one architecture: its constants, in each branch of its #if."""
        text = "".join((SOURCE / "progs" / name).read_text() for name in ("settings.c", "settings-hwinfo.inc"))
        branches = re.findall(r"#if defined\(__aarch64__\)[^\n]*\n(.*?)#else\n(.*?)#endif\n", text, re.S)
        for arch, code in (("aarch64", "".join(b[0] for b in branches)), ("x86_64", "".join(b[1] for b in branches))):
            with self.subTest(arch=arch):
                info = lsys.arch_info(arch)
                self.assertEqual(re.findall(r'#define DEFAULT_BOOT_KERNEL "([^"]+)"', code), [info["default_kernel"]])
                self.assertEqual(re.findall(r'#define HW_LD_SO "([^"]+)"', code), [info["ld_so"]])
                sections, = re.findall(r"\brepo_sections\[\] = \{(.*?)\};", code, re.S)
                labels, = re.findall(r"\brepo_labels\[\] = \{(.*?)\};", code, re.S)
                self.assertEqual(re.findall(r'"([^"]+)"', sections), info["repo_sections"])
                self.assertEqual(labels.count("N_("), len(info["repo_sections"]))


class BuildMatrix(unittest.TestCase):
    def test_unsupported_cpu_is_rejected_before_build_side_effects(self):
        text = (SOURCE / "make-root.sh").read_text()
        marker = '# Canonical absolute paths reject symlinks'
        self.assertIn(marker, text)
        prefix = text.split(marker, 1)[0]
        self.assertIn('/usr/lib/ld-linux-x86-64.so.2', prefix)
        for word in ("unshare", "mkdir", "rm -"):
            self.assertNotIn(word, prefix)
        facts = (SOURCE / "link/locachy_sys.py").read_text()
        self.assertEqual(facts.count("\nimport os\n"), 1)
        with tempfile.TemporaryDirectory(prefix="matrix-", dir=SCRATCH) as temp:
            root = Path(temp)
            (root / "link").mkdir()
            shutil.copyfile(SOURCE / "link/locachy_rc.sh", root / "link/locachy_rc.sh")
            loader = root / "loader"
            loader.write_text("#!/bin/sh\nprintf '%s\\n' '  x86-64-v3 (supported, searched)' '  x86-64-v2 (supported, searched)'\n")
            loader.chmod(0o755)
            script = root / "preflight.sh"
            script.write_text(prefix.replace("/usr/lib/ld-linux-x86-64.so.2", str(loader)) +
                              'printf "PREFLIGHT-PASS %s %s\\n" "$level" "$target_arch"\n')
            uname = root / "bin/uname"
            uname.parent.mkdir()
            env = dict(os.environ, PATH=str(uname.parent) + os.pathsep + os.environ["PATH"])
            levels = [level for entry in lsys.ARCH_TABLE.values() for level in entry["levels"]] + ["x86-64-v5"]
            for arch, info in lsys.ARCH_TABLE.items():
                uname.write_text(f"#!/bin/sh\necho {arch}\n")
                uname.chmod(0o755)
                (root / "link/locachy_sys.py").write_text(facts.replace(
                    "\nimport os\n", f'\nimport os\nos.uname = lambda: os.uname_result(("Linux", "fixture", "1", "1", "{arch}"))\n'))
                for args in ([], *([level] for level in levels)):
                    result = subprocess.run(["bash", str(script), *args], env=env, text=True, capture_output=True)
                    level = args[0] if args else info["levels"][0]
                    said = ("LEVEL is, on this machine: " + " ".join(info["levels"]) if level == "x86-64-v5" else
                            f"; this machine is {arch}" if level not in info["levels"] else
                            "cannot run x86-64-v4" if level == "x86-64-v4" else "")
                    with self.subTest(arch=arch, args=args):
                        if said:
                            self.assertEqual((result.returncode, result.stdout), (1, ""))
                            self.assertIn(said, result.stderr)
                        else:
                            self.assertEqual((result.returncode, result.stdout), (0, f"PREFLIGHT-PASS {level} {arch}\n"),
                                             result.stderr)

    def test_manifest_of_every_level_is_its_architectures_without_ime(self):
        """The base list as the level's architecture has it, the IME packages out and what follows them kept,
        the mirror lists the level uses added; the sections left out written into rc.conf."""
        text = (SOURCE / "make-root.sh").read_text()
        marker = 'python3 -I -B - "$s" '
        self.assertIn(marker, text)
        start = text.index(marker)
        end = text.index("\nPY\n", start) + len("\nPY\n")
        block = text[start:end]
        with tempfile.TemporaryDirectory(prefix="matrix-ime-", dir=SCRATCH) as temp:
            root = Path(temp)
            shutil.copytree(SOURCE / "link", root / "link", ignore=shutil.ignore_patterns("__pycache__"))
            shutil.copyfile(SOURCE / "rc.conf", root / "rc.conf")
            original = ((SOURCE / "packages").read_text()
                        + "\nlibrime\nwords\nrime-frost-git\n# Independent later feature\nlater-feature\n")
            def select(arch, mirrors, **choices):
                (root / "packages").write_text(original)
                shutil.copyfile(SOURCE / "rc.conf", root / "rc.conf")
                env = dict(os.environ, s=str(root), cachy=" ".join(mirrors), target_arch=arch, LOCACHY_INSTALLER="1",
                           **dict(dict.fromkeys(("WITH_FEATURES", "WITH_EXTRA_PACKAGES", "WITH_REPOS"), ""), WITH_IME="0",
                                  **choices))
                result = subprocess.run(["bash", "-euc", block], env=env, text=True, capture_output=True)
                off = {key for key, value in cfg.read_conf_file(root / "rc.conf").items()
                       if key.startswith("repo_") and value == "0"}
                return result, cfg.manifest_names((root / "packages").read_text()), off

            for level, arch in ((level, arch) for arch, entry in lsys.ARCH_TABLE.items() for level in entry["levels"]):
                with self.subTest(level=level):
                    mirrors = subprocess.run([sys.executable, "-IB", str(root / "link/locachy-repos"),
                                              "cachyos-levels", "--level", level, "--cpu", level],
                                             check=True, capture_output=True, text=True).stdout.split()
                    result, leaves, off = select(arch, mirrors, WITH_REPOS="core,extra")
                    self.assertEqual(result.returncode, 0, result.stderr)
                    lists = [f"cachyos-{lv}-mirrorlist" for lv in mirrors]
                    self.assertEqual(sorted(leaves), sorted([*lsys.filter_base_packages(BASE, arch), "later-feature", *lists]))
                    if arch == "x86_64":  # the list as it is written
                        self.assertEqual(leaves, [*BASE, "later-feature", *lists])
                    self.assertEqual(off, {f"repo_{s}" for s in lsys.arch_info(arch)["repo_sections"][2:]})
            for arch in lsys.ARCH_TABLE:
                with self.subTest(arch=arch):
                    self.assertEqual(select(arch, [])[2], set())  # no choice: every section
                    result, leaves, _ = select(arch, [], WITH_FEATURES="gaming")
                    if arch == "x86_64":
                        self.assertIn("steam", leaves)
                    else:
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn(f"not for {arch}: gaming", result.stderr)


if __name__ == "__main__":
    unittest.main()
