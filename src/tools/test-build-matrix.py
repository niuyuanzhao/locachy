#!/usr/bin/env python3
"""CPU preflight and optional-IME manifest selection, without root/network.
  python3 -B tools/test-build-matrix.py SCRATCH_PARENT
"""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

SOURCE = Path(__file__).resolve().parents[1]
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None


class BuildMatrix(unittest.TestCase):
    def test_unsupported_cpu_is_rejected_before_build_side_effects(self):
        text = (SOURCE / "make-root.sh").read_text()
        marker = '# Canonical absolute paths reject symlinks'
        self.assertIn(marker, text)
        prefix = text.split(marker, 1)[0]
        self.assertIn('/usr/lib/ld-linux-x86-64.so.2', prefix)
        with tempfile.TemporaryDirectory(prefix="matrix-", dir=SCRATCH) as temp:
            root = Path(temp)
            loader = root / "loader"
            loader.write_text("#!/bin/sh\nprintf '%s\\n' '  x86-64-v3 (supported, searched)' '  x86-64-v2 (supported, searched)'\n")
            loader.chmod(0o755)
            script = root / "preflight.sh"
            script.write_text(prefix.replace("/usr/lib/ld-linux-x86-64.so.2", str(loader)) + "printf 'PREFLIGHT-PASS\\n'\n")
            for level in ("x86-64", "x86-64-v2", "x86-64-v3"):
                result = subprocess.run(["bash", str(script), level], text=True, capture_output=True)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("PREFLIGHT-PASS", result.stdout)
            result = subprocess.run(["bash", str(script), "x86-64-v4"], text=True, capture_output=True)
            self.assertEqual(result.returncode, 1)
            self.assertIn("cannot run x86-64-v4", result.stderr)
            self.assertNotIn("PREFLIGHT-PASS", result.stdout)
            self.assertNotIn("unshare", prefix)
            self.assertNotIn("mkdir", prefix)
            self.assertNotIn("rm -", prefix)

    def test_no_ime_does_not_truncate_unrelated_later_leaves(self):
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
            for level in ("x86-64", "x86-64-v2", "x86-64-v3", "x86-64-v4"):
                with self.subTest(level=level):
                    (root / "packages").write_text(original)
                    mirrors = subprocess.run([sys.executable, "-IB", str(root / "link/locachy-repos"),
                                              "cachyos-levels", "--level", level, "--cpu", level],
                                             check=True, capture_output=True, text=True).stdout.split()
                    env = dict(os.environ, s=str(root), cachy=" ".join(mirrors), LOCACHY_INSTALLER="1",
                               WITH_IME="0", WITH_FEATURES="", WITH_EXTRA_PACKAGES="", WITH_REPOS="core,extra,multilib")
                    result = subprocess.run(["bash", "-euc", block], env=env, text=True, capture_output=True)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    leaves = {name for line in (root / "packages").read_text().splitlines()
                              for name in line.split("#", 1)[0].split()}
                    self.assertTrue({"libinput", "networkmanager", "later-feature"} <= leaves)
                    self.assertFalse(any(n == "librime" or n == "words" or n.startswith("rime-") for n in leaves))
                    self.assertTrue({f"cachyos-{lv}-mirrorlist" for lv in mirrors} <= leaves)


if __name__ == "__main__":
    unittest.main()
