#!/usr/bin/env python3
"""Prepared-update ordering, input pinning and real-lock discipline without
pacman, mount, network or host changes. Every path is under SCRATCH_PARENT.
  python3 -B tools/test-update-transaction.py SCRATCH_PARENT
"""
import contextlib
import hashlib
import importlib.machinery
import importlib.util
import inspect
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

sys.dont_write_bytecode = True
LINK = Path(__file__).resolve().parents[1] / "link"
# LOCachy's helper modules are one importable package (link/locachy_*.py).
sys.path.insert(0, str(LINK))


def load(name, path):
    loader = importlib.machinery.SourceFileLoader(name, str(path))
    spec = importlib.util.spec_from_loader(name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


tx = load("transaction_test_module", LINK / "locachy_transaction.py")
pkg = load("transaction_pkg_module", LINK / "locachy-pkg")
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None
OWN = pkg.lsys.assume_installed_args()  # as this machine's architecture has them (test-build-matrix.py)
END = ["save plan", "save plan"]  # of an Apply: what is left of its check, then the check after it
HAVE_PACMAN = all(shutil.which(tool) for tool in ("pacman", "pacman-conf", "bsdtar"))


def sync_db(path, packages):
    """packages: [(name, version)] as a repository database pacman reads."""
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w:gz") as tar:
        for name, version in packages:
            data = (f"%FILENAME%\n{name}-{version}-x86_64.pkg.tar.zst\n\n%NAME%\n{name}\n\n%BASE%\n{name}\n\n"
                    f"%VERSION%\n{version}\n\n%DESC%\nfixture\n\n%CSIZE%\n1024\n\n%ISIZE%\n4096\n\n"
                    f"%SHA256SUM%\n{'0' * 64}\n\n%ARCH%\nx86_64\n\n%BUILDDATE%\n1700000000\n\n"
                    "%PACKAGER%\nfixture\n\n").encode()
            info = tarfile.TarInfo(f"{name}-{version}/desc")
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
    Path(path).write_bytes(buffer.getvalue())


def local_db(path):
    """An empty local database pacman accepts."""
    Path(path).mkdir(parents=True, exist_ok=True)
    version = Path("/var/lib/pacman/local/ALPM_DB_VERSION")
    (Path(path) / "ALPM_DB_VERSION").write_text(version.read_text() if version.is_file() else "9\n")


def run_stages(root, reference, stage, host="host-hash"):
    """build_batch with each stage the call stage(command, environment): no
    process, mount, jobserver or package manager. Returns its exit status,
    its workspace and the commands it ran itself (the base view's unmount)."""
    ws = Path(tempfile.mkdtemp(prefix="ws-", dir=root))
    ran = []

    class FakeProc:
        def __init__(self, code):
            self.pid = 1
            self._code = code

        def wait(self):
            return self._code

    @contextlib.contextmanager
    def fake_jobserver(workspace, slots):
        yield workspace / "fifo", -1

    def fake_workers(names, slots, active_limit, fd, launch, cancelled, has_headroom=None):
        codes = {}
        for name in names:
            c = launch(name)
            if c:
                codes[name] = c
        return codes

    def fake_run(command, **kwargs):
        ran.append(command)
        return subprocess.CompletedProcess(command, 0)

    # The base stage's view counts as mounted while its directory is there.
    mounted = lambda path: Path(path) == ws / "base/root" and Path(path).is_dir()
    with mock.patch.object(tx, "host_hash", lambda: host), \
            mock.patch.object(tx, "build_resources", lambda _ws: (2, 16 * 1024 ** 3, 32 * 1024 ** 3)), \
            mock.patch.object(tx, "build_jobserver", fake_jobserver), \
            mock.patch.object(tx, "run_build_workers", fake_workers), \
            mock.patch.object(tx.subprocess, "Popen", lambda cmd, **kw: FakeProc(stage(cmd, kw["env"]))), \
            mock.patch.object(tx.subprocess, "run", fake_run), \
            mock.patch.object(tx.os.path, "ismount", mounted), \
            contextlib.redirect_stdout(io.StringIO()):
        code = tx.build_batch("/usr/local/bin/locachy-build", reference["directory"], reference["sha256"], ws)
    return code, ws, ran


class UpdateTransaction(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="update-transaction-", dir=SCRATCH)
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.sync = self.root / "check/sync"
        self.sync.mkdir(parents=True)
        (self.sync / "extra.db").write_bytes(b"fixed repository database")
        self.recipe = self.root / "source/pkgbuilds/example"
        self.recipe.mkdir(parents=True)
        self.marker = self.root / "recipe-was-executed"
        (self.recipe / "PKGBUILD").write_text(f"touch '{self.marker}'\npkgname=example\n")
        (self.recipe / "guard.patch").write_bytes(b"local patch")
        self.config = self.root / "pacman.conf"
        mirror = self.root / "mirrorlist"
        mirror.write_text("Server = https://mirror.example/$repo/os/$arch\n")
        self.config.write_text(f"[options]\nArchitecture = x86_64\n[extra]\nInclude = {mirror}\n")
        self.records = self.root / "records"
        self.host = "host-before"
        self.reference = tx.snapshot(self.records, self.sync, self.config, self.host,
                                     {"example": {"baseline_dir": str(self.recipe), "recipe_dir": str(self.recipe)}})
        self.directory, self.data = tx.load_snapshot(self.reference, self.host)
        self.db = self.root / "real-db"
        (self.db / "local").mkdir(parents=True)
        (self.db / "local/unchanged").write_text("old")
        # Ensure tx.install() does not depend on host pacman/keyrings during unit tests.
        stack_patch = mock.patch.object(tx.locachy_stack, "keyring_packages", lambda *a, **k: [], create=True)
        stack_patch.start()
        self.addCleanup(stack_patch.stop)

    def result(self, name="example"):
        prepared = self.directory / "prepared" / name
        prepared.mkdir(parents=True, exist_ok=True)
        artifact = prepared / f"{name}-2-1-x86_64.pkg.tar.zst"
        artifact.write_bytes(b"tested candidate archive")
        (prepared / "target-base-packages.txt").write_text("runtime 2-1\n")
        (prepared / "target-packages.txt").write_text(f"runtime 2-1\n{name} 2-1\n")
        value = {"name": name, "artifact": str(artifact), "sha256": tx.file_hash(artifact),
                 "version": "2-1", "source_host_sha256": self.host,
                 "recipe_sha256": self.data["recipes"][name]["recipe_sha256"],
                 "target_packages_sha256": tx.file_hash(prepared / "target-packages.txt"),
                 "target_base_sha256": tx.file_hash(prepared / "target-base-packages.txt"), "tests": {"passed": True},
                 "record": {"recipe": "effective-hash", "host": "target-hash"}}
        tx.write_json(prepared / "result.json", value)
        return value

    def test_elf_probe_uses_arch_loader_and_keeps_compatibility_rules(self):
        root = self.root / "target"
        (root / "usr/lib").mkdir(parents=True)
        for architecture, machine in (("x86_64", 62), ("aarch64", 183)):
            with self.subTest(architecture=architecture), mock.patch.dict(tx.lsys.ARCH_TABLE, {
                architecture: dict(tx.lsys.ARCH_TABLE[architecture], ld_so="/usr/lib/fixture-loader"),
            }):
                program = "/usr/bin/example"
                resolve = lambda cls, em: tx._aur_elf_resolve_cmd(root, cls, em, program, architecture)
                prefix = ["chroot", root]
                self.assertEqual(resolve(2, machine), [*prefix, "ldd", program])
                loader = root / "usr/lib/fixture-loader"
                loader.touch()
                self.assertEqual(resolve(2, machine), [*prefix, "/usr/lib/fixture-loader", "--list", program])
                loader.unlink()
                self.assertIsNone(resolve(2, 0))
                self.assertIsNone(resolve(1, 3))
                if architecture == "x86_64":
                    compat = root / "usr/lib/ld-linux.so.2"
                    compat.touch()
                    self.assertEqual(resolve(1, 3), [*prefix, "/usr/lib/ld-linux.so.2", "--list", program])
                    compat.unlink()

    def test_coinstall_cli_reports_the_unsatisfied_dependencies(self):
        root = self.root / "target"
        desc = root / "var/lib/pacman/local/example-2-1/desc"
        desc.parent.mkdir(parents=True)
        desc.write_text("%DEPENDS%\nfixture-assumed\n  libexample>=2  \nlibexample>=2\n\n")
        code = subprocess.CompletedProcess([], 127, "libexample>=2\n", "fixture failure\n")
        with mock.patch.object(tx.lsys, "arch_info", return_value={"assume_installed": ["fixture-assumed=1"]}), \
                mock.patch.object(tx.subprocess, "run", return_value=code) as run, contextlib.redirect_stderr(io.StringIO()) as err:
            self.assertEqual(tx._cli(["check-coinstall-deps", str(root)]), 127)
        run.assert_called_once_with(["chroot", str(root), "pacman", "-T", "libexample>=2"], capture_output=True, text=True)
        self.assertEqual(err.getvalue(), "libexample>=2\nfixture failure\n")

    def test_snapshot_pins_database_config_and_recipe_without_shell(self):
        text = (self.directory / "pacman.conf").read_text()
        self.assertIn("https://mirror.example", text)
        self.assertNotIn("Include =", text)
        self.assertFalse(self.marker.exists())
        (self.recipe / "guard.patch").write_text("changed")
        with self.assertRaisesRegex(tx.TransactionError, "patch inputs changed"):
            tx.load_snapshot(self.reference, self.host)

    def test_changed_host_or_repository_is_rejected(self):
        with self.assertRaisesRegex(tx.TransactionError, "host packages changed"):
            tx.load_snapshot(self.reference, "new-host")
        (self.directory / "sync/extra.db").write_text("different")
        with self.assertRaisesRegex(tx.TransactionError, "repository snapshot changed"):
            tx.load_snapshot(self.reference, self.host)

    def batch_command(self, builder="builder"):
        return [builder, "--prepare-batch", str(self.directory), self.reference["sha256"]]

    def test_failed_build_occurs_before_any_package_transaction(self):
        calls = []
        def run(command):
            calls.append(command)
            return subprocess.CompletedProcess(command, 7)
        with self.assertRaises(tx.TransactionError):
            tx.prepare(self.reference, "/candidate/locachy-build", lambda: self.host, run)
        self.assertEqual(calls, [self.batch_command("/candidate/locachy-build")])
        self.assertEqual((self.db / "local/unchanged").read_text(), "old")
        self.assertFalse((self.db / "db.lck").exists())

    def test_gate_failure_and_modified_artifact_fail_closed(self):
        result = self.result()
        result["tests"]["passed"] = False
        tx.write_json(self.directory / "prepared/example/result.json", result)
        with self.assertRaisesRegex(tx.TransactionError, "tests did not pass"):
            tx.prepared_result(self.directory, "example", self.data)
        result["tests"]["passed"] = True
        tx.write_json(self.directory / "prepared/example/result.json", result)
        Path(result["artifact"]).write_bytes(b"changed after test")
        with self.assertRaisesRegex(tx.TransactionError, "artifact hash changed"):
            tx.prepared_result(self.directory, "example", self.data)

    def test_prepare_validates_exact_candidate_and_has_no_host_install(self):
        calls = []
        def run(command):
            calls.append(command)
            self.result()
            return subprocess.CompletedProcess(command, 0)
        directory, data, results = tx.prepare(self.reference, "builder", lambda: self.host, run)
        self.assertEqual(directory, self.directory)
        self.assertEqual(set(results), {"example"})
        self.assertEqual(calls, [self.batch_command()])
        self.assertFalse(any("pacman" in c for c in calls))

    @contextlib.contextmanager
    def worker_tokens(self, count):
        fifo = self.root / 'worker-tokens'
        os.mkfifo(fifo, 0o600)
        fd = os.open(fifo, os.O_RDWR | os.O_NONBLOCK)
        try:
            os.write(fd, b'+' * count)
            yield fd
            self.assertEqual(os.read(fd, count + 1), b'+' * count)
            with self.assertRaises(BlockingIOError):
                os.read(fd, 1)
        finally:
            os.close(fd)
            fifo.unlink()

    def test_pooled_workers_reserve_implicit_tokens(self):
        import threading

        both_started = threading.Barrier(2, timeout=5)
        observed_tokens = threading.Barrier(2, timeout=5)
        calls = []
        with self.worker_tokens(4) as fd:
            def launch(name):
                calls.append(name)
                if name in ('a', 'b'):
                    both_started.wait()
                    if name == 'a':
                        extra = os.read(fd, 4)
                        self.assertEqual(extra, b'++')
                        os.write(fd, extra)
                    observed_tokens.wait()
                return tx.SERIAL_DEPS if name == 'c' else 0

            self.assertEqual(tx.run_build_workers(['a', 'b', 'c'], 4, 2, fd, launch, lambda: False),
                             {'c': tx.SERIAL_DEPS})
        self.assertCountEqual(calls, ['a', 'b', 'c'])

    def test_worker_failure_stops_serial_dispatch(self):
        calls = []

        def launch(name):
            calls.append(name)
            return 7

        with self.worker_tokens(1) as fd:
            self.assertEqual(tx.run_build_workers(['a', 'b'], 1, 1, fd, launch, lambda: False), {'a': 7})
        self.assertEqual(calls, ['a'])

    def test_worker_failure_drains_other_worker_and_stops_dispatch(self):
        import threading

        both_started = threading.Barrier(2, timeout=5)
        finished = []

        def launch(name):
            self.assertIn(name, ('a', 'b'))
            both_started.wait()
            finished.append(name)
            return 7

        with self.worker_tokens(2) as fd:
            self.assertEqual(tx.run_build_workers(['a', 'b', 'c'], 2, 2, fd, launch, lambda: False),
                             {'a': 7, 'b': 7})
        self.assertCountEqual(finished, ['a', 'b'])

    def test_pool_reports_lost_or_extra_client_tokens_and_reseeds(self):
        # Every package finished: a tool that kept or returned a slot is
        # reported, the batch keeps its results and the pool is whole again.
        fifo = self.root / 'jobserver'
        os.mkfifo(fifo, 0o600)
        fd = os.open(fifo, os.O_RDWR | os.O_NONBLOCK)
        self.addCleanup(os.close, fd)
        for missing in (True, False):
            with self.subTest(missing=missing):
                os.write(fd, b'++')

                def launch(_):
                    if missing:
                        self.assertEqual(os.read(fd, 1), b'+')
                    else:
                        os.write(fd, b'+')
                    return 0

                err = io.StringIO()
                with contextlib.redirect_stderr(err):
                    self.assertEqual(tx.run_build_workers(['one'], 2, 1, fd, launch, lambda: False), {})
                self.assertIn(f'ended with {1 if missing else 3} of 2 job slot(s)', err.getvalue())
                self.assertEqual(os.read(fd, 8), b'++')

    def test_worker_cancellation_stops_dispatch_and_returns_slot(self):
        cancelled = False
        calls = []

        def launch(name):
            nonlocal cancelled
            calls.append(name)
            cancelled = True
            return 130

        with self.worker_tokens(2) as fd:
            self.assertEqual(tx.run_build_workers(['a', 'b'], 2, 1, fd, launch, lambda: cancelled), {'a': 130})
        self.assertEqual(calls, ['a'])

    def test_pool_rechecks_headroom_before_starting_another_root(self):
        # Even when several job slots are free, a new root needs RAM/disk.
        import threading

        checked = threading.Event()
        running = False

        def headroom():
            checked.set()
            return False

        def launch(name):
            nonlocal running
            if name == 'first':
                running = True
                self.assertTrue(checked.wait(5))
                running = False
            else:
                self.assertFalse(running)
            return 0

        with self.worker_tokens(4) as fd:
            self.assertEqual(tx.run_build_workers(['first', 'second'], 4, 4, fd, launch,
                                                  lambda: False, headroom), {})

    def test_batch_revalidates_inputs_before_returning_results(self):
        for result_written in (False, True):
            with self.subTest(result_written=result_written):
                def run(command):
                    self.assertEqual(command, self.batch_command())
                    if result_written:
                        self.result()
                        (self.directory / "sync/extra.db").write_bytes(b"changed during preparation")
                    return subprocess.CompletedProcess(command, 0)
                error = tx.TransactionError if result_written else FileNotFoundError
                with self.assertRaises(error):
                    tx.prepare(self.reference, "builder", lambda: self.host, run)

    def test_preview_notice_is_shown_but_not_parsed_as_package(self):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            manifest = tx.preview_manifest("Update notice: keep this visible\nLOCACHY-PACKAGE package 1-1\n")
        self.assertEqual(manifest, {"package": "1-1"})
        self.assertIn("keep this visible", output.getvalue())
        with contextlib.redirect_stdout(io.StringIO()), self.assertRaises(tx.TransactionError):
            tx.preview_manifest("Update notice: no package records\n")
        with self.assertRaises(tx.TransactionError):
            tx.preview_manifest("LOCACHY-PACKAGE a 1\nLOCACHY-PACKAGE a 2\n")

    def test_all_contracts_bind_same_root_and_entire_artifact_set(self):
        first = self.result()
        self.data["recipes"]["other"] = dict(self.data["recipes"]["example"])
        second = self.result("other")
        for item in (first, second):
            item["target_packages_sha256"] = "a" * 64
            item["target_base_sha256"] = "b" * 64
        results = {"example": first, "other": second}
        with self.assertRaisesRegex(tx.TransactionError, "complete candidate artifact set"):
            tx.verify_combined_results(results)
        artifacts = {name: item["sha256"] for name, item in results.items()}
        for item in results.values():
            item["tests"]["artifacts"] = dict(artifacts)
        tx.verify_combined_results(results)
        second["sha256"] = "c" * 64
        with self.assertRaisesRegex(tx.TransactionError, "complete candidate artifact set"):
            tx.verify_combined_results(results)
        second["sha256"] = artifacts["other"]
        second["target_packages_sha256"] = "d" * 64
        with self.assertRaisesRegex(tx.TransactionError, "different target package sets"):
            tx.verify_combined_results(results)

    def test_results_valid_for_this_snapshot_are_reused_without_a_build(self):
        """A retried apply of the same plan: every check prepared_result makes
        still passes, so nothing is built or tested again. A result that no
        longer matches the snapshot is built and tested again."""
        self.result()
        calls = []
        def run(command):
            calls.append(command)
            self.result()
            return subprocess.CompletedProcess(command, 0)
        with contextlib.redirect_stdout(io.StringIO()):
            directory, data, results = tx.prepare(self.reference, "builder", lambda: self.host, run)
        self.assertEqual(calls, [])
        self.assertEqual(set(results), {"example"})
        stale = self.result()
        stale["recipe_sha256"] = "0" * 64
        tx.write_json(self.directory / "prepared/example/result.json", stale)
        with contextlib.redirect_stdout(io.StringIO()):
            tx.prepare(self.reference, "builder", lambda: self.host, run)
        self.assertEqual(calls, [self.batch_command()])

    def test_failed_combined_contract_does_not_leave_old_success_result(self):
        old = self.result()
        old["recipe_sha256"] = "0" * 64  # from another snapshot: not reusable, so built again
        tx.write_json(self.directory / "prepared/example/result.json", old)
        calls = []
        def run(command):
            calls.append(command)
            self.assertFalse((self.directory / "prepared/example/result.json").exists())
            return subprocess.CompletedProcess(command, 7)
        with self.assertRaises(tx.TransactionError):
            tx.prepare(self.reference, "builder", lambda: self.host, run)
        self.assertFalse((self.directory / "prepared/example/result.json").exists())
        self.assertEqual(calls, [self.batch_command()])

    def test_install_rechecks_staged_evidence_under_database_lock(self):
        result = self.result()
        calls = []

        def run(command, **kwargs):
            calls.append(command[0])
            self.assertEqual(command[0], "repo-add")
            Path(command[1]).write_bytes(b"candidate repository")
            return subprocess.CompletedProcess(command, 0)

        lock = tx.real_database_lock

        @contextlib.contextmanager
        def mutate_when_locked(db_path):
            with lock(db_path):
                Path(result["artifact"]).write_bytes(b"changed after repo-add")
                yield

        with mock.patch.object(tx, "real_database_lock", mutate_when_locked):
            with self.assertRaisesRegex(tx.TransactionError, "candidate artifact hash changed"):
                tx.install(self.reference, self.directory, self.data, {"example": result},
                           lambda: self.host, str(self.db), run)
        self.assertEqual(calls, ["repo-add"])
        self.assertFalse((self.db / "db.lck").exists())

    def test_one_fixed_snapshot_transaction_holds_actual_lock(self):
        result = self.result()
        calls = []
        def run(command, **kwargs):
            calls.append(command)
            if command[0] == "repo-add":
                Path(command[1]).write_bytes(b"candidate repository")
            else:
                self.assertEqual(command[:4], ["unshare", "--mount", "--propagation", "private"])
                self.assertIn('mount --rbind "${2%/local}" "${1%/local}"', command[6])
                real, private_local = command[8:10]
                self.assertEqual(Path(real), (self.db / "local").resolve())
                command = command[10:]
                self.assertEqual(command[0], "pacman")
                self.assertTrue((self.db / "db.lck").is_file())
                with self.assertRaises(FileExistsError):
                    os.open(self.db / "db.lck", os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
                self.assertNotIn("--dbpath", command)
                private = Path(private_local).parent
                self.assertEqual(Path(private_local), private / "local")
                self.assertTrue((private / "local").is_dir() and not (private / "local").is_symlink())
                self.assertEqual((private / "sync/extra.db").read_bytes(), b"fixed repository database")
                config = Path(command[command.index("--config") + 1]).read_text()
                self.assertLess(config.index("[locachy-validated]"), config.index("[extra]"))
                self.assertIn("file://", config)
                # Taken from the private directory by pacman itself, not by its download user, which cannot read it;
                # what is downloaded still goes to the host's own cache, the first one.
                self.assertIn(f"\nCacheDir = /var/cache/pacman/pkg/\nCacheDir = {private.parent / 'repo'}\n", config)
                self.assertLess(config.index("CacheDir"), config.index("[locachy-validated]"))
                self.assertTrue("-Su" in command or "-Sup" in command)
                self.assertNotIn("-Syu", command)
                self.assertNotIn("-y", command)
                self.assertIn("locachy-validated/example=2-1", command)
                own = command.index("--assume-installed")
                self.assertEqual(command[own:own + len(OWN)], OWN)
                if "-Sup" in command:
                    return subprocess.CompletedProcess(command, 0, stdout="Update notice: fixture warning\n"
                                                       "LOCACHY-PACKAGE runtime 2-1\nLOCACHY-PACKAGE example 2-1\n")
                for name in ("runtime-2-1", "example-2-1"):
                    (self.db / "local" / name).mkdir()
                    (self.db / "local" / name / "desc").write_text("entry")
                    (self.db / "local" / name / "files").write_text("entry")
            return subprocess.CompletedProcess(command, 0)
        (self.db / "sync").mkdir()
        (self.db / "sync/extra.db").write_bytes(b"older database")
        (self.db / "sync/extra.db.sig").write_bytes(b"signature of the older database")
        (self.db / "sync/other.db").write_bytes(b"not in the snapshot")
        record = self.root / "sync-published.json"
        self.assertTrue(tx.install(self.reference, self.directory, self.data, {"example": result},
                                   lambda: self.host, str(self.db), run, record=str(record)))
        self.assertEqual(len(calls), 3)
        self.assertFalse((self.db / "db.lck").exists())
        self.assertEqual((self.db / "local/unchanged").read_text(), "old")
        # The host's databases are now the snapshot the system matches. The
        # snapshot's extra.db has no signature (the stack rewrote it): the old
        # one, of another database, is gone.
        self.assertEqual((self.db / "sync/extra.db").read_bytes(), b"fixed repository database")
        self.assertFalse((self.db / "sync/extra.db.sig").exists())
        self.assertEqual((self.db / "sync/other.db").read_bytes(), b"not in the snapshot")
        self.assertFalse(list((self.db / "sync").glob("*.locachy-new")))
        # And recorded as published, for locachy-pacman-guard.
        self.assertEqual(json.loads(record.read_text()),
                         {"extra.db": tx.file_hash(self.db / "sync/extra.db"),
                          "other.db": tx.file_hash(self.db / "sync/other.db")})

    def test_install_upgrades_keyring_packages_first_when_mixed_with_other_updates(self):
        """When the previewed manifest includes both keyring package(s) and
        other packages, install() runs -S --needed --noconfirm --ask 4 <keyrings>
        inside the same pinned snapshot before -Su. When no keyring packages
        are in the manifest, or only keyring packages are selected, no extra
        -S invocation runs."""
        def run_case(preview_lines, tested_lines, installed_keyrings, *, expect_pre_s):
            db = self.root / f"db-{len(preview_lines)}-{len(installed_keyrings)}-{expect_pre_s}"
            (db / "local").mkdir(parents=True, exist_ok=True)
            (db / "sync").mkdir(parents=True, exist_ok=True)
            result = self.result()
            target = self.directory / "prepared/example/target-packages.txt"
            target.write_text(tested_lines, encoding="utf-8")
            result["target_packages_sha256"] = tx.file_hash(target)
            tx.write_json(self.directory / "prepared/example/result.json", result)
            pacman_calls = []

            def fake_run(command, **kwargs):
                if command[0] == "repo-add":
                    Path(command[1]).write_bytes(b"candidate repository")
                    return subprocess.CompletedProcess(command, 0)
                inner = command[10:]
                pacman_calls.append(inner)
                if "-Sup" in inner:
                    return subprocess.CompletedProcess(command, 0, stdout=preview_lines)
                for line in preview_lines.splitlines():
                    if line.startswith("LOCACHY-PACKAGE "):
                        _, name, version = line.split()
                        entry = db / "local" / f"{name}-{version}"
                        entry.mkdir(exist_ok=True)
                        (entry / "desc").write_text("entry")
                        (entry / "files").write_text("entry")
                return subprocess.CompletedProcess(command, 0)

            out = io.StringIO()
            with mock.patch.object(tx.locachy_stack, "keyring_packages", lambda db_p: list(installed_keyrings), create=True), \
                    contextlib.redirect_stdout(out):
                self.assertTrue(tx.install(self.reference, self.directory, self.data, {"example": result},
                                           lambda: self.host, str(db), fake_run,
                                           record=str(db / "sync-published.json")))
            if expect_pre_s:
                self.assertEqual(len(pacman_calls), 3)
                self.assertIn("-Sup", pacman_calls[0])
                self.assertIn("-S", pacman_calls[1])
                self.assertEqual(pacman_calls[1][-len(expect_pre_s) - 5:],
                                 ["-S", "--needed", "--noconfirm", "--ask", "4", *expect_pre_s])
                self.assertIn("-Su", pacman_calls[2])
                self.assertIn(f"===> install: keyring packages first ({' '.join(expect_pre_s)})", out.getvalue())
            else:
                self.assertEqual(len(pacman_calls), 2)
                self.assertIn("-Sup", pacman_calls[0])
                self.assertIn("-Su", pacman_calls[1])
                self.assertNotIn("keyring packages first", out.getvalue())

        # Mixed keyring + other package -> extra -S <keyrings> before -Su.
        run_case(
            "LOCACHY-PACKAGE fixture-keyring 2026-1\nLOCACHY-PACKAGE runtime 2-1\nLOCACHY-PACKAGE example 2-1\n",
            "fixture-keyring 2026-1\nruntime 2-1\nexample 2-1\n",
            ["fixture-keyring", "other-keyring"],
            expect_pre_s=["fixture-keyring"],
        )
        # No keyring packages in manifest -> no extra -S.
        run_case(
            "LOCACHY-PACKAGE runtime 2-1\nLOCACHY-PACKAGE example 2-1\n",
            "runtime 2-1\nexample 2-1\n",
            ["fixture-keyring"],
            expect_pre_s=None,
        )
        # Only keyring packages selected (len(keyrings) == len(selected)) -> no extra -S.
        run_case(
            "LOCACHY-PACKAGE example 2-1\n",
            "example 2-1\n",
            ["example"],
            expect_pre_s=None,
        )

    def test_direct_host_apply_upgrades_keyring_packages_before_full_su(self):
        """In apply_target('host') direct path, keyring packages in repo updates
        are upgraded via -S --needed before -Su; a failed keyring upgrade stops
        before -Su, and a keyring-only update skips the redundant -S."""
        rows = [("host", "repo", "fixture-keyring", "2025-1", "2026-1"),
                ("host", "repo", "openssl", "3.6.5-1", "4.1.0-1")]
        status, seq, out = self.apply_with_keys(rows, 0, targets=["host"], keyrings=["fixture-keyring", "other-keyring"])
        self.assertEqual(status, 0, out)
        self.assertEqual(seq, [
            "publish databases",
            ["pacman", "-S", "--needed", "--noconfirm", *OWN, "fixture-keyring"],
            ["pacman", "-Su", "--noconfirm", *OWN],
            *END,
        ])
        self.assertIn("===> host: keyring packages first (fixture-keyring)", out)

        # Keyring-only repo update skips the separate -S step.
        only_kr = [("host", "repo", "fixture-keyring", "2025-1", "2026-1")]
        status, seq, out = self.apply_with_keys(only_kr, 0, targets=["host"], keyrings=["fixture-keyring"])
        self.assertEqual(status, 0, out)
        self.assertEqual(seq, [
            "publish databases",
            ["pacman", "-Su", "--noconfirm", *OWN],
            *END,
        ])
        self.assertNotIn("keyring packages first", out)

        # Failed keyring -S must not proceed to pacman -Su.
        calls = []

        def fail_keyring(command, **kwargs):
            command = list(command)
            calls.append(command)
            return subprocess.CompletedProcess(command, 1 if "-S" in command else 0)

        with mock.patch.multiple(
            pkg,
            in_net=lambda c: c,
            publish_merged=lambda: calls.append("publish databases"),
            baseline_recipes=lambda: {},
            tracked_recipes=lambda r: {},
            local_packages=lambda db: {},
            local_recipes=lambda build=True: {},
            local_names=lambda r=None: set(),
            _missing_targets=lambda host: ([], []),
        ), mock.patch.object(pkg.locachy_stack, "keyring_packages", lambda *a, **k: ["fixture-keyring"], create=True), \
                mock.patch.object(pkg.subprocess, "run", fail_keyring), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.apply_target("host", pkg.Plan(rows)), 1)
        self.assertEqual(calls, [
            "publish databases",
            ["pacman", "-S", "--needed", "--noconfirm", *OWN, "fixture-keyring"],
        ])

    def test_publish_pairs_each_database_with_its_own_signature_only(self):
        snapshot, host = self.root / "snapshot-sync", self.root / "host-sync"
        snapshot.mkdir()
        host.mkdir()
        (snapshot / "core.db").write_bytes(b"core, unchanged by the stack")
        (snapshot / "core.db.sig").write_bytes(b"signature of core")
        (snapshot / "extra.db").write_bytes(b"extra, rewritten by the stack")
        os.utime(snapshot / "extra.db", (0, 0))  # as locachy_stack dates a rewritten one
        os.utime(snapshot / "core.db", (1700000000, 1700000000))  # the mirror's time
        for name in ("core", "extra"):
            (host / f"{name}.db").write_bytes(b"older")
            (host / f"{name}.db.sig").write_bytes(b"signature of the older")
        tx.publish_sync(snapshot, host)
        # The times go over too: a plain pacman -Sy then fetches the rewritten
        # database whole and finds the unchanged one up to date.
        self.assertEqual((host / "extra.db").stat().st_mtime, 0)
        self.assertEqual((host / "core.db").stat().st_mtime, 1700000000)
        self.assertEqual((host / "core.db").read_bytes(), b"core, unchanged by the stack")
        self.assertEqual((host / "core.db.sig").read_bytes(), b"signature of core")
        self.assertEqual((host / "extra.db").read_bytes(), b"extra, rewritten by the stack")
        self.assertFalse((host / "extra.db.sig").exists())
        self.assertEqual(sorted(p.name for p in host.iterdir()), ["core.db", "core.db.sig", "extra.db"])
        for path in host.iterdir():
            self.assertEqual(path.stat().st_mode & 0o777, 0o644)

    def test_unrecorded_or_leftover_entries_fail_the_install(self):
        local = self.db / "local"
        (local / "example-2-1").mkdir()
        with self.assertRaisesRegex(tx.TransactionError, "did not record example 2-1"):
            tx.verify_recorded(tx.package_versions("example 2-1\n"), local)
        (local / "example-2-1/desc").write_text("entry")
        (local / "example-2-1/files").write_text("entry")
        (local / "example-1-1").mkdir()
        (local / "example-extra-1-1").mkdir()
        with self.assertRaisesRegex(tx.TransactionError, "old local database entries remain: example-1-1"):
            tx.verify_recorded(tx.package_versions("example 2-1\n"), local)
        (local / "example-1-1").rmdir()
        tx.verify_recorded(tx.package_versions("example 2-1\n"), local)

    def test_existing_real_lock_is_never_removed(self):
        result = self.result()
        (self.db / "db.lck").write_text("another pacman")
        calls = []
        def run(command):
            calls.append(command)
            if command[0] == "repo-add": Path(command[1]).write_bytes(b"repo")
            return subprocess.CompletedProcess(command, 0)
        record = self.root / "sync-published.json"
        with self.assertRaisesRegex(tx.TransactionError, "database is locked"):
            tx.install(self.reference, self.directory, self.data, {"example": result}, lambda: self.host,
                       str(self.db), run, record=str(record))
        self.assertEqual((self.db / "db.lck").read_text(), "another pacman")
        self.assertFalse(any(c[0] == "pacman" for c in calls))
        self.assertFalse(record.exists())

    def test_package_failure_does_not_publish_records(self):
        result = self.result()
        def run(command, **kwargs):
            if command[0] == "repo-add":
                Path(command[1]).write_bytes(b"repo")
                return subprocess.CompletedProcess(command, 0)
            return subprocess.CompletedProcess(command, 1)
        (self.db / "sync").mkdir()
        (self.db / "sync/extra.db").write_bytes(b"older database")
        record = self.root / "sync-published.json"
        with self.assertRaises(tx.TransactionError):
            tx.install(self.reference, self.directory, self.data, {"example": result}, lambda: self.host,
                       str(self.db), run, record=str(record))
        self.assertFalse((self.records / "example.json").exists())
        self.assertFalse((self.db / "db.lck").exists())
        self.assertEqual((self.db / "sync/extra.db").read_bytes(), b"older database")
        self.assertFalse(record.exists())  # nothing published, nothing recorded

    def test_install_rejects_dependency_versions_not_in_test_root(self):
        result = self.result()
        with self.assertRaisesRegex(tx.TransactionError, "was not tested"):
            tx.verify_install_versions(tx.package_versions("runtime 3-1\nexample 2-1\n"), self.directory, {"example": result})
        target = self.directory / "prepared/example/target-packages.txt"
        target.write_text("runtime 9-1\nexample 2-1\n")
        with self.assertRaisesRegex(tx.TransactionError, "dependency manifest changed"):
            tx.prepared_result(self.directory, "example", self.data)

    def test_trusted_gate_sources_are_pinned_before_build(self):
        source = self.root / "trusted-source"
        source.mkdir()
        for name in tx.TEST_PATHS:
            if name in ("rc.conf", "packages"):
                (source / name).write_text("fixture\n")
            else:
                (source / name).mkdir()
                (source / name / "input").write_text("trusted\n")
        ref = tx.snapshot(self.records, self.sync, self.config, self.host,
                          {"example": {"baseline_dir": str(self.recipe)}}, test_source=source)
        tx.load_snapshot(ref, self.host)
        (source / "tools/input").write_text("changed test\n")
        with self.assertRaisesRegex(tx.TransactionError, "trusted test sources changed"):
            tx.load_snapshot(ref, self.host)

    def test_declared_packages_are_pinned_tested_and_in_the_same_transaction(self):
        with self.assertRaisesRegex(tx.TransactionError, "invalid declared package name"):
            tx.snapshot(self.records, self.sync, self.config, self.host,
                        {"example": {"baseline_dir": str(self.recipe)}}, missing=["-rf"])
        self.reference = tx.snapshot(self.records, self.sync, self.config, self.host,
                                     {"example": {"baseline_dir": str(self.recipe), "recipe_dir": str(self.recipe)}},
                                     missing=["libraw", "chmlib", "libraw"])
        self.directory, self.data = tx.load_snapshot(self.reference, self.host)
        self.assertEqual(self.data["missing"], ["chmlib", "libraw"])
        result = self.result()
        # A library the contracts' root did not have is refused at install.
        with self.assertRaisesRegex(tx.TransactionError, "libraw=0.22-1 was not tested"):
            tx.verify_install_versions(tx.package_versions("libraw 0.22-1\nexample 2-1\n"), self.directory, {"example": result})
        target = self.directory / "prepared/example/target-packages.txt"
        target.write_text("runtime 2-1\nchmlib 0.40-1\nlibraw 0.22-1\nexample 2-1\n")
        result["target_packages_sha256"] = tx.file_hash(target)
        tx.write_json(self.directory / "prepared/example/result.json", result)
        commands = []
        def run(command, **kwargs):
            if command[0] == "repo-add":
                Path(command[1]).write_bytes(b"candidate repository")
                return subprocess.CompletedProcess(command, 0)
            command = command[10:]
            commands.append(command)
            if "-Sup" in command:
                return subprocess.CompletedProcess(command, 0, stdout="LOCACHY-PACKAGE chmlib 0.40-1\n"
                                                   "LOCACHY-PACKAGE libraw 0.22-1\nLOCACHY-PACKAGE example 2-1\n")
            for name in ("chmlib-0.40-1", "libraw-0.22-1", "example-2-1"):
                (self.db / "local" / name).mkdir()
                (self.db / "local" / name / "desc").write_text("entry")
                (self.db / "local" / name / "files").write_text("entry")
            return subprocess.CompletedProcess(command, 0)
        self.assertTrue(tx.install(self.reference, self.directory, self.data, {"example": result},
                                   lambda: self.host, str(self.db), run,
                                   record=str(self.root / "sync-published.json")))
        for command in commands:
            self.assertEqual(command[-3:], ["locachy-validated/example=2-1", "chmlib", "libraw"])

    def test_host_failure_stops_dependent_targets_and_preserves_plan(self):
        rows = [("host", "local", "example", "1", "2"), ("locachy", "rebuild", "programs", "", ""),
                ("demo", "rebuild", "host changes", "", "")]
        calls = []
        with mock.patch.object(pkg, "read_plan", return_value=(rows, "checked")), \
                mock.patch.object(pkg, "containers", return_value=["demo"]), \
                mock.patch.object(pkg, "apply_target", side_effect=lambda target, _: calls.append(target) or 1), \
                mock.patch.object(pkg, "plan", side_effect=AssertionError("must not overwrite failed plan")), \
                contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pkg.cmd_apply([]), 1)
        self.assertEqual(calls, ["host"])

    KEY = "5A618CE840883942BAF1334F009DE379FD9B7B90"
    UPSTREAM = "https://gitlab.torproject.org/tpo/anti-censorship/pluggable-transports/lyrebird"

    def apply_with_keys(self, rows, check_status, targets=(), build_status=0, tracked=False, source_ok=False,
                        after_source=False, mismatch=None, containers=(), states=None, keyrings=()):
        """cmd_apply over rows, every program it would start a double: the
        key check (locachy-build --check-keys) answers check_status, an AUR
        build build_status. seq: what was started and done, in order."""
        seq = []

        def run(command, **kwargs):
            command = list(command)
            seq.append(command)
            if command[:2] == [pkg.BUILD_TOOL, "--check-keys"]:
                checked = ",".join(command[2:])
                recipe = command[2] if len(command) > 2 else "lyrebird-proxy"
                out = (f"{checked}\t{recipe}\t{self.KEY}\t{self.UPSTREAM}\t"
                       f"git+{self.UPSTREAM}.git#tag=lyrebird-0.6.2?signed\n" if check_status == 3 else "")
                return subprocess.CompletedProcess(command, check_status, stdout=out,
                                                   stderr="locachy-build: the AUR did not answer" if check_status == 1 else "")
            return subprocess.CompletedProcess(command, build_status if command[0] == pkg.BUILD_TOOL else 0)

        output = io.StringIO()
        installed = {"labwc-locachy": "1"} if tracked else {}
        container_states = dict(states or {})
        rows = pkg.Plan(rows, prepared={})
        patches = {"read_plan": mock.Mock(return_value=(rows, "checked")),
                   "source_setup_pending": lambda: False, "containers": mock.Mock(return_value=list(containers)),
                   "container_state": lambda name: container_states.get(name, "closed"),
                   "CONF_DIR": str(self.root / "no-containers"), "in_net": lambda command: command,
                   "publish_merged": lambda: seq.append("publish databases"),
                   "host_databases_mismatch": lambda: mismatch,
                   "install_prepared_host": lambda reference, recipes: (seq.append("prepared transaction"),
                                                                        build_status == 0)[1],
                   "install_source_first": lambda commit: seq.append("source") or source_ok,
                   "rebuild_locachy": lambda force=False: seq.append("make.sh") or True,
                   "baseline_recipes": lambda: {"labwc-locachy": "/fixture"} if tracked else {},
                   "tracked_recipes": lambda recipes: dict(recipes), "local_packages": lambda db: dict(installed),
                   "local_recipes": lambda build=True: {}, "local_names": lambda recipes=None: set(),
                   "_missing_targets": lambda host: ([], []), "plan": lambda *a, **k: rows,
                   "settle_source_update": lambda rows: rows, "save_plan": lambda rows: seq.append("save plan")}
        with contextlib.ExitStack() as stack:
            for name, value in patches.items():
                stack.enter_context(mock.patch.object(pkg, name, value))
            stack.enter_context(mock.patch.object(pkg.locachy_stack, "keyring_packages", lambda *a, **k: list(keyrings), create=True))
            stack.enter_context(mock.patch.object(pkg.subprocess, "run", run))
            stack.enter_context(mock.patch.object(pkg.lsys, "capture_command", run))
            stack.enter_context(contextlib.redirect_stdout(output))
            stack.enter_context(contextlib.redirect_stderr(output))
            # The updated updater's execv ends the first phase: "exec".
            stack.enter_context(mock.patch.object(pkg.os, "execv", side_effect=RuntimeError("exec")))
            try:
                status = pkg.cmd_apply(list(targets), after_source)
            except RuntimeError as e:
                if str(e) != "exec":
                    raise
                status = "exec"
        return status, seq, output.getvalue()

    def test_a_plain_refresh_is_published_again_with_nothing_to_upgrade(self):
        """The VM gate's G5(c): after a plain pacman -Sy, with nothing to upgrade
        the plan has no host rows. The apply must still publish the checked
        databases (the only thing that restores the record), and run no pacman
        transaction; a clean host publishes nothing."""
        rows = [("apps", "note", "catalog unchanged", "", "")]
        status, seq, out = self.apply_with_keys(rows, 0, mismatch="cachyos-v3.db is not the database LOCachy published")
        self.assertEqual(status, 0, out)
        self.assertEqual([s for s in seq if s != "save plan"], ["publish databases"])  # no transaction
        self.assertIn("publishing the checked databases again", out)
        status, seq, out = self.apply_with_keys(rows, 0, mismatch=None)
        self.assertNotIn("publish databases", seq)
        self.assertNotIn("publishing", out)

    def test_untrusted_aur_key_refuses_apply_before_any_package_transaction(self):
        """The VM gate's case: lyrebird-proxy's source key not trusted. Apply
        stops before the presets, the databases and pacman, says what to
        check and the command to trust it with, and is no "not done"."""
        rows = [("host", "repo", "openssl", "3.6.5-1", "4.1.0-1"),
                ("host", "aur", "lyrebird-proxy", "0.6.1-1", "0.6.2-1")]
        for tracked in (False, True):
            status, seq, out = self.apply_with_keys(rows, 3, tracked=tracked)
            self.assertEqual(status, pkg.KEYS_REFUSED, out)  # the jobs' "keys" state, not a failure
            self.assertEqual(seq, [[pkg.BUILD_TOOL, "--check-keys", "lyrebird-proxy"]])  # nothing else at all
            self.assertFalse(any(isinstance(c, list) and ("-Su" in c or "-U" in c or c[0] == "pacman") for c in seq))
            for text in (f"Source key to trust: lyrebird-proxy {self.KEY}", "package:      lyrebird-proxy",
                         f"fingerprint:  {self.KEY}", "validpgpkeys of the AUR recipe lyrebird-proxy",
                         "https://aur.archlinux.org/cgit/aur.git/tree/.SRCINFO?h=lyrebird-proxy",
                         f"git+{self.UPSTREAM}.git#tag=lyrebird-0.6.2?signed", f"{self.UPSTREAM} (its upstream project)",
                         f"then, root:   locachy-build --trust-key {self.KEY}",
                         f"Trust them: locachy-build --trust-key {self.KEY}",
                         "===> refused before any change: host",
                         "Nothing was changed: no package, repository database, package record or plan.",
                         "Trust the keys, then apply again."):
                self.assertIn(text, out)
            self.assertNotIn("not done", out)
        # Keys that could not be looked up (the AUR did not answer): refused
        # as well, before anything; never taken as trusted.
        status, seq, out = self.apply_with_keys(rows, 1)
        self.assertEqual(status, 1)
        self.assertEqual(seq, [[pkg.BUILD_TOOL, "--check-keys", "lyrebird-proxy"]])
        self.assertIn("could not be checked: locachy-build: the AUR did not answer", out)
        self.assertIn("===> refused before any change: host", out)
        self.assertNotIn("not done", out)
        # Unselected targets are not looked up: a host-only apply ignores a container's AUR row.
        status, seq, out = self.apply_with_keys([("demo", "aur", "lyrebird-proxy", "1", "2")], 3,
                                                targets=["host"], containers=["demo"])
        self.assertEqual((status, seq), (0, END))
        # Tracked local recipes report their upstream.json repository URL, not AUR.
        pkgbuilds = self.root / "pkgbuilds"
        (pkgbuilds / "libinput").mkdir(parents=True)
        (pkgbuilds / "libinput/upstream.json").write_text(json.dumps({
            "repository": "https://gitlab.archlinux.org/archlinux/packaging/packages/libinput.git"
        }))
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            tx.print_source_key_report(
                [(["libinput"], "libinput", self.KEY, "https://wayland.freedesktop.org/libinput/doc/latest/", [])],
                "locachy-install", pkgbuilds=pkgbuilds,
            )
        report = buf.getvalue()
        self.assertIn("validpgpkeys of the upstream recipe libinput: https://gitlab.archlinux.org/archlinux/packaging/packages/libinput", report)
        self.assertIn("check it at:  https://wayland.freedesktop.org/libinput/doc/latest/ (its upstream project), https://gitlab.archlinux.org/archlinux/packaging/packages/libinput", report)
        self.assertNotIn("aur.archlinux.org", report)

    def test_the_board_kernels_key_refuses_apply_before_any_change(self):
        """The profile's kernel comes with a key nobody has accepted: Apply stops before the databases and pacman,
        says whose key it is and what it allows, and goes on once it is accepted."""
        board, name = pkg.helper_module("locachy_board"), pkg.BOARD_KERNEL
        key, rows = board.offered_key(), [("host", "repo", "openssl", "3.6.5-1", "4.1.0-1"),
                                          ("host", "missing", pkg.BOARD_KERNEL, "", "machine profile package")]
        fingerprint, accepted = key.fingerprint.upper(), self.root / "board-keys"
        with mock.patch.object(pkg, "BUILDER_DIR", str(self.root / "builder")), \
                mock.patch.object(board, "KEYS_DIR", accepted), \
                mock.patch.object(pkg, "install_planned_missing", return_value=0) as install:
            status, seq, out = self.apply_with_keys(rows, 0)
            self.assertEqual((status, seq), (pkg.KEYS_REFUSED, []), out)
            install.assert_not_called()
            for text in (f"Source key to trust: {name} {fingerprint}", f"owner:        {key.owner}",
                         "its owner can replace the kernel", f"then, root:   locachy-build --trust-key {fingerprint}",
                         "===> refused before any change: host"):
                self.assertIn(text, out)
            self.assertNotIn("not done", out)
            self.assertNotIn("validpgpkeys", out)
            self.assertEqual((self.root / "builder/untrusted-keys").read_text(), f"{name} {fingerprint}\n")
            # Another target alone does not need the kernel.
            self.assertEqual(self.apply_with_keys(rows, 0, targets=["locachy"])[0], 0)
            accepted.mkdir()
            shutil.copy(key.path, accepted)
            status, seq, out = self.apply_with_keys(rows, 0)
        self.assertEqual(status, 0, out)
        self.assertIn("publish databases", seq)
        install.assert_called_once()

    def test_trust_key_knows_the_board_kernels_key_from_an_openpgp_one(self):
        """board-key: what it is, then accepted; status 2 for any other fingerprint, which goes to GnuPG."""
        import locachy_board
        key, out = locachy_board.offered_key(), io.StringIO()
        with mock.patch.object(locachy_board, "accept_key") as accept, contextlib.redirect_stdout(out):
            self.assertEqual(tx._cli(["board-key", "A" * 64]), 2)
            self.assertEqual(out.getvalue(), "")
            self.assertEqual(tx._cli(["board-key", key.fingerprint.upper()]), 0)
            self.assertIn(key.owner, out.getvalue())
            self.assertIn("its owner can replace the kernel", out.getvalue())
            accept.assert_not_called()
            self.assertEqual(tx._cli(["board-key", "--accept", key.fingerprint.upper()]), 0)
        accept.assert_called_once()

    def test_ambiguous_aur_provider_refuses_apply_before_any_change(self):
        """Exit 4 from locachy-build --check-keys refuses Apply before any
        package, database or plan change, preserving structured provider lines."""
        rows = [("host", "repo", "openssl", "3.6.5-1", "4.1.0-1"),
                ("host", "aur", "demo-aur", "1.0-1", "2.0-1")]
        provider_out = (
            "AUR provider to choose: virt virt>=2.0\n"
            "AUR provider option: virt\tvirt-prebuilt\t2.0-1\t100\t0\tPrebuilt runtime\n"
            "AUR provider option: virt\tvirt\t2.0-1\t20\t0\tSource build\n"
        )
        seq = []

        def fake_run(command, **kwargs):
            command = list(command)
            seq.append(command)
            if command[:2] == [pkg.BUILD_TOOL, "--check-keys"]:
                return subprocess.CompletedProcess(command, pkg.PROVIDERS_NEEDED, stdout=provider_out, stderr="")
            raise AssertionError(f"unexpected command after provider refusal: {command}")

        output = io.StringIO()
        plan_rows = pkg.Plan(rows, prepared={})
        patches = {
            "read_plan": mock.Mock(return_value=(plan_rows, "checked")),
            "source_setup_pending": lambda: False,
            "containers": mock.Mock(return_value=[]),
            "CONF_DIR": str(self.root / "no-containers"),
            "publish_merged": mock.Mock(side_effect=AssertionError("must not publish databases")),
            "save_plan": mock.Mock(side_effect=AssertionError("must not save plan")),
            "apply_target": mock.Mock(side_effect=AssertionError("must not apply targets")),
        }
        with contextlib.ExitStack() as stack:
            for name, value in patches.items():
                stack.enter_context(mock.patch.object(pkg, name, value))
            stack.enter_context(mock.patch.object(pkg.subprocess, "run", fake_run))
            stack.enter_context(mock.patch.object(pkg.lsys, "capture_command", fake_run))
            stack.enter_context(contextlib.redirect_stdout(output))
            stack.enter_context(contextlib.redirect_stderr(output))
            status = pkg.cmd_apply([])
        out = output.getvalue()
        self.assertEqual(status, pkg.PROVIDERS_NEEDED, out)
        self.assertEqual(seq, [[pkg.BUILD_TOOL, "--check-keys", "demo-aur"]])
        for expected in (
            "AUR provider to choose: virt virt>=2.0",
            "AUR provider option: virt\tvirt-prebuilt\t2.0-1\t100\t0\tPrebuilt runtime",
            "AUR provider option: virt\tvirt\t2.0-1\t20\t0\tSource build",
            "Record each choice with: locachy-build --set-provider CAPABILITY PACKAGE",
            "===> refused before any change: host (AUR dependency provider choice needed).",
            "Nothing was changed: no package, repository database, package record or plan.",
        ):
            self.assertIn(expected, out)
        self.assertNotIn("not done", out)

    def test_untrusted_container_aur_key_refuses_apply_before_any_change(self):
        """An untrusted AUR key for a closed container refuses the whole Apply
        before host updates, database publication or any container build."""
        rows = [("host", "repo", "openssl", "3.6.5-1", "4.1.0-1"),
                ("demo", "aur", "tor-browser-bin", "14.0-1", "14.5-1")]
        with mock.patch.object(pkg, "apply_target", side_effect=AssertionError("apply_target must not run")):
            status, seq, out = self.apply_with_keys(rows, 3, containers=["demo"])
        self.assertEqual(status, pkg.KEYS_REFUSED, out)
        self.assertEqual(seq, [[pkg.BUILD_TOOL, "--check-keys", "tor-browser-bin"]])
        self.assertIn("===> refused before any change: demo (source signing keys not trusted).", out)
        self.assertIn("Nothing was changed: no package, repository database, package record or plan.", out)
        self.assertIn(f"Trust them: locachy-build --trust-key {self.KEY}", out)
        self.assertNotIn("not done", out)

        # Container-only apply (no host target in order) also refuses before
        # any database publication or build, whether targeted or apply-all.
        container_only = [("demo", "aur", "tor-browser-bin", "14.0-1", "14.5-1")]
        for selected in (["demo"], []):
            with self.subTest(targets=selected), \
                    mock.patch.object(pkg, "apply_target", side_effect=AssertionError("apply_target must not run")):
                status, seq, out = self.apply_with_keys(container_only, 3, targets=selected, containers=["demo"],
                                                        mismatch="extra.db differs")
            self.assertEqual(status, pkg.KEYS_REFUSED, out)
            self.assertEqual(seq, [[pkg.BUILD_TOOL, "--check-keys", "tor-browser-bin"]])
            self.assertNotIn("publish databases", seq)

        # Host and multiple closed containers are deduplicated into one --check-keys call.
        combined = [("host", "aur", "lyrebird-proxy", "0.6.1-1", "0.6.2-1"),
                    ("demo", "aur", "lyrebird-proxy", "0.6.1-1", "0.6.2-1"),
                    ("demo", "aur", "tor-browser-bin", "14.0-1", "14.5-1"),
                    ("other", "aur", "tor-browser-bin", "14.0-1", "14.5-1")]
        with mock.patch.object(pkg, "apply_target", side_effect=AssertionError("apply_target must not run")):
            status, seq, out = self.apply_with_keys(combined, 3, containers=["demo", "other"])
        self.assertEqual(status, pkg.KEYS_REFUSED, out)
        self.assertEqual(seq, [[pkg.BUILD_TOOL, "--check-keys", "lyrebird-proxy", "tor-browser-bin"]])
        self.assertIn("===> refused before any change: host, demo, other (source signing keys not trusted).", out)

        # Second phase after a LOCachy source update checks container AUR keys too.
        after_src_rows = [("demo", "aur", "tor-browser-bin", "14.0-1", "14.5-1"),
                          ("locachy", "rebuild", "new source", "404a02c", "a" * 40)]
        status, seq, out = self.apply_with_keys(after_src_rows, 3, source_ok=True, containers=["demo"])
        self.assertEqual((status, seq), ("exec", ["source"]), out)
        with mock.patch.object(pkg, "apply_target", side_effect=AssertionError("apply_target must not run")):
            status, seq, out = self.apply_with_keys(after_src_rows, 3, after_source=True, containers=["demo"])
        self.assertEqual((status, seq),
                         (pkg.KEYS_REFUSED, ["save plan", [pkg.BUILD_TOOL, "--check-keys", "tor-browser-bin"]]), out)
        self.assertIn("Nothing more was changed: the LOCachy source installed first stays; no package, "
                      "repository database or package record.", out)

        # Explicit targets=[host, locachy, alpha] skips unselected beta's untrusted AUR key
        # both directly and on after_source=True.
        scoped_rows = [("host", "repo", "openssl", "3.6.5-1", "4.1.0-1"),
                       ("locachy", "rebuild", "its programs", "", ""),
                       ("alpha", "aur", "good-aur", "1-1", "2-1"),
                       ("beta", "aur", "tor-browser-bin", "14.0-1", "14.5-1")]
        for phase_two in (False, True):
            with self.subTest(after_source=phase_two):
                status, seq, out = self.apply_with_keys(scoped_rows, 3, targets=["host", "locachy", "alpha"],
                                                        after_source=phase_two, containers=["alpha", "beta"])
                self.assertEqual(status, pkg.KEYS_REFUSED, out)
                expected = (["save plan"] if phase_two else []) + [[pkg.BUILD_TOOL, "--check-keys", "good-aur"]]
                self.assertEqual(seq, expected)
                self.assertNotIn("tor-browser-bin", out)
                self.assertNotIn("beta", out)

    def test_trusted_container_aur_key_lets_apply_proceed(self):
        rows = [("host", "repo", "openssl", "3.6.5-1", "4.1.0-1"),
                ("demo", "aur", "tor-browser-bin", "14.0-1", "14.5-1")]
        status, seq, out = self.apply_with_keys(rows, 0, containers=["demo"])
        self.assertEqual(status, 0, out)
        self.assertEqual(seq, [[pkg.BUILD_TOOL, "--check-keys", "tor-browser-bin"],
                               "publish databases",
                               ["pacman", "-Su", "--noconfirm", *OWN],
                               [pkg.BUILD_TOOL, "tor-browser-bin"],
                               ["/usr/local/bin/locachy-app", "build", "demo"],
                               *END])
        self.assertIn("===> host: done", out)
        self.assertIn("===> demo: done", out)

        # Container-only apply with trusted key proceeds directly to container build.
        status, seq, out = self.apply_with_keys([("demo", "aur", "tor-browser-bin", "14.0-1", "14.5-1")],
                                                0, targets=["demo"], containers=["demo"])
        self.assertEqual(status, 0, out)
        self.assertEqual(seq, [[pkg.BUILD_TOOL, "--check-keys", "tor-browser-bin"],
                               [pkg.BUILD_TOOL, "tor-browser-bin"],
                               ["/usr/local/bin/locachy-app", "build", "demo"],
                               *END])

    def test_open_container_does_not_trigger_key_refusal(self):
        """A running or frozen container is skipped by apply_target and must
        not trigger a key refusal or block the host update."""
        rows = [("host", "repo", "openssl", "3.6.5-1", "4.1.0-1"),
                ("demo", "aur", "tor-browser-bin", "14.0-1", "14.5-1")]
        for state in ("running", "frozen"):
            with self.subTest(state=state):
                status, seq, out = self.apply_with_keys(rows, 3, containers=["demo"], states={"demo": state})
                self.assertEqual(status, 1, out)  # demo skipped by apply_target, not KEYS_REFUSED
                self.assertEqual(seq, ["publish databases",
                                       ["pacman", "-Su", "--noconfirm", *OWN],
                                       *END])
                self.assertIn("===> host: done", out)
                self.assertIn(f"===> demo is {state}: stop it first; left as it is", out)
                self.assertNotIn("refused before any change", out)

        # When both host and a running container have AUR updates, only the
        # host's AUR packages are passed to --check-keys; non-blocking host AUR
        # runs via locachy-build -i -r after host succeeds without an empty pacman -Su.
        mixed = [("host", "aur", "lyrebird-proxy", "0.6.1-1", "0.6.2-1"),
                 ("demo", "aur", "tor-browser-bin", "14.0-1", "14.5-1")]
        status, seq, out = self.apply_with_keys(mixed, 0, containers=["demo"], states={"demo": "running"})
        self.assertEqual(status, 1, out)
        self.assertEqual(seq, [[pkg.BUILD_TOOL, "--check-keys", "lyrebird-proxy"],
                               [pkg.BUILD_TOOL, "-i", "-r", "lyrebird-proxy"],
                               *END])
        self.assertIn("===> host: done", out)
        self.assertIn("===> host AUR lyrebird-proxy: done", out)
        self.assertIn("===> demo is running: stop it first; left as it is", out)

    def test_a_locachy_source_update_checks_keys_only_after_its_source_is_installed(self):
        """An Apply that also installs a LOCachy source commit installs it first
        (by design); the installed locachy-build may predate --check-keys, so
        the first phase asks it nothing. The updated updater checks the keys
        before any host target and refuses there, the host still unchanged."""
        rows = [("host", "aur", "lyrebird-proxy", "0.6.1-1", "0.6.2-1"),
                ("locachy", "rebuild", "new source and recipes from branch main (make.sh --boot)", "404a02c", "a" * 40)]
        status, seq, out = self.apply_with_keys(rows, 3, source_ok=True)
        self.assertEqual((status, seq), ("exec", ["source"]), out)
        # The updated updater saves its own fresh check first (as it always
        # has), so its refusal does not claim the plan is unchanged.
        status, seq, out = self.apply_with_keys(rows, 3, after_source=True)
        self.assertEqual((status, seq),
                         (pkg.KEYS_REFUSED, ["save plan", [pkg.BUILD_TOOL, "--check-keys", "lyrebird-proxy"]]), out)
        self.assertIn("Nothing more was changed: the LOCachy source installed first stays; no package, "
                      "repository database or package record.", out)
        self.assertNotIn("record or plan", out)
        self.assertIn(f"Trust them: locachy-build --trust-key {self.KEY}", out)
        self.assertNotIn("not done", out)

    def test_trusted_aur_keys_let_the_transaction_go_on_and_the_build_still_checks(self):
        # Non-blocking host AUR update runs after host via locachy-build -i -r.
        optional_rows = [("host", "repo", "openssl", "3.6.5-1", "4.1.0-1"),
                         ("host", "aur", "lyrebird-proxy", "0.6.1-1", "0.6.2-1")]
        check = [pkg.BUILD_TOOL, "--check-keys", "lyrebird-proxy"]
        build = [pkg.BUILD_TOOL, "-i", "-r", "lyrebird-proxy"]
        status, seq, out = self.apply_with_keys(optional_rows, 0, targets=["host"], tracked=False)
        self.assertEqual(status, 0, out)
        self.assertEqual(seq, [check, "publish databases",
                               ["pacman", "-Su", "--noconfirm", *OWN],
                               build, *END])
        self.assertIn("===> host: done", out)
        self.assertIn("===> host AUR lyrebird-proxy: done", out)
        status, seq, out = self.apply_with_keys(optional_rows, 0, targets=["host"], tracked=True)
        self.assertEqual(status, 0, out)
        self.assertEqual(seq, [check, "prepared transaction", build, *END])
        self.assertIn("===> host: done", out)
        self.assertIn("===> host AUR lyrebird-proxy: done", out)

        # Blocking host AUR package stays inside the single prepared transaction,
        # and a build failure inside the prepared phase stops before touching host.
        blocking_rows = [("host", "repo", "libjxl", "0.12-1", "0.13-1"),
                         ("host", "aur", "python-dlib", "20.1-1", "20.1-1 (rebuild for libjxl)")]
        check_b = [pkg.BUILD_TOOL, "--check-keys", "python-dlib"]
        for tracked in (False, True):
            status, seq, out = self.apply_with_keys(blocking_rows, 0, targets=["host"], tracked=tracked)
            self.assertEqual(status, 0, out)
            self.assertEqual(seq, [check_b, "prepared transaction", *END])
            self.assertIn("===> host: done", out)
        status, seq, out = self.apply_with_keys(blocking_rows, 0, targets=["host"], tracked=False, build_status=3)
        self.assertEqual(status, 1, out)
        self.assertEqual(seq, [check_b, "prepared transaction"])
        self.assertIn("===> host: not done", out)
        self.assertNotIn("refused before any change", out)

    def test_optional_host_aur_failure_never_halts_system_other_aur_or_containers(self):
        """A failing non-blocking host AUR app keeps its previous version and
        never stops host, locachy, other host AUR apps, containers, or plan settlement."""
        rows = [
            ("host", "repo", "openssl", "3.6.5-1", "4.1.0-1"),
            ("host", "aur", "bad-aur", "1-1", "2-1"),
            ("host", "aur", "good-aur", "1-1", "2-1"),
            ("locachy", "rebuild", "its programs", "", ""),
            ("alpha", "rebuild", "the host is updated", "", ""),
        ]
        seq, settled = [], []

        def fake_run(command, **kwargs):
            command = list(command)
            seq.append(command)
            if command[:3] == [pkg.BUILD_TOOL, "-i", "-r"] and command[3] == "bad-aur":
                return subprocess.CompletedProcess(command, 1, stdout="", stderr="")
            return subprocess.CompletedProcess(command, 0, stdout="", stderr="")

        output = io.StringIO()
        plan_rows = pkg.Plan(rows, prepared=None)
        patches = {
            "read_plan": mock.Mock(return_value=(plan_rows, "checked")),
            "source_setup_pending": lambda: False,
            "containers": mock.Mock(return_value=["alpha"]),
            "container_state": lambda name: "closed",
            "CONF_DIR": str(self.root / "no-containers"),
            "in_net": lambda cmd: cmd,
            "publish_merged": lambda: seq.append("publish databases"),
            "host_databases_mismatch": lambda: None,
            "rebuild_locachy": lambda force=False: seq.append("make.sh") or True,
            "baseline_recipes": lambda: {},
            "tracked_recipes": lambda r: {},
            "local_packages": lambda db: {},
            "local_recipes": lambda build=True: {},
            "local_names": lambda r=None: set(),
            "_missing_targets": lambda host: ([], []),
            "plan": lambda *a, **k: pkg.Plan([]),
            "settle_source_update": lambda r: settled.append("settled") or r,
            "save_plan": lambda r: seq.append("save plan"),
        }
        with contextlib.ExitStack() as stack:
            for k, v in patches.items():
                stack.enter_context(mock.patch.object(pkg, k, v))
            stack.enter_context(mock.patch.object(pkg.locachy_stack, "keyring_packages", lambda *a, **k: [], create=True))
            stack.enter_context(mock.patch.object(pkg.subprocess, "run", fake_run))
            stack.enter_context(mock.patch.object(pkg.lsys, "capture_command", fake_run))
            stack.enter_context(contextlib.redirect_stdout(output))
            stack.enter_context(contextlib.redirect_stderr(output))
            status = pkg.cmd_apply([])
        out = output.getvalue()
        self.assertEqual(status, 1, out)
        self.assertEqual(settled, ["settled"] * 2)
        self.assertEqual(seq, [
            [pkg.BUILD_TOOL, "--check-keys", "bad-aur", "good-aur"],
            "publish databases",
            ["pacman", "-Su", "--noconfirm", *OWN],
            [pkg.BUILD_TOOL, "-i", "-r", "bad-aur"],
            [pkg.BUILD_TOOL, "-i", "-r", "good-aur"],
            # LOCachy's programs and scripts rebuild once against the final host
            # before isolated containers build with the updated locachy-app.
            "make.sh",
            ["/usr/local/bin/locachy-app", "build", "alpha"],
            *END,
        ])
        self.assertIn("===> host: done", out)
        self.assertIn("===> locachy: done", out)
        self.assertIn("===> host AUR bad-aur: not done (previous installed version kept)", out)
        self.assertIn("===> host AUR good-aur: done", out)
        self.assertIn("===> alpha: done", out)
        self.assertIn("===> not done: bad-aur", out)

    def test_blocking_host_aur_pinned_in_snapshot_and_failure_stops_dependents_without_saving_plan(self):
        """plan() puts only blocking host AUR packages in transaction.snapshot();
        a prepared failure stops locachy and containers and preserves PLAN_FILE."""
        snapshots = []
        tx_stub = mock.Mock()
        tx_stub.snapshot.side_effect = lambda *args, **kwargs: snapshots.append(kwargs.get("aur")) or {"directory": str(self.root / "snap")}
        with mock.patch.multiple(
            pkg,
            check_source_update=lambda: None,
            source_setup_pending=lambda: False,
            repo_updates=lambda: ([("libjxl", "0.12-1", "0.13-1")], {"libjxl": "0.13-1"}),
            local_packages=lambda db: {"libjxl": "0.12-1", "python-dlib": "20.1-1", "optional-aur": "1-1"},
            baseline_recipes=lambda: {},
            tracked_recipes=lambda b: {},
            local_names=lambda r=None: set(),
            recipe_outputs=lambda r=None: {},
            _missing_targets=lambda h: ([], []),
            needed_gpu_packages=lambda *a, **k: [],
            containers=lambda: [],
            aur_versions=lambda names: {"python-dlib": "20.2-1", "optional-aur": "2-1"},
            blocking_aur_packages=lambda *a, **k: {"python-dlib": "rebuild for libjxl"},
            vercmp=lambda a, b: 1 if a != b else 0,
            host_hash=lambda: "h",
            transaction_host_hash=lambda: "h",
            plan_inputs=lambda: {},
            apps_rows=lambda *a, **k: [],
            aur_snapshot_entries=lambda names, *a: {n: {"target_version": "20.2-1"} for n in names},
            helper_module=lambda name: tx_stub,
            BUILT_HOST_FILE=str(self.root / "missing-built-host"),
            SOURCE_UNBUILT_FILE=str(self.root / "missing-unbuilt"),
        ):
            planned = pkg.plan()
        self.assertEqual(snapshots, [{"python-dlib": {"target_version": "20.2-1"}}])
        self.assertIn(("host", "aur", "python-dlib", "20.1-1", "20.2-1 (rebuild for libjxl)"), planned)
        self.assertIn(("host", "aur", "optional-aur", "1-1", "2-1"), planned)

        # If the blocking prepared transaction fails, locachy and containers do not run and PLAN_FILE is not overwritten.
        apply_rows = [
            ("host", "repo", "libjxl", "0.12-1", "0.13-1"),
            ("host", "aur", "python-dlib", "20.1-1", "20.2-1 (rebuild for libjxl)"),
            ("host", "aur", "optional-aur", "1-1", "2-1"),
            ("locachy", "rebuild", "its programs", "", ""),
            ("alpha", "rebuild", "the host is updated", "", ""),
        ]
        status, seq, out = self.apply_with_keys(apply_rows, 0, build_status=1, containers=["alpha"])
        self.assertEqual(status, 1, out)
        self.assertEqual(seq, [
            [pkg.BUILD_TOOL, "--check-keys", "optional-aur", "python-dlib"],
            "prepared transaction",
        ])
        self.assertNotIn("make.sh", seq)
        self.assertNotIn("save plan", seq)
        self.assertIn("===> host: not done", out)
        self.assertIn("===> stopping: LOCachy and container updates depend on the host", out)

    def test_the_key_check_imports_fetches_and_trusts_nothing(self):
        """Every program check_aur_keys could start is a recording double: the
        one it starts is locachy-build --check-keys. Its own code names no
        GnuPG, keyserver, import or trust operation; --trust-key is only text
        shown to a person."""
        started = []

        def record(*args, **kwargs):
            command = list(args[0]) if args and isinstance(args[0], (list, tuple)) else list(args)
            started.append(command)
            return subprocess.CompletedProcess(command, 3, stdout=f"lyrebird-proxy\tlyrebird-proxy\t{self.KEY}\t-\t-\n",
                                               stderr="")
        rows = [("host", "aur", "lyrebird-proxy", "0.6.1-1", "0.6.2-1")]
        with mock.patch.object(pkg.lsys, "capture_command", record), \
                mock.patch.object(pkg.subprocess, "run", record), mock.patch.object(pkg.subprocess, "Popen", record), \
                mock.patch.object(pkg.subprocess, "call", record), mock.patch.object(pkg.subprocess, "check_call", record), \
                mock.patch.object(pkg.subprocess, "check_output", record), mock.patch.object(pkg.os, "system", record), \
                mock.patch.object(pkg.os, "execv", record), mock.patch.object(pkg.os, "execvp", record), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(pkg.check_aur_keys(rows), pkg.KEYS_REFUSED)
        self.assertEqual(started, [[pkg.BUILD_TOOL, "--check-keys", "lyrebird-proxy"]])
        self.assertIn(f"Trust them: locachy-build --trust-key {self.KEY}", out.getvalue())
        self.assertNotIn("check it at:  -", out.getvalue())  # no upstream given: none shown
        source = inspect.getsource(pkg.check_aur_keys)
        for word in ("gpg", "--import", "--recv-keys", "--lsign", "--keyserver", "--edit-key", "--trust-model",
                     "LOCACHY_", "environ"):
            self.assertNotIn(word, source)
        self.assertEqual(set(re.findall(r"subprocess\.(\w+)", source)), {"CompletedProcess"})
        self.assertEqual(re.findall(r"lsys\.(\w+)", source), ["capture_command"])
        self.assertIn('command = [BUILD_TOOL, "--check-keys"] + aur', source)
        trust_lines = [line for line in source.splitlines() if "--trust-key" in line]
        self.assertTrue(trust_lines)
        for line in trust_lines:  # --trust-key: in what is printed only
            self.assertIn("print(", line)
        # No switch around it: apply has no option or variable that skips the check.
        apply_source = inspect.getsource(pkg.cmd_apply)
        self.assertIn('if not source_first and any(r[0] in order and r[1] == "aur" for r in rows):\n'
                      '        refused = check_aur_keys(rows, after_source, order)',
                      apply_source)

    def test_apply_refuses_a_plan_whose_inputs_changed(self):
        """The plan's binding: a source, manifest, rc.conf, host, pacman config
        or app configuration changed after Check means Apply refuses."""
        with tempfile.TemporaryDirectory(prefix="plan-binding-", dir=SCRATCH) as tmp:
            plan_file = os.path.join(tmp, "plan")
            inputs = {"source": "a", "manifest": "m"}
            rows = [("host", "repo", "base", "1", "2")]
            reference = {"directory": "sealed-plan"}
            Path(plan_file).write_text("# checked old\nhost\trepo\tbase\t1\t2\n")
            with self.assertRaisesRegex(RuntimeError, "Check again"):
                pkg.read_plan(plan_file, validate=True)
            with mock.patch.object(pkg, "PLAN_FILE", plan_file), \
                    mock.patch.object(pkg, "plan_inputs", lambda: self.fail("the plan's own binding is used")):
                pkg.save_plan(pkg.Plan(rows, dict(inputs), reference))
                with self.assertRaises(TypeError):
                    pkg.save_plan(pkg.Plan([object()], dict(inputs)))
            with mock.patch.object(pkg, "plan_inputs", lambda: inputs):
                loaded, checked = pkg.read_plan(plan_file, validate=True)
                self.assertEqual((loaded, loaded.prepared), (rows, reference))
                self.assertTrue(checked)
            with mock.patch.object(pkg, "plan_inputs", lambda: {"source": "a", "manifest": "changed"}):
                with self.assertRaisesRegex(RuntimeError, "inputs changed"):
                    pkg.read_plan(plan_file, validate=True)
            link = Path(tmp) / "linked-plan"
            link.symlink_to(plan_file)
            with self.assertRaisesRegex(RuntimeError, "unreadable or unbound"):
                pkg.read_plan(link, validate=True)

    def test_one_shared_base_per_batch_under_every_later_stage(self):
        """The pinned repository base is made once, first, by a stage of its own
        (no private home: the host package cache); every later stage (pooled and
        serial local workers, AUR, contracts) is given that base and finds its
        layer there. The base's view is unmounted and its layer removed when the
        batch ends: passed, failed in a later stage, or failed itself."""
        stages = []

        def stage(cmd, env):
            run, base = Path(env["LOCACHY_BUILD_RUN"]), env.get("LOCACHY_BUILD_BASE")
            action = tuple(a for a in cmd[1:] if a != reference["directory"])
            stages.append((action, env["LOCACHY_BUILD_PRIVATE_HOME"], env["LOCACHY_BUILD_REPO_ONLY"], base))
            if action == ("--prepare-base",):
                self.assertIsNone(base)
                (run / "upper/usr").mkdir(parents=True)
                if base_code == 0:
                    (run / "root").mkdir()
                return base_code
            self.assertTrue((Path(base) / "upper/usr").is_dir())
            if action == ("--validate-prepared",):
                self.result()
                return 0
            if action[1] == "--aur":
                return 1
            # The pooled worker defers; its serial retry builds, with the
            # whole pool's job budget.
            if env["LOCACHY_BUILD_REPO_ONLY"] == "1":
                return tx.SERIAL_DEPS
            self.assertRegex(env.get("LOCACHY_BUILD_JOBS", ""), r"^[1-9][0-9]*$")
            return 0

        reference, base_code = self.reference, 0
        code, ws, ran = run_stages(self.root, reference, stage, host=self.host)
        self.assertEqual(code, 0)
        base = str(ws / "base")
        local = ("--prepare", "--local", "example")
        self.assertEqual(stages, [(("--prepare-base",), "", "0", None), (local, "1", "1", base),
                                  (local, "1", "0", base), (("--validate-prepared",), "", "0", base)])
        self.assertEqual(ran, [["umount", "--", f"{base}/root"]])
        self.assertFalse(Path(base).exists())

        # An AUR stage fails: it was given the base, which is removed all the same.
        reference = tx.snapshot(self.root / "aur-records", self.sync, self.config, self.host, {},
                                aur={"demo-aur": {"installed_version": "1-1", "target_version": "2-1",
                                                  "reason": "r", "provides": []}})
        stages.clear()
        code, ws, ran = run_stages(self.root, reference, stage, host=self.host)
        self.assertEqual(code, 1)
        self.assertEqual(stages, [(("--prepare-base",), "", "0", None),
                                  (("--prepare", "--aur", "demo-aur"), "", "0", str(ws / "base"))])
        self.assertEqual(ran, [["umount", "--", str(ws / "base/root")]])
        self.assertFalse((ws / "base").exists())

        # The base stage fails (nothing mounted): no other stage runs, its leftovers go.
        stages.clear()
        base_code = 1
        code, ws, ran = run_stages(self.root, reference, stage, host=self.host)
        self.assertEqual(code, 1)
        self.assertEqual(stages, [(("--prepare-base",), "", "0", None)])
        self.assertEqual(ran, [])
        self.assertFalse((ws / "base").exists())


