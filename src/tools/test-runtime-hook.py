#!/usr/bin/env python3
"""Hermetic unit tests for link/locachy-runtime-hook and link/92-locachy-runtime.hook,
and the boot-path boundary beside them: no package-driven engine (tmpfiles,
binfmt, modules-load, unrestricted sysctl) runs at boot or after a transaction.

  python3 -I -B tools/test-runtime-hook.py
"""
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import unittest

SOURCE = Path(__file__).resolve().parents[1]
HOOK_SCRIPT = SOURCE / "link/locachy-runtime-hook"
HOOK_FILE = SOURCE / "link/92-locachy-runtime.hook"
INIT_C = SOURCE / "init/init.c"
UDEV_CLIENT = SOURCE / "link/udev-client"


def _make_stub(path: Path, name: str, log_file: Path, rc: int = 0, stderr_msg: str = "") -> Path:
    err_line = f'printf "%s\\n" "{stderr_msg}" >&2\n' if stderr_msg else ""
    path.write_text(
        "#!/bin/sh\n"
        f'printf "%s" "{name}" >> "{log_file}"\n'
        'for arg in "$@"; do\n'
        f'    printf " %s" "$arg" >> "{log_file}"\n'
        "done\n"
        f'printf "\\n" >> "{log_file}"\n'
        f"{err_line}"
        f"exit {rc}\n",
        encoding="utf-8",
    )
    path.chmod(0o755)
    return path


class RuntimeHookTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="runtime-hook-")
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.bin = self.root / "bin"
        self.bin.mkdir()
        self.log = self.root / "calls.log"
        self.sockets = []
        self.addCleanup(self._close_sockets)

        self.udev_sock = self.root / "udev.sock"
        self.dbus_sock = self.root / "dbus.sock"
        self.no_trigger = self.root / "do-not-udevadm-trigger-on-update"

        self._bind_unix(self.udev_sock)
        self._bind_unix(self.dbus_sock)

        # Default stubs: not a chroot, not booted under systemd, all backend tools succeed.
        _make_stub(self.bin / "systemd-detect-virt", "systemd-detect-virt", self.log, rc=1)
        _make_stub(self.bin / "systemd-notify", "systemd-notify", self.log, rc=1)
        _make_stub(self.bin / "udevadm", "udevadm", self.log, rc=0)
        _make_stub(self.bin / "dbus-send", "dbus-send", self.log, rc=0)
        # Package-driven engines on PATH: the hook must never call them.
        for engine in ("systemd-sysctl", "systemd-binfmt", "systemd-modules-load", "systemd-tmpfiles"):
            _make_stub(self.bin / engine, engine, self.log, rc=0)

    def _bind_unix(self, path: Path):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.bind(str(path))
        self.sockets.append(s)

    def _close_sockets(self):
        for s in self.sockets:
            s.close()

    def _env(self, **overrides):
        env = {
            "PATH": f"{self.bin}:/usr/bin:/bin",
            "LOCACHY_RUNTIME_HOOK_TEST": "1",
            "LOCACHY_TEST_UDEV_SOCKET": str(self.udev_sock),
            "LOCACHY_TEST_UDEV_NO_TRIGGER": str(self.no_trigger),
            "LOCACHY_TEST_DBUS_SOCKET": str(self.dbus_sock),
        }
        env.update(overrides)
        return env

    def _run_hook(self, targets, **env_overrides):
        if self.log.exists():
            self.log.unlink()
        stdin_text = "".join(f"{t}\n" for t in targets)
        res = subprocess.run(
            ["/bin/sh", str(HOOK_SCRIPT)],
            input=stdin_text,
            text=True,
            capture_output=True,
            env=self._env(**env_overrides),
            timeout=10,
        )
        calls = self.log.read_text(encoding="utf-8").splitlines() if self.log.exists() else []
        backend_calls = [
            c for c in calls if not c.startswith(("systemd-detect-virt ", "systemd-notify "))
        ]
        return res, backend_calls

    def test_dispatch_each_class_and_deduplicate(self):
        cases = [
            (
                ["usr/lib/udev/rules.d/10-a.rules", "etc/udev/rules.d/20-b.rules"],
                [
                    "udevadm control --reload",
                    "udevadm trigger -c change",
                    "udevadm settle --timeout=15",
                ],
            ),
            (
                [
                    "usr/share/dbus-1/system.d/a.conf",
                    "etc/dbus-1/system.d/b.conf",
                    "usr/share/dbus-1/system-services/org.example.Foo.service",
                ],
                [
                    "dbus-send --system --print-reply --reply-timeout=2000 "
                    "--dest=org.freedesktop.DBus /org/freedesktop/DBus "
                    "org.freedesktop.DBus.ReloadConfig",
                ],
            ),
        ]
        for targets, expected in cases:
            with self.subTest(targets=targets):
                res, calls = self._run_hook(targets)
                self.assertEqual(res.returncode, 0, res.stderr)
                self.assertEqual(res.stderr, "")
                self.assertEqual(calls, expected)

    def test_unrelated_targets_do_nothing(self):
        res, calls = self._run_hook(["usr/bin/foo", "etc/pacman.conf", "usr/lib/tmpfiles.d/foo.conf"])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(calls, [])

    def test_package_engine_files_are_never_applied(self):
        # A package shipping sysctl, binfmt, modules-load or tmpfiles files
        # changes nothing on the running system.
        res, calls = self._run_hook([
            "usr/lib/sysctl.d/50-coredump.conf",
            "etc/sysctl.d/99-b.conf",
            "usr/lib/binfmt.d/qemu.conf",
            "etc/binfmt.d/custom.conf",
            "usr/lib/modules-load.d/a.conf",
            "etc/modules-load.d/b.conf",
            "usr/lib/tmpfiles.d/systemd-nologin.conf",
        ])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(res.stderr, "")
        self.assertEqual(calls, [])

    def test_skip_when_chroot(self):
        _make_stub(self.bin / "systemd-detect-virt", "systemd-detect-virt", self.log, rc=0)
        res, calls = self._run_hook([
            "usr/lib/udev/rules.d/10-a.rules",
            "usr/share/dbus-1/system.d/a.conf",
            "usr/lib/sysctl.d/10-a.conf",
            "usr/lib/binfmt.d/a.conf",
            "usr/lib/modules-load.d/a.conf",
        ])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(calls, [])

    def test_skip_when_booted_under_systemd(self):
        _make_stub(self.bin / "systemd-notify", "systemd-notify", self.log, rc=0)
        res, calls = self._run_hook([
            "usr/lib/udev/rules.d/10-a.rules",
            "usr/share/dbus-1/system.d/a.conf",
            "usr/lib/sysctl.d/10-a.conf",
            "usr/lib/binfmt.d/a.conf",
            "usr/lib/modules-load.d/a.conf",
        ])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(calls, [])

    def test_skip_udev_and_dbus_when_sockets_absent(self):
        res, calls = self._run_hook(
            [
                "usr/lib/udev/rules.d/10-a.rules",
                "usr/share/dbus-1/system.d/a.conf",
            ],
            LOCACHY_TEST_UDEV_SOCKET=str(self.root / "missing-udev.sock"),
            LOCACHY_TEST_DBUS_SOCKET=str(self.root / "missing-dbus.sock"),
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(res.stderr, "")
        self.assertEqual(calls, [])

    def test_skip_udev_trigger_when_sentinel_exists(self):
        self.no_trigger.write_text("", encoding="utf-8")
        res, calls = self._run_hook(["usr/lib/udev/rules.d/10-a.rules"])
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(calls, ["udevadm control --reload"])

    def test_warns_to_stderr_on_backend_failure_without_aborting(self):
        _make_stub(self.bin / "udevadm", "udevadm", self.log, rc=3, stderr_msg="udev refused")
        _make_stub(self.bin / "dbus-send", "dbus-send", self.log, rc=1, stderr_msg="dbus refused")
        res, calls = self._run_hook([
            "usr/lib/udev/rules.d/10-a.rules",
            "usr/share/dbus-1/system.d/a.conf",
        ])
        self.assertEqual(res.returncode, 0)
        self.assertIn("warning: udevadm control --reload failed (status 3)", res.stderr)
        self.assertIn("warning: dbus-send ReloadConfig failed (status 1)", res.stderr)
        self.assertEqual(calls[-1].split()[0], "dbus-send")

    def test_hook_file_syntax_and_exec_path(self):
        text = HOOK_FILE.read_text(encoding="utf-8")
        sections = {}
        current = None
        for raw in text.splitlines():
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            if line.startswith("[") and line.endswith("]"):
                current = line[1:-1]
                sections.setdefault(current, [])
                continue
            self.assertIsNotNone(current, f"key outside section: {line}")
            sections[current].append(line)

        self.assertIn("Trigger", sections)
        self.assertIn("Action", sections)

        trigger = sections["Trigger"]
        self.assertIn("Type = Path", trigger)
        for op in ("Operation = Install", "Operation = Upgrade", "Operation = Remove"):
            self.assertIn(op, trigger)

        targets = [line.split("=", 1)[1].strip() for line in trigger if line.startswith("Target")]
        expected_targets = {
            "usr/lib/udev/rules.d/*",
            "etc/udev/rules.d/*",
            "usr/share/dbus-1/system.d/*.conf",
            "etc/dbus-1/system.d/*.conf",
            "usr/share/dbus-1/system-services/*.service",
        }
        self.assertEqual(set(targets), expected_targets)

        action = sections["Action"]
        self.assertIn("When = PostTransaction", action)
        self.assertIn("Exec = /usr/local/lib/locachy/locachy-runtime-hook", action)
        self.assertIn("NeedsTargets", action)


class BootPathBoundaryTests(unittest.TestCase):
    """Process 1 and its boot services run no engine that applies whatever
    packages ship; a systemd tool is only ever given LOCachy's own file."""

    ENGINES = ("systemd-binfmt", "systemd-modules-load", "systemd-tmpfiles", "systemd-sysctl")

    def _argv_lines(self, text, engine):
        return [line.strip() for line in text.splitlines()
                if engine in line and not line.lstrip().startswith(("#", "/*", "*", "//"))]

    def test_init_applies_only_locachy_sysctl_file(self):
        text = INIT_C.read_text(encoding="utf-8")
        for engine in ("systemd-binfmt", "systemd-modules-load", "systemd-tmpfiles"):
            self.assertEqual(self._argv_lines(text, engine), [], engine)
        argv = [line for line in self._argv_lines(text, "systemd-sysctl") if line.startswith("char *const")]
        self.assertEqual(len(argv), 1, argv)
        self.assertIn('"/usr/local/lib/sysctl.d/50-locachy.conf"', argv[0])

    def test_udev_client_gives_tmpfiles_only_the_kmod_list(self):
        text = UDEV_CLIENT.read_text(encoding="utf-8")
        for engine in ("systemd-binfmt", "systemd-modules-load", "systemd-sysctl"):
            self.assertEqual(self._argv_lines(text, engine), [], engine)
        calls = [line for line in self._argv_lines(text, "systemd-tmpfiles")
                 if not line.startswith(("if ", "command "))]
        self.assertEqual(len(calls), 1, calls)
        self.assertIn("/run/udev/static-nodes.conf", calls[0])
        self.assertNotIn("--prefix", calls[0])
        self.assertIn("kmod static-nodes --format=tmpfiles --output=/run/udev/static-nodes.conf", text)

    def test_hook_script_calls_no_engine(self):
        text = HOOK_SCRIPT.read_text(encoding="utf-8")
        for engine in self.ENGINES:
            self.assertEqual(self._argv_lines(text, engine), [], engine)


if __name__ == "__main__":
    unittest.main()
