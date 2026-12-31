#!/usr/bin/env python3
"""Focused C/Python/CLI configuration transaction tests.

Usage: test-config-transactions.py [SOURCE [SCRATCH_PARENT]]
"""
from __future__ import annotations

import concurrent.futures
import errno
import fcntl
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest import mock

sys.dont_write_bytecode = True
SOURCE = Path(sys.argv.pop(1)).resolve() if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else Path(__file__).resolve().parents[1]
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else None

sys.path.insert(0, str(SOURCE / "link"))
import locachy_config as config
import locachy_sys as lsys


_BASE_LINK = []


def base_link():
    """The base library's link arguments, as every C test links it
    (tools/base-library.sh: the runner's LOCACHY_BASE_LIB, else one built
    once in the scratch directory)."""
    if not _BASE_LINK:
        scratch = tempfile.mkdtemp(prefix="locachy-config-base-", dir=SCRATCH)
        unittest.addModuleCleanup(shutil.rmtree, scratch, True)
        _BASE_LINK.extend(subprocess.run(
            ["sh", "-c", 'src=$0; . "$src/tools/base-library.sh" && base_for_tests "$1" >&2 && '
             'printf "%s" "$BASE_TEST_LINK"', str(SOURCE), str(Path(scratch) / "base-lib")],
            check=True, capture_output=True, text=True, timeout=1800).stdout.split())
    return _BASE_LINK