class CheckedDatabases(unittest.TestCase):
    """locachy-pkg's view of the repositories: checkupdates' databases as the
    stack resolves them (MERGED_DB), and their publication to the host."""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="checked-databases-", dir=SCRATCH)
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.checked = self.root / "checkupdates"
        self.merged = self.checked / "merged"
        self.db = self.root / "pacman"
        (self.db / "local").mkdir(parents=True)
        for name, value in (("CHECK_DB", str(self.checked)), ("MERGED_DB", str(self.merged)),
                            ("LOCAL_DB", str(self.db / "local"))):
            p = mock.patch.object(pkg, name, value)
            p.start()
            self.addCleanup(p.stop)

    def test_the_view_reads_the_real_local_database_through_a_link(self):
        (self.merged / "local").mkdir(parents=True)  # an empty directory: replaced by the link
        calls = []
        stack = load("stack_for_merge_linked", LINK / "locachy_stack.py")

        def fake_merge(source, target, repos):
            calls.append((source, target, repos))
            os.makedirs(target, exist_ok=True)

        with mock.patch.object(stack, "merge", fake_merge), \
                mock.patch.object(stack, "repositories", lambda config: ["core", "extra"]):
            for _ in range(2):
                stack.merge_linked(str(self.checked / "sync"), str(self.merged), str(self.db / "local"), pkg.PACMAN_CONFIG)
        self.assertTrue(os.path.islink(self.merged / "local"))
        self.assertEqual(os.readlink(self.merged / "local"), str(self.db / "local"))
        self.assertEqual(calls, [(str(self.checked / "sync"), str(self.merged / "sync"), ["core", "extra"])] * 2)

    def test_publish_replaces_the_hosts_databases_under_the_lock_and_records_them(self):
        (self.merged / "sync").mkdir(parents=True)
        (self.merged / "sync/core.db").write_bytes(b"core, unchanged by the stack")
        (self.merged / "sync/core.db.sig").write_bytes(b"signature of core")
        (self.merged / "sync/extra.db").write_bytes(b"extra, rewritten by the stack")
        (self.db / "sync").mkdir()
        (self.db / "sync/extra.db").write_bytes(b"extra as a plain pacman -Sy fetched it")
        (self.db / "sync/extra.db.sig").write_bytes(b"signature of the raw extra")
        recorded = []
        with mock.patch.object(pkg, "helper_module", lambda name: tx), \
                mock.patch.object(pkg.locachy_stack, "record", lambda sync, record=None: recorded.append(
                    (sync, record, (self.db / "db.lck").exists()))):
            pkg.publish_merged()
        self.assertEqual((self.db / "sync/core.db.sig").read_bytes(), b"signature of core")
        self.assertEqual((self.db / "sync/extra.db").read_bytes(), b"extra, rewritten by the stack")
        self.assertFalse((self.db / "sync/extra.db.sig").exists())
        # Recorded, still under pacman's lock; the lock is gone afterwards.
        self.assertEqual(recorded, [(str(self.db / "sync"), None, True)])
        self.assertFalse((self.db / "db.lck").exists())

    def test_each_check_fetches_the_checked_databases_whole(self):
        # Every Check refreshes into a clean empty staging sync directory under
        # CHECK_DB so pacman never validates stale local .db/.db.sig or resumes
        # leftover .part files, then atomically publishes verified DBs into CHECK_DB/sync.
        (self.checked / "sync").mkdir(parents=True)
        for name in ("multilib-x86-64-v2.db", "multilib-x86-64-v2.db.sig", "notes.txt"):
            (self.checked / "sync" / name).write_bytes(b"fetched earlier")
            os.utime(self.checked / "sync" / name, (1793925963, 1793925963))
        seen = {}

        def run(command, **kwargs):
            if command[:2] == ["pacman", "-Sy"]:
                stage = Path(command[command.index("--dbpath") + 1])
                self.assertEqual(stage.parent, self.checked)
                self.assertEqual(os.listdir(stage / "sync"), [])
                seen["stage_empty"] = True
                seen["timeout"] = kwargs["timeout"]
                self.assertEqual(command[:3], ["pacman", "-Sy", "--disable-sandbox-filesystem"])
                self.assertEqual(command[command.index("--config") + 1], pkg.PACMAN_CONFIG)
                (stage / "sync/multilib-x86-64-v2.db").write_bytes(b"fresh database")
            return subprocess.CompletedProcess(command, 0, stdout="", stderr="")

        with mock.patch.object(pkg.subprocess, "run", run), \
                mock.patch.object(pkg, "in_net", lambda command: command), \
                mock.patch.object(pkg.locachy_stack, "merge_linked"), \
                mock.patch.object(pkg, "ignored_packages", lambda: set()), \
                mock.patch.object(pkg, "local_packages", lambda db: {}):
            pkg.repo_updates()
        self.assertEqual(seen, {"stage_empty": True, "timeout": pkg.CHECK_TIMEOUT})
        self.assertEqual((self.checked / "sync/multilib-x86-64-v2.db").read_bytes(), b"fresh database")
        self.assertFalse((self.checked / "sync/multilib-x86-64-v2.db.sig").exists())
        self.assertEqual(os.stat(self.checked / "sync/notes.txt").st_mtime, 1793925963.0)

    @unittest.skipUnless(shutil.which("vercmp"), "pacman's vercmp is not installed here")
    def test_updates_are_the_views_newest_except_what_pacman_conf_holds_back(self):
        real_run = subprocess.run
        # The merged view: each name once, its winning layer's version (here core).
        listed = ("core openssl 4.1.0-1\ncore tor 0.4.9.16-1\ncore linux 7.4-1\n"
                  "cachyos-core-v3 zlib 1.3-1\n")

        def run(command, **kwargs):
            if command[0] == "vercmp":
                return real_run(command, **kwargs)
            if command[:2] == ["pacman", "-Sl"]:
                self.assertEqual(command, ["pacman", "-Sl", "--dbpath", str(self.merged), "--config", pkg.PACMAN_CONFIG])
                return subprocess.CompletedProcess(command, 0, stdout=listed, stderr="")
            if command[:2] == ["pacman", "-Sy"]:
                stage = Path(command[command.index("--dbpath") + 1])
                (stage / "sync/core.db").write_bytes(b"fixture database")
                return subprocess.CompletedProcess(command, 0, stdout="", stderr="")
            # Any other subprocess belongs to the fixture's local queries.
            return subprocess.CompletedProcess(command, 2, stdout="", stderr="")

        (self.checked / "sync").mkdir(parents=True)
        (self.checked / "sync/core.db").write_bytes(b"fixture database")
        installed = {"openssl": "3.6.5-1.1", "tor": "0.4.9.14-1.1", "linux": "7.3-2", "zlib": "1.3-1",
                     "bash": "5.3-1"}
        with mock.patch.object(pkg.subprocess, "run", run), \
                mock.patch.object(pkg, "in_net", lambda command: command), \
                mock.patch.object(pkg.locachy_stack, "merge_linked"), \
                mock.patch.object(pkg, "ignored_packages", lambda: {"linux"}), \
                mock.patch.object(pkg, "local_packages", lambda db: dict(installed)):
            updates, newest = pkg.repo_updates()
        self.assertEqual(newest, {"openssl": "4.1.0-1", "tor": "0.4.9.16-1", "linux": "7.4-1", "zlib": "1.3-1"})
        # Held back: linux. Not in the view: bash. Equal: zlib.
        self.assertEqual(updates, [("openssl", "3.6.5-1.1", "4.1.0-1"), ("tor", "0.4.9.14-1.1", "0.4.9.16-1")])

    def test_refresh_failures_preserve_real_reason_and_never_merge_or_save(self):
        reasons = ("error: failed retrieving file 'extra.db': HTTP 404\n",
                   "error: core: signature from Example is unknown trust\n",
                   "error: failed to initialize alpm library: database is incorrect version\n",
                   "error: could not lock database: File exists\n")
        for reason in reasons:
            with self.subTest(reason=reason), \
                    mock.patch.object(pkg.subprocess, "run", return_value=subprocess.CompletedProcess(
                        [], 1, stdout=":: Synchronizing package databases...\n", stderr=reason)), \
                    mock.patch.object(pkg, "in_net", side_effect=lambda c: ["ip", "netns", "exec", "locachy-net"] + c), \
                    mock.patch.object(pkg.locachy_stack, "merge_linked") as merge, \
                    mock.patch.object(pkg, "save_plan") as save:
                with self.assertRaises(RuntimeError) as error:
                    pkg.repo_updates()
                self.assertIn(reason.strip(), str(error.exception))
                self.assertIn("Synchronizing package databases", str(error.exception))
                self.assertNotIn("Cannot fetch updates", str(error.exception))
                merge.assert_not_called()
                save.assert_not_called()
                command = pkg.subprocess.run.call_args.args[0]
                self.assertEqual(command[:5], ["ip", "netns", "exec", "locachy-net", "pacman"])
                self.assertEqual(Path(command[command.index("--dbpath") + 1]).parent, self.checked)
                self.assertNotIn("-Syu", command)
                self.assertNotIn("--noconfirm", command)  # never auto-import a signing key
                self.assertEqual(pkg.subprocess.run.call_args.kwargs["stdin"], subprocess.DEVNULL)
        self.assertEqual(os.readlink(self.checked / "local"), str(self.db / "local"))

    def test_refresh_timeout_reports_partial_stdout_and_stderr(self):
        failure = subprocess.TimeoutExpired(["pacman"], pkg.CHECK_TIMEOUT,
                    output=b":: Synchronizing...\n", stderr=b"error: mirror connection stalled\n")

        def run(command, **kwargs):  # pacman-conf names the repositories; the refresh stalls
            if command[0] == "pacman-conf":
                return subprocess.CompletedProcess(command, 0, "core\n", "")
            raise failure
        with mock.patch.object(pkg.subprocess, "run", side_effect=run), \
                mock.patch.object(pkg, "in_net", side_effect=lambda c: c), \
                mock.patch.object(pkg.locachy_stack, "merge_linked") as merge:
            with self.assertRaisesRegex(RuntimeError, "timed out") as error:
                pkg.repo_updates()
        self.assertIn("Synchronizing", str(error.exception))
        self.assertIn("mirror connection stalled", str(error.exception))
        merge.assert_not_called()

    def test_misplaced_local_database_is_not_replaced_or_read_through(self):
        wrong = self.checked / "local"
        wrong.mkdir(parents=True)
        (wrong / "keep").write_text("private database")
        with mock.patch.object(pkg.subprocess, "run") as run:
            self.assertRaisesRegex(RuntimeError, "local database link", pkg.checked_pacman_sync)
        run.assert_not_called()
        self.assertEqual((wrong / "keep").read_text(), "private database")

    def test_query_failure_is_not_an_empty_successful_update_check(self):
        def run(command, **kwargs):
            if "-Sy" in command:
                stage = Path(command[command.index("--dbpath") + 1])
                (stage / "sync/core.db").write_bytes(b"fixture")
                return subprocess.CompletedProcess(command, 0, "", "")
            return subprocess.CompletedProcess(command, 1, "", "error: core.db is unreadable")
        with mock.patch.object(pkg.subprocess, "run", side_effect=run), \
                mock.patch.object(pkg, "in_net", side_effect=lambda c: c), \
                mock.patch.object(pkg.locachy_stack, "merge_linked"), mock.patch.object(pkg, "ignored_packages") as ignored:
            self.assertRaisesRegex(RuntimeError, "core.db is unreadable", pkg.repo_updates)
        ignored.assert_not_called()

    def test_plan_error_is_readable_and_keeps_previous_plan(self):
        old = self.root / "plan"
        old.write_text("# checked earlier\nhost\\trepo\\tbase\\t1\\t2\n")
        before = old.read_bytes()
        reason = "repository refresh failed:\nerror: extra.db: HTTP 404"
        stderr, stdout = io.StringIO(), io.StringIO()
        with mock.patch.object(pkg, "PLAN_FILE", str(old)), \
                mock.patch.object(pkg, "plan", side_effect=RuntimeError(reason)), \
                mock.patch.object(pkg, "save_plan") as save, \
                contextlib.redirect_stderr(stderr), contextlib.redirect_stdout(stdout):
            self.assertEqual(pkg.cmd_plan([]), 1)
        save.assert_not_called()
        self.assertEqual(old.read_bytes(), before)
        self.assertIn(reason, stderr.getvalue())
        self.assertIn("locachy-pkg source-update", stderr.getvalue())  # the way out, when Check cannot
        self.assertNotIn("locachy-repos keyring", stderr.getvalue())
        self.assertNotIn("Traceback", stderr.getvalue())
        self.assertNotIn("Everything is up to date", stdout.getvalue())

    def test_plan_pgp_error_shows_utc_time_and_keyring_rebuild_hint(self):
        old = self.root / "plan"
        old.write_text("# checked earlier\nhost\trepo\tbase\t1\t2\n")
        reasons = (
            "repository refresh failed:\nerror: core: signature from Example is unknown trust",
            "repository refresh failed:\nerror: extra: PGP signature could not be verified",
            'repository refresh failed:\nerror: key "0123456789ABCDEF" is unknown',
            'repository refresh failed:\nerror: key "0123456789ABCDEF" is expired',
        )
        for reason in reasons:
            with self.subTest(reason=reason):
                stderr, stdout = io.StringIO(), io.StringIO()
                with mock.patch.object(pkg, "PLAN_FILE", str(old)), \
                        mock.patch.object(pkg, "plan", side_effect=RuntimeError(reason)), \
                        mock.patch.object(pkg, "save_plan") as save, \
                        contextlib.redirect_stderr(stderr), contextlib.redirect_stdout(stdout):
                    self.assertEqual(pkg.cmd_plan([]), 1)
                save.assert_not_called()
                err = stderr.getvalue()
                self.assertIn(reason, err)
                self.assertIn("locachy-pkg source-update", err)
                self.assertIn("locachy-repos keyring", err)
                self.assertRegex(err, r"\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2} UTC")
                self.assertNotIn("Traceback", err)

    @unittest.skipUnless(HAVE_PACMAN and os.geteuid() == 0, "real private refresh needs Linux root (a user namespace suffices)")
    def test_real_private_refresh_success_and_failure_never_touch_host_databases(self):
        mirror = self.root / "mirror"
        mirror.mkdir()
        # A real pacman database is copied from the fixture helper below.
        sync_db(mirror / "fixture.db", [("sample", "2-1")])
        local_db(self.db / "local")
        host_sync = self.db / "sync"
        host_sync.mkdir()
        (host_sync / "fixture.db").write_bytes(b"host database sentinel")
        conf = self.root / "pacman.conf"
        # Signature policy and root downloader apply only to these synthetic
        # file:// fixtures inside the private test root, never the real host.
        conf.write_text(f"[options]\nArchitecture = x86_64\nSigLevel = Never\nDownloadUser = root\n"
                        f"[fixture]\nServer = file://{mirror}\n")
        stack = load("stack_refresh_fixture", LINK / "locachy_stack.py")
        with mock.patch.object(pkg, "PACMAN_CONFIG", str(conf)), \
                mock.patch.object(pkg, "in_net", side_effect=lambda c: c), \
                mock.patch.object(pkg, "helper_module", return_value=stack), \
                contextlib.redirect_stderr(io.StringIO()):
            updates, newest = pkg.repo_updates()
            self.assertEqual(newest, {"sample": "2-1"})
            self.assertEqual(updates, [])
            self.assertEqual(os.readlink(self.checked / "local"), str(self.db / "local"))
            self.assertEqual((host_sync / "fixture.db").read_bytes(), b"host database sentinel")
            (mirror / "fixture.db").unlink()
            # No mirror has the requested database, although the host itself
            # has network access. The actual pacman reason must survive.
            with self.assertRaises(RuntimeError) as error:
                pkg.repo_updates()
            self.assertIn("fixture.db", str(error.exception))
            self.assertNotIn("Cannot fetch updates", str(error.exception))
            self.assertEqual((host_sync / "fixture.db").read_bytes(), b"host database sentinel")
        self.assertEqual(sorted(p.name for p in host_sync.iterdir()), ["fixture.db"])

    @unittest.skipUnless(HAVE_PACMAN, "pacman is not installed here")
    def test_a_repository_lookup_reads_the_fetched_databases_a_bare_name_the_stack(self):
        # The plan pins a tracked package's official stable source by asking
        # [extra] itself (extra/labwc). The stack's view has no [extra] labwc
        # once CachyOS has rebuilt it (0.20.2-1.1 beats 0.20.2-1).
        conf = self.root / "pacman.conf"
        conf.write_text("[options]\nArchitecture = x86_64\nSigLevel = Never\n"
                        "[cachyos-extra-v3]\nServer = file:///nonexistent\n"
                        "[extra]\nServer = file:///nonexistent\n")
        (self.checked / "sync").mkdir(parents=True)
        local_db(self.checked / "local")
        local_db(self.db / "local")
        sync_db(self.checked / "sync/cachyos-extra-v3.db", [("labwc", "0.20.2-1.1")])
        sync_db(self.checked / "sync/extra.db", [("labwc", "0.20.2-1"), ("foot", "1.24-1")])
        stack = load("stack_for_views", LINK / "locachy_stack.py")
        with mock.patch.object(pkg, "PACMAN_CONFIG", str(conf)), \
                mock.patch.object(pkg, "helper_module", lambda name: stack):
            stack.merge_linked(str(self.checked / "sync"), str(self.merged), str(self.db / "local"), str(conf))
            self.assertEqual(pkg.repo_info("extra/labwc")[:2], ("extra", "0.20.2-1"))
            self.assertEqual(pkg.repo_info("labwc")[:2], ("cachyos-extra-v3", "0.20.2-1.1"))
            self.assertEqual(pkg.repo_info("foot")[:2], ("extra", "1.24-1"))
            self.assertIsNone(pkg.repo_info("extra/absent"))

    @unittest.skipUnless(HAVE_PACMAN, "pacman is not installed here")
    def test_the_record_decides_whether_the_host_databases_are_the_published_ones(self):
        stack = load("stack_for_record", LINK / "locachy_stack.py")
        stack.RECORD = str(self.root / "sync-published.json")
        conf = self.root / "pacman.conf"
        conf.write_text("[options]\nArchitecture = x86_64\n[core]\nServer = file:///nonexistent\n")
        (self.db / "sync").mkdir()
        (self.db / "sync/core.db").write_bytes(b"core as LOCachy published it")
        with mock.patch.object(pkg, "helper_module", lambda name: stack), \
                mock.patch.object(pkg, "PACMAN_CONFIG", str(conf)):
            self.assertIsNone(pkg.host_databases_mismatch())  # nothing published here yet
            stack.record(str(self.db / "sync"), stack.RECORD)
            self.assertIsNone(pkg.host_databases_mismatch())
            (self.db / "sync/core.db").write_bytes(b"core as a plain pacman -Sy fetched it")
            self.assertIn("core.db is not the database LOCachy published", pkg.host_databases_mismatch())

    def test_locachy_installs_run_only_on_the_published_databases(self):
        calls = []
        err = io.StringIO()
        real_exists = os.path.exists
        with mock.patch.object(pkg, "host_databases_mismatch",
                               lambda: "extra.db is not the database LOCachy published"), \
                mock.patch.object(pkg.subprocess, "run",
                                  lambda *a, **k: calls.append(a[0]) or subprocess.CompletedProcess(a[0], 0)), \
                mock.patch.object(pkg.os.path, "exists",
                                  lambda path: False if path == "/run/netns/locachy-net" else real_exists(path)), \
                contextlib.redirect_stderr(err):
            self.assertFalse(pkg.run_pacman(["pacman", "-S", "--needed", "--noconfirm", "foot"]))
            self.assertTrue(pkg.run_pacman(["pacman", "-D", "--asdeps", "foot"], quiet=True))
            with self.assertRaises(ValueError):  # no shell strings
                pkg.run_pacman("pacman -D --asdeps foot >/dev/null 2>&1")
        self.assertEqual(calls, [["pacman", "-D", "--asdeps", "foot"]])  # only the -D ran
        self.assertIn("check for updates and apply", err.getvalue())

    def test_queries_read_the_stacks_view_once_checked(self):
        with mock.patch.object(pkg, "PACMAN_CONFIG", "/fixture/pacman.conf"):
            self.assertEqual(pkg.sync_options(), ["--config", "/fixture/pacman.conf"])
            (self.merged / "sync").mkdir(parents=True)
            self.assertEqual(pkg.sync_options(), ["--config", "/fixture/pacman.conf", "--dbpath", str(self.merged)])
            self.assertEqual(pkg.sync_options(str(self.checked)),
                             ["--config", "/fixture/pacman.conf", "--dbpath", str(self.checked)])

    @unittest.skipUnless(shutil.which("pacman-conf"), "pacman-conf is not installed here")
    def test_held_packages_come_from_pacman_conf(self):
        conf = self.root / "pacman.conf"
        conf.write_text("[options]\nIgnorePkg = linux linux-headers\n")
        with mock.patch.object(pkg, "PACMAN_CONFIG", str(conf)):
            self.assertEqual(pkg.ignored_packages(), {"linux", "linux-headers"})

    def test_nothing_is_published_without_checked_databases_or_while_pacman_runs(self):
        with mock.patch.object(pkg, "helper_module", lambda name: tx):
            with self.assertRaisesRegex(RuntimeError, "check for updates first"):
                pkg.publish_merged()
            (self.merged / "sync").mkdir(parents=True)
            (self.merged / "sync/core.db").write_bytes(b"checked core")
            (self.db / "db.lck").write_text("a running pacman")
            with self.assertRaisesRegex(tx.TransactionError, "database is locked"):
                pkg.publish_merged()
        self.assertFalse((self.db / "sync").exists())
        self.assertEqual((self.db / "db.lck").read_text(), "a running pacman")


