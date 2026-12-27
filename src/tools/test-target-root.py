#!/usr/bin/env python3
"""Target-builder preflight/namespace/flag contracts with command doubles.
No real mount, package transaction, user mapping or block device is used.
  python3 -B tools/test-target-root.py SCRATCH_PARENT
"""
import fcntl
import os
import shutil
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SOURCE = Path(__file__).resolve().parents[1]
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None


class TargetRoot(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="target-root-", dir=SCRATCH)
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.target = self.root / "target"
        self.target.mkdir()
        self.bin = self.root / "bin"
        self.bin.mkdir()
        self.calls = self.root / "calls"
        self.text = (SOURCE / "make-root.sh").read_text()
        # Stop before any namespace or build side effect. This is the actual
        # production preflight, with only read-only system queries doubled.
        prefix = self.before('if [ -z "${MAKE_ROOT_NS:-}" ]; then')
        self.script = self.root / "preflight"
        self.script.write_text(prefix + "printf 'PREFLIGHT-PASS\\n'\n")
        # Exercise the real lock, marker and workspace setup in the final
        # namespace, with no real mounts or package commands.
        self.builder = self.root / "builder"
        self.builder.write_text(self.before("# This build's mirror lists") + 'printf "TARGET-READY\\n"\n')
        (self.root / "link").mkdir()
        shutil.copyfile(SOURCE / "link/locachy_rc.sh", self.root / "link/locachy_rc.sh")
        # An x86-64 machine, wherever this runs: its uname, for the shell and for locachy_sys.py.
        facts = (SOURCE / "link/locachy_sys.py").read_text()
        self.assertEqual(facts.count("\nimport os\n"), 1)
        (self.root / "link/locachy_sys.py").write_text(facts.replace(
            "\nimport os\n", '\nimport os\nos.uname = lambda: os.uname_result(("Linux", "fixture", "1", "1", "x86_64"))\n'))
        self.command("uname", "echo x86_64")
        (self.root / "link/locachy-repos").write_text("# No additional repository levels in the fixture.\n")
        self.command("mount", 'test "$*" = "-t cgroup2 cgroup2 /sys/fs/cgroup"')
        self.command("grep", 'test "$*" = "-q ^[[:blank:]]*Server /etc/pacman.d/mirrorlist"')
        self.marker = self.target / ".locachy-installer/install-id"
        self.install_id = "a" * 32
        self.command("id", "printf '0\\n'")
        self.command("realpath", 'python3 -c "import os,sys; print(os.path.realpath(sys.argv[-1]))" "$@"')
        self.command("mountpoint", 'test "${FIX_MOUNTED:-1}" = 1')
        self.command("findmnt", 'case "$*" in *FSTYPE*) printf "%s\\n" "${FIX_FS:-ext4}" ;; '
                              '*LABEL*) printf "%s\\n" "${FIX_LABEL:-locachy-root}" ;; *) exit 1 ;; esac')
        self.command("stat", 'case "$*" in *" /") printf "1\\n" ;; *) printf "%s\\n" "${FIX_DEVICE:-2}" ;; esac')
        self.env = dict(os.environ, PATH=str(self.bin) + os.pathsep + os.environ["PATH"], CALLS=str(self.calls))
        self.env.pop("MAKE_ROOT_NS", None)

    def before(self, marker):
        """make-root.sh up to marker, which must be in it: without the cut the whole build would run."""
        self.assertEqual(self.text.count(marker), 1, marker)
        return self.text.split(marker, 1)[0]

    def command(self, name, body):
        path = self.bin / name
        path.write_text("#!/bin/sh\nset -eu\n" + body + "\n")
        path.chmod(0o755)

    def run_preflight(self, *extra, env=None):
        return subprocess.run(["bash", str(self.script), "--target-root", str(self.target),
                               "--work-dir", str(self.root / "work"), "--cache-dir", str(self.root / "cache"),
                               *extra, "x86-64"], env=dict(self.env, **(env or {})), text=True, capture_output=True)

    def test_empty_mounted_target_accepts_only_empty_mountpoint_and_lost_found(self):
        (self.target / "lost+found").mkdir()
        (self.target / "efi").mkdir()
        result = self.run_preflight()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("PREFLIGHT-PASS", result.stdout)
        self.assertFalse((self.root / "work").exists())
        self.assertFalse((self.root / "cache").exists())
        self.assertEqual(sorted(p.name for p in self.target.iterdir()), ["efi", "lost+found"])

    def test_nonempty_target_or_unmasked_esp_is_rejected_without_changes(self):
        for directory, filename in (("etc", "os-release"), ("efi", "BOOTX64.EFI"), ("lost+found", "recovered")):
            entry = self.target / directory
            entry.mkdir()
            sentinel = entry / filename
            sentinel.write_text("untouched")
            result = self.run_preflight()
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(sentinel.read_text(), "untouched")
            sentinel.unlink()
            entry.rmdir()

    def test_mount_filesystem_label_and_running_root_are_verified(self):
        for env, message in (({"FIX_MOUNTED": "0"}, "already be mounted"),
                             ({"FIX_FS": "btrfs"}, "must be ext4"),
                             ({"FIX_LABEL": "other"}, "labelled locachy-root"),
                             ({"FIX_DEVICE": "1"}, "running root")):
            result = self.run_preflight(env=env)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(message, result.stderr)

    def test_symlinked_target_and_paths_inside_target_are_rejected(self):
        alias = self.root / "alias"
        alias.symlink_to(self.target, target_is_directory=True)
        command = ["bash", str(self.script), "--target-root", str(alias), "x86-64"]
        result = subprocess.run(command, env=self.env, text=True, capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("without symlinks", result.stderr)
        command = ["bash", str(self.script), "--target-root", str(self.target),
                   "--work-dir", str(self.target / "work"), "--cache-dir", str(self.root / "cache"), "x86-64"]
        result = subprocess.run(command, env=self.env, text=True, capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("reserved .locachy-installer", result.stderr)

    def test_reserved_target_scratch_keeps_builds_off_live_tmpfs(self):
        # Both omitted defaults and explicitly selected reserved directories
        # pass before any directory is created on the initially empty target.
        for extra in ([], ["--work-dir", str(self.target / ".locachy-installer"),
                           "--cache-dir", str(self.target / "var/cache/pacman/pkg")]):
            result = subprocess.run(["bash", str(self.script), "--target-root", str(self.target),
                                     *extra, "x86-64"], env=self.env, text=True, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(list(self.target.iterdir()), [])
        result = subprocess.run(["bash", str(self.script), "--target-root", str(self.target),
                                 "--cache-dir", str(self.target / "cache"), "x86-64"],
                                env=self.env, text=True, capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("reserved var/cache/pacman/pkg", result.stderr)

    def test_existing_nonempty_work_is_never_reset_in_target_mode(self):
        work = self.root / "work"
        work.mkdir()
        sentinel = work / "previous.log"
        sentinel.write_text("keep")
        result = self.run_preflight()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("work directory must be empty", result.stderr)
        self.assertEqual(sentinel.read_text(), "keep")

    def run_builder(self, *flags, work="work"):
        workspace = ["--work-dir", str(self.root / work)] if work else []
        return subprocess.run(["bash", str(self.builder), "--target-root", str(self.target),
                               "--install-id", self.install_id, *workspace, *flags],
                              env=dict(self.env, MAKE_ROOT_NS="1"), text=True, capture_output=True,
                              timeout=120)  # only ends a run that hangs: a slow machine needs over 10

    def test_marker_is_on_target_and_resume_preserves_existing_contents(self):
        first = self.run_builder()
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertTrue(first.stdout.endswith("TARGET-READY\n"), first.stdout)
        self.assertEqual(self.marker.read_bytes(), (self.install_id + "\n").encode())
        self.assertEqual(self.marker.stat().st_mode & 0o777, 0o600)
        self.assertFalse((self.root / "work/install-id").exists())
        self.assertEqual(list(self.marker.parent.iterdir()), [self.marker])
        marker_stat = self.marker.stat()
        for path in (self.root / "work/previous.log", self.target / "keep"):
            path.write_text("untouched")
        for work in ("work", "other-work", None):
            with self.subTest(work=work):
                result = self.run_builder("--resume", work=work)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn("TARGET-READY", result.stdout)
                self.assertIn("where the installation stopped", result.stdout)
                self.assertEqual((self.target / "keep").read_text(), "untouched")
                self.assertEqual((self.root / "work/previous.log").read_text(), "untouched")
                self.assertEqual(self.marker.read_text(), self.install_id + "\n")
                current = self.marker.stat()
                self.assertEqual((current.st_ino, current.st_mtime_ns), (marker_stat.st_ino, marker_stat.st_mtime_ns))

    def test_resume_refuses_missing_wrong_or_aliased_target_marker(self):
        workspace = self.root / "work"
        workspace.mkdir()
        external_marker = workspace / "install-id"
        external_marker.write_text(self.install_id + "\n")
        result = self.run_builder("--resume")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("needs a regular target installation marker", result.stderr)
        self.assertFalse(self.marker.parent.exists())
        self.marker.parent.symlink_to(workspace, target_is_directory=True)
        result = self.run_builder("--resume")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("without symlinks", result.stderr)
        self.marker.parent.unlink()
        self.marker.parent.mkdir()
        self.marker.symlink_to(external_marker)
        result = self.run_builder("--resume")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("needs a regular target installation marker", result.stderr)
        self.marker.unlink()
        for contents in ("b" * 32 + "\n", self.install_id + "\n\n"):
            with self.subTest(contents=contents):
                self.marker.write_text(contents)
                for flags in ([], ["--resume"]):
                    result = self.run_builder(*flags, work="new-work")
                    self.assertNotEqual(result.returncode, 0)
                    self.assertEqual(self.marker.read_text(), contents)
                    self.assertFalse((self.root / "new-work").exists())

    def test_target_lock_excludes_other_workspaces_and_releases_on_close(self):
        self.assertEqual(self.run_builder().returncode, 0)
        fd = os.open(self.target, os.O_RDONLY | os.O_DIRECTORY)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            result = self.run_builder("--resume", work="other-work")
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("cannot lock target", result.stderr)
            self.assertFalse((self.root / "other-work").exists())
            other = os.open(self.target, os.O_RDONLY | os.O_DIRECTORY)
            try:
                with self.assertRaises(BlockingIOError):
                    fcntl.flock(other, fcntl.LOCK_EX | fcntl.LOCK_NB)
            finally:
                os.close(other)
        finally:
            os.close(fd)
        result = self.run_builder("--resume", work="other-work")
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_pacman_locks_are_never_removed_on_resume(self):
        self.assertEqual(self.run_builder().returncode, 0)
        for path in (self.target / "var/lib/pacman/db.lck", self.root / "work/raw-db/db.lck"):
            with self.subTest(path=path):
                path.parent.mkdir(parents=True, exist_ok=True)
                with path.open("wb") as stream:
                    stream.write(b"open lock")
                    stream.flush()
                    original = os.fstat(stream.fileno())
                    result = self.run_builder("--resume")
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(f"pacman database is locked: {path}", result.stderr)
                    self.assertEqual(path.stat().st_ino, original.st_ino)
                    self.assertEqual(path.read_bytes(), b"open lock")
                path.unlink()
        result = self.run_builder("--resume")
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_root_namespace_has_no_subuid_or_systemd_requirement(self):
        block = self.text.split('if [ "$(id -u)" = 0 ]; then', 1)[1].split('    # The clipboard contract', 1)[0]
        self.assertIn('--mount --mount-proc --cgroup', block)
        self.assertIn('--mount --propagation private --mount-proc', block)
        self.assertIn('mount -t cgroup2 cgroup2 /sys/fs/cgroup', block)
        self.assertIn('echo 0 >"$group/cgroup.procs"', block)
        self.assertNotIn('echo $$', block)
        self.assertNotIn('--map-auto', block)
        self.assertNotIn('systemd-run', block)
        self.assertIn('mktemp -d "/sys/fs/cgroup$parent/locachy-build.XXXXXX"', block)
        self.assertIn('env MAKE_ROOT_NS=1', block)

    def test_target_does_not_archive_write_esp_or_remove_the_callers_mount(self):
        self.assertIn('"$here/make-root.sh"', self.text)
        self.assertIn('track_mount "$root/efi" -t tmpfs', self.text)
        self.assertIn('owned_mounts+=("$dest")', self.text)
        cleanup = self.text.split('teardown() {', 1)[1].split('trap teardown EXIT', 1)[0]
        self.assertNotIn('umount -R "$root"', cleanup)
        self.assertIn('if [ -z "$target" ]; then', cleanup)
        finish = self.text.split('teardown\ntrap - EXIT', 1)[1]
        self.assertLess(finish.index('if [ -n "$target" ]; then'), finish.index('bsdtar --numeric-owner'))
        self.assertIn('ESP unchanged', finish)

    def test_the_levels_architecture_decides_flags_keys_and_first_packages(self):
        """gcc's and rustc's names for CPU, the CachyOS lists and ALHP's keys used, the first packages and what
        pacman is told is there, computed as make-root.sh does from link/locachy_sys.py and locachy-repos."""
        start = self.text.index("for fact in default_level ")
        script = "\n".join((
            'set -euo pipefail', 'die() { echo "$*" >&2; exit 1; }', "repos=$here/link/locachy-repos",
            *(line for line in self.text.splitlines() if line.startswith("arch_fact() ")),
            self.text[start:self.text.index('python3 -I "$here/link/locachy_install_keys.py" stage-mirrors', start)],
            'printf "%s\\n" "$march $rust_cpu" "$cachy" "$alhp" "$keyrings" "${packages[*]}" "${assume[*]}"'))
        first = "base base-devel git python curl pacman-contrib"
        x86 = ("archlinux cachyos", f"{first} cachyos-keyring cachyos-mirrorlist", "--assume-installed initramfs")
        arm = ("archlinuxarm", f"{first} archlinuxarm-keyring",
               "--assume-installed initramfs --assume-installed mkinitcpio=99")
        for level, cpu, flags, cachy, alhp, (keyrings, packages, assume) in (
                ("x86-64", "x86-64", "x86-64 x86-64", "", "", x86),
                ("x86-64-v2", "ivybridge", "ivybridge ivybridge", "", "1", x86),
                ("x86-64-v3", "x86-64-v3", "x86-64-v3 x86-64-v3", "v3", "1", x86),
                ("aarch64", "aarch64", "armv8-a generic", "", "", arm),
                ("aarch64", "armv8-a", "armv8-a generic", "", "", arm),
                ("aarch64", "armv8.2-a", "armv8.2-a generic", "", "", arm),
                ("aarch64", "cortex-a53", "cortex-a53 cortex-a53", "", "", arm)):
            with self.subTest(level=level, cpu=cpu):
                result = subprocess.run(["bash", "-c", script], env=dict(os.environ, here=str(SOURCE), level=level, cpu=cpu),
                                        text=True, capture_output=True)
                self.assertEqual(result.returncode, 0, result.stderr)
                packages += "".join(f" cachyos-{lv}-mirrorlist" for lv in cachy.split())
                self.assertEqual(result.stdout.splitlines(), [flags, cachy, alhp, keyrings, packages, assume])

    def _makepkg_cpu_conf_block(self):
        """Extract the 99-locachy-cpu.conf heredoc from make-root.sh's atomic writer."""
        writer = self.text.split('makepkg_conf=$root/etc/makepkg.conf.d/99-locachy-cpu.conf\n', 1)[1]
        writer = writer.split(') || die "could not write $makepkg_conf"', 1)[0]
        self.assertIn('mktemp -- "$root/etc/makepkg.conf.d/.99-locachy-cpu.conf.XXXXXX"', writer)
        self.assertIn('mv -f -- "$tmp" "$makepkg_conf"', writer)
        return writer.split('    cat >"$tmp" <<EOF\n', 1)[1].split('\nEOF', 1)[0]

    def test_makepkg_flags_keep_hardening_and_replace_only_cpu_choices(self):
        block = self._makepkg_cpu_conf_block()
        # Expand only the CPU placeholder, as the production heredoc does.
        block = block.replace('\\$', '$').replace('$level', 'x86-64-v3').replace('$cpu$tune', 'x86-64-v3 -mtune=generic') \
            .replace('$cpu', 'x86-64-v3')
        script = 'CFLAGS="-march=x86-64 -mtune=native -O2 -pipe -fstack-protector-strong -D_FORTIFY_SOURCE=3"\n' \
                 'CXXFLAGS="-O3 -march=x86-64-v2 -fno-plt"\n' + block + \
                 '\nprintf "%s\\n%s\\n" "$CFLAGS" "$CXXFLAGS"\n'
        result = subprocess.run(["bash", "-euc", script], text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        c, cpp = result.stdout.splitlines()
        self.assertIn('-fstack-protector-strong', c)
        self.assertIn('-D_FORTIFY_SOURCE=3', c)
        self.assertIn('-O2 -pipe', c)
        self.assertIn('-fno-plt', cpp)
        self.assertEqual(c.count('-march='), 1)
        self.assertEqual(cpp.count('-march='), 1)
        self.assertIn('-march=x86-64-v3 -mtune=generic', c)
        self.assertNotIn('-mtune=native', c)

    def test_makepkg_flags_for_a_cpu_model_tune_for_it(self):
        self.assertIn('[ "$cpu" != "$level" ] || tune=" -mtune=generic"', self.text)
        block = self._makepkg_cpu_conf_block()
        block = block.replace('\\$', '$').replace('$level', 'x86-64-v2').replace('$cpu$tune', 'ivybridge') \
            .replace('$cpu', 'ivybridge')
        script = 'CFLAGS="-march=x86-64 -mtune=generic -O2 -pipe"\nCXXFLAGS="$CFLAGS"\n' + block + \
                 '\nprintf "%s\\n%s\\n" "$CFLAGS" "$RUSTFLAGS"\n'
        result = subprocess.run(["bash", "-euc", script], text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        c, rust = result.stdout.splitlines()
        self.assertEqual(c, '-O2 -pipe -march=ivybridge')
        self.assertEqual(rust, '-C target-cpu=ivybridge')

    def test_cpu_drop_in_is_published_by_rename_or_not_at_all(self):
        """make-root.sh writes 99-locachy-cpu.conf in its own subshell: a temporary file beside
        it, chmod, sync, rename into place, sync of the directory. Run as written, a success
        replaces the drop-in whole, for gcc's and rustc's names of the CPU (GOAMD64 only above the
        x86-64 baseline, the packages' format where it is not x86-64); a failed sync before the rename
        leaves the old drop-in byte for byte, its inode unchanged, and no temporary behind."""
        after_path = self.text.split('makepkg_conf=$root/etc/makepkg.conf.d/99-locachy-cpu.conf\n', 1)[1]
        group = after_path.split('\n) || die "could not write $makepkg_conf"', 1)[0] + \
            '\n) || die "could not write $makepkg_conf"\n'
        self.assertTrue(group.startswith('(\n    tmp=$(mktemp -- "$root/etc/makepkg.conf.d/.99-locachy-cpu.conf.XXXXXX") || exit 1\n'))
        script = ('set -euo pipefail\n'
                  'die() {\n    echo "make-root: $*" >&2\n    exit 1\n}\n'
                  'makepkg_conf=$root/etc/makepkg.conf.d/99-locachy-cpu.conf\n' + group)
        real_sync = shutil.which("sync")
        self.assertIsNotNone(real_sync)
        shim = self.root / "sync-shim"
        shim.mkdir()
        (shim / "sync").write_text('#!/bin/sh\ncase "$*" in *.99-locachy-cpu.conf.*) exit 1 ;; esac\n'
                                   f'exec "{real_sync}" "$@"\n')
        (shim / "sync").chmod(0o755)
        failing_path = f"{shim}{os.pathsep}{os.environ['PATH']}"
        for number, (cpu, level, march, rust, last) in enumerate((
                ("x86-64-v3", "x86-64-v3", "x86-64-v3", "x86-64-v3", "export GOAMD64=v3\n"),
                ("x86-64", "x86-64", "x86-64", "x86-64", ""),
                ("ivybridge", "x86-64-v2", "ivybridge", "ivybridge", "export GOAMD64=v2\n"),
                ("aarch64", "aarch64", "armv8-a", "generic", "PKGEXT='.pkg.tar.zst'\n"),
                ("cortex-a53", "aarch64", "cortex-a53", "cortex-a53", "PKGEXT='.pkg.tar.zst'\n"))):
            tune = " -mtune=generic" if cpu == level else ""
            case_root = self.root / f"case-{number}"
            drop_dir = case_root / "etc/makepkg.conf.d"
            drop_dir.mkdir(parents=True)
            drop = drop_dir / "99-locachy-cpu.conf"
            env = dict(os.environ, root=str(case_root), cpu=cpu, level=level, tune=tune, march=march, rust_cpu=rust)
            with self.subTest(cpu=cpu, level=level):
                # A successful write replaces the older drop-in with a new file.
                drop.write_text("OLD\n")
                old_inode = drop.stat().st_ino
                result = subprocess.run(["bash", "-c", script], env=env, text=True, capture_output=True)
                self.assertEqual(result.returncode, 0, result.stderr)
                text = drop.read_text()
                self.assertIn(f"# LOCachy local builds target {march} (CPU level {level}).\n", text)
                self.assertIn(f"    printf '%s' '-march={march}{tune}'\n", text)
                self.assertTrue(text.endswith(f'RUSTFLAGS="${{RUSTFLAGS:+$RUSTFLAGS }}-C target-cpu={rust}"\n{last}'), text)
                self.assertNotEqual(drop.stat().st_ino, old_inode)
                self.assertEqual(drop.stat().st_mode & 0o777, 0o644)
                self.assertEqual([p.name for p in drop_dir.iterdir()], ["99-locachy-cpu.conf"])
                # A failed sync before the rename: the old drop-in stays, nothing temporary is left.
                drop.write_text("OLD\n")
                old_inode = drop.stat().st_ino
                result = subprocess.run(["bash", "-c", script], env=dict(env, PATH=failing_path),
                                        text=True, capture_output=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("could not write", result.stderr)
                self.assertEqual(drop.read_text(), "OLD\n")
                self.assertEqual(drop.stat().st_ino, old_inode)
                self.assertEqual([p.name for p in drop_dir.iterdir()], ["99-locachy-cpu.conf"])


if __name__ == "__main__":
    unittest.main()
