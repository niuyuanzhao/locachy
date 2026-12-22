#!/usr/bin/env python3
"""Tracked libva-intel-driver overlay metadata and adapter; no network or root."""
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
spec = importlib.util.spec_from_file_location("va_intel_upstream", SOURCE / "link/locachy_upstream.py")
u = importlib.util.module_from_spec(spec)
spec.loader.exec_module(u)
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None


class VaIntelOverlay(unittest.TestCase):
    def test_locked_candidate_keeps_official_recipe_and_applies_only_the_patch(self):
        with tempfile.TemporaryDirectory(prefix="va-intel-overlay-", dir=SCRATCH) as tmp:
            root = Path(tmp)
            baseline = root / "baseline"
            shutil.copytree(SOURCE / "pkgbuilds/libva-intel-driver", baseline)
            commit = "c" * 40
            remote = {
                "PKGBUILD": b'''pkgname=libva-intel-driver
pkgver=2.4.5
pkgrel=1
source=(intel-vaapi-driver-irql::git+https://example.invalid/intel-vaapi-driver.git#tag=${pkgver})
b2sums=(official)
depends=(glibc libva libdrm)
build() { printf 'build:%s\\n' "$pkgname" >>"$TEST_LOG"; }
package() { printf 'package:%s\\n' "$pkgname" >>"$TEST_LOG"; }
''',
                ".SRCINFO": b'''pkgbase = libva-intel-driver
pkgver = 2.4.5
pkgrel = 1
pkgdesc = VA-API implementation for Intel G45 and HD Graphics family
arch = x86_64
source = intel-vaapi-driver-irql::git+https://example.invalid/intel-vaapi-driver.git#tag=2.4.5
b2sums = official
pkgname = libva-intel-driver
''',
            }
            def fetch(url, **limits):
                if "/repository/tags/" in url:
                    return json.dumps({"name": "2.4.5-1", "commit": {"id": commit}}).encode()
                if "/repository/tree?" in url:
                    return json.dumps([{"path": n, "mode": "100644", "type": "blob"} for n in remote]).encode()
                name = urllib.parse.unquote(url.split("/repository/files/", 1)[1].split("/raw?", 1)[0])
                return remote[name]
            state = root / "state"
            lock_path = u.prepare_candidate("libva-intel-driver", baseline, "extra", "2.4.5-1", state,
                                            stable_version="2.4.5-1", fetch=fetch)
            lock = u.validate_candidate(lock_path, "libva-intel-driver", baseline, state)
            self.assertEqual(lock["gate"], "libva-intel-driver-vpp-bt709-smoke-v1")
            self.assertEqual(lock["package_version"], "1:2.4.5-1")
            recipe = lock_path.parent / "recipe"
            self.assertEqual((recipe / ".locachy-upstream.PKGBUILD").read_bytes(), remote["PKGBUILD"])
            (recipe / "src/intel-vaapi-driver-irql").mkdir(parents=True)
            shutil.copyfile(recipe / "vpp-bt709.patch", recipe / "src/vpp-bt709.patch")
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
[[ $pkgname == libva-intel-driver && $epoch == 1 && ${depends[*]} == "glibc libva libdrm" ]]
[[ ${#source[@]} == 2 && ${#b2sums[@]} == 2 && ${b2sums[0]} == official ]]
prepare; build; package
'''
            result = subprocess.run(["bash", "-c", script], cwd=recipe, env=env,
                                    text=True, capture_output=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            calls = log.read_text()
            self.assertIn("patch:--batch --forward --fuzz=0", calls)
            self.assertIn("vpp-bt709.patch", calls)
            self.assertIn("build:libva-intel-driver", calls)
            self.assertIn("package:libva-intel-driver", calls)


if __name__ == "__main__":
    unittest.main()
