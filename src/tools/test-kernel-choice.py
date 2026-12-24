#!/usr/bin/env python3
"""Kernel/header choices use the host manifest; no package manager is run."""
import contextlib
import importlib.machinery
import importlib.util
import io
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

SOURCE = Path(__file__).resolve().parents[1]


def tool(name):
    loader = importlib.machinery.SourceFileLoader(name.replace("-", "_") + "_kernel_test", str(SOURCE / "link" / name))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader(loader.name, loader))
    loader.exec_module(module)
    return module


pkg = tool("locachy-pkg")
import locachy_board  # noqa: E402  (beside locachy-pkg)
BOARD = pkg.lsys.BOARD_KERNEL
KERNEL_PACKAGES, UNKNOWN_PACKAGES = pkg.kernel_packages, pkg.unknown_packages
KERNEL = pkg.lsys.arch_info()["default_kernel"]  # this machine's architecture's (locachy_sys.py)
HEADERS = KERNEL + "-headers"
APK_TOOLS = ["pacman", "-S", "--needed", "--noconfirm", "--asdeps", "apk-tools"]
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None


class KernelChoice(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="kernel-choice-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.manifest = self.root / "packages"
        self.manifest.write_text(f"# user leaves\nbase\n{KERNEL}\n")
        self.rc = self.root / "rc.conf"
        self.rc.write_text('boot_verbose="1"\n')
        self.machines = self.root / "machines"
        self.machines.mkdir()
        self.layer, self.keys, self.apk = self.root / "board", self.root / "board-keys", "/usr/bin/apk"
        self.calls = []
        # What the repositories have: the board's kernel is in none, and nothing has headers for it.
        self.repositories = {"linux", "linux-headers", "linux-lts", "linux-lts-headers", KERNEL, HEADERS}
        for module, name, value in (
                (pkg, "MANIFEST", str(self.manifest)), (pkg, "RC_CONF", str(self.rc)),
                (pkg, "MACHINES_DIR", str(self.machines)), (pkg, "LOCAL_DB", str(self.root / "local")),
                (pkg, "source_state", lambda: "ready"),
                (pkg, "BUILDER_DIR", str(self.root / "builder")), (pkg, "local_names", lambda recipes=None: set()),
                (pkg, "transaction_closure", lambda names, *, resolve=False: set(names) <= self.repositories),
                (pkg, "cmd_sync", lambda **how: self.calls.append("sync") or 0),
                (pkg, "kernel_packages", lambda: {"linux": ("core", True), "linux-lts": ("core", True),
                                                  KERNEL: ("extra", True), BOARD: ("board", False)}),
                (pkg, "unknown_packages", lambda names: [n for n in names if n not in self.repositories]),
                (pkg, "run", lambda cmd: self.calls.append(cmd) or 0),
                (pkg.lsys, "board_aliases", lambda root="/": []),
                (pkg.lsys, "BOARD_LAYER", str(self.layer)), (locachy_board, "KEYS_DIR", self.keys),
                (pkg.shutil, "which", lambda name: self.apk), (pkg, "run_pacman", self.pacman),
                (locachy_board, "refresh", mock.Mock(side_effect=AssertionError("the board's kernel was not asked for")))):
            patch = mock.patch.object(module, name, value)
            patch.start()
            self.addCleanup(patch.stop)
        # load_manifest's default argument is bound at definition time.
        load = pkg.load_manifest
        patch = mock.patch.object(pkg, "load_manifest", lambda: load(str(self.manifest)))
        patch.start()
        self.addCleanup(patch.stop)

    def pacman(self, command, **how):
        self.calls.append(command)
        self.apk = None if "-Rns" in command else "/usr/bin/apk"
        return True

    def run_choice(self, *args):
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            return pkg.cmd_kernel(list(args))

    def leaves(self):
        return set(pkg.load_manifest())

    def files(self):
        return self.manifest.read_bytes(), self.rc.read_bytes()

    def board_kernel(self, answer=""):
        """An accepted key, and locachy_board.refresh() as it ends: a layer made (its note), or the error raised.
        unknown_packages is the real one, and nothing may ask the AUR."""
        self.keys.mkdir()
        shutil.copy(locachy_board.offered_key().path, self.keys)
        def refresh():
            self.calls.append("refresh")
            if isinstance(answer, Exception):
                raise answer
            self.layer.mkdir(exist_ok=True)
            (self.layer / "board.db").write_bytes(b"layer")
            return answer
        rpc = mock.Mock(side_effect=lambda names, **how: self.assertEqual(list(names), []) or [])
        for module, name, value in ((locachy_board, "refresh", refresh), (pkg, "unknown_packages", UNKNOWN_PACKAGES),
                                    (pkg.helper_module("locachy_aur"), "rpc_info", rpc)):
            patch = mock.patch.object(module, name, value)
            patch.start()
            self.addCleanup(patch.stop)

    def said(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            status = pkg.cmd_kernel(list(args))
        return status, out.getvalue(), err.getvalue()

    def test_headers_are_not_mandatory_default(self):
        self.assertNotIn(HEADERS, self.leaves())
        shipped = (SOURCE / "packages").read_text().splitlines()
        self.assertNotIn(HEADERS, shipped)

    def test_on_and_off_are_declared_and_reconciled(self):
        self.assertEqual(self.run_choice("headers", "on"), 0)
        self.assertIn(HEADERS, self.leaves())
        self.assertEqual(self.calls, ["sync"])
        self.assertEqual(self.run_choice("headers", "on"), 0)
        self.assertEqual(self.manifest.read_text().count(HEADERS), 1)
        self.assertEqual(self.run_choice("headers", "off"), 0)
        self.assertNotIn(HEADERS, self.leaves())
        self.assertIn(KERNEL, self.leaves())
        self.assertIn("# user leaves", self.manifest.read_text())

    def test_switch_preserves_headers_off(self):
        self.assertEqual(self.run_choice("select", "linux-lts"), 0)
        self.assertIn("linux-lts", self.leaves())
        self.assertNotIn("linux-lts-headers", self.leaves())
        self.assertIn(KERNEL, self.leaves())
        self.assertEqual(pkg.selected_kernel(), "linux-lts")
        self.assertIn('boot_verbose="1"', self.rc.read_text())
        self.assertEqual(self.calls, ["sync", ["/usr/local/bin/locachy-boot"]])

    def test_switch_preserves_headers_on(self):
        self.assertEqual(self.run_choice("headers", "on"), 0)
        self.assertEqual(self.run_choice("select", "linux-lts"), 0)
        self.assertIn("linux-lts-headers", self.leaves())
        self.assertIn(HEADERS, self.leaves())
        self.assertEqual(self.run_choice("headers", "off"), 0)
        self.assertNotIn("linux-lts-headers", self.leaves())
        self.assertIn(HEADERS, self.leaves())

    def test_returning_to_an_older_kernel_preserves_off(self):
        self.assertEqual(self.run_choice("headers", "on"), 0)
        self.assertEqual(self.run_choice("select", "linux-lts"), 0)
        self.assertEqual(self.run_choice("headers", "off"), 0)
        self.assertEqual(self.run_choice("select", KERNEL), 0)
        self.assertNotIn(HEADERS, self.leaves())

    def test_missing_repository_headers_do_not_become_aur_builds(self):
        before = self.manifest.read_text()
        self.repositories.discard(HEADERS)
        status, _, err = self.said("headers", "on")
        self.assertEqual(status, 1)
        self.assertIn("drivers built on this machine are not available", err)
        self.assertEqual(self.manifest.read_text(), before)
        self.assertEqual(self.calls, [])

    def test_a_failed_choice_leaves_the_files_as_they_were(self):
        """Kept declared, a kernel that cannot be installed would fail every later sync."""
        self.manifest.write_text(self.manifest.read_text() + "linux-lts-headers\n")  # the choice takes this line out
        before = self.files()
        for failure in ({"cmd_sync": mock.Mock(return_value=1)}, {"run": mock.Mock(return_value=1)},
                        {"run": mock.Mock(side_effect=OSError("not executable"))}):
            with self.subTest(failure=failure), mock.patch.multiple(pkg, **failure):
                self.assertEqual(self.run_choice("select", "linux-lts"), 1)
                self.assertEqual(self.files(), before)
                self.assertEqual(pkg.selected_kernel(), KERNEL)
        self.assertNotIn(["/usr/local/bin/locachy-boot"], self.calls)

    def test_a_stop_for_a_key_or_a_provider_keeps_its_status(self):
        for status in (pkg.KEYS_REFUSED, pkg.PROVIDERS_NEEDED):
            with mock.patch.object(pkg, "cmd_sync", return_value=status):
                self.assertEqual(self.run_choice("select", "linux-lts"), status)

    def test_the_boards_kernel_from_a_machine_without_its_layer(self):
        """Found, made a package, installed and selected; no headers are asked for, though the machine's profile
        names a driver package, and that is said once."""
        (self.machines / "acme.conf").write_text('driver_packages="acme-uart"\n')
        self.rc.write_text('machine="acme"\n')
        self.board_kernel()
        self.apk = None  # what its repository is read with comes first
        status, out, err = self.said("select", BOARD)
        self.assertEqual(status, 0, err)
        self.assertEqual(self.calls, [APK_TOOLS, "refresh", "sync", ["/usr/local/bin/locachy-boot"]])
        self.assertEqual(self.leaves(), {"base", KERNEL, BOARD})
        self.assertEqual(self.rc.read_text(), f'machine="acme"\nboot_kernel="{BOARD}"\n')
        self.assertEqual((out + err).count("drivers built on this machine are not available"), 1)
        self.assertEqual(pkg.machine_module_packages(["base"]), [BOARD, "apk-tools", "dkms"])
        # Another kernel selected: its updates are still looked for while it is declared, and not after that.
        self.rc.write_text("")
        self.assertEqual(pkg.machine_module_packages(["base", BOARD]), ["apk-tools"])
        self.assertEqual(pkg.machine_module_packages(["base"]), [])

    def test_the_boards_kernel_stops_for_its_key_and_changes_nothing(self):
        """No key accepted: before anything is installed. Another one accepted: what was installed goes again."""
        key = locachy_board.offered_key()
        before, self.apk = self.files(), None
        status, out, _ = self.said("select", BOARD)
        self.assertEqual((status, self.files(), self.calls, self.apk), (pkg.KEYS_REFUSED, before, [], None))
        self.board_kernel(key)
        status, out, _ = self.said("select", BOARD)
        self.assertEqual((status, self.files(), self.apk), (pkg.KEYS_REFUSED, before, None))
        self.assertEqual(self.calls, [APK_TOOLS, "refresh", ["pacman", "-Rns", "--noconfirm", "apk-tools"]])
        fingerprint = key.fingerprint.upper()
        self.assertRegex(fingerprint, "^[0-9A-F]{64}$")
        for text in (f"Source key to trust: {BOARD} {fingerprint}\n", f"  owner:        {key.owner}\n",
                     "its owner can replace the kernel", f"Trust them: locachy-build --trust-key {fingerprint}\n"):
            self.assertIn(text, out)
        self.assertEqual((self.root / "builder/untrusted-keys").read_text(), f"{BOARD} {fingerprint}\n")

    def test_the_boards_kernel_that_is_not_there_changes_nothing(self):
        self.board_kernel(locachy_board.BoardError("no kernel for this board"))
        before = self.files()
        status, _, err = self.said("select", BOARD)
        self.assertEqual((status, self.files(), self.calls, self.apk), (1, before, ["refresh"], "/usr/bin/apk"))
        self.assertIn("no kernel for this board", err)

    def test_headers_stay_on_past_a_kernel_that_has_none(self):
        self.board_kernel()
        self.assertEqual(self.run_choice("headers", "on"), 0)
        self.assertEqual(self.run_choice("select", BOARD), 0)
        self.assertEqual(self.run_choice("select", KERNEL), 0)
        self.assertIn(HEADERS, self.leaves())

    def test_the_list_names_each_kernels_source(self):
        status, out, err = self.said("list")
        self.assertEqual((status, out), (0, f"linux\tcore\t1\nlinux-lts\tcore\t1\n{KERNEL}\textra\t1\n{BOARD}\tboard\t0\n"))
        self.assertEqual(err.count("drivers built on this machine are not available"), 1)

    def test_custom_arguments_and_injection_are_rejected(self):
        before = self.manifest.read_text()
        for args in (("headers", "maybe"), ("select", "linux;rm"), ("select", "linux-headers"), ("select", "--help")):
            self.assertEqual(self.run_choice(*args), 1)
        self.assertEqual(self.manifest.read_text(), before)
        self.assertEqual(self.calls, [])

    def test_repository_pairs_exclude_module_addons(self):
        listing = "".join(f"{repo} {name} 7.4-1\n" for repo, name in (
            ("fast", "linux-lts"), ("fast", "linux-lts-headers"), ("core", "linux"), ("core", "linux-headers"),
            ("core", "linux-lts"), ("core", "linux-api-headers"), ("own", "linux-cachyos-bore"),
            ("own", "linux-cachyos-bore-headers"), ("own", "linux-cachyos-bore-nvidia-open")))
        with mock.patch.object(pkg.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, listing, "")):
            self.assertEqual(KERNEL_PACKAGES(), {"linux": ("core", True), "linux-cachyos-bore": ("own", True),
                                                 "linux-lts": ("fast", True)})

    def test_the_boards_kernel_is_listed_for_a_devicetree_or_once_its_layer_is_there(self):
        nothing = subprocess.CompletedProcess([], 0, "", "")
        with mock.patch.object(pkg.subprocess, "run", return_value=nothing):
            for aliases, layer, listed in ((["dmi:bvnAcme:pnLaptop:"], False, False), (["of:acme,tablet"], False, True),
                                           ([], True, True)):
                if layer:
                    self.layer.mkdir()
                    (self.layer / "board.db").write_bytes(b"layer")
                with self.subTest(aliases=aliases, layer=layer), \
                        mock.patch.object(pkg.lsys, "board_aliases", lambda root="/": aliases):
                    self.assertEqual(KERNEL_PACKAGES(), {BOARD: ("board", False)} if listed else {})

    def test_a_source_update_does_not_declare_the_replaced_kernel_again(self):
        """Installed with the board's kernel in place of the default one, whose name nothing has recorded yet."""
        declare = tool("declare-packages")
        self.manifest.write_text("".join(f"{name}\n" for name in pkg.lsys.filter_base_packages(
            pkg.line_names((SOURCE / "packages").read_text()), "aarch64", BOARD)))
        self.rc.write_text(f'boot_kernel="{BOARD}"\n')
        before = self.files()
        with mock.patch.object(os, "uname", lambda: os.uname_result(("Linux", "fixture", "1", "1", "aarch64"))):
            groups = dict(declare.declare(SOURCE, self.manifest, self.root / "declared.json"))
        self.assertNotIn("base", groups)
        self.assertEqual(self.files()[1], before[1])
        self.assertNotIn(pkg.lsys.arch_info("aarch64")["default_kernel"], self.leaves())

    def test_a_kernel_that_excludes_the_selected_one_is_not_offered(self):
        """Either side's conflict counts, by name or by what the other provides; "None" is no name."""
        self.rc.write_text('boot_kernel="linux-one"\n')
        kernels = {"linux-one": ("linux=7.4", "linux"), "linux-two": ("linux=7.3", "linux"),
                   "linux-three": ("None", "linux-one"), "linux-four": ("None", "None"), "linux-five": ("None", "linux-six")}
        listing = "".join(f"core {name} 1-1\ncore {name}-headers 1-1\n" for name in kernels)
        info = "\n".join(f"Repository      : core\nName            : {name}\nProvides        : {provides}\n"
                         f"Conflicts With  : {conflicts}\n" for name, (provides, conflicts) in kernels.items())
        answer = lambda argv, **how: subprocess.CompletedProcess(argv, 0, listing if "-Sl" in argv else info, "")
        with mock.patch.object(pkg.subprocess, "run", side_effect=answer):
            self.assertEqual(list(KERNEL_PACKAGES()), ["linux-five", "linux-four", "linux-one"])


if __name__ == "__main__":
    unittest.main()
