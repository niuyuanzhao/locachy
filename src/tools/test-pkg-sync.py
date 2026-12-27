#!/usr/bin/env python3
"""Fresh-root reconciliation order and failure boundaries; no real pacman.
  python3 -B tools/test-pkg-sync.py SCRATCH_PARENT
"""
import contextlib
import fcntl
import importlib.machinery
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import types
import unittest
from unittest import mock

sys.dont_write_bytecode = True
SOURCE = Path(__file__).resolve().parents[1]
loader = importlib.machinery.SourceFileLoader("sync_package_tool", str(SOURCE / "link/locachy-pkg"))
spec = importlib.util.spec_from_loader(loader.name, loader)
pkg = importlib.util.module_from_spec(spec)
loader.exec_module(pkg)
import locachy_aur
import locachy_board
import locachy_upstream
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None
INSTALL_TRACKED = pkg.install_tracked
GPU_PACKAGES = pkg.gpu_packages
HOST_DATABASES_MISMATCH = pkg.host_databases_mismatch
LOCAL_RECIPES = pkg.local_recipes
LOCAL_NAMES = pkg.local_names
LOCAL_REBUILDS = pkg.local_rebuilds
LOAD_INSTALLED = pkg.load_installed_db
REAL_RUN = pkg.run
# This machine's architecture's (locachy_sys.py): what pacman is told LOCachy makes itself, the default kernel's headers.
OWN = pkg.lsys.assume_installed_args()
HEADERS = pkg.lsys.arch_info()["default_kernel"] + "-headers"


def machine(arch):
    """This process as on a machine of arch (its uname)."""
    return mock.patch.object(os, "uname", lambda: os.uname_result(("Linux", "fixture", "1", "1", arch)))


def git_fixture(**hooks):
    upstream = types.SimpleNamespace(**hooks)
    orig = locachy_upstream.sync_git_candidate
    fn = types.FunctionType(orig.__code__, vars(locachy_upstream) | hooks, argdefs=orig.__defaults__)
    fn.__kwdefaults__ = dict(orig.__kwdefaults__) if orig.__kwdefaults__ else None
    upstream.sync_git_candidate = fn
    return upstream


def gpu_section(section, packages):
    """gpu_packages doubled for one gpu-drivers.json section, the real one for the others."""
    return lambda kind, *where: list(packages) if kind == section else GPU_PACKAGES(kind, *where)


