#!/usr/bin/env python3
"""Exercise prepared builds, recipe adapters and gate proofs without host changes."""
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tarfile
import unittest
from unittest import mock

s = importlib.util.spec_from_file_location('local_build_tests', Path(__file__).with_name('test-local-build.py'))
m = importlib.util.module_from_spec(s)
# The imported harness consumes the optional scratch parent once.
s.loader.exec_module(m)
LIMIT = 120  # seconds, for one run: it only ends a run that hangs (a slow machine needs over 15)


def takes_inputs(directory):
    """Whether locachy-build takes regression inputs below directory: it refuses them below any
    directory that is neither ours nor root's, or that is group- or world-writable."""
    try:
        for path in (directory, *directory.parents):
            m.locachy_transaction.lsys.check_trusted_path(path, want_dir=True, owners={os.geteuid(), 0})
    except (OSError, ValueError):
        return False
    return os.access(directory, os.W_OK)


# /tmp and /var/tmp are such directories, and TMPDIR may be below one. Without a
# scratch parent: the per-user runtime directory, TMPDIR or, for root, /run.
if m.SCRATCH is None:
    m.SCRATCH = next((d for d in (os.environ.get('XDG_RUNTIME_DIR'), os.environ.get('TMPDIR'), '/run')
                      if d and takes_inputs(Path(d))), None)


