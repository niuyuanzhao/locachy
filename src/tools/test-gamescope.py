#!/usr/bin/env python3
"""Tracked gamescope overlay metadata and adapter; no network or root."""
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
import urllib.parse

SOURCE = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("gamescope_upstream", SOURCE / "link/locachy_upstream.py")
u = importlib.util.module_from_spec(spec)
spec.loader.exec_module(u)
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None


class GamescopeOverlay(unittest.TestCase):
    def test_locked_candidate_keeps_official_recipe_and_applies_only_the_patch(self):
        with tempfile.TemporaryDirectory(prefix="gamescope-overlay-", dir=SCRATCH) as tmp:
            root = Path(tmp)
            baseline = root / "baseline"
            shutil.copytree(SOURCE / "pkgbuilds/gamescope", baseline)
            commit = "a" * 40
            remote = {
                "PKGBUILD": b'''pkgname=gamescope
pkgver=3.17.3
pkgrel=1
source=(git+https://example.invalid/gamescope.git#commit=${pkgver})
b2sums=(official)
depends=(glibc libx11)
prepare() { printf 'prepare:%s\\n' "$pkgname" >>"$TEST_LOG"; }
build() { printf 'build:%s\\n' "$pkgname" >>"$TEST_LOG"; }
package() { printf 'package:%s\\n' "$pkgname" >>"$TEST_LOG"; }
''',
                ".SRCINFO": b'''pkgbase = gamescope
pkgver = 3.17.3
pkgrel = 1
pkgdesc = SteamOS session compositing window manager
arch = x86_64
source = git+https://example.invalid/gamescope.git#commit=3.17.3
b2sums = official
pkgname = gamescope
''',
            }

            def fetch(url, **limits):
                if "/repository/tags/" in url:
                    return json.dumps({"name": "3.17.3-1", "commit": {"id": commit}}).encode()
                if "/repository/tree?" in url:
                    return json.dumps([{"path": n, "mode": "100644", "type": "blob"} for n in remote]).encode()
                name = urllib.parse.unquote(url.split("/repository/files/", 1)[1].split("/raw?", 1)[0])
                return remote[name]

            state = root / "state"
            lock_path = u.prepare_candidate("gamescope", baseline, "extra", "3.17.3-1", state,
                                            stable_version="3.17.3-1", fetch=fetch)
            lock = u.validate_candidate(lock_path, "gamescope", baseline, state)
            self.assertEqual(lock["gate"], "gamescope-configure-smoke-v1")
            self.assertEqual(lock["package_version"], "1:3.17.3-1")
            recipe = lock_path.parent / "recipe"
            self.assertEqual((recipe / ".locachy-upstream.PKGBUILD").read_bytes(), remote["PKGBUILD"])
            (recipe / "src/gamescope").mkdir(parents=True)
            shutil.copyfile(recipe / "configure-live-geometry.patch", recipe / "src/configure-live-geometry.patch")
            binary = root / "bin"
            binary.mkdir()
            patch = binary / "patch"
            patch.write_text('#!/bin/sh\nprintf "patch:%s\\n" "$*" >>"$TEST_LOG"\n')
            patch.chmod(0o755)
            log = root / "calls"
            env = dict(os.environ, PATH=str(binary) + os.pathsep + os.environ["PATH"], TEST_LOG=str(log))
            script = '''set -e
startdir=$PWD
srcdir=$PWD/src
source ./PKGBUILD
[[ $pkgname == gamescope && $epoch == 1 && ${depends[*]} == "glibc libx11" ]]
[[ ${#source[@]} == 2 && ${#b2sums[@]} == 2 && ${b2sums[0]} == official ]]
prepare; build; package
'''
            result = subprocess.run(["bash", "-c", script], cwd=recipe, env=env,
                                    text=True, capture_output=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            calls = log.read_text()
            self.assertIn("prepare:gamescope", calls)
            self.assertIn("patch:--batch --forward --fuzz=0", calls)
            self.assertIn("configure-live-geometry.patch", calls)
            self.assertIn("build:gamescope", calls)
            self.assertIn("package:gamescope", calls)


if __name__ == "__main__":
    unittest.main()