class PreparedAurRebuild(unittest.TestCase):
    """Host AUR updates and library-bump rebuilds share the prepared snapshot
    and single host transaction with local recipes."""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="prepared-aur-", dir=SCRATCH)
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.sync = self.root / "check/sync"
        self.sync.mkdir(parents=True)
        (self.sync / "extra.db").write_bytes(b"checked extra")
        self.config = self.root / "pacman.conf"
        self.config.write_text("[options]\nArchitecture = x86_64\n[extra]\nServer = https://mirror.example/$repo\n")
        self.records = self.root / "records"
        self.host = "host-before"
        self.patch_file = self.root / "python-dlib.sed"
        self.patch_file.write_text("s/^_build_cuda=1$/_build_cuda=0/\n")
        self.recipe = self.root / "source/pkgbuilds/example"
        self.recipe.mkdir(parents=True)
        (self.recipe / "PKGBUILD").write_text("pkgname=example\n")
        self.db = self.root / "real-db"
        (self.db / "local").mkdir(parents=True)
        stack_patch = mock.patch.object(tx.locachy_stack, "keyring_packages", lambda *a, **k: [], create=True)
        stack_patch.start()
        self.addCleanup(stack_patch.stop)

    def test_snapshot_pins_aur_patch_and_rejects_changes(self):
        ref = tx.snapshot(
            self.records, self.sync, self.config, self.host, {},
            aur={"python-dlib": {
                "installed_version": "20.1-1",
                "target_version": "20.1-1",
                "reason": "rebuilt for libjxl (0.13.0-1.1) (libjxl.so=0.12-64)",
                "provides": ["python-dlib=20.1-1"],
                "patch_path": str(self.patch_file),
            }},
        )
        directory, data = tx.load_snapshot(ref, self.host)
        self.assertEqual(tx.prepared_names(data), ["python-dlib"])
        self.assertEqual(data["aur"]["python-dlib"]["patch_sha256"], tx.file_hash(self.patch_file))
        self.patch_file.write_text("s/^_build_cuda=1$/_build_cuda=2/\n")
        with self.assertRaisesRegex(tx.TransactionError, "AUR patch input changed"):
            tx.load_snapshot(ref, self.host)

    def test_aur_and_local_outputs_install_in_one_transaction_with_unique_repo_names(self):
        ref = tx.snapshot(
            self.records, self.sync, self.config, self.host,
            {"example": {"baseline_dir": str(self.recipe), "recipe_dir": str(self.recipe)}},
            aur={"python-dlib": {
                "installed_version": "20.1-1",
                "target_version": "20.1-1",
                "reason": "rebuilt for libjxl (0.13.0-1.1) (libjxl.so=0.12-64)",
                "provides": [],
                "patch_path": str(self.patch_file),
            }},
        )
        directory, data = tx.load_snapshot(ref, self.host)
        base_text = "libjxl 0.13.0-1.1\n"
        target_text = "example 2-1\nlibjxl 0.13.0-1.1\npython-dlib 20.1-1\n"
        p_loc = directory / "prepared/example"
        p_aur = directory / "prepared/python-dlib"
        p_loc.mkdir(parents=True)
        p_aur.mkdir(parents=True)
        a_loc = p_loc / "example-2-1-x86_64.pkg.tar.zst"
        a_aur = p_aur / "python-dlib-20.1-1-x86_64.pkg.tar.zst"
        a_loc.write_bytes(b"local archive")
        a_aur.write_bytes(b"rebuilt dlib archive against 0.13")
        for p in (p_loc, p_aur):
            (p / "target-base-packages.txt").write_text(base_text)
            (p / "target-packages.txt").write_text(target_text)
        artifacts = {"example": tx.file_hash(a_loc), "python-dlib": tx.file_hash(a_aur)}
        r_loc = {
            "name": "example", "version": "2-1", "artifact": str(a_loc), "sha256": artifacts["example"],
            "source_host_sha256": self.host, "recipe_sha256": data["recipes"]["example"]["recipe_sha256"],
            "target_base_sha256": tx.file_hash(p_loc / "target-base-packages.txt"),
            "target_packages_sha256": tx.file_hash(p_loc / "target-packages.txt"),
            "tests": {"passed": True, "artifacts": artifacts}, "record": {"recipe": "h"},
        }
        r_aur = {
            "name": "python-dlib", "kind": "aur", "version": "20.1-1", "artifact": str(a_aur),
            "sha256": artifacts["python-dlib"], "source_host_sha256": self.host,
            "patch_sha256": data["aur"]["python-dlib"]["patch_sha256"], "extra_artifacts": [],
            "target_base_sha256": tx.file_hash(p_aur / "target-base-packages.txt"),
            "target_packages_sha256": tx.file_hash(p_aur / "target-packages.txt"),
            "tests": {"passed": True, "id": tx.AUR_SMOKE_GATE, "artifact_sha256": artifacts["python-dlib"],
                      "artifacts": artifacts, "test_hash": "a" * 64},
        }
        tx.write_json(p_loc / "result.json", r_loc)
        tx.write_json(p_aur / "result.json", r_aur)
        results = tx.reusable_results(directory, data)
        self.assertEqual(set(results), {"example", "python-dlib"})

        repo_added = []
        pacman_calls = []

        def run(command, **kwargs):
            if command[0] == "repo-add":
                Path(command[1]).write_bytes(b"db")
                repo_added.extend(Path(x).name for x in command[2:])
                return subprocess.CompletedProcess(command, 0)
            inner = command[10:]
            pacman_calls.append(inner)
            if "-Sup" in inner:
                return subprocess.CompletedProcess(
                    command, 0,
                    stdout="LOCACHY-PACKAGE libjxl 0.13.0-1.1\nLOCACHY-PACKAGE example 2-1\nLOCACHY-PACKAGE python-dlib 20.1-1\n",
                )
            for entry in ("libjxl-0.13.0-1.1", "example-2-1", "python-dlib-20.1-1"):
                (self.db / "local" / entry).mkdir(exist_ok=True)
                (self.db / "local" / entry / "desc").write_text("entry")
                (self.db / "local" / entry / "files").write_text("entry")
            return subprocess.CompletedProcess(command, 0)

        self.assertTrue(tx.install(ref, directory, data, results, lambda: self.host, str(self.db), run,
                                   record=str(self.root / "sync-published.json")))
        self.assertEqual(len(repo_added), 2)
        self.assertTrue(any(n.startswith("python-dlib-20.1-1-x86_64.locachy-") and n.endswith(".pkg.tar.zst")
                            for n in repo_added), repo_added)
        self.assertEqual(len(pacman_calls), 2)
        for cmd in pacman_calls:
            self.assertIn("locachy-validated/example=2-1", cmd)
            self.assertIn("locachy-validated/python-dlib=20.1-1", cmd)

    def test_blocking_aur_packages_parses_soname_and_removal_breaks(self):
        merged = self.root / "merged"
        (merged / "sync").mkdir(parents=True)
        stdout = (
            ":: installing libjxl (0.13.0-1.1) breaks dependency 'libjxl.so=0.12-64' required by python-dlib\n"
            ":: installing libjxl (0.13.0-1.1) breaks dependency 'libjxl_threads.so=0.12-64' required by python-dlib\n"
            ":: installing wlroots (0.20-1) breaks dependency 'wlroots.so=19-64' required by labwc-locachy\n"
            ":: removing old-lib breaks dependency 'old-lib.so=1-64' required by other-aur\n"
        )
        fake = subprocess.CompletedProcess(["pacman"], 1, stdout=stdout, stderr="error: failed to prepare transaction\n")
        with mock.patch.object(pkg, "MERGED_DB", str(merged)), \
                mock.patch.object(pkg, "PACMAN_CONFIG", str(self.config)), \
                mock.patch.object(pkg.subprocess, "run", return_value=fake):
            found = pkg.blocking_aur_packages(
                {"python-dlib": "20.1-1", "other-aur": "1-1", "non-aur": "1-1"},
                {"python-dlib": "20.1-1", "other-aur": "1-1"},
                {"labwc-locachy"},
            )
        self.assertEqual(found, {
            "python-dlib": "rebuild for libjxl",
            "other-aur": "rebuild for old-lib",
        })

    def test_order_aur_names_builds_dependencies_before_dependents(self):
        local = self.root / "local-db"
        (local / "howdy-git-3.0-1").mkdir(parents=True)
        (local / "howdy-git-3.0-1/desc").write_text("%NAME%\nhowdy-git\n\n%DEPENDS%\npython-dlib>=20.0\n\n")
        (local / "python-dlib-cuda-20.1-1").mkdir(parents=True)
        (local / "python-dlib-cuda-20.1-1/desc").write_text(
            "%NAME%\npython-dlib-cuda\n\n%PROVIDES%\npython-dlib=20.1-1\n\n"
        )
        (local / "unrelated-1-1").mkdir(parents=True)
        (local / "unrelated-1-1/desc").write_text("%NAME%\nunrelated\n\n")
        ordered = tx.order_aur_names(["howdy-git", "python-dlib-cuda", "unrelated"], local)
        self.assertLess(ordered.index("python-dlib-cuda"), ordered.index("howdy-git"))
        self.assertEqual(set(ordered), {"howdy-git", "python-dlib-cuda", "unrelated"})


    def test_blocking_aur_packages_detects_stale_python_site_packages(self):
        local = self.root / "local-db"
        def add_pkg(name, ver, files):
            d = local / f"{name}-{ver}"
            d.mkdir(parents=True)
            (d / "desc").write_text(f"%NAME%\n{name}\n\n%VERSION%\n{ver}\n\n")
            (d / "files").write_text("%FILES%\n" + "\n".join(files) + "\n\n")
        add_pkg("python", "3.13.7-1", ["usr/bin/python", "usr/bin/python3.13"])
        add_pkg("pikaur", "1.34-1", ["usr/bin/pikaur", "usr/lib/python3.13/site-packages/pikaur/main.py"])
        add_pkg("python-dlib", "20.1-1", ["usr/lib/python3.13/site-packages/dlib.cpython-313-x86_64-linux-gnu.so"])
        add_pkg("python311", "3.11.9-1", ["usr/bin/python3.11", "usr/lib/python3.11/site-packages/README.txt"])
        add_pkg("native-tool", "1.0-1", ["usr/bin/native-tool"])

        foreign = {"pikaur": "1.34-1", "python-dlib": "20.1-1", "python311": "3.11.9-1", "native-tool": "1.0-1"}
        aur = dict(foreign)
        with mock.patch.object(pkg, "LOCAL_DB", str(local)), \
                mock.patch.object(pkg, "MERGED_DB", str(self.root / "no-merged")):
            # Patch-only Python update: no rebuilds.
            self.assertEqual(pkg.blocking_aur_packages(foreign, aur, set(), target_versions={"python": "3.13.8-1"}), {})
            # Minor Python update (3.13 -> 3.14): flags pikaur and python-dlib, skips alt interpreter and native pkg.
            self.assertEqual(pkg.blocking_aur_packages(foreign, aur, set(), target_versions={"python": "3.14.0-1"}), {
                "pikaur": "rebuild for python 3.14",
                "python-dlib": "rebuild for python 3.14",
            })
            # Host already on Python 3.14 with check_pacman=False: still catches stale 3.13 site-packages.
            (local / "python-3.13.7-1/desc").write_text("%NAME%\npython\n\n%VERSION%\n3.14.0-1\n\n")
            with mock.patch.object(pkg.subprocess, "run", side_effect=AssertionError("pacman should not run")):
                self.assertEqual(pkg.blocking_aur_packages(foreign, aur, set(), check_pacman=False), {
                    "pikaur": "rebuild for python 3.14",
                    "python-dlib": "rebuild for python 3.14",
                })

    def test_order_aur_names_prioritizes_aur_helper_owner(self):
        local = self.root / "local-db"
        def add_pkg(name, ver, deps=(), files=()):
            d = local / f"{name}-{ver}"
            d.mkdir(parents=True)
            body = f"%NAME%\n{name}\n\n%VERSION%\n{ver}\n\n"
            if deps:
                body += "%DEPENDS%\n" + "\n".join(deps) + "\n\n"
            (d / "desc").write_text(body)
            if files:
                (d / "files").write_text("%FILES%\n" + "\n".join(files) + "\n\n")
        add_pkg("alpha-aur", "1-1")
        add_pkg("howdy-git", "3.0-1", deps=("python-dlib>=20.0",))
        add_pkg("python-dlib", "20.1-1")
        add_pkg("pikaur", "1.34-1", files=("usr/bin/pikaur", "usr/lib/python3.13/site-packages/pikaur/main.py"))

        ordered = tx.order_aur_names(["alpha-aur", "howdy-git", "python-dlib", "pikaur"], local)
        self.assertEqual(ordered[0], "pikaur")
        self.assertLess(ordered.index("python-dlib"), ordered.index("howdy-git"))

        # Dependencies of the helper itself still build before the helper.
        add_pkg("helper-dep", "1-1")
        (local / "pikaur-1.34-1/desc").write_text("%NAME%\npikaur\n\n%VERSION%\n1.34-1\n\n%DEPENDS%\nhelper-dep\n\n")
        ordered_dep = tx.order_aur_names(["alpha-aur", "helper-dep", "pikaur"], local)
        self.assertLess(ordered_dep.index("helper-dep"), ordered_dep.index("pikaur"))


