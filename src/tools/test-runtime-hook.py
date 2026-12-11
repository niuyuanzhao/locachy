#!/usr/bin/env python3
"""Hermetic unit tests for link/locachy-runtime-hook and link/92-locachy-runtime.hook.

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
        self.systemd_lib = self.root / "systemd"
        self.systemd_lib.mkdir()
        self.log = self.root / "calls.log"
        self.sockets = []
        self.addCleanup(self._close_sockets)

        self.udev_sock = self.root / "udev.sock"
        self.dbus_sock = self.root / "dbus.sock"
        self.binfmt_dir = self.root / "binfmt_misc"
        self.binfmt_dir.mkdir()
        self.no_trigger = self.root / "do-not-udevadm-trigger-on-update"

        self._bind_unix(self.udev_sock)
        self._bind_unix(self.dbus_sock)

        # Default stubs: not a chroot, not booted under systemd, all backend tools succeed.
        _make_stub(self.bin / "systemd-detect-virt", "systemd-detect-virt", self.log, rc=1)
        _make_stub(self.bin / "systemd-notify", "systemd-notify", self.log, rc=1)
        _make_stub(self.bin / "udevadm", "udevadm", self.log, rc=0)
        _make_stub(self.bin / "dbus-send", "dbus-send", self.log, rc=0)
        self.sysctl_bin = _make_stub(self.systemd_lib / "systemd-sysctl", "systemd-sysctl", self.log, rc=0)
        self.binfmt_bin = _make_stub(self.systemd_lib / "systemd-binfmt", "systemd-binfmt", self.log, rc=0)
        self.modload_bin = _make_stub(
            self.systemd_lib / "systemd-modules-load", "systemd-modules-load", self.log, rc=0
        )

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
            "LOCACHY_TEST_BINFMT_DIR": str(self.binfmt_dir),
            "LOCACHY_TEST_SYSTEMD_SYSCTL": str(self.sysctl_bin),
            "LOCACHY_TEST_SYSTEMD_BINFMT": str(self.binfmt_bin),
            "LOCACHY_TEST_SYSTEMD_MODLOAD": str(self.modload_bin),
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
            (
                ["usr/lib/sysctl.d/10-a.conf", "etc/sysctl.d/99-b.conf"],
                ["systemd-sysctl"],
            ),
            (
                ["usr/lib/binfmt.d/qemu.conf", "etc/binfmt.d/custom.conf"],
                ["systemd-binfmt"],
            ),
            (
                ["usr/lib/modules-load.d/a.conf", "etc/modules-load.d/b.conf"],
                ["systemd-modules-load"],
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
                "usr/lib/binfmt.d/a.conf",
            ],
            LOCACHY_TEST_UDEV_SOCKET=str(self.root / "missing-udev.sock"),
            LOCACHY_TEST_DBUS_SOCKET=str(self.root / "missing-dbus.sock"),
            LOCACHY_TEST_BINFMT_DIR=str(self.root / "missing-binfmt"),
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
        _make_stub(self.systemd_lib / "systemd-sysctl", "systemd-sysctl", self.log, rc=3, stderr_msg="bad sysctl")
        _make_stub(self.bin / "dbus-send", "dbus-send", self.log, rc=1, stderr_msg="dbus refused")
        res, calls = self._run_hook([
            "usr/share/dbus-1/system.d/a.conf",
            "usr/lib/sysctl.d/10-a.conf",
            "usr/lib/modules-load.d/a.conf",
        ])
        self.assertEqual(res.returncode, 0)
        self.assertIn("warning: dbus-send ReloadConfig failed (status 1)", res.stderr)
        self.assertIn("warning: systemd-sysctl failed (status 3)", res.stderr)
        self.assertIn("systemd-modules-load", calls)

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
            "usr/lib/sysctl.d/*.conf",
            "etc/sysctl.d/*.conf",
            "usr/lib/binfmt.d/*.conf",
            "etc/binfmt.d/*.conf",
            "usr/lib/modules-load.d/*.conf",
            "etc/modules-load.d/*.conf",
        }
        self.assertEqual(set(targets), expected_targets)

        action = sections["Action"]
        self.assertIn("When = PostTransaction", action)
        self.assertIn("Exec = /usr/local/lib/locachy/locachy-runtime-hook", action)
        self.assertIn("NeedsTargets", action)


if __name__ == "__main__":
    unittest.main()
