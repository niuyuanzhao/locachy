#!/usr/bin/env python3
"""Fixed boot/TPM routes, with kernel identity and real socket input transfer."""
import array
import errno
import importlib.util
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import types
import unittest
from unittest import mock

SOURCE = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("locachy_jobs", SOURCE / "link/locachy_jobs.py")
jobs = importlib.util.module_from_spec(spec)
spec.loader.exec_module(jobs)


class Routing(unittest.TestCase):
    def test_isolated_loader_distinguishes_generations_and_drops_failed_imports(self):
        script = """
import sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
from locachy_sys import load_helper
first = Path(sys.argv[2], 'old'); first.mkdir()
second = first.with_name('new'); second.mkdir()
name = 'locachy_fixture'
source = 'from __future__ import annotations\\nfrom dataclasses import dataclass\\n@dataclass\\nclass C:\\n    value: str = "{}"\\n'
(first / (name + '.py')).write_text(source.format('old'))
(second / (name + '.py')).write_text('raise RuntimeError("broken import")\\n')
old = load_helper(name, extra_dirs=(first,))
try:
    load_helper(name, extra_dirs=(second,))
except RuntimeError as e:
    assert str(e) == 'broken import'
else:
    raise AssertionError('a cached old module masked the new generation')
(second / (name + '.py')).write_text(source.format('new'))
new = load_helper(name, extra_dirs=(second,))
assert old.C().value == 'old' and new.C().value == 'new'
assert load_helper(name, extra_dirs=(first,)) is old
assert load_helper(name, extra_dirs=(second,)) is new
"""
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run([sys.executable, "-I", "-B", "-c", script, str(SOURCE / "link"), tmp], check=True)

    def test_pid1_init_and_deleted_init_require_queue(self):
        for path in ("/init", "/init (deleted)", jobs.INIT, jobs.INIT + " (deleted)"):
            with self.subTest(path=path), \
                 mock.patch.object(jobs.os, "stat", return_value=types.SimpleNamespace(st_dev=1, st_ino=2)), \
                 mock.patch.object(jobs.Path, "read_text", return_value="0::/p1\n"), \
                 mock.patch.object(jobs.os, "readlink", return_value=path):
                self.assertEqual(jobs.execution_mode(), "queue")

    @mock.patch.object(jobs.os, "stat", return_value=types.SimpleNamespace(st_dev=1, st_ino=2))
    def test_only_real_job_cgroup_membership_is_inline(self, _stat):
        def read(p):
            return "0::/locachy-jobs/job-7\n" if str(p) == "/proc/self/cgroup" else str(os.getpid()) + "\n"
        with mock.patch.object(jobs.Path, "read_text", read):
            self.assertEqual(jobs.execution_mode(), "job")
        with mock.patch.object(jobs.Path, "read_text", return_value="0::/locachy-jobs/job-7\n"):
            self.assertRaisesRegex(RuntimeError, "membership", jobs.execution_mode)
        with mock.patch.dict(os.environ, {"LOCACHY_JOB": "7", "LOCACHY_OFFLINE": "1"}), \
             mock.patch.object(jobs.Path, "read_text", return_value="0::/p1\n"), \
             mock.patch.object(jobs.os, "readlink", return_value="/init"):
            self.assertEqual(jobs.execution_mode(), "queue")

    @mock.patch.object(jobs.os, "stat", return_value=types.SimpleNamespace(st_dev=1, st_ino=2))
    def test_a_job_under_ip_netns_exec_is_verified_through_process_1s_hierarchy(self, _stat):
        # ip netns exec mounts a fresh sysfs over /sys: no cgroup2 hierarchy
        # in that private mount namespace. The hooks pacman runs there (the
        # guard, the rebuild hook) must still see the job, from the system's.
        member = str(os.getpid()) + "\n"
        read = []

        def read_text(p):
            read.append(str(p))
            if str(p) == "/proc/self/cgroup":
                return "0::/locachy-jobs/job-7\n"
            if str(p).startswith(jobs.CGROUP):
                raise FileNotFoundError(2, "No such file or directory", str(p))
            if str(p) == "/proc/1/root" + jobs.CGROUP + "/job-7/cgroup.procs":
                return member
            raise AssertionError(f"unexpected read {p}")

        namespaces = {"/proc/self/ns/mnt": "mnt:[2]", "/proc/1/ns/mnt": "mnt:[1]"}
        with mock.patch.object(jobs.Path, "read_text", read_text), \
                mock.patch.object(jobs.os, "readlink", lambda p: namespaces[p]):
            self.assertEqual(jobs.execution_mode(), "job")
        self.assertEqual(read[-1], "/proc/1/root" + jobs.CGROUP + "/job-7/cgroup.procs")
        # Not a member of the system's job cgroup: refused, not trusted.
        member = "1\n"
        with mock.patch.object(jobs.Path, "read_text", read_text), \
                mock.patch.object(jobs.os, "readlink", lambda p: namespaces[p]):
            self.assertRaisesRegex(RuntimeError, "membership", jobs.execution_mode)
        # In process 1's own mount namespace a missing hierarchy is an error, not a detour.
        same = {"/proc/self/ns/mnt": "mnt:[1]", "/proc/1/ns/mnt": "mnt:[1]"}
        with mock.patch.object(jobs.Path, "read_text", read_text), \
                mock.patch.object(jobs.os, "readlink", lambda p: same[p]):
            self.assertRaises(FileNotFoundError, jobs.execution_mode)

    def test_job_dispatch_never_reroutes_a_refused_submission(self):
        body, prepare = mock.Mock(return_value=3), mock.Mock(return_value={"args": ("prepared",), "wait": False})
        with mock.patch.object(jobs, "execution_mode", return_value="job"), mock.patch.object(jobs, "submit") as submit:
            self.assertEqual(jobs.run_job("fixture", (), body, prepare=prepare), 3)
            body.assert_called_once_with("job")
            submit.assert_not_called()
            prepare.assert_not_called()
        body.reset_mock()
        with mock.patch.object(jobs, "execution_mode", return_value="queue"), \
                mock.patch.object(jobs, "submit", side_effect=RuntimeError("refused")) as submit:
            with self.assertRaisesRegex(RuntimeError, "refused"):
                jobs.run_job("fixture", (), body, prepare=prepare)
            submit.assert_called_once_with("fixture", ("prepared",), wait=False)
            body.assert_not_called()

    def test_chroot_is_explicit_offline(self):
        with mock.patch.object(jobs.os, "stat", side_effect=[types.SimpleNamespace(st_dev=1, st_ino=2),
                                                            types.SimpleNamespace(st_dev=1, st_ino=3)]):
            self.assertEqual(jobs.execution_mode(), "offline")

    def test_boot_inside_job_is_inline_and_external_hook_never_waits(self):
        with mock.patch.object(jobs, "execution_mode", return_value="job"), mock.patch.object(jobs, "submit") as submit:
            self.assertEqual(jobs.boot_route(["--luks"]), 100)
            self.assertEqual(jobs.boot_route(["--winmaint-shrink"]), 100)
            submit.assert_not_called()
        with mock.patch.object(jobs, "execution_mode", return_value="queue"), \
             mock.patch.object(jobs, "pacman_ancestor", return_value=True), mock.patch.object(jobs, "ask") as ask, \
             mock.patch.object(jobs, "submit") as submit:
            self.assertEqual(jobs.boot_route([]), 0)
            ask.assert_called_once_with(["submit", "boot"])
            submit.assert_not_called()
        with mock.patch.object(jobs, "execution_mode", return_value="queue"), \
             mock.patch.object(jobs, "pacman_ancestor", return_value=False), \
             mock.patch.object(jobs, "submit", return_value=0) as submit:
            self.assertEqual(jobs.boot_route(["--winmaint-shrink"]), 0)
            submit.assert_called_once_with("boot", ["--winmaint-shrink"], startup_wait=10)
        self.assertRaises(RuntimeError, jobs.boot_route, ["--unknown"])

    def test_boot_without_the_previous_image_is_only_the_security_job_s(self):
        for mode, allowed in (("job", True), ("offline", True), ("queue", False)):
            with mock.patch.object(jobs, "execution_mode", return_value=mode), mock.patch.object(jobs, "ask") as ask, \
                 mock.patch.object(jobs, "submit") as submit:
                if allowed:
                    self.assertEqual(jobs.boot_route(["--no-prev"]), 100)
                else:
                    self.assertRaisesRegex(RuntimeError, "security-policy", jobs.boot_route, ["--no-prev"])
                self.assertRaises(RuntimeError, jobs.boot_route, ["--luks", "--no-prev"])
                ask.assert_not_called()
                submit.assert_not_called()

    def test_missing_service_does_not_build_inline(self):
        with mock.patch.object(jobs, "execution_mode", return_value="queue"), \
             mock.patch.object(jobs, "pacman_ancestor", return_value=False), \
             mock.patch.object(jobs.time, "monotonic", side_effect=[0.0, 20.0]), \
             mock.patch.object(jobs, "ask", side_effect=FileNotFoundError):
            self.assertRaises(FileNotFoundError, jobs.boot_route, [])

    def test_a_followed_job_outlives_a_restart_of_its_service(self):
        def follow(answers, named=("/usr/local/lib/locachy/locachy-jobs",) * 99):
            with mock.patch.object(jobs, "ask", side_effect=answers) as ask, mock.patch.object(jobs.time, "sleep"), \
                    mock.patch.object(jobs, "read_rc_layered", side_effect=named):
                return jobs.submit("boot"), [call.args[0][0] for call in ask.call_args_list]
        gone = [ConnectionRefusedError(), ConnectionResetError(), FileNotFoundError()] * 20
        # However long the service is away, the job's own result comes, and it was submitted once.
        self.assertEqual(follow([["1", "0"], *gone, ["1\tboot\tdone\t0\t0\t\t\t"]]), (0, ["submit"] + ["status"] * 61))
        self.assertEqual(follow([["1", "0"], *gone, ["1\tboot\tfailed\t1\t0\t\t\tno space"]]), (1, ["submit"] + ["status"] * 61))
        # rc.conf no longer names it: process 1 will not start it again.
        self.assertEqual(follow([["1", "0"], *gone], ("x", "x", "")), (1, ["submit"] + ["status"] * 3))
        # It answers that it cannot say: no waiting for another answer.
        self.assertEqual(follow([["1", "0"], RuntimeError("job service: no such job")]), (1, ["submit", "status"]))

    def test_pipe_input_has_eof_no_secret_in_message_and_no_fd_leak(self):
        try:
            listener = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        except OSError as e:
            if e.errno in (errno.EPROTONOSUPPORT, errno.EPROTOTYPE, errno.ENOPROTOOPT, errno.EAFNOSUPPORT):
                self.skipTest("platform lacks AF_UNIX SOCK_SEQPACKET")
            raise
        self.addCleanup(listener.close)
        with tempfile.TemporaryDirectory() as root:
            control = root + "/control"
            errors = []
            listener.bind(control)
            listener.listen()
            listener.settimeout(3)
            def serve():
                try:
                    with listener.accept()[0] as s:
                        msg, ancillary, _, _ = s.recvmsg(4096, socket.CMSG_SPACE(4))
                        self.assertEqual(msg, b"submit\0tpm-enroll")
                        fds = array.array("i")
                        fds.frombytes(ancillary[0][2])
                        with os.fdopen(fds[0], "rb") as stream:
                            self.assertEqual(stream.read(), b"secret with spaces")
                        s.send(b"ok\0" + b"7\0" + b"0")
                except BaseException as e:
                    errors.append(e)
            before = len(os.listdir("/proc/self/fd"))
            thread = threading.Thread(target=serve, daemon=True)
            thread.start()
            with mock.patch.object(jobs, "CONTROL", control):
                self.assertEqual(jobs.submit("tpm-enroll", secret="secret with spaces", wait=False), 0)
            thread.join(3)
            self.assertFalse(thread.is_alive())
            self.assertFalse(errors, errors)
            self.assertEqual(len(os.listdir("/proc/self/fd")), before)


if __name__ == "__main__":
    unittest.main()