class ContainerParallelApply(unittest.TestCase):
    """Deduplicated container AUR/local prebuilds and bounded parallel isolated
    container overlay builds, keeping host="1" app targets serialized."""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="container-parallel-", dir=SCRATCH)
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.conf = self.root / "containers"
        self.conf.mkdir()

    def write_conf(self, name, body):
        (self.conf / f"{name}.conf").write_text(body, encoding="utf-8")

    def run_apply(self, rows, run_mock, states=None, recipes=None, env=None):
        container_states = dict(states or {})
        local_recs = dict(recipes or {})
        saved = []
        output = io.StringIO()
        patches = {
            "CONF_DIR": str(self.conf),
            "read_plan": mock.Mock(return_value=(pkg.Plan(rows), "checked")),
            "source_setup_pending": lambda: False,
            "container_state": lambda name: container_states.get(name, "closed"),
            "in_net": lambda cmd: cmd,
            "host_databases_mismatch": lambda: None,
            "local_recipes": lambda build=True: dict(local_recs),
            "plan": lambda *a, **k: pkg.Plan([]),
            "settle_source_update": lambda r: r,
            "save_plan": lambda r: saved.append(r),
        }
        with contextlib.ExitStack() as stack:
            for k, v in patches.items():
                stack.enter_context(mock.patch.object(pkg, k, v))
            if env:
                stack.enter_context(mock.patch.dict(os.environ, env))
            stack.enter_context(mock.patch.object(pkg.subprocess, "run", run_mock))
            stack.enter_context(mock.patch.object(pkg.lsys, "capture_command", run_mock))
            stack.enter_context(contextlib.redirect_stdout(output))
            stack.enter_context(contextlib.redirect_stderr(output))
            status = pkg.cmd_apply([])
        return status, output.getvalue(), saved

    def test_shared_container_aur_and_local_packages_build_once_before_overlays(self):
        self.write_conf("alpha", 'package="shared-aur"\nextras="only-a shared-local"\n')
        self.write_conf("beta", 'package="shared-aur"\nextras="shared-local"\n')
        rows = [
            ("alpha", "aur", "shared-aur", "1-1", "2-1"),
            ("alpha", "aur", "only-a", "1-1", "2-1"),
            ("alpha", "local", "shared-local", "1-1", "recipe changed"),
            ("beta", "aur", "shared-aur", "1-1", "2-1"),
            ("beta", "local", "shared-local", "1-1", "recipe changed"),
        ]
        calls = []

        def fake_run(cmd, **kwargs):
            cmd = list(cmd)
            calls.append(cmd)
            if kwargs.get("stdout") and hasattr(kwargs["stdout"], "write"):
                kwargs["stdout"].write(f"built {cmd[-1]}\n".encode("utf-8"))
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

        status, out, saved = self.run_apply(
            rows, fake_run, recipes={"shared-local": "/fixture/shared-local"},
            env={"LOCACHY_CONTAINER_WORKERS": "2"},
        )
        self.assertEqual(status, 0, out)
        self.assertEqual(len(saved), 2)
        # Check-keys once, AUR batch build once, local build once, all BEFORE any overlay build.
        build_cmds = [c for c in calls if c[0] == pkg.BUILD_TOOL]
        self.assertEqual(build_cmds, [
            [pkg.BUILD_TOOL, "--check-keys", "only-a", "shared-aur"],
            [pkg.BUILD_TOOL, "only-a", "shared-aur"],
            [pkg.BUILD_TOOL, "-r", "--local", "shared-local"],
        ])
        app_indices = [i for i, c in enumerate(calls) if c[:2] == ["/usr/local/bin/locachy-app", "build"]]
        build_indices = [i for i, c in enumerate(calls) if c[0] == pkg.BUILD_TOOL]
        self.assertEqual(len(app_indices), 2)
        self.assertTrue(all(bi < ai for bi in build_indices for ai in app_indices), calls)
        self.assertCountEqual([calls[i][2] for i in app_indices], ["alpha", "beta"])
        self.assertIn("===> alpha: done", out)
        self.assertIn("===> beta: done", out)
        self.assertIn("===> all done", out)

    def test_container_aur_batch_failure_isolates_only_affected_container(self):
        self.write_conf("alpha", 'package="good-aur"\n')
        self.write_conf("beta", 'package="bad-aur"\n')
        rows = [
            ("alpha", "aur", "good-aur", "1-1", "2-1"),
            ("beta", "aur", "bad-aur", "1-1", "2-1"),
        ]
        calls = []

        def fake_run(cmd, **kwargs):
            cmd = list(cmd)
            calls.append(cmd)
            if cmd[:2] == [pkg.BUILD_TOOL, "--check-keys"]:
                return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")
            if cmd[0] == pkg.BUILD_TOOL and "bad-aur" in cmd[1:]:
                return subprocess.CompletedProcess(cmd, 1, stdout="", stderr="")
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

        status, out, saved = self.run_apply(rows, fake_run, env={"LOCACHY_CONTAINER_WORKERS": "2"})
        self.assertEqual(status, 1, out)
        self.assertEqual(len(saved), 2)
        self.assertIn(["/usr/local/bin/locachy-app", "build", "alpha"], calls)
        self.assertNotIn(["/usr/local/bin/locachy-app", "build", "beta"], calls)
        self.assertIn("===> alpha: done", out)
        self.assertIn("===> beta: skipped (failed to build bad-aur; previous build kept)", out)
        self.assertIn("===> beta: not done", out)
        self.assertIn("===> not done: beta", out)

    def test_container_failure_after_host_and_locachy_settles_source_and_refreshes_plan(self):
        self.write_conf("alpha", 'package="good-aur"\n')
        self.write_conf("beta", 'package="bad-aur"\n')
        rows = [
            ("host", "repo", "openssl", "3.6.5-1", "4.1.0-1"),
            ("locachy", "rebuild", "its programs", "", ""),
            ("alpha", "aur", "good-aur", "1-1", "2-1"),
            ("beta", "aur", "bad-aur", "1-1", "2-1"),
        ]
        settled, saved, calls = [], [], []

        def fake_run(cmd, **kwargs):
            cmd = list(cmd)
            calls.append(cmd)
            if cmd[:2] == [pkg.BUILD_TOOL, "--check-keys"]:
                return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")
            if cmd[0] == pkg.BUILD_TOOL and "bad-aur" in cmd[1:]:
                return subprocess.CompletedProcess(cmd, 1, stdout="", stderr="")
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

        output = io.StringIO()
        patches = {
            "CONF_DIR": str(self.conf),
            "read_plan": mock.Mock(return_value=(pkg.Plan(rows), "checked")),
            "source_setup_pending": lambda: False,
            "container_state": lambda name: "closed",
            "in_net": lambda cmd: cmd,
            "publish_merged": lambda: calls.append("publish"),
            "host_databases_mismatch": lambda: None,
            "rebuild_locachy": lambda force=False: calls.append("make.sh") or True,
            "baseline_recipes": lambda: {},
            "tracked_recipes": lambda r: {},
            "local_packages": lambda db: {},
            "local_recipes": lambda build=True: {},
            "local_names": lambda r=None: set(),
            "_missing_targets": lambda host: ([], []),
            "plan": lambda *a, **k: pkg.Plan([]),
            "settle_source_update": lambda r: settled.append("settled") or r,
            "save_plan": lambda r: saved.append(r),
        }
        with contextlib.ExitStack() as stack:
            for k, v in patches.items():
                stack.enter_context(mock.patch.object(pkg, k, v))
            stack.enter_context(mock.patch.object(pkg.locachy_stack, "keyring_packages", lambda *a, **k: [], create=True))
            stack.enter_context(mock.patch.dict(os.environ, {"LOCACHY_CONTAINER_WORKERS": "2"}))
            stack.enter_context(mock.patch.object(pkg.subprocess, "run", fake_run))
            stack.enter_context(mock.patch.object(pkg.lsys, "capture_command", fake_run))
            stack.enter_context(contextlib.redirect_stdout(output))
            stack.enter_context(contextlib.redirect_stderr(output))
            status = pkg.cmd_apply([])
        out = output.getvalue()
        self.assertEqual(status, 1, out)
        self.assertEqual(settled, ["settled"] * 2)
        self.assertEqual(len(saved), 2)
        self.assertEqual({r[0] for r in saved[0]}, {"beta"})  # recorded before the check after it
        self.assertIn("===> host: done", out)
        self.assertIn("===> locachy: done", out)
        self.assertIn("===> alpha: done", out)
        self.assertIn("===> beta: skipped (failed to build bad-aur; previous build kept)", out)
        self.assertIn("===> beta: not done", out)
        self.assertIn("===> not done: beta", out)

    def test_isolated_containers_build_concurrently_while_open_and_failed_are_isolated(self):
        import threading

        for name in ("alpha", "beta", "gamma", "delta"):
            self.write_conf(name, f'package="{name}-pkg"\n')
        rows = [(name, "rebuild", "the host is updated", "", "") for name in ("alpha", "beta", "gamma", "delta")]
        barrier = threading.Barrier(2, timeout=5)
        lock = threading.Lock()
        active = 0
        max_active = 0
        built = []

        def fake_run(cmd, **kwargs):
            nonlocal active, max_active
            cmd = list(cmd)
            self.assertEqual(cmd[:2], ["/usr/local/bin/locachy-app", "build"])
            name = cmd[2]
            with lock:
                active += 1
                max_active = max(max_active, active)
            try:
                if name in ("alpha", "beta"):
                    barrier.wait()  # proves true concurrent execution
                log = f"log-start-{name}\nlog-end-{name}\n"
                buf = kwargs.get("stdout")
                if buf and hasattr(buf, "write"):
                    buf.write(log.encode("utf-8"))
                with lock:
                    built.append(name)
                return subprocess.CompletedProcess(cmd, 1 if name == "delta" else 0,
                                                   stdout=log if kwargs.get("merge") else None)
            finally:
                with lock:
                    active -= 1

        status, out, saved = self.run_apply(
            rows, fake_run, states={"gamma": "running"},
            env={"LOCACHY_CONTAINER_WORKERS": "3"},
        )
        self.assertEqual(status, 1, out)
        self.assertEqual(len(saved), 2)
        self.assertGreaterEqual(max_active, 2)
        self.assertCountEqual(built, ["alpha", "beta", "delta"])
        self.assertNotIn("gamma", built)
        self.assertIn("===> gamma is running: stop it first; left as it is", out)
        self.assertIn("===> alpha: done", out)
        self.assertIn("===> beta: done", out)
        self.assertIn("===> delta: not done", out)
        # Buffered output stays grouped per container without interleaving.
        self.assertIn("log-start-alpha\nlog-end-alpha\n===> alpha: done", out)
        self.assertIn("log-start-beta\nlog-end-beta\n===> beta: done", out)
        not_done_line = [line for line in out.splitlines() if line.startswith("===> not done:")][-1]
        self.assertIn("gamma", not_done_line)
        self.assertIn("delta", not_done_line)
        self.assertNotIn("alpha", not_done_line)
        self.assertNotIn("beta", not_done_line)

    def test_host_access_app_targets_stay_serialized(self):
        import threading

        self.write_conf("alpha", 'package="alpha-pkg"\n')
        self.write_conf("beta", 'package="beta-pkg"\n')
        self.write_conf("host1", 'host="1"\npackage="host1-pkg"\n')
        self.write_conf("host2", 'host="1"\npackage="host2-pkg"\n')
        rows = [
            ("alpha", "rebuild", "the host is updated", "", ""),
            ("beta", "rebuild", "the host is updated", "", ""),
            ("host1", "rebuild", pkg.PRESET_REBUILD, "host1-pkg", "host1-pkg extra"),
            ("host2", "rebuild", pkg.PRESET_REBUILD, "host2-pkg", "host2-pkg extra"),
        ]
        barrier = threading.Barrier(2, timeout=5)
        lock = threading.Lock()
        active = 0
        completed_hosts = set()
        host_observations = []
        iso_observations = []

        def fake_run(cmd, **kwargs):
            nonlocal active
            cmd = list(cmd)
            name = cmd[2]
            with lock:
                active += 1
                cur = active
                hosts_done = set(completed_hosts)
            try:
                if name in ("alpha", "beta"):
                    barrier.wait()
                    with lock:
                        iso_observations.append((name, hosts_done))
                else:
                    # host="1" targets stay serialized and finish before rebuild/isolated containers.
                    host_observations.append((name, cur))
                return subprocess.CompletedProcess(cmd, 0)
            finally:
                with lock:
                    if name in ("host1", "host2"):
                        completed_hosts.add(name)
                    active -= 1

        status, out, saved = self.run_apply(rows, fake_run, env={"LOCACHY_CONTAINER_WORKERS": "4"})
        self.assertEqual(status, 0, out)
        self.assertEqual(len(saved), 2)
        self.assertEqual(host_observations, [("host1", 1), ("host2", 1)])
        self.assertEqual(dict(iso_observations), {"alpha": {"host1", "host2"}, "beta": {"host1", "host2"}})

    def test_providers_needed_propagates_through_build_batch_and_prepare(self):
        """Exit 4 (PROVIDERS_NEEDED) from parallel local, serial local retry, or
        serial AUR workers must propagate cleanly out of build_batch and _invoke."""
        import shlex

        sync = self.root / "tx-sync"
        sync.mkdir()
        (sync / "extra.db").write_bytes(b"extra")
        cfg = self.root / "tx-pacman.conf"
        cfg.write_text("[options]\nArchitecture = x86_64\n[extra]\nServer = https://mirror.example/$repo\n")
        rec = self.root / "tx-recipe"
        rec.mkdir()
        (rec / "PKGBUILD").write_text("pkgname=alpha\n")

        def run_batch(snapshot_kwargs, stage_codes):
            ref = tx.snapshot(self.root / "tx-records", sync, cfg, "host-hash", **snapshot_kwargs)

            def stage(cmd, env):
                # cmd is [build_tool, '--prepare', dir, '--local'|'--aur', name] after the base stage
                if cmd[1] == "--prepare-base":
                    return 0
                mode = "parallel" if env.get("LOCACHY_BUILD_REPO_ONLY") == "1" else "serial"
                return stage_codes[(cmd[-1], mode)]

            return run_stages(self.root, ref, stage)[0]

        # 1. Parallel local worker returns 4 (PROVIDERS_NEEDED)
        rc = run_batch(
            {"recipes": {"alpha": {"baseline_dir": str(rec), "recipe_dir": str(rec)}}},
            {("alpha", "parallel"): tx.PROVIDERS_NEEDED},
        )
        self.assertEqual(rc, tx.PROVIDERS_NEEDED)

        # 2. Parallel local worker defers with SERIAL_DEPS, then serial retry returns 4
        rc = run_batch(
            {"recipes": {"alpha": {"baseline_dir": str(rec), "recipe_dir": str(rec)}}},
            {("alpha", "parallel"): tx.SERIAL_DEPS, ("alpha", "serial"): tx.PROVIDERS_NEEDED},
        )
        self.assertEqual(rc, tx.PROVIDERS_NEEDED)

        # 3. Serial AUR worker returns 4
        rc = run_batch(
            {"recipes": {}, "aur": {"demo-aur": {"installed_version": "1-1", "target_version": "2-1", "reason": "r", "provides": []}}},
            {("demo-aur", "serial"): tx.PROVIDERS_NEEDED},
        )
        self.assertEqual(rc, tx.PROVIDERS_NEEDED)

        # _invoke preserves returncode on TransactionError
        with self.assertRaises(tx.TransactionError) as caught:
            tx._invoke(lambda cmd, **kw: subprocess.CompletedProcess(cmd, tx.PROVIDERS_NEEDED, stderr="choose"),
                       ["locachy-build", "--prepare-batch"])
        self.assertEqual(caught.exception.returncode, tx.PROVIDERS_NEEDED)

        # format_trust_command: single line for 1 key, wrapped with " \" continuations for many keys
        k1, k2, k3 = "A" * 40, "B" * 40, "C" * 40
        single = tx.format_trust_command("locachy-install", [k1])
        self.assertEqual(single, f"Trust them: locachy-install --trust-key {k1}")
        self.assertNotIn("\n", single)
        wrapped = tx.format_trust_command("locachy-install", [k3, k1, k2, k1])
        lines = wrapped.splitlines()
        self.assertGreater(len(lines), 1)
        for line in lines[:-1]:
            self.assertTrue(line.endswith(" \\"), line)
            self.assertLessEqual(len(line), 88)
        self.assertLessEqual(len(lines[-1]), 88)
        self.assertFalse(lines[-1].endswith(" \\"))
        # Removing POSIX line continuations recovers the exact sorted deduplicated argv.
        joined = wrapped.replace(" \\\n", " ")
        self.assertEqual(shlex.split(joined.removeprefix("Trust them: ")),
                         ["locachy-install", "--trust-key", k1, k2, k3])


