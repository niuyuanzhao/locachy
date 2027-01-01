#!/usr/bin/env python3
"""Stable upstream candidates without network, pacman, root or makepkg.
The adapter is separately sourced by bash with synthetic upstream functions;
that fixture never compiles packages or touches the live host.
  python3 -B tools/test-upstream.py SCRATCH_PARENT
"""
import hashlib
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
from unittest import mock

sys.dont_write_bytecode = True
SOURCE = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("upstream", SOURCE / "link/locachy_upstream.py")
u = importlib.util.module_from_spec(spec)
spec.loader.exec_module(u)
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None


class ModuleDefinitions(unittest.TestCase):
    def test_arch_filter_and_missing_file_policy(self):
        with tempfile.TemporaryDirectory(prefix="modules-", dir=SCRATCH) as tmp:
            path = Path(tmp, "link/modules.json")
            with self.assertRaises(FileNotFoundError):
                u.module_definitions(tmp, "aarch64")
            self.assertEqual(u.module_definitions(tmp, "aarch64", missing_ok=True), {})
            path.parent.mkdir()
            modules = {"common": {"packages": ["app"]}, "optional": {"arch": ["x86_64"]}}
            path.write_text(json.dumps(modules), encoding="utf-8")
            self.assertEqual(u.module_definitions(tmp, "aarch64"), {"common": modules["common"]})
            self.assertEqual(u.module_definitions(tmp, "x86_64"), modules)
            for text in ("{", 'null', '{"optional": []}', '{"optional": {"arch": null}}'):
                with self.subTest(text=text):
                    path.write_text(text, encoding="utf-8")
                    with self.assertRaisesRegex(ValueError, "modules.json"):
                        u.module_definitions(tmp, "x86_64", missing_ok=True)
            path.unlink()
            path.mkdir()
            with self.assertRaises(IsADirectoryError):
                u.module_definitions(tmp, "x86_64", missing_ok=True)


