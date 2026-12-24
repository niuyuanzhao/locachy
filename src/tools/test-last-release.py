#!/usr/bin/env python3
"""What the last release's installed tools still call. A source update (link/install-pkg-tools) installs the
helper modules, locachy-build, locachy-pkg and locachy-repos at once; every other tool stays the last release's
until a rebuild has succeeded, which can take days. Each case is a call such a tool makes in that time and the
tools of this source do not; it goes, with its line in the module ("the last release's tools, until the
rebuild"), one release later.
  python3 -B tools/test-last-release.py
"""
import contextlib
from importlib.machinery import SourceFileLoader
import importlib.util
import inspect
import io
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.dont_write_bytecode = True
LINK = Path(__file__).resolve().parents[1] / "link"
sys.path.insert(0, str(LINK))
import locachy_vm  # noqa: E402


class LastRelease(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="locachy-last-release-")
        self.addCleanup(scratch.cleanup)
        self.tmp = Path(scratch.name).resolve()

    def config(self, *args):
        run = subprocess.run([sys.executable, "-IB", str(LINK / "locachy_config.py"), *args], capture_output=True, text=True)
        self.assertEqual((run.returncode, run.stderr), (0, ""))
        return run.stdout

    def test_locachy_app_sets_keys_of_an_app(self):
        path = self.tmp / "app.conf"
        path.write_text('# mine\nextras="old"\n')
        self.config("--path", str(path), "set", "--", "extras", "", "arguments", "--a=b c")
        self.assertEqual(path.read_text(), '# mine\nextras=""\narguments="--a=b c"\n')

    def test_locachy_setup_reads_a_key(self):
        path = self.tmp / "rc.conf"
        path.write_text('service_link="on"\n')
        for key, value in (("service_link", "on"), ("debug_peer", "")):
            self.assertEqual(self.config("get", "--path", str(path), "--unlayered", "--default", "", key), value + "\n")

    def test_locachy_boot_writes_the_boot_target_without_a_version(self):
        target, tool = self.tmp / "boot-target", self.tmp / "locachy-tpm"
        tool.write_text("#!/bin/sh\necho '{\"enrolled\": {}}'\n")
        tool.chmod(0o755)
        script = '. "$1"; LOCACHY_BOOT_TARGET=$2 LOCACHY_TPM_TOOL=$3; locachy_boot_target 7.3.7-1 /efi/x.efi "root=a rw"'
        run = subprocess.run(["bash", "-c", script, "bash", str(LINK / "locachy_rc.sh"), str(target), str(tool)],
                             capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertEqual(target.read_text(), "release=7.3.7-1\nversion=\nuki=/efi/x.efi\ncmdline=root=a rw\nkexec=1\nkexec_reason=\n")

    def test_locachy_compute_starts_a_vm(self):
        inspect.signature(locachy_vm.run_vm_session).bind(["qemu"], helper_grace=2.0, signals_after_helpers=True)

    def test_settings_reads_the_kernels_by_name_until_the_rebuild(self):
        loader = SourceFileLoader("locachy_pkg_last_release", str(LINK / "locachy-pkg"))
        pkg = importlib.util.module_from_spec(importlib.util.spec_from_loader(loader.name, loader))
        loader.exec_module(pkg)
        kernels = {"linux": ("core", True), "linux-board": ("board", False), "linux-lts": ("core", True)}
        for state, listed in (("rebuild", "linux\nlinux-lts\n"), ("ready", "linux\tcore\t1\nlinux-board\tboard\t0\nlinux-lts\tcore\t1\n")):
            out = io.StringIO()
            with mock.patch.multiple(pkg, kernel_packages=lambda: kernels, selected_kernel=lambda: "linux",
                                     source_state=lambda: state), \
                    contextlib.redirect_stdout(out), contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(pkg.cmd_kernel(["list"]), 0)
            self.assertEqual(out.getvalue(), listed)


if __name__ == "__main__":
    unittest.main()