@unittest.skipUnless(HAVE_PACMAN and os.geteuid() == 0, "real transactions need Linux root (a user namespace suffices)")
class KeptModules(unittest.TestCase):
    """A kernel installed again whose module tree locachy-modules-preserve has kept: real packages and pacman in a
    root of their own, the hook's program run before and after each transaction as its pacman hooks run it."""
    OLD, NEW = "6.17.9-1-cachyos", "6.18.2-1-cachyos"

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="kept-modules-", dir=SCRATCH)
        self.addCleanup(self.temp.cleanup)
        self.work = Path(self.temp.name).resolve()
        self.root, bin_dir = self.work / "root", self.work / "bin"
        self.modules = self.root / "usr/lib/modules"
        (self.root / "var/lib/pacman").mkdir(parents=True)
        bin_dir.mkdir()
        config = self.work / "pacman.conf"
        config.write_text(f"[options]\nArchitecture = auto\nHookDir = {self.work}/hooks\nSigLevel = Never\nLocalFileSigLevel = Never\n")
        self.running, self.previous = self.work / "running", self.work / "previous.efi"
        for name, body in (("uname", f'cat "{self.running}"'),
                           ("pacman", f'exec {shutil.which("pacman")} --root "{self.root}" --dbpath "{self.root}/var/lib/pacman" '
                                      f'--config "{config}" --logfile /dev/null "$@"')):
            (bin_dir / name).write_text(f"#!/bin/sh\n{body}\n")
            (bin_dir / name).chmod(0o755)
        text = (LINK / "locachy-modules-preserve").read_text()
        for old, new in (("modules=/usr/lib/modules\n", f"modules={self.modules}\n"), ("/proc/1/root", "/"),
                         ("/efi/EFI/locachy/locachy-prev.efi", str(self.previous))):
            self.assertEqual(text.count(old), 1, old)
            text = text.replace(old, new)
        self.hook = self.work / "locachy-modules-preserve"
        self.hook.write_text(text)
        for patch in (mock.patch.dict(os.environ, PATH=f"{bin_dir}{os.pathsep}{os.environ['PATH']}", LC_ALL="C"),
                      mock.patch.object(pkg, "in_net", list), mock.patch.object(pkg.state, "MODULES", str(self.modules))):
            patch.start()
            self.addCleanup(patch.stop)

    def package(self, version, release):
        tree = self.work / version
        modules = tree / "usr/lib/modules" / release
        (modules / "kernel").mkdir(parents=True)
        for name in ("vmlinuz", "modules.order", "kernel/nic.ko"):
            (modules / name).write_text(f"{name} of {version}\n")
        (tree / ".PKGINFO").write_text(f"pkgname = linux-demo\npkgver = {version}\npkgdesc = fixture\narch = any\nsize = 1\n")
        archive = self.work / f"linux-demo-{version}-any.pkg.tar.zst"
        subprocess.run(["bsdtar", "-acf", archive, "-C", tree, ".PKGINFO", "usr"], check=True)
        return str(archive)

    def transaction(self, archive):
        """One transaction with the hook on both sides; without an archive, one that has nothing of a kernel."""
        done = True
        for step in ("pre", "pacman", "post"):
            if step != "pacman":
                subprocess.run(["sh", str(self.hook), step], check=True, stdout=subprocess.DEVNULL)
            elif archive:
                done = pkg.run_pacman(["pacman", "-U", "--noconfirm", archive], quiet=True)
        return done

    def marked(self):
        return sorted(path.parent.name for path in self.modules.glob("*/.locachy-preserved"))

    def test_a_kept_kernel_is_installed_again_and_stays_whole(self):
        old, new = self.package("6.17.9-1", self.OLD), self.package("6.18.2-1", self.NEW)
        self.running.write_text(self.OLD)
        self.assertTrue(self.transaction(old))
        self.assertTrue(self.transaction(new))
        self.assertEqual(self.marked(), [self.OLD])  # the running kernel's, its package replaced
        self.running.write_text(self.NEW)  # restarted; the previous image still has the old one
        self.previous.write_text(self.OLD)
        self.assertTrue(self.transaction(None))
        self.assertEqual(self.marked(), [self.OLD])
        refused = subprocess.run(["pacman", "-U", "--noconfirm", old], capture_output=True, text=True)
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("exists in filesystem", refused.stderr + refused.stdout)
        self.assertTrue(self.transaction(old))
        self.assertEqual(self.marked(), [self.NEW])  # the old one is its package's again
        self.previous.write_text(self.NEW)  # nothing else protects the old one's tree now
        self.assertTrue(self.transaction(None))
        self.assertEqual((self.modules / self.OLD / "kernel/nic.ko").read_text(), "kernel/nic.ko of 6.17.9-1\n")
        check = subprocess.run(["pacman", "-Qk", "linux-demo"], capture_output=True, text=True)
        self.assertEqual(check.returncode, 0, check.stdout + check.stderr)
        self.assertIn("0 missing files", check.stdout)
        # Back again to the one that runs: its tree is a package's, so the next update keeps it once more.
        self.assertTrue(self.transaction(new))
        self.assertEqual(self.marked(), [])
        self.assertTrue(self.transaction(old))
        self.assertEqual(self.marked(), [self.NEW])
        self.assertTrue((self.modules / self.NEW / "kernel/nic.ko").is_file())

    def test_a_tree_without_the_mark_is_never_written_over(self):
        stray = self.modules / self.OLD / "kernel/nic.ko"
        stray.parent.mkdir(parents=True)
        stray.write_text("somebody's\n")
        kept = self.modules / self.NEW
        kept.mkdir()
        (kept / ".locachy-preserved").touch()
        self.assertEqual(pkg.state.overwrite_kept_modules(), ["--overwrite", f"usr/lib/modules/{self.NEW}/*"])
        self.assertFalse(pkg.run_pacman(["pacman", "-U", "--noconfirm", self.package("6.17.9-1", self.OLD)], quiet=True))
        self.assertEqual(stray.read_text(), "somebody's\n")