class Sync(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="pkg-sync-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.calls = []
        self.installed = {"base": [], "bootstrap-only": []}
        self.leaves = ["base", "repo-program", "libinput-tools", "arbitrary-aur-name"]
        self.baseline = {"libinput-tools": str(self.root / "recipe")}
        self.patch("load_manifest", lambda path=None: self.leaves)
        self.patch("baseline_recipes", lambda: self.baseline)
        self.patch("local_recipes", lambda build=True: self.baseline)
        self.patch("tracked_recipes", lambda recipes: recipes)
        self.patch("local_names", lambda recipes=None: set(self.baseline))
        self.patch("local_packages", lambda db: {n: "1" for n in self.installed})
        self.patch("local_rebuilds", lambda *args: [])
        self.patch("load_installed_db", lambda: (dict(self.installed), {n: [n] for n in self.installed},
                                                set(self.installed)))
        self.patch("install_tracked", self.tracked)
        self.patch("needed_vulkan_drivers", lambda repo, aur: [])
        self.patch("needed_gpu_packages", lambda repo, aur, installed=None: [])
        self.patch("run_pacman", self.pacman)
        self.patch("run", self.run_command)
        p = mock.patch.object(pkg.subprocess, "run", self.query)
        p.start()
        self.addCleanup(p.stop)
        p = mock.patch.object(pkg.subprocess, "check_output", return_value="")
        p.start()
        self.addCleanup(p.stop)

    def patch(self, name, value):
        p = mock.patch.object(pkg, name, value)
        p.start()
        self.addCleanup(p.stop)

    def query(self, cmd, **kwargs):
        self.calls.append(cmd)
        return types.SimpleNamespace(returncode=0 if cmd[-1] == "repo-program" else 1)

    def pacman(self, command, *, quiet=False):
        self.assertIsInstance(command, list)
        self.calls.append(("pacman", list(command), quiet))
        if "-S" in command:
            self.installed["repo-program"] = []
        if "-Rns" in command:
            self.installed.pop("bootstrap-only", None)
        return True

    def build_calls(self):
        return [c for c in self.calls if isinstance(c, tuple) and c[0] != "pacman"]

    def tracked(self, names):
        self.calls.append(("tracked", set(names)))
        self.assertIn("repo-program", self.installed)
        self.installed["libinput-tools"] = []
        return True

    def run_command(self, cmd, net=False):
        self.calls.append((cmd, net))
        self.assertIn("libinput-tools", self.installed)
        self.installed["arbitrary-aur-name"] = []
        return 0

    def sync(self, first_install=False):
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()), \
                mock.patch.object(pkg.os.path, "isfile", return_value=True):
            return pkg.cmd_sync(first_install)

    def aur_changes_tracked_inputs(self):
        """libinput-tools' recorded inputs stop matching once the AUR package
        (and what it depends on) is installed, until it is built again."""
        rebuilt = []
        def tracked(names):
            rebuilt.append("arbitrary-aur-name" in self.installed)
            return self.tracked(names)
        self.patch("install_tracked", tracked)
        self.patch("local_rebuilds", lambda *args: [("libinput-tools", "host libraries or build tools changed")]
                   if "arbitrary-aur-name" in self.installed and not (rebuilt and rebuilt[-1]) else [])
        return rebuilt

    def test_repo_then_validated_tools_then_aur_then_prune(self):
        self.assertEqual(self.sync(), 0)
        repo = self.calls.index(("pacman", ["pacman", "-S", "--needed", "--noconfirm",
                                            *OWN, "repo-program"], False))
        tracked = self.calls.index(("tracked", {"libinput-tools"}))
        aur = self.calls.index(([pkg.BUILD_TOOL, "-i", "arbitrary-aur-name"], True))
        asdeps = self.calls.index(("pacman", ["pacman", "-D", "--asdeps", "bootstrap-only"], True))
        prune = self.calls.index(("pacman", ["pacman", "-Rns", "--noconfirm", "bootstrap-only"], False))
        self.assertLess(repo, tracked)
        self.assertLess(tracked, aur)
        self.assertLess(aur, asdeps)
        self.assertLess(asdeps, prune)
        self.calls.clear()
        self.assertEqual(self.sync(), 0)
        self.assertEqual(self.build_calls(), [])
        self.assertFalse(any(isinstance(c, tuple) and c[0] == "pacman" and "-S" in c[1] for c in self.calls))

    def test_repo_failure_stops_before_build_or_prune(self):
        self.patch("run_pacman", lambda cmd, *, quiet=False: self.calls.append(("pacman", list(cmd), quiet)) or False)
        self.assertEqual(self.sync(), 1)
        self.assertEqual(self.build_calls(), [])
        self.assertIn("bootstrap-only", self.installed)

    def test_tracked_failure_stops_before_aur_or_prune(self):
        self.patch("install_tracked", lambda names: False)
        self.assertEqual(self.sync(), 1)
        self.assertIn("bootstrap-only", self.installed)
        self.assertNotIn("arbitrary-aur-name", self.installed)

    def test_aur_failure_never_prunes(self):
        self.patch("run", lambda cmd, net=False: 1)
        self.assertEqual(self.sync(), 1)
        self.assertIn("bootstrap-only", self.installed)

    def test_success_status_with_missing_package_never_prunes(self):
        self.patch("run", lambda cmd, net=False: 0)
        self.assertEqual(self.sync(), 1)
        self.assertIn("bootstrap-only", self.installed)

    def test_dirty_installed_tracked_waits_for_the_update(self):
        """Installing or removing others never waits for a validated
        rebuild; sync never builds a tracked package itself and says the
        update has it."""
        self.installed["libinput-tools"] = []
        self.patch("local_rebuilds", lambda *args: [("libinput-tools", "host libraries or build tools changed")])
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()), \
                mock.patch.object(pkg.os.path, "isfile", return_value=True):
            self.assertEqual(pkg.cmd_sync(), 0)
        self.assertFalse(any(isinstance(c, tuple) and c[0] == "tracked" for c in self.calls))
        self.assertFalse(any(isinstance(c, tuple) and "libinput-tools" in c[0] for c in self.calls))
        self.assertIn("repo-program", self.installed)
        self.assertIn("arbitrary-aur-name", self.installed)
        self.assertNotIn("bootstrap-only", self.installed)
        self.assertIn("plan, then apply", out.getvalue())
        self.assertIn("libinput-tools", out.getvalue())

    def test_stale_promoted_tracked_recipe_waits_for_the_update(self):
        """A source update changed a tracked package's patch: its promoted
        build no longer matches. A build refuses it (fail closed); sync,
        which builds none of them, installs and prunes the others and says
        the update has it."""
        self.installed["libinput-tools"] = []
        recipe = Path(self.baseline["libinput-tools"])
        recipe.mkdir()
        (recipe / "upstream.json").write_text('{"schema":1}\n', encoding="utf-8")  # it follows its upstream
        pkg.STALE_TRACKED.clear()
        self.addCleanup(pkg.STALE_TRACKED.clear)

        class UpstreamError(RuntimeError):
            pass

        def effective(name, baseline, records):
            raise UpstreamError("local recipe or patch changed since Check")
        upstream = types.SimpleNamespace(UpstreamError=UpstreamError, effective_recipe=effective)
        self.patch("helper_module", lambda name: upstream)
        self.patch("local_recipes", LOCAL_RECIPES)
        self.patch("local_rebuilds", LOCAL_REBUILDS)
        with self.assertRaises(UpstreamError):
            pkg.local_recipes()
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()), \
                mock.patch.object(pkg.os.path, "isfile", return_value=True):
            self.assertEqual(pkg.cmd_sync(), 0)
        self.assertFalse(any(isinstance(c, tuple) and c[0] == "tracked" for c in self.calls))
        self.assertFalse(any(isinstance(c, tuple) and "libinput-tools" in c[0] for c in self.calls))
        self.assertIn("repo-program", self.installed)
        self.assertIn("arbitrary-aur-name", self.installed)
        self.assertNotIn("bootstrap-only", self.installed)
        self.assertIn("libinput-tools", out.getvalue())
        self.assertEqual(pkg.STALE_TRACKED, {"libinput-tools": "local recipe or patch changed since Check"})

    def test_installed_system_leaves_changed_tracked_inputs_to_the_update(self):
        self.aur_changes_tracked_inputs()
        self.assertEqual(self.sync(), 0)
        # Its first install, the validated way; never built again by sync.
        self.assertEqual([c for c in self.calls if isinstance(c, tuple) and c[0] == "tracked"],
                         [("tracked", {"libinput-tools"})])
        self.assertNotIn("bootstrap-only", self.installed)

    def test_first_install_builds_tracked_again_after_aur_then_prunes(self):
        rebuilt = self.aur_changes_tracked_inputs()
        self.assertEqual(self.sync(first_install=True), 0)
        self.assertEqual(rebuilt, [False, True])
        again = [i for i, c in enumerate(self.calls) if c == ("tracked", {"libinput-tools"})][1]
        aur = self.calls.index(([pkg.BUILD_TOOL, "-i", "arbitrary-aur-name"], True))
        prune = self.calls.index(("pacman", ["pacman", "-Rns", "--noconfirm", "bootstrap-only"], False))
        self.assertLess(aur, again)
        self.assertLess(again, prune)
        self.assertNotIn("bootstrap-only", self.installed)

    def test_continued_first_install_builds_dirty_tracked_first(self):
        self.installed.update({"libinput-tools": [], "repo-program": [], "arbitrary-aur-name": []})
        rebuilt = self.aur_changes_tracked_inputs()
        self.assertEqual(self.sync(first_install=True), 0)
        self.assertEqual(rebuilt, [True])
        self.assertEqual(self.calls[0], ("tracked", {"libinput-tools"}))

    def test_failed_tracked_rebuild_stops_the_installation(self):
        self.installed.update({"libinput-tools": [], "repo-program": [], "arbitrary-aur-name": []})
        self.patch("local_rebuilds", lambda *args: [("libinput-tools", "host libraries or build tools changed")])
        self.patch("install_tracked", lambda names: (_ for _ in ()).throw(RuntimeError("tests failed")))
        self.assertEqual(self.sync(first_install=True), 1)
        self.assertIn("bootstrap-only", self.installed)

    def test_only_the_installer_asks_for_first_install(self):
        script = (SOURCE / "make-root.sh").read_text()
        self.assertIn('chroot "$root" /usr/local/bin/locachy-pkg sync --first-install\n', script)
        installer = (SOURCE / "link/locachy-install").read_text()
        self.assertIn('"/usr/local/bin/locachy-pkg", "sync", "--first-install"]', installer)
        hooks = "".join(p.read_text() for p in (SOURCE / "link").glob("*.hook"))
        self.assertNotIn("--first-install", hooks)
        with mock.patch.object(pkg, "cmd_sync", lambda first=False, strict=False: (first, strict)), \
                mock.patch.object(pkg, "helper_module", return_value=types.SimpleNamespace(execution_mode=lambda: "offline")), \
                mock.patch.object(pkg.os, "geteuid", return_value=0), \
                mock.patch.object(pkg.state, "hold_domain", return_value=-1), \
                mock.patch.object(sys, "argv", ["locachy-pkg", "sync"]), self.assertRaises(SystemExit) as end:
            pkg.main()
        self.assertEqual(end.exception.code, (False, True))  # a driver package that fails fails it

    def test_a_failed_driver_package_fails_the_plain_sync_alone(self):
        """It stops nothing: packages are installed and pruned; the plain sync command alone ends 1,
        with the failure as its last line, also under --first-install, install and kernel select."""
        why = "acme/1.0: build for kernel 1 failed: Error! Consult make.log"
        for how, rc in (({"strict": True}, 1), ({}, 0), ({"first_install": True}, 0)):
            out = io.StringIO()
            with self.subTest(how=how), contextlib.redirect_stdout(out), contextlib.redirect_stderr(out), \
                    mock.patch.object(pkg.locachy_drivers, "sync", return_value=[why]), \
                    mock.patch.object(pkg.os.path, "isfile", return_value=True):
                self.assertEqual(pkg.cmd_sync(**how), rc)
                self.assertIn("Fully converged", out.getvalue())
                self.assertEqual(out.getvalue().splitlines()[-1], f"locachy-pkg: driver packages failed: {why}")
                self.assertNotIn("bootstrap-only", self.installed)

    def test_first_tracked_install_locks_existing_and_missing_outputs(self):
        self.installed["labwc-locachy"] = []
        selected = []
        snapshot = []
        installed = []
        self.patch("repo_updates", lambda: self.calls.append("private-check") or ([], {}))
        self.patch("checked_local_candidates", lambda recipes, names:
                   selected.append(set(names)) or ({"libinput-tools": {"recipe_dir": "candidate"}}, {"libinput-tools": "pin"}))
        self.patch("transaction_host_hash", lambda: "host-before")
        transaction = types.SimpleNamespace(snapshot=lambda *args, **kwargs: snapshot.append((args, kwargs)) or "reference")
        self.patch("helper_module", lambda name: transaction)
        self.patch("install_prepared_host", lambda reference, recipes: installed.append((reference, recipes)) or True)
        self.assertTrue(INSTALL_TRACKED({"libinput-tools"}))
        self.assertIn("libinput-tools", selected[0])
        self.assertIn("labwc-locachy", selected[0])
        self.assertEqual(snapshot[0][0][3], "host-before")
        self.assertEqual(snapshot[0][1]["test_source"], pkg.SRC)
        self.assertEqual(installed, [("reference", self.baseline)])

    def test_the_machines_vulkan_driver_comes_before_what_needs_one(self):
        self.patch("needed_vulkan_drivers", lambda repo, aur: ["vulkan-intel"] if "arbitrary-aur-name" in aur else [])
        self.assertEqual(self.sync(), 0)
        driver = self.calls.index(("pacman", ["pacman", "-S", "--needed", "--noconfirm", "--asdeps", "vulkan-intel"], False))
        repo = self.calls.index(("pacman", ["pacman", "-S", "--needed", "--noconfirm",
                                            *OWN, "repo-program"], False))
        aur = self.calls.index(([pkg.BUILD_TOOL, "-i", "arbitrary-aur-name"], True))
        self.assertLess(driver, repo)
        self.assertLess(driver, aur)

    def test_a_failed_vulkan_driver_stops_before_the_build(self):
        self.patch("needed_vulkan_drivers", lambda repo, aur: ["vulkan-intel"])
        self.patch("run_pacman", lambda cmd, *, quiet=False: self.calls.append(("pacman", list(cmd), quiet)) or "vulkan-intel" not in cmd)
        self.assertEqual(self.sync(), 1)
        self.assertEqual(self.build_calls(), [])
        self.assertIn("bootstrap-only", self.installed)

    def test_pacman_omitted_reason_is_explicit(self):
        db = self.root / "db"
        for name, reason in (("leaf", ""), ("dependency", "%REASON%\n1\n\n")):
            entry = db / (name + "-1-1")
            entry.mkdir(parents=True)
            (entry / "desc").write_text("%NAME%\n" + name + "\n\n" + reason)
        packages, providers, explicit = LOAD_INSTALLED(str(db))
        self.assertEqual(set(packages), {"leaf", "dependency"})
        self.assertEqual(explicit, {"leaf"})

    def test_removal_installs_nothing(self):
        """Removing a module (settings' Chinese Pinyin) never installs a leaf
        that is declared but not installed (the CJK fonts' noto-fonts-cjk,
        declared by an update and not installed yet): it unregisters, removes
        what no installed leaf needs, builds nothing, and says what stays
        missing. A sync or an update's host step installs that."""
        self.installed.update({"rime-frost-git": [], "librime": []})
        self.leaves = ["base", "librime", "rime-frost-git", "noto-fonts-cjk"]
        def mock_write_manifest(transform):
            text = "".join(name + "\n" for name in self.leaves)
            updated = transform(text)
            self.leaves = sorted(pkg.locachy_config.manifest_names(updated))
        self.patch("write_manifest", mock_write_manifest)
        # cmd_sync reads the updated leaves through the load_manifest double in setUp.
        self.patch("run", lambda cmd, net=False: self.calls.append((cmd, net)) or 0)

        def pacman(command, *, quiet=False):
            self.assertIsInstance(command, list)
            self.calls.append(("pacman", list(command), quiet))
            if "-Rns" in command:
                for name in command[command.index("--noconfirm") + 1:]:
                    self.installed.pop(name, None)
            return True
        self.patch("run_pacman", pacman)
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()), \
                mock.patch.object(pkg.os.path, "isfile", return_value=True):
            status = pkg.cmd_remove(["rime-frost-git"])
        self.assertEqual(status, 0)
        self.assertEqual(self.leaves, ["base", "librime", "noto-fonts-cjk"])
        self.assertFalse(any(isinstance(c, tuple) and c[0] == "pacman" and "-S" in c[1] for c in self.calls), self.calls)
        self.assertFalse(any(isinstance(c, list) and "-Sp" in c for c in self.calls), self.calls)  # not even looked up
        self.assertEqual(self.build_calls(), [])  # no build, tracked or AUR
        self.assertNotIn("rime-frost-git", self.installed)
        self.assertNotIn("bootstrap-only", self.installed)
        self.assertNotIn("noto-fonts-cjk", self.installed)
        self.assertIn("librime", self.installed)
        self.assertIn("Declared, not installed", out.getvalue())
        self.assertIn("noto-fonts-cjk", out.getvalue())
        # A sync (or an install) still installs what is declared.
        self.calls.clear()
        self.assertEqual(self.sync(), 1)  # the double installs only repo-program: noto-fonts-cjk stays missing
        self.assertTrue(any("noto-fonts-cjk" in c[0] for c in self.build_calls()), self.calls)

    def sync_with_orphan_query(self, error):
        """A sync whose pacman -Qtdq raises error: (status, stderr text)."""
        err = io.StringIO()
        with mock.patch.object(pkg.subprocess, "check_output", side_effect=error), \
                contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err), \
                mock.patch.object(pkg.os.path, "isfile", return_value=True):
            return pkg.cmd_sync(), err.getvalue()

    def test_an_empty_orphan_query_with_exit_1_means_none(self):
        status, _ = self.sync_with_orphan_query(
            subprocess.CalledProcessError(1, ["pacman", "-Qtdq"], output="", stderr=""))
        self.assertEqual(status, 0)
        self.assertNotIn("bootstrap-only", self.installed)  # the purge before the query ran

    def test_any_other_orphan_query_failure_stops_the_sync(self):
        for code, stderr in ((1, "error: database is locked"), (2, "")):
            with self.subTest(code=code, stderr=stderr):
                status, err = self.sync_with_orphan_query(
                    subprocess.CalledProcessError(code, ["pacman", "-Qtdq"], output="", stderr=stderr))
                self.assertEqual(status, 1)
                self.assertIn("pacman -Qtdq failed", err)

    def test_root_bootstrap_uses_the_normal_reconciler_before_make(self):
        script = (SOURCE / "make-root.sh").read_text()
        self.assertNotIn("*-git|", script)
        self.assertNotIn('done < "$here/packages"', script)
        self.assertNotIn("pacman -R --noconfirm labwc", script)
        self.assertIn("export LC_ALL=C.UTF-8", script)
        self.assertIn('gpgconf --homedir /var/lib/locachy/builder/home/.gnupg --kill all', script)
        self.assertIn('-type s -delete', script)
        helpers = script.index('chroot "$root" sh /usr/local/src/locachy/link/install-pkg-tools')
        sync = script.index('chroot "$root" /usr/local/bin/locachy-pkg sync')
        check = script.index('chroot "$root" /usr/local/bin/locachy-pkg status')
        make = script.index('chroot "$root" /usr/local/src/locachy/make.sh --boot')
        archive = script.index('bsdtar --numeric-owner')
        self.assertLess(helpers, sync)
        self.assertLess(sync, check)
        self.assertLess(check, make)
        self.assertLess(make, archive)

    def test_install_missing_prepares_git_tracked_recipe_before_build(self):
        git_dir = self.root / "git-recipe"
        git_dir.mkdir()
        (git_dir / "upstream.json").write_text('{"schema":1,"provider":"git"}\n', encoding="utf-8")
        self.leaves = ["base", "git-pkg"]
        self.baseline = {"git-pkg": str(git_dir)}
        self.patch("tracked_recipes", lambda recipes: {})
        self.patch("recipe_outputs", lambda recipes=None: {})
        events = []

        def prepare(name, baseline, records, *, net=None):
            self.assertIs(net, pkg.in_net)
            events.append(("prepare", name, baseline, records))
            return Path(self.root / "lock.json")

        upstream = git_fixture(
            is_git_tracked=lambda path: path == str(git_dir),
            effective_recipe=lambda name, baseline, records: baseline,
            prepare_git_candidate=prepare,
            _activate_git_lock=lambda name, records, info: events.append(("activate", info, name, records)),
            validate_git_candidate=lambda lock, name, baseline, records: events.append(("validate", lock, name, baseline, records)) or lock,
        )
        self.patch("helper_module", lambda name: upstream if name == "locachy_upstream" else self.fail(name))

        def fake_run(cmd, net=False):
            events.append(("build", list(cmd), net))
            self.installed["git-pkg"] = []
            return 0

        self.patch("run", fake_run)
        self.assertEqual(self.sync(), 0)
        lock = Path(self.root / "lock.json")
        self.assertEqual(events, [
            ("prepare", "git-pkg", str(git_dir), pkg.LOCAL_RECORDS),
            ("validate", lock, "git-pkg", str(git_dir), pkg.LOCAL_RECORDS),
            ("activate", lock, "git-pkg", pkg.LOCAL_RECORDS),
            ("build", [pkg.BUILD_TOOL, "-i", "--local", "git-pkg"], False),
        ])
        events.clear()
        self.assertEqual(self.sync(), 0)
        self.assertEqual(events, [])

    def test_install_missing_git_prepare_failure_prints_reason_and_skips_build(self):
        git_dir = self.root / "git-recipe-fail"
        git_dir.mkdir()
        self.baseline = {"git-pkg": str(git_dir)}
        self.patch("recipe_outputs", lambda recipes=None: {})
        builds = []
        self.patch("run", lambda cmd, net=False: builds.append(cmd) or 0)

        def broken_prepare(*args, **kwargs):
            raise RuntimeError("upstream fetch failed")

        upstream = git_fixture(
            is_git_tracked=lambda path: True,
            prepare_git_candidate=broken_prepare,
        )
        self.patch("helper_module", lambda name: upstream)
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            ok = pkg.install_missing(["git-pkg"], {}, {"base"})
        self.assertEqual(ok, 1)
        self.assertIn("git-pkg", err.getvalue())
        self.assertIn("upstream fetch failed", err.getvalue())
        self.assertEqual(builds, [])

    def test_install_missing_plain_local_recipe_skips_git_prepare(self):
        plain_dir = self.root / "plain-recipe"
        plain_dir.mkdir()
        self.baseline = {"plain-pkg": str(plain_dir)}
        self.patch("recipe_outputs", lambda recipes=None: {})
        builds = []
        self.patch("run", lambda cmd, net=False: builds.append(list(cmd)) or 0)
        upstream = git_fixture(
            is_git_tracked=lambda path: False,
            prepare_git_candidate=lambda *a, **k: self.fail("should not prepare non-git recipe"),
        )
        self.patch("helper_module", lambda name: upstream)
        self.assertEqual(pkg.install_missing(["plain-pkg"], {}, {"base"}), 0)
        self.assertEqual(builds, [[pkg.BUILD_TOOL, "-i", "--local", "plain-pkg"]])

    def test_cmd_sync_propagates_aur_provider_choice_exit_4(self):
        self.leaves = ["base", "bilibili-bin"]
        self.patch("tracked_recipes", lambda recipes: {})
        self.patch("recipe_outputs", lambda recipes=None: {})
        self.patch("local_recipes", lambda build=False: {})
        self.patch("baseline_recipes", lambda: {})
        self.patch("run", REAL_RUN)
        self.patch("in_net", lambda cmd: cmd)
        self.patch("BUILD_TOOL", str(self.root / "fake-build"))
        (self.root / "fake-build").write_text("#!/bin/sh\nexit 4\n", encoding="utf-8")
        (self.root / "fake-build").chmod(0o755)
        def fake_subproc(cmd, **kwargs):
            if cmd[0] == "pacman" and "-Sp" in cmd:
                return subprocess.CompletedProcess(cmd, 1)
            return subprocess.CompletedProcess(cmd, 4)
        with mock.patch.object(pkg.subprocess, "run", side_effect=fake_subproc):
            self.assertEqual(self.sync(), 4)

    def test_install_missing_refuses_multilib_module_when_disabled(self):
        rc = self.root / "rc.conf"
        rc.write_text('repo_multilib="0"\n', encoding="utf-8")
        self.patch("RC_CONF", str(rc))
        self.patch("module_definitions", lambda: {
            "gaming": {"packages": ["gamescope-session-locachy", "steam"], "multilib": True},
        })
        builds = []
        self.patch("run", lambda cmd, net=False: builds.append(cmd) or 0)
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            ok = pkg.install_missing(["steam"], {}, {"base"})
        self.assertEqual(ok, 1)
        self.assertIn("multilib", err.getvalue())
        self.assertIn("gaming", err.getvalue())
        self.assertEqual(builds, [])

    def test_local_recipes_resolves_effective_recipe_for_git_tracked_package(self):
        git_dir = self.root / "git-same-name"
        git_dir.mkdir()
        (git_dir / "upstream.json").write_text('{"schema":1,"provider":"git"}\n', encoding="utf-8")
        eff_dir = self.root / "effective-recipe"
        eff_dir.mkdir()
        self.baseline = {"git-same-name": str(git_dir)}
        self.patch("tracked_recipes", lambda recipes: {})
        self.patch("local_recipes", LOCAL_RECIPES)
        upstream = types.SimpleNamespace(
            effective_recipe=lambda name, baseline, records: eff_dir,
            UpstreamError=RuntimeError,
        )
        self.patch("helper_module", lambda name: upstream if name == "locachy_upstream" else self.fail(name))
        self.assertEqual(pkg.local_recipes(build=False)["git-same-name"], str(eff_dir))

    def test_first_install_unactivated_git_recipe_uses_local_prepare_not_aur(self):
        """On a fresh target with empty LOCAL_RECORDS (no active.json yet),
        local_recipes(build=False) drops unactivated git recipes; local_names,
        unknown_packages and install_missing must still classify them as local."""
        git_dir = self.root / "gamescope-session-locachy"
        git_dir.mkdir()
        (git_dir / "upstream.json").write_text('{"schema":1,"provider":"git","packages":["gamescope-session-locachy"]}\n',
                                               encoding="utf-8")
        records = self.root / "empty-local-records"
        records.mkdir()
        self.baseline = {"gamescope-session-locachy": str(git_dir)}
        self.patch("LOCAL_RECORDS", str(records))
        self.patch("tracked_recipes", lambda recipes: {})
        self.patch("recipe_outputs", lambda recipes=None: {})
        self.patch("local_recipes", LOCAL_RECIPES)
        self.patch("local_names", LOCAL_NAMES)
        events = []

        class FakeUpstreamError(RuntimeError):
            pass

        upstream = git_fixture(
            UpstreamError=FakeUpstreamError,
            is_git_tracked=lambda path: path == str(git_dir),
            effective_recipe=lambda name, baseline, rec: (_ for _ in ()).throw(FakeUpstreamError("no active recipe")),
            prepare_git_candidate=lambda name, baseline, rec, *, net=None: events.append(("prepare", name)) or Path(self.root / "lock.json"),
            _activate_git_lock=lambda name, rec, info: events.append(("activate", name)),
            validate_git_candidate=lambda lock, name, baseline, rec: events.append(("validate", name)),
        )
        self.patch("helper_module", lambda name: upstream if name == "locachy_upstream" else self.fail(name))
        self.patch("run", lambda cmd, net=False: events.append(("build", list(cmd), net)) or 0)
        self.assertEqual(pkg.local_recipes(build=False), {})
        self.assertEqual(pkg.unknown_packages(["gamescope-session-locachy"]), [])
        self.assertEqual(pkg.install_missing(["gamescope-session-locachy"], {}, {"base"}), 0)
        self.assertEqual(events, [
            ("prepare", "gamescope-session-locachy"),
            ("validate", "gamescope-session-locachy"),
            ("activate", "gamescope-session-locachy"),
            ("build", [pkg.BUILD_TOOL, "-i", "--local", "gamescope-session-locachy"], False),
        ])

    def test_gpu_vulkan32_uses_driver_table_and_fallback(self):
        other = self.root / "empty-drm"
        other.mkdir()
        empty_pci = self.root / "empty-pci"
        empty_pci.mkdir()
        drm = self.root / "drm-intel"
        (drm / "card0/device").mkdir(parents=True)
        (drm / "card0/device/driver").symlink_to("/sys/bus/pci/drivers/i915")
        real_gpu_drivers = pkg.gpu_drivers
        # The 32-bit drivers are multilib's, which x86-64 alone has.
        for arch, fallback, intel in (("x86_64", ["lib32-vulkan-swrast"], ["lib32-vulkan-intel"]), ("aarch64", [], [])):
            with self.subTest(arch=arch), machine(arch):
                self.assertEqual(pkg.gpu_packages("vulkan32", str(other), str(empty_pci)), fallback)
                self.assertEqual(pkg.gpu_packages("vulkan32", str(drm), str(empty_pci)), intel)
                with mock.patch.object(pkg, "module_definitions", lambda: {
                        "gaming": {"packages": ["gamescope-session-locachy"], "gpu": ["vulkan", "vulkan32"]}}), \
                        mock.patch.object(pkg, "gpu_drivers", lambda d="", p="": real_gpu_drivers(str(drm), str(empty_pci))):
                    self.assertEqual(pkg.module_gpu_packages(["gamescope-session-locachy"]), ["vulkan-intel", *intel])

    def test_providers_needed_exit_4_propagates_through_tracked_sync_and_apply(self):
        """Exit 4 (PROVIDERS_NEEDED) from TransactionError or locachy-build
        must propagate out of cmd_sync (including settle_tracked) and cmd_apply."""
        tx_err = pkg.state.TransactionError("provider choice needed", returncode=pkg.PROVIDERS_NEEDED)

        # 1. install_missing -> install_tracked raises TransactionError(returncode=4) -> cmd_sync returns 4
        self.patch("install_tracked", lambda names: (_ for _ in ()).throw(tx_err))
        self.assertEqual(self.sync(), pkg.PROVIDERS_NEEDED)

        # 2. first_install settle_tracked -> install_tracked raises TransactionError(returncode=4) -> cmd_sync returns 4
        self.installed.update({"libinput-tools": [], "repo-program": [], "arbitrary-aur-name": []})
        self.patch("local_rebuilds", lambda *args: [("libinput-tools", "host libraries changed")])
        self.assertEqual(self.sync(first_install=True), pkg.PROVIDERS_NEEDED)

        # 3. cmd_apply -> prepared host raises TransactionError(returncode=4) -> returns 4
        rows = pkg.Plan([("host", "local", "libinput-tools", "1", "2")], prepared={"directory": str(self.root)})
        with mock.patch.object(pkg, "read_plan", return_value=(rows, "checked")), \
                mock.patch.object(pkg, "source_setup_pending", lambda: False), \
                mock.patch.object(pkg, "containers", lambda: []), \
                mock.patch.object(pkg, "CONF_DIR", str(self.root / "no-containers")), \
                mock.patch.object(pkg, "install_prepared_host", side_effect=tx_err), \
                contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(pkg.cmd_apply([]), pkg.PROVIDERS_NEEDED)

        # 4. cmd_apply -> optional host AUR returns 4 -> returns 4
        opt_rows = pkg.Plan([("host", "aur", "demo-aur", "1-1", "2-1")], prepared=None)
        def fake_build(cmd, **kw):
            cmd = list(cmd)
            if cmd[:2] == [pkg.BUILD_TOOL, "--check-keys"]:
                return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")
            return subprocess.CompletedProcess(cmd, pkg.PROVIDERS_NEEDED, stdout="", stderr="")
        with mock.patch.object(pkg, "read_plan", return_value=(opt_rows, "checked")), \
                mock.patch.object(pkg, "source_setup_pending", lambda: False), \
                mock.patch.object(pkg, "containers", lambda: []), \
                mock.patch.object(pkg, "CONF_DIR", str(self.root / "no-containers")), \
                mock.patch.object(pkg, "tracked_recipes", lambda r: {}), \
                mock.patch.object(pkg, "host_databases_mismatch", lambda: None), \
                mock.patch.object(pkg, "run", REAL_RUN), \
                mock.patch.object(pkg, "in_net", lambda c: c), \
                mock.patch.object(pkg, "plan", lambda *a, **k: pkg.Plan([])), \
                mock.patch.object(pkg, "settle_source_update", lambda r: r), \
                mock.patch.object(pkg, "save_plan", lambda r: None), \
                mock.patch.object(pkg.subprocess, "run", fake_build), \
                mock.patch.object(pkg.lsys, "capture_command", fake_build), \
                contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(pkg.cmd_apply([]), pkg.PROVIDERS_NEEDED)

    def test_sync_preserves_key_refusal_when_build_refuses_after_the_check(self):
        with mock.patch.object(pkg, "run", return_value=pkg.KEYS_REFUSED):
            self.assertEqual(self.sync(), pkg.KEYS_REFUSED)
        self.assertIn("bootstrap-only", self.installed)

    def test_sync_purges_unmanaged_before_rebuilding_dirty_local_packages(self):
        plain_dir = self.root / "plain-local"
        plain_dir.mkdir()
        self.installed = {"base": [], "plain-local": [], "stale-compat": []}
        self.leaves = ["base", "plain-local"]
        self.baseline = {"plain-local": str(plain_dir)}
        self.patch("tracked_recipes", lambda recipes: {})
        self.patch("local_rebuilds", lambda *args: [("plain-local", "host libraries or build tools changed")])
        upstream = types.SimpleNamespace(is_git_tracked=lambda path: False)
        self.patch("helper_module", lambda name: upstream if name == "locachy_upstream" else self.fail(name))
        events = []

        def pacman(command, *, quiet=False):
            events.append(("pacman", list(command)))
            if "-Rns" in command:
                for p in command[command.index("--noconfirm") + 1:]:
                    self.installed.pop(p, None)
            return True

        def run_cmd(cmd, net=False):
            events.append(("build", list(cmd), "stale-compat" in self.installed))
            return 0

        self.patch("run_pacman", pacman)
        self.patch("run", run_cmd)
        self.assertEqual(self.sync(), 0)
        self.assertNotIn("stale-compat", self.installed)
        purge_idx = next(i for i, e in enumerate(events) if e[0] == "pacman" and "-Rns" in e[1] and "stale-compat" in e[1])
        build_idx = next(i for i, e in enumerate(events) if e[0] == "build" and e[1] == [pkg.BUILD_TOOL, "-i", "-r", "--local", "plain-local"])
        self.assertLess(purge_idx, build_idx)
        self.assertIs(events[build_idx][2], False)  # stale-compat was already removed before local rebuild

    def test_rebuild_locachy_honors_rescue_target_opt_in(self):
        level = self.root / "level"
        level.write_text("x86-64-v3\n", encoding="utf-8")
        rc = self.root / "rc.conf"
        rc.write_text("", encoding="utf-8")
        built = []
        with mock.patch.object(pkg, "on_host_root", lambda: False), \
                mock.patch.object(pkg, "LEVEL_FILE", str(level)), \
                mock.patch.object(pkg, "CPU_FILE", str(self.root / "no-cpu")), \
                mock.patch.object(pkg, "RC_CONF", str(rc)), \
                mock.patch.object(pkg, "BUILT_HOST_FILE", str(self.root / "no-built")), \
                mock.patch.object(pkg, "SOURCE_UNBUILT_FILE", str(self.root / "no-unbuilt")), \
                mock.patch.object(pkg, "host_hash", lambda: "hash1"), \
                mock.patch.object(pkg, "source_built", lambda src: 0), \
                mock.patch.object(pkg, "run", lambda cmd, **kw: built.append(list(cmd)) or 0), \
                contextlib.redirect_stdout(io.StringIO()):
            # Without LOCACHY_RESCUE_TARGET=1 and not on host root: skipped.
            with mock.patch.dict(os.environ, {}, clear=False):
                os.environ.pop("LOCACHY_RESCUE_TARGET", None)
                self.assertTrue(pkg.rebuild_locachy())
                self.assertEqual(built, [])
            # With LOCACHY_RESCUE_TARGET=1: runs make.sh --boot.
            with mock.patch.dict(os.environ, {"LOCACHY_RESCUE_TARGET": "1"}):
                self.assertTrue(pkg.rebuild_locachy())
                self.assertEqual(built, [["sh", os.path.join(pkg.SRC, "make.sh"), "--boot", "x86-64-v3", "x86-64-v3"]])


