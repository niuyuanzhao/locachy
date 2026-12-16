#!/usr/bin/env python3
"""Execute make.sh configuration migrations on private files only."""
import fcntl
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SOURCE = Path(__file__).resolve().parents[1]
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None


class Migration(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="container-migration-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        text = (SOURCE / "make.sh").read_text()
        start = text.index("migrate_conf() {")
        end = text.index('\nfor conf in ', start)
        self.script = self.root / "migrate"
        self.script.write_text("#!/bin/sh\nset -eu\n" + text[start:end] + '\nmigrate_conf "$1"\n')
        self.config = self.root / "sample.conf"
        self.env = dict(os.environ, LOCACHY_CONFIG=str(SOURCE / "link/locachy_config.py"))

    def run_migration(self):
        r = subprocess.run(["sh", str(self.script), str(self.config)], env=self.env,
                           capture_output=True, text=True, timeout=5)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return self.config.read_text()

    def test_packages_split_into_package_and_extras(self):
        before = '# custom note\npackages="alpha beta gamma"\ncommand="/usr/bin/alpha"\nnetwork="0"\n'
        self.config.write_text(before)
        after = self.run_migration()
        self.assertNotIn("packages=", after)
        self.assertIn('package="alpha"', after)
        self.assertIn('extras="beta gamma"', after)
        self.assertIn('network="0"', after)
        self.assertIn('# custom note', after)
        self.assertEqual(after, self.run_migration())

    def test_single_package_leaves_empty_extras(self):
        self.config.write_text('packages="solo"\ncommand="/usr/bin/solo"\n')
        after = self.run_migration()
        self.assertNotIn("packages=", after)
        self.assertIn('package="solo"', after)
        self.assertIn('extras=""', after)
        self.assertEqual(after, self.run_migration())

    def test_command_with_arguments_splits_and_preserves_comments(self):
        before = '# user comment\npackage="demo"\ncommand="/usr/bin/demo --flag --other=1"\ncustom="keep"\n'
        self.config.write_text(before)
        after = self.run_migration()
        self.assertIn('command="/usr/bin/demo"', after)
        self.assertIn('arguments="--flag --other=1"', after)
        self.assertIn('# user comment', after)
        self.assertIn('custom="keep"', after)
        self.assertEqual(after, self.run_migration())

    def test_legacy_packages_and_command_both_migrate(self):
        self.config.write_text('packages="demo extra"\ncommand="/usr/bin/demo --opt --custom"\n')
        after = self.run_migration()
        self.assertIn('package="demo"', after)
        self.assertIn('extras="extra"', after)
        self.assertIn('command="/usr/bin/demo"', after)
        self.assertIn('arguments="--opt --custom"', after)
        self.assertEqual(after, self.run_migration())

    def test_already_migrated_and_custom_arguments_unchanged(self):
        for body in (
            'package="demo"\ncommand="/usr/bin/demo"\narguments=""\n',
            'package="demo"\ncommand="/usr/bin/demo --ignored"\narguments="--custom"\n',
            'package="demo"\npackages="legacy"\ncommand="/usr/bin/demo"\narguments="--custom"\n',
        ):
            self.config.write_text(body)
            self.assertEqual(self.run_migration(), body)

    def test_locked_atomic_write_respects_conf_lock(self):
        self.config.write_text('packages="demo extra"\ncommand="/usr/bin/demo --flag"\n')
        lock_path = self.root / "sample.conf.lock"
        fd = os.open(lock_path, os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
        try:
            os.fchmod(fd, 0o600)
            fcntl.flock(fd, fcntl.LOCK_EX)
            proc = subprocess.Popen(["sh", str(self.script), str(self.config)], env=self.env,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            with self.assertRaises(subprocess.TimeoutExpired):
                proc.wait(timeout=0.3)
            self.assertEqual(self.config.read_text(), 'packages="demo extra"\ncommand="/usr/bin/demo --flag"\n')
            fcntl.flock(fd, fcntl.LOCK_UN)
            stdout, stderr = proc.communicate(timeout=5)
            self.assertEqual(proc.returncode, 0, stdout + stderr)
        finally:
            os.close(fd)
        self.assertTrue(lock_path.is_file())
        self.assertFalse((self.root / "sample.conf.new").exists())
        self.assertEqual([p.name for p in self.root.glob("*.tmp.*")], [])
        after = self.config.read_text()
        self.assertIn('package="demo"', after)
        self.assertIn('extras="extra"', after)
        self.assertIn('command="/usr/bin/demo"', after)
        self.assertIn('arguments="--flag"', after)

    def test_non_utf8_comment_migrates_without_error(self):
        raw = b'# legacy comment \xff\xfe\npackages="demo extra"\ncommand="/usr/bin/demo --flag"\n'
        self.config.write_bytes(raw)
        r = subprocess.run(["sh", str(self.script), str(self.config)], env=self.env,
                           capture_output=True, text=True, timeout=5)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        after = self.config.read_bytes()
        self.assertIn(b'# legacy comment \xff\xfe\n', after)
        self.assertIn(b'package="demo"\n', after)
        self.assertIn(b'extras="extra"\n', after)
        self.assertIn(b'command="/usr/bin/demo"\n', after)
        self.assertIn(b'arguments="--flag"\n', after)


if __name__ == "__main__":
    unittest.main()