@unittest.skipUnless(HAVE_PACMAN and os.geteuid() == 0, "real transactions need Linux root (a user namespace suffices)")
class WithdrawnBuild(unittest.TestCase):
    """LOCachy no longer carries a recipe whose build is installed (its raised epoch makes it the higher version): Check
    and Apply on both host paths, with real packages, repository and pacman in a root of their own."""
    OURS, THEIRS = "1:3.17.3-2", "3.17.4-1"

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="withdrawn-", dir=SCRATCH)
        self.addCleanup(self.temp.cleanup)
        self.work = work = Path(self.temp.name).resolve()
        self.db, self.records, self.src = work / "root/var/lib/pacman", work / "records", work / "src"
        self.repo, self.merged, self.calls = work / "repo", work / "merged", work / "calls"
        for directory in (self.db, self.records, self.repo, self.merged / "sync", work / "bin", work / "cache",
                          work / "containers", self.src / "pkgbuilds",
                          *(self.src / name for name in pkg.state.TEST_PATHS if "." not in name and name != "packages")):
            directory.mkdir(parents=True)
        for name in ("rc.conf", "packages"):
            (self.src / name).write_text("")
        config = work / "pacman.conf"
        config.write_text(f"[options]\nArchitecture = auto\nCacheDir = {work}/cache/\nHookDir = {work}/hooks\n"
                          f"SigLevel = Never\nLocalFileSigLevel = Never\n[extra]\nServer = file://{self.repo}\n")
        wrapper = work / "bin/pacman"
        wrapper.write_text(f'#!/bin/sh\nprintf "%s\\n" "$*" >>"{self.calls}"\n'
                           f'exec {shutil.which("pacman")} --root "{work}/root" --dbpath "{self.db}" --config "{config}" '
                           '--logfile /dev/null "$@"\n')
        wrapper.chmod(0o755)
        (work / "manifest").write_text("lib\ntool\n")
        for patch in (mock.patch.dict(os.environ, PATH=f"{work}/bin{os.pathsep}{os.environ['PATH']}", LC_ALL="C"),
                      mock.patch.object(pkg.state, "MODULES", str(work / "modules")),
                      mock.patch.object(pkg.state.locachy_stack, "record", lambda *args: None),
                      mock.patch.object(pkg.locachy_drivers, "sync", list),
                      mock.patch.multiple(
                          pkg, SRC=str(self.src), LOCAL_DB=str(self.db / "local"), LOCAL_RECORDS=str(self.records),
                          PACMAN_CONFIG=str(config), MERGED_DB=str(self.merged), CHECK_DB=str(work / "check"),
                          BUILT_PACKAGES=str(work / "built"),
                          MANIFEST=str(work / "manifest"), CONF_DIR=str(work / "containers"), RC_CONF=str(work / "rc.conf"),
                          BUILT_HOST_FILE=str(work / "built-host"), SOURCE_COMMIT_FILE=str(work / "source-commit"),
                          SOURCE_PENDING_FILE=str(work / "source-pending"), SOURCE_UNBUILT_FILE=str(work / "source-unbuilt"),
                          in_net=list, on_host_root=lambda: False, board_note=str, module_definitions=dict,
                          load_manifest=lambda path=None: ["lib", "tool"],
                          load_installed_db=lambda: pkg.locachy_stack.load_local_db_graph(str(self.db / "local")),
                          selected_kernel=lambda: "linux", machine_module_packages=lambda leaves: [],
                          needed_gpu_packages=lambda *args: [], aur_versions=lambda names: self.fail(f"AUR asked for {names}"),
                          checked_pacman_sync=lambda: pkg.locachy_stack.sync_versions(str(config), str(self.merged)))):
            patch.start()
            self.addCleanup(patch.stop)
        self.publish(self.package("lib", "2-1"), self.package("tool", self.THEIRS))
        self.install(self.package("lib", "1-1"), self.package("tool", self.OURS, "LOCachy's"))
        (self.merged / "local").symlink_to(self.db / "local")
        shutil.copytree(self.merged / "sync", self.db / "sync")
        self.artifact = self.records / "transactions/plan-old/prepared/tool" / f"tool-{self.OURS}-any.pkg.tar.zst"
        self.artifact.parent.mkdir(parents=True)
        self.artifact.touch()
        (self.records / "tool.json").write_text(json.dumps({"name": "tool", "version": self.OURS, "artifact": str(self.artifact)}))
        (self.records / "upstream/tool/candidates").mkdir(parents=True)

    def package(self, name, version, maker="the repository's"):
        tree = self.work / f"{name}-{version}"
        (tree / "usr/bin").mkdir(parents=True)
        (tree / "usr/bin" / name).write_text(f"{maker} {name}\n")
        (tree / ".PKGINFO").write_text(f"pkgname = {name}\npkgver = {version}\npkgdesc = fixture\narch = any\nsize = 1\n")
        archive = self.work / f"{name}-{version}-any.pkg.tar.zst"
        subprocess.run(["bsdtar", "-acf", archive, "-C", tree, ".PKGINFO", "usr"], check=True)
        return archive

    def publish(self, *archives):
        for stale in self.repo.iterdir():
            stale.unlink()
        paths = [shutil.copy(archive, self.repo) for archive in archives]
        subprocess.run(["repo-add", "-q", str(self.repo / "extra.db.tar.gz"), *paths], check=True, capture_output=True)
        shutil.copyfile(self.repo / "extra.db.tar.gz", self.merged / "sync/extra.db")

    def install(self, *archives):
        subprocess.run(["pacman", "-U", "--noconfirm", *map(str, archives)], check=True, capture_output=True)

    def installed(self):
        return dict(line.split() for line in subprocess.check_output(["pacman", "-Q"], text=True).splitlines())

    def apply(self, rows):
        """Apply's host target: its status, its messages and the transactions pacman was given."""
        self.calls.write_text("")
        with contextlib.redirect_stdout(io.StringIO()) as out, contextlib.redirect_stderr(out):
            status = pkg.apply_target("host", rows)
        return status, out.getvalue(), [c for c in self.calls.read_text().splitlines() if re.search(r"(^| )-(Su|S|U|R\w*)( |$)", c)]

    def tracked(self):
        """A tracked local package beside it: the host is updated by the prepared transaction."""
        recipe = self.src / "pkgbuilds/example"
        recipe.mkdir()
        (recipe / "PKGBUILD").write_text("pkgname=example\n")
        (recipe / "upstream.json").write_text('{"schema":1,"provider":"arch-gitlab","package":"example"}\n')
        candidate = {"candidate_id": "c" * 64, "package_version": "1:2-1", "source_version": "2-1", "upstream_tag": "2-1",
                     "gate": "example-smoke-v1"}
        patch = mock.patch.object(pkg, "checked_local_candidates", lambda *args: (
            {"example": {"baseline_dir": str(recipe), "recipe_dir": str(recipe), "candidate": candidate}}, {}))
        patch.start()
        self.addCleanup(patch.stop)
        self.install(self.package("example", "1:1-1"))
        (self.records / "example.json").write_text('{"name":"example","version":"1:1-1"}')
        return recipe, candidate

    def seal(self, reference, recipe, candidate):
        """What the builds and contracts leave for this snapshot: their root had the repository's tool."""
        directory = Path(reference["directory"])
        data = json.loads((directory / "plan.json").read_text())
        prepared = directory / "prepared/example"
        prepared.mkdir(parents=True)
        artifact = Path(shutil.copy(self.package("example", "1:2-1"), prepared))
        base = f"lib 2-1\ntool {self.THEIRS}\n"
        (prepared / "target-base-packages.txt").write_text(base)
        (prepared / "target-packages.txt").write_text(base + "example 1:2-1\n")
        digest, source = tx.file_hash(artifact), data["test_source"]["sha256"]
        tx.write_json(prepared / "result.json", {
            "name": "example", "version": "1:2-1", "artifact": str(artifact), "sha256": digest,
            "source_host_sha256": data["host_sha256"], "recipe_sha256": data["recipes"]["example"]["recipe_sha256"],
            "target_base_sha256": tx.file_hash(prepared / "target-base-packages.txt"),
            "target_packages_sha256": tx.file_hash(prepared / "target-packages.txt"),
            "record": {"name": "example", "recipe": tx.tree_hash(recipe), "upstream_candidate": candidate["candidate_id"]},
            "tests": {"id": candidate["gate"], "passed": True, "artifact_sha256": digest, "artifacts": {"example": digest},
                      "test_hash": source, "source_sha256": source}})
        return data

    def assert_replaced(self, status, said, transactions, **others):
        self.assertEqual(status, 0, said)
        self.assertEqual(self.installed(), {"lib": "2-1", "tool": self.THEIRS, **others})
        self.assertEqual((self.work / "root/usr/bin/tool").read_text(), "the repository's tool\n")
        self.assertEqual(len(transactions), 1, transactions)  # with the rest of the host's update
        self.assertIn("tool is the repository's package again", said)
        self.assertEqual([*self.records.glob("tool*"), *self.records.glob("*/tool")], [])
        self.assertFalse(self.artifact.exists())
        (self.work / "built-host").write_text(pkg.host_hash() + "\n")  # the programs' own build
        self.assertEqual(pkg.plan(), [])  # a second Check: nothing

    def test_a_sync_before_the_update_leaves_the_build_alone(self):
        with contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(pkg.cmd_sync(), 0)
            self.assertEqual(pkg.cmd_status(machine=True), 0)
        self.assertIn("Fully converged", out.getvalue())
        self.assertNotIn("local-rebuild", out.getvalue())
        self.assertEqual(self.installed(), {"lib": "1-1", "tool": self.OURS})
        self.assertTrue((self.records / "tool.json").is_file())

    def test_a_plain_host_update_installs_the_repositorys_package(self):
        rows = pkg.plan()
        self.assertEqual([r for r in rows if r[0] == "host"], [
            ("host", "repo", "lib", "1-1", "2-1"),
            ("host", "repo", "tool", self.OURS, f"{self.THEIRS} (the repository's again: LOCachy's build is withdrawn)")])
        self.assertLess(max(len(field) for row in rows for field in row[3:]), 80)  # as packages.c keeps them
        self.assertIsNone(rows.prepared)
        self.assert_replaced(*self.apply(rows))

    def test_a_prepared_host_update_installs_the_repositorys_package(self):
        recipe, candidate = self.tracked()
        rows = pkg.plan()
        self.assertIn(("host", "repo", "tool", self.OURS,
                       f"{self.THEIRS} (the repository's again: LOCachy's build is withdrawn)"), rows)
        data = self.seal(rows.prepared, recipe, candidate)
        self.assertEqual(data["missing"], ["tool"])  # so in every build and contract root as well
        self.assertEqual(set(data["recipes"]), {"example"})
        self.assert_replaced(*self.apply(rows), example="1:2-1")
        self.assertTrue((self.records / "example.json").is_file())

    def test_a_build_no_repository_has_stays_and_is_an_error(self):
        self.publish(self.package("lib", "3-1"))
        reason = "local recipe is missing, no selected repository has it; remove the package"
        rows = pkg.plan()
        self.assertIn(("host", "local", "tool", self.OURS, reason), rows)
        status, said, _ = self.apply(rows)
        self.assertEqual(status, 1)
        self.assertIn("local recipe for tool is missing; not replaced from the AUR", said)
        self.assertEqual(self.installed(), {"lib": "3-1", "tool": self.OURS})
        self.assertTrue((self.records / "tool.json").is_file() and self.artifact.is_file())
        self.tracked()
        with self.assertRaisesRegex(RuntimeError, f"tool: {reason}; update cannot be prepared"):
            pkg.plan()


