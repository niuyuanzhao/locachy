#!/usr/bin/env python3
"""Optional audio firmware declaration and upgrade migration, no pacman."""
import importlib.machinery
import importlib.util
import json
from pathlib import Path
import stat
import sys
import tempfile
import types
import unittest
from unittest import mock

SOURCE = Path(__file__).resolve().parents[1]
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None


def load(name, path):
    loader = importlib.machinery.SourceFileLoader(name, str(path))
    spec = importlib.util.spec_from_loader(name, loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


migration = load("audio_migration", SOURCE / "link/migrate-audio-packages")
installer = load("audio_installer", SOURCE / "link/locachy-install")


class AudioPackages(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="audio-packages-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.manifest = self.root / "packages"
        self.marker = self.root / "state/migrations/audio-sof-firmware"

    def migrate(self, manifest=None):
        # Never the real /var/lib/locachy marker.
        return migration.migrate(manifest or self.manifest, self.marker)

    def test_firmware_belongs_to_optional_audio_not_core(self):
        modules = json.loads((SOURCE / "link/modules.json").read_text())
        self.assertIn("sof-firmware", modules["audio"]["packages"])
        core = {line.split("#", 1)[0].strip() for line in (SOURCE / "packages").read_text().splitlines()}
        self.assertNotIn("sof-firmware", core)
        self.assertFalse(any("sof-firmware" in value.get("packages", []) for name, value in modules.items()
                             if name != "audio"))

    def test_installer_audio_selection_declares_firmware_once(self):
        conf = self.root / "etc/locachy"
        conf.mkdir(parents=True)
        (conf / "packages").write_text("# user leaves\nbase\n")
        (conf / "rc.conf").write_text('hibernate_after="30"\n')
        args = installer.make_parser().parse_args(["--machine=generic", "--features=audio"])
        with mock.patch.object(installer, "update_source", return_value=("off", "main", "")):
            self.assertTrue(installer.apply_customizations(args, self.root))
            self.assertFalse(installer.apply_customizations(args, self.root))
        declared = (conf / "packages").read_text().splitlines()
        self.assertEqual(declared.count("sof-firmware"), 1)
        self.assertIn('service_audio="/usr/local/lib/locachy/audio-client"', (conf / "rc.conf").read_text())

    def test_minimal_install_does_not_gain_audio_or_firmware(self):
        conf = self.root / "etc/locachy"
        conf.mkdir(parents=True)
        (conf / "packages").write_text("base\n")
        (conf / "rc.conf").write_text('hibernate_after="30"\n')
        args = installer.make_parser().parse_args(["--machine=generic"])
        with mock.patch.object(installer, "update_source", return_value=("off", "main", "")):
            self.assertFalse(installer.apply_customizations(args, self.root))
        self.assertEqual((conf / "packages").read_text(), "base\n")
        self.assertNotIn("service_audio=", (conf / "rc.conf").read_text())

    def test_legacy_complete_audio_manifest_is_completed_idempotently(self):
        original = "# retained\nbase\n" + "\n".join(sorted(migration.LEGACY_AUDIO))
        self.manifest.write_text(original)
        self.manifest.chmod(0o640)
        before = self.manifest.stat()
        self.assertTrue(self.migrate())
        self.assertTrue(self.marker.is_file())
        after = self.manifest.read_bytes()
        self.assertTrue(after.startswith(original.encode()))
        self.assertEqual(after.decode().splitlines().count("sof-firmware"), 1)
        self.assertFalse(self.migrate())
        self.assertEqual(self.manifest.read_bytes(), after)
        self.assertEqual(stat.S_IMODE(self.manifest.stat().st_mode), 0o640)
        self.assertEqual((self.manifest.stat().st_uid, self.manifest.stat().st_gid), (before.st_uid, before.st_gid))

    def test_multiple_names_per_line_complete_audio_and_find_existing_firmware(self):
        legacy = "base\npipewire pipewire-alsa\tpipewire-pulse # wireplumber in the next line\nwireplumber wiremix\n"
        self.manifest.write_text(legacy)
        self.assertTrue(self.migrate())
        self.assertEqual(self.manifest.read_text().splitlines().count("sof-firmware"), 1)
        self.marker.unlink()
        declared = legacy + "other\tsof-firmware # already declared\n"
        self.manifest.write_text(declared)
        self.assertFalse(self.migrate())
        self.assertEqual(self.manifest.read_text(), declared)
        self.assertTrue(self.marker.is_file())

    def test_user_removal_after_migration_is_not_added_again(self):
        legacy = "base\n" + "\n".join(sorted(migration.LEGACY_AUDIO)) + "\n"
        self.manifest.write_text(legacy)
        self.assertTrue(self.migrate())
        # locachy-pkg remove sof-firmware, then the pacman hook runs make.sh again.
        self.manifest.write_text(legacy)
        self.assertFalse(self.migrate())
        self.assertEqual(self.manifest.read_text(), legacy)

    def test_already_declared_firmware_records_the_migration(self):
        declared = "\n".join(sorted(migration.LEGACY_AUDIO | {"sof-firmware"})) + "\n"
        self.manifest.write_text(declared)
        self.assertFalse(self.migrate())
        self.assertTrue(self.marker.is_file())
        legacy = "\n".join(sorted(migration.LEGACY_AUDIO)) + "\n"
        self.manifest.write_text(legacy)
        self.assertFalse(self.migrate())
        self.assertEqual(self.manifest.read_text(), legacy)

    def test_partial_or_disabled_custom_manifest_is_unchanged(self):
        for text in ("base\n", "base\npipewire\nwireplumber\n"):
            with self.subTest(text=text):
                self.manifest.write_text(text)
                self.assertFalse(self.migrate())
                self.assertEqual(self.manifest.read_text(), text)
                self.assertFalse(self.marker.exists())
        self.assertFalse(self.migrate(self.root / "missing"))
        self.assertFalse(self.marker.exists())

    def test_symlink_manifest_is_rejected_without_writing_target(self):
        target = self.root / "target"
        target.write_text("\n".join(sorted(migration.LEGACY_AUDIO)))
        self.manifest.symlink_to(target)
        with self.assertRaisesRegex(OSError, "not a regular file"):
            self.migrate()
        self.assertNotIn("sof-firmware", target.read_text())
        self.assertFalse(self.marker.exists())

    def test_failed_atomic_replace_keeps_existing_manifest(self):
        original = "\n".join(sorted(migration.LEGACY_AUDIO)) + "\n"
        self.manifest.write_text(original)
        with mock.patch.object(migration.os, "replace", side_effect=OSError("fixture failure")):
            with self.assertRaises(OSError):
                self.migrate()
        self.assertEqual(self.manifest.read_text(), original)
        # No temporary file, and no marker: the migration is tried again. The
        # manifest's stable lock (packages.lock) stays, as every TARGET.lock.
        self.assertEqual(sorted(p.name for p in self.root.iterdir()), ["packages", "packages.lock"])

    def test_settings_and_build_deliver_same_optional_audio_completion(self):
        # settings installs the audio module's packages as modules.json lists them.
        modules = json.loads((SOURCE / "link/modules.json").read_text())
        self.assertEqual(modules["audio"]["packages"][-1], "sof-firmware")
        self.assertNotIn('"pipewire pipewire-alsa pipewire-pulse wireplumber wiremix',
                         (SOURCE / "progs/settings.c").read_text())
        build = (SOURCE / "make.sh").read_text()
        self.assertIn('python3 -I "$src/link/migrate-audio-packages" /etc/locachy/packages', build)
        self.assertNotIn('locachy-pkg sync\n', build)

    def test_migration_never_runs_package_or_service_commands(self):
        text = (SOURCE / "link/migrate-audio-packages").read_text()
        self.assertNotIn("import subprocess", text)
        self.assertNotIn("os.system", text)
        self.assertNotIn("service_audio", text)

    def test_make_rc_reconcile_updates_unchanged_offered_default_only(self):
        import io
        import re
        build = (SOURCE / "make.sh").read_text()
        m = re.search(r"python3 -I - \"\$src\" >\"\$b/rc-changes\" <<'PY'\n(.*?)\nPY\n", build, re.S)
        self.assertIsNotNone(m)
        snippet = m.group(1)
        sys.path.insert(0, str(SOURCE / "link"))
        import locachy_config as config

        def run_reconcile(rc_text, known_offered, installed_paths):
            work = Path(tempfile.mkdtemp(dir=self.root))
            rc = work / "rc.conf"
            rec = work / "offered-rc.json"
            rc.write_text(rc_text)
            rec.write_text(json.dumps({"offered": known_offered}))
            # Replace the fixed record path with the isolated test record and run in-process.
            code = snippet.replace('Path("/var/lib/locachy/offered-rc.json")', f"Path({str(rec)!r})")
            code = code.replace("os.access(words[0], os.X_OK)", f"(words[0] in {installed_paths!r})")
            code = code.replace("os.path.exists(word)", f"(word in {installed_paths!r})")
            buf = io.StringIO()
            fake_pacman = types.SimpleNamespace(stdout="pipewire\nwireplumber\nsof-firmware\n")
            with mock.patch.object(config, "RC_CONF", str(rc)), \
                 mock.patch("subprocess.run", return_value=fake_pacman), \
                 mock.patch.object(sys, "argv", ["make-rc", str(SOURCE)]), \
                 mock.patch.object(sys, "stdout", buf):
                exec(compile(code, "make.sh:rc-reconcile", "exec"), {"__name__": "__main__"})
            return rc.read_text(), json.loads(rec.read_text())["offered"], buf.getvalue()

        old_val = "/usr/local/bin/term /usr/bin/wiremix"
        new_val = "/usr/local/bin/mixer"
        avail = {"/usr/local/bin/mixer", "/usr/local/lib/locachy/audio-client"}

        # 1. Unchanged previously offered default upgrades cleanly.
        rc_out, rec_out, out = run_reconcile(f'program_mixer="{old_val}"\n', {"program_mixer": old_val}, avail)
        self.assertIn(f'program_mixer="{new_val}"', rc_out)
        self.assertEqual(rec_out["program_mixer"], new_val)
        self.assertIn("make: rc.conf: program_mixer updated", out)

        # 2. User-customized value is preserved while offered record advances.
        rc_out, rec_out, out = run_reconcile('program_mixer="/usr/local/bin/my-mixer"\n', {"program_mixer": old_val}, avail)
        self.assertIn('program_mixer="/usr/local/bin/my-mixer"', rc_out)
        self.assertNotIn("program_mixer updated", out)
        self.assertEqual(rec_out["program_mixer"], new_val)

        # 3. User-removed key stays removed.
        rc_out, rec_out, out = run_reconcile('hibernate_after="30"\n', {"program_mixer": old_val}, avail)
        self.assertNotIn("program_mixer", rc_out)
        self.assertEqual(rec_out["program_mixer"], new_val)


if __name__ == "__main__":
    unittest.main()