class VulkanDriver(unittest.TestCase):
    """vulkan-driver for what needs it: this machine's GPUs' drivers, not the
    first provider in the repositories' order."""
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="pkg-vulkan-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.drm = Path(self.tmp.name) / "drm"
        # The host's pacman database is never read: the NVIDIA provider lookup
        # sees only the entries a test writes here.
        self.db = Path(self.tmp.name) / "local-db"
        self.db.mkdir()
        p = mock.patch.object(pkg, "LOCAL_DB", str(self.db))
        p.start()
        self.addCleanup(p.stop)

    def card(self, name, driver, device_id=None):
        device = self.drm.parent / (self.drm.name + "-devices") / name
        (device / "drivers" / driver).mkdir(parents=True, exist_ok=True)
        (self.drm / name).mkdir(parents=True)
        (self.drm / name / "device").symlink_to(device)
        (device / "driver").symlink_to(device / "drivers" / driver)
        if device_id is not None:
            (device / "device").write_text(device_id + "\n", encoding="utf-8")

    def test_each_gpus_driver_once_else_the_software_one(self):
        self.card("card0", "i915")
        self.card("card0-eDP-1", "i915")  # a connector
        self.card("card1", "nouveau")
        self.card("card2", "xe")
        self.card("card3", "evdi")
        empty_pci = self.drm.parent / "pci-empty"
        empty_pci.mkdir()
        self.assertEqual(pkg.gpu_packages("vulkan", str(self.drm), str(empty_pci)), ["vulkan-intel", "vulkan-nouveau"])
        other = Path(self.tmp.name) / "other"
        other.mkdir()
        self.drm = other
        self.card("card0", "bochs-drm")
        self.assertEqual(pkg.gpu_packages("vulkan", str(other), str(empty_pci)), ["vulkan-swrast"])

    def provider(self, name, version, provides):
        entry = self.db / f"{name}-{version}"
        entry.mkdir()
        (entry / "desc").write_text(f"%NAME%\n{name}\n\n%VERSION%\n{version}\n\n%PROVIDES%\n"
                                    + "".join(p + "\n" for p in provides) + "\n", encoding="utf-8")

    def test_nvidia_vulkan_driver_is_the_installed_provider_of_nvidia_utils(self):
        """The table names nvidia-utils; whatever installed package provides it
        (any branch locachy-nvidia installed) is the one, no name pattern."""
        pci_nv = self.drm.parent / "pci-nv-vk"
        dev = pci_nv / "0000:01:00.0"
        (dev / "drivers/nvidia").mkdir(parents=True)
        (dev / "class").write_text("0x030000\n", encoding="utf-8")
        (dev / "driver").symlink_to(dev / "drivers/nvidia")
        empty_drm = self.drm.parent / "drm-nv-vk"
        empty_drm.mkdir()
        self.assertEqual(pkg.gpu_packages("vulkan", str(empty_drm), str(pci_nv)), ["nvidia-utils"])
        self.provider("nvidia-580xx-utils", "580.126.25-1", ["nvidia-utils=580.126.25", "vulkan-driver"])
        self.assertEqual(pkg.gpu_packages("vulkan", str(empty_drm), str(pci_nv)), ["nvidia-580xx-utils"])

    def test_the_driver_table_is_data(self):
        text = (SOURCE / "link/locachy-pkg").read_text()
        for gone in ("INTEL_LEGACY_FAMILIES", "VULKAN_DRIVERS", "nvidia-[0-9]+xx", '"ffmpeg" in'):
            self.assertNotIn(gone, text)
        table = json.loads((SOURCE / "link/gpu-drivers.json").read_text())
        self.assertEqual(table["vaapi"]["i915"], ["intel-media-driver", "libva-intel-driver"])

    def test_vaapi_drivers_follow_each_real_gpu_topology(self):
        empty_pci = self.drm.parent / "pci-va"
        empty_pci.mkdir()
        # Tiger Lake Iris Xe + MX-series nouveau (Optimus): i915 gets both libva backends.
        self.card("card0", "i915", "0x9a49")
        self.card("card1", "nouveau", "0x1d10")
        self.assertEqual(pkg.gpu_packages("vaapi", str(self.drm), str(empty_pci)),
                         ["intel-media-driver", "libva-intel-driver", "mesa"])
        # Ivy Bridge (X230): the same; libva itself picks i965 there.
        legacy = self.drm.parent / "drm-legacy"
        legacy.mkdir()
        self.drm = legacy
        self.card("card0", "i915", "0x0166")
        self.assertEqual(pkg.gpu_packages("vaapi", str(legacy), str(empty_pci)),
                         ["intel-media-driver", "libva-intel-driver"])
        # Intel + proprietary NVIDIA (PCI 0x030200 without drm card node)
        pci_nv = self.drm.parent / "pci-nv"
        dev = pci_nv / "0000:01:00.0"
        (dev / "drivers/nvidia").mkdir(parents=True)
        (dev / "class").write_text("0x030200\n", encoding="utf-8")
        (dev / "driver").symlink_to(dev / "drivers/nvidia")
        self.assertEqual(pkg.gpu_packages("vaapi", str(legacy), str(pci_nv)),
                         ["intel-media-driver", "libva-intel-driver", "libva-nvidia-driver"])
        # One rule: libva installed, or in the transaction's dependency closure.
        with mock.patch.object(pkg, "gpu_packages", gpu_section("vaapi", ["intel-media-driver", "mesa"])), \
                mock.patch.object(pkg, "transaction_closure", lambda repo: {"ffmpeg", "libva"} if "ffmpeg" in repo else set(repo)), \
                mock.patch.object(pkg, "package_depends", lambda repo, aur: ["libva"] if "mpv-git" in aur else []), \
                mock.patch.object(pkg, "module_gpu_packages", lambda leaves: []):
            self.assertEqual(pkg.needed_gpu_packages([], [], {"base"}), [])
            self.assertEqual(pkg.needed_gpu_packages(["ffmpeg"], [], {"base"}), ["intel-media-driver", "mesa"])
            self.assertEqual(pkg.needed_gpu_packages(["gimp"], [], {"base"}), [])
            self.assertEqual(pkg.needed_gpu_packages([], ["mpv-git"], {"base"}), ["intel-media-driver", "mesa"])
            self.assertEqual(pkg.needed_gpu_packages([], [], {"libva", "mesa"}), ["intel-media-driver"])
            self.assertEqual(pkg.needed_gpu_packages([], [], {"ffmpeg"}), [])  # without libva: none
            sel, dep, keep = pkg.compute_closure(["ffmpeg"], {"ffmpeg": ["libva"], "libva": [], "intel-media-driver": ["libva"], "mesa": []},
                                                {"ffmpeg": ["ffmpeg"], "libva": ["libva"], "intel-media-driver": ["intel-media-driver"], "mesa": ["mesa"]})
            self.assertEqual(sel, {"ffmpeg"})
            self.assertEqual(keep, {"ffmpeg", "libva", "intel-media-driver", "mesa"})
            self.assertEqual(dep, {"libva", "intel-media-driver", "mesa"})
        with mock.patch.object(pkg, "needed_gpu_packages", lambda r, a, i=None: ["intel-media-driver"]):
            with mock.patch.object(pkg, "local_packages", lambda db: {"ffmpeg": "1"}):
                with mock.patch.object(pkg, "_missing_targets", lambda h: ([], [])):
                    calls = []
                    with mock.patch.object(pkg, "run_pacman", lambda cmd: calls.append(cmd) or True):
                        self.assertEqual(pkg.install_planned_missing([("host", "missing", "intel-media-driver", "", "GPU package for this machine (gpu-drivers.json)")], {}), 0)
                    self.assertEqual(calls, [["pacman", "-S", "--needed", "--noconfirm", "--asdeps", "intel-media-driver"]])

    def test_vaapi_driver_in_keep_not_pruned_as_orphan(self):
        installed = {
            "ffmpeg": ["libva"],
            "libva": [],
            "libva-nvidia-driver": ["libva"],
            "stale-orphan": [],
        }
        pruned = []
        def fake_pacman(cmd, *, quiet=False):
            args = list(cmd)
            if "-Rns" in args:
                for p in list(installed):
                    if p in args:
                        pruned.append(p)
                        installed.pop(p, None)
            return True
        def fake_check_output(cmd, **kwargs):
            if cmd == ["pacman", "-Qtdq"]:
                return "\n".join(p for p in ("libva-nvidia-driver", "stale-orphan") if p in installed) + "\n"
            return ""
        with mock.patch.object(pkg, "load_manifest", lambda: ["ffmpeg"]), \
             mock.patch.object(pkg, "load_installed_db", lambda: (dict(installed), {n: [n] for n in installed}, {"ffmpeg"})), \
             mock.patch.object(pkg, "gpu_packages", gpu_section("vaapi", ["libva-nvidia-driver"])), \
             mock.patch.object(pkg, "needed_gpu_packages", lambda r, a, i=None: []), \
             mock.patch.object(pkg, "baseline_recipes", lambda: {}), \
             mock.patch.object(pkg, "tracked_recipes", lambda b: {}), \
             mock.patch.object(pkg, "local_recipes", lambda build=False: {}), \
             mock.patch.object(pkg, "local_rebuilds", lambda recipes, installed: []), \
             mock.patch.object(pkg, "run_pacman", fake_pacman), \
             mock.patch.object(pkg.subprocess, "check_output", fake_check_output):
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                rc = pkg.cmd_sync(install=True)
            self.assertEqual(rc, 0)
            self.assertIn("libva-nvidia-driver", installed)
            self.assertNotIn("libva-nvidia-driver", pruned)
            self.assertIn("stale-orphan", pruned)
            sbuf = io.StringIO()
            with contextlib.redirect_stdout(sbuf), \
                 mock.patch.object(pkg.locachy_stack, "local_db_records", lambda db: {k: {"version": "1", "size": 0} for k in installed}):
                self.assertEqual(pkg.cmd_status(machine=True), 0)
            self.assertNotIn("orphan\tlibva-nvidia-driver", sbuf.getvalue())

    def needed(self, satisfied, repo_depends, aur_depends, repo=("repo-program",), aur=("aur-program",)):
        def run(cmd, **kwargs):
            if cmd[:2] == ["pacman", "-T"]:
                return subprocess.CompletedProcess(cmd, 0 if satisfied else 127)
            return subprocess.CompletedProcess(cmd, 0, stdout="Name            : x\nDepends On      : " + repo_depends + "\n")
        with mock.patch.object(pkg.subprocess, "run", run), \
                mock.patch.object(pkg, "aur_info", lambda names, **kw: [{"Name": n, "Depends": aur_depends} for n in names]), \
                mock.patch.object(pkg, "gpu_packages", gpu_section("vulkan", ["vulkan-intel"])):
            return pkg.needed_vulkan_drivers(list(repo), list(aur))

    def test_only_when_needed_and_none_is_installed(self):
        self.assertEqual(self.needed(False, "None", ["gtk3", "vulkan-driver"]), ["vulkan-intel"])
        self.assertEqual(self.needed(False, "glibc\n                  vulkan-driver>=1", [], aur=()), ["vulkan-intel"])
        self.assertEqual(self.needed(True, "None", ["vulkan-driver"]), [])
        self.assertEqual(self.needed(False, "glibc", ["gtk3", "vulkan-icd-loader"]), [])
        self.assertEqual(self.needed(False, "None", [], repo=(), aur=()), [])

    def test_repo_info_and_dependencies_share_the_raw_and_merged_views(self):
        with tempfile.TemporaryDirectory(prefix="pkg-repo-views-", dir=SCRATCH) as tmp:
            raw, merged = Path(tmp) / "raw", Path(tmp) / "merged"
            for view in (raw, merged):
                (view / "sync").mkdir(parents=True)

            def query(argv, **kwargs):
                self.assertEqual(argv[:2], ["pacman", "-Si"])
                self.assertEqual(kwargs["env"]["LC_ALL"], "C")
                qualified = argv[-1] == "extra/demo"
                self.assertEqual(argv[-4:], ["--dbpath", str(raw if qualified else merged), "--", argv[-1]])
                repo = "extra" if qualified else "optimized"
                return subprocess.CompletedProcess(argv, 0, stdout=(
                    f"Repository : {repo}\nVersion : 2\nDescription : demo: description\n"
                    "Depends On : glibc\n               vulkan-driver>=1\nOptional Deps : optional: text\n"
                    "               another: optional description\n"))

            with mock.patch.object(pkg, "CHECK_DB", str(raw)), mock.patch.object(pkg, "MERGED_DB", str(merged)), \
                    mock.patch.object(pkg.subprocess, "run", side_effect=query):
                for name, repo in (("extra/demo", "extra"), ("demo", "optimized")):
                    self.assertEqual(pkg.repo_info(name), (repo, "2", "demo: description"))
                    self.assertEqual(pkg.package_depends([name], []), ["glibc", "vulkan-driver"])

    def test_the_aur_not_answering_leaves_it_to_the_build(self):
        def down(names, **kw):
            raise RuntimeError("the AUR did not answer")
        with mock.patch.object(pkg.subprocess, "run", lambda cmd, **k: subprocess.CompletedProcess(cmd, 127)), \
                mock.patch.object(pkg, "aur_info", down):
            self.assertEqual(pkg.needed_vulkan_drivers([], ["aur-program"]), [])


