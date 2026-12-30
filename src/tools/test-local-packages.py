#!/usr/bin/env python3
"""Local recipe tracking without pacman/network/root: subprocess calls are
mocked, and recipes/records live in a supplied scratch directory. No recipe
is executed while showing status or making an update plan.
  python3 -B tools/test-local-packages.py SCRATCH_PARENT
"""
import contextlib
import hashlib
import importlib.machinery
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import types
import unittest
from unittest import mock

sys.dont_write_bytecode = True
SOURCE = Path(__file__).resolve().parents[1] / "link/locachy-pkg"
loader = importlib.machinery.SourceFileLoader("local_package_tool", str(SOURCE))
spec = importlib.util.spec_from_loader(loader.name, loader)
pkg = importlib.util.module_from_spec(spec)
loader.exec_module(pkg)
import locachy_upstream
ON_HOST_ROOT = pkg.on_host_root
REPO_URL = pkg.repo_url
OWN = pkg.lsys.assume_installed_args()  # as this machine's architecture has them (test-build-matrix.py)
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None


class LocalPackages(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="local-packages-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.src = self.root / "src"
        self.recipe = self.src / "pkgbuilds/labwc-locachy"
        self.recipe.mkdir(parents=True)
        self.marker = self.root / "must-not-run"
        (self.recipe / "PKGBUILD").write_text(
            "pkgname=labwc-locachy\npkgver=0.20.2\npkgrel=1.1\n"
            "pkgdesc='Local compositor'\n"
            f"touch '{self.marker}'\n", encoding="utf-8")
        (self.recipe / "guard.patch").write_text("patch version one\n")
        self.records = self.root / "records"
        self.records.mkdir()
        self.conf = self.root / "containers"
        self.conf.mkdir()
        self.manifest = self.root / "packages"
        self.manifest.write_text("# keep this\nlabwc-locachy\n")
        self.host = {"base": "1", "labwc-locachy": "0.20.2-1.1"}
        self.built_host = self.root / "built-host" # LOCachy's programs: built against this host
        self.built_host.write_text("host-current\n")
        self.level = self.root / "level"
        self.level.write_text("x86-64-v2\n")
        self.cpu = self.root / "cpu"
        self.rc = self.root / "rc.conf"
        self.source_repo = self.root / "repo"
        self.source_commit = self.root / "source-commit"
        self.signers = self.root / "trusted-signers"
        for name, value in (("SRC", str(self.src)), ("LOCAL_RECORDS", str(self.records)),
                            ("CONF_DIR", str(self.conf)), ("MANIFEST", str(self.manifest)),
                            ("BUILT_HOST_FILE", str(self.built_host)), ("LEVEL_FILE", str(self.level)),
                            ("CPU_FILE", str(self.cpu)),
                            ("RC_CONF", str(self.rc)), ("SOURCE_REPO_DIR", str(self.source_repo)),
                            ("SOURCE_COMMIT_FILE", str(self.source_commit)),
                            ("TRUSTED_SIGNERS", str(self.signers)),
                            ("SOURCE_PENDING_FILE", str(self.root / "source-pending")),
                            ("SOURCE_UNBUILT_FILE", str(self.root / "source-unbuilt")),
                            # Never the host's checked databases: no merged view here.
                            ("CHECK_DB", str(self.root / "checkupdates")),
                            ("MERGED_DB", str(self.root / "checkupdates/merged"))):
            p = mock.patch.object(pkg, name, value)
            p.start()
            self.addCleanup(p.stop)
        self.patch("local_packages", lambda db=None: dict(self.host) if (db is None or db == pkg.LOCAL_DB) else {})
        self.patch("repo_updates", lambda: ([], {"base": "1"}))
        # The checked databases, as the stack resolves them, published to the host.
        self.published = []
        self.patch("publish_merged", lambda: self.published.append("published"))
        self.patch("aur_versions", lambda names: self.fail(f"AUR must not be queried for {names}"))
        self.patch("repo_info", lambda name, **how: None)
        self.patch("host_hash", lambda: "host-current")
        self.patch("build_host_hash", lambda path, recipes=None: "build-current")
        self.patch("on_host_root", lambda: False)

    def patch(self, name, value):
        p = mock.patch.object(pkg, name, value)
        p.start()
        self.addCleanup(p.stop)
        return p

    def record(self, **changes):
        data = {"name": "labwc-locachy", "recipe": pkg.state.tree_hash(str(self.recipe)),
                "host": "build-current", "version": self.host["labwc-locachy"]}
        data.update(changes)
        (self.records / "labwc-locachy.json").write_text(json.dumps(data))

    def test_check_offers_no_update_for_the_commit_installed(self):
        """Just installed: SRC is make-root.sh's copy of the commit (no
        installer/, its chosen modules added to packages and rc.conf), the
        commit recorded as applied. Check fetches that commit: no update."""
        upstream = self.root / "upstream"
        (upstream / "src/installer").mkdir(parents=True)
        for rel, text in (("make.sh", "#!/bin/sh\n"), ("packages", "base\n"), ("rc.conf", 'hostname="x"\n'),
                          ("installer/packages.x86_64", "archiso\n")):
            (upstream / "src" / rel).write_text(text)

        def git(*args):
            return subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@invalid", *args], cwd=upstream,
                                  check=True, capture_output=True, text=True).stdout.strip()
        git("init", "-q", "-b", "main")
        git("add", "-A")
        git("commit", "-q", "-m", "LOCachy")
        commit = git("rev-parse", "HEAD")
        shutil.rmtree(self.src)
        shutil.copytree(upstream / "src", self.src, ignore=shutil.ignore_patterns("installer"))
        with open(self.src / "packages", "a") as f:
            f.write("\n# Selected optional modules\nfwupd\n")
        with open(self.src / "rc.conf", "a") as f:
            f.write('repo_multilib="0"\n')
        self.assertNotEqual(pkg.source_tree_digest(str(self.src)), pkg.source_tree_digest(str(upstream / "src")))
        self.patch("in_net", lambda cmd: cmd)
        with mock.patch.dict(os.environ, {"LOCACHY_UPDATE_REPO": "file://" + str(upstream),
                                          "LOCACHY_UPDATE_BRANCH": "main"}), contextlib.redirect_stderr(io.StringIO()):
            self.source_commit.write_text(commit + "\n")
            self.assertIsNone(pkg.check_source_update())
            # An update of it still to finish: compared as before, not taken as done.
            (self.root / "source-pending").write_text(commit + "\n")
            self.assertEqual(pkg.check_source_update()[1], commit)
            (self.root / "source-pending").unlink()
            # Another commit applied: this one is the update.
            self.source_commit.write_text("0" * 40 + "\n")
            self.assertEqual(pkg.check_source_update()[:2], ("0000000", commit))
        self.assertEqual(self.source_commit.read_text(), "0" * 40 + "\n")

    def test_info_is_local_without_executing_recipe(self):
        self.patch("repo_info", lambda name: None)
        self.patch("aur_info", lambda names: self.fail(f"unexpected AUR lookup {names}"))
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(pkg.cmd_info(["labwc-locachy"]), 0)
        self.assertIn("labwc-locachy\tlocal\tLOCachy\t0.20.2-1.1\tLocal compositor", out.getvalue())
        self.assertFalse(self.marker.exists())

    def test_srcinfo_and_literal_fallback_do_not_source_shell(self):
        self.assertEqual(pkg.recipe_info("labwc-locachy", str(self.recipe)),
                         ("0.20.2-1.1", "Local compositor"))
        (self.recipe / ".SRCINFO").write_text("pkgbase = labwc-locachy\n\tpkgver = 0.20.3\n\tpkgrel = 2\n\tepoch = 1\n\turl = \n\tpkgdesc = Checked metadata\n")
        self.assertEqual(pkg.recipe_info("labwc-locachy", str(self.recipe)),
                         ("1:0.20.3-2", "Checked metadata"))
        self.assertFalse(self.marker.exists())

    def test_recipe_hash_tracks_patch_content_and_rejects_links(self):
        self.record()
        recipes, version = {"labwc-locachy": str(self.recipe)}, self.host["labwc-locachy"]
        self.assertEqual(pkg.local_rebuild_reason("labwc-locachy", version, recipes), "")
        (self.recipe / "guard.patch").write_text("patch version two\n")
        self.assertEqual(pkg.local_rebuild_reason("labwc-locachy", version, recipes), "local recipe or patch changed")
        (self.recipe / "outside").symlink_to(self.root, target_is_directory=True)
        with self.assertRaises(RuntimeError):
            pkg.local_rebuild_reason("labwc-locachy", version, recipes)

    def test_clean_local_build_not_requeried_from_aur(self):
        self.record()
        self.assertEqual(pkg.plan(), [])

    def test_check_can_replace_a_stale_active_recipe_after_overlay_change(self):
        self.record()
        (self.recipe / "upstream.json").write_text('{"schema":1}\n')
        candidate = {"baseline_dir": str(self.recipe), "recipe_dir": str(self.recipe),
                     "candidate": {"candidate_id": "new", "package_version": "1:0.21.0-1",
                                   "repository_version": "0.21.0-1.7", "source_version": "0.21.0-1",
                                   "upstream_tag": "0.21.0-1"}}
        self.patch("checked_local_candidates", lambda recipes, installed: ({"labwc-locachy": candidate}, {}))
        self.patch("local_recipes", lambda build=True: self.fail("Check read the stale promotion before pinning its replacement"))
        transaction = types.SimpleNamespace(snapshot=lambda *args, **kwargs: {"directory": "plan"})
        self.patch("helper_module", lambda name: transaction)
        self.patch("transaction_host_hash", lambda: "current")
        rows = pkg.plan()
        self.assertIn(("host", "local", "labwc-locachy", "0.20.2-1.1",
                       "1:0.21.0-1: stable 0.21.0-1 (0.21.0-1)"), rows)

    def test_check_keeps_git_split_outputs_out_of_the_stable_rebuild(self):
        outputs = ("extension-runtime", "extension-tools")
        git_recipe = self.src / "pkgbuilds/extension-bundle"
        git_recipe.mkdir()
        (git_recipe / "upstream.json").write_text(json.dumps({
            "schema": 1, "provider": "git", "packages": outputs,
        }))
        self.host.update(dict.fromkeys(outputs, "1-1"))
        self.manifest.write_text("\n".join((self.recipe.name, *outputs)) + "\n")

        (self.recipe / "upstream.json").write_text('{"schema":1,"package":"labwc"}\n')
        stable = "0.21.0-1"
        # One output has a repo namesake; the other must not be queried in AUR.
        runtime = outputs[0]
        self.patch("repo_updates", lambda: ([(runtime, "1-1", "2-1")],
                                            {"base": "1", "labwc": stable, runtime: "2-1"}))
        lock = self.records / "locked/lock.json"
        candidate = {"candidate_id": "locked", "package_version": stable,
                     "source_version": stable, "upstream_tag": stable}
        upstream = types.SimpleNamespace(prepare_candidate=lambda *a, **kw: lock,
                                         validate_candidate=lambda *a: candidate)
        snapshot = mock.Mock(return_value={"directory": "plan"})
        helpers = {"locachy_upstream": upstream,
                   "locachy_transaction": types.SimpleNamespace(snapshot=snapshot)}
        self.patch("helper_module", helpers.__getitem__)
        self.patch("repo_info", {"extra/labwc": ("extra", stable, "stable"),
                                 "labwc": ("extra", stable, "stable")}.get)
        self.patch("transaction_host_hash", lambda: "current")
        self.patch("repo_url", lambda name, default: "" if name == "apps" else REPO_URL(name, default))
        rows = pkg.plan(check_source=False)
        self.assertEqual([row for row in rows if row[0] == "host"],
                         [("host", "local", "labwc-locachy", self.host["labwc-locachy"],
                           f"{stable}: stable {stable} ({stable})")])
        self.assertEqual(set(snapshot.call_args.args[4]), {"labwc-locachy"})

        # A git recipe whose output shares its recipe name carries its candidate gate and lock.
        gs_recipe = self.src / "pkgbuilds/gamescope-session-locachy"
        gs_recipe.mkdir()
        (gs_recipe / "upstream.json").write_text(json.dumps({
            "schema": 1, "provider": "git", "packages": ["gamescope-session-locachy"],
            "gate": "gamescope-session-locachy-smoke-v1",
        }))
        self.host["gamescope-session-locachy"] = "1.1.6-3"
        gs_cand_dir = self.records / "upstream/gamescope-session-locachy/candidates" / ("a" * 64)
        (gs_cand_dir / "recipe").mkdir(parents=True)
        gs_lock = gs_cand_dir / "lock.json"
        gs_lock.write_text("{}\n")
        gs_cand = {"provider": "git", "candidate_id": "a" * 64, "gate": "gamescope-session-locachy-smoke-v1"}
        class FakeUpstreamError(RuntimeError):
            pass
        upstream.UpstreamError = FakeUpstreamError
        upstream.effective_recipe = lambda name, base, rec: (_ for _ in ()).throw(FakeUpstreamError("stale"))
        upstream.prepare_git_candidate = lambda name, base, rec, *, net=None: gs_lock
        upstream.validate_git_candidate = lambda lock_path, name, base, rec: gs_cand
        orig_sync = locachy_upstream.sync_git_candidate
        fn = types.FunctionType(orig_sync.__code__, vars(locachy_upstream) | vars(upstream),
                                argdefs=orig_sync.__defaults__)
        fn.__kwdefaults__ = dict(orig_sync.__kwdefaults__) if orig_sync.__kwdefaults__ else None
        upstream.sync_git_candidate = fn
        snapshot.reset_mock()
        pkg.plan(check_source=False)
        self.assertEqual(set(snapshot.call_args.args[4]), {"labwc-locachy", "gamescope-session-locachy"})
        self.assertEqual(snapshot.call_args.args[4]["gamescope-session-locachy"]["candidate"], gs_cand)
        self.assertEqual(snapshot.call_args.args[5]["gamescope-session-locachy"], str(gs_lock))
        del self.host["gamescope-session-locachy"]
        shutil.rmtree(gs_recipe)

        # A record alone still cannot excuse a genuinely missing local recipe.
        self.host["removed-output"] = "1-1"
        (self.records / "removed-output.json").write_text('{"name":"removed-output","version":"1-1"}\n')
        snapshot.reset_mock()
        with self.assertRaisesRegex(RuntimeError, "removed-output: local recipe is missing, no selected repository has it"):
            pkg.plan(check_source=False)
        snapshot.assert_not_called()

    def test_check_plans_the_host_with_the_installed_source_and_pins_declared_packages(self):
        self.record()
        (self.recipe / "upstream.json").write_text('{"schema":1}\n')
        commit = "a" * 40
        candidate = {"baseline_dir": str(self.recipe), "recipe_dir": str(self.recipe),
                     "candidate": {"candidate_id": "new", "package_version": "1:0.20.2-1",
                                   "source_version": "0.20.2-1", "upstream_tag": "0.20.2-1"}}
        self.patch("check_source_update", lambda: ("old", commit, "new sources", "main"))
        self.patch("checked_local_candidates", lambda *args: ({"labwc-locachy": candidate}, {}))
        self.patch("repo_updates", lambda: ([], {"base": "1", "libraw": "0.22-1"}))
        self.manifest.write_text("labwc-locachy\nlibraw\nfrom-the-aur\n")
        snapshots = []
        transaction = types.SimpleNamespace(snapshot=lambda *args, **kwargs:
                                            snapshots.append(kwargs) or {"directory": "plan"})
        self.patch("helper_module", lambda _: transaction)
        self.patch("transaction_host_hash", lambda: "current")
        rows = pkg.plan()
        # Never the pending source's tests with the installed source's recipes.
        self.assertEqual(snapshots[0]["test_source"], str(self.src))
        # Repository packages the manifest declares: in the prepared transaction.
        self.assertEqual(snapshots[0]["missing"], ["libraw"])
        self.assertIn(("host", "missing", "from-the-aur", "", "declared, not installed"), rows)
        self.assertIn(("locachy", "note", "applied before the host: the rest is checked again by the updated updater",
                       "", ""), rows)
        self.assertFalse(hasattr(pkg, "staged_test_source"))

    def test_an_updater_that_cannot_plan_the_host_still_offers_the_newer_source(self):
        """An installed updater whose recipes, contracts or mirrors fail (an AUR
        recipe its sed no longer fits, say) must not keep the system from the
        source that repairs it: Check offers that source, the host waits for
        the updated updater, and applying any of it installs the source first."""
        self.patch("PLAN_FILE", str(self.root / "plan"))
        commit = "c" * 40
        self.patch("check_source_update", lambda: ("old", commit, "new sources", "main"))

        def broken():
            raise RuntimeError("howdy-git.sed changed nothing")
        self.patch("repo_updates", broken)
        rows = pkg.plan()
        self.assertIn(("locachy", "rebuild", "new source and recipes from branch main (make.sh --boot)", "old", commit),
                      rows)
        self.assertIn(("host", "rebuild", pkg.CHECKED_AFTER_SOURCE, "", ""), rows)
        self.assertIn(("host", "note", "not checked by the installed updater: howdy-git.sed changed nothing", "", ""),
                      rows)
        self.assertIn("host", pkg.targets_of(rows))
        pkg.save_plan(rows)
        installed = []

        def install(c):
            installed.append(c)
            return True
        self.patch("install_source_first", install)

        class Exec(Exception):
            pass

        def execv(path, argv):
            raise Exec(path, argv)
        self.patch("apply_target", lambda target, rows: self.fail(f"{target} applied by the old updater"))
        p = mock.patch.object(pkg.os, "execv", execv)
        p.start()
        self.addCleanup(p.stop)
        # The host alone: still the source first, then the updated updater.
        with contextlib.redirect_stdout(io.StringIO()), self.assertRaises(Exec) as phase_two:
            pkg.cmd_apply(["host"])
        self.assertEqual(installed, [commit])
        self.assertEqual(phase_two.exception.args, (pkg.SELF, [pkg.SELF, "apply", "--after-source", "host"]))
        # Without a newer source there is nothing to offer: the check fails, saying why.
        self.patch("check_source_update", lambda: None)
        with self.assertRaisesRegex(RuntimeError, "howdy-git.sed"):
            pkg.plan()

    def test_apply_includes_host_work_first_found_by_the_updated_updater(self):
        self.record()
        self.patch("PLAN_FILE", str(self.root / "plan"))
        origin, git, _ = self.source_origin()
        (origin / "src/pkgbuilds/labwc-locachy/guard.patch").write_text("patch version two\n")
        git("commit", "-qam", "Change the compositor patch")
        commit = git("rev-parse", "HEAD")
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.cmd_plan([]), 0)
        rows, _ = pkg.read_plan(pkg.PLAN_FILE)
        self.assertEqual([r for r in rows if r[0] == "host"], [("host", "rebuild", pkg.CHECKED_AFTER_SOURCE, "", "")])
        targets = pkg.targets_of(rows)
        self.assertEqual(targets, ["host", "locachy"])

        build = [pkg.BUILD_TOOL, "-i", "-r", "--local", "labwc-locachy"]

        def run(cmd, net=False):
            if cmd == build:
                refreshed, _ = pkg.read_plan(pkg.PLAN_FILE)
                self.assertIn(("host", "local", "labwc-locachy", self.host["labwc-locachy"],
                               "local recipe or patch changed"), refreshed)
                self.record()
            return 0

        commands = mock.Mock(side_effect=run)
        self.patch("run", commands)
        self.patch("rebuild_locachy", lambda: pkg.source_built(str(self.src)) == 0)
        with mock.patch.object(pkg.os, "execv", side_effect=SystemExit) as execv, \
                contextlib.redirect_stdout(io.StringIO()), self.assertRaises(SystemExit):
            pkg.cmd_apply(targets)
        execv.assert_called_once_with(pkg.SELF, [pkg.SELF, "apply", "--after-source", "host", "locachy"])
        self.assertEqual(Path(pkg.SOURCE_PENDING_FILE).read_text().strip(), commit)
        self.assertEqual(commands.call_count, 2)  # only the source setup helpers
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.cmd_apply(targets, after_source=True), 0)
        commands.assert_called_with(build)
        self.assertEqual(pkg.read_plan(pkg.PLAN_FILE)[0], [])

    def source_update_fixture(self, gate):
        """A source tree whose libinput recipe and contract name gate; its
        view module has libraw, which the published one did not."""
        tree = self.root / ("source-" + gate)
        recipe = tree / "pkgbuilds/libinput"
        recipe.mkdir(parents=True)
        (recipe / "upstream.json").write_text(json.dumps({"schema": 1, "gate": gate}))
        (tree / "tools").mkdir()
        (tree / "tools/contract-id").write_text(gate + "\n")
        (tree / "link").mkdir()
        for helper in ("declare-packages", "locachy_config.py", "locachy_sys.py", "locachy_upstream.py"):
            shutil.copyfile(SOURCE.parent / helper, tree / "link" / helper)
        (tree / "link/modules.json").write_text(json.dumps({"view": {"packages": ["libmupdf", "libraw"]}}))
        (tree / "link/declared-packages-baseline.json").write_text(
            json.dumps({"base": ["base"], "modules": {"view": ["libmupdf"]}}))
        (tree / "packages").write_text("base\n")
        return tree

    def test_combined_update_installs_the_source_first_then_plans_the_host_with_it(self):
        """The FV1 failure: recipes from the installed source (gate v1), the
        contract from the update's (v2), and a library the update's view
        needs declared nowhere. Now one source plans, builds and tests."""
        shutil.rmtree(self.src)
        shutil.copytree(self.source_update_fixture("libinput-circular-scroll-v1"), self.src)
        new = self.source_update_fixture("libinput-circular-scroll-v2")
        self.manifest.write_text("base\nlibmupdf\nlibinput\n")
        self.host = {"base": "1", "libmupdf": "1", "libinput": "1:1.32.0-1"}
        commit = "b" * 40
        update = [("old", commit, "new sources", "main")]
        self.patch("check_source_update", lambda: update[0] if update else None)
        self.patch("repo_updates", lambda: ([], {"base": "1", "libmupdf": "1", "libraw": "0.22-1"}))

        def candidates(recipes, installed):
            gate = json.loads(Path(recipes["libinput"], "upstream.json").read_text())["gate"]
            return {"libinput": {"baseline_dir": recipes["libinput"], "recipe_dir": recipes["libinput"],
                                 "candidate": {"candidate_id": "c", "package_version": "1:1.32.0-1",
                                               "source_version": "1.32.0-1", "upstream_tag": "1.32.0-1",
                                               "gate": gate}}}, {}
        self.patch("checked_local_candidates", candidates)
        contracts = []

        def snapshot(*args, test_source=None, missing=None, **kwargs):
            # What locachy-build --validate-prepared compares: the candidate's
            # gate (its recipe) and the id its contract writes (the tests).
            contracts.append((args[4]["libinput"]["candidate"]["gate"],
                              Path(test_source, "tools/contract-id").read_text().strip(), missing))
            return {"directory": "plan"}
        transaction = types.SimpleNamespace(snapshot=snapshot, file_hash=lambda path: "hash",
                                            write_json=lambda path, data: None)
        self.patch("helper_module", lambda name: transaction)
        self.patch("transaction_host_hash", lambda: "current")
        self.patch("local_record", lambda name: {})
        unbuilt = self.root / "source-unbuilt"
        self.patch("PLAN_FILE", str(self.root / "plan"))
        pkg.save_plan(pkg.plan())  # Check
        self.assertEqual(contracts[0][:2], ("libinput-circular-scroll-v1",) * 2)
        record = self.root / "declared-packages.json"
        commands = []

        def run(cmd, net=False):
            commands.append(cmd)
            if cmd[0] == "python3":  # declare-packages itself, its record in the scratch tree
                result = subprocess.run([sys.executable] + cmd[1:] + [str(record)], capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            return 0
        self.patch("run", run)

        def install_source(c):
            shutil.rmtree(self.src)
            shutil.copytree(new, self.src)
        self.patch("apply_source_update", install_source)

        class Exec(Exception):
            pass

        def execv(path, argv):
            raise Exec(path, argv)
        p = mock.patch.object(pkg.os, "execv", execv)
        p.start()
        self.addCleanup(p.stop)
        with contextlib.redirect_stdout(io.StringIO()) as out, self.assertRaises(Exec) as phase_two:
            pkg.cmd_apply(["host", "locachy"])
        self.assertEqual(phase_two.exception.args, (pkg.SELF, [pkg.SELF, "apply", "--after-source", "host", "locachy"]))
        self.assertEqual(commands, [["sh", os.path.join(str(self.src), "link/install-pkg-tools"), str(self.src)],
                                    ["python3", "-I", os.path.join(str(self.src), "link/declare-packages"),
                                     str(self.src), str(self.manifest)]])
        self.assertEqual(unbuilt.read_text(), commit + "\n")
        self.assertIn("libraw", pkg.load_manifest(str(self.manifest)))
        self.assertIn("===> locachy: source installed; the rest is checked again by the updated updater",
                      out.getvalue())
        # The updated updater: one source for recipes and contracts, the
        # declared library in the prepared transaction, the programs built.
        del update[:]
        applied = []
        self.patch("apply_target", lambda target, rows: applied.append(target) or 0)
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.cmd_apply(["host", "locachy"], after_source=True), 0)
        self.assertEqual(contracts[1], ("libinput-circular-scroll-v2", "libinput-circular-scroll-v2", ["libraw"]))
        self.assertEqual(applied, ["host", "locachy"])
        self.assertEqual(len(contracts), 3)  # Check, phase two, the plan after it
        rows, _ = pkg.read_plan(pkg.PLAN_FILE)
        self.assertIn(("locachy", "rebuild",
                       "its programs: not yet built from the installed LOCachy source (make.sh --boot)", "", ""), rows)

    def source_setup_failure_case(self, helper):
        """A helper fails after the source is recorded; a fresh Check and
        Apply, not the preserved old plan, must finish setup before the host."""
        self.record()
        self.patch("PLAN_FILE", str(self.root / "plan"))
        self.patch("repo_updates", lambda: ([], {"base": "1", "libraw": "0.22-1"}))
        commit = "b" * 40
        commands = []
        failed = [False]

        def run(command, net=False):
            commands.append(command)
            if command[0] == helper and not failed[0]:
                failed[0] = True
                return 1
            if command[0] == "python3":
                self.manifest.write_text("labwc-locachy\nlibraw\n")
            return 0
        self.patch("run", run)
        self.patch("apply_source_update", lambda c: pkg.write_commit(pkg.SOURCE_PENDING_FILE, c))
        rows = [("host", "repo", "base", "1", "2"), ("locachy", "rebuild", "new source", "old", commit)]
        pkg.save_plan(pkg.Plan(rows, pkg.plan_inputs()))
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.cmd_apply([]), 1)
        self.assertEqual(Path(pkg.SOURCE_PENDING_FILE).read_text(), commit + "\n")
        self.assertFalse(self.source_commit.exists())
        self.assertTrue(pkg.source_setup_pending())
        self.assertEqual(len(commands), 1 if helper == "sh" else 2)
        # The original failure plan is gone. A new Check must work even
        # while this process still has the old updater's helper modules.
        Path(pkg.PLAN_FILE).unlink()
        self.patch("check_source_update", lambda: self.fail("Check fetched a source during pending setup"))
        self.patch("checked_local_candidates", lambda *args: self.fail("Check used helpers before setup finished"))
        self.patch("repo_updates", lambda: self.fail("Check did repository work before setup finished"))
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.cmd_plan([]), 0)
        pending, _ = pkg.read_plan(pkg.PLAN_FILE)
        self.assertEqual(pkg.targets_of(pending), ["host", "locachy"])
        self.assertTrue(any("source setup did not finish" in r[2] for r in pending))
        commands.clear()

        class Exec(Exception):
            pass

        def execv(path, argv):
            raise Exec(path, argv)
        with mock.patch.object(pkg.os, "execv", execv), contextlib.redirect_stdout(io.StringIO()), \
                self.assertRaises(Exec) as phase_two:
            pkg.cmd_apply([])
        self.assertEqual(phase_two.exception.args, (pkg.SELF, [pkg.SELF, "apply", "--after-source"]))
        self.assertEqual([c[0] for c in commands], ["sh", "python3"])
        self.assertFalse(pkg.source_setup_pending())
        self.assertIn("libraw", pkg.load_manifest(str(self.manifest)))
        self.assertEqual(Path(pkg.SOURCE_UNBUILT_FILE).read_text(), commit + "\n")
        # Only after the retry succeeded may the refreshed host plan run.
        self.patch("repo_updates", lambda: ([], {"base": "1", "libraw": "0.22-1"}))
        self.patch("checked_local_candidates", lambda *args: ({}, {}))
        self.patch("check_source_update", lambda: None)
        applied = []
        self.patch("apply_target", lambda target, rows: applied.append(target) or 0)
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.cmd_apply([], after_source=True), 0)
        self.assertEqual(applied, ["host", "locachy"])

    def test_failed_helper_install_resumes_after_a_fresh_check(self):
        self.source_setup_failure_case("sh")

    def test_failed_declarations_resume_after_a_fresh_check(self):
        self.source_setup_failure_case("python3")

    def test_phase_two_does_not_apply_a_newer_source_discovered_at_refresh(self):
        self.record()
        self.patch("PLAN_FILE", str(self.root / "plan"))
        installed, newer = "b" * 40, "c" * 40
        self.source_commit.write_text(installed + "\n")
        Path(pkg.SOURCE_UNBUILT_FILE).write_text(installed + "\n")
        fetched = []
        applied = []
        self.patch("check_source_update", lambda: fetched.append(newer) or (installed[:7], newer, "newer", "main"))
        self.patch("apply_source_update", lambda c: self.fail("phase two applied an unselected newer source"))
        self.patch("host_databases_mismatch", lambda: None)

        def apply(target, rows):
            # The initial phase-two refresh must not fetch another source.
            self.assertEqual(fetched, [])
            applied.append((target, rows))
            return 0
        self.patch("apply_target", apply)
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.cmd_apply(["host", "locachy"], after_source=True), 0)
        self.assertEqual([t for t, _ in applied], ["locachy"])  # no host work in the refreshed plan
        self.assertFalse(any(r[4] == newer for _, rows in applied for r in rows))
        self.assertEqual(fetched, [newer])  # the final Check offers it for a later Apply
        remaining, _ = pkg.read_plan(pkg.PLAN_FILE)
        self.assertTrue(any(r[:2] == ("locachy", "rebuild") and r[4] == newer for r in remaining))
        self.assertEqual(self.source_commit.read_text(), installed + "\n")

    def test_unbuilt_source_is_built_even_against_the_same_host(self):
        self.record()
        unbuilt = self.root / "source-unbuilt"
        self.assertEqual(pkg.plan(), [])
        unbuilt.write_text("b" * 40 + "\n")
        self.assertEqual([r[:2] for r in pkg.plan()], [("locachy", "rebuild")])
        calls = []
        self.patch("run", lambda cmd, net=False: calls.append(cmd) or 0)
        self.patch("on_host_root", lambda: True)
        # The marker is cleared only for the tree the recorded commit names.
        self.patch("recorded_source_commit", lambda: "b" * 40)
        self.patch("extract_commit_src", lambda commit, dest=None: True if dest is None else shutil.copytree(self.src, dest, dirs_exist_ok=True))
        self.assertTrue(pkg.rebuild_locachy())
        self.assertEqual(calls, [["sh", os.path.join(str(self.src), "make.sh"), "--boot", "x86-64-v2", "x86-64-v2"]])
        self.assertFalse(unbuilt.exists())
        # A different tree than the one the commit names keeps the marker.
        unbuilt.write_text("b" * 40 + "\n")
        self.patch("extract_commit_src", lambda commit, dest=None: False if dest is None else (os.makedirs(dest, exist_ok=True),
                                                               Path(dest, "make.sh").write_text("other\n")))
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertFalse(pkg.rebuild_locachy())
        self.assertTrue(unbuilt.exists())
        # The build tool's own text must not clear the marker on its own.
        make = (SOURCE.parents[1] / "make.sh").read_text()
        self.assertNotIn('rm -f "$lib/source-unbuilt"', make)
        self.assertIn('python3 -I "$src/link/declare-packages" "$src" /etc/locachy/packages', make)

    def test_host_only_apply_keeps_the_installed_source_and_failed_source_stops(self):
        rows = [("host", "repo", "base", "1", "2"), ("locachy", "repo", "locachy-src", "old", "new"),
                ("locachy", "rebuild", "new source", "old", "c" * 40)]
        applied = []
        self.patch("read_plan", lambda path, **kwargs: (pkg.Plan(rows), "checked"))
        self.patch("apply_target", lambda target, r: applied.append(target) or 0)
        self.patch("plan", lambda: [])
        self.patch("save_plan", lambda r: None)
        self.patch("install_source_first", lambda c: self.fail("the source was installed for a host-only apply"))
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.cmd_apply(["host"]), 0)
        self.assertEqual(applied, ["host"])
        self.patch("install_source_first", lambda c: False)
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(pkg.cmd_apply([]), 1)
        self.assertEqual(applied, ["host"])  # nothing after a failed source
        self.assertIn("===> not done: locachy", out.getvalue())

    def test_check_uses_official_stable_recipe_not_optimized_build_release(self):
        (self.recipe / "upstream.json").write_text('{"package":"labwc"}\n')
        queries, prepared = [], []
        def info(name):
            queries.append(name)
            return ("extra", "0.20.2-1", "stable") if name == "extra/labwc" else \
                   ("cachyos-extra-v3", "0.20.2-1.1", "optimized")
        self.patch("repo_info", info)
        def prepare(*args, **kwargs):
            prepared.append((args, kwargs))
            return self.root / "locked/lock.json"
        upstream = types.SimpleNamespace(prepare_candidate=prepare, validate_candidate=lambda *args: {"candidate_id": "locked"})
        self.patch("helper_module", lambda name: upstream)
        selected, pins = pkg.checked_local_candidates({"labwc-locachy": str(self.recipe)}, self.host)
        self.assertEqual(queries, ["extra/labwc", "labwc"])
        self.assertEqual(prepared[0][0][2:4], ("cachyos-extra-v3", "0.20.2-1.1"))
        self.assertEqual(prepared[0][1]["stable_version"], "0.20.2-1")
        self.assertEqual(selected["labwc-locachy"]["candidate"]["candidate_id"], "locked")
        self.assertEqual(pins["labwc-locachy"], str(self.root / "locked/lock.json"))
        self.patch("repo_info", lambda name: ("extra-testing", "0.21-1", "testing"))
        with self.assertRaisesRegex(RuntimeError, "official extra stable source"):
            pkg.checked_local_candidates({"labwc-locachy": str(self.recipe)}, self.host)
        self.assertEqual(len(prepared), 1)

    def test_apply_uses_pinned_replacement_not_the_stale_promotion(self):
        (self.recipe / "upstream.json").write_text('{"schema":1}\n')
        self.patch("local_recipes", lambda build=True: self.fail("Apply used a stale active recipe"))
        calls = []
        self.patch("install_prepared_host", lambda reference, recipes: calls.append(recipes) or True)
        self.patch("repo_info", lambda name: self.fail("Apply re-resolved stable or target versions"))
        self.assertEqual(pkg.apply_target("host", pkg.Plan([], prepared={})), 0)
        self.assertEqual(calls, [{"labwc-locachy": str(self.recipe)}])

    def test_plan_recipe_change_same_version(self):
        self.record()
        (self.recipe / "guard.patch").write_text("new patch, same pkgver\n")
        rows = pkg.plan()
        self.assertIn(("host", "local", "labwc-locachy", "0.20.2-1.1", "local recipe or patch changed"), rows)
        self.assertTrue(any(r[0] == "locachy" for r in rows))

    def test_plan_rebuilds_locachy_built_against_another_host(self):
        self.record()
        self.built_host.write_text("host-older\n")
        self.assertEqual([r[:2] for r in pkg.plan()], [("locachy", "rebuild")])
        self.built_host.unlink()
        self.assertEqual([r[:2] for r in pkg.plan()], [("locachy", "rebuild")])

    def test_rebuild_locachy_only_on_the_host_and_when_the_host_changed(self):
        calls = []
        self.patch("run", lambda cmd, net=False: calls.append(cmd) or 0)
        self.patch("on_host_root", lambda: True)
        self.assertTrue(pkg.rebuild_locachy())
        self.assertEqual(calls, []) # built against the host as it is
        make = ["sh", os.path.join(str(self.src), "make.sh"), "--boot", "x86-64-v2", "x86-64-v2"]
        make_force = ["sh", os.path.join(str(self.src), "make.sh"), "--boot", "--force", "x86-64-v2", "x86-64-v2"]
        self.assertTrue(pkg.rebuild_locachy(force=True))
        self.assertEqual(calls, [make_force]) # no CPU recorded: the level's
        calls.clear()
        self.cpu.write_text("ivybridge\n")
        self.assertTrue(pkg.rebuild_locachy(force=True))
        self.assertEqual(calls, [make_force[:-1] + ["ivybridge"]])
        calls.clear()
        self.cpu.unlink()
        self.assertTrue(pkg.rebuild_locachy(force=True))
        self.assertEqual(calls, [make_force])
        self.built_host.write_text("host-older\n")
        self.assertEqual(pkg.apply_target("locachy", [("locachy", "rebuild", "its programs", "", "")]), 0)
        self.assertEqual(calls, [make_force, make])
        self.patch("on_host_root", lambda: False) # a container's or a build's root
        self.assertTrue(pkg.rebuild_locachy(force=True))
        self.assertEqual(len(calls), 2)

    def test_ime_deploy_subcommand_forces_redeploy_and_requires_root(self):
        calls = []
        self.patch("run", lambda cmd, net=False: calls.append(cmd) or 0)
        with mock.patch.object(os, "geteuid", return_value=0), \
             mock.patch.object(sys, "argv", ["locachy-pkg", "ime-deploy"]), \
             self.assertRaises(SystemExit) as ended:
            pkg.main()
        self.assertEqual(ended.exception.code, 0)
        self.assertEqual(len(calls), 1)
        self.assertEqual(calls[0][:2], ["python3", "-I"])
        self.assertTrue(calls[0][2].endswith("/locachy-ime-deploy"))
        self.assertEqual(calls[0][3:], ["--force"])
        with mock.patch.object(os, "geteuid", return_value=1000), \
             mock.patch.object(sys, "argv", ["locachy-pkg", "ime-deploy"]), \
             self.assertRaises(SystemExit) as refused:
            pkg.main()
        self.assertIn("needs root", str(refused.exception))

    def test_rebuild_cli_is_queued_and_external_hook_does_not_wait(self):
        accepted = []
        for ancestor in (False, True):
            with self.subTest(pacman_ancestor=ancestor):
                helper = types.SimpleNamespace(
                    execution_mode=lambda: "queue",
                    pacman_ancestor=lambda: ancestor,
                    submit=lambda kind, args, wait: accepted.append((kind, args, wait)) or 0)
                with mock.patch.object(pkg, "helper_module", return_value=helper), \
                     mock.patch.object(sys, "argv", ["locachy-pkg", "rebuild", "--force"]), \
                     mock.patch.object(pkg, "rebuild_locachy", side_effect=AssertionError("unqueued rebuild")), \
                     self.assertRaises(SystemExit) as ended:
                    pkg.main()
                self.assertEqual(ended.exception.code, 0)
                self.assertEqual(accepted[-1], ("locachy-rebuild", ["--force"], not ancestor))

    def test_apply_defers_every_rebuild_hook_and_builds_the_programs_once_last(self):
        """One Apply, several host transactions: each one's rebuild hook
        defers (a manual pacman's does not), and LOCachy's programs are built
        once, after the host AUR updates and containers; a failure on the way
        still ends in that rebuild, and one that fails is reported."""
        # The hook: deferred only for a pacman transaction that an Apply started.
        helper = types.SimpleNamespace(execution_mode=lambda: "job", pacman_ancestor=lambda: 4242,
                                       submit=lambda *a, **k: self.fail("a job inside the Apply job"))
        for env, rebuilds in (({pkg.REBUILD_DEFER_ENV: "1"}, 0), ({}, 1)):
            built = []
            with self.subTest(env=env), mock.patch.dict(os.environ, env), \
                    mock.patch.object(pkg, "helper_module", return_value=helper), \
                    mock.patch.object(pkg, "rebuild_locachy", lambda force=False: built.append(force) or True), \
                    mock.patch.object(sys, "argv", ["locachy-pkg", "rebuild"]), \
                    contextlib.redirect_stdout(io.StringIO()), self.assertRaises(SystemExit) as ended:
                pkg.main()
            self.assertEqual((ended.exception.code, len(built)), (0, rebuilds))
        rows = [("host", "repo", "base", "1", "2"), ("host", "aur", "tool", "1", "2"),
                ("hostbox", "rebuild", "base", "", ""),
                ("locachy", "rebuild", "its programs, against the updated host (make.sh --boot)", "", ""),
                ("box", "rebuild", "base", "", "")]
        (self.conf / "hostbox.conf").write_text('package="base"\nhost="1"\n')
        (self.conf / "box.conf").write_text('package="base"\n')
        events = []

        def apply(target, r):
            events.append((target, os.environ.get(pkg.REBUILD_DEFER_ENV)))
            if target == "host":
                self.built_host.write_text("host-before\n")  # the transaction changed the host
            return 0
        self.patch("read_plan", lambda path, **kwargs: (pkg.Plan(rows, prepared={}), "checked"))
        self.patch("apply_target", apply)
        self.patch("apply_optional_host_aur",
                   lambda names, failed: events.append(("aur", os.environ.get(pkg.REBUILD_DEFER_ENV))) or 0)
        self.patch("apply_container_targets",
                   lambda order, r, failed: events.append((tuple(order), os.environ.get(pkg.REBUILD_DEFER_ENV))) or 0)
        self.patch("check_aur_keys", lambda *args: 0)
        self.patch("plan", lambda: [])
        self.patch("save_plan", lambda r: None)
        self.patch("prune_caches", lambda: events.append(("clean", None)))
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(pkg.cmd_apply([]), 0)
        # Host-mode apps run before make.sh --boot; isolated containers run after it
        # so they always use the newly installed locachy-app and shared libraries.
        self.assertEqual(events, [
            ("host", "1"), ("aur", "1"), (("hostbox",), "1"), ("locachy", None), (("box",), None), ("clean", None),
        ])
        self.assertNotIn(pkg.REBUILD_DEFER_ENV, os.environ)
        self.assertIn("===> locachy: done", out.getvalue())
        # A failed locachy rebuild stops before isolated containers so stale locachy-app never runs.
        events.clear()
        self.patch("apply_target", lambda target, r: events.append((target, os.environ.get(pkg.REBUILD_DEFER_ENV))) or (1 if target == "locachy" else 0))
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(pkg.cmd_apply([]), 1)
        self.assertEqual(events, [("host", "1"), ("aur", "1"), (("hostbox",), "1"), ("locachy", None)])
        self.assertIn("isolated containers depend on the rebuilt LOCachy tools", out.getvalue())
        # A host target that dies on the way still gets the rebuild it deferred.
        rebuilt = []
        self.built_host.write_text("host-current\n")

        def dies(target, r):
            self.built_host.write_text("host-before\n")
            raise RuntimeError("transaction interrupted")
        self.patch("apply_target", dies)
        self.patch("rebuild_locachy", lambda force=False: rebuilt.append(force) or False)
        self.patch("on_host_root", lambda: True)  # only the host's own programs are rebuilt
        events.clear()
        with contextlib.redirect_stdout(io.StringIO()) as out, self.assertRaises(RuntimeError):
            pkg.cmd_apply([])
        self.assertEqual(rebuilt, [False])
        self.assertIn("===> locachy: not done", out.getvalue())
        self.assertNotIn(pkg.REBUILD_DEFER_ENV, os.environ)
        self.assertNotIn(("clean", None), events)

    def package_file(self, directory, name, version, **fields):
        """A package archive as makepkg writes its metadata: a real .PKGINFO
        that bsdtar reads (uncompressed; bsdtar detects that by content)."""
        lines = [f"pkgname = {name}", f"pkgver = {version}"]
        lines += [f"{key} = {value}" for key, values in fields.items() for value in values]
        data = ("\n".join(lines) + "\n").encode()
        path = Path(directory) / f"{name}-{version}-x86_64.pkg.tar.zst"
        with tarfile.open(path, "w") as tar:
            info = tarfile.TarInfo(".PKGINFO")
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
        return path

    def test_apply_end_deletes_the_package_files_nothing_installed_uses(self):
        """After an Apply a package file stays only while its exact version is
        installed on the host or in a container; a built package also stays as
        the newest build of what an installed one needs to be built again.
        Older versions, pacman's hash-named copies of LOCachy's own packages and
        unfinished downloads go. A running pacman or build leaves its cache."""
        db, cache, built, state = (self.root / "db/local", self.root / "pkg-cache",
                                   self.root / "built", self.root / "container-state")
        for directory in (db, cache, built):
            directory.mkdir(parents=True)
        for entry in ("foo-1.0-1", "bar-2:3.0-2", "app-2-1"):
            (db / entry).mkdir()
        (db / "ALPM_DB_VERSION").write_text("9\n")
        (self.conf / "box.conf").write_text('package="baz"\n')
        (self.conf / "vmapp.conf").write_text('vm="1"\n')  # a VM app has no container build
        # A container's database is at the host's path inside its root.
        (state / "box/upper" / str(db).lstrip("/") / "baz-1-1").mkdir(parents=True)
        (state / "vmapp/upper" / str(db).lstrip("/") / "qux-1-1").mkdir(parents=True)
        kept = ["foo-1.0-1-x86_64.pkg.tar.zst", "foo-1.0-1-x86_64.pkg.tar.zst.sig",
                "bar-2:3.0-2-any.pkg.tar.zst", "baz-1-1-x86_64_v3.pkg.tar.zst", "README"]
        gone = ["foo-0.9-1-x86_64.pkg.tar.zst", "foo-0.9-1-x86_64.pkg.tar.zst.sig",
                "foo-1.0-1-x86_64.locachy-0123456789ab.pkg.tar.zst", "qux-1-1-x86_64.pkg.tar.zst",
                "gone-1-1-x86_64.pkg.tar.zst.part"]
        for name in kept + gone:
            (cache / name).write_bytes(b"x" * 1024)
        (cache / "download-a1b2c3").mkdir()
        self.package_file(built, "app", "2-1", makedepend=["mk>=5"])
        self.package_file(built, "app", "1-1")
        self.package_file(built, "mk", "5-1", depend=["libx>=1"])
        self.package_file(built, "mk", "4-1")
        self.package_file(built, "libx-impl", "1-1", provides=["libx=1.5"])
        self.package_file(built, "orphan", "1-1")
        # The build user's home: its keyring stays, what builds left goes.
        home = self.root / "builder/home"
        for rel in (".gnupg/pubring.kbx", ".cache/go-build/00/x", "go/pkg/mod/m@v1/f.go",
                    ".local/share/pikaur/aur_repos/tool/PKGBUILD", "local/app/src/big"):
            (home / rel).parent.mkdir(parents=True, exist_ok=True)
            (home / rel).write_bytes(b"y" * 2048)
        (home / "go/pkg/mod/m@v1/f.go").chmod(0o444)
        (home / "go/pkg/mod/m@v1").chmod(0o555)  # Go's module cache is read-only
        for name, value in (("LOCAL_DB", str(db)), ("STATE_DIR", str(state)), ("BUILT_PACKAGES", str(built)),
                            ("BUILDER_DIR", str(self.root / "builder"))):
            self.patch(name, value)
        self.patch("on_host_root", lambda: True)
        self.patch("pacman_conf", lambda key: [str(cache)] if key == "CacheDir" else self.fail(key))
        with contextlib.redirect_stdout(io.StringIO()) as out:
            pkg.prune_caches()
        self.assertEqual(sorted(p.name for p in cache.iterdir()), sorted(kept + ["download-a1b2c3"]))
        self.assertEqual(sorted(p.name for p in built.iterdir()),
                         ["app-2-1-x86_64.pkg.tar.zst", "libx-impl-1-1-x86_64.pkg.tar.zst",
                          "mk-5-1-x86_64.pkg.tar.zst"])
        self.assertIn("===> cleaned:", out.getvalue())
        self.assertFalse((db.parent / "db.lck").exists())
        self.assertEqual(sorted(p.name for p in home.iterdir()), [".gnupg"])
        self.assertTrue((home / ".gnupg/pubring.kbx").is_file())
        # Pacman running (its database lock is there) and a build running: both caches stay.
        (cache / gone[0]).write_bytes(b"x")
        self.package_file(built, "orphan", "1-1")
        (db.parent / "db.lck").write_text("1\n")
        with pkg.locachy_config.file_lock(str(self.root / "builder/lock")), \
                contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()) as err:
            pkg.prune_caches()
        self.assertTrue((cache / gone[0]).exists())
        self.assertTrue((built / "orphan-1-1-x86_64.pkg.tar.zst").exists())
        self.assertIn("package cache not cleaned", err.getvalue())
        self.assertIn("a build is running", err.getvalue())
        # Not the host's root (a container, a build root, a test machine): nothing is touched.
        (db.parent / "db.lck").unlink()
        self.patch("on_host_root", lambda: False)
        pkg.prune_caches()
        self.assertTrue((cache / gone[0]).exists())

    def test_saving_a_plan_deletes_the_update_snapshots_nothing_names(self):
        """Each Check makes a prepared snapshot; once a plan is saved, only its
        own and those an installed package's record names stay."""
        parent = self.records / "transactions"
        for name in ("plan-saved", "plan-installed", "plan-old"):
            (parent / name / "prepared").mkdir(parents=True)
        (self.root / "elsewhere").mkdir()
        (parent / "plan-link").symlink_to(self.root / "elsewhere")
        self.record(artifact=str(parent / "plan-installed/prepared/labwc-locachy/labwc-locachy-0.20.2-1.1-x86_64.pkg.tar.zst"))
        self.patch("PLAN_FILE", str(self.root / "plan"))
        self.patch("on_host_root", lambda: True)
        pkg.save_plan(pkg.Plan([], {}, {"directory": str(parent / "plan-saved"), "sha256": "0" * 64}))
        self.assertEqual(sorted(p.name for p in parent.iterdir()), ["plan-installed", "plan-link", "plan-saved"])
        self.assertTrue((self.root / "elsewhere").is_dir())
        # A record that cannot be read: the snapshot it names is unknown, so none goes.
        (parent / "plan-old").mkdir()
        (self.records / "broken.json").write_text("{")
        with contextlib.redirect_stderr(io.StringIO()) as err:
            pkg.save_plan(pkg.Plan([], {}, None))
        self.assertIn("plan-old", [p.name for p in parent.iterdir()])
        self.assertIn("broken.json is unreadable", err.getvalue())

    def test_host_root_is_process_one_s_root_with_locachy_init(self):
        root = os.stat("/")
        other = os.stat(str(self.root))
        for exe, stats, expected in ((pkg.INIT, (root, root), True), ("/init", (root, root), True),
                                     ("/usr/bin/bash", (root, root), False),
                                     ("/usr/lib/systemd/systemd", (root, root), False),
                                     (pkg.INIT, (other, root), False), ("/init", (other, root), False)):
            with mock.patch.object(pkg.os, "readlink", lambda path, exe=exe: exe), \
                 mock.patch.object(pkg.os, "stat", lambda path, stats=stats: stats[0] if path == "/" else stats[1]):
                self.assertEqual(ON_HOST_ROOT(), expected, exe)

    def test_plan_toolchain_change_and_version_mismatch(self):
        self.record(host="older-build-host")
        self.assertIn("host libraries or build tools changed", pkg.plan()[0][4])
        self.record(version="0.20.1-1")
        self.assertIn("installed version differs", pkg.plan()[0][4])

    def test_repo_update_schedules_local_rebuild_after_pacman(self):
        self.record()
        self.patch("repo_updates", lambda: ([("base", "1", "2")], {"base": "2"}))
        rows = pkg.plan()
        self.assertTrue(any(r[:3] == ("host", "local", "labwc-locachy") for r in rows))
        calls = []
        self.patch("publish_merged", lambda: calls.append("publish the checked databases"))
        self.patch("run", lambda cmd, net=False: calls.append((cmd, net)) or 0)
        self.assertEqual(pkg.apply_target("host", rows), 0)
        # Not -Syu: the checked databases as the stack resolves them, then -Su on them.
        self.assertEqual(calls[0], "publish the checked databases")
        self.assertEqual(calls[1], (["pacman", "-Su", "--noconfirm", *OWN], True))
        self.assertEqual(calls[2][0], [pkg.BUILD_TOOL, "-i", "-r", "--local", "labwc-locachy"])

    def test_unpublished_databases_stop_the_host_update_before_pacman(self):
        calls = []
        def fail():
            raise RuntimeError("no checked repository databases; check for updates first")
        self.patch("publish_merged", fail)
        self.patch("run", lambda cmd, net=False: calls.append(cmd) or 0)
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            self.assertEqual(pkg.apply_target("host", [("host", "repo", "base", "1", "2")]), 1)
        self.assertEqual(calls, [])
        self.assertIn("repository databases not published", err.getvalue())

    def test_apply_rechecks_library_changes_not_in_plan(self):
        self.record(host="old")
        calls = []
        self.patch("run", lambda cmd, net=False: calls.append(cmd) or 0)
        self.assertEqual(pkg.apply_target("host", []), 0)
        self.assertEqual(calls[-1], [pkg.BUILD_TOOL, "-i", "-r", "--local", "labwc-locachy"])

    def test_missing_recipe_never_falls_back_to_aur(self):
        self.record()
        (self.recipe / "PKGBUILD").unlink()
        calls = []
        self.patch("run", lambda cmd, net=False: calls.append(cmd) or 0)
        rows = [("host", "local", "labwc-locachy", "0.20.2-1.1", "patch changed")]
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(pkg.apply_target("host", rows), 1)
        self.assertEqual(calls, [["pacman", "-Su", "--noconfirm", *OWN]])

    def test_disappeared_recipe_stays_local_in_plan_and_info(self):
        self.record()
        (self.recipe / "PKGBUILD").unlink()
        rows = pkg.plan()
        self.assertIn(("host", "local", "labwc-locachy", "0.20.2-1.1",
                       "local recipe is missing, no selected repository has it; remove the package"), rows)
        self.patch("aur_info", lambda names: self.fail("local package queried in AUR"))
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            pkg.cmd_info(["labwc-locachy"])
        self.assertIn("\tlocal\tLOCachy\t0.20.2-1.1\tlocal recipe is missing", output.getvalue())

    def test_a_withdrawn_build_is_the_repositories_package_for_every_query(self):
        """Its recipe gone and the repositories having it, a recorded package is no local one any more: nothing asks for
        its recipe, the update replaces the build, and only a replaced build is forgotten. The transactions
        themselves are test-update-transaction.py's (WithdrawnBuild)."""
        ours, theirs = "1:3.17.3-2", "3.17.4-1"
        self.record()
        self.patch("repo_info", lambda name, **how: ("extra", theirs, "A tool") if name == "tool" else None)
        self.patch("transaction_closure", lambda names, *, resolve=False: names == ["tool"] if resolve else set(names))
        self.patch("aur_info", lambda names: self.fail(f"unexpected AUR lookup {names}"))
        kept = [self.records / rel for rel in ("tool.json", "tool.build.json", "upstream/tool/candidates/a/lock.json",
                                               "last-good/tool/record.json")]
        for path in kept:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(json.dumps({"name": "tool", "version": ours, "artifact": "tool.pkg.tar.zst"}))
        self.host["tool"] = ours
        self.assertEqual(pkg.local_names(), {"labwc-locachy"})
        self.assertEqual(pkg.local_rebuilds(pkg.local_recipes(build=False), self.host), [])
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(pkg.cmd_info(["tool"]), 0)
        self.assertEqual(out.getvalue(), f"tool\trepo\textra\t{theirs}\tA tool\t{ours}\n")
        # Removed earlier and wanted again: from the repository, whatever the old record says.
        self.assertEqual(pkg.unknown_packages(["tool"]), [])
        installs = []
        self.patch("run_pacman", lambda argv, **how: installs.append(argv) or True)
        self.patch("module_definitions", dict)
        self.patch("gpu_packages", lambda *args: [])
        self.patch("package_depends", lambda *args: [])
        self.assertEqual(pkg.install_missing(["tool"], {}), 0)
        self.assertEqual(installs, [["pacman", "-S", "--needed", "--noconfirm", *OWN, "tool"]])
        for installed, replaced in (({"tool": ours}, True), ({"tool": "3.17.3-1"}, True), ({"tool": theirs}, False), ({}, False)):
            with self.subTest(installed=installed):
                self.assertEqual(pkg.withdrawn_packages(installed), {"tool": theirs} if replaced else {})
        # A build with the repository's very version is told by its record.
        (self.records / "tool.json").write_text(json.dumps({"name": "tool", "version": theirs, "artifact": "tool.pkg.tar.zst"}))
        self.assertEqual(pkg.withdrawn_packages({"tool": theirs}), {"tool": theirs})
        self.patch("BUILT_PACKAGES", str(self.root / "built"))
        kept.append(self.root / "built/tool.pkg.tar.zst")
        kept[-1].parent.mkdir()
        kept[-1].touch()
        # Another recipe makes it, or its own is there again: not withdrawn.
        for recipe, packages in (("bundle", ["bundle", "tool"]), ("tool", ["tool"])):
            directory = self.src / "pkgbuilds" / recipe
            directory.mkdir()
            (directory / "upstream.json").write_text(json.dumps({"schema": 1, "provider": "git", "packages": packages}))
            with self.subTest(recipe=recipe):
                self.assertEqual(pkg.withdrawn_packages(), {})
                self.assertIn("tool", pkg.local_names({}))
            shutil.rmtree(directory)
        # Not replaced (the transaction failed): all of it stays. Replaced: all of it goes, and nothing else. What
        # depends on it is built again for the replacement, not already for the missing recipe.
        upstream = types.SimpleNamespace(build_fingerprint=lambda path, local, db: sorted(local))
        for version, stays in ((ours, True), (theirs, False)):
            self.host["tool"] = version
            with contextlib.redirect_stdout(io.StringIO()) as out:
                pkg.forget_withdrawn()
            with mock.patch.object(pkg, "helper_module", lambda name: upstream):
                self.assertEqual(LocalPackages.original_build_hash(str(self.recipe)), ["labwc-locachy", *(["tool"] if stays else [])])
            self.assertEqual([path.exists() for path in kept], [stays] * len(kept), version)
            self.assertEqual("tool is the repository's package again" in out.getvalue(), not stays)
        self.assertTrue((self.records / "labwc-locachy.json").exists())
        self.patch("repo_updates", lambda: ([], {"base": "1", "tool": theirs}))
        self.assertEqual(pkg.plan(), [])

    def test_local_ownership_does_not_resolve_effective_build_recipes(self):
        bundle = self.src / "pkgbuilds" / "bundle"
        bundle.mkdir()
        (bundle / "upstream.json").write_text(json.dumps({"schema": 1, "provider": "git", "packages": ["bundle", "split-out"]}))
        self.patch("local_recipes", lambda **how: self.fail("ownership only needs the baseline declarations"))
        self.assertEqual(pkg.local_names(), {"labwc-locachy", "bundle", "split-out"})

    def test_fingerprint_is_the_recipes_and_excludes_local_outputs(self):
        self.patch("build_host_hash", LocalPackages.original_build_hash)
        seen = []
        upstream = types.SimpleNamespace(build_fingerprint=lambda path, local, db: seen.append((path, local, db)) or "f")
        self.patch("helper_module", lambda name: upstream)
        self.assertEqual(pkg.build_host_hash(str(self.recipe), pkg.local_recipes()), "f")
        self.assertEqual(seen, [(str(self.recipe), {"labwc-locachy"}, pkg.LOCAL_DB)])

    def test_status_reports_local_rebuild_without_mutation(self):
        self.record(host="old")
        self.patch("load_manifest", lambda: ["labwc-locachy"])
        self.patch("load_installed_db", lambda: ({"labwc-locachy": []}, {"labwc-locachy": ["labwc-locachy"]}, {"labwc-locachy"}))
        with mock.patch.object(pkg.subprocess, "check_output", return_value=""):
            output = io.StringIO()
            with contextlib.redirect_stdout(output):
                self.assertEqual(pkg.cmd_status(machine=True), 0)
        self.assertIn("local-rebuild\tlabwc-locachy", output.getvalue())
        self.assertEqual(self.manifest.read_text(), "# keep this\nlabwc-locachy\n")
        self.assertFalse(self.marker.exists())

    def source_origin(self):
        """update_repo: a git repository whose src/ is the installed source
        (one commit, returned), and git in it."""
        self.patch("in_net", lambda cmd: cmd)
        (self.src / "make.sh").write_text("#!/bin/sh\nexit 0\n")
        (self.src / "make.sh").chmod(0o755)
        origin = self.root / "origin"
        (origin / "src").mkdir(parents=True)
        for p in self.src.rglob("*"):
            rel = p.relative_to(self.src)
            dst = origin / "src" / rel
            if p.is_dir():
                dst.mkdir(parents=True, exist_ok=True)
            else:
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_bytes(p.read_bytes())
                dst.chmod(p.stat().st_mode & 0o777)
        git = lambda *a: pkg.subprocess.run(["git", "-C", str(origin), *a], check=True, capture_output=True, text=True).stdout.strip()
        git("init", "-b", "main")
        git("config", "user.name", "Test")
        git("config", "user.email", "test@example.com")
        git("add", "-A")
        git("commit", "-m", "Initial release")
        self.rc.write_text(f'update_repo="file://{origin}"\n')
        return origin, git, git("rev-parse", "HEAD")

    def test_source_commit_is_recorded_only_once_its_update_has_all_been_applied(self):
        """The installed commit is the one whose update finished: not the one
        fetched, nor the one put in place by an Apply that then stopped (its
        builds waiting for source signing keys), nor the one a Check finds
        already in place; once a later Apply has done the rest, that one."""
        self.record()
        self.patch("PLAN_FILE", str(self.root / "plan"))
        origin, git, c1 = self.source_origin()
        self.assertEqual(pkg.plan(), [])
        self.assertEqual(self.source_commit.read_text(), c1 + "\n")
        # c2 changes the compositor's patch: its package is built again.
        (origin / "src/pkgbuilds/labwc-locachy/guard.patch").write_text("patch version two\n")
        git("commit", "-qam", "Change the compositor patch")
        c2 = git("rev-parse", "HEAD")
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.cmd_plan([]), 0)  # Check: fetched, nothing installed
        self.assertEqual(self.source_commit.read_text(), c1 + "\n")
        self.assertFalse(Path(pkg.SOURCE_PENDING_FILE).exists())
        self.patch("run", lambda cmd, net=False: 0)  # install-pkg-tools, declare-packages

        class Exec(Exception):
            pass

        def execv(path, argv):
            raise Exec(path, argv)
        p = mock.patch.object(pkg.os, "execv", execv)
        p.start()
        self.addCleanup(p.stop)
        with contextlib.redirect_stdout(io.StringIO()), self.assertRaises(Exec):
            pkg.cmd_apply([])  # its source and updater first
        self.assertEqual((self.src / "pkgbuilds/labwc-locachy/guard.patch").read_text(), "patch version two\n")
        self.assertEqual(self.source_commit.read_text(), c1 + "\n")
        self.assertEqual(Path(pkg.SOURCE_PENDING_FILE).read_text(), c2 + "\n")
        # Phase two: the host's build stops for a source signing key.
        applied = []

        def stopped(target, rows):
            applied.append(target)
            print("Source key to trust: example 3C2C43D9447D5938EF4551EBE23B7E70B467F0BF")
            return 1
        self.patch("apply_target", stopped)
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.cmd_apply([], after_source=True), 1)
        self.assertEqual(applied, ["host"])
        self.assertEqual(self.source_commit.read_text(), c1 + "\n")
        # A Check finds c2's tree in place: still not installed, and it says so.
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.cmd_plan([]), 0)
        self.assertEqual(self.source_commit.read_text(), c1 + "\n")
        rows, _ = pkg.read_plan(pkg.PLAN_FILE)
        self.assertEqual(pkg.targets_of(rows), ["host", "locachy"])
        self.assertIn(("locachy", "note", f"source {c2[:7]} installed, its update not finished "
                       f"(last applied: {c1[:7]})", "", ""), rows)
        # The key trusted; Apply builds the package and the programs: c2 is installed.
        unbuilt = Path(pkg.SOURCE_UNBUILT_FILE)

        def apply(target, rows):
            applied.append(target)
            if target == "host":
                self.record()
            elif target == "locachy":
                unbuilt.unlink()  # make.sh --boot
            return 0
        self.patch("apply_target", apply)
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(pkg.cmd_apply([]), 0)
        self.assertEqual(applied, ["host", "host", "locachy"])
        self.assertIn(f"===> locachy: source {c2[:7]} applied\n", out.getvalue())
        self.assertEqual(self.source_commit.read_text(), c2 + "\n")
        self.assertFalse(Path(pkg.SOURCE_PENDING_FILE).exists())
        self.assertEqual(pkg.read_plan(pkg.PLAN_FILE)[0], [])
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(pkg.cmd_apply([]), 0)  # once more
        self.assertEqual((out.getvalue(), len(applied)), ("Everything is up to date.\n", 3))

    def test_the_end_of_an_apply_holds_without_the_network_and_checks_again_with_it(self):
        """Process 1 restarts the network service at that moment. What was done and that the
        source is installed is recorded first, from what is known here; the check online comes
        after the wait, and nothing of the record is lost when it fails or is left out."""
        self.patch("PLAN_FILE", str(self.root / "plan"))
        self.patch("on_host_root", lambda: True)
        self.patch("print_update_state", lambda started: None)
        self.patch("prune_caches", lambda: None)
        c1, c2 = "b" * 40, "c" * 40
        rows = [("host", "repo", "base", "1", "2"), ("locachy", "rebuild", "its programs, against the updated host", "", ""),
                ("alpha", "state", "closed", "", ""), ("alpha", "repo", "a", "1", "2"),
                ("beta", "state", "closed", "", ""), ("beta", "repo", "b", "1", "2"), ("gamma", "repo", "c", "1", "2")]
        left = [r for r in rows if r[1] == "state" or r[0] in ("beta", "gamma")]
        before_containers = [r for r in rows if r[1] == "state" or r[0] in ("alpha", "beta", "gamma")]
        newer = [("host", "repo", "base", "2", "3")]
        network = {"owner": ":1.5", "State": 70, "Connectivity": 4, "Startup": False}
        self.patch("apply_target", lambda target, r: 0)
        self.patch("apply_container_targets", lambda targets, r, failed: failed.append("beta") or 1)
        for name in ("alpha", "beta", "gamma"):
            (self.conf / (name + ".conf")).write_text(f'package="{name}"\n')
        offline = RuntimeError("Could not resolve host: github.com")
        for restored, found, expected, said in (
                ("", newer, newer, "one more check follows"),
                ("", offline, left, "this check failed: Could not resolve host: github.com"),
                ("the network did not come back", None, left, "not checked once more: the network did not come back"),
                (KeyboardInterrupt(), None, before_containers, "not checked once more: stopped")):
            with self.subTest(restored=restored, found=found):
                self.source_commit.write_text(c1 + "\n")
                Path(pkg.SOURCE_PENDING_FILE).write_text(c2 + "\n")
                pkg.save_plan(pkg.Plan(rows, pkg.plan_inputs(), None, "2026-01-02 03:04"))
                order = []

                def wait(before, state_file, since):
                    order.append("wait")
                    self.assertEqual((before, state_file), (network, pkg.UPDATE_STATE))
                    recorded, checked = pkg.read_plan(pkg.PLAN_FILE, validate=True)
                    # Host and locachy are already settled before waiting for the network
                    # ahead of isolated container builds and the closing online check.
                    self.assertEqual((recorded, checked), (before_containers, "2026-01-02 03:04"))
                    self.assertEqual(self.source_commit.read_text(), c2 + "\n")
                    if isinstance(restored, BaseException):
                        raise restored
                    return restored

                def check():
                    order.append("check")
                    if isinstance(found, Exception):
                        raise found
                    return pkg.Plan(found, pkg.plan_inputs())
                self.patch("plan", check)
                output = io.StringIO()
                with mock.patch.object(pkg.locachy_network, "wait_restored", wait), \
                        mock.patch.object(pkg.locachy_network, "nm_state", lambda: dict(network)), \
                        contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
                    self.assertEqual(pkg.cmd_apply(["host", "locachy", "alpha", "beta"]), 1)
                self.assertEqual(order, ["wait", "check"] if found else ["wait"], output.getvalue())
                self.assertEqual(pkg.read_plan(pkg.PLAN_FILE)[0], expected)
                self.assertFalse(Path(pkg.SOURCE_PENDING_FILE).exists())
                self.assertIn("the rest of the update is complete", output.getvalue())
                self.assertIn(said, output.getvalue())
                want_not_done = "===> not done: alpha beta" if isinstance(restored, KeyboardInterrupt) else "===> not done: beta"
                self.assertIn(want_not_done, output.getvalue())

    def test_github_source_and_recipe_update_and_trusted_signers(self):
        self.record()
        origin, git, c1 = self.source_origin()

        # Identical tree: no update planned, and source-commit is recorded.
        self.assertEqual(pkg.plan(), [])
        self.assertEqual(self.source_commit.read_text().strip(), c1)

        # Another branch is ignored until rc.conf follows it; a bad name is refused.
        git("checkout", "-q", "-b", "next")
        (origin / "src/machines").mkdir(exist_ok=True)
        (origin / "src/machines/next-only.conf").write_text('description="Next only"\n')
        git("add", "-A")
        git("commit", "-m", "Next branch only")
        c_next = git("rev-parse", "HEAD")
        git("checkout", "-q", "main")
        self.assertEqual(pkg.plan(), [])
        self.rc.write_text(f'update_repo="file://{origin}"\nupdate_branch="next"\n')
        rows = pkg.plan()
        self.assertIn(("locachy", "rebuild", "new source and recipes from branch next (make.sh --boot)",
                       c1[:7], c_next), rows)
        for bad in ("--upload-pack=x", "a..b", "main.lock", "x//y"):
            self.rc.write_text(f'update_repo="file://{origin}"\nupdate_branch="{bad}"\n')
            with self.assertRaisesRegex(RuntimeError, "not a branch name"):
                pkg.plan()
        self.rc.write_text(f'update_repo="file://{origin}"\n')

        # Upstream adds a machine profile and updates make.sh (app presets
        # are not the source's: test-apps-catalog.py).
        (origin / "src/machines").mkdir(exist_ok=True)
        (origin / "src/machines/x13.conf").write_text('description="ThinkPad X13"\n')
        (origin / "src/make.sh").write_text("#!/bin/sh\n# v2\nexit 0\n")
        (origin / "src/make.sh").chmod(0o755)
        git("add", "-A")
        git("commit", "-m", "Add the X13 machine profile")
        c2 = git("rev-parse", "HEAD")

        rows = pkg.plan()
        self.assertIn(("locachy", "repo", "locachy-src", c1[:7], f"{c2[:7]} (Add the X13 machine profile)"), rows)
        self.assertIn(("locachy", "rebuild", "new source and recipes from branch main (make.sh --boot)", c1[:7], c2), rows)

        rebuilt = []
        # Production order: the source and its helpers first (install_source_first),
        # then the programs, which clear the marker only for the checked tree.
        self.patch("run", lambda cmd, net=False: 0)
        self.patch("rebuild_locachy", lambda force=False: rebuilt.append(force) or pkg.source_built(str(self.src)) == 0)
        self.assertTrue(pkg.install_source_first(c2))
        self.assertEqual(pkg.apply_target("locachy", [("locachy", "rebuild", "its programs", "", "")]), 0)
        self.assertEqual(rebuilt, [False])  # the programs' own build, without a further source install
        self.assertTrue((self.src / "machines/x13.conf").is_file())
        self.assertEqual(self.source_commit.read_text().strip(), c1)  # in place, not yet all applied
        self.assertEqual(Path(pkg.SOURCE_PENDING_FILE).read_text().strip(), c2)
        self.record()
        self.assertEqual(pkg.settle_source_update(pkg.plan()), [])
        self.assertEqual(self.source_commit.read_text().strip(), c2)
        self.assertFalse(Path(pkg.SOURCE_PENDING_FILE).exists())

        # If a newer commit lands while the previous source update is still
        # unfinished, applying the newer source replaces the unfinished journal
        # and staging directory rather than getting permanently stuck.
        (origin / "src/machines/x13-v2.conf").write_text('description="ThinkPad X13 v2"\n')
        git("add", "-A")
        git("commit", "-m", "Add X13 v2")
        c3 = git("rev-parse", "HEAD")
        pkg.plan()
        self.assertTrue(pkg.install_source_first(c3))
        self.assertTrue((self.src / "machines/x13-v2.conf").is_file())
        (origin / "src/machines/x13-v3.conf").write_text('description="ThinkPad X13 v3"\n')
        git("add", "-A")
        git("commit", "-m", "Add X13 v3")
        c4 = git("rev-parse", "HEAD")
        pkg.plan()
        self.assertTrue(pkg.install_source_first(c4))
        self.assertTrue((self.src / "machines/x13-v3.conf").is_file())
        self.assertEqual(Path(pkg.SOURCE_PENDING_FILE).read_text().strip(), c4)
        self.assertEqual(pkg.source_journal()["commit"], c4)
        self.assertEqual([p.name for p in self.src.parent.glob(".locachy-source-*")],
                         [Path(pkg.source_journal()["work"]).name])
        self.assertEqual(pkg.apply_target("locachy", [("locachy", "rebuild", "its programs", "", "")]), 0)
        self.assertEqual(pkg.settle_source_update(pkg.plan()), [])
        self.assertEqual(self.source_commit.read_text().strip(), c4)
        self.assertFalse(Path(pkg.SOURCE_PENDING_FILE).exists())

        # When trusted-signers is populated, an unsigned commit is rejected.
        self.signers.write_text("user@example.com ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\n")
        (origin / "src/machines/untrusted.conf").write_text('description="bad"\n')
        git("add", "-A")
        git("commit", "-m", "Unsigned change")
        with self.assertRaisesRegex(RuntimeError, "signature verification"):
            pkg.plan()

    def test_source_update_takes_the_source_and_updater_without_checking_anything_else(self):
        """The fallback entry: LOCachy's source and its updater tools, alone.
        Check's inputs (repositories, local recipes, AUR, the host's and the
        containers' packages) are not read at all."""
        self.record()
        origin, git, c1 = self.source_origin()
        (origin / "src/machines").mkdir(exist_ok=True)
        (origin / "src/machines/x13.conf").write_text('description="ThinkPad X13"\n')
        git("add", "-A")
        git("commit", "-m", "Add the X13 machine profile")
        c2 = git("rev-parse", "HEAD")

        def refused(name):
            def fail(*args, **kwargs):
                raise AssertionError(f"{name} is not read by a source update")
            return fail
        for name in ("plan", "repo_updates", "checked_local_candidates", "aur_versions", "local_packages"):
            self.patch(name, refused(name))
        helpers = []
        self.patch("run", lambda cmd, net=False: helpers.append(cmd) or 0)
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.cmd_source_update([]), 0)
        self.assertEqual(helpers, [["sh", os.path.join(pkg.SRC, "link/install-pkg-tools"), pkg.SRC],
                                   ["python3", "-I", os.path.join(pkg.SRC, "link/declare-packages"), pkg.SRC,
                                    pkg.MANIFEST]])
        self.assertTrue((self.src / "machines/x13.conf").is_file())
        self.assertEqual(Path(pkg.SOURCE_PENDING_FILE).read_text().strip(), c2)
        self.assertEqual(Path(pkg.SOURCE_UNBUILT_FILE).read_text().splitlines(), [c2])  # helpers done
        self.assertNotEqual(pkg.recorded_source_commit(), c2)  # not applied yet
        self.assertNotEqual(pkg.source_state(), "ready")

        # Again, with the same commit: only the tools are updated; nothing moves.
        helpers.clear()
        with contextlib.redirect_stdout(io.StringIO()) as again:
            self.assertEqual(pkg.cmd_source_update([]), 0)
        self.assertEqual(len(helpers), 2)
        self.assertIn("updater tools updated", again.getvalue())
        self.assertEqual(Path(pkg.SOURCE_PENDING_FILE).read_text().strip(), c2)

        # Pending setup from a failed earlier run is retried and cleared.
        pkg.write_source_unbuilt(c2, pending=True)
        self.assertTrue(pkg.source_setup_pending())
        helpers.clear()
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.cmd_source_update([]), 0)
        self.assertFalse(pkg.source_setup_pending())
        self.assertEqual(Path(pkg.SOURCE_UNBUILT_FILE).read_text().splitlines(), [c2])
        self.assertEqual(len(helpers), 2)

        # Already applied and settled: verifies tools without marking unbuilt.
        Path(pkg.SOURCE_UNBUILT_FILE).unlink()
        self.assertTrue(pkg.finish_source_update())
        self.assertEqual(pkg.source_state(), "ready")
        helpers.clear()
        with contextlib.redirect_stdout(io.StringIO()) as settled:
            self.assertEqual(pkg.cmd_source_update([]), 0)
        self.assertEqual(len(helpers), 2)
        self.assertIn("already installed", settled.getvalue())
        self.assertEqual(pkg.source_state(), "ready")
        self.assertFalse(Path(pkg.SOURCE_UNBUILT_FILE).exists())

        # An interrupted publishing journal without source-unbuilt still reports setup, not finalize.
        work = Path(os.path.dirname(os.path.abspath(pkg.SRC))) / ".locachy-source-test"
        (work / "new").mkdir(parents=True)
        jpath = Path(pkg.SOURCE_PENDING_FILE + ".journal.json")
        pkg.state.write_json(jpath, {"schema": 1, "source": os.path.abspath(pkg.SRC), "work": str(work),
                                     "commit": c2, "tree": pkg.source_tree_digest(pkg.SRC), "phase": "publishing"})
        self.assertEqual(pkg.source_state(), "setup")
        jpath.unlink()
        shutil.rmtree(work)

        with contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(pkg.cmd_source_update(["--now"]), 2)  # no options: one fixed job

    def test_source_update_enforces_signers_and_invalidates_stale_plan(self):
        self.record()
        self.patch("PLAN_FILE", str(self.root / "plan"))
        origin, git, c1 = self.source_origin()
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.cmd_plan([]), 0)
        # Disabling update_repo refuses without changing anything.
        self.rc.write_text('update_repo="off"\n')
        err = io.StringIO()
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
            self.assertEqual(pkg.cmd_source_update([]), 1)
        self.assertIn("source updates are disabled", err.getvalue())
        self.rc.write_text(f'update_repo="file://{origin}"\n')

        # Unsigned commit with trusted-signers is refused before modifying SRC.
        (origin / "src/machines").mkdir(exist_ok=True)
        (origin / "src/machines/x13.conf").write_text('description="ThinkPad X13"\n')
        git("add", "-A")
        git("commit", "-m", "Add X13")
        self.signers.write_text("user@example.com ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\n")
        err = io.StringIO()
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
            self.assertEqual(pkg.cmd_source_update([]), 1)
        self.assertIn("signature verification", err.getvalue())
        self.assertFalse((self.src / "machines/x13.conf").exists())
        self.signers.unlink()

        # Once installed, the earlier plan's input binding is rejected until Check runs again.
        self.patch("run", lambda cmd, net=False: 0)
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.cmd_source_update([]), 0)
        with self.assertRaisesRegex(RuntimeError, "update plan inputs changed"):
            pkg.read_plan(pkg.PLAN_FILE, validate=True)

    def test_source_update_says_why_the_repository_is_unreachable_and_changes_nothing(self):
        self.record()
        self.patch("in_net", lambda cmd: cmd)
        gone = self.root / "gone"
        self.rc.write_text(f'update_repo="file://{gone}"\nupdate_branch="main"\n')
        before = self.source_commit.read_text() if self.source_commit.exists() else None
        err = io.StringIO()
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
            self.assertEqual(pkg.cmd_source_update([]), 1)
        self.assertIn("locachy-pkg: source update failed: could not fetch", err.getvalue())
        self.assertIn(f"file://{gone} (main)", err.getvalue())
        self.assertFalse(Path(pkg.SOURCE_PENDING_FILE).exists())
        self.assertEqual(self.source_commit.read_text() if self.source_commit.exists() else None, before)

    def test_source_update_cli_is_one_fixed_queued_job(self):
        accepted = []
        helper = types.SimpleNamespace(
            execution_mode=lambda: "queue",
            pacman_ancestor=lambda: False,
            submit=lambda kind, args, wait: accepted.append((kind, args, wait)) or 0)
        with mock.patch.object(pkg, "helper_module", return_value=helper), \
             mock.patch.object(sys, "argv", ["locachy-pkg", "source-update"]), \
             mock.patch.object(pkg, "cmd_source_update", side_effect=AssertionError("unqueued source update")), \
             mock.patch.object(pkg.os, "geteuid", return_value=0), \
             self.assertRaises(SystemExit) as ended:
            pkg.main()
        self.assertEqual(ended.exception.code, 0)
        self.assertEqual(accepted, [("locachy-source", [], True)])
        with mock.patch.object(pkg, "helper_module", return_value=helper), \
             mock.patch.object(sys, "argv", ["locachy-pkg", "source-update", "--now"]), \
             mock.patch.object(pkg.os, "geteuid", return_value=0), \
             self.assertRaises(SystemExit) as refused:
            pkg.main()
        self.assertNotEqual(refused.exception.code, 0)
        self.assertEqual(len(accepted), 1)

    def test_upstream_requests_are_made_again_and_say_why_they_failed(self):
        self.patch("in_net", lambda cmd: cmd)
        self.patch("time", types.SimpleNamespace(sleep=lambda s: None, monotonic=lambda: 0))
        answers = []

        def curl(command, **kwargs):
            curl_idx = command.index("curl")
            self.assertIn("--disable", command[curl_idx:])
            self.assertIn("--tlsv1.2", command[curl_idx:])
            self.assertIn("--max-time", command[curl_idx:])
            self.assertEqual((kwargs["deadline"], kwargs["max_output"], kwargs["check"]), (7, 10, False))
            return answers.pop(0)
        self.enterContext(mock.patch.object(pkg.lsys, "capture_command", curl))
        dropped = subprocess.CompletedProcess([], 35, b"", b"curl: (35) TLS connect error\n")
        answers[:] = [dropped, dropped, subprocess.CompletedProcess([], 0, b"{}", b"")]
        self.assertEqual(pkg.fetch_upstream("https://example.org/a", max_bytes=10, timeout=5), b"{}")
        answers[:] = [dropped, dropped, dropped]
        with self.assertRaisesRegex(RuntimeError, "https://example.org/a: curl: \\(35\\) TLS connect error"):
            pkg.fetch_upstream("https://example.org/a", max_bytes=10, timeout=5)
        answers[:] = [subprocess.CompletedProcess([], 63, b"", b"curl: (63) too big\n"), dropped]
        with self.assertRaisesRegex(RuntimeError, "more than 10 bytes"):
            pkg.fetch_upstream("https://example.org/a", max_bytes=10, timeout=5)
        self.assertEqual(len(answers), 1)  # too big: not asked again

    def test_unreachable_source_repo_is_a_note_in_the_plan(self):
        self.record()
        self.patch("in_net", lambda cmd: cmd)
        gone = self.root / "gone"
        self.rc.write_text(f'update_repo="file://{gone}"\n')
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            rows = pkg.plan()
        self.assertEqual(len(rows), 1, rows)
        target, kind, what, old, new = rows[0]
        self.assertEqual((target, kind, old, new), ("locachy", "note", "", ""))
        self.assertTrue(what.startswith(f"source not checked: could not fetch file://{gone} (main): "), what)
        self.assertIn("locachy-pkg: LOCachy source not checked: could not fetch", err.getvalue())
        self.assertEqual(pkg.targets_of(rows), [])  # nothing to apply
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            pkg.print_plan(rows, "2026-10-27 10:00")
        self.assertIn("Note: locachy " + what + "\n", out.getvalue())
        self.assertIn("Everything is up to date.", out.getvalue())
        with mock.patch.dict(os.environ, {"LOCACHY_UPDATE_STRICT": "1"}), contextlib.redirect_stderr(io.StringIO()), \
             self.assertRaisesRegex(RuntimeError, "source repo fetch failed"):
            pkg.plan()

    def test_tracked_overlay_is_discovered_without_placeholder_recipe(self):
        (self.recipe / "PKGBUILD").unlink()
        (self.recipe / "upstream.json").write_text('{"schema":1}\n')
        self.assertEqual(pkg.baseline_recipes(), {"labwc-locachy": str(self.recipe)})
        self.assertEqual(pkg.recipe_info("labwc-locachy", str(self.recipe)),
                         ("", "LOCachy local package labwc-locachy"))
        self.assertFalse(self.marker.exists())

    def test_install_missing_local_leaf_uses_local_builder(self):
        self.host = {}
        # load_manifest(path=MANIFEST) and run(cmd, net=False, **kwargs) as
        # locachy-pkg has them: needed_gpu_packages passes the manifest path.
        self.patch("load_manifest", lambda path=pkg.MANIFEST: ["labwc-locachy"])
        self.patch("load_installed_db", lambda: ({}, {}, set()))
        calls = []
        self.patch("run", lambda cmd, net=False, **kwargs: calls.append(cmd) or 1)
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.cmd_sync(), 1)
        self.assertEqual(calls, [[pkg.BUILD_TOOL, "-i", "--local", "labwc-locachy"]])

    def apply_host(self, rows):
        """Apply with pacman doubled: (commands, package queries, result)."""
        calls, queries = [], []
        def pacman(command, *, quiet=False):
            self.assertIsInstance(command, list)
            calls.append(list(command))
            self.host["sof-firmware"] = "1"
            return True
        self.patch("run", lambda cmd, net=False: calls.append(cmd) or 0)
        self.patch("run_pacman", pacman)
        query = lambda cmd, **kwargs: queries.append(cmd) or types.SimpleNamespace(returncode=0)
        with mock.patch.object(pkg.subprocess, "run", query), contextlib.redirect_stdout(io.StringIO()):
            result = pkg.apply_target("host", rows)
        return calls, queries, result

    def test_declared_missing_leaf_is_planned_shown_and_installed_by_apply(self):
        self.record()
        self.patch("repo_updates", lambda: ([], {"base": "1", "sof-firmware": "1"}))
        self.manifest.write_text("# keep this\nlabwc-locachy\nsof-firmware\n")
        rows = pkg.plan()
        missing = ("host", "missing", "sof-firmware", "", "declared, not installed")
        self.assertIn(missing, rows)
        self.assertEqual(pkg.targets_of(rows)[0], "host")
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            pkg.print_plan(rows, "2026-10-28 10:00")
        self.assertIn("  install sof-firmware: declared, not installed\n", out.getvalue())
        calls, queries, result = self.apply_host(rows)
        self.assertEqual(result, 0)
        # The host update first, then the leaf through sync's own repository path.
        self.assertEqual(calls, [["pacman", "-Su", "--noconfirm", *OWN],
                                 ["pacman", "-S", "--needed", "--noconfirm", *OWN, "sof-firmware"]])
        self.assertEqual(self.published, ["published"])
        # A Vulkan driver is installed (pacman -T): none is added.
        # The query reads the configuration the stack reads (and its view, once checked).
        # And the one VA-API rule's: is libva in what the transaction installs (pacman -Sp, with
        # dependencies)?
        self.assertEqual(queries, [["pacman", "-Sp", "--config", pkg.PACMAN_CONFIG, "sof-firmware"],
                                   ["pacman", "-T", "vulkan-driver"],
                                   ["pacman", "-Sp", "--print-format", "%n", "--config", pkg.PACMAN_CONFIG,
                                    "--", "sof-firmware"]])
        self.assertNotIn(missing, pkg.plan())

    def test_apply_installs_nothing_when_no_declared_leaf_is_missing(self):
        self.record()
        self.assertFalse(any(r[1] == "missing" for r in pkg.plan()))
        calls, queries, result = self.apply_host([("host", "repo", "base", "1", "2")])
        self.assertEqual(result, 0)
        self.assertEqual(calls, [["pacman", "-Su", "--noconfirm", *OWN]])
        self.assertEqual(queries, [])
        # Planned, then no longer declared (removed) or already installed: left alone.
        rows = [("host", "missing", "sof-firmware", "", "declared, not installed")]
        calls, queries, result = self.apply_host(rows)
        self.assertEqual(result, 0)
        self.assertEqual((calls, queries), ([["pacman", "-Su", "--noconfirm", *OWN]], []))
        self.manifest.write_text("labwc-locachy\nsof-firmware\n")
        self.host["sof-firmware"] = "1"
        calls, queries, result = self.apply_host(rows)
        self.assertEqual((calls, queries, result), ([["pacman", "-Su", "--noconfirm", *OWN]], [], 0))

    def test_prepared_host_installs_missing_leaf_only_after_its_transaction(self):
        (self.recipe / "upstream.json").write_text('{"schema":1}\n')
        self.manifest.write_text("labwc-locachy\nsof-firmware\n")
        self.patch("local_recipes", lambda build=True: {"labwc-locachy": str(self.recipe)})
        rows = pkg.Plan([("host", "missing", "sof-firmware", "", "declared, not installed")], prepared={})
        done = []
        self.patch("install_prepared_host", lambda reference, recipes: done.append("prepared") or True)
        calls, queries, result = self.apply_host(rows)
        self.assertEqual(result, 0)
        self.assertEqual(done + calls, ["prepared",
                                        ["pacman", "-S", "--needed", "--noconfirm", *OWN, "sof-firmware"]])
        del self.host["sof-firmware"]
        self.patch("install_prepared_host", lambda reference, recipes: False)
        calls, queries, result = self.apply_host(rows)
        self.assertEqual((calls, queries, result), ([], [], 1))


LocalPackages.original_build_hash = staticmethod(pkg.build_host_hash)
if __name__ == "__main__":
    unittest.main()