class UnmanagedClosureAndPruning(unittest.TestCase):
    """Shared transitive closure, unmanaged-in-root / local-deps helpers, and
    verify_install_versions handling of upgraded unmanaged packages pruned in
    disposable roots."""

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="unmanaged-prune-", dir=SCRATCH)
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.stack = load("stack_closure_test", LINK / "locachy_stack.py")

    def write_local_pkg(self, root_dir, name, version="1-1", *, depends=(), provides=(), reason=None):
        entry = Path(root_dir) / "var/lib/pacman/local" / f"{name}-{version}"
        entry.mkdir(parents=True, exist_ok=True)
        body = f"%NAME%\n{name}\n\n%VERSION%\n{version}\n\n"
        if reason is not None:
            body += f"%REASON%\n{reason}\n\n"
        if depends:
            body += "%DEPENDS%\n" + "\n".join(depends) + "\n\n"
        if provides:
            body += "%PROVIDES%\n" + "\n".join(provides) + "\n\n"
        (entry / "desc").write_text(body, encoding="utf-8")

    def test_transitive_closure_and_local_db_graph(self):
        target = self.root / "sys"
        self.write_local_pkg(target, "base", "1-1", depends=("core-lib>=1",))
        self.write_local_pkg(target, "core-lib-alt", "1-1", provides=("core-lib=1",), reason="1")
        self.write_local_pkg(target, "dkms", "3-1", reason="0")
        self.write_local_pkg(target, "linux-custom-headers", "6.1-1", reason="1")
        self.write_local_pkg(target, "orphan-compat", "5.4-1", reason="1")
        packages, provides_map, explicit = self.stack.load_local_db_graph(str(target / "var/lib/pacman/local"))
        self.assertEqual(explicit, {"base", "dkms"})
        keep = self.stack.transitive_closure(
            ["base", "dkms"], packages, provides_map, extra_deps={"dkms": ("linux-custom-headers",)}
        )
        self.assertEqual(keep, {"base", "core-lib-alt", "dkms", "linux-custom-headers"})
        self.assertEqual(sorted(set(packages) - keep), ["orphan-compat"])

    def test_unmanaged_in_root_and_local_deps_cli(self):
        target = self.root / "disposable"
        self.write_local_pkg(target, "base", "1-1", depends=("libfoo",))
        self.write_local_pkg(target, "libfoo", "2-1", reason="1")
        self.write_local_pkg(target, "local-pkg", "1-1", depends=("local-rt>=1",))
        self.write_local_pkg(target, "local-rt-impl", "1-1", provides=("local-rt=1",), reason="1")
        self.write_local_pkg(target, "old-compat", "1-1", reason="1")
        self.write_local_pkg(target, "declared-new", "1-1", reason="0")

        # local-deps prints direct resolved dependencies of local-pkg before pacman -Rdd.
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            self.assertEqual(tx._local_deps(str(target), ["local-pkg"]), 0)
        self.assertEqual(buf.getvalue().splitlines(), ["local-rt-impl"])

        # Snapshot with keep_roots stores sorted unique roots and rejects bad names.
        sync = self.root / "sync"
        sync.mkdir()
        (sync / "extra.db").write_bytes(b"db")
        conf = self.root / "pacman.conf"
        conf.write_text("[options]\nArchitecture = x86_64\n[extra]\nServer = https://mirror.example/$repo\n")
        recipe = self.root / "recipe"
        recipe.mkdir()
        (recipe / "PKGBUILD").write_text("pkgname=local-pkg\n")
        with self.assertRaisesRegex(tx.TransactionError, "invalid keep root"):
            tx.snapshot(self.root / "rec", sync, conf, "h", {"local-pkg": {"baseline_dir": str(recipe)}},
                        keep_roots=["-bad"])
        ref = tx.snapshot(self.root / "rec", sync, conf, "h", {"local-pkg": {"baseline_dir": str(recipe)}},
                          missing=["declared-new"], keep_roots=["base", "local-pkg", "base"])
        plan_path = Path(ref["directory"]) / "plan.json"
        self.assertEqual(tx.build_inputs(plan_path)["keep_roots"], ["base", "local-pkg"])

        # Simulate local-pkg temporarily removed during prepare_base with --keep-extra preserving its deps.
        shutil.rmtree(target / "var/lib/pacman/local/local-pkg-1-1")
        extra_file = self.root / "keep-extra"
        extra_file.write_text("local-rt-impl\n", encoding="utf-8")
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            self.assertEqual(tx._unmanaged_in_root(str(target), str(plan_path), str(extra_file)), 0)
        self.assertEqual(buf.getvalue().splitlines(), ["old-compat"])

        # Without --keep-extra and without local-pkg, local-rt-impl is also unmanaged.
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            self.assertEqual(tx._unmanaged_in_root(str(target), str(plan_path)), 0)
        self.assertEqual(buf.getvalue().splitlines(), ["local-rt-impl", "old-compat"])

        # A package the batch builds stays with what it needs although nothing declares it (a driver of
        # the machine's earlier graphics card): the host gets it, and its own check looks for it here.
        self.write_local_pkg(target, "local-pkg", "1-2", depends=("local-rt>=1",))
        undeclared = tx.snapshot(self.root / "rec", sync, conf, "h", {"local-pkg": {"baseline_dir": str(recipe)}},
                                 missing=["declared-new"], keep_roots=["base"])
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            self.assertEqual(tx._unmanaged_in_root(str(target), str(Path(undeclared["directory"]) / "plan.json")), 0)
        self.assertEqual(buf.getvalue().splitlines(), ["old-compat"])

        # Without keep_roots in plan.json, unmanaged-in-root prints nothing (backward compatible).
        legacy_plan = self.root / "legacy-plan.json"
        legacy_plan.write_text(json.dumps({"version": 1, "recipes": {}}), encoding="utf-8")
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            self.assertEqual(tx._unmanaged_in_root(str(target), str(legacy_plan)), 0)
        self.assertEqual(buf.getvalue(), "")

    def test_verify_install_versions_allows_exact_pruned_unmanaged_and_rejects_mismatch(self):
        plan_dir = self.root / "plan"
        prepared = plan_dir / "prepared/example"
        prepared.mkdir(parents=True)
        (prepared / "target-packages.txt").write_text("runtime 2-1\nexample 2-1\n", encoding="utf-8")
        pruned_path = prepared / "pruned-unmanaged.txt"
        pruned_path.write_text("old-compat 5.4-2\nexample 2-1\n", encoding="utf-8")
        pruned_hash = tx.file_hash(pruned_path)
        results = {"example": {"version": "2-1", "pruned_unmanaged_sha256": pruned_hash}}

        # Exact matching version in authenticated pruned-unmanaged.txt (and not in results) is accepted.
        tx.verify_install_versions(tx.package_versions("runtime 2-1\nold-compat 5.4-2\nexample 2-1\n"), plan_dir, results)

        # Unauthenticated pruned-unmanaged.txt (absent pruned_unmanaged_sha256 in result.json) is ignored/rejected.
        unauthenticated = {"example": {"version": "2-1"}}
        with self.assertRaisesRegex(tx.TransactionError, "old-compat=5.4-2 was not tested"):
            tx.verify_install_versions(tx.package_versions("runtime 2-1\nold-compat 5.4-2\nexample 2-1\n"), plan_dir, unauthenticated)

        # Wrong version of the pruned unmanaged package is rejected.
        with self.assertRaisesRegex(tx.TransactionError, "old-compat=5.4-3 was not tested"):
            tx.verify_install_versions(tx.package_versions("runtime 2-1\nold-compat 5.4-3\nexample 2-1\n"), plan_dir, results)

        # A package in results cannot be excused via pruned-unmanaged.txt.
        (prepared / "target-packages.txt").write_text("runtime 2-1\n", encoding="utf-8")
        with self.assertRaisesRegex(tx.TransactionError, "example=2-1 was not tested"):
            tx.verify_install_versions(tx.package_versions("runtime 2-1\nexample 2-1\n"), plan_dir, results)

    def test_prepared_result_rejects_unauthenticated_pruned_unmanaged_manifest(self):
        sync = self.root / "sync-pruned"
        sync.mkdir()
        (sync / "extra.db").write_bytes(b"db")
        conf = self.root / "pacman-pruned.conf"
        conf.write_text("[options]\nArchitecture = x86_64\n[extra]\nServer = https://mirror.example/$repo\n")
        recipe = self.root / "recipe-pruned"
        recipe.mkdir()
        (recipe / "PKGBUILD").write_text("pkgname=example\n")
        host = "host-before"
        ref = tx.snapshot(self.root / "rec-pruned", sync, conf, host,
                          {"example": {"baseline_dir": str(recipe), "recipe_dir": str(recipe)}})
        directory, data = tx.load_snapshot(ref, host)
        prepared = directory / "prepared/example"
        prepared.mkdir(parents=True)
        artifact = prepared / "example-2-1-x86_64.pkg.tar.zst"
        artifact.write_bytes(b"archive")
        (prepared / "target-base-packages.txt").write_text("runtime 2-1\n")
        (prepared / "target-packages.txt").write_text("runtime 2-1\nexample 2-1\n")
        result = {
            "name": "example",
            "version": "2-1",
            "artifact": str(artifact),
            "sha256": tx.file_hash(artifact),
            "source_host_sha256": host,
            "recipe_sha256": data["recipes"]["example"]["recipe_sha256"],
            "target_base_sha256": tx.file_hash(prepared / "target-base-packages.txt"),
            "target_packages_sha256": tx.file_hash(prepared / "target-packages.txt"),
            "tests": {"passed": True, "artifacts": {"example": tx.file_hash(artifact)}},
            "record": {"recipe": "h"},
        }
        tx.write_json(prepared / "result.json", result)
        self.assertEqual(tx.prepared_result(directory, "example", data)["version"], "2-1")

        # Smuggled regular file when pruned_unmanaged_sha256 is absent must be rejected.
        pruned_path = prepared / "pruned-unmanaged.txt"
        pruned_path.write_text("old-compat 5.4-2\n", encoding="utf-8")
        with self.assertRaisesRegex(tx.TransactionError, "unexpected pruned-unmanaged manifest"):
            tx.prepared_result(directory, "example", data)

        # Smuggled dangling symlink when pruned_unmanaged_sha256 is absent must also be rejected.
        pruned_path.unlink()
        pruned_path.symlink_to(self.root / "does-not-exist")
        with self.assertRaisesRegex(tx.TransactionError, "unexpected pruned-unmanaged manifest"):
            tx.prepared_result(directory, "example", data)


if __name__ == "__main__":
    unittest.main()