class CdiRefresh(unittest.TestCase):
    """The compute module's CDI generators: installed and kept for the GPU
    present (gpu-drivers.json, as VA-API's drivers), run as the vendor's own
    refresh runs them, the spec published only once complete."""
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="pkg-cdi-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.table = json.loads((SOURCE / "link/gpu-drivers.json").read_text())
        self.driver = next(iter(self.table["cdi_refresh"]))
        self.unit = self.table["cdi_refresh"][self.driver]
        self.package = self.table["cdi"][self.driver][0]
        # A fixture PCI GPU bound to that driver; no DRM card node.
        self.pci = self.root / "pci"
        dev = self.pci / "0000:01:00.0"
        (dev / "drivers" / self.driver).mkdir(parents=True)
        (dev / "class").write_text("0x030200\n", encoding="utf-8")
        (dev / "driver").symlink_to(dev / "drivers" / self.driver)
        self.drm = self.root / "drm"
        self.drm.mkdir()
        (self.root / "local-db").mkdir()
        observed = pkg.gpu_drivers  # the real reader, over the fixture sysfs only
        for name, value in (("LOCAL_DB", str(self.root / "local-db")),
                            ("module_definitions", lambda: {"compute": {"packages": ["anchor"], "gpu": "cdi"}}),
                            ("gpu_drivers", lambda drm="", pci="": observed(str(self.drm), str(self.pci)))):
            p = mock.patch.object(pkg, name, value)
            p.start()
            self.addCleanup(p.stop)

    def test_the_generators_are_data(self):
        modules = json.loads((SOURCE / "link/modules.json").read_text())
        self.assertEqual(modules["compute"]["gpu"], "cdi")
        self.assertEqual(set(self.table["cdi"]), set(self.table["cdi_refresh"]))
        for driver, unit in self.table["cdi_refresh"].items():
            spec = Path(unit["spec"])
            self.assertEqual(str(spec.parent), "/var/run/cdi", driver)  # CDI's generated-spec directory
            self.assertIn(spec.suffix, (".json", ".yaml"), driver)
            self.assertTrue(all(isinstance(a, str) and a for step in unit["run"] for a in step), driver)
            self.assertIn("--output={output}", unit["run"][-1], driver)
            self.assertGreaterEqual(unit["attempts"], 1)
            self.assertGreater(unit["timeout_seconds"], 0)
        # No generator, package or spec of one vendor in the code that runs them.
        code = (SOURCE / "link/locachy-pkg").read_text() + (SOURCE / "link/compute-client").read_text()
        for driver, unit in self.table["cdi_refresh"].items():
            names = {step[0].lstrip("-") for step in unit["run"] if step[0].lstrip("-") != "sh"} | set(self.table["cdi"][driver])
            for name in names | {Path(unit["spec"]).name}:
                self.assertNotIn(name, code)

    def test_installed_and_kept_only_with_the_module_declared(self):
        self.assertEqual(pkg.module_gpu_packages(["base", "anchor"]), [self.package])
        self.assertEqual(pkg.module_gpu_packages(["base"]), [])
        manifest = self.root / "packages"
        manifest.write_text("base\nanchor\n", encoding="utf-8")
        with mock.patch.object(pkg, "MANIFEST", str(manifest)), \
                mock.patch.object(pkg, "gpu_packages", gpu_section("vaapi", [])):
            self.assertEqual(pkg.needed_gpu_packages([], [], {"base", "anchor"}), [self.package])
            self.assertEqual(pkg.needed_gpu_packages([], [], {"base", "anchor", self.package}), [])
            manifest.write_text("base\n", encoding="utf-8")
            self.assertEqual(pkg.needed_gpu_packages([], [], {"base"}), [])
        packages = {"base": [], "anchor": [], self.package: []}
        provides = {n: [n] for n in packages}
        self.assertIn(self.package, pkg.compute_closure(["base", "anchor"], packages, provides)[2])
        self.assertNotIn(self.package, pkg.compute_closure(["base"], packages, provides)[2])

    def test_dkms_keeps_the_headers_of_every_declared_kernel(self):
        """After another kernel is selected, the one still running keeps its headers, or DKMS's
        pacman hook takes its modules with them; without DKMS none is kept."""
        kernel = HEADERS.removesuffix("-headers")
        rc = self.root / "rc.conf"
        rc.write_text('boot_kernel="linux-lts"\n', encoding="utf-8")
        leaves = ["base", kernel, "linux-lts", "driver-dkms"]
        kept = {HEADERS, "linux-lts-headers"}
        packages = {**{n: [] for n in (*leaves, *kept, "dkms", "linux-zen-headers")}, "driver-dkms": ["dkms"]}
        provides = {n: [n] for n in packages}
        with mock.patch.object(pkg, "RC_CONF", str(rc)), mock.patch.object(pkg, "module_definitions", dict):
            self.assertEqual(pkg.compute_closure(leaves, packages, provides)[2], {*leaves, *kept, "dkms"})
            self.assertEqual(pkg.compute_closure(leaves, packages, None, roots_only=True), {*leaves, *kept})
            leaves.remove("driver-dkms")
            self.assertEqual(pkg.compute_closure(leaves, packages, provides)[2], set(leaves))

    def test_machine_module_packages_dkms_headers_and_aur_seds(self):
        rc = self.root / "rc.conf"
        rc.write_text('machine="gpd-pocket-3"\n', encoding="utf-8")
        manifest = self.root / "packages"
        manifest.write_text("base\nfprintd\n", encoding="utf-8")
        real_modules = json.loads((SOURCE / "link/modules.json").read_text(encoding="utf-8"))
        with mock.patch.object(pkg, "RC_CONF", str(rc)), \
                mock.patch.object(pkg, "MACHINES_DIR", str(SOURCE / "machines")), \
                mock.patch.object(pkg, "MANIFEST", str(manifest)), \
                mock.patch.object(pkg, "module_definitions", lambda: real_modules):
            self.assertEqual(pkg.machine_module_packages(["base", "fprintd"]),
                             ["focaltech-spi-dkms", "libfprint-ftexx00"])
            self.assertEqual(pkg.machine_module_packages(["base"]), [])
            # Closure keeps machine-module packages, dkms, and active-kernel headers while fprintd is declared.
            packages = {
                "base": [], "fprintd": ["libfprint"], "focaltech-spi-dkms": ["dkms"],
                "libfprint-ftexx00": ["focaltech-spi-dkms"], "dkms": [], HEADERS: [],
            }
            provides = {n: [n] for n in packages}
            provides["libfprint"] = ["libfprint-ftexx00"]
            keep_on = pkg.compute_closure(["base", "fprintd"], packages, provides)[2]
            self.assertEqual(keep_on, set(packages))
            keep_off = pkg.compute_closure(["base"], packages, provides)[2]
            self.assertEqual(keep_off, {"base"})
            # Turning fingerprint unlock off drops the stock libfprint as well.
            stock = {"base": [], "fprintd": ["libfprint"], "libfprint": []}
            self.assertEqual(pkg.compute_closure(["base"], stock, {n: [n] for n in stock})[2], {"base"})
            # needed_dkms_headers picks active kernel headers for *-dkms installs only when available & missing.
            with mock.patch.object(pkg.subprocess, "run", lambda cmd, **kw: types.SimpleNamespace(returncode=0)):
                self.assertEqual(pkg.needed_dkms_headers([], ["focaltech-spi-dkms"], {"base"}),
                                 [HEADERS])
                self.assertEqual(pkg.needed_dkms_headers([], ["focaltech-spi-dkms"], {HEADERS}), [])
                self.assertEqual(pkg.needed_dkms_headers(["fprintd"], ["other-aur"], {"base"}), [])
            # install_planned_missing installs missing machine-profile packages through install_missing.
            installed_calls = []
            with mock.patch.object(pkg, "local_packages", lambda db: {"base": "1", "fprintd": "1"}), \
                    mock.patch.object(pkg, "needed_gpu_packages", lambda r, a, i=None: []), \
                    mock.patch.object(pkg, "install_missing", lambda m, t, i: installed_calls.append(list(m)) or 0):
                rows = [("host", "missing", p, "", "machine profile package")
                        for p in ("focaltech-spi-dkms", "libfprint-ftexx00")]
                self.assertEqual(pkg.install_planned_missing(rows, {}), 0)
            self.assertEqual(installed_calls, [["focaltech-spi-dkms", "libfprint-ftexx00"]])

        # Both AUR sed patches apply cleanly without hardcoding pkgver or checksums.
        ft_pkgbuild = self.root / "libfprint-ftexx00.PKGBUILD"
        ft_pkgbuild.write_text(
            "pkgname=libfprint-ftexx00\npkgver=1.94.4_20250112\nmakedepends=('tar')\n"
            "prepare() {\n  tar -xf data.tar.*\n  # Create systemd override file\n  cat << 'EOF' > override.conf\n"
            "[Service]\nEOF\n}\n"
            "package() {\n  cd \"$srcdir\"\n  # Install systemd override file\n  install -Dm644 override.conf \\\n"
            "    \"${pkgdir}/etc/systemd/system/fprintd.service.d/override.conf\"\n}\n",
            encoding="utf-8",
        )
        patched_ft = subprocess.run(["sed", "-f", str(SOURCE / "aur-patches/libfprint-ftexx00.sed"), str(ft_pkgbuild)],
                                    check=True, capture_output=True, text=True).stdout
        self.assertIn("makedepends=('tar' 'patchelf')", patched_ft)
        self.assertIn("patchelf --clear-symbol-version", patched_ft)
        self.assertNotIn("override.conf", patched_ft)
        self.assertEqual(subprocess.run(["bash", "-n"], input=patched_ft, text=True, capture_output=True).returncode, 0)

        spi_pkgbuild = self.root / "focaltech-spi-dkms.PKGBUILD"
        spi_pkgbuild.write_text("pkgname=focaltech-spi-dkms\ndepends=('dkms' 'linux-headers')\n", encoding="utf-8")
        patched_spi = subprocess.run(["sed", "-f", str(SOURCE / "aur-patches/focaltech-spi-dkms.sed"), str(spi_pkgbuild)],
                                     check=True, capture_output=True, text=True).stdout
        self.assertEqual(patched_spi, "pkgname=focaltech-spi-dkms\ndepends=('dkms')\n")
        self.assertEqual(subprocess.run(["bash", "-n"], input=patched_spi, text=True, capture_output=True).returncode, 0)

    def refresh(self, check=0, generate="printf 'cdiVersion: fixture\\n' >\"${2#--output=}\"", timeout=30,
                host=True, programs=("fixture-cdi-check", "fixture-cdi-gen")):
        """refresh_cdi over the fixture GPU with fixture generators (each logs
        its arguments and the environment file's value): (result, stderr, log)."""
        bin_dir = self.root / "bin"
        bin_dir.mkdir(exist_ok=True)
        log = self.root / "log"
        bodies = {"fixture-cdi-check": f"exit {check}",
                  "fixture-cdi-gen": f"case $1 in nodes) exit 1 ;; generate) {generate} ;; esac"}
        for name in programs:
            script = bin_dir / name
            script.write_text(f"#!/bin/sh\nprintf '%s %s|%s\\n' {name} \"$*\" \"${{CDI_FIXTURE-}}\" >>'{log}'\n"
                              + bodies[name] + "\n", encoding="utf-8")
            script.chmod(0o755)
        env_file = self.root / "refresh.env"
        env_file.write_text('# the vendor\'s file\nCDI_FIXTURE="from-env-file"\n', encoding="utf-8")
        self.spec = self.root / "cdi" / "gpu.yaml"
        table = {"cdi": {self.driver: ["fixture-package"]},
                 "cdi_refresh": {self.driver: {"spec": str(self.spec), "environment_file": str(env_file),
                                               "run": [["fixture-cdi-check"], ["-fixture-cdi-gen", "nodes"],
                                                       ["fixture-cdi-gen", "generate", "--output={output}"]],
                                               "attempts": 3, "retry_seconds": 0, "timeout_seconds": timeout}}}
        err = io.StringIO()
        with mock.patch.object(pkg, "gpu_driver_table", lambda: table), \
                mock.patch.object(pkg, "on_host_root", lambda: host), \
                mock.patch.dict(os.environ, {"PATH": f"{bin_dir}{os.pathsep}{os.environ.get('PATH', '/usr/bin:/bin')}"}), \
                contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
            result = pkg.refresh_cdi(str(self.drm), str(self.pci))
        return result, err.getvalue(), log.read_text().splitlines() if log.exists() else []

    def test_steps_in_order_then_the_spec_published_whole(self):
        made, err, log = self.refresh()
        self.assertTrue(made, err)
        self.assertEqual([line.split("|")[0].split(" ", 2)[:2] for line in log],
                         [["fixture-cdi-check", ""], ["fixture-cdi-gen", "nodes"], ["fixture-cdi-gen", "generate"]])
        self.assertTrue(all(line.endswith("|from-env-file") for line in log), log)
        private = log[-1].split("--output=", 1)[1].split("|")[0]
        self.assertNotEqual(Path(private).parent, self.spec.parent)  # written aside first
        self.assertFalse(Path(private).exists())
        self.assertEqual(self.spec.read_text(), "cdiVersion: fixture\n")
        self.assertEqual(self.spec.stat().st_mode & 0o777, 0o644)
        self.assertEqual(sorted(p.name for p in self.spec.parent.iterdir()), ["gpu.yaml", "gpu.yaml.lock"])

    def test_a_failure_is_retried_said_and_leaves_the_old_spec(self):
        self.spec = self.root / "cdi" / "gpu.yaml"
        self.spec.parent.mkdir()
        self.spec.write_text("old\n")
        made, err, log = self.refresh(check=1)
        self.assertFalse(made)
        self.assertEqual(log, ["fixture-cdi-check |from-env-file"] * 3)
        self.assertIn("fixture-cdi-check failed", err)
        self.assertIn("attempt 3 of 3", err)
        self.assertEqual(self.spec.read_text(), "old\n")
        made, err, _ = self.refresh(generate="exit 0")  # success without a spec
        self.assertFalse(made)
        self.assertIn(str(self.spec), err)
        self.assertEqual(self.spec.read_text(), "old\n")

    def test_a_hung_generator_is_stopped_at_the_time_limit(self):
        started = time.monotonic()
        made, err, _ = self.refresh(generate="exec sleep 30", timeout=1)
        self.assertFalse(made)
        self.assertLess(time.monotonic() - started, 15)
        self.assertIn("not done within 1 s", err)
        self.assertFalse((self.root / "cdi" / "gpu.yaml").exists())

    def test_a_missing_generator_is_said_with_its_package(self):
        made, err, log = self.refresh(programs=("fixture-cdi-check",))
        self.assertFalse(made)
        self.assertEqual(log, [])
        self.assertIn("fixture-cdi-gen is not installed", err)
        self.assertIn("fixture-package", err)
        self.assertIn("locachy-pkg sync", err)

    def test_only_on_the_host(self):
        made, _, log = self.refresh(host=False)
        self.assertTrue(made)
        self.assertEqual(log, [])
        self.assertFalse((self.root / "cdi").exists())

    def test_every_transaction_refreshes_while_the_compute_service_is_on(self):
        jobs = types.SimpleNamespace(execution_mode=lambda: "job", pacman_ancestor=lambda: True)
        for rc, wanted in (({"service_compute": "/usr/local/lib/locachy/compute-client"}, 1), ({}, 0)):
            calls = []
            with mock.patch.object(pkg, "helper_module", lambda name: jobs), \
                    mock.patch.object(pkg, "read_conf", lambda path: rc), \
                    mock.patch.object(pkg, "refresh_cdi", lambda: calls.append("cdi")), \
                    mock.patch.object(pkg, "rebuild_locachy", lambda force=False: calls.append("build") or True), \
                    mock.patch.object(pkg.sys, "argv", ["locachy-pkg", "rebuild"]):
                with self.assertRaises(SystemExit) as done:
                    pkg.main()
            self.assertEqual(done.exception.code, 0)
            self.assertEqual(calls, ["cdi"] * wanted + ["build"])
        # And when the compute service starts: before it serves, after the namespace wait.
        client = (SOURCE / "link/compute-client").read_text()
        refresh = client.index('"$PKG_BIN" cdi-refresh')
        self.assertLess(client.index('locachy_wait_netns "$NS"'), refresh)
        self.assertLess(refresh, client.index("exec nsenter"))

    def test_a_failed_refresh_never_stops_the_build(self):
        jobs = types.SimpleNamespace(execution_mode=lambda: "job", pacman_ancestor=lambda: True)
        for error in (RuntimeError("gpu-drivers.json is missing"), KeyError("run")):
            calls, err = [], io.StringIO()
            def broken():
                raise error
            with mock.patch.object(pkg, "helper_module", lambda name: jobs), \
                    mock.patch.object(pkg, "read_conf", lambda path: {"service_compute": "on"}), \
                    mock.patch.object(pkg, "refresh_cdi", broken), \
                    mock.patch.object(pkg, "rebuild_locachy", lambda force=False: calls.append("build") or True), \
                    mock.patch.object(pkg.sys, "argv", ["locachy-pkg", "rebuild"]), \
                    contextlib.redirect_stderr(err):
                with self.assertRaises(SystemExit) as done:
                    pkg.main()
            self.assertEqual(done.exception.code, 0)
            self.assertEqual(calls, ["build"])
            self.assertIn("CDI specs not made again: " + type(error).__name__, err.getvalue())

    def test_the_installed_tool_reads_the_copy_make_installs(self):
        make = (SOURCE / "make.sh").read_text()
        self.assertIn(f'gpu-drivers.json:{pkg.GPU_DRIVERS_INSTALLED}', make)
        installed = self.root / "share/gpu-drivers.json"
        installed.parent.mkdir()
        installed.write_text('{"vaapi": {}}', encoding="utf-8")
        pkg.gpu_driver_table.cache_clear()  # read once per process: read again here, and after
        self.addCleanup(pkg.gpu_driver_table.cache_clear)
        with mock.patch.object(pkg, "__file__", str(self.root / "bin/locachy-pkg")), \
                mock.patch.object(pkg, "GPU_DRIVERS_INSTALLED", str(installed)), \
                mock.patch.object(pkg, "SRC", str(self.root / "no-source")):
            self.assertEqual(pkg.gpu_driver_table(), {"vaapi": {}})
        installed.unlink()
        pkg.gpu_driver_table.cache_clear()
        with mock.patch.object(pkg, "__file__", str(self.root / "bin/locachy-pkg")), \
                mock.patch.object(pkg, "GPU_DRIVERS_INSTALLED", str(installed)), \
                mock.patch.object(pkg, "SRC", str(self.root / "no-source")):
            with self.assertRaisesRegex(RuntimeError, "gpu-drivers.json is missing"):
                pkg.gpu_driver_table()