class StableUpstream(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="upstream-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.baseline = self.root / "baseline"
        shutil.copytree(SOURCE / "pkgbuilds/labwc-locachy", self.baseline)
        self.state = self.root / "state"
        self.commit = "a" * 40
        self.version = "0.21.0"
        self.release = "2"
        self.tags = None  # the tags Arch has; None: any that is asked for
        self.urls = []
        self.remote = {"PKGBUILD": b"touch /THIS-MUST-NOT-RUN-ON-HOST\npkgname=labwc\n",
                       ".SRCINFO": self.info(), "fix.patch": b"upstream patch\n",
                       "LICENSES/GPL.txt": b"license\n"}

    def info(self):
        return ("pkgbase = labwc\n\tpkgver = " + self.version + "\n\tpkgrel = " + self.release +
                "\n\tpkgdesc = Stable compositor\n\tarch = x86_64\n\tdepends = new-wlroots\n"
                "\toptions = !lto\n\tsource = https://example.invalid/labwc.tar.gz\n\tsha256sums = abc\n"
                "pkgname = labwc\n").encode()

    def fetch(self, url, **kwargs):
        self.urls.append(url)
        self.assertLessEqual(kwargs["max_bytes"], u.MAX_FILE_BYTES)
        self.assertEqual(kwargs["timeout"], u.NETWORK_TIMEOUT)
        if "/repository/tags?" in url:
            asked = urllib.parse.parse_qs(urllib.parse.urlsplit(url).query)["search"][0]
            self.assertTrue(asked.startswith("^"), asked)  # GitLab: names that begin so
            return json.dumps([{"name": tag} for tag in self.tags if tag.startswith(asked[1:])]).encode()
        if "/repository/tags/" in url:
            tag = urllib.parse.unquote(url.rsplit("/", 1)[1])
            if self.tags is not None and tag not in self.tags:
                raise u.UpstreamError("stable upstream did not answer: 404")
            return json.dumps({"name": tag, "commit": {"id": self.commit}}).encode()
        if "/repository/tree?" in url:
            self.assertIn("ref=" + self.commit, url)
            entries = [{"path": "LICENSES", "mode": "040000", "type": "tree"}]
            entries += [{"path": n, "mode": "100644", "type": "blob"} for n in self.remote]
            return json.dumps(entries).encode()
        encoded = url.split("/repository/files/", 1)[1].split("/raw?", 1)[0]
        return self.remote[urllib.parse.unquote(encoded)]

    def candidate(self, repo="extra", version=None, **kwargs):
        return u.prepare_candidate("labwc-locachy", self.baseline, repo,
                                   version or self.version + "-" + self.release,
                                   self.state, stable_version=kwargs.pop("stable_version", self.version + "-" + self.release),
                                   fetch=kwargs.pop("fetch", self.fetch), **kwargs)

    def test_candidate_is_immutable_and_host_executes_nothing(self):
        with mock.patch.object(subprocess, "Popen", side_effect=AssertionError("check executed a process")):
            lock_path = self.candidate()
        lock = u.validate_candidate(lock_path, "labwc-locachy", self.baseline, self.state)
        self.assertEqual(lock["packaging_commit"], self.commit)
        self.assertEqual(lock["package_version"], "1:0.21.0-2")
        self.assertEqual(lock["source_version"], "0.21.0-2")
        self.assertEqual((lock_path.parent / "upstream/PKGBUILD").read_bytes(), self.remote["PKGBUILD"])
        self.assertEqual((lock_path.parent / "recipe/fix.patch").read_bytes(), self.remote["fix.patch"])
        self.assertEqual(self.candidate(), lock_path)
        self.assertNotEqual(lock["effective_recipe_hash"], lock["local_input_hash"])
        self.assertIn("pkgver='0.21.0'", (lock_path.parent / "recipe/PKGBUILD").read_text())

    def test_source_is_independent_of_target_repository_and_rebuild_version(self):
        recipe_hash = None
        for repo, version in (("extra", "0.21.0-2"), ("extra-x86-64-v2", "0.21.0-2.1"),
                              ("cachyos-extra-v3", "0.21.0-2.7"), ("cachyos-extra-v4", "0.21.0-2.9"),
                              ("future-optimized", "9:0.99-17.23")):
            lock = json.loads(self.candidate(repo, version).read_bytes())
            self.assertEqual(lock["repository"], repo)
            self.assertEqual(lock["repository_version"], version)
            self.assertEqual(lock["source_repository"], "extra")
            self.assertEqual(lock["source_version"], "0.21.0-2")
            self.assertEqual(lock["upstream_tag"], "0.21.0-2")
            self.assertEqual(lock["package_version"], "1:0.21.0-2")
            self.assertEqual(lock["packaging_commit"], self.commit)
            recipe_hash = recipe_hash or lock["effective_recipe_hash"]
            self.assertEqual(lock["effective_recipe_hash"], recipe_hash)
        self.assertTrue(all("/repository/tags/0.21.0-2" in url for url in self.urls if "/repository/tags/" in url))

    def test_stable_source_is_required_and_invalid_versions_never_fetch(self):
        with self.assertRaises(TypeError):
            u.prepare_candidate("labwc-locachy", self.baseline, "cachyos-extra-v3", "0.21.0-2.1", self.state)
        for version in ("", "latest", "0.21.0", "../../other"):
            with self.assertRaises(u.UpstreamError):
                self.candidate(stable_version=version)
        self.assertEqual(self.urls, [])

    def test_source_metadata_must_match_official_extra(self):
        self.remote[".SRCINFO"] = self.info().replace(b"pkgrel = 2", b"pkgrel = 3")
        with self.assertRaisesRegex(u.UpstreamError, "version does not match"):
            self.candidate()

    def test_a_ports_own_rebuild_is_archs_tag_or_else_its_whole_release(self):
        """Another architecture's X-1.1 is Arch's X-1.1 where Arch has that tag, else Arch's X-1. For x86_64
        the tag is the version's own or there is no candidate."""
        for commit, tags, release in (("1", ["0.21.0-1"], "1"), ("2", ["0.21.0-1", "0.21.0-1.1"], "1.1"),
                                      ("3", ["0.21.0-1", "0.21.0-1.10"], "1")):
            with self.subTest(tags=tags):
                self.commit, self.tags, self.release = commit * 40, tags, release
                self.remote[".SRCINFO"] = self.info()
                path = self.candidate("extra", "0.21.0-1.1", stable_version="0.21.0-1.1", arch="aarch64")
                lock = u.validate_candidate(path, "labwc-locachy", self.baseline, self.state)
                source = f"0.21.0-{release}"
                self.assertEqual((lock["source_version"], lock["upstream_tag"], lock["package_version"]),
                                 (source, source, "1:" + source))
                self.assertEqual((lock["repository_version"], lock["architecture"], lock["packaging_commit"]),
                                 ("0.21.0-1.1", "aarch64", self.commit))
        self.urls.clear()
        self.tags = ["0.21.0-1"]
        with self.assertRaisesRegex(u.UpstreamError, "404"):
            self.candidate(stable_version="0.21.0-1.1", arch="x86_64")
        # The version's own tag is asked for, no list; the same for a port's whole release.
        self.tags, self.commit, self.release = ["0.21.0-1"], "4" * 40, "1"
        self.remote[".SRCINFO"] = self.info()
        for arch in ("x86_64", "aarch64"):
            self.assertEqual(json.loads(self.candidate(arch=arch).read_bytes())["architecture"], arch)
        self.assertFalse([url for url in self.urls if "/repository/tags?" in url])

    def test_a_recipe_names_archs_own_architecture_and_known_ones_only(self):
        """A port builds what Arch wrote for x86_64; a recipe for others alone, or for one LOCachy does not
        know, needs a look."""
        for commit, names, taken in (("1", ["x86_64"], True), ("2", ["any"], True), ("3", ["x86_64", "aarch64"], True),
                                     ("4", ["aarch64"], False), ("5", ["x86_64", "riscv64"], False)):
            self.commit = commit * 40
            self.remote[".SRCINFO"] = self.info().replace(
                b"\tarch = x86_64\n", b"".join(b"\tarch = " + name.encode() + b"\n" for name in names))
            for arch in ("x86_64", "aarch64"):
                with self.subTest(names=names, arch=arch):
                    if taken:
                        self.assertTrue(self.candidate(arch=arch).is_file())
                    else:
                        with self.assertRaisesRegex(u.UpstreamError, "does not target x86_64"):
                            self.candidate(arch=arch)

    def test_split_package_requires_review(self):
        self.remote[".SRCINFO"] += b"pkgname = labwc-tools\n"
        with self.assertRaisesRegex(u.UpstreamError, "split"):
            self.candidate()

    def test_pkgrel_only_update_gets_another_candidate(self):
        a = self.candidate()
        self.release = "3"
        self.remote[".SRCINFO"] = self.info()
        b = self.candidate()
        self.assertNotEqual(a, b)
        self.assertEqual(json.loads(b.read_bytes())["package_version"], "1:0.21.0-3")

    def test_moved_tag_commit_has_distinct_identity(self):
        a = self.candidate()
        self.commit = "b" * 40
        b = self.candidate()
        self.assertNotEqual(a, b)

    def test_sealed_tree_of_the_same_tag_and_commit_is_not_fetched_again(self):
        first = self.candidate()
        self.urls.clear()
        # A local change makes another candidate from the same upstream tree.
        with open(self.baseline / "clipboard-guard.patch", "a") as f:
            f.write("new local patch\n")
        second = self.candidate()
        self.assertNotEqual(first, second)
        self.assertEqual([url for url in self.urls if "/repository/tags/" not in url], [])
        self.assertEqual((second.parent / "upstream/fix.patch").read_bytes(), self.remote["fix.patch"])
        # A changed sealed tree is never reused: fetched again, and sealing
        # the same candidate again reports the change.
        for lock in (first, second):
            (lock.parent / "upstream/fix.patch").write_bytes(b"tampered\n")
        self.urls.clear()
        with self.assertRaisesRegex(u.UpstreamError, "upstream recipe tree changed"):
            self.candidate()
        self.assertTrue(any("/repository/tree?" in url for url in self.urls))

    def test_local_patch_change_produces_new_candidate_without_version_mapping(self):
        first = self.candidate("cachyos-extra-v3", "0.21.0-2.1")
        with open(self.baseline / "clipboard-guard.patch", "a") as f:
            f.write("new local patch\n")
        second = self.candidate("cachyos-extra-v3", "0.21.0-2.1")
        self.assertNotEqual(first, second)
        a, b = (json.loads(p.read_text()) for p in (first, second))
        self.assertEqual(a["source_version"], b["source_version"])
        self.assertEqual(a["packaging_commit"], b["packaging_commit"])
        self.assertNotEqual(a["effective_recipe_hash"], b["effective_recipe_hash"])
        self.assertFalse((self.state / "upstream/labwc-locachy/active.json").exists())

    def test_offline_does_not_promote_or_replace_a_candidate(self):
        a = self.candidate()
        def offline(*args, **kwargs):
            raise u.UpstreamError("offline")
        with self.assertRaises(u.UpstreamError):
            self.candidate(fetch=offline)
        self.assertEqual(u.effective_recipe("labwc-locachy", self.baseline, self.state), self.baseline)
        self.assertTrue(a.is_file())

    def test_symlinks_and_path_escape_are_rejected(self):
        original = self.fetch
        def malicious(url, **kwargs):
            if "/repository/tree?" in url:
                return json.dumps([{"path": "PKGBUILD", "mode": "120000", "type": "blob"}]).encode()
            if "/repository/files/PKGBUILD/raw?" in url:
                return b"../../outside"
            return original(url, **kwargs)
        with self.assertRaisesRegex(u.UpstreamError, "unsafe"):
            self.candidate(fetch=malicious)
        def traversal(url, **kwargs):
            if "/repository/tree?" in url:
                return json.dumps([{"path": "../escape", "mode": "100644", "type": "blob"}]).encode()
            return original(url, **kwargs)
        with self.assertRaisesRegex(u.UpstreamError, "unsafe"):
            self.candidate(fetch=traversal)

    def test_local_change_invalidates_lock_and_active_recipe(self):
        lock = self.candidate()
        self.promote(lock)
        with open(self.baseline / "clipboard-guard.patch", "a") as f:
            f.write("changed\n")
        with self.assertRaisesRegex(u.UpstreamError, "changed since Check"):
            u.validate_candidate(lock, "labwc-locachy", self.baseline, self.state)
        with self.assertRaises(u.UpstreamError):
            u.effective_recipe("labwc-locachy", self.baseline, self.state)

    def test_modified_upstream_or_effective_tree_fails_validation(self):
        lock = self.candidate()
        f = lock.parent / "recipe/fix.patch"
        f.write_text("tampered")
        with self.assertRaisesRegex(u.UpstreamError, "effective"):
            u.validate_candidate(lock, "labwc-locachy", self.baseline, self.state)

    def promote(self, lock, gate_id="labwc-locachy-update-smoke-v1"):
        artifact = "b" * 64
        return u.promote_candidate(lock, "labwc-locachy", self.baseline, self.state,
            artifact_sha256=artifact, gate={"id": gate_id, "passed": True,
                                           "artifact_sha256": artifact, "test_hash": "c" * 64})

    def test_promotion_requires_passed_matching_artifact_gate(self):
        lock = self.candidate()
        with self.assertRaises(u.UpstreamError):
            u.promote_candidate(lock, "labwc-locachy", self.baseline, self.state,
                                artifact_sha256="b" * 64, gate={"passed": True})
        with self.assertRaisesRegex(u.UpstreamError, "matching artifact's passed contract gate"):
            self.promote(lock, gate_id="labwc-clipboard-corner-drop-v4")
        self.assertEqual(u.effective_recipe("labwc-locachy", self.baseline, self.state), self.baseline)
        recipe = self.promote(lock)
        self.assertEqual(u.effective_recipe("labwc-locachy", self.baseline, self.state), recipe)

    def test_candidate_lock_tampering_fails(self):
        lock = self.candidate()
        data = json.loads(lock.read_bytes())
        data["packaging_commit"] = "c" * 40
        lock.write_text(json.dumps(data))
        with self.assertRaisesRegex(u.UpstreamError, "changed"):
            u.validate_candidate(lock, "labwc-locachy", self.baseline, self.state)

    def test_daily_audit_finds_patches_invoked_through_the_common_adapter(self):
        spec = importlib.util.spec_from_file_location("audit", SOURCE / "tools/check-upstream-patches.py")
        audit = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(audit)
        for root in ("xdg-desktop-portal-wlr", "libpaper"):
            package = SOURCE / "pkgbuilds" / root
            meta = json.loads((package / "upstream.json").read_text())
            adapter = package / meta["adapter"]
            self.assertEqual(audit.parse_source_patches_from_adapter(adapter),
                             [name for name in meta["inputs"] if name.endswith(".patch")])
            self.assertEqual(audit.parse_patch_target_dir(adapter, "0.8.4", meta["source_directory"]),
                             meta["source_directory"] + "-0.8.4")

    def test_adapter_preserves_upstream_metadata_and_functions(self):
        self.remote["PKGBUILD"] = b"""pkgname=labwc
pkgver=0.21.0
pkgrel=2
pkgdesc='upstream description'
arch=(x86_64)
depends=(new-wlroots cairo)
makedepends=(meson)
options=(!lto debug)
source=('release.tar.gz')
sha256sums=('upstream-sum')
prepare() { printf 'prepare:%s:%s\\n' \"$pkgname\" \"${options[*]}\" >>\"$TEST_LOG\"; }
build() { printf 'build:%s:%s\\n' \"$pkgname\" \"${depends[*]}\" >>\"$TEST_LOG\"; }
check() { printf 'check:%s\\n' \"$pkgname\" >>\"$TEST_LOG\"; }
package() { printf 'package:%s\\n' \"$pkgname\" >>\"$TEST_LOG\"; }
"""
        lock = self.candidate()
        recipe = lock.parent / "recipe"
        (recipe / "src/labwc/src").mkdir(parents=True)
        (recipe / "src/labwc/include").mkdir()
        (recipe / "src/labwc/protocols").mkdir()
        for name in ("clipboard-guard.patch", "inner-edge-hold.patch", "corner-edge-hold.patch",
                     "drop-gate.patch", "touch-interactive.patch", "keyboard-locks.patch",
                     "floating-usable-area.patch", "backend-lifetime.patch", "virtual-output-ipc.patch",
                     "window-owner.patch", "xwayland-native-scale.patch", "locachy-window-owner-v1.xml",
                     "locachy-clipboard.c", "locachy-clipboard.h", "locachy-drop.c", "locachy-drop.h",
                     "locachy-vout.c", "locachy-vout.h", "locachy-xscale.c", "locachy-xscale.h"):
            shutil.copyfile(recipe / name, recipe / "src" / name)
        binary = self.root / "bin"
        binary.mkdir()
        patch = binary / "patch"
        patch.write_text('#!/bin/sh\nprintf "patch:%s\\n" "$*" >>"$TEST_LOG"\n')
        patch.chmod(0o755)
        script = r'''set -euo pipefail
startdir=$PWD
srcdir=$PWD/src
source ./PKGBUILD
[[ $pkgname == labwc-locachy && $epoch == 1 && $pkgver == 0.21.0 && $pkgrel == 2 ]]
[[ ${depends[*]} == 'new-wlroots cairo' && ${options[*]} == '!lto debug' ]]
[[ ${#source[@]} == 21 && ${#sha256sums[@]} == 21 && ${sha256sums[0]} == upstream-sum ]]
prepare
build
check
package
[[ $pkgname == labwc-locachy ]]
'''
        log = self.root / "calls"
        env = dict(os.environ, TEST_LOG=str(log), PATH=str(binary) + os.pathsep + os.environ["PATH"])
        p = subprocess.run(["bash", "-c", script], cwd=recipe, env=env, text=True, capture_output=True)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        lines = log.read_text()
        self.assertIn("prepare:labwc:!lto debug", lines)
        self.assertIn("build:labwc:new-wlroots cairo", lines)
        self.assertIn("check:labwc", lines)
        self.assertIn("package:labwc", lines)
        self.assertIn("--batch --forward --fuzz=0", lines)
        self.assertIn("inner-edge-hold.patch", lines)
        self.assertIn("corner-edge-hold.patch", lines)
        self.assertIn("drop-gate.patch", lines)
        self.assertIn("touch-interactive.patch", lines)
        self.assertIn("keyboard-locks.patch", lines)
        self.assertIn("floating-usable-area.patch", lines)
        self.assertIn("backend-lifetime.patch", lines)
        self.assertIn("virtual-output-ipc.patch", lines)
        self.assertIn("window-owner.patch", lines)
        self.assertIn("xwayland-native-scale.patch", lines)
        self.assertEqual(sum(line.startswith("patch:") for line in lines.splitlines()), 11)
        self.assertEqual((recipe / "src/labwc/src/locachy-xscale.c").read_bytes(),
                         (self.baseline / "locachy-xscale.c").read_bytes())
        self.assertEqual((recipe / "src/labwc/include/locachy-xscale.h").read_bytes(),
                         (self.baseline / "locachy-xscale.h").read_bytes())
        self.assertEqual((recipe / "src/labwc/src/locachy-clipboard.c").read_bytes(),
                         (self.baseline / "locachy-clipboard.c").read_bytes())
        self.assertEqual((recipe / "src/labwc/src/locachy-drop.c").read_bytes(),
                         (self.baseline / "locachy-drop.c").read_bytes())
        self.assertEqual((recipe / "src/labwc/include/locachy-drop.h").read_bytes(),
                         (self.baseline / "locachy-drop.h").read_bytes())
        self.assertEqual((recipe / "src/labwc/src/locachy-vout.c").read_bytes(),
                         (self.baseline / "locachy-vout.c").read_bytes())
        self.assertEqual((recipe / "src/labwc/include/locachy-vout.h").read_bytes(),
                         (self.baseline / "locachy-vout.h").read_bytes())

    def test_no_build_step_is_only_what_upstream_json_declares_and_the_recipe_checks_it(self):
        cfg = json.loads((self.baseline / "upstream.json").read_text())
        (self.baseline / "adapter.sh").write_text('source "$_locachy_recipe" || return\n')

        def declare(kind):
            if kind is None:
                cfg.pop("jobserver", None)
            else:
                cfg["jobserver"] = kind
            (self.baseline / "upstream.json").write_text(json.dumps(cfg))
            return u.recipe_build_metadata(self.baseline, "labwc-locachy")[0]

        commits = iter("123456789")

        def evaluate(kind, functions):
            declare(kind)
            # Each recipe text is its own upstream commit: a sealed tree is reused per commit.
            self.commit = next(commits) * 40
            self.remote["PKGBUILD"] = ("pkgname=labwc\n" + functions).encode()
            recipe = self.candidate().parent / "recipe"
            return subprocess.run(["bash", "-c", 'startdir=$PWD; source ./PKGBUILD'], cwd=recipe,
                                  text=True, capture_output=True, timeout=10)

        self.assertEqual(declare("none"), "none")
        self.assertEqual(declare("ninja"), "ninja")
        # Undeclared, the build is serial; nothing infers "none" from the recipe.
        self.assertEqual(declare(None), "")
        self.assertEqual(evaluate(None, "package() { :; }\n").returncode, 0)
        self.assertEqual(evaluate("none", "prepare() { :; }\npackage() { :; }\n").returncode, 0)
        for hook in ("build", "check"):
            with self.subTest(hook=hook):
                refused = evaluate("none", f"{hook}() {{ :; }}\npackage() {{ :; }}\n")
                self.assertNotEqual(refused.returncode, 0)
                self.assertIn(f"unexpected upstream {hook}() requires review", refused.stderr)
        self.assertEqual(evaluate("make", "build() { :; }\ncheck() { :; }\npackage() { :; }\n").returncode, 0)
        # A misspelt declaration stops Check instead of passing for a serial build.
        self.assertEqual(declare("nnone"), "")
        with self.assertRaisesRegex(u.UpstreamError, "unsupported jobserver declaration"):
            self.candidate()


class BuildFingerprint(unittest.TestCase):
    """A local package is rebuilt for what it builds and runs against only."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="fingerprint-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.db = self.root / "local"
        self.recipe = self.root / "recipe"
        self.recipe.mkdir()
        (self.recipe / "PKGBUILD").write_text(
            "pkgname=thing\ndepends=(cairo 'libwl.so>=1'  # the compositor's\n  pango)\n"
            "makedepends=(meson \"$_extra\")\noptdepends=('never: not built against')\n")
        for name, version, deps, provides in (
                ("base-devel", "1-1", ["gcc"], []), ("gcc", "15-1", ["glibc"], []), ("glibc", "2.42-1", [], []),
                ("cairo", "1.18-1", ["glibc", "pixman>=0.40"], []), ("pixman", "0.46-1", [], []),
                ("pango", "1.56-1", ["cairo"], []), ("wlroots", "0.20-1", [], ["libwl.so=1-64"]),
                ("meson", "1.9-1", ["python"], []), ("python", "3.14-1", [], []),
                ("never", "1-1", [], []), ("thing", "1-1", ["cairo"], [])):
            self.package(name, version, deps, provides)

    def package(self, name, version, deps=(), provides=()):
        directory = self.db / f"{name}-{version}"
        for old in self.db.glob(f"{name}-*"):
            shutil.rmtree(old)
        directory.mkdir(parents=True)
        text = f"%NAME%\n{name}\n\n%VERSION%\n{version}\n\n"
        if deps:
            text += "%DEPENDS%\n" + "\n".join(deps) + "\n\n"
        if provides:
            text += "%PROVIDES%\n" + "\n".join(provides) + "\n\n"
        (directory / "desc").write_text(text)

    def fingerprint(self):
        return u.build_fingerprint(self.recipe, {"thing"}, self.db)

    def test_dependencies_are_read_not_run(self):
        self.assertEqual(u.recipe_dependencies(self.recipe), {"base-devel", "cairo", "libwl.so", "pango", "meson"})
        (self.recipe / ".locachy-upstream.PKGBUILD").write_text("checkdepends=(\n  python\n)\n")
        self.assertIn("python", u.recipe_dependencies(self.recipe))

    def test_read_srcinfo_accepts_empty_fields_and_rejects_malformed_lines(self):
        parsed = u.read_srcinfo(
            "# Generated by makepkg 7.1.0\n"
            "pkgname = ccache-ext\n"
            "xdata = pkgtype=pkg\n"
            "pkgver = 3-1\n"
            "url = \n"
            "\tpkgdesc =\n"
        )
        self.assertEqual(parsed["pkgname"], ["ccache-ext"])
        self.assertEqual(parsed["xdata"], ["pkgtype=pkg"])
        self.assertEqual(parsed["url"], [""])
        self.assertEqual(parsed["pkgdesc"], [""])
        for bad in ("not a field\n", " = empty-key\n", "bad-key =\n"):
            with self.assertRaises(u.UpstreamError):
                u.read_srcinfo(bad)
        with self.assertRaisesRegex(u.UpstreamError, "metadata line 2"):
            u.read_srcinfo("pkgname = ok\nnot a field\n")

    def test_only_its_closure_counts(self):
        before = self.fingerprint()
        expected = "".join(f"{n} {v}\n" for n, v in sorted({
            "base-devel": "1-1", "gcc": "15-1", "glibc": "2.42-1", "cairo": "1.18-1", "pixman": "0.46-1",
            "pango": "1.56-1", "wlroots": "0.20-1", "meson": "1.9-1", "python": "3.14-1"}.items()))
        self.assertEqual(before, hashlib.sha256(expected.encode()).hexdigest())
        self.package("fastfetch", "2.70-1")
        self.package("adwaita-cursors", "51-1")
        self.package("never", "2-1")
        self.package("thing", "2-1", ["cairo"])
        self.assertEqual(self.fingerprint(), before)  # unrelated, optional, or itself: no rebuild
        self.package("pixman", "0.47-1")
        self.assertNotEqual(self.fingerprint(), before)  # a library it builds against, through cairo
        middle = self.fingerprint()
        self.package("gcc", "15.1-1", ["glibc"])
        self.assertNotEqual(self.fingerprint(), middle)  # the toolchain (base-devel)


if __name__ == "__main__":
    unittest.main()