class PinnedFiles(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="locachy-pinned-", dir=SCRATCH)
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.dirfd = os.open(self.root, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, self.dirfd)

    def test_flock_fd_lifetime_and_refusals(self):
        spec = lsys.LockSpec(owners=frozenset({os.geteuid()}), forbidden_mode=0o077)
        with lsys.flock_at(self.dirfd, "lock", spec) as lock:
            self.assertEqual(lock.stat.st_ino, (self.root / "lock").stat().st_ino)
            self.assertFalse(os.get_inheritable(lock.fd))
            duplicate = os.dup(lock.fd)
        try:
            with self.assertRaises(BlockingIOError):
                lsys.flock_at(self.dirfd, "lock", spec, deadline=time.monotonic())
        finally:
            os.close(duplicate)
        with lsys.flock_at(self.dirfd, "lock", spec) as lock:
            fd = lock.detach()
        os.close(fd)

        (self.root / "sym").symlink_to("lock")
        os.link(self.root / "lock", self.root / "alias")
        os.mkfifo(self.root / "fifo")
        for name in ("sym", "alias", "fifo"):
            with self.subTest(name=name), self.assertRaises(OSError):
                lsys.flock_at(self.dirfd, name, spec)

    def test_flock_refuses_replaced_inode(self):
        path = self.root / "lock"
        path.touch()
        wait = lsys.flock_wait

        def replace(fd, **kwargs):
            path.rename(self.root / "old")
            path.touch()
            wait(fd, **kwargs)

        with mock.patch.object(lsys, "flock_wait", side_effect=replace), self.assertRaises(OSError) as err:
            lsys.flock_at(self.dirfd, "lock", lsys.LockSpec())
        self.assertEqual(err.exception.errno, errno.ESTALE)

    def test_exclusive_publish_never_replaces_or_leaves_a_partial_copy(self):
        path = self.root / "target"
        unsupported = OSError(errno.EOPNOTSUPP, "not supported by filesystem")
        with mock.patch.object(config, "_renameat2", create=True, side_effect=unsupported):
            config.atomic_write_bytes_at(self.dirfd, path.name, b"linked", exclusive=True)
            self.assertEqual(path.read_bytes(), b"linked")
            path.unlink()
            with mock.patch.object(config.os, "link", side_effect=unsupported):
                write = lsys.write_all

                def short_write(fd, data, **kwargs):
                    if path.exists():
                        os.write(fd, data[:1])
                        raise OSError(errno.ENOSPC, "no space for fallback")
                    return write(fd, data, **kwargs)

                with mock.patch.object(lsys, "write_all", side_effect=short_write), self.assertRaises(OSError) as err:
                    config.atomic_write_bytes_at(self.dirfd, path.name, b"new", exclusive=True)
                self.assertEqual(err.exception.errno, errno.ENOSPC)
                self.assertEqual(list(self.root.iterdir()), [])

                def raced_link(*_args, **_kwargs):
                    path.write_bytes(b"another writer")
                    raise unsupported

                with mock.patch.object(config.os, "link", side_effect=raced_link), self.assertRaises(FileExistsError):
                    config.atomic_write_bytes_at(self.dirfd, path.name, b"new", exclusive=True)
                self.assertEqual(path.read_bytes(), b"another writer")
                self.assertEqual(list(self.root.iterdir()), [path])

    def test_private_directory_made_by_two_callers_at_once(self):
        path, make = self.root / "state", os.mkdir

        def other_first(p, mode=0o777, *, dir_fd=None):
            if p == path.name:  # another caller creates the leaf before we do
                make(p, mode, dir_fd=dir_fd)
            make(p, mode, dir_fd=dir_fd)

        with mock.patch.object(config.os, "mkdir", side_effect=other_first):
            self.assertEqual(config.ensure_private_dir(path, forbidden_mode=0o022), path)
        self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o700)
        path.rmdir()
        path.write_text("in the way")
        with self.assertRaises(NotADirectoryError):
            config.ensure_private_dir(path)

    def test_checked_dir_does_not_repair_or_follow_its_leaf(self):
        path = self.root / "state"
        opts = dict(dir_fd=self.dirfd, owner=os.geteuid(), forbidden_mode=0o077)
        with lsys.owned_fd(lsys.open_checked_dir(path.name, create_mode=0o700, new=True, **opts)) as fd:
            self.assertTrue(os.path.samestat(path.stat(), os.fstat(fd)))
        with self.assertRaises(FileExistsError):
            lsys.open_checked_dir(path.name, create_mode=0o700, new=True, **opts)
        path.chmod(0o755)
        with self.assertRaises(PermissionError):
            lsys.open_checked_dir(path.name, **opts)
        self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o755)
        (self.root / "symlink").symlink_to(path)
        with self.assertRaises(OSError):
            lsys.open_checked_dir("symlink", **opts)

    @unittest.skipUnless(os.geteuid() == 0, "only root makes and gives back another user's directories")
    def test_the_user_gets_back_what_root_made_in_their_home(self):
        home, outside = self.root / "home", self.root / "outside"
        for path in (home / ".cache/rclone", home / ".config", home / ".local", outside):
            path.mkdir(parents=True)
        user = SimpleNamespace(pw_dir=str(home), pw_uid=12345, pw_gid=12346)
        owner = lambda path: (path.lstat().st_uid, path.lstat().st_gid)
        self.assertEqual(lsys.user_dirs_restore(user), [])  # a home that is not theirs
        os.chown(home, 12345, 12346)
        os.chown(home / ".config", 777, 777)  # another's: not ours to give
        self.assertEqual(lsys.user_dirs_restore(user), [".cache"])
        self.assertEqual([owner(home / d) for d in (".cache", ".cache/rclone", ".config", ".local")],
                         [(12345, 12346), (0, 0), (777, 777), (0, 0)])
        (home / ".config").rmdir()
        (home / ".config").symlink_to(outside)
        self.assertEqual(lsys.user_dirs_restore(user), [])
        self.assertEqual([owner(outside), owner(home / ".config")], [(0, 0), (0, 0)])
        self.assertEqual(lsys.user_dirs_restore(SimpleNamespace(pw_dir=str(home / "none"), pw_uid=12345, pw_gid=12346)), [])

    def test_only_the_lock_holder_normalizes_and_writes_pid(self):
        path = self.root / "lock"
        path.write_bytes(b"a much longer previous holder record\n")
        path.chmod(0o640)
        spec = lsys.LockSpec(owners=frozenset({os.geteuid()}))
        with lsys.flock_at(self.dirfd, path.name, spec):
            with self.assertRaises(BlockingIOError):
                lsys.flock_at(self.dirfd, path.name, spec, deadline=time.monotonic(), mode=0o600, write_pid=True)
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o640)
            self.assertTrue(path.read_bytes().startswith(b"a much longer"))
        with lsys.flock_at(self.dirfd, path.name, spec, mode=0o600, write_pid=True) as lock:
            self.assertEqual(stat.S_IMODE(lock.stat.st_mode), 0o600)
            self.assertEqual(path.read_bytes(), f"{os.getpid()}\n".encode("ascii"))

    def test_bounded_record_does_not_hide_missing_or_malformed(self):
        policy = config.RecordPolicy(16, frozenset({os.geteuid()}), forbidden_mode=0o077)
        path = self.root / "record"
        def read(**kw):
            return config.read_json_record(path.name, dir_fd=self.dirfd, policy=policy, **kw)

        with self.assertRaises(FileNotFoundError):
            read()
        self.assertEqual(read(default="missing"), "missing")
        path.write_bytes(b'{"ok": true}')
        path.chmod(0o600)
        self.assertEqual(read(expect_dict=True), {"ok": True})
        for data in (b"\xff", b"{", b" " * 17):
            path.write_bytes(data)
            with self.subTest(data=data), self.assertRaises(ValueError):
                read(default="missing")
        for data in (b"null", b"[]"):
            path.write_bytes(data)
            with self.subTest(data=data), self.assertRaisesRegex(ValueError, "not a JSON object"):
                read(expect_dict=True, default={})
        path.write_bytes(b'{"a": 1, "a": 2}')
        self.assertEqual(read(object_pairs_hook=tuple), (("a", 1), ("a", 2)))
        path.chmod(0o622)
        with self.assertRaises(OSError):
            read(default="missing")
        path.unlink()
        os.mkfifo(path)
        with self.assertRaises(OSError):
            read(default="missing")

    def test_raw_record_uses_same_bounds_and_leaf_policy(self):
        path = self.root / "raw"
        opts = dict(dir_fd=self.dirfd, policy=config.RecordPolicy(2))
        self.assertIsNone(config.read_record_bytes(path.name, default=None, **opts))
        path.write_bytes(b"\xff\0")
        self.assertEqual(config.read_record_bytes(path.name, **opts), b"\xff\0")
        path.write_bytes(b"123")
        with self.assertRaises(ValueError):
            config.read_record_bytes(path.name, **opts)
        alias = self.root / "alias"
        alias.symlink_to(path)
        with self.assertRaises(OSError):
            config.read_record_bytes(alias.name, default=None, **opts)

    def test_strict_mirrorlist_accepts_only_safe_server_urls(self):
        allowed = "https://example.org/$repo/os/$arch"
        rejected = ("https:///path", "https://:443/", "https://exämple.org/", "https://example.org/\vfoo",
                    "https://example.org/\x00", "https://example.org/\x7f", "https://example.org/\u2028foo",
                    *[allowed + delimiter for delimiter in "#?\"'\\=\t \n"])
        self.assertEqual(lsys.valid_mirror_url(allowed), allowed)
        for url in rejected:
            with self.subTest(url=url), self.assertRaises(ValueError):
                lsys.valid_mirror_url(url)
        text = "\n".join(["Include = /untrusted", "[options]", "SigLevel = Never", "# Server = " + allowed,
                          "Server = http://example.org/", *["Server = " + url for url in rejected[:-3]],
                          "  Server =  " + allowed + " \r", "Server=" + allowed, "Server = https://[::1]/"])
        self.assertEqual(lsys.filter_pacman_mirrorlist(text), [allowed, "https://[::1]/"])
        self.assertEqual(lsys.filter_pacman_mirrorlist(text, schemes=("https", "http")),
                         ["http://example.org/", allowed, "https://[::1]/"])

    def test_private_parent_creation(self):
        record = self.root / "private" / "record.json"
        config.write_json_record(record, {}, locked=False, parent_mode=0o700, parent_nofollow=True)
        self.assertEqual(stat.S_IMODE(record.parent.stat().st_mode), 0o700)
        self.assertEqual(config.read_json_record(record, expect_dict=True), {})

    def test_record_write_refuses_replaced_leaf_after_staging(self):
        path = self.root / "record"
        path.write_text('{"old": true}')
        path.chmod(0o600)
        before = path.stat()
        replacement = self.root / "replacement"
        replacement.write_text('{"replacement": true}')
        fsync = os.fsync

        def swap(fd):
            fsync(fd)
            os.replace(replacement, path)

        with mock.patch.object(os, "fsync", side_effect=swap), self.assertRaises(config.ConflictError):
            config.write_json_record(path.name, {"lost": False}, dir_fd=self.dirfd, locked=False, expected=before)
        with self.assertRaises(config.ConflictError):
            config.read_json_record(path.name, dir_fd=self.dirfd, expected=before)
        self.assertEqual(config.read_json_record(path.name, dir_fd=self.dirfd), {"replacement": True})
        self.assertFalse(list(self.root.glob(".record.tmp.*")))

    def test_zero_write_keeps_original_and_reports_eio(self):
        path = self.root / "record"
        path.write_text("old")
        with mock.patch.object(os, "write", side_effect=[InterruptedError(), 1, 0]), self.assertRaises(OSError) as err:
            config.atomic_write_bytes_at(self.dirfd, path.name, b"replacement")
        self.assertEqual((err.exception.errno, err.exception.filename), (errno.EIO, path.name))
        self.assertEqual(path.read_text(), "old")
        self.assertFalse(list(self.root.glob(".record.tmp.*")))

    def test_staged_name_replacement_cannot_validate_a_different_inode(self):
        path = self.root / "config"
        path.write_bytes(b"old")

        def swap(fd):
            self.assertEqual(os.read(fd, 32), b"staged")
            temporary, = self.root.glob(".config.tmp.*")
            with self.assertRaises(OSError):
                os.write(fd, b"not writable")
            replacement = self.root / "replacement"
            replacement.write_bytes(b"different")
            os.replace(replacement, temporary)

        with self.assertRaises(config.ConflictError):
            config.transaction(path, lambda _old: b"staged", validate_staged=swap)
        self.assertEqual(path.read_bytes(), b"old")
        self.assertFalse(list(self.root.glob(".config.tmp.*")))