class Manifest(unittest.TestCase):
    """install and remove on a real manifest file; sync itself is doubled."""
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="pkg-manifest-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.manifest = Path(self.tmp.name) / "packages"
        self.manifest.write_text("# leaves\nbase\n")
        self.synced = []
        load = pkg.load_manifest  # its default path is bound at definition time
        self.unknown = []
        for name, value in (("MANIFEST", str(self.manifest)), ("load_manifest", lambda path=None: load(str(self.manifest))),
                            ("cmd_sync", lambda **how: self.synced.append(load(str(self.manifest))) or 0),
                            ("unknown_packages", lambda names: [n for n in names if n in self.unknown])):
            p = mock.patch.object(pkg, name, value)
            p.start()
            self.addCleanup(p.stop)
        self.load = load

    def call(self, function, names):
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()) as err:
            return function(names), err.getvalue()

    def test_names_typed_together_are_separate_leaves(self):
        self.assertEqual(self.call(pkg.cmd_install, ["libraw chmlib"])[0], 0)
        self.assertEqual(self.manifest.read_text(), "# leaves\nbase\nlibraw\nchmlib\n")
        self.assertEqual(self.synced, [["base", "chmlib", "libraw"]])

    def test_an_invalid_name_writes_nothing(self):
        for names in (["libraw -rf"], ["good", "bad/name"], [".hidden"], ["a;b"]):
            status, err = self.call(pkg.cmd_install, names)
            self.assertEqual(status, 1, names)
            self.assertIn("not a package name", err)
        self.assertEqual(self.manifest.read_text(), "# leaves\nbase\n")
        self.assertEqual(self.synced, [])

    def test_a_name_nothing_has_writes_nothing(self):
        self.unknown = ["xorg-host"]
        status, err = self.call(pkg.cmd_install, ["libraw xorg-host"])
        self.assertEqual(status, 1)
        self.assertIn("no repository or the AUR has xorg-host; nothing registered", err)
        self.assertEqual(self.manifest.read_text(), "# leaves\nbase\n")
        self.assertEqual(self.synced, [])

    def test_a_failed_lookup_does_not_register_or_sync(self):
        with mock.patch.object(pkg, "unknown_packages", side_effect=RuntimeError("the AUR did not answer")):
            status, err = self.call(pkg.cmd_install, ["libraw chmlib"])
        self.assertEqual(status, 1)
        self.assertIn("nothing registered", err)
        self.assertEqual(self.manifest.read_text(), "# leaves\nbase\n")
        self.assertEqual(self.synced, [])

    def test_a_line_with_several_names_reads_as_each_and_loses_only_the_removed(self):
        self.manifest.write_text("# leaves\nbase\nlibraw chmlib  # typed together\n")
        self.assertEqual(self.load(str(self.manifest)), ["base", "chmlib", "libraw"])
        with mock.patch.object(pkg, "machine_module_packages", return_value=["base", "fixture-driver"]):
            self.assertEqual(pkg._missing_targets({"base": "1", "libraw": "1"}), (["chmlib"], ["fixture-driver"]))
        self.assertEqual(self.call(pkg.cmd_remove, ["libraw"])[0], 0)
        self.assertEqual(self.load(str(self.manifest)), ["base", "chmlib"])
        self.assertIn("# typed together\nchmlib\n", self.manifest.read_text())
        self.assertEqual(self.call(pkg.cmd_remove, ["chmlib"])[0], 0)
        self.assertEqual(self.load(str(self.manifest)), ["base"])
        self.manifest.write_text("# leaves\nbase\nlibraw chmlib  # typed together\n")
        repos_loader = importlib.machinery.SourceFileLoader("repos_for_sync", str(SOURCE / "link/locachy-repos"))
        repos_mod = importlib.util.module_from_spec(
            importlib.util.spec_from_loader(repos_loader.name, repos_loader))
        repos_loader.exec_module(repos_mod)
        with mock.patch.object(repos_mod, "MANIFEST", str(self.manifest)):
            self.assertEqual(repos_mod.declared(), ["base", "libraw", "chmlib"])


class RequirementRemoval(unittest.TestCase):
    """Removing Chinese Pinyin leaves no pending download of what it alone
    required: the CJK fonts' module, declared by an update as ime-zh's
    requirement (declare-packages) and not installed, is unregistered with it;
    installed, or chosen on its own, it stays. The next update declares it
    again only with Pinyin. modules.json and declare-packages are the tree's."""
    PINYIN = ["rime-frost-git", "rime-pinyin-simp", "rime-wanxiang-gram-zh-hans"]

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="pkg-requirement-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.manifest = self.root / "packages"
        self.record = self.root / "declared-packages.json"
        self.manifest.write_text("# leaves\nbase\nlibrime\nwords\n" + "".join(p + "\n" for p in self.PINYIN))
        self.installed = {"base", "librime", "words", *self.PINYIN}
        self.synced = []
        load = pkg.load_manifest  # its default path is bound at definition time
        self.load = lambda: load(str(self.manifest))
        loader = importlib.machinery.SourceFileLoader("declare_for_sync", str(SOURCE / "link/declare-packages"))
        self.declare = importlib.util.module_from_spec(importlib.util.spec_from_loader(loader.name, loader))
        loader.exec_module(self.declare)
        for module, name, value in (
                (pkg, "SRC", str(SOURCE)), (pkg, "MANIFEST", str(self.manifest)), (pkg, "load_manifest", lambda path=None: self.load()),
                (pkg, "cmd_sync", lambda **how: self.synced.append(how) or 0),
                (pkg, "unknown_packages", lambda names: []),
                (pkg, "load_installed_db", lambda db=None: ({n: [] for n in self.installed}, {}, set(self.installed))),
                (self.declare, "fontconfig_has", lambda lang: False)):
            p = mock.patch.object(module, name, value)
            p.start()
            self.addCleanup(p.stop)

    def update(self, record_requires=True):
        """An update's declare-packages run; without record_requires, the one
        that first saw ime-zh's requirements (its record from before them)."""
        current = self.declare.definitions(SOURCE)
        if not record_requires:
            current = {k: v for k, v in current.items() if k != "requires"}
        if not self.record.exists() or not record_requires:
            self.record.write_text(json.dumps(current))
        with contextlib.redirect_stdout(io.StringIO()):
            return self.declare.declare(str(SOURCE), str(self.manifest), str(self.record))

    def call(self, function, names):
        with contextlib.redirect_stdout(io.StringIO()) as out, contextlib.redirect_stderr(io.StringIO()):
            return function(names), out.getvalue()

    def test_declared_not_installed_fonts_go_with_pinyin(self):
        groups = self.update(record_requires=False)
        self.assertEqual(groups, [("module cjk-fonts (required by ime-zh)", ["noto-fonts-cjk"])])
        self.assertIn("noto-fonts-cjk", self.load())
        status, out = self.call(pkg.cmd_remove, [" ".join(self.PINYIN)])
        self.assertEqual(status, 0)
        self.assertEqual(self.load(), ["base", "librime", "words"])  # Rime (installed) stays
        self.assertEqual(self.synced, [{"install": False}])  # nothing installed
        self.assertIn("Unregistering module cjk-fonts", out)
        # The next update, and its sync: no CJK fonts while Pinyin is absent.
        self.assertEqual(self.update(), [])
        self.assertNotIn("noto-fonts-cjk", self.load())

    def test_installed_fonts_stay(self):
        self.update(record_requires=False)
        self.installed.add("noto-fonts-cjk")
        self.assertEqual(self.call(pkg.cmd_remove, [" ".join(self.PINYIN)])[0], 0)
        self.assertIn("noto-fonts-cjk", self.load())

    def test_fonts_chosen_on_their_own_stay(self):
        # A settings row's install after the update declared it as a requirement.
        self.update(record_requires=False)
        self.assertEqual(self.call(pkg.cmd_install, ["noto-fonts-cjk"])[0], 0)
        self.assertNotIn("(required by ime-zh)\nnoto-fonts-cjk\nnoto-fonts-cjk", self.manifest.read_text())
        self.assertEqual(self.call(pkg.cmd_remove, [" ".join(self.PINYIN)])[0], 0)
        self.assertIn("noto-fonts-cjk", self.load())
        # Declared on its own from the start (the installer's list, a plain line).
        self.manifest.write_text("# leaves\nbase\nnoto-fonts-cjk\nlibrime\nwords\n" +
                                 "".join(p + "\n" for p in self.PINYIN))
        self.assertEqual(self.call(pkg.cmd_remove, [" ".join(self.PINYIN)])[0], 0)
        self.assertIn("noto-fonts-cjk", self.load())

    def test_a_user_install_after_a_requirement_group_is_its_own(self):
        self.update(record_requires=False)
        self.assertEqual(self.call(pkg.cmd_install, ["tor"])[0], 0)
        self.assertTrue(self.manifest.read_text().endswith("noto-fonts-cjk\n\ntor\n"))
        self.assertEqual(pkg.required_only(self.manifest.read_text().splitlines(keepends=True)), {"noto-fonts-cjk"})


class Lookup(unittest.TestCase):
    """Where a name to declare is looked up: local recipes, then the
    repositories (pacman -Sp), then the AUR for what is left."""
    def test_local_then_repositories_then_the_aur(self):
        asked = []
        def run(cmd, **kwargs):
            asked.append(cmd[-1])
            return subprocess.CompletedProcess(cmd, 0 if cmd[-1] == "libraw" else 1)
        with mock.patch.object(pkg, "local_names", lambda: {"labwc-locachy"}), \
                mock.patch.object(pkg.subprocess, "run", run), \
                mock.patch.object(pkg, "aur_info", return_value={"bluetui": ("1", "")}) as lookup:
            self.assertEqual(pkg.unknown_packages(["labwc-locachy", "libraw", "bluetui", "xorg-host"]), ["xorg-host"])
        self.assertEqual(asked, ["libraw", "bluetui", "xorg-host"])
        lookup.assert_called_once_with(["bluetui", "xorg-host"])

    def test_the_aur_not_answering_is_an_error_not_a_yes(self):
        def down(names):
            raise RuntimeError("the AUR did not answer")
        with mock.patch.object(pkg, "local_names", lambda: set()), \
                mock.patch.object(pkg.subprocess, "run", lambda cmd, **k: subprocess.CompletedProcess(cmd, 1)), \
                mock.patch.object(pkg, "aur_info", down):
            with self.assertRaises(RuntimeError):
                pkg.unknown_packages(["xorg-host"])


