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
import locachy_stack  # noqa: E402
import locachy_transaction  # noqa: E402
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
        self.config("--path", str(path), "set", "extras", "foo", "command", "/usr/bin/demo")
        self.assertEqual(path.read_text(), '# mine\nextras="foo"\narguments="--a=b c"\ncommand="/usr/bin/demo"\n')

    def test_locachy_app_mounts_dev_with_exported_function_alone(self):
        # Earlier locachy-app (c0ecd76) exported only `declare -f locachy_mount_dev`,
        # while 1081af4^ exported bind helpers alongside it; neither expects /proc or /sys.
        for idx, decl in enumerate(("locachy_mount_dev", "locachy_bind_file locachy_bind_devices locachy_mount_dev")):
            root = self.tmp / f"root-{idx}"
            (root / "dev").mkdir(parents=True)
            log = self.tmp / f"mount-{idx}.log"
            script = r'''
set -euo pipefail
. "$1"
fn=$(declare -f $4)
bash -euc '
    root=$1; log=$2; dev_fn=$3
    mount() { printf "%s\n" "$*" >>"$log"; }
    eval "$dev_fn"
    locachy_mount_dev --full --allow-dev "$root"
' bash "$2" "$3" "$fn"
'''
            run = subprocess.run(["bash", "-c", script, "bash", str(LINK / "locachy_rc.sh"), str(root), str(log), decl],
                                 capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            lines = log.read_text().splitlines()
            self.assertIn(f"-t tmpfs dev {root}/dev -o mode=0755,nosuid", lines)
            self.assertIn(f"-t devpts devpts {root}/dev/pts -o mode=0620,gid=5,ptmxmode=0666", lines)
            self.assertIn(f"-t tmpfs shm {root}/dev/shm -o mode=1777,nosuid,nodev", lines)
            self.assertFalse(any("/proc" in line or "/sys" in line for line in lines), lines)
            self.assertTrue((root / "dev/ptmx").is_symlink() and (root / "dev/fd").is_symlink())

    def test_layer_claim_accepts_single_arg_and_idle_setup(self):
        helper = self.tmp / "fake-net.py"
        helper.write_text("import sys\nprint('tok-1')\n")
        state = self.tmp / "net-state"
        script = r'''
set -euo pipefail
. "$1"
NS=locachy-net LOCACHY_NETWORK_HELPER=$2 LOCACHY_NETWORK_STATE=$3
layer_claim tor
idle_setup
[ "$TOKEN" = tok-1 ] && [ "$idle_open" = 1 ]
exec 8<&- 9>&-
'''
        run = subprocess.run(["bash", "-c", script, "bash", str(LINK / "locachy_rc.sh"), str(helper), str(state)],
                             capture_output=True, text=True)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    def test_stack_and_transaction_compatibility_helpers(self):
        inspect.signature(locachy_stack.fetch_merged).bind("pacman.conf", "/tmp/db", epoch_date=True)
        sync, rec = self.tmp / "sync", self.tmp / "published.json"
        sync.mkdir()
        (sync / "core.db").write_bytes(b"db-v1")
        locachy_transaction.record_published(sync, rec)
        self.assertIsNone(locachy_stack.check(sync, ["core"], path=rec))
        (sync / "core.db").write_bytes(b"db-v2")
        self.assertIn("core.db", locachy_stack.check(sync, ["core"], path=rec))
        js = self.tmp / "rec.json"
        locachy_transaction.write_json(js, {"k": 1})
        self.assertEqual(locachy_transaction.read_json(js), {"k": 1})
        locachy_transaction.sync_directory(self.tmp)
        built, extra = self.tmp / "built", self.tmp / "extra"
        built.mkdir()
        extra.mkdir()
        run = subprocess.run([sys.executable, "-IB", str(LINK / "locachy_transaction.py"),
                              "missing-pkg-deps", str(built), str(extra)], capture_output=True, text=True)
        self.assertEqual((run.returncode, run.stdout, run.stderr), (0, "", ""))
        run_help = subprocess.run([sys.executable, "-IB", str(LINK / "locachy_transaction.py"),
                                   "check-aur-elfs", "--help"], capture_output=True, text=True)
        self.assertEqual(run_help.returncode, 0, run_help.stderr)

    def test_install_pkg_tools_keeps_installed_modules_during_source_unbuilt(self):
        tools = (LINK / "install-pkg-tools").read_text()
        self.assertIn('--all', tools)
        self.assertIn('[ ! -e "$lib/source-unbuilt" ]', tools)
        for name in ("locachy-pkg", "locachy-repos", "locachy-ime-deploy"):
            text = (LINK / name).read_text()
            self.assertIn("/usr/local/src/locachy/link", text, name)
            self.assertIn("source-unbuilt", text, name)
        build_text = (LINK / "locachy-build").read_text()
        self.assertIn("/usr/local/src/locachy/link", build_text)
        self.assertIn("source-unbuilt", build_text)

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