class ConfigTransactions(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="locachy-config-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.path = self.root / "rc.conf"
        self.containers = self.root / "containers"
        self.containers.mkdir()
        self.path.write_text('# keep\nfoo="old"\nbar="two"\nfoo="duplicate"\ntail="x"\n', encoding="utf-8")
        os.chmod(self.path, 0o640)
        self.helper = self.root / "helper"
        self.cli = self.root / "locachy-config"
        cc = shutil.which("gcc") or "cc"
        common = [cc, "-std=c11", "-O2", "-flto=auto", "-Wall", "-Wextra", "-Werror", "-I", str(SOURCE / "base/include")]
        link = base_link()
        subprocess.run(common + [str(SOURCE / "tools/test-config-helper.c"), *link,
                                 "-o", str(self.helper)], check=True, capture_output=True, text=True)
        say = self.root / "say.c"
        say.write_text("void say(const char *fmt, ...) { (void)fmt; }\n", encoding="utf-8")
        subprocess.run(common + [f'-DCONFIG_RC_PATH="{self.path}"', f'-DCONFIG_CONTAINER_DIR="{self.containers}"',
                                 str(SOURCE / "progs/locachy-config.c"), str(say), *link,
                                 "-o", str(self.cli)], check=True, capture_output=True, text=True)
        self.wrap_helper = None
        if sys.platform.startswith("linux"):
            # --wrap does not reach calls inside LTO objects: base/rc.c, whose fsync and
            # renameat it wraps, is its own plain object here, ahead of the library.
            self.wrap_helper = self.root / "wrap-helper"
            plain = [arg for arg in common if arg != "-flto=auto"]
            objects = []
            for part in ("tools/test-config-helper.c", "base/rc.c"):
                objects.append(str(self.root / (Path(part).stem + ".o")))
                subprocess.run(plain + ["-DCONFIG_TEST_FAULTS", "-c", str(SOURCE / part), "-o", objects[-1]],
                               check=True, capture_output=True, text=True)
            subprocess.run([cc, "-Wl,--wrap=fsync,--wrap=renameat", *objects, *link, "-o", str(self.wrap_helper)],
                           check=True, capture_output=True, text=True)

    def c(self, *args, check=True, exe=None, env=None):
        return subprocess.run([str(exe or self.helper), *map(str, args)], check=check,
                              capture_output=True, text=True, env=env)

    def run_cli(self, *args, check=True):
        return subprocess.run([str(self.cli), *map(str, args)], check=check, capture_output=True, text=True)

    def test_batch_semantics_comments_final_newline_and_modes_match(self):
        self.path.write_text('# head\n  alpha=one\nbeta="2"\nalpha="dup"\ntail="end"', encoding="utf-8")
        os.chmod(self.path, 0o640)
        self.c("batch", self.path, "alpha", "updated", "beta", "<unset>", "gamma", "added")
        c_result = self.path.read_bytes()
        self.assertEqual(c_result, b'# head\nalpha="updated"\ntail="end"\ngamma="added"\n')
        self.assertEqual(stat.S_IMODE(self.path.stat().st_mode), 0o640)
        lock = self.path.parent / "rc.conf.lock"
        self.assertTrue(lock.is_file())
        self.assertEqual(stat.S_IMODE(lock.stat().st_mode), 0o600)

        py_path = self.root / "py.conf"
        py_path.write_text('# head\n  alpha=one\nbeta="2"\nalpha="dup"\ntail="end"', encoding="utf-8")
        os.chmod(py_path, 0o640)
        config.update(py_path, [("alpha", "updated"), ("beta", None), ("gamma", "added")])
        self.assertEqual(py_path.read_bytes(), c_result)
        self.assertEqual(stat.S_IMODE(py_path.stat().st_mode), 0o640)

        fresh = self.root / "fresh.conf"
        old_umask = os.umask(0o077)
        try:
            config.update(fresh, {"created": "yes"})
        finally:
            os.umask(old_umask)
        self.assertEqual(stat.S_IMODE(fresh.stat().st_mode), 0o644)

    def test_cli_supports_fixed_targets_and_mixed_batches_only(self):
        self.run_cli("rc", "set", "foo", "cli", "unset", "bar", "set", "added", "1")
        self.assertEqual(self.path.read_text(), '# keep\nfoo="cli"\ntail="x"\nadded="1"\n')
        app = self.containers / "firefox.conf"
        self.run_cli("container", "firefox", "set", "package", "firefox", "set", "network", "1")
        self.assertEqual(app.read_text(), 'package="firefox"\nnetwork="1"\n')
        for bad in (["/etc/passwd", "set", "a", "1"], ["container", "../escape", "set", "a", "1"],
                    ["container", "window-settings-1", "set", "a", "1"], ["rc", "set", "bad-key", "1"],
                    ["rc", "set", "foo", 'bad"quote'], ["container", "a" * 64, "set", "a", "1"]):
            self.assertNotEqual(self.run_cli(*bad, check=False).returncode, 0, bad)
        # The container name rule is the base library's (base_valid_app_name): 63 bytes at most.
        self.run_cli("container", "a" * 63, "set", "package", "x")
        self.assertTrue((self.containers / ("a" * 63 + ".conf")).is_file())

    def rc_get(self, rc_text, profiles, *args):
        """locachy-config rc get in a mount namespace of its own whose
        /etc/locachy/rc.conf and machine profiles are the test's: rc_read
        reads the real paths, nothing on the host is touched."""
        root = self.root / "rc-root"
        (root / "machines").mkdir(parents=True, exist_ok=True)
        for name, text in profiles.items():
            (root / "machines" / f"{name}.conf").write_text(text, encoding="utf-8")
        rc = root / "rc.conf"
        if rc_text is None:
            rc.unlink(missing_ok=True)
        else:
            rc.write_text(rc_text, encoding="utf-8")
        script = ('set -e; mount -t tmpfs tmpfs /etc; mkdir /etc/locachy; '
                  '[ ! -e "$1/rc.conf" ] || cp "$1/rc.conf" /etc/locachy/rc.conf; '
                  'mount -t tmpfs tmpfs /usr/local/share; mkdir -p /usr/local/share/locachy; '
                  'cp -r "$1/machines" /usr/local/share/locachy/machines; shift; exec "$@"')
        return subprocess.run(["unshare", "--user", "--map-root-user", "--mount", "sh", "-c", script, "sh",
                               str(root), str(self.cli), "rc", "get", *args],
                              capture_output=True, text=True, timeout=30)

    def test_cli_rc_get_reads_as_rc_read_layers(self):
        if not sys.platform.startswith("linux") or shutil.which("unshare") is None or \
                not Path("/usr/local/share").is_dir() or subprocess.run(
                    ["unshare", "--user", "--map-root-user", "--mount", "true"], capture_output=True).returncode:
            self.skipTest("needs unprivileged user and mount namespaces")
        profiles = {"box": 'description="a test box"\nboard="of:acme,box"\nmachine="other"\na="prof"\ne="prof"\np="prof"\n'}
        rc_text = ('# comment\nmachine="box"\na="rc"\n  e="" # explicit empty\nu=unquoted # trailing\n'
                   'bad line\nlast="1"\nlast="2"\n')
        got = self.rc_get(rc_text, profiles, "a", "e", "p", "u", "last", "description", "board", "missing")
        self.assertEqual(got.returncode, 0, got.stderr)
        # rc.conf over the profile, key="" included; the profile's own
        # description, board and machine never; the last line wins; absent names left out.
        self.assertEqual(got.stdout, "a=rc\ne=\np=prof\nu=unquoted\nlast=2\n")
        self.assertEqual(self.rc_get(rc_text, profiles, "machine").stdout, "machine=box\n")
        one = self.rc_get(rc_text, profiles, "missing")
        self.assertEqual((one.returncode, one.stdout), (1, ""))
        filled = self.rc_get(rc_text, profiles, "--default", "d", "missing", "a")
        self.assertEqual((filled.returncode, filled.stdout), (0, "missing=d\na=rc\n"))
        self.assertEqual(self.rc_get(rc_text, profiles, "bad-key").returncode, 2)
        self.assertEqual(self.rc_get(rc_text, profiles).returncode, 2)
        # No profile of that name, or an unsafe one: rc.conf alone.
        self.assertEqual(self.rc_get('machine="nobox"\na="rc"\n', profiles, "a", "p").stdout, "a=rc\n")
        self.assertEqual(self.rc_get('machine="../box"\n', profiles, "p").returncode, 1)
        # No rc.conf at all: nothing is set.
        absent = self.rc_get(None, profiles, "a")
        self.assertEqual((absent.returncode, absent.stdout), (1, ""))

    def test_cli_monitor_panel(self):
        if not sys.platform.startswith("linux") or shutil.which("unshare") is None or \
                not Path("/sys/class/drm").is_dir() or subprocess.run(
                    ["unshare", "--user", "--map-root-user", "--mount", "true"], capture_output=True).returncode:
            self.skipTest("needs unprivileged user and mount namespaces")
        # Build a test binary with fake monitor_panel_transform and
        # monitor_modes ahead of the base library, so we exercise real sysfs
        # connector discovery, monitor_internal, monitors.conf, and
        # panel-orientation fallback without DRM devices.
        cc = shutil.which("gcc") or "cc"
        common = [cc, "-std=c11", "-O2", "-flto=auto", "-Wall", "-Wextra", "-Werror",
                  "-I", str(SOURCE / "base/include"), "-I", str(SOURCE / "base")]
        link = base_link()
        stub = self.root / "panel_stub.c"
        stub.write_text(
            '#include <stdio.h>\n'
            '#include <stdlib.h>\n'
            '#include <string.h>\n'
            '#include "base.h"\n'
            'void say(const char *fmt, ...) { (void)fmt; }\n'
            'int monitor_modes(const char *name, struct monitor_mode *out, int max) {\n'
            '    const char *env = getenv("TEST_PANEL_MODE");\n'
            '    size_t len = strlen(name);\n'
            '    if (!env || max < 2 || strncmp(env, name, len) || env[len] != \'=\') return -1;\n'
            '    out[0] = (struct monitor_mode){ .width = 1920, .height = 1080, .preferred = 1 };\n'
            '    out[1] = (struct monitor_mode){ .current = 1 };\n'
            '    return sscanf(env + len + 1, "%dx%d", &out[1].width, &out[1].height) == 2 ? 2 : -1;\n'
            '}\n'
            'int monitor_panel_transform(const char *name) {\n'
            '    const char *env = getenv("TEST_PANEL_TRANSFORM");\n'
            '    if (!env || !*env) return -1;\n'
            '    size_t len = strlen(name);\n'
            '    if (!strncmp(env, name, len) && env[len] == \'=\') return atoi(env + len + 1);\n'
            '    return 0;\n'
            '}\n',
            encoding="utf-8",
        )
        cli = self.root / "locachy-config-mon"
        subprocess.run(common + [str(SOURCE / "progs/locachy-config.c"), str(stub),
                                 *link, "-o", str(cli)],
                       check=True, capture_output=True, text=True)

        def run_mon(connectors, *args, monitors_conf=None, rc_text=None, panel_env="", mode_env=""):
            root = self.root / "mon-root"
            if root.exists():
                shutil.rmtree(root)
            (root / "drm").mkdir(parents=True)
            for cname, status in connectors.items():
                cdir = root / "drm" / cname
                cdir.mkdir()
                (cdir / "status").write_text(status + "\n", encoding="utf-8")
            if monitors_conf is not None:
                (root / "monitors.conf").write_text(monitors_conf, encoding="utf-8")
            if rc_text is not None:
                (root / "rc.conf").write_text(rc_text, encoding="utf-8")
            script = (
                'set -e; mount -t tmpfs tmpfs /etc; mkdir /etc/locachy; '
                '[ ! -e "$1/monitors.conf" ] || cp "$1/monitors.conf" /etc/locachy/monitors.conf; '
                '[ ! -e "$1/rc.conf" ] || cp "$1/rc.conf" /etc/locachy/rc.conf; '
                'mount -t tmpfs tmpfs /sys/class/drm; '
                'cp -r "$1/drm/." /sys/class/drm/; shift; exec "$@"'
            )
            env = dict(os.environ, TEST_PANEL_TRANSFORM=panel_env, TEST_PANEL_MODE=mode_env)
            return subprocess.run(
                ["unshare", "--user", "--map-root-user", "--mount", "sh", "-c", script, "sh",
                 str(root), str(cli), "monitor", "panel", *args],
                capture_output=True, text=True, timeout=30, env=env,
            )

        # Internal panel discovered from sysfs (DSI-1), falls back to kernel panel orientation.
        # Its current mode, unturned, follows (before the preferred one).
        got = run_mon({"card0-HDMI-A-1": "connected", "card0-DSI-1": "connected"},
                      panel_env="DSI-1=3", mode_env="DSI-1=1200x1920")
        self.assertEqual((got.returncode, got.stdout), (0, "3 1200 1920\n"), got.stderr)
        # monitors.conf transform overrides panel orientation.
        got = run_mon({"card0-DSI-1": "connected"},
                      monitors_conf="DSI-1=origin,preferred,1,transform=90\n",
                      panel_env="DSI-1=3")
        self.assertEqual((got.returncode, got.stdout), (0, "1 0 0\n"), got.stderr)
        # Explicit connector name queried directly.
        got = run_mon({"card0-DSI-1": "connected", "card0-HDMI-A-1": "connected"},
                      "HDMI-A-1",
                      monitors_conf="HDMI-A-1=right,preferred,1,transform=180\n",
                      panel_env="DSI-1=3")
        self.assertEqual((got.returncode, got.stdout), (0, "2 0 0\n"), got.stderr)
        # rc.conf internal_screen selects a non-eDP/LVDS/DSI internal connector.
        got = run_mon({"card0-DP-3": "connected", "card0-eDP-1": "connected"},
                      rc_text='internal_screen="DP-3"\n',
                      monitors_conf="DP-3=origin,preferred,1,transform=270\n")
        self.assertEqual((got.returncode, got.stdout), (0, "3 0 0\n"), got.stderr)
        # No connected internal panel exits 1; bad connector or extra arg exits 2.
        got = run_mon({"card0-HDMI-A-1": "connected"})
        self.assertEqual((got.returncode, got.stdout), (1, ""))
        self.assertEqual(run_mon({}, "bad/name").returncode, 2)
        self.assertEqual(run_mon({}, "DSI-1", "extra").returncode, 2)

    def test_cli_compute_activity(self):
        cg = self.root / "compute-cg"
        proc = self.root / "compute-proc"
        dev = self.root / "compute-dev"
        cdi = self.root / "compute-cdi"
        for d in (
            cg / "env-idle/podman/libpod-1/init.scope",
            cg / "env-idle/podman/libpod-1/system.slice",
            cg / "env-idle/podman/libpod-1/user.slice",
            cg / "env-busy/podman/libpod-2/init.scope",
            cg / "env-busy/podman/libpod-2/system.slice",
            cg / "env-busy/podman/libpod-2/user.slice/user-1000.slice/session-c1.scope",
            proc / "701/fd", dev, cdi,
        ):
            d.mkdir(parents=True, exist_ok=True)
        (cg / "env-idle/cgroup.events").write_text("populated 1\nfrozen 0\n", encoding="utf-8")
        (cg / "env-idle/podman/libpod-1/user.slice/cgroup.events").write_text("populated 0\nfrozen 0\n", encoding="utf-8")
        (cg / "env-busy/cgroup.events").write_text("populated 1\nfrozen 0\n", encoding="utf-8")
        (cg / "env-busy/podman/libpod-2/user.slice/cgroup.events").write_text("populated 1\nfrozen 0\n", encoding="utf-8")
        (cg / "env-busy/podman/libpod-2/user.slice/user-1000.slice/cgroup.events").write_text("populated 1\nfrozen 0\n", encoding="utf-8")
        (cg / "env-busy/podman/libpod-2/user.slice/user-1000.slice/session-c1.scope/cgroup.events").write_text("populated 1\nfrozen 0\n", encoding="utf-8")
        (cg / "env-busy/podman/libpod-2/user.slice/user-1000.slice/session-c1.scope/cgroup.procs").write_text("701\n", encoding="utf-8")
        (proc / "701/comm").write_text("sshd-session\n", encoding="utf-8")
        cli = self.root / "locachy-config-compute"
        cc = shutil.which("gcc") or "cc"
        say = self.root / "say.c"
        subprocess.run([
            cc, "-std=c11", "-O2", "-flto=auto", "-Wall", "-Wextra", "-Werror",
            "-I", str(SOURCE / "base/include"),
            f'-DCONFIG_COMPUTE_CGROUP="{cg}"', f'-DCONFIG_PROC_ROOT="{proc}"',
            f'-DCONFIG_DEV_ROOT="{dev}"', f'-DCONFIG_CDI_ETC="{cdi}"', f'-DCONFIG_CDI_RUN="{cdi}"',
            str(SOURCE / "progs/locachy-config.c"), str(say), *base_link(), "-o", str(cli),
        ], check=True, capture_output=True, text=True)
        got = subprocess.run([str(cli), "compute", "activity"], check=True, capture_output=True, text=True)
        rows = {line.split("\t")[0]: line.split("\t") for line in got.stdout.splitlines() if line}
        self.assertEqual(set(rows), {"env-idle", "env-busy"})
        self.assertEqual(rows["env-idle"][3:5] + [rows["env-idle"][13]], ["0", "0", "idle"])
        self.assertEqual(rows["env-busy"][3:6] + [rows["env-busy"][13]], ["1", "1", "1", "1 SSH"])
        one = subprocess.run([str(cli), "compute", "activity", "env-busy"], check=True, capture_output=True, text=True)
        self.assertEqual(one.stdout.strip().split("\t")[13], "1 SSH")
        bad = subprocess.run([str(cli), "compute", "activity", "podman"], capture_output=True, text=True)
        self.assertEqual(bad.returncode, 2)

    def test_machine_profiles_parse_and_layer(self):
        mdir = SOURCE / "machines"
        profiles = sorted(mdir.glob("*.conf"))
        self.assertTrue(profiles)
        names = {p.stem for p in profiles}
        self.assertIn("gpd-pocket-3", names)
        for path in profiles:
            with self.subTest(profile=path.name):
                parsed = config.read_conf_file(path)
                self.assertTrue(parsed.get("brand"), f"{path.name} missing brand")
                self.assertTrue(parsed.get("description"), f"{path.name} missing description")
                self.assertIn(parsed.get("arch"), lsys.ARCH_TABLE, f"{path.name}: its arch")
                # Every non-comment, non-blank line must parse cleanly as NAME="VALUE".
                for raw in path.read_text(encoding="utf-8").splitlines():
                    line = raw.strip()
                    if not line or line.startswith("#"):
                        continue
                    key = line.split("=", 1)[0]
                    self.assertIn(key, parsed, f"unparsed line in {path.name}: {line}")
        gpd = config.read_conf_file(mdir / "gpd-pocket-3.conf")
        self.assertEqual(gpd["brand"], "GPD")
        self.assertEqual(gpd["boot_cmdline"],
                         "video=DSI-1:panel_orientation=right_side_up i915.force_probe=!9a49 xe.force_probe=9a49")
        self.assertEqual(gpd["middle_button_scroll"], "on")
        self.assertEqual(gpd["module_packages_fprintd"], "focaltech-spi-dkms libfprint-ftexx00")
        self.assertEqual(gpd["device_firmware"], "gpd-pocket3-touchpad")
        # Layering: rc.conf inherits profile keys when unset, overrides when set.
        rc_inherit = self.root / "gpd-rc.conf"
        rc_inherit.write_text('machine="gpd-pocket-3"\n', encoding="utf-8")
        layered = config.read_rc(rc_inherit, machine_dir=mdir)
        self.assertEqual(layered["boot_cmdline"],
                         "video=DSI-1:panel_orientation=right_side_up i915.force_probe=!9a49 xe.force_probe=9a49")
        self.assertEqual(layered["middle_button_scroll"], "on")
        self.assertEqual(layered["module_packages_fprintd"], "focaltech-spi-dkms libfprint-ftexx00")
        self.assertEqual(layered["device_firmware"], "gpd-pocket3-touchpad")
        self.assertIn("board", gpd)
        self.assertFalse({"brand", "description", "arch", "board"} & set(layered))
        rc_override = self.root / "gpd-override.conf"
        rc_override.write_text(
            'machine="gpd-pocket-3"\nboot_cmdline="custom=1"\nmiddle_button_scroll="off"\ndevice_firmware=""\n',
            encoding="utf-8",
        )
        over = config.read_rc(rc_override, machine_dir=mdir)
        self.assertEqual(over["boot_cmdline"], "custom=1")
        self.assertEqual(over["middle_button_scroll"], "off")
        self.assertEqual(over["device_firmware"], "")

    def test_machine_firmware_packages_valid_and_no_binary_blobs(self):
        mdir = SOURCE / "machines"
        bin_blobs = [str(p.relative_to(mdir)) for p in mdir.rglob("*.bin")]
        self.assertEqual(bin_blobs, [], f"unexpected .bin blobs under machines/: {bin_blobs}")
        for conf in sorted(mdir.glob("*/firmware.conf")):
            pkg_dir = conf.parent
            with self.subTest(package=pkg_dir.name):
                self.assertFalse(pkg_dir.is_symlink())
                self.assertFalse(conf.is_symlink())
                parsed = config.read_conf_file(conf)
                for req in ("description", "flasher", "variants"):
                    self.assertTrue(parsed.get(req), f"{conf.name} in {pkg_dir.name} missing {req}")
                variants = parsed["variants"].split()
                self.assertIn("stock", variants, f"{conf.name} in {pkg_dir.name} must include stock variant")
                if "stocks" in parsed:
                    stock_ids = parsed["stocks"].split()
                    self.assertTrue(stock_ids, f"{conf.name} in {pkg_dir.name} has empty stocks")
                    self.assertEqual(len(stock_ids), len(set(stock_ids)), f"duplicate stocks in {pkg_dir.name}")
                    seen_shas = set()
                    for rev in stock_ids:
                        sha = parsed.get(f"stock_sha256_{rev}", "")
                        self.assertTrue(sha, f"{conf.name} in {pkg_dir.name} missing stock_sha256_{rev}")
                        self.assertNotIn(sha, seen_shas, f"duplicate stock SHA-256 in {pkg_dir.name}")
                        seen_shas.add(sha)
                        for var in variants:
                            if var != "stock":
                                self.assertTrue(
                                    parsed.get(f"sha256_{var}_{rev}"),
                                    f"{conf.name} in {pkg_dir.name} missing sha256_{var}_{rev}",
                                )
                else:
                    self.assertTrue(parsed.get("stock_sha256"), f"{conf.name} in {pkg_dir.name} missing stock_sha256")
                    for var in variants:
                        if var != "stock":
                            self.assertTrue(
                                parsed.get(f"sha256_{var}"),
                                f"{conf.name} in {pkg_dir.name} missing sha256_{var}",
                            )
                flasher_name = parsed["flasher"]
                self.assertNotIn("/", flasher_name)
                self.assertNotIn("..", flasher_name)
                flasher = pkg_dir / flasher_name
                self.assertFalse(flasher.is_symlink(), f"flasher must not be a symlink: {flasher}")
                self.assertTrue(flasher.is_file(), f"missing flasher file: {flasher}")
                self.assertEqual(flasher.resolve().parent, pkg_dir.resolve())

    def test_cas_and_unchanged_semantics_in_c_and_python(self):
        old = self.path.read_bytes()
        with self.assertRaises(config.ConflictError):
            config.update(self.path, {"foo": "bad"}, expected=b"wrong")
        with self.assertRaises(config.ConflictError):
            config.compare_exchange(self.path, None, b'foo="absent"\n')
        self.assertEqual(self.c("cas", self.path, "wrong", 'foo="bad"\n', check=False).returncode, 3)
        self.assertEqual(self.path.read_bytes(), old)

        before_ino = self.path.stat().st_ino
        self.assertFalse(config.transaction(self.path, lambda raw: config.UNCHANGED))
        self.assertEqual(self.path.stat().st_ino, before_ino)

        absent = self.root / "absent.conf"
        self.assertEqual(self.c("cas", absent, "<absent>", 'host="0"\n').returncode, 0)
        self.assertEqual(absent.read_bytes(), b'host="0"\n')
        self.assertTrue(config.compare_exchange(absent, b'host="0"\n', b'host="1"\n'))
        self.assertEqual(absent.read_bytes(), b'host="1"\n')

    def test_cross_language_concurrency_has_no_lost_updates_or_partial_reads(self):
        self.path.write_text('c_count="0"\npy_count="0"\ncli_last="0"\nlegacy="present"\n', encoding="utf-8")
        stop = False
        bad_reads = []

        def reader():
            while not stop:
                text = self.path.read_text(encoding="utf-8")
                if not all(k in text for k in ('c_count="', 'py_count="', 'cli_last="')) or not text.endswith("\n"):
                    bad_reads.append(text)

        def py_worker():
            for _ in range(25):
                def step(raw):
                    lines = (raw or b"").decode().splitlines(True)
                    out = []
                    for line in lines:
                        if line.startswith("py_count="):
                            n = int(line.split('"')[1]) + 1
                            out.append(f'py_count="{n}"\n')
                        else:
                            out.append(line)
                    return "".join(out).encode()
                config.transaction(self.path, step)
                subprocess.run([sys.executable, "-I", str(SOURCE / "link/locachy_config.py"),
                                "change", str(self.path), "legacy", "new=", "debug_peer=fd00::1"], check=True)

        def c_worker():
            for i in range(25):
                self.c("set", self.path, "c_step", str(i))

        def cli_worker():
            for i in range(15):
                self.run_cli("rc", "set", "cli_last", str(i))

        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            r = pool.submit(reader)
            futures = [pool.submit(py_worker), pool.submit(c_worker), pool.submit(cli_worker)]
            for f in futures:
                f.result()
            stop = True
            r.result()

        self.assertEqual(bad_reads, [])
        final = self.path.read_text()
        self.assertIn('py_count="25"\n', final)
        self.assertIn('cli_last="14"\n', final)
        self.assertIn('c_step="24"\n', final)
        self.assertNotIn('legacy=', final)
        self.assertIn('new=""\n', final)
        self.assertIn('debug_peer="fd00::1"\n', final)
        self.assertEqual([p.name for p in self.root.iterdir() if ".tmp." in p.name], [])

    def test_canonical_parent_shares_one_lock_and_rejects_symlinks_or_bad_locks(self):
        alias = self.root / "alias"
        alias.symlink_to(self.root)
        lock = self.root / "rc.conf.lock"
        with open(lock, "wb") as f:
            os.chmod(lock, 0o600)
            fcntl.flock(f.fileno(), fcntl.LOCK_EX)
            proc = subprocess.Popen([str(self.helper), "set", str(alias / "rc.conf"), "foo", "via-alias"])
            self.assertIsNone(proc.poll())
            fcntl.flock(f.fileno(), fcntl.LOCK_UN)
            self.assertEqual(proc.wait(timeout=5), 0)
        self.assertIn('foo="via-alias"\n', self.path.read_text())

        sym_target = self.root / "sym.conf"
        sym_target.symlink_to(self.path)
        with self.assertRaises(OSError):
            config.update(sym_target, {"foo": "no"})
        self.assertNotEqual(self.c("set", sym_target, "foo", "no", check=False).returncode, 0)

        bad = self.root / "badlock.conf"
        bad.write_text('a="1"\n', encoding="utf-8")
        (self.root / "badlock.conf.lock").symlink_to(self.path)
        with self.assertRaises(OSError):
            config.update(bad, {"a": "2"})
        self.assertNotEqual(self.c("set", bad, "a", "2", check=False).returncode, 0)

        hard = self.root / "hard.conf"
        hard.write_text('a="1"\n', encoding="utf-8")
        hlock = self.root / "hard.conf.lock"
        hlock.write_text("", encoding="utf-8")
        os.link(hlock, self.root / "hard-extra.lock")
        with self.assertRaises(OSError):
            config.update(hard, {"a": "2"})
        self.assertNotEqual(self.c("set", hard, "a", "2", check=False).returncode, 0)

    def test_uncooperative_external_mutation_is_detected_before_replace(self):
        before = self.path.read_bytes()
        proc = subprocess.Popen([str(self.helper), "pause", str(self.path)], stdin=subprocess.PIPE,
                                stdout=subprocess.PIPE, text=True)
        self.addCleanup(lambda: proc.poll() is None and proc.kill())
        self.addCleanup(proc.stdin.close)
        self.addCleanup(proc.stdout.close)
        self.assertEqual(proc.stdout.readline().strip(), "READY")
        sneak = self.root / "sneak"
        sneak.write_bytes(b'external="1"\n')
        os.replace(sneak, self.path)
        proc.stdin.write("\n")
        proc.stdin.flush()
        self.assertEqual(proc.wait(timeout=5), 3)
        self.assertEqual(self.path.read_bytes(), b'external="1"\n')
        self.assertNotEqual(self.path.read_bytes(), before)

    def test_staging_rename_and_post_rename_dir_fsync_faults(self):
        before = self.path.read_bytes()
        with mock.patch.object(config.os, "fsync", side_effect=OSError(errno.EIO, "disk fault")):
            with self.assertRaises(OSError):
                config.update(self.path, {"foo": "fault"})
        self.assertEqual(self.path.read_bytes(), before)
        self.assertEqual([p.name for p in self.root.iterdir() if ".tmp." in p.name], [])

        real_fsync = os.fsync
        calls = 0
        def fail_dir_fsync(fd):
            nonlocal calls
            calls += 1
            if calls == 2:
                raise OSError(errno.EIO, "directory sync fault")
            return real_fsync(fd)
        with mock.patch.object(config.os, "fsync", side_effect=fail_dir_fsync):
            with self.assertRaises(OSError):
                config.update(self.path, {"foo": "after-rename"})
        # After rename succeeded, the new file is complete; failure means durability was not confirmed.
        self.assertIn(b'foo="after-rename"\n', self.path.read_bytes())

        if self.wrap_helper is not None:
            current = self.path.read_bytes()
            env = dict(os.environ, CONFIG_TEST_FSYNC="1")
            self.assertNotEqual(self.c("set", self.path, "foo", "c-fsync-1", check=False,
                                       exe=self.wrap_helper, env=env).returncode, 0)
            self.assertEqual(self.path.read_bytes(), current)
            env = dict(os.environ, CONFIG_TEST_RENAME="1")
            self.assertNotEqual(self.c("set", self.path, "foo", "c-rename", check=False,
                                       exe=self.wrap_helper, env=env).returncode, 0)
            self.assertEqual(self.path.read_bytes(), current)
            env = dict(os.environ, CONFIG_TEST_FSYNC="2")
            self.assertNotEqual(self.c("set", self.path, "foo", "c-dir-fsync", check=False,
                                       exe=self.wrap_helper, env=env).returncode, 0)
            self.assertIn(b'foo="c-dir-fsync"\n', self.path.read_bytes())
            self.assertEqual([p.name for p in self.root.iterdir() if ".tmp." in p.name], [])

    def test_remove_semantics_lock_and_refusals(self):
        self.assertFalse(config.remove(self.root / "missing.conf"))
        target = self.root / "gone.conf"
        target.write_text('a="1"\n', encoding="utf-8")
        with self.assertRaises(config.ConflictError):
            config.remove(target, expected=b'a="2"\n')
        lock_inode = (self.root / "gone.conf.lock").stat().st_ino
        self.assertEqual(target.read_bytes(), b'a="1"\n')
        with self.assertRaises(config.ConflictError):
            config.remove(target, expected=None)
        self.assertTrue(config.remove(target, expected=b'a="1"\n'))
        self.assertFalse(target.exists())
        self.assertFalse(config.remove(target, expected=None))
        with self.assertRaises(config.ConflictError):
            config.remove(target, expected=b"x")
        lock = self.root / "gone.conf.lock"
        self.assertTrue(lock.is_file())
        self.assertEqual(lock.stat().st_ino, lock_inode)  # the same stable lock, never replaced
        self.assertEqual(stat.S_IMODE(lock.stat().st_mode), 0o600)

        linked = self.root / "linked.conf"
        linked.symlink_to(self.path)
        with self.assertRaises(OSError):
            config.remove(linked)
        self.assertTrue(linked.is_symlink())
        self.assertTrue(self.path.exists())

        directory = self.root / "a-dir.conf"
        directory.mkdir()
        with self.assertRaises(OSError):
            config.remove(directory)
        self.assertTrue(directory.is_dir())

        # Transactions refuse a damaged file; removing it does not read it.
        damaged = self.root / "damaged.conf"
        damaged.write_bytes(b'a="1"\n\0junk\n')
        with self.assertRaises(ValueError):
            config.update(damaged, {"a": "2"})
        self.assertTrue(config.remove(damaged))
        self.assertFalse(damaged.exists())

        # An uncooperative replacement after the check, under the lock: the
        # identity/metadata recheck refuses to unlink the other file.
        swapped = self.root / "swapped.conf"
        swapped.write_bytes(b'a="1"\n')
        real_regular_stat = config._regular_stat

        def stat_then_external_replace(path):
            before = real_regular_stat(path)
            replacement = self.root / "replacement"
            replacement.write_bytes(b'a="external"\n')
            os.replace(replacement, path)
            return before

        with mock.patch.object(config, "_regular_stat", stat_then_external_replace):
            with self.assertRaises(config.ConflictError):
                config.remove(swapped)
        self.assertEqual(swapped.read_bytes(), b'a="external"\n')

    def test_remove_reports_directory_sync_failure_after_unlink(self):
        target = self.root / "durable.conf"
        target.write_text('a="1"\n', encoding="utf-8")
        with mock.patch.object(config.os, "fsync", side_effect=OSError(errno.EIO, "directory sync fault")):
            with self.assertRaises(OSError):
                config.remove(target)
        self.assertFalse(target.exists())
        self.assertFalse(config.remove(target))

    def test_remove_and_update_serialize_under_the_lock(self):
        target = self.root / "race.conf"
        target.write_text('n="0"\n', encoding="utf-8")
        errors = []

        def updater():
            for i in range(60):
                try:
                    config.update(target, {"n": str(i)})
                except OSError as e:
                    errors.append(e)

        def remover():
            for _ in range(60):
                try:
                    config.remove(target)
                except OSError as e:
                    errors.append(e)

        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            for future in [pool.submit(updater), pool.submit(remover)]:
                future.result()
        self.assertEqual(errors, [])
        self.assertEqual([p.name for p in self.root.iterdir() if ".tmp." in p.name], [])
        if target.exists():
            self.assertRegex(target.read_text(), r'^n="\d+"\n$')

    def test_removals_from_an_absent_file_create_nothing(self):
        absent = self.root / "never.conf"
        self.assertFalse(config.update(absent, {"x": None}))
        self.assertFalse(absent.exists())
        self.c("batch", self.root / "never2.conf", "x", "<unset>")
        self.assertFalse((self.root / "never2.conf").exists())
        self.run_cli("container", "ghost", "unset", "network")
        self.assertFalse((self.containers / "ghost.conf").exists())


if __name__ == "__main__":
    unittest.main()