class BoardKernel(unittest.TestCase):
    """A machine whose profile names the board's own kernel and a driver package. The kernel has no headers and is
    in no repository of the host; package files are real, pacman and the refresh are doubles, the AUR is never asked."""
    BOARD = pkg.lsys.BOARD_KERNEL

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="pkg-board-", dir=SCRATCH)
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.layer = self.root / "board"
        self.layer.mkdir()
        (self.root / "packages").write_text("base\n", encoding="utf-8")
        (self.root / "rc.conf").write_text('machine="acme"\n', encoding="utf-8")
        (self.root / "machines").mkdir()
        (self.root / "machines/acme.conf").write_text(
            f'boot_kernel="{self.BOARD}"\ndriver_packages="acme-uart"\n', encoding="utf-8")
        (self.root / "built-host").write_text("host-hash\n", encoding="utf-8")
        self.installed, self.calls, self.answer = {"base": []}, [], ""
        doubles = dict(
            MANIFEST=str(self.root / "packages"), RC_CONF=str(self.root / "rc.conf"), MACHINES_DIR=str(self.root / "machines"),
            LOCAL_DB=str(self.root / "local"), BUILDER_DIR=str(self.root / "builder"), BUILT_HOST_FILE=str(self.root / "built-host"),
            load_manifest=lambda path=None: ["base"], module_definitions=dict,
            load_installed_db=lambda: (dict(self.installed), {n: [n] for n in self.installed}, {"base"}),
            local_packages=lambda db=None: {n: "7.3.7-1" for n in self.installed}, baseline_recipes=dict,
            local_recipes=lambda build=True: {}, tracked_recipes=lambda recipes: {}, local_names=lambda recipes=None: set(),
            local_rebuilds=lambda *args: [], recipe_outputs=lambda recipes=None: {}, containers=list, pacman_names=lambda *args: [],
            needed_vulkan_drivers=lambda *args: [], needed_gpu_packages=lambda *args: [], apps_rows=lambda *args: [],
            transaction_closure=lambda names, *, resolve=False: set(names) <= {"dkms", "apk-tools"}, source_state=lambda: "rebuild",
            run_pacman=self.pacman, run=lambda cmd, **how: self.fail(f"a build was started: {cmd}"),
            plan_inputs=lambda: self.calls.append("inputs") or {}, recorded_source_commit=str, host_hash=lambda: "host-hash",
            repo_updates=lambda: self.calls.append("databases") or ([], dict.fromkeys(("base", "dkms", "apk-tools"), "7.3.7-1")))
        self.keys = self.root / "board-keys"
        self.keys.mkdir()
        (self.keys / "accepted.rsa.pub").touch()
        for module, values in ((pkg, doubles), (pkg.lsys, {"BOARD_LAYER": str(self.layer)}),
                               (pkg.shutil, {"which": lambda name: "/usr/bin/" + name}),
                               (locachy_board, {"KEYS_DIR": self.keys, "refresh": self.refresh}),
                               (locachy_aur, {"rpc_info": lambda names, **how: self.assertEqual(list(names), []) or []})):
            for name, value in values.items():
                patch = mock.patch.object(module, name, value)
                patch.start()
                self.addCleanup(patch.stop)

    def package(self, version):
        (self.root / ".PKGINFO").write_text(f"pkgname = {self.BOARD}\npkgver = {version}\n", encoding="utf-8")
        path = self.layer / f"{self.BOARD}-{version}-aarch64.pkg.tar.zst"
        subprocess.run(["bsdtar", "-acf", str(path), "-C", str(self.root), ".PKGINFO"], check=True)
        return path

    def refresh(self):
        self.calls.append("refresh")
        if isinstance(self.answer, Exception):
            raise self.answer
        return self.answer

    def pacman(self, command, *, quiet=False):
        self.calls.append(command)
        self.installed.update({self.BOARD: []} if "-U" in command else {n: [] for n in ("dkms", "apk-tools") if n in command})
        return True

    def sync(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            return pkg.cmd_sync(), out.getvalue()

    def plan(self):
        self.calls.clear()
        with contextlib.redirect_stderr(io.StringIO()), mock.patch.object(pkg, "source_state", lambda: "ready"):
            return pkg.plan(check_source=False)

    def test_kernel_conflicts_use_wrapped_sync_metadata(self):
        names = ("linux-current", "linux-conflicts", "linux-provides", "linux-free")
        listing = "".join(f"{repo} {name} 1-1\n{repo} {name}-headers 1-1\n"
                          for repo in ("optimized", "core") for name in names)
        info = "\n".join((
            "Name : linux-current\nProvides : something\n           core-kernel=1\nConflicts With : reserved\n",
            "Name : linux-conflicts\nConflicts With : something-else\n                 core-kernel\n",
            "Name : linux-provides\nProvides : another\n           reserved=1\n",
            "Name : linux-free\nProvides : None\nConflicts With : None\n",
        ))
        with mock.patch.object(pkg, "selected_kernel", return_value="linux-current"), \
                mock.patch.object(pkg.lsys, "board_aliases", return_value=[]), \
                mock.patch.object(pkg.lsys, "run_english", side_effect=[
                    subprocess.CompletedProcess([], 0, stdout=listing), subprocess.CompletedProcess([], 0, stdout=info),
                ]) as query:
            self.assertEqual(pkg.kernel_packages(), {"linux-current": ("optimized", True), "linux-free": ("optimized", True)})
        self.assertEqual(query.call_args_list, [
            mock.call(["pacman", "-Sl"], timeout=20, check=True),
            mock.call(["pacman", "-Si", "--", *sorted(names)], timeout=20, check=True),
        ])

    def test_sync_installs_the_profiles_kernel_and_keeps_it(self):
        """The newest of the layer's files; its headers, which nothing has, are asked for nowhere."""
        self.package("7.3.7-2")
        newest = self.package("7.3.10-1")
        status, out = self.sync()
        self.assertEqual(status, 0, out)
        self.assertEqual(self.calls, ["refresh", ["pacman", "-U", "--needed", "--noconfirm", *OWN, str(newest)],
                                      ["pacman", "-S", "--needed", "--noconfirm", *OWN, "apk-tools", "dkms"]])
        self.calls.clear()
        status, out = self.sync()  # neither installed again nor purged as undeclared
        self.assertEqual((status, self.calls), (0, []), out)
        self.assertIn(self.BOARD, pkg.compute_closure(["base"], self.installed, None, roots_only=True))

    def test_sync_stops_for_the_key_before_it_installs_anything(self):
        (self.keys / "accepted.rsa.pub").unlink()
        status, out = self.sync()
        self.assertEqual((status, self.calls), (pkg.KEYS_REFUSED, []), out)
        self.assertIn(f"Source key to trust: {self.BOARD} {locachy_board.offered_key().fingerprint.upper()}\n", out)
        self.assertEqual(self.installed, {"base": []})

    def test_check_refreshes_the_layer_first_and_shows_what_the_profile_needs(self):
        rows = self.plan()
        self.assertEqual(self.calls, ["refresh", "inputs", "databases"])
        self.assertIn(("host", "missing", self.BOARD, "", "machine profile package"), rows)
        self.assertNotIn(self.BOARD + "-headers", [row[2] for row in rows])

    def test_a_note_is_no_change_of_the_host(self):
        """Installed, its layer gone from the databases: the AUR is not asked for its name, nothing is to be done."""
        self.installed.update({self.BOARD: [], "dkms": [], "apk-tools": []})
        key = locachy_board.offered_key()
        for answer, text in (("the mirror did not answer;\nthe installed kernel stays", "the mirror did not answer; the installed"),
                             (locachy_board.BoardError("no kernel for this board"), "no kernel for this board"),
                             (key, "its key is not trusted yet")):
            with self.subTest(text=text):
                self.answer = answer
                rows = self.plan()
                self.assertEqual([row[:2] for row in rows], [("host", "note")], rows)
                self.assertTrue(rows[0][2].startswith(self.BOARD + ": ") and text in rows[0][2], rows)
                self.assertEqual(pkg.targets_of(rows), [])
        self.assertLess(len(rows[0][2]), 200)  # packages.c keeps no more of it

    def test_a_machine_without_it_never_asks_for_it(self):
        (self.root / "rc.conf").write_text("", encoding="utf-8")
        self.assertEqual(self.plan(), [])
        self.assertEqual(self.calls, ["inputs", "databases"])


class JobRoute(unittest.TestCase):
    """Online, every host mutation is a fixed system job; nothing changes the
    host in the calling process, and forms without a job are refused."""

    def route(self, argv, euid=0):
        calls = []
        jobs = types.SimpleNamespace(
            execution_mode=lambda: "queue",
            submit=lambda kind, args=(), secret=None, wait=True, startup_wait=0: calls.append((kind, list(args), wait)) or 0)
        with mock.patch.object(pkg, "helper_module", lambda name: jobs), \
                mock.patch.object(pkg.os, "geteuid", lambda: euid), \
                mock.patch.object(pkg.state, "hold_domain", side_effect=AssertionError("took the domain in the caller")), \
                mock.patch.object(sys, "argv", ["locachy-pkg"] + argv), \
                contextlib.redirect_stdout(io.StringIO()), self.assertRaises(SystemExit) as end:
            pkg.main()
        return end.exception.code, calls

    def test_each_mutation_is_its_fixed_job_and_waits_for_it(self):
        for argv, job in ((["install", "gimp"], ("pkg-install", ["gimp"])),
                          (["add", "gimp"], ("pkg-install", ["gimp"])),
                          (["remove", "gimp"], ("pkg-remove", ["gimp"])),
                          (["uninstall", "gimp"], ("pkg-remove", ["gimp"])),
                          (["sync"], ("pkg-sync", [])),
                          (["plan"], ("pkg-plan", [])),
                          (["apply", "host"], ("pkg-apply", ["host"])),
                          (["kernel", "select", "linux-lts"], ("kernel-select", ["linux-lts"])),
                          (["kernel", "headers", "on"], ("kernel-headers", ["on"]))):
            with self.subTest(argv=argv):
                code, calls = self.route(argv)
                self.assertEqual(code, 0)
                self.assertEqual(calls, [job + (True,)])

    def test_forms_without_a_job_and_non_root_change_nothing(self):
        for argv in (["sync", "--first-install"], ["apply", "--after-source"], ["source-built", "/x"]):
            with self.subTest(argv=argv):
                code, calls = self.route(argv)
                self.assertNotIn(code, (0, None))
                self.assertEqual(calls, [])
        code, calls = self.route(["install", "gimp"], euid=1000)
        self.assertIn("must run as root", str(code))
        self.assertEqual(calls, [])


class DomainInheritance(unittest.TestCase):
    """A nested locachy-pkg reuses the domain its job holds through the
    inherited open file description; an independent process is refused."""

    CHILD = ("import sys; sys.path.insert(0, sys.argv[1]);"
             "from locachy_transaction import route_domain;"
             "route_domain(None, None, path=sys.argv[2], mode=sys.argv[3]); print('domain held')")

    @unittest.skipUnless(os.path.isdir("/proc/self/fd"), "the inherited descriptor is found through /proc")
    def test_the_builder_drops_an_inherited_domain_before_it_starts_anything(self):
        text = (SOURCE / "link/locachy-build").read_text()
        start = text.index("for fdpath in /proc/self/fd/*; do")
        loop = text[start:text.index("done\n", start) + len("done\n")]
        with tempfile.TemporaryDirectory(prefix="build-domain-", dir=SCRATCH) as tmp:
            lock = os.path.join(tmp, "pkg.lock")
            holder = os.open(lock, os.O_RDWR | os.O_CREAT, 0o600)
            fcntl.flock(holder, fcntl.LOCK_EX)
            script = ("set -euo pipefail\n" + loop.replace("/run/locachy/pkg.lock", lock) +
                      f'for p in /proc/self/fd/*; do if [ "$p" -ef "{lock}" ]; then echo LEAKED; fi; done\n'
                      "echo CHECKED\n")
            result = subprocess.run(["bash", "-c", script], pass_fds=(holder,), capture_output=True, text=True,
                                    timeout=30)
            os.close(holder)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("CHECKED", result.stdout)
        self.assertNotIn("LEAKED", result.stdout)

    @unittest.skipUnless(os.path.isdir("/proc/self/fd"), "the inherited descriptor is found through /proc")
    def test_a_system_job_never_takes_the_domain_itself(self):
        loader = importlib.machinery.SourceFileLoader("locachy_transaction",
                                                      str(SOURCE / "link/locachy_transaction.py"))
        spec = importlib.util.spec_from_loader("locachy_transaction", loader)
        tx = importlib.util.module_from_spec(spec)
        loader.exec_module(tx)
        with tempfile.TemporaryDirectory(prefix="job-domain-", dir=SCRATCH) as tmp:
            lock = os.path.join(tmp, "pkg.lock")
            with self.assertRaisesRegex(RuntimeError, "does not hold"):
                tx.hold_domain(lock, inside_job=True)
            self.assertFalse(os.path.exists(lock))  # refused before any lock file is made
            holder = os.open(lock, os.O_RDWR | os.O_CREAT, 0o600)
            fcntl.flock(holder, fcntl.LOCK_EX)
            os.set_inheritable(holder, True)  # what the jobs runner passes down
            try:
                self.assertGreaterEqual(tx.hold_domain(lock, inside_job=True), 0)
            finally:
                os.close(holder)

    def test_no_environment_variable_moves_the_domain_of_locachy_pkg(self):
        """Behaviour, not a grep: with the override names set in the
        environment, the tool still takes the fixed domain path."""
        jobs = types.SimpleNamespace(execution_mode=lambda: "offline")
        with mock.patch.dict(os.environ, {"LOCACHY_PKG_LOCK": "/nonexistent/elsewhere.lock",
                                          "JOBS_PKG_LOCK": "/nonexistent/jobs.lock"}), \
                mock.patch.object(pkg.os, "geteuid", return_value=0), \
                mock.patch.object(pkg, "helper_module", return_value=jobs), \
                mock.patch.object(pkg.state, "hold_domain", return_value=9) as hold, \
                mock.patch.object(pkg, "cmd_sync", return_value=0), \
                mock.patch.object(sys, "argv", ["locachy-pkg", "sync"]), self.assertRaises(SystemExit) as end:
            pkg.main()
        self.assertEqual(end.exception.code, 0)
        hold.assert_called_once_with("/run/locachy/pkg.lock", inside_job=False)

    def test_production_code_has_no_runtime_override_of_the_domain(self):
        for name in ("link/locachy-pkg", "link/locachy-repos", "link/locachy_transaction.py",
                     "link/locachy-pacman-guard"):
            text = (SOURCE / name).read_text()
            for variable in ("LOCACHY_PKG_LOCK", "JOBS_PKG_LOCK"):
                self.assertNotIn(variable, text, name)

    @unittest.skipUnless(os.path.isdir("/proc/self/fd"), "the inherited descriptor is found through /proc")
    def test_inherited_domain_is_reused_and_an_independent_one_is_refused(self):
        with tempfile.TemporaryDirectory(prefix="domain-inherit-", dir=SCRATCH) as tmp:
            lock = os.path.join(tmp, "pkg.lock")
            holder = os.open(lock, os.O_RDWR | os.O_CREAT, 0o600)
            fcntl.flock(holder, fcntl.LOCK_EX)
            command = [sys.executable, "-I", "-B", "-c", self.CHILD, str(SOURCE / "link"),
                       lock, "offline"]
            inherited = subprocess.run(command, pass_fds=(holder,), capture_output=True, text=True, timeout=30)
            self.assertEqual(inherited.returncode, 0, inherited.stderr)
            self.assertIn("domain held", inherited.stdout)
            independent = subprocess.run(command, capture_output=True, text=True, timeout=30)
            self.assertNotEqual(independent.returncode, 0)
            self.assertIn("another package or repository operation is running", independent.stderr)
            os.close(holder)

    @unittest.skipUnless(os.path.isdir("/proc/self/fd"), "the inherited descriptor is found through /proc")
    def test_a_job_reuses_the_inherited_domain_and_never_makes_one(self):
        """The canonical router in job mode, run as a
        real process: refused without the runner's descriptor, with no lock file
        made; reused with it."""
        with tempfile.TemporaryDirectory(prefix="job-tool-", dir=SCRATCH) as tmp:
            lock = os.path.join(tmp, "pkg.lock")
            command = [sys.executable, "-I", "-B", "-c", self.CHILD, str(SOURCE / "link"),
                       lock, "job"]
            refused = subprocess.run(command, capture_output=True, text=True, timeout=30)
            self.assertNotEqual(refused.returncode, 0)
            self.assertIn("does not hold", refused.stderr)
            self.assertFalse(os.path.exists(lock))
            holder = os.open(lock, os.O_RDWR | os.O_CREAT, 0o600)
            fcntl.flock(holder, fcntl.LOCK_EX)
            try:
                inherited = subprocess.run(command, pass_fds=(holder,), capture_output=True, text=True,
                                           timeout=30)
                self.assertEqual(inherited.returncode, 0, inherited.stderr)
                self.assertIn("domain held", inherited.stdout)
            finally:
                os.close(holder)


class InstalledSize(unittest.TestCase):
    """A package's size is of the entry whose %NAME% is the package: git's
    entry is never git-lfs's, whatever order the database is listed in."""
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="pkg-size-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        db = Path(self.tmp.name)
        for directory, name, version, size in (("git-2.45.0-1", "git", "2.45.0-1", 2097152),
                                               ("git-lfs-3.5.1-1", "git-lfs", "3.5.1-1", 5120)):
            (db / directory).mkdir()
            (db / directory / "desc").write_text(
                f"%NAME%\n{name}\n\n%VERSION%\n{version}\n\n%SIZE%\n{size}\n", encoding="utf-8")
        self.db = str(db)

    def sizes(self, *names):
        return {name: {n: r["size"] for n, r in pkg.locachy_stack.local_db_records(self.db, name=name).items()}
                for name in names}

    def test_each_name_gets_its_own_entry(self):
        self.assertEqual(self.sizes("git", "git-lfs", "gi", "not-installed"),
                         {"git": {"git": 2097152}, "git-lfs": {"git-lfs": 5120}, "gi": {}, "not-installed": {}})
        self.assertEqual({n: r["size"] for n, r in pkg.locachy_stack.local_db_records(self.db).items()},
                         {"git": 2097152, "git-lfs": 5120})

    def test_the_listing_order_does_not_pick_the_prefix_entry(self):
        """A first-match lookup returns git-lfs's size for git when git-lfs is
        listed first; the answer must not depend on that order."""
        with mock.patch.object(pkg.locachy_stack, "sorted", lambda names: sorted(names, reverse=True), create=True):
            self.assertEqual(self.sizes("git", "git-lfs"), {"git": {"git": 2097152}, "git-lfs": {"git-lfs": 5120}})


class UpdateState(unittest.TestCase):
    """status and the end of an Apply print process 1's update state
    (base/include/update-state.h) for people: each state, the blockers'
    kinds as words, nothing claimed that the file does not say, a missing,
    garbled or unreadable file said so; an Apply that started after the
    file was written says it is still being checked."""
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="pkg-update-state-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.path = Path(self.tmp.name) / "update-state"
        self.rc = {}
        for name, value in (("UPDATE_STATE", str(self.path)), ("read_conf", lambda path: dict(self.rc))):
            p = mock.patch.object(pkg, name, value)
            p.start()
            self.addCleanup(p.stop)

    def lines(self, text):
        self.path.write_text(text, encoding="utf-8")
        lines, written = pkg.update_state_lines(str(self.path))
        self.assertEqual(written, os.stat(self.path).st_mtime)
        return lines

    def test_no_file_and_idle(self):
        self.assertEqual(pkg.update_state_lines(str(self.path)),
                         ([f"State: none recorded ({self.path} is missing)"], None))
        self.assertEqual(self.lines("state=idle\nrestarted=\nblockers=\n"),
                         ["State: nothing pending; all of it is in effect"])

    def test_services_and_programs_on_old_files(self):
        self.assertEqual(self.lines("state=services\nrestarted=network,udev\nstale_programs=foot,,firefox\n"),
                         ["State: services restarted; some programs run the old version until reopened",
                          "Services restarted: network, udev", "On the old version until reopened: foot, firefox"])

    def test_waiting_init_names_every_blocker_kind(self):
        text = ("state=waiting_init\nblockers=job:pkg-apply,handover:extdisplay,lock:starting,program:foot,"
                "container:firefox,ssh:nyz,compute:env-dev,job:,tunnel:x\n")
        self.assertEqual(self.lines(text), [
            "State: process 1 is replaced in place once nothing transient runs; nothing closes",
            "Waiting for: system job pkg-apply, screen handover (extdisplay), lock screen (starting), program foot, "
            "container firefox, SSH session (nyz), compute environment env-dev, a system job, tunnel:x"])
        self.rc = {"update_apply": "services"}
        self.assertEqual(self.lines(text)[-1],
                         'Automatic restart: off (update_apply="services"); it takes effect when you restart')

    def test_waiting_restart_kernel_and_service(self):
        self.assertEqual(self.lines("state=waiting_restart\nkernel=6.14.2 6.14.3\nrestart_why=kernel\nmethod=kexec\n"
                                    "method_reason=\nblockers=program:foot\nfuture=ignored\n"), [
            "State: a system restart once nothing of yours is open", "Kernel: 6.14.3 installed, 6.14.2 running",
            "Restart needed for: the new kernel", "Restart by: fast switch (kexec)", "Waiting for: program foot"])
        self.rc = {"update_apply": "off"}
        self.assertEqual(self.lines("state=waiting_restart\nrestart_why=service:session_bus\nmethod=reboot\n"
                                    "method_reason=kexec would not keep the TPM unlock (PCR 11)\nblockers=\n"), [
            "State: a system restart once nothing of yours is open",
            "Restart needed for: service session_bus (it does not restart while you work)",
            "Restart by: full restart (through the firmware): kexec would not keep the TPM unlock (PCR 11)",
            'Automatic restart: off (update_apply="off"); it takes effect when you restart'])

    def test_swapping_and_failed(self):
        self.assertEqual(self.lines("state=swapping\nkernel=6.14.2 6.14.3\nmethod=reboot\n"), [
            "State: switching now", "Kernel: 6.14.3 installed, 6.14.2 running",
            "Restart by: full restart (through the firmware)"])
        self.assertEqual(self.lines("state=failed\nerror=re-exec check failed: exit=139\n"),
                         ["State: failed", "Error: re-exec check failed: exit=139"])

    def test_unknown_garbled_and_unreadable(self):
        self.assertEqual(self.lines("state=later\n"), ["State: unknown ('later' is not a state this version knows)"])
        self.assertEqual(self.lines("garbage\n\x01\n=idle\n"), ["State: unknown (the file has no state line)"])
        self.path.unlink()
        self.path.mkdir()  # a directory where the file should be
        lines, written = pkg.update_state_lines(str(self.path))
        self.assertIsNone(written)
        self.assertTrue(lines[0].startswith(f"State: unreadable ({self.path}: "), lines)

    def test_apply_end_still_being_checked_until_written_after_it(self):
        self.path.write_text("state=waiting_init\nblockers=job:pkg-apply\n", encoding="utf-8")
        written = os.stat(self.path).st_mtime
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            pkg.print_update_state(written + 1)
        self.assertEqual(out.getvalue().splitlines(), [
            "===> taking effect: still being checked; process 1 looks once this job has ended "
            "(locachy-pkg status, home and the top bar show it). Before this update:",
            "     State: process 1 is replaced in place once nothing transient runs; nothing closes",
            "     Waiting for: system job pkg-apply"])
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            pkg.print_update_state(written - 1)
        self.assertEqual(out.getvalue().splitlines()[0], "===> taking effect:")
        self.path.unlink()
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            pkg.print_update_state(time.time())
        self.assertIn("still being checked", out.getvalue())
        self.assertIn("State: none recorded", out.getvalue())


class RunPacman(unittest.TestCase):
    """run_pacman's contract: an argv list (a string is split), pacman only,
    quiet output to DEVNULL, and a sync refused while the published
    repository databases do not match or cannot be checked."""
    def setUp(self):
        self.runs = []
        self.returncode = 0

        def fake_run(cmd, **kwargs):
            self.runs.append((cmd, kwargs))
            return types.SimpleNamespace(returncode=self.returncode)
        self.check = mock.Mock(return_value=None)
        for name, value in (("host_databases_mismatch", self.check), ("in_net", lambda cmd: list(cmd))):
            p = mock.patch.object(pkg, name, value)
            p.start()
            self.addCleanup(p.stop)
        p = mock.patch.object(pkg.subprocess, "run", fake_run)
        p.start()
        self.addCleanup(p.stop)

    def test_a_string_is_refused_never_split_or_given_to_a_shell(self):
        with self.assertRaises(ValueError):
            pkg.run_pacman("pacman -Q  base")
        self.assertEqual(self.runs, [])
        self.assertTrue(pkg.run_pacman(["pacman", "-Q", "base"]))
        self.assertEqual(self.runs, [(["pacman", "-Q", "base"], {})])

    def test_only_pacman_is_run(self):
        for argv in (["/bin/sh", "-c", "id"], "sh -c id", ["pacman-evil", "-Q"], []):
            with self.subTest(argv=argv), self.assertRaises(ValueError):
                pkg.run_pacman(argv)
        self.assertEqual(self.runs, [])

    def test_quiet_sends_output_to_devnull(self):
        self.assertTrue(pkg.run_pacman(["pacman", "-D", "--asdeps", "x"], quiet=True))
        self.assertEqual(self.runs[-1][1], {"stdout": subprocess.DEVNULL})
        self.returncode = 1
        self.assertFalse(pkg.run_pacman(["pacman", "-Rns", "--noconfirm", "x"]))
        self.assertEqual(self.runs[-1][1], {})

    def test_a_sync_is_refused_while_the_databases_differ(self):
        self.check.return_value = "the published repository databases differ"
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            self.assertFalse(pkg.run_pacman(["pacman", "-Su", "--noconfirm"]))
            self.assertFalse(pkg.run_pacman(["pacman", "-Sy"]))
        self.assertEqual(self.runs, [])
        self.assertIn("nothing changed", err.getvalue())
        self.assertTrue(pkg.run_pacman(["pacman", "-Qtdq"]))  # not a sync: not checked
        self.assertEqual(self.check.call_count, 2)

    def test_databases_that_cannot_be_checked_refuse_a_sync(self):
        err = io.StringIO()
        with mock.patch.object(pkg, "host_databases_mismatch", HOST_DATABASES_MISMATCH), \
                mock.patch.object(pkg.locachy_stack.locachy_config, "read_json", return_value={}), \
                mock.patch.object(pkg.locachy_stack, "repositories", side_effect=OSError("no such file")), \
                contextlib.redirect_stderr(err):
            self.assertFalse(pkg.run_pacman(["pacman", "-S", "x"]))
        self.assertEqual(self.runs, [])
        self.assertIn("cannot be checked (no such file)", err.getvalue())


class QueryExitStatus(unittest.TestCase):
    """pacman -Qtdq and -Qqm exit 1 with empty stderr when there is nothing to
    list: none. Any other failure is an error (RuntimeError from the status)."""
    def setUp(self):
        self.answers = {}
        self.local = tempfile.TemporaryDirectory(prefix="pkg-query-", dir=SCRATCH)
        self.addCleanup(self.local.cleanup)
        for name, value in (
                ("LOCAL_DB", self.local.name),
                ("load_manifest", lambda path=None: ["base"]),
                ("load_installed_db", lambda db_path=None: ({"base": []}, {"base": ["base"]}, {"base"})),
                ("local_recipes", lambda build=True: {}),
                ("local_names", lambda recipes=None: set()),
                ("local_packages", lambda db=None: {})):
            p = mock.patch.object(pkg, name, value)
            p.start()
            self.addCleanup(p.stop)
        p = mock.patch.object(pkg.locachy_stack, "local_db_records", lambda db, name=None: {"base": {"version": "1", "size": 0}})
        p.start()
        self.addCleanup(p.stop)

    def failed(self, argv, code, stderr=""):
        return subprocess.CalledProcessError(code, argv, output="", stderr=stderr)

    def status(self, machine=False):
        def check_output(cmd, **kwargs):
            answer = self.answers.get(tuple(cmd), "")
            if isinstance(answer, BaseException):
                raise answer
            return answer
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()), \
                mock.patch.object(pkg.subprocess, "check_output", check_output):
            status_code = pkg.cmd_status(machine=machine)
        return status_code, out.getvalue()

    def test_an_empty_qtdq_with_exit_1_means_no_orphans(self):
        self.answers[("pacman", "-Qtdq")] = self.failed(["pacman", "-Qtdq"], 1)
        status_code, text = self.status()
        self.assertEqual(status_code, 0)
        self.assertIn("Status: Clean", text)

    def test_a_listed_orphan_is_reported_and_is_drift(self):
        self.answers[("pacman", "-Qtdq")] = "stale-dep\n"
        status_code, text = self.status()
        self.assertEqual(status_code, 1)
        self.assertIn("ORPHANS: 1", text)
        self.assertIn("? stale-dep", text)

    def test_any_other_qtdq_failure_is_an_error(self):
        for code, stderr in ((1, "error: failed to open the local database"), (2, "")):
            with self.subTest(code=code, stderr=stderr):
                self.answers[("pacman", "-Qtdq")] = self.failed(["pacman", "-Qtdq"], code, stderr)
                with self.assertRaisesRegex(RuntimeError, "pacman -Qtdq failed"):
                    self.status()

    def test_an_empty_qqm_with_exit_1_means_no_foreign_packages(self):
        self.answers[("pacman", "-Qqm")] = self.failed(["pacman", "-Qqm"], 1)
        status_code, text = self.status(machine=True)
        self.assertEqual(status_code, 0)
        self.assertIn("foreign\t0\n", text)

    def test_foreign_packages_are_counted(self):
        self.answers[("pacman", "-Qqm")] = "aur-a\naur-b\n"
        self.assertIn("foreign\t2\n", self.status(machine=True)[1])

    def test_a_qqm_failure_is_an_error(self):
        self.answers[("pacman", "-Qqm")] = self.failed(["pacman", "-Qqm"], 2)
        with self.assertRaisesRegex(RuntimeError, "pacman -Qqm failed"):
            self.status(machine=True)