class PreparedBuilder(m.LocalBuild):
    def test_prepare_build_stage_never_installs_untested_candidate(self):
        plan = self.root / 'plan'
        plan.mkdir()
        (plan / 'plan.json').write_text(json.dumps({'recipes': {'example': {'candidate': {'package_version': '1-1'}}}}))
        self.env['LOCACHY_BUILD_PREPARE'] = str(plan)
        self.command('pacman', 'echo "pacman $*" >>"$TEST_LOG"; '
                     'case "$1:${2:-}" in -T:*) shift; s=0; for d; do [ "$d" = installed ] || { echo "$d"; s=127; }; done; exit $s ;; '
                     '-Sp:aur-tool) exit 1 ;; -Qq:) echo example ;; -Q:) echo "base 1" ;; *) exit 0 ;; esac')
        self.command('bsdtar', 'case "$*" in *.PKGINFO*) printf "pkgname = example\\npkgver = 1-1\\n" ;; '
                     '*.BUILDINFO*) printf "pkgname = example\\n" ;; *) exit 1 ;; esac')
        result = self.run_stage()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.log.read_text()
        self.assertIn('pacman -Su --noscriptlet --noconfirm --ignore example', calls)
        self.assertIn('makepkg --force --noconfirm', calls)
        self.assertLess(calls.index('pacman -Su'), calls.index('makepkg --force'))
        self.assertNotIn('pacman -U', calls)
        self.assertIn('--assume-installed initramfs', calls)
        self.assertIn('pacman -Rdd --noscriptlet --noconfirm example', calls)
        self.assertIn('--assume-installed example=1-1', calls)
        self.assertTrue((self.handover / 'target-base-packages.txt').exists())

    def test_the_base_stage_downloads_what_builds_install_and_later_stages_make_no_base(self):
        """--prepare-base makes the pinned base and its manifest, then downloads
        the repository packages the local recipes install (read by the build
        user), and builds nothing. A stage on the batch's base makes no base of
        its own. A pooled worker downloads nothing: a package the base stage did
        not download stops it, by name, before anything is installed."""
        plan = self.root / 'plan'
        plan.mkdir()
        (plan / 'plan.json').write_text(json.dumps({'recipes': {'example': {'candidate': {'package_version': '1-1'}}}}))
        recipes = self.root / 'base-recipes'
        shutil.copytree(self.recipe, recipes / 'example')
        self.script.write_text(self.script.read_text().replace('/run/locachy-base-recipes', str(recipes)))
        scratch = self.root / 'tmp'
        scratch.mkdir()
        self.env.update(LOCACHY_BUILD_PREPARE=str(plan), TMPDIR=str(scratch))
        self.command('pacman', 'echo "pacman $*" >>"$TEST_LOG"; '
                     'case "$1:${2:-}" in -T:*) shift; s=0; for d; do [ "$d" = installed ] || { echo "$d"; s=127; }; done; exit $s ;; '
                     '-Sp:aur-tool) exit 1 ;; -Qq:) echo example ;; -Q:) echo "base 1" ;; *) exit 0 ;; esac')

        def run(*stage, **env):
            self.log.write_text('')
            result = subprocess.run(['bash', str(self.script), *stage], env=dict(self.env, **env),
                                    text=True, capture_output=True)
            return result, self.log.read_text().splitlines()

        result, calls = run('--prepare-base')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        upgrade = next(i for i, c in enumerate(calls) if c.startswith('pacman -Su --noscriptlet --noconfirm --ignore example'))
        download = calls.index('pacman -Sw --needed --noconfirm repo-lib repo-tool>=2')
        self.assertLess(upgrade, download)
        self.assertTrue(any(c.startswith('builder HOME=') and f'makepkg --printsrcinfo bash {scratch}/' in c
                            for c in calls), calls)
        text = '\n'.join(calls)
        for absent in ('makepkg --force', 'gpgconf', 'pikaur', 'pacman -S --needed --noconfirm --asdeps'):
            self.assertNotIn(absent, text)
        self.assertEqual((self.handover / 'target-base-packages.txt').read_text(), 'base 1\n')
        self.assertEqual(list(scratch.iterdir()), [])
        (self.handover / 'target-base-packages.txt').unlink()

        for stage in (('--local', 'example'), ('--validate-prepared',)):
            result, calls = run(*stage, LOCACHY_BUILD_BASE_READY='1')
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual([c for c in calls if c.startswith(('pacman -Su', 'pacman -Rdd', 'pacman -Qq', 'pacman -Sw'))
                              or c == 'pacman -Q'], [], stage)
            self.assertFalse((self.handover / 'target-base-packages.txt').exists(), stage)
            if stage[0] == '--local':
                self.assertIn('pacman -S --needed --noconfirm --asdeps repo-lib repo-tool>=2', calls)
                self.assertIn('makepkg --force --noconfirm', '\n'.join(calls))

        self.info.write_text(self.info.read_text().replace('\tcheckdepends = aur-tool\n', ''))
        self.command('pacman', 'echo "pacman $*" >>"$TEST_LOG"; '
                     'case "$1:${2:-}" in -T:*) shift; s=0; for d; do [ "$d" = installed ] || { echo "$d"; s=127; }; done; exit $s ;; '
                     '-Sp:--needed) printf "repo-lib-1-1 %s\\nrepo-tool-2-1 %s\\n" '
                     '"${TEST_REPO_LIB:-https://mirror.example/extra/repo-lib-1-1-x86_64.pkg.tar.zst}" '
                     '"file:///var/cache/pacman/pkg/repo-tool-2-1-x86_64.pkg.tar.zst" ;; *) exit 0 ;; esac')
        result, calls = run('--local', 'example', LOCACHY_BUILD_BASE_READY='1', LOCACHY_BUILD_REPO_ONLY='1')
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("example: not in the host's package cache, which only the base stage downloads to: repo-lib-1-1\n",
                      result.stderr)
        text = '\n'.join(calls)
        self.assertNotIn('pacman -S --needed --noconfirm --asdeps', text)
        self.assertNotIn('makepkg --force', text)
        result, calls = run('--local', 'example', LOCACHY_BUILD_BASE_READY='1', LOCACHY_BUILD_REPO_ONLY='1',
                            TEST_REPO_LIB='file:///var/cache/pacman/pkg/repo-lib-1-1-x86_64.pkg.tar.zst')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('pacman -S --needed --noconfirm --asdeps repo-lib repo-tool>=2', calls)

    def test_declared_packages_are_in_every_build_and_contract_root(self):
        """Missing declared packages are installed after the target upgrade
        and before the package list is taken, for builds and both gate modes."""
        plan = self.root / 'plan'
        plan.mkdir()
        recipes = {'example': {'candidate': {'package_version': '1-1'}}}
        (plan / 'plan.json').write_text(json.dumps({'recipes': recipes, 'missing': ['chmlib', 'libraw']}))
        self.env['LOCACHY_BUILD_PREPARE'] = str(plan)
        self.command('pacman', 'echo "pacman $*" >>"$TEST_LOG"; '
                     'case "$1:${2:-}" in -T:*) shift; s=0; for d; do [ "$d" = installed ] || { echo "$d"; s=127; }; done; exit $s ;; '
                     '-Sp:aur-tool) exit 1 ;; -Qq:) echo example ;; -Q:) echo "base 1" ;; *) exit 0 ;; esac')
        self.command('bsdtar', 'case "$*" in *.PKGINFO*) printf "pkgname = example\\npkgver = 1-1\\n" ;; '
                     '*.BUILDINFO*) printf "pkgname = example\\n" ;; *) exit 1 ;; esac')
        for stage in (['--local', 'example'], ['--validate-prepared'], ['--validate-prepared', '--regression']):
            self.log.write_text('')
            result = subprocess.run(['bash', str(self.script)] + stage, env=self.env, text=True, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            calls = self.log.read_text().splitlines()
            install = [c for c in calls if c.startswith('pacman -S --needed --noscriptlet')]
            self.assertEqual(install, ['pacman -S --needed --noscriptlet --noconfirm --assume-installed initramfs '
                                       '--assume-installed example=1-1 chmlib libraw'], stage)
            self.assertLess(calls.index(next(c for c in calls if c.startswith('pacman -Su '))), calls.index(install[0]))
            self.assertLess(calls.index(install[0]), calls.index('pacman -Q'))
            if stage[0] == '--validate-prepared':
                self.assertNotIn('makepkg', '\n'.join(calls))
                self.assertFalse(any(c.startswith('pacman -U ') for c in calls))
        (plan / 'plan.json').write_text(json.dumps({'recipes': recipes}))
        self.log.write_text('')
        result = self.run_stage()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn('pacman -S --needed --noscriptlet', self.log.read_text())

    def test_tracked_overlay_does_not_need_a_baseline_pkgbuild(self):
        """Outer --local accepts an upstream.json-only baseline, freezes the
        effective recipe into $run/recipe, passes tracked overlay names in the
        local set for build_fingerprint, and refuses an effective recipe that
        lacks a PKGBUILD."""
        env = dict(self.env)
        env.pop('LOCACHY_BUILD_STAGE')
        recipes_dir = (self.root / 'pkgbuilds').resolve()
        records_dir = (self.root / 'records').resolve()
        records_dir.mkdir()
        tracked = recipes_dir / 'tracked-pkg'
        tracked.mkdir(parents=True)
        (tracked / 'upstream.json').write_text('{"schema": 1, "package": "upstream-pkg"}\n')
        plain = recipes_dir / 'plain-pkg'
        plain.mkdir()
        (plain / 'PKGBUILD').write_text('pkgname=plain-pkg\n')
        empty = recipes_dir / 'empty-pkg'
        empty.mkdir()

        effective = (self.root / 'effective-recipe').resolve()
        effective.mkdir()
        (effective / 'PKGBUILD').write_text('pkgname=tracked-pkg\npkgver=1\npkgrel=1\n')
        (effective / 'guard.patch').write_text('overlay patch\n')
        no_pkgbuild = (self.root / 'no-pkgbuild-recipe').resolve()
        no_pkgbuild.mkdir()
        (no_pkgbuild / 'upstream.json').write_text('{"schema": 1}\n')

        plan = (self.root / 'plan').resolve()
        plan.mkdir()
        (plan / 'plan.json').write_text(json.dumps({
            'recipes': {'tracked-pkg': {'recipe_dir': str(effective)}},
        }))

        fp_seen = self.root / 'fingerprint-seen.json'
        real_upstream = m.SOURCE.with_name('locachy_upstream.py')
        stub_upstream = self.root / 'locachy_upstream.py'
        stub_upstream.write_text(
            real_upstream.read_text() + '\n'
            'def effective_recipe(name, baseline, state):\n'
            '    return os.environ["TEST_EFFECTIVE_RECIPE"]\n'
            'def build_fingerprint(path, local):\n'
            '    with open(os.environ["TEST_FP_SEEN"], "w") as f:\n'
            '        json.dump({"path": path, "local": sorted(local)}, f)\n'
            '    return "fp-sentinel"\n'
        )
        text = self.script.read_text()
        text = text.replace('recipes=/usr/local/src/locachy/pkgbuilds', f'recipes={recipes_dir}')
        text = text.replace('records=/var/lib/locachy/local-packages', f'records={records_dir}')
        # The heredocs import the helpers beside the builder: here the stub
        # locachy_upstream and the real tree hash (locachy_transaction).
        for sibling in ('locachy_transaction.py', 'locachy_config.py', 'locachy_sys.py', 'locachy_stack.py'):
            shutil.copyfile(m.SOURCE.with_name(sibling), self.root / sibling)
        self.script.write_text(text)

        (self.bin / 'find').unlink()
        self.command('getent', ':')
        self.command('modprobe', ':')
        self.command('python3', 'exec "$TEST_PYTHON" "$@"')
        self.command('unshare',
                     'cp "$TEST_RUN/local-record.json" "$TEST_ROOT/captured-record.json"; '
                     'printf "unshare %s\\n" "$*" >>"$TEST_LOG"; exit 42')
        env.update(TEST_RUN=str(self.bdir / 'run'), TEST_FP_SEEN=str(fp_seen),
                   TEST_EFFECTIVE_RECIPE=str(no_pkgbuild))

        # Prepared tracked overlay: no baseline PKGBUILD, effective recipe has PKGBUILD.
        res = subprocess.run(['bash', str(self.script), '--prepare', str(plan), '--local', 'tracked-pkg'],
                             env=env, text=True, capture_output=True)
        self.assertEqual(res.returncode, 42, res.stdout + res.stderr)
        seen = json.loads(fp_seen.read_text())
        self.assertEqual(Path(seen['path']), self.bdir / 'run/recipe')
        self.assertEqual(seen['local'], ['plain-pkg', 'tracked-pkg'])
        record = json.loads((self.root / 'captured-record.json').read_text())
        self.assertEqual(record['name'], 'tracked-pkg')
        self.assertEqual(record['host'], 'fp-sentinel')
        self.assertRegex(record['recipe'], r'^[0-9a-f]{64}$')

        # Effective recipe without PKGBUILD is rejected before unshare.
        self.log.unlink()
        (self.root / 'captured-record.json').unlink()
        (plan / 'plan.json').write_text(json.dumps({
            'recipes': {'tracked-pkg': {'recipe_dir': str(no_pkgbuild)}},
        }))
        res = subprocess.run(['bash', str(self.script), '--prepare', str(plan), '--local', 'tracked-pkg'],
                             env=env, text=True, capture_output=True)
        self.assertEqual(res.returncode, 1, res.stdout + res.stderr)
        self.assertIn('effective recipe has no PKGBUILD; prepare the tracked upstream candidate first', res.stderr)
        self.assertFalse(self.log.exists())

        # Non-prepared --local with an upstream.json baseline also refuses an effective recipe lacking PKGBUILD.
        res = subprocess.run(['bash', str(self.script), '--local', 'tracked-pkg'],
                             env=env, text=True, capture_output=True)
        self.assertEqual(res.returncode, 1, res.stdout + res.stderr)
        self.assertIn('effective recipe has no PKGBUILD; prepare the tracked upstream candidate first', res.stderr)
        self.assertFalse(self.log.exists())

        # Baseline with neither PKGBUILD nor upstream.json is refused before build setup.
        res = subprocess.run(['bash', str(self.script), '--local', 'empty-pkg'],
                             env=env, text=True, capture_output=True)
        self.assertEqual(res.returncode, 1, res.stdout + res.stderr)
        self.assertIn('no local recipe or tracked overlay', res.stderr)
        self.assertFalse(self.log.exists())

    def test_bluetui_adapter_selects_distro_rust(self):
        adapter_lib = m.SOURCE.parents[1] / 'pkgbuilds/adapter-lib.sh'
        adapter = m.SOURCE.parents[1] / 'pkgbuilds/bluetui/adapter.sh'
        upstream = self.recipe / '.locachy-upstream.PKGBUILD'
        env = dict(os.environ, LC_ALL='C')

        def expand(make_deps):
            upstream.write_text(
                'pkgname=bluetui\npkgver=0.8.3\npkgrel=1\n'
                'depends=(bluez-libs gcc-libs)\n' + make_deps + '\n'
                'checkdepends=(dbus)\nsource=(bluetui.tar.gz)\nsha256sums=(fixture)\n'
                'prepare() { :; }\nbuild() { :; }\npackage() { :; }\n')
            return subprocess.run(['bash', '-ec', r'''
                startdir=$PWD
                _locachy_upstream_pkgver=0.8.3
                _locachy_upstream_pkgrel=1
                _locachy_upstream_epoch=0
                _locachy_extra_sources=(rfkill-skip-unreadable.patch)
                _locachy_extra_sha256sums=(fixture-patch)
                source "$2"
                source "$1"
                printf 'depends=%s\n' "${depends[@]}"
                printf 'makedepends=%s\n' "${makedepends[@]}"
                printf 'checkdepends=%s\n' "${checkdepends[@]}"
            ''', 'bash', str(adapter), str(adapter_lib)], cwd=self.recipe, env=env, text=True, capture_output=True, timeout=LIMIT)

        expanded = expand('makedepends=(pkgconf cargo git)')
        self.assertEqual(expanded.returncode, 0, expanded.stderr)
        fields = expanded.stdout.splitlines()
        self.assertEqual(fields, ['depends=bluez-libs', 'depends=gcc-libs', 'makedepends=pkgconf',
                                  'makedepends=rust>=1.85', 'makedepends=git', 'checkdepends=dbus'])
        rust_requirement = fields[3].split('=', 1)[1]
        for changed in ("makedepends=(pkgconf 'cargo>=1.85' git)",
                        'makedepends=(pkgconf git)\nmakedepends_x86_64=(cargo)'):
            with self.subTest(upstream=changed):
                refused = expand(changed)
                self.assertNotEqual(refused.returncode, 0)
                self.assertIn('upstream cargo build dependency changed', refused.stderr)

        with self.subTest(check='pacman resolver'):
            if not shutil.which('pacman'):
                self.skipTest('pacman is not installed here')
            db = self.root / 'db'
            (db / 'local').mkdir(parents=True)
            (db / 'sync').mkdir()
            conf = self.root / 'pacman.conf'
            conf.write_text('[options]\nArchitecture = x86_64\nSigLevel = Never\n'
                            f'[extra]\nServer = {self.root.as_uri()}\n')
            pacman = ['pacman', '--config', str(conf), '--root', str(self.root), '--dbpath', str(db),
                      '--logfile', str(self.root / 'pacman.log'), '--noconfirm', '-Sp', '--print-format', '%n %v']

            def resolve(dependency):
                return subprocess.run(pacman + [dependency], env=env, text=True, capture_output=True, timeout=LIMIT)

            # The sync DB is enough for -Sp; no download, package install or live DB.
            def write_db(*packages):
                with tarfile.open(db / 'sync/extra.db', 'w:gz') as archive:
                    for name, version, provides in packages:
                        data = (f'%FILENAME%\n{name}-{version}-x86_64.pkg.tar.zst\n\n%NAME%\n{name}\n\n'
                                f'%VERSION%\n{version}\n\n%ARCH%\nx86_64\n\n%PROVIDES%\n{provides}\n\n').encode()
                        entry = tarfile.TarInfo(f'{name}-{version}/desc')
                        entry.size = len(data)
                        archive.addfile(entry, io.BytesIO(data))

            # rustup's own version is deliberately high: it doesn't version its provides.
            rustup = ('rustup', '2.0.0-1', 'cargo\nrust')
            write_db(rustup)
            old = resolve('cargo')
            self.assertEqual(old.returncode, 0, old.stderr)
            self.assertEqual(old.stdout.splitlines(), ['rustup 2.0.0-1'])
            refused = resolve(rust_requirement)
            self.assertNotEqual(refused.returncode, 0)
            self.assertIn(f'target not found: {rust_requirement}', refused.stderr)
            write_db(rustup, ('rust', '1.85.0-1', 'cargo'))
            selected = resolve(rust_requirement)
            self.assertEqual(selected.returncode, 0, selected.stderr)
            self.assertEqual(selected.stdout.splitlines(), ['rust 1.85.0-1'])

    def test_the_gate_takes_its_contracts_from_the_recipes_own_tests(self):
        """A tracked recipe's contract is its tools/test-NAME.sh, its update-smoke
        flag the one that test takes: a new recipe needs no gate edit, a name
        without a test is refused."""
        gate = m.SOURCE.with_name('local-package-gate')
        recipes = []
        for p in sorted((m.SOURCE.parents[1] / 'pkgbuilds').glob('*/upstream.json')):
            cfg = json.loads(p.read_text())
            name = p.parent.name
            if cfg.get('provider') == 'arch-gitlab' or name in (cfg.get('packages') or ()):
                self.assertTrue(isinstance(cfg.get('gate'), str) and cfg['gate'].startswith(name + '-'), name)
                recipes.append(name)
        self.assertIn('bluetui', recipes)
        self.assertIn('gamescope-session-locachy', recipes)
        for name in recipes:
            self.assertTrue((m.SOURCE.parents[1] / 'tools' / f'test-{name}.sh').is_file(), name)
        # unshare doubled: it records what the gate would have run it with.
        self.command('unshare', 'printf "unshare\\nsmoke_flag=%s\\n" "$smoke_flag" >"$TEST_ROOT/unshare.out"')
        source, root, out = (self.root / d for d in ('gate-source', 'gate-root', 'gate-out'))
        for d in (source / 'tools', root, out):
            d.mkdir(parents=True)
        env = dict(self.env, PATH=str(self.bin) + os.pathsep + os.environ['PATH'])
        def run(name):
            return subprocess.run(['bash', str(gate), name, str(root), str(source), str(out)],
                                  env=env, text=True, capture_output=True)
        refused = run('bluetui')
        self.assertEqual(refused.returncode, 1, refused.stdout + refused.stderr)
        self.assertIn('no test contract for bluetui (tools/test-bluetui.sh)', refused.stderr)
        for name, flag in (('bluetui', '--update-smoke'), ('plain', '')):
            (source / 'tools' / f'test-{name}.sh').write_text(
                '# usage: test-NAME.sh RESULT_DIRECTORY' + (' [--update-smoke]\n' if flag else '\n'))
            result = run(name)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn(f'smoke_flag={flag}\n', (self.root / 'unshare.out').read_text())
        self.assertEqual(run('../escape').returncode, 1)

    def test_labwc_regression_initializes_first_root_and_links_idle_protocol(self):
        gate_text = m.SOURCE.with_name('local-package-gate').read_text()
        self.assertNotIn('mount --rbind /sys', gate_text)
        opener = "        bash -euc '\\''\n"
        start = gate_text.index(opener) + len(opener)
        end = gate_text.index("\n        '\\''\n", start)
        inner = gate_text[start:end].replace("'\\''", "'")

        fake_root = self.root / 'gate-root'
        fake_src = self.root / 'gate-src'
        fake_result = self.root / 'gate-results'
        fake_result.mkdir(parents=True)
        (fake_src / 'link').mkdir(parents=True)
        (fake_src / 'base/rime').mkdir(parents=True)
        (fake_src / 'tools').mkdir(parents=True)
        shutil.copyfile(m.SOURCE.with_name('labwc-rc.xml'), fake_src / 'link/labwc-rc.xml')
        shutil.copyfile(m.SOURCE.parents[1] / 'rc.conf', fake_src / 'rc.conf')
        shutil.copyfile(m.SOURCE.parents[1] / 'base/rime/mode-labels.conf', fake_src / 'base/rime/mode-labels.conf')
        make_sh = fake_src / 'make.sh'
        make_sh.write_text('#!/bin/sh\necho "unexpected make.sh" >&2\nexit 99\n')
        make_sh.chmod(0o755)

        gate_log = self.root / 'gate-calls.log'
        build_check = fake_src / 'tools/build-check.sh'
        build_check.write_text(
            '#!/bin/sh\nset -eu\nout=$1\nmkdir -p "$out"\n'
            'printf "build-check %s\\n" "$out" >>"$TEST_GATE_LOG"\n'
            'printf "#!/bin/sh\\necho built-labwc-control\\n" >"$out/labwc-control"\n'
            'chmod 0755 "$out/labwc-control"\n'
            'printf "#!/bin/sh\\necho built-clipboard\\n" >"$out/clipboard"\n'
            'chmod 0755 "$out/clipboard"\n'
        )
        build_check.chmod(0o755)
        for name in ('test-clipboard.sh', 'test-clipboard-restricted.sh', 'test-clipboard-guard.sh',
                     'test-clipboard-cgroup.sh', 'test-snapping.sh', 'test-bar-corner.sh', 'test-drop-gate.sh'):
            script = fake_src / 'tools' / name
            script.write_text(
                '#!/bin/sh\nset -eu\n'
                'printf "%s %s labwc=%s clip=%s\\n" "$(basename "$0")" "$*" '
                '"${LOCACHY_TEST_LABWC:-}" "${LOCACHY_TEST_CLIPBOARD:-}" >>"$TEST_GATE_LOG"\n'
            )
            script.chmod(0o755)

        fake_labwc = fake_root / 'usr/bin/labwc'
        fake_labwc.parent.mkdir(parents=True)
        fake_labwc.write_text('#!/bin/sh\nexit 0\n')
        fake_labwc.chmod(0o755)

        # One pass, longest path first: a substituted scratch path is never
        # rewritten again, whatever directory the scratch parent lives in.
        mapping = {
            '/run/locachy-gate-source': str(fake_src),
            '/run/locachy-gate-results': str(fake_result),
            '/var/tmp/locachy-gate-build': str(fake_root / 'var/tmp/locachy-gate-build'),
            '/var/tmp/locachy-gate-clipboard': str(fake_root / 'var/tmp/locachy-gate-clipboard'),
            '/run/user': str(fake_root / 'run/user'),
            '/run/locachy': str(fake_root / 'run/locachy'),
            '/usr/local/lib/locachy': str(fake_root / 'usr/local/lib/locachy'),
            '/etc/locachy': str(fake_root / 'etc/locachy'),
            '/var/lib/locachy/rime': str(fake_root / 'var/lib/locachy/rime'),
            '/usr/local/share/locachy': str(fake_root / 'usr/local/share/locachy'),
            '/usr/bin/labwc': str(fake_labwc),
        }
        # Refuse to run the body while it names a host path the mapping misses:
        # an unmapped /etc, /run, /var or /usr path would be written for real.
        named = set(re.findall(r'(?<![\w$.-])/(?:etc|run|var|usr)/[^\s"\'();]*', inner))
        unmapped = sorted(p for p in named if not any(p == k or p.startswith(k + '/') for k in mapping))
        self.assertEqual(unmapped, [], 'local-package-gate body names host paths this test does not map')
        pattern = re.compile('|'.join(re.escape(k) for k in sorted(mapping, key=len, reverse=True)))
        inner = pattern.sub(lambda match: mapping[match.group(0)], inner)

        run_env = dict(os.environ, TEST_GATE_LOG=str(gate_log))
        res = subprocess.run(['bash', '-euc', inner], env=run_env, text=True, capture_output=True)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

        rc_xml = (fake_root / 'etc/locachy/labwc/rc.xml').read_text()
        self.assertIn('C-A-t', rc_xml)
        self.assertIn('W-Escape', rc_xml)
        self.assertIn('W-l', rc_xml)
        for placeholder in ('TERMINAL-KEY', 'HOME-KEY', 'LOCK-KEY', 'IME-KEY'):
            self.assertNotIn(placeholder, rc_xml)
        self.assertTrue((fake_root / 'etc/locachy/rc.conf').read_text().endswith('lock_after="0"\n'))
        self.assertEqual((fake_root / 'etc/locachy/monitors.conf').read_text(), '')
        self.assertTrue((fake_root / 'var/lib/locachy/rime').is_dir())
        self.assertEqual((fake_root / 'usr/local/share/locachy/ime-mode-labels.conf').read_text(),
                         (fake_src / 'base/rime/mode-labels.conf').read_text())
        installed_ctl = fake_root / 'usr/local/lib/locachy/labwc-control'
        self.assertTrue(installed_ctl.is_file())
        self.assertEqual(installed_ctl.stat().st_mode & 0o777, 0o755)
        self.assertIn('built-labwc-control', installed_ctl.read_text())
        self.assertTrue((fake_result / 'host-clients-build.log').is_file())

        logged = gate_log.read_text().splitlines()
        self.assertTrue(logged[0].startswith('build-check '), logged)
        self.assertEqual(len(logged), 9, logged)
        self.assertTrue(all(f'labwc={fake_labwc}' in line for line in logged[1:]), logged)
        receipt = json.loads((fake_result / 'gate.json').read_text())
        self.assertEqual(receipt['name'], 'labwc-locachy')
        self.assertEqual(receipt['id'], 'labwc-clipboard-corner-drop-v4')
        self.assertIs(receipt['passed'], True)

        # build-check builds labwc-control as make.sh does (make.sh --check),
        # linked with the base library, which has every protocol of base/protocols.
        tree = m.SOURCE.parents[1]
        self.assertIn('"$src/make.sh" --check "$out"', (tree / 'tools/build-check.sh').read_text())
        self.assertIn('-o "$lib/labwc-control" "$src/progs/labwc-control.c" $LIB', (tree / 'make.sh').read_text())
        self.assertIn('"$src"/base/protocols/*.xml', (tree / 'tools/base-library.sh').read_text())
        for protocol in ('wlr-output-power-management-unstable-v1', 'ext-idle-notify-v1'):
            self.assertTrue((tree / 'base/protocols' / f'{protocol}.xml').is_file(), protocol)

    def sealed_validation_fixture(self):
        """Run the actual wrapper, seal checks and proof writer with a fake installed root."""
        self.env.pop('LOCACHY_BUILD_STAGE')
        plan = self.root / 'plan'
        self.name = 'labwc-locachy'
        self.smoke_id = 'labwc-locachy-update-smoke-v1'
        self.regression_id = 'labwc-clipboard-corner-drop-v4'
        self.prepared = plan / 'prepared' / self.name
        self.prepared.mkdir(parents=True)
        self.proof = self.prepared / 'result.json'
        source = plan / 'test-source'
        (source / 'link').mkdir(parents=True)
        transaction = source / 'link/locachy_transaction.py'
        siblings = ('locachy_transaction.py', 'locachy_config.py', 'locachy_sys.py', 'locachy_stack.py', 'locachy_upstream.py')
        for sibling in siblings:
            shutil.copyfile(m.SOURCE.with_name(sibling), source / 'link' / sibling)
        # Start without the copied helpers on sys.path; the module adds its siblings.
        self.enterContext(mock.patch.object(sys, 'path', sys.path.copy()))
        self.enterContext(mock.patch.dict(sys.modules))
        tx = runpy.run_path(str(transaction))
        for directory in ('base', 'init', 'progs', 'tools'):
            (source / directory).mkdir()
        for file in ('rc.conf', 'packages'):
            (source / file).touch()
        gate = source / 'link/local-package-gate'
        gate.write_text('set -eu\n'
                        'printf "gate %s %s\\n" "$1" "${5:-update-smoke}" >>"$TEST_LOG"\n'
                        'id=$TEST_SMOKE_ID\n'
                        'if [ "${5:-}" = --regression ]; then id=$TEST_REGRESSION_ID; fi\n'
                        'if [ "${TEST_GATE_MISSING:-0}" = 0 ]; then\n'
                        '    printf "{\\"name\\":\\"%s\\",\\"id\\":\\"%s\\",\\"passed\\":%s}\\n" '
                        '"$1" "${TEST_GATE_ID:-$id}" "${TEST_GATE_PASSED:-true}" >"$4/gate.json"\n'
                        'fi\n'
                        'exit "${TEST_GATE_STATUS:-0}"\n')
        self.env.update(TEST_SMOKE_ID=self.smoke_id, TEST_REGRESSION_ID=self.regression_id)
        (plan / 'sync').mkdir()
        (plan / 'pacman.conf').touch()
        recipe_hash = tx['tree_hash'](self.recipe)
        data = {'version': 1, 'host_sha256': hashlib.sha256(b'base 1\n').hexdigest(),
                'sync_sha256': tx['tree_hash'](plan / 'sync'),
                'config_sha256': tx['file_hash'](plan / 'pacman.conf'),
                'recipes': {self.name: {'recipe_sha256': recipe_hash, 'baseline_sha256': recipe_hash,
                            'recipe_dir': str(self.recipe), 'baseline_dir': str(self.recipe),
                            'candidate': {'gate': self.smoke_id, 'package_version': '1-1'}}},
                'test_source': {'snapshot': str(source), 'original': str(source),
                                'sha256': tx['test_source_hash'](source)}}
        (plan / 'plan.json').write_text(json.dumps(data))
        self.plan_sha = tx['file_hash'](plan / 'plan.json')
        artifact = self.prepared / f'{self.name}-1-1-x86_64.pkg.tar.zst'
        artifact.write_text('sealed candidate')
        base = self.root / 'base-manifest'
        base.write_text('base 1\n')
        (self.prepared / 'build.json').write_text(json.dumps({
            'name': self.name, 'artifact': str(artifact), 'sha256': tx['file_hash'](artifact),
            'source_host_sha256': data['host_sha256'], 'recipe_sha256': recipe_hash,
            'target_base_sha256': tx['file_hash'](base), 'version': '1-1', 'record': {}}))
        installed_helper = self.root / 'helper'
        installed_helper.mkdir()
        for sibling in siblings:
            shutil.copyfile(source / 'link' / sibling, installed_helper / sibling)
        self.script.write_text(self.script.read_text().replace('/run/netns/locachy-net',
                                                               str(self.root / 'no-netns'))
                               .replace("sys.path.insert(0, '/usr/local/lib/locachy')",
                                        f"sys.path.insert(0, {str(installed_helper)!r})")
                               .replace('/usr/local/lib/locachy/locachy_transaction.py',
                                        str(installed_helper / 'locachy_transaction.py')))
        self.command('getent', ':')
        self.command('modprobe', ':')
        self.command('mount', 'printf "mount %s\\n" "$*" >>"$TEST_LOG"')
        self.command('unshare', 'while [ "${1#--}" != "$1" ]; do '
                     'if [ "$1" = --propagation ]; then shift 2; else shift; fi; done; exec "$@"')
        self.command('setpriv', 'while [ "$1" != -- ]; do shift; done; shift; exec "$@"')
        # The chroot stage is a double: it writes the base manifest where the stage
        # binds its sealed directory, unless the stage starts from a batch's base.
        self.command('chroot', 'root=$1; shift; ready=; '
                     'if [ "$1" = env ]; then '
                     '    shift 2; while [ "${1#*=}" != "$1" ]; do '
                     '        [ "$1" != LOCACHY_BUILD_BASE_READY=1 ] || ready=1; shift; done; '
                     'fi; '
                     'case "$1:${2:-}" in '
                     '/usr/local/bin/locachy-build:--validate-prepared|/usr/local/bin/locachy-build:--prepare-base) '
                     'printf "stage %s ready=%s\\n" "$2" "$ready" >>"$TEST_LOG"; '
                     '[ -n "$ready" ] || printf "base 1\\n" >"$root/../sealed/target-base-packages.txt" ;; '
                     'pacman:-U) printf "install %s\\n" "$*" >>"$TEST_LOG" ;; '
                     'pacman:-Q) printf "base 1\\nlabwc-locachy 1-1\\n" ;; '
                     'pacman:-Qlq) printf "check-elf %s\\n" "$3" >>"$TEST_LOG" ;; '
                     'ldconfig:-X) printf "ldconfig %s\\n" "$*" >>"$TEST_LOG" ;; '
                     '*) exit 99 ;; esac')
        self.env['TEST_HOST_VERSION'] = '1'
        self.command('pacman', '[ "$*" = -Q ] || exit 99; printf "base %s\\n" "${TEST_HOST_VERSION:-1}"')
        self.command('python3', 'exec "$TEST_PYTHON" "$@"')
        self.command('pacman-conf', '[ "$1:$3" = --config:CacheDir ] || exit 99; echo /var/cache/pacman/pkg/')
        # Mounts are logged no-ops; keep mount_build_overlay so overlay options are observed,
        # then give the scratch overlay the directories it would have inherited.
        stage_root = '    mount_build_overlay "$lower" "$run"\n'
        text = self.script.read_text()
        self.assertIn(stage_root, text)
        self.script.write_text(text.replace(
            stage_root, stage_root + '    mkdir -p "$root/dev" "$root/etc" "$root/usr/local/bin"\n'))
        self.script.chmod(0o755)  # The outer wrapper execs itself for its namespace stage.
        return plan, data, tx

    def run_validation(self, mode, plan, **env):
        command = ["bash", str(self.script), mode, str(plan)]
        if mode == '--regress-prepared':
            command.append(env.pop('TEST_PLAN_SHA', self.plan_sha))
        return subprocess.run(command, env=dict(self.env, **env),
                              capture_output=True, text=True, timeout=LIMIT)

    def test_build_root_never_runs_the_hosts_own_pacman_hooks(self):
        """Every build root hides both etc/pacman.d/hooks and usr/share/libalpm/hooks:
        a build's own pacman must not take the host's package domain, rebuild the
        host, or execute package ALPM hooks as chroot root."""
        self.sealed_validation_fixture()
        self.command('chroot', 'printf "chroot %s\\n" "$*" >>"$TEST_LOG"')
        run = subprocess.run(['bash', str(self.script), '--run', 'true'], env=self.env,
                             capture_output=True, text=True, timeout=LIMIT)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        calls = self.log.read_text().splitlines()
        root = self.bdir / 'run/root'
        hidden = f'mount -t tmpfs -o mode=0755,nosuid,nodev,noexec tmpfs {root}/etc/pacman.d/hooks'
        alpm_hidden = f'mount -t tmpfs -o mode=0755,nosuid,nodev,noexec tmpfs {root}/usr/share/libalpm/hooks'
        self.assertIn(hidden, calls)
        self.assertIn(alpm_hidden, calls)
        self.assertLess(calls.index(hidden), next(i for i, c in enumerate(calls) if c.startswith('chroot ')))
        self.assertLess(calls.index(alpm_hidden), next(i for i, c in enumerate(calls) if c.startswith('chroot ')))

    def test_one_base_stage_then_every_stage_on_its_read_only_view(self):
        """The real wrapper as a batch's workers run it. --prepare-base: its root
        over /, the host package cache writable, no build user's home, the pinned
        recipes frozen for it, its manifests sealed; then its read-only view
        mounted (never in PID 1's mount namespace) and its run kept. A later
        stage: its root on that view (overlayfs refuses lowerdir=UPPER:/, UPPER
        below /), the base's manifests copied in, no base of its own, the proofs
        published from them. A pooled worker: its home an overlay on the
        persistent one, the host package cache read-only."""
        plan, data, tx = self.sealed_validation_fixture()
        batch = self.root.resolve() / 'batch'
        batch.mkdir()
        base, contracts = batch / 'base', batch / 'contracts'
        pid1 = self.root / 'pid1-mount-namespace'
        pid1.touch()
        text = self.script.read_text()
        self.assertIn('/proc/1/ns/mnt', text)
        self.script.write_text(text.replace('/proc/1/ns/mnt', str(pid1)))
        self.command('mountpoint', 'printf "mountpoint %s\\n" "$*" >>"$TEST_LOG"')
        worker = dict(self.env, LOCACHY_BUILD_STAGE='batch-worker', LOCACHY_BUILD_PRIVATE_HOME='',
                      LOCACHY_BUILD_REPO_ONLY='0')

        def stage(action, run, **env):
            self.log.unlink(missing_ok=True)
            result = subprocess.run(['bash', str(self.script), action, str(plan)],
                                    env=dict(worker, LOCACHY_BUILD_RUN=str(run), **env),
                                    capture_output=True, text=True, timeout=LIMIT)
            return result, (self.log.read_text().splitlines() if self.log.exists() else [])

        def overlay(lower, run, option=''):
            return (f'mount -t overlay overlay -o {option}lowerdir={lower},upperdir={run}/upper,'
                    f'workdir={run}/work,userxattr {run}/root')

        result, calls = stage('--prepare-base', base)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(overlay('/', base), calls)
        self.assertIn('stage --prepare-base ready=', calls)
        self.assertIn(f'mount --bind -o ro {base}/recipes {base}/root/run/locachy-base-recipes', calls)
        self.assertIn(f'mount --bind /var/cache/pacman/pkg {base}/root/var/cache/pacman/pkg', calls)
        self.assertEqual([c for c in calls if c.endswith(f'{base}/root{self.home}')], [])
        self.assertEqual(calls[-1], overlay('/', base, 'ro,'))
        self.assertEqual((base / 'sealed/target-base-packages.txt').read_text(), 'base 1\n')
        self.assertEqual((base / 'recipes' / self.name / 'PKGBUILD').read_bytes(), (self.recipe / 'PKGBUILD').read_bytes())
        self.assertEqual([c for c in calls if c.startswith(('gate ', 'install '))], [])

        (base / 'sealed/pruned-unmanaged.txt').write_text('stale-compat 5.4-1\n')
        result, calls = stage('--validate-prepared', contracts, LOCACHY_BUILD_BASE=str(base))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn('all prepared outputs tested together', result.stdout)
        self.assertIn(f'mountpoint -q {base}/root', calls)
        self.assertIn(overlay(f'{base}/root', contracts), calls)
        self.assertEqual([c for c in calls if 'lowerdir=/,' in c], [])
        self.assertIn('stage --validate-prepared ready=1', calls)
        self.assertIn(f'mount --bind /var/cache/pacman/pkg {contracts}/root/var/cache/pacman/pkg', calls)
        proof = tx['prepared_result'](plan, self.name, data)
        self.assertEqual((self.prepared / 'target-base-packages.txt').read_text(), 'base 1\n')
        pruned = self.prepared / 'pruned-unmanaged.txt'
        self.assertEqual(pruned.read_text(), 'stale-compat 5.4-1\n')
        self.assertEqual(proof['pruned_unmanaged_sha256'], tx['file_hash'](pruned))
        self.assertFalse(contracts.exists())
        self.assertTrue((base / 'sealed/target-base-packages.txt').is_file())

        # A pooled worker's home and package cache (the contract stage stands in: the wrapper is the same).
        result, calls = stage('--validate-prepared', contracts, LOCACHY_BUILD_BASE=str(base),
                              LOCACHY_BUILD_PRIVATE_HOME='1', LOCACHY_BUILD_REPO_ONLY='1')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(overlay(self.home, contracts / 'home'), calls)
        self.assertIn(f'mount --bind {contracts}/home/root {contracts}/root{self.home}', calls)
        self.assertIn(f'mount --bind -o ro /var/cache/pacman/pkg {contracts}/root/var/cache/pacman/pkg', calls)

        for env, reason in (({'LOCACHY_BUILD_REPO_ONLY': '1'}, "a pooled worker needs its batch's base"),
                            ({'LOCACHY_BUILD_BASE': str(batch / 'elsewhere')}, 'must be the mounted base of this batch')):
            with self.subTest(env=env):
                result, calls = stage('--validate-prepared', contracts, **env)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(reason, result.stderr)
                self.assertEqual(calls, [])
        self.command('mountpoint', 'exit 1')
        result, calls = stage('--validate-prepared', contracts, LOCACHY_BUILD_BASE=str(base))
        self.assertIn('must be the mounted base of this batch', result.stderr)
        self.script.write_text(self.script.read_text().replace(str(pid1), '/proc/self/ns/mnt'))
        result, calls = stage('--prepare-base', base)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("--prepare-base needs the batch's own mount namespace", result.stderr)
        self.assertNotIn(overlay('/', base, 'ro,'), calls)

    def test_the_pinned_directory_may_end_in_a_slash_and_is_never_empty(self):
        """A person types it (--regress-prepared), completed by the shell."""
        plan, _data, _tx = self.sealed_validation_fixture()
        run = self.run_validation('--regress-prepared', f'{plan}/')
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertEqual(len(list(plan.glob('regression.*'))), 1)
        link = plan.with_name('link')
        link.symlink_to(plan)
        for args, reason in ((('--prepare-batch', '', self.plan_sha), 'needs a pinned update directory'),
                             (('--regress-prepared', '/', self.plan_sha), 'absolute canonical pinned directory'),
                             (('--prepare', str(link), '--aur', self.name), 'absolute canonical pinned directory')):
            with self.subTest(args=args):
                self.log.unlink(missing_ok=True)
                refused = subprocess.run(['bash', str(self.script), *args], env=self.env,
                                         capture_output=True, text=True, timeout=LIMIT)
                self.assertEqual(refused.returncode, 1, refused.stdout + refused.stderr)
                self.assertIn(reason, refused.stderr)
                self.assertFalse(self.log.exists())

    def test_developer_regression_keeps_separate_logs_and_never_publishes_update_proof(self):
        plan, data, tx = self.sealed_validation_fixture()
        notice = self.bdir / 'untrusted-keys'
        notice.write_bytes(b'unchanged source-key notification\n')
        run = self.run_validation('--regress-prepared', plan)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertEqual(notice.read_bytes(), b'unchanged source-key notification\n')
        self.assertIn('developer regression logs:', run.stdout)
        [logs] = plan.glob('regression.*')
        self.assertEqual(json.loads((logs / self.name / 'gate.json').read_text())['id'], self.regression_id)
        self.assertFalse(self.proof.exists())
        self.assertIsNone(tx['reusable_results'](plan, data))

        run = self.run_validation('--validate-prepared', plan)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn('all prepared outputs tested together', run.stdout)
        calls = self.log.read_text()
        self.assertIn(f'mount -t overlay overlay -o lowerdir=/,upperdir={self.bdir}/run/upper,'
                      f'workdir={self.bdir}/run/work,userxattr {self.bdir}/run/root', calls)
        self.assertIn(f'mount -o rbind,ro=recursive /sys {self.bdir}/run/root/sys', calls)
        self.assertNotIn('mount -t sysfs', calls)
        self.assertIn(f'install pacman -U --noscriptlet --noconfirm --ask 4 --assume-installed initramfs --asdeps '
                      f'/run/locachy-sealed/{self.name}-1-1-x86_64.pkg.tar.zst', calls)
        proof = tx['prepared_result'](plan, self.name, data)
        self.assertEqual(proof['tests']['id'], self.smoke_id)
        self.assertEqual(proof['tests']['artifacts'], {self.name: proof['sha256']})
        self.assertEqual([line for line in calls.splitlines() if line.startswith('gate ')],
                         [f'gate {self.name} --regression', f'gate {self.name} update-smoke'])

        original = self.proof.read_bytes()
        run = self.run_validation('--regress-prepared', plan, TEST_GATE_STATUS='7')
        self.assertNotEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn('developer regression failed', run.stderr)
        self.assertEqual(self.proof.read_bytes(), original)
        self.assertEqual(len(list(plan.glob('regression.*'))), 2)

    def test_regression_refuses_stale_inputs_before_testing(self):
        plan, _, _ = self.sealed_validation_fixture()
        for env, reason in (({'TEST_PLAN_SHA': '0' * 64}, 'update plan lock changed'),
                            ({'TEST_HOST_VERSION': '2'}, 'host packages changed')):
            with self.subTest(env=env):
                run = self.run_validation('--regress-prepared', plan, **env)
                self.assertNotEqual(run.returncode, 0)
                self.assertIn(reason, run.stderr)
                self.assertFalse(self.log.exists())
        source = plan / 'test-source/link/local-package-gate'
        with source.open('a') as gate:
            gate.write('\n# Changed since Check.\n')
        run = self.run_validation('--regress-prepared', plan)
        self.assertNotEqual(run.returncode, 0)
        self.assertIn('trusted test sources changed', run.stderr)
        self.assertFalse(self.log.exists())
        self.assertFalse(list(plan.glob('regression.*')))

    def test_failed_smoke_does_not_publish_update_proof_even_with_passing_receipt(self):
        plan, data, tx = self.sealed_validation_fixture()
        run = self.run_validation('--validate-prepared', plan, TEST_GATE_STATUS='7')
        self.assertNotEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn('update smoke failed', run.stderr)
        failed = plan / 'failed/contracts'
        [attempt] = failed.glob('attempt.*')
        receipt = attempt / self.name / 'gate.json'
        self.assertIs(json.loads(receipt.read_text())['passed'], True)
        self.assertFalse(self.proof.exists())
        self.assertIsNone(tx['reusable_results'](plan, data))

        retry = self.run_validation('--validate-prepared', plan, TEST_GATE_STATUS='7', TEST_GATE_MISSING='1')
        self.assertNotEqual(retry.returncode, 0, retry.stdout + retry.stderr)
        [latest] = set(failed.glob('attempt.*')) - {attempt}
        self.assertIn(f'failed update smoke logs: {latest}', retry.stderr)
        self.assertTrue((latest / self.name / 'runner.log').is_file())
        self.assertFalse((latest / self.name / 'gate.json').exists())
        self.assertTrue(receipt.is_file())
        self.assertIsNone(tx['reusable_results'](plan, data))

    def test_git_recipe_smoke_validation_passes_without_pinned_package_version(self):
        plan, data, tx = self.sealed_validation_fixture()
        data['recipes'][self.name]['candidate'] = {'provider': 'git', 'gate': self.smoke_id,
                                                   'candidate_id': 'a' * 64}
        (plan / 'plan.json').write_text(json.dumps(data))
        run = self.run_validation('--validate-prepared', plan)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        proof = tx['prepared_result'](plan, self.name, data)
        self.assertEqual(proof['tests']['id'], self.smoke_id)
        self.assertEqual(proof['version'], '1-1')
        self.assertIsNotNone(tx['reusable_results'](plan, data))
        # Wrong gate proof still fails closed even for git recipes.
        wrong = dict(data)
        wrong['recipes'] = {self.name: dict(data['recipes'][self.name],
                                            candidate={'provider': 'git', 'gate': 'other-gate-v1',
                                                       'candidate_id': 'a' * 64})}
        with self.assertRaisesRegex(tx['TransactionError'], 'required artifact gate'):
            tx['prepared_result'](plan, self.name, wrong)

    def test_tampered_sealed_artifact_fails_validation_before_install_or_gate(self):
        plan, data, tx = self.sealed_validation_fixture()
        archive = self.prepared / f'{self.name}-1-1-x86_64.pkg.tar.zst'
        sealed_bytes = archive.read_bytes()
        archive.write_text('tampered candidate')
        run = self.run_validation('--validate-prepared', plan)
        self.assertEqual(run.returncode, 1, run.stdout + run.stderr)
        self.assertIn(f'{self.name}: candidate artifact hash changed', run.stderr)
        archive.unlink()
        target = archive.with_suffix('.target')
        target.write_bytes(sealed_bytes)
        archive.symlink_to(target)
        run = self.run_validation('--validate-prepared', plan)
        self.assertNotEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn(archive.name, run.stderr)
        calls = self.log.read_text() if self.log.exists() else ''
        self.assertNotIn('install pacman -U', calls)
        self.assertNotIn('gate ', calls)
        self.assertFalse(self.proof.exists())
        self.assertIsNone(tx['reusable_results'](plan, data))

    def test_missing_build_evidence_fails_before_any_gate(self):
        plan, data, tx = self.sealed_validation_fixture()
        (self.prepared / 'build.json').unlink()
        run = self.run_validation('--validate-prepared', plan)
        self.assertNotEqual(run.returncode, 0, run.stdout + run.stderr)
        self.assertIn('build.json', run.stderr)
        calls = self.log.read_text() if self.log.exists() else ''
        self.assertNotIn('install pacman -U', calls)
        self.assertNotIn('gate ', calls)
        self.assertIsNone(tx['reusable_results'](plan, data))

    def test_zero_exit_without_matching_passed_smoke_proof_fails_validation(self):
        plan, data, tx = self.sealed_validation_fixture()
        for settings, reason in (({'TEST_GATE_MISSING': '1'}, 'No such file or directory'),
                                 ({'TEST_GATE_PASSED': 'false'}, 'passed=False'),
                                 ({'TEST_GATE_ID': self.regression_id}, f'id={self.regression_id!r}')):
            with self.subTest(settings=settings):
                run = self.run_validation('--validate-prepared', plan, **settings)
                self.assertNotEqual(run.returncode, 0, run.stdout + run.stderr)
                self.assertIn(reason, run.stderr)
                self.assertFalse(self.proof.exists())
                self.assertIsNone(tx['reusable_results'](plan, data))

    def test_every_build_uses_same_base_and_keeps_distro_library(self):
        plan = self.root / 'plan'
        plan.mkdir()
        recipes = {'labwc-locachy': {'candidate': {'upstream_package': 'labwc', 'package_version': '1:2-1'}},
                   'libinput-tools': {'candidate': {'upstream_package': 'libinput-tools', 'package_version': '1:3-1'}}}
        (plan / 'plan.json').write_text(json.dumps({'recipes': recipes}))
        self.env['LOCACHY_BUILD_PREPARE'] = str(plan)
        self.command('pacman', 'echo "pacman $*" >>"$TEST_LOG"; '
                     'case "$1:${2:-}" in -T:*) shift; s=0; for d; do [ "$d" = installed ] || { echo "$d"; s=127; }; done; exit $s ;; '
                     '-Sp:aur-tool) exit 1 ;; -Qq:) printf "labwc-locachy\\nlibinput-tools\\nlabwc\\n" ;; '
                     '-Q:) echo "base 1" ;; *) exit 0 ;; esac')
        result = self.run_stage()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.log.read_text()
        self.assertIn('pacman -Rdd --noscriptlet --noconfirm labwc-locachy libinput-tools labwc', calls)
        self.assertNotIn('libinput-tools labwc libinput', calls)
        self.assertIn('--ignore labwc-locachy,libinput-tools', calls)
        self.assertIn('--assume-installed libinput-tools=1:3-1', calls)
        self.assertNotIn('pacman -U', calls)

    def test_provider_alias_is_not_removed_as_an_installed_identity(self):
        plan = self.root / 'plan'
        plan.mkdir()
        (plan / 'plan.json').write_text(json.dumps({'recipes': {
            'labwc-locachy': {'candidate': {'upstream_package': 'labwc', 'package_version': '1:2-1'}}}}))
        self.env['LOCACHY_BUILD_PREPARE'] = str(plan)
        self.command('pacman', 'echo "pacman $*" >>"$TEST_LOG"; '
                     'case "$1:${2:-}" in -T:*) shift; s=0; for d; do [ "$d" = installed ] || { echo "$d"; s=127; }; done; exit $s ;; '
                     '-Sp:aur-tool) exit 1 ;; -Qq:*) echo labwc-locachy ;; -Q:) echo "base 1" ;; *) exit 0 ;; esac')
        result = self.run_stage()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        removal = [s for s in self.log.read_text().splitlines() if s.startswith('pacman -Rdd')]
        self.assertEqual(removal, ['pacman -Rdd --noscriptlet --noconfirm labwc-locachy'])

    def test_prepared_aur_removes_blocking_aur_package_and_uses_full_job_budget(self):
        plan = self.root / 'plan'
        (plan / 'prepared/example').mkdir(parents=True)
        local_art = plan / 'prepared/example/example-1-1-x86_64.pkg.tar.zst'
        local_art.write_text('sealed local')
        (plan / 'prepared/example/build.json').write_text(json.dumps({
            'name': 'example', 'artifact': str(local_art), 'sha256': hashlib.sha256(local_art.read_bytes()).hexdigest(),
            'recipe_sha256': 'recipe', 'source_host_sha256': 'host',
            'target_base_sha256': hashlib.sha256(b'libjxl 0.13.0-1.1\n').hexdigest(),
        }))
        (plan / 'plan.json').write_text(json.dumps({
            'host_sha256': 'host', 'recipes': {'example': {'recipe_sha256': 'recipe',
                                                          'candidate': {'package_version': '1-1'}}},
            'aur': {'python-dlib': {
                'installed_version': '20.1-1', 'target_version': '20.1-1',
                'reason': 'rebuilt for libjxl (0.13.0-1.1) (libjxl.so=0.12-64)',
                'provides': ['dlib=20.1-1'],
            }},
        }))
        self.env['LOCACHY_BUILD_PREPARE'] = str(plan)
        self.env['LOCACHY_BUILD_JOBS'] = '6'
        # The scratch builder must find its source-tree helpers just as the real one does.
        for sibling in ('locachy_aur.py', 'locachy_rc.sh', 'locachy_transaction.py', 'locachy_config.py', 'locachy_sys.py', 'locachy_upstream.py'):
            shutil.copyfile(m.SOURCE.with_name(sibling), self.script.with_name(sibling))
        self.script.write_text(self.script.read_text()
                               .replace('/run/locachy-makepkg.conf', str(self.root / 'makepkg.conf'))
                               .replace('patches=/usr/local/src/locachy/aur-patches',
                                        f'patches={self.root / "patches"}'))
        self.command('pacman', 'echo "pacman $*" >>"$TEST_LOG"; '
                     'case "$1:${2:-}" in -Qq:) printf "example\\npython-dlib\\n" ;; '
                     '-Q:) echo "libjxl 0.13.0-1.1" ;; *) exit 0 ;; esac')
        self.command('pikaur', 'echo "pikaur $*" >>"$TEST_LOG"; '
                     'mkdir -p "$TEST_HOME/.cache/pikaur/pkg"; '
                     'printf rebuilt >"$TEST_HOME/.cache/pikaur/pkg/python-dlib-20.1-1-x86_64.pkg.tar.zst"')
        result = subprocess.run(['bash', str(self.script), '--aur', 'python-dlib'],
                                env=self.env, text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.log.read_text()
        self.assertIn('pacman -Rdd --noscriptlet --noconfirm example python-dlib', calls)
        self.assertIn('--ignore example,python-dlib', calls)
        self.assertRegex(result.stdout, r'(?s)python-dlib: aur build start \d+\.\d+\n.*python-dlib: aur build end \d+\.\d+\n')
        self.assertIn('--assume-installed python-dlib=20.1-1', calls)
        self.assertIn('--assume-installed dlib=20.1-1', calls)
        self.assertIn(f'pacman -U --noscriptlet --noconfirm --ask 4 --assume-installed initramfs --asdeps {local_art}', calls)
        self.assertIn('--rebuild', calls)
        self.assertIn(f'--makepkg-config {self.root / "makepkg.conf"}', calls)
        cfg = (self.root / 'makepkg.conf').read_text()
        self.assertIn('export MAKEFLAGS=-j6', cfg)
        self.assertIn('export CMAKE_BUILD_PARALLEL_LEVEL=6', cfg)
        self.assertIn('export MESON_NUM_PROCESSES=6', cfg)
        self.assertIn('export CARGO_BUILD_JOBS=6', cfg)
        self.assertTrue((self.handover / 'python-dlib-20.1-1-x86_64.pkg.tar.zst').is_file())

    def test_prepared_aur_builds_via_makepkg_when_helper_removed_for_rebuild(self):
        plan = self.root / 'plan'
        plan.mkdir()
        (plan / 'plan.json').write_text(json.dumps({
            'host_sha256': 'host', 'recipes': {},
            'aur': {'pikaur': {
                'installed_version': '1.34-1', 'target_version': '1.34-1',
                'reason': 'rebuild for python 3.14', 'provides': [],
            }},
        }))
        self.env['LOCACHY_BUILD_PREPARE'] = str(plan)
        self.env['LOCACHY_BUILD_JOBS'] = '4'
        for sibling in ('locachy_aur.py', 'locachy_rc.sh', 'locachy_transaction.py', 'locachy_config.py', 'locachy_sys.py', 'locachy_upstream.py'):
            shutil.copyfile(m.SOURCE.with_name(sibling), self.script.with_name(sibling))
        self.script.write_text(self.script.read_text()
                               .replace('/run/locachy-makepkg.conf', str(self.root / 'makepkg.conf'))
                               .replace('patches=/usr/local/src/locachy/aur-patches',
                                        f'patches={self.root / "patches"}'))
        (self.bin / 'pikaur').unlink(missing_ok=True)
        self.command('pacman', 'echo "pacman $*" >>"$TEST_LOG"; '
                     'case "$1:${2:-}" in -Qq:) printf "pikaur\\n" ;; '
                     '-Q:) echo "python 3.14.0-1" ;; -T:*) exit 0 ;; *) exit 0 ;; esac')
        self.command('git', 'echo "git $*" >>"$TEST_LOG"; for d; do :; done; mkdir -p "$d"')
        self.command('makepkg',
                     'echo "makepkg $*" >>"$TEST_LOG"; '
                     'if [ "${1:-}" = --printsrcinfo ]; then '
                     '  printf "pkgbase = pikaur\\npkgname = pikaur\\n\\tdepends = pyalpm\\n"; '
                     'else printf py314 >"$PKGDEST/pikaur-1.34-1-any.pkg.tar.zst"; fi')
        result = subprocess.run(['bash', str(self.script), '--aur', 'pikaur'],
                                env=self.env, text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.log.read_text()
        self.assertIn('pacman -Rdd --noscriptlet --noconfirm pikaur', calls)
        self.assertIn(f'makepkg -f --noconfirm --nocheck --config {self.root / "makepkg.conf"}', calls)
        self.assertTrue((self.handover / 'pikaur-1.34-1-any.pkg.tar.zst').is_file())

    def test_prepared_patched_aur_bootstraps_broken_helper_without_leaking_artifact(self):
        plan = self.root / 'plan'
        plan.mkdir()
        patches = self.root / 'patches'
        patches.mkdir()
        patch = patches / 'patched-pkg.sed'
        patch.write_text('s/old/new/\n')
        (plan / 'plan.json').write_text(json.dumps({
            'host_sha256': 'host', 'recipes': {},
            'aur': {'patched-pkg': {
                'installed_version': '1-1', 'target_version': '1-1',
                'reason': 'rebuild for python 3.14', 'provides': [],
                'patch_path': str(patch),
                'patch_sha256': hashlib.sha256(patch.read_bytes()).hexdigest(),
            }},
        }))
        self.env['LOCACHY_BUILD_PREPARE'] = str(plan)
        self.env['LOCACHY_BUILD_JOBS'] = '4'
        for sibling in ('locachy_aur.py', 'locachy_rc.sh', 'locachy_transaction.py', 'locachy_config.py', 'locachy_sys.py', 'locachy_upstream.py'):
            shutil.copyfile(m.SOURCE.with_name(sibling), self.script.with_name(sibling))
        self.script.write_text(self.script.read_text()
                               .replace('/run/locachy-makepkg.conf', str(self.root / 'makepkg.conf'))
                               .replace('patches=/usr/local/src/locachy/aur-patches', f'patches={patches}'))
        helper_fixed = self.root / 'helper-fixed'
        self.env['TEST_HELPER_FIXED'] = str(helper_fixed)
        self.env['TEST_AUR_PATCHED_ASKED'] = 'patched-pkg patched-pkg\\n'
        self.command('pacman',
                     'echo "pacman $*" >>"$TEST_LOG"; '
                     'case "$1:${2:-}" in -Qq:) printf "patched-pkg\\n" ;; '
                     '-Q:) echo "python 3.14.0-1" ;; -T:*) exit 0 ;; '
                     '-U:*) case "$*" in *pikaur-*.pkg.tar.zst*) touch "$TEST_HELPER_FIXED" ;; esac; exit 0 ;; '
                     '*) exit 0 ;; esac')
        self.command('git', 'echo "git $*" >>"$TEST_LOG"; for d; do :; done; mkdir -p "$d"')
        self.command('makepkg',
                     'echo "makepkg $*" >>"$TEST_LOG"; '
                     'if [ "${1:-}" = --printsrcinfo ]; then '
                     '  printf "pkgbase = pikaur\\npkgname = pikaur\\n\\tdepends = pyalpm\\n"; '
                     'else printf helper >"$PKGDEST/pikaur-1.34-1-any.pkg.tar.zst"; fi')
        self.command('pikaur',
                     'echo "pikaur $*" >>"$TEST_LOG"; '
                     'test -f "$TEST_HELPER_FIXED" || { echo "ModuleNotFoundError: pikaur" >&2; exit 1; }; '
                     'if [ "${1:-}" = -G ]; then mkdir -p patched-pkg && printf "old\\n" >patched-pkg/PKGBUILD; '
                     'elif [ "${1:-}" = -P ]; then mkdir -p "$TEST_HOME/.cache/pikaur/pkg" && '
                     '  printf patched >"$TEST_HOME/.cache/pikaur/pkg/patched-pkg-1-1-x86_64.pkg.tar.zst"; fi')
        self.command('python3',
                     'case "$*" in '
                     '*"locachy_aur.py patched"*" asked "*) printf "$TEST_AUR_PATCHED_ASKED" ; exit 0 ;; '
                     '*"locachy_aur.py patched"*" deps "*) exit 0 ;; '
                     '*"locachy_aur.py resolve-deps"*) exit 0 ;; '
                     '*"locachy_aur.py keys"*) exit 0 ;; '
                     '*) exec "$TEST_PYTHON" "$@" ;; esac')
        self.env['TEST_PYTHON'] = sys.executable
        result = subprocess.run(['bash', str(self.script), '--aur', 'patched-pkg'],
                                env=self.env, text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.log.read_text()
        self.assertIn('git clone -q --depth=1 -- https://aur.archlinux.org/pikaur.git', calls)
        self.assertIn('pacman -U --noscriptlet --noconfirm --asdeps', calls)
        self.assertIn('pikaur -P -w --noedit --noconfirm', calls)
        self.assertTrue((self.handover / 'patched-pkg-1-1-x86_64.pkg.tar.zst').is_file())
        self.assertFalse((self.handover / 'pikaur-1.34-1-any.pkg.tar.zst').exists())

    def test_prepare_base_prunes_unmanaged_packages_and_records_manifest(self):
        """With keep_roots in plan.json, prepare_base records live deps of
        temporarily removed local packages, prunes unmanaged drift packages
        after pacman -Su, and writes pruned-unmanaged.txt before target-base-packages.txt.
        A kernel may come back over its module tree kept on the host, which this root has too."""
        plan = self.root / 'plan'
        plan.mkdir()
        (plan / 'plan.json').write_text(json.dumps({
            'recipes': {'example': {'candidate': {'package_version': '1-1'}}},
            'keep_roots': ['base', 'example'],
        }))
        fake_root = self.root / 'fake-root'
        for name, ver, deps in (('base', '1-1', ()), ('example', '1-1', ('libdep',)),
                                ('libdep', '1-1', ()), ('stale-compat', '5.4-1', ())):
            d = fake_root / 'var/lib/pacman/local' / f'{name}-{ver}'
            d.mkdir(parents=True)
            body = f'%NAME%\n{name}\n\n%VERSION%\n{ver}\n\n'
            if deps:
                body += '%DEPENDS%\n' + '\n'.join(deps) + '\n\n'
            (d / 'desc').write_text(body)
        self.env['LOCACHY_BUILD_PREPARE'] = str(plan)
        self.env['TEST_FAKE_ROOT'] = str(fake_root)
        kept = fake_root / 'usr/lib/modules/7.4.0-1-x/.locachy-preserved'
        kept.parent.mkdir(parents=True)
        kept.touch()
        helper = self.script.with_name('locachy_transaction.py')
        text = helper.read_text()
        self.assertIn('MODULES = "/usr/lib/modules"\n', text)
        helper.write_text(text.replace('MODULES = "/usr/lib/modules"\n', f'MODULES = "{fake_root}/usr/lib/modules"\n'))
        # Rewrite the hardcoded / paths in the chroot prepare_base calls to fake_root and scratch keep_extra.
        text = self.script.read_text()
        text = text.replace('keep_extra=/run/locachy-keep-extra', f'keep_extra={self.root / "keep-extra"}')
        text = text.replace('tx_run local-deps / ', f'tx_run local-deps {fake_root} ')
        text = text.replace('tx_run unmanaged-in-root "$root_dir" ', f'tx_run unmanaged-in-root {fake_root} ')
        self.script.write_text(text)
        self.command('pacman',
                     'echo "pacman $*" >>"$TEST_LOG"; '
                     'case "$1:${2:-}" in '
                     '-T:*) shift; s=0; for d; do [ "$d" = installed ] || { echo "$d"; s=127; }; done; exit $s ;; '
                     '-Sp:aur-tool) exit 1 ;; '
                     '-Qq:) printf "base\\nexample\\nlibdep\\nstale-compat\\n" ;; '
                     '-Rdd:*) for a in "$@"; do case "$a" in -*) ;; *) rm -rf "$TEST_FAKE_ROOT/var/lib/pacman/local/$a-"[0-9]* ;; esac; done ;; '
                     '-Q:stale-compat) echo "stale-compat 5.4-1" ;; '
                     '-Q:) printf "base 1-1\\nlibdep 1-1\\n" ;; '
                     '*) exit 0 ;; esac')
        result = self.run_stage()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.log.read_text().splitlines()
        self.assertIn('pacman -Rdd --noscriptlet --noconfirm example', calls)
        [upgrade] = [call for call in calls if call.startswith('pacman -Su ')]
        self.assertIn(' --overwrite usr/lib/modules/7.4.0-1-x/* ', upgrade + ' ')
        self.assertIn('pacman -Rdd --noscriptlet --noconfirm stale-compat', calls)
        self.assertLess(calls.index('pacman -Rdd --noscriptlet --noconfirm stale-compat'),
                        calls.index('pacman -Q'))
        self.assertEqual((self.handover / 'pruned-unmanaged.txt').read_text(), 'stale-compat 5.4-1\n')
        self.assertFalse((fake_root / 'var/lib/pacman/local/stale-compat-5.4-1').exists())
        self.assertTrue((fake_root / 'var/lib/pacman/local/libdep-1-1').exists())


if __name__ == '__main__':
    unittest.main()