class GamescopeSessionRecipe(unittest.TestCase):
    """gamescope-session-locachy overlay: pinned git candidate, cut-only
    adaptation, allowlisted package files, and fail-closed drift detection."""
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="pkg-gamescope-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)

    def test_gamescope_session_locachy_recipe_cuts_and_fails_closed(self):
        import shutil
        upstream_mod = importlib.import_module("locachy_upstream")
        recipe_src = SOURCE / "pkgbuilds/gamescope-session-locachy"
        self.assertTrue(upstream_mod.is_git_tracked(recipe_src))
        self.assertEqual(upstream_mod.recipe_outputs(recipe_src, "gamescope-session-locachy"),
                         ["gamescope-session-locachy"])

        upstream_pkgbuild = b"""pkgname=gamescope-session-cachyos
pkgver=1.1.6
pkgrel=3
pkgdesc="Steam Big Picture session based on gamescope from SteamOS"
arch=('any')
url="https://github.com/CachyOS/gamescope-session"
depends=('bash' 'coreutils' 'dbus' 'gamescope' 'ibus' 'jupiter-hw-support>=20260211.1-2' 'python' 'steam' 'systemd' 'util-linux')
makedepends=('git')
optdepends=('galileo-mura: Mura compensation for Steam Deck OLED' 'mangohud: Mangoapp')
provides=('gamescope-session-git' 'gamescope-session-steam-git')
conflicts=('gamescope-session-git' 'gamescope-session-steam-git')
source=("${pkgname}::git+${url}.git#tag=${pkgver}")
sha256sums=('6ade88ca4c6e66713010ccfcbc57be82037721f2ac13486b20a14f67267a7da1')
prepare() {
    cd "${pkgname}"
    :
}
package() {
    cd "${pkgname}"
    cp -a usr/ "${pkgdir}/usr"
}
"""
        commit = "a" * 40

        def make_fake_git(pkgbuild_bytes):
            def fake_git(cmd, **kwargs):
                args = cmd[cmd.index("-C") + 2:]
                if args[0] == "rev-parse":
                    return types.SimpleNamespace(returncode=0, stdout=commit + "\n", stderr="")
                if args[0] == "cat-file":
                    return types.SimpleNamespace(returncode=0, stdout=pkgbuild_bytes, stderr=b"")
                return types.SimpleNamespace(returncode=0, stdout="", stderr="")
            return fake_git

        state = self.root / "gs-state"
        state.mkdir(mode=0o700)
        lock = upstream_mod.prepare_git_candidate("gamescope-session-locachy", recipe_src, state,
                                                  run=make_fake_git(upstream_pkgbuild))
        lock_data = json.loads(lock.read_text(encoding="utf-8"))
        self.assertEqual(lock_data["gate"], "gamescope-session-locachy-smoke-v1")
        recipe_dir = upstream_mod.activate_git_candidate(lock, "gamescope-session-locachy", recipe_src, state)
        self.assertEqual(upstream_mod.effective_recipe("gamescope-session-locachy", recipe_src, state), recipe_dir)
        artifact_hash = "b" * 64
        with self.assertRaises(upstream_mod.UpstreamError):
            upstream_mod.promote_candidate(lock, "gamescope-session-locachy", recipe_src, state,
                                           artifact_sha256=artifact_hash,
                                           gate={"id": "wrong-gate", "passed": True,
                                                 "artifact_sha256": artifact_hash, "test_hash": "c" * 64})
        promoted = upstream_mod.promote_candidate(
            lock, "gamescope-session-locachy", recipe_src, state,
            artifact_sha256=artifact_hash,
            gate={"id": "gamescope-session-locachy-smoke-v1", "passed": True,
                  "artifact_sha256": artifact_hash, "test_hash": "c" * 64},
        )
        self.assertEqual(promoted, recipe_dir)
        self.assertEqual(upstream_mod.effective_recipe("gamescope-session-locachy", recipe_src, state), recipe_dir)

        work = self.root / "gs-work"
        shutil.copytree(recipe_dir, work)
        checkout = work / "src/gamescope-session-cachyos"
        gs_text = """#!/bin/bash
export SDL_VIDEO_MINIMIZE_ON_FOCUS_LOSS=0
export STEAM_ENABLE_DYNAMIC_BACKLIGHT=1
export STEAM_ENABLE_FAN_CONTROL=1
export STEAM_ENABLE_VOLUME_HANDLER=1
export STEAM_ENABLE_STATUS_LED_BRIGHTNESS=1
export STEAM_ALLOW_DRIVE_UNMOUNT=1
export STEAM_ALLOW_DRIVE_ADOPT=1
export STEAM_LAUNCH_WRAPPER_SCOPE=1
export QT_QPA_PLATFORM_THEME=kde
export ENABLE_GAMESCOPE_WSI=1
kwriteconfig6 --file gtk-3.0/settings.ini  --group Settings --key gtk-cursor-theme-name steam
board_name=$(cat /sys/class/dmi/id/board_name)
if [[ $board_name = "Galileo" ]]; then
\tui_background=/usr/share/plymouth/themes/steamos/steamos-galileo.png
elif [[ $board_name = "Jupiter" ]]; then
\tui_background=/usr/share/plymouth/themes/steamos/steamos-jupiter.png
else
\tui_background=/usr/share/plymouth/themes/steamos/steamos.png
fi
export STEAM_UPDATEUI_PNG_BACKGROUND=$ui_background
ulimit -n 524288
free_disk_space_megs=$(df ~/ --output=avail -B1048576 | sed -n '2 p' | xargs)
minimum_free_disk_space_needed_megs=500
if [[ "$free_disk_space_megs" -lt "$minimum_free_disk_space_needed_megs" ]]; then
\trm -rf --one-file-system -- "$game_folder" "$acf"
fi
read_gamescope_env() {
\tif read -r -t 3 response_x_display response_wl_display <> "$socket"; then
\t\texport DISPLAY="$response_x_display"
\t\texport GAMESCOPE_WAYLAND_DISPLAY="$response_wl_display"
\t\tenv > $XDG_RUNTIME_DIR/gamescope-environment
\t\tsystemd-notify --ready
\tfi
}
(read_gamescope_env &)
exec gamescope -e -R "$socket" -T "$stats"
"""
        holo_text = """#!/bin/bash
if [[ -f /etc/handheld-first-boot ]]; then
    rm -f /etc/handheld-first-boot
    systemctl restart graphical.target
fi
exit 7 # Tells Steam that there is nothing to update
"""
        select_text = """#!/bin/bash
set -e
case "$1" in
    'persistent')
        systemctl --user mask cachyos-gamescope-autologin.service
        pkexec /usr/lib/steamos/steam-set-session plasma.desktop;;
    'oneshot')
        systemctl --user unmask cachyos-gamescope-autologin.service
        pkexec /usr/lib/steamos/steam-set-session gamescope-session.desktop;;
    'gamescope')
        pkexec /usr/lib/steamos/steam-set-session gamescope-session.desktop
        qdbus6 org.kde.Shutdown /Shutdown org.kde.Shutdown.logout;;
    'plasma')
        pkexec /usr/lib/steamos/steam-set-session plasma.desktop
        steam -shutdown
        systemctl --user stop gamescope-session.target;;
    *)
        [[ -n "$1" ]] && echo -e "Unknown session '$1'\\n"
        cat <<EOF
Usage: $(basename "$0") <mode>
EOF
        exit 1;;
esac
if [[ -e /dev/input/.hidden ]]; then
    pkexec mv /dev/input/.hidden/* /dev/input
    pkexec rm -r /dev/input/.hidden
fi
"""
        fixture_files = {
            "usr/lib/steamos/gamescope-session": gs_text,
            "usr/lib/steamos/steam-launcher": "#!/bin/bash\nexec steam -gamepadui\n",
            "usr/bin/steam-http-loader": "#!/bin/env python\n",
            "usr/bin/steamos-select-branch": "#!/bin/bash\nexit 0\n",
            "usr/bin/holo-update": holo_text,
            "usr/bin/steamos-session-select": select_text,
            "usr/share/applications/steam_http_loader.desktop": "[Desktop Entry]\nName=Steam HTTP Handler\n",
            "usr/share/applications/gamescope-mimeapps.list": "[Default Applications]\n",
            "usr/lib/systemd/user/gamescope-session.service": "[Unit]\n",
            "usr/bin/start-gamescope-session": "#!/bin/sh\n",
            "usr/bin/steamos-firmware-update": "#!/bin/sh\n",
            "usr/bin/holo-alias": "#!/bin/sh\n",
            "usr/lib/steamos/steamos-shellutil.sh": "#!/bin/sh\n",
            "usr/lib/steamos/steam-set-session": "#!/bin/sh\n",
            "usr/lib/steamos/steam-short-session-tracker": "#!/bin/sh\n",
            "usr/share/polkit-1/actions/org.cachyos.set.session.policy": "<policyconfig/>\n",
            "usr/share/wayland-sessions/gamescope-session.desktop": "[Desktop Entry]\n",
            "usr/share/xdg-desktop-portal/gamescope-portals/gamescope-portals.conf": "[preferred]\n",
        }
        for rel, body in fixture_files.items():
            target = checkout / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(body, encoding="utf-8")

        pkgdir = work / "pkg"
        pkgdir.mkdir()
        r = subprocess.run(
            ["bash", "-c",
             'set -e; startdir=$PWD; srcdir=$PWD/src; pkgdir=$PWD/pkg; source ./PKGBUILD; '
             'printf "NAME=%s\\nDEPS=%s\\nOPT=%s\\nPROV=%s\\nCONF=%s\\nSUMS=%s/%s\\n" '
             '"$pkgname" "${depends[*]}" "${optdepends[*]}" "${provides[*]}" "${conflicts[*]}" '
             '"${#sha256sums[@]}" "${#source[@]}"; '
             '(cd "$srcdir"; prepare); (cd "$srcdir"; package)'],
            cwd=work, capture_output=True, text=True,
        )
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("NAME=gamescope-session-locachy\n", r.stdout)
        self.assertIn("DEPS=bash coreutils dbus gamescope python steam util-linux\n", r.stdout)
        self.assertIn("OPT=mangohud: Mangoapp\n", r.stdout)
        self.assertIn("gamescope-session-cachyos=1.1.6-3", r.stdout)
        self.assertIn("CONF=gamescope-session-git gamescope-session-steam-git gamescope-session-cachyos\n", r.stdout)
        self.assertIn("SUMS=1/1\n", r.stdout)

        installed_files = sorted(p.relative_to(pkgdir).as_posix() for p in pkgdir.rglob("*") if p.is_file())
        self.assertEqual(installed_files, sorted([
            "usr/bin/holo-update",
            "usr/bin/steam-http-loader",
            "usr/bin/steamos-select-branch",
            "usr/bin/steamos-session-select",
            "usr/lib/steamos/gamescope-session",
            "usr/lib/steamos/steam-launcher",
            "usr/share/applications/gamescope-mimeapps.list",
            "usr/share/applications/steam_http_loader.desktop",
        ]))

        for script_rel in ("usr/lib/steamos/gamescope-session", "usr/bin/holo-update", "usr/bin/steamos-session-select"):
            syntax = subprocess.run(["bash", "-n", str(pkgdir / script_rel)], capture_output=True, text=True)
            self.assertEqual(syntax.returncode, 0, f"{script_rel}: {syntax.stderr}")

        gs_out = (pkgdir / "usr/lib/steamos/gamescope-session").read_text(encoding="utf-8")
        for forbidden in ("QT_QPA_PLATFORM_THEME=kde", "kwriteconfig6", "board_name", "Galileo", "Jupiter",
                          "STEAM_ENABLE_FAN_CONTROL", "STEAM_ENABLE_STATUS_LED_BRIGHTNESS",
                          "STEAM_ALLOW_DRIVE_UNMOUNT", "STEAM_ALLOW_DRIVE_ADOPT",
                          "STEAM_ENABLE_DYNAMIC_BACKLIGHT", "STEAM_LAUNCH_WRAPPER_SCOPE",
                          "free_disk_space_megs", "rm -rf --one-file-system", "systemd-notify"):
            self.assertNotIn(forbidden, gs_out)
        self.assertIn("read -r -t 30 response_x_display response_wl_display", gs_out)
        self.assertIn("mktemp -p \"$XDG_RUNTIME_DIR\" .gamescope-environment.XXXXXX", gs_out)
        self.assertIn("mv -f -- \"$env_tmp\" \"$XDG_RUNTIME_DIR/gamescope-environment\"", gs_out)
        self.assertIn("export ENABLE_GAMESCOPE_WSI=1", gs_out)
        self.assertIn("gamescope --help 2>&1 | grep -q -- '--force-composition-rotation'", gs_out)
        self.assertIn('exec gamescope "${gamescope_extra[@]}"', gs_out)
        self.assertNotIn("exec gamescope --force-composition-rotation", gs_out)

        holo_out = (pkgdir / "usr/bin/holo-update").read_text(encoding="utf-8")
        self.assertNotIn("handheld-first-boot", holo_out)
        self.assertNotIn("systemctl", holo_out)
        self.assertEqual(subprocess.run(["bash", str(pkgdir / "usr/bin/holo-update")],
                                        capture_output=True).returncode, 7)

        select_path = pkgdir / "usr/bin/steamos-session-select"
        select_out = select_path.read_text(encoding="utf-8")
        for forbidden in ("pkexec", "systemctl", "qdbus", "/dev/input/.hidden"):
            self.assertNotIn(forbidden, select_out)
        self.assertIn("Usage:", select_out)
        for mode in ("persistent", "oneshot", "gamescope"):
            res = subprocess.run(["bash", str(select_path), mode], capture_output=True, text=True)
            self.assertEqual(res.returncode, 1)
            self.assertIn("not available in LOCachy", res.stderr)
        stub_bin = work / "stub-bin"
        stub_bin.mkdir()
        steam_log = work / "steam.log"
        steam_stub = stub_bin / "steam"
        steam_stub.write_text(f"#!/bin/sh\nprintf '%s\\n' \"$*\" >>'{steam_log}'\n", encoding="utf-8")
        steam_stub.chmod(0o755)
        runtime = work / "runtime"
        runtime.mkdir(mode=0o700)
        stub_env = dict(os.environ, XDG_RUNTIME_DIR=str(runtime),
                        PATH=f"{stub_bin}{os.pathsep}{os.environ.get('PATH', '/usr/bin:/bin')}")
        # Outside gaming-session (no pid file): a detached steam -shutdown.
        res = subprocess.run(["bash", str(select_path), "plasma"], capture_output=True, text=True, env=stub_env)
        self.assertEqual(res.returncode, 0, res.stderr)
        deadline = time.monotonic() + 5
        while not (steam_log.exists() and steam_log.read_text(encoding="utf-8")) and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertEqual(steam_log.read_text(encoding="utf-8"), "-shutdown\n")
        # Inside gaming-session: SIGUSR1 to the pid it recorded, and no steam call.
        steam_log.unlink()
        ready = runtime / "waiter.ready"
        waiter = subprocess.Popen(["python3", "-c",
                                   "import pathlib,signal,sys\n"
                                   "signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGUSR1})\n"
                                   "pathlib.Path(sys.argv[1]).touch()\n"
                                   "signal.sigwait({signal.SIGUSR1})\nsys.exit(7)", str(ready)],
                                  start_new_session=True)
        try:
            deadline = time.monotonic() + 5
            while not ready.exists() and time.monotonic() < deadline:
                time.sleep(0.02)
            (runtime / "gaming-session.pid").write_text(f"{waiter.pid}\n", encoding="utf-8")
            res = subprocess.run(["bash", str(select_path), "desktop"], capture_output=True, text=True, env=stub_env)
            self.assertEqual(res.returncode, 0, res.stderr)
            self.assertEqual(waiter.wait(timeout=5), 7)
        finally:
            if waiter.poll() is None:
                waiter.kill()
                waiter.wait()
        self.assertFalse(steam_log.exists())

        # Fail closed when upstream package() shape changes.
        bad_state = self.root / "gs-bad-state"
        bad_state.mkdir(mode=0o700)
        bad_pkgbuild = upstream_pkgbuild.replace(b'cp -a usr/ "${pkgdir}/usr"', b'install -Dm755 foo "$pkgdir/foo"')
        bad_lock = upstream_mod.prepare_git_candidate("gamescope-session-locachy", recipe_src, bad_state,
                                                      run=make_fake_git(bad_pkgbuild))
        bad_recipe = upstream_mod.activate_git_candidate(bad_lock, "gamescope-session-locachy", recipe_src, bad_state)
        bad_res = subprocess.run(["bash", "-c", 'startdir=$PWD; source ./PKGBUILD'],
                                 cwd=bad_recipe, capture_output=True, text=True)
        self.assertNotEqual(bad_res.returncode, 0)
        self.assertIn("package() shape changed", bad_res.stderr)

        # Fail closed when an expected upstream cut disappears from gamescope-session.
        (checkout / "usr/lib/steamos/gamescope-session").write_text(
            gs_text.replace("systemd-notify --ready", "true"), encoding="utf-8")
        drift_res = subprocess.run(
            ["bash", "-c", 'startdir=$PWD; srcdir=$PWD/src; source ./PKGBUILD && (cd "$srcdir"; prepare)'],
            cwd=work, capture_output=True, text=True,
        )
        self.assertNotEqual(drift_res.returncode, 0)
        self.assertIn("gamescope-session shape changed", drift_res.stderr)

    def test_plan_prepares_git_only_candidate_without_arch_gitlab_candidates(self):
        """When only a provider=git recipe (such as gamescope-session-locachy)
        is installed and tracked (arch-gitlab candidates is empty), plan() must
        still build a prepared snapshot and apply_target('host') must route it
        through install_prepared_host."""
        git_dir = self.root / "gamescope-session-locachy"
        git_dir.mkdir()
        (git_dir / "upstream.json").write_text(
            '{"schema":1,"provider":"git","packages":["gamescope-session-locachy"]}\n',
            encoding="utf-8",
        )
        cand_root = self.root / "cand"
        cand_recipe = cand_root / "recipe"
        cand_recipe.mkdir(parents=True)
        cand_lock = cand_root / "lock.json"
        cand_lock.write_text('{"candidate_id":"abc"}\n', encoding="utf-8")
        cand_meta = {"candidate_id": "abc", "gate": "gamescope-session-locachy-smoke-v1"}

        class FakeUpstreamError(RuntimeError):
            pass

        upstream = git_fixture(
            UpstreamError=FakeUpstreamError,
            effective_recipe=lambda name, baseline, records: cand_recipe,
            validate_git_candidate=lambda lock, name, baseline, records: cand_meta,
            prepare_git_candidate=lambda *a, **k: self.fail("should reuse valid active candidate"),
        )
        snapshots = []
        transaction = types.SimpleNamespace(
            snapshot=lambda records, sync_dir, pacman_conf, host_hash, prepared_recipes, prepared_locks, **kw:
                snapshots.append((prepared_recipes, prepared_locks, kw)) or {"directory": str(self.root / "snap")},
        )
        baselines = {"gamescope-session-locachy": str(git_dir)}
        host = {"gamescope-session-locachy": "1.1.6-3"}

        def helper(name):
            if name == "locachy_upstream":
                return upstream
            if name == "locachy_transaction":
                return transaction
            raise AssertionError(f"unexpected helper {name}")

        with mock.patch.object(pkg, "source_setup_pending", lambda: False), \
                mock.patch.object(pkg, "plan_inputs", lambda: {}), \
                mock.patch.object(pkg, "recorded_source_commit", lambda: "0" * 40), \
                mock.patch.object(pkg, "repo_updates", lambda: ([], {"base": "1-1"})), \
                mock.patch.object(pkg, "local_packages", lambda db=None: dict(host)), \
                mock.patch.object(pkg, "baseline_recipes", lambda: dict(baselines)), \
                mock.patch.object(pkg, "tracked_recipes", lambda b: {}), \
                mock.patch.object(pkg, "local_names", lambda r=None: {"gamescope-session-locachy"}), \
                mock.patch.object(pkg, "recipe_outputs", lambda b=None: {}), \
                mock.patch.object(pkg, "machine_module_packages", lambda leaves: []), \
                mock.patch.object(pkg, "_missing_targets", lambda h: ([], [])), \
                mock.patch.object(pkg, "needed_gpu_packages", lambda r, a, h: []), \
                mock.patch.object(pkg, "containers", lambda: []), \
                mock.patch.object(pkg, "aur_versions", lambda n: {}), \
                mock.patch.object(pkg, "blocking_aur_packages", lambda *a, **k: {}), \
                mock.patch.object(pkg, "transaction_host_hash", lambda: "host-hash"), \
                mock.patch.object(pkg, "host_hash", lambda: "host-hash"), \
                mock.patch.object(pkg, "local_rebuild_reason", lambda *a, **k: "local recipe or patch changed"), \
                mock.patch.object(pkg, "apps_rows", lambda *a, **k: []), \
                mock.patch.object(pkg, "helper_module", helper), \
                mock.patch.object(pkg.lsys, "read_text_or", lambda *a, **k: "host-hash"):
            planned = pkg.plan(check_source=False)

        self.assertEqual(planned.prepared, {"directory": str(self.root / "snap")})
        self.assertEqual(len(snapshots), 1)
        prepared_recipes, prepared_locks, _ = snapshots[0]
        self.assertIn("gamescope-session-locachy", prepared_recipes)
        self.assertEqual(prepared_recipes["gamescope-session-locachy"]["candidate"], cand_meta)
        self.assertEqual(prepared_recipes["gamescope-session-locachy"]["recipe_dir"], str(cand_recipe))
        self.assertEqual(prepared_locks, {"gamescope-session-locachy": str(cand_lock)})

        applied = []
        with mock.patch.object(pkg, "local_packages", lambda db=None: dict(host)), \
                mock.patch.object(pkg, "baseline_recipes", lambda: dict(baselines)), \
                mock.patch.object(pkg, "tracked_recipes", lambda b: {}), \
                mock.patch.object(pkg, "install_prepared_host",
                                  lambda ref, b: applied.append((ref, b)) or True), \
                mock.patch.object(pkg, "install_planned_missing", lambda mine, t: 0):
            self.assertEqual(pkg.apply_target("host", planned), 0)
        self.assertEqual(applied, [(planned.prepared, baselines)])

    def test_cmd_commands_rejects_invalid_container_names(self):
        for bad in ("../etc", "a/b", ".hidden", "-flag", "window-foo", ""):
            err = io.StringIO()
            with self.subTest(bad=bad), contextlib.redirect_stderr(err):
                self.assertEqual(pkg.cmd_commands(bad), 1)
            self.assertIn("invalid container name", err.getvalue())


if __name__ == "__main__":
    unittest.main()
