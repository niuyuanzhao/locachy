#!/usr/bin/env python3
"""Run locachy-build's chroot-stage logic with subprocess command doubles.
The stage's /run and state paths are rewritten only in a scratch script;
no mount, user switch, package manager or PKGBUILD execution takes place.
  python3 -B tools/test-local-build.py SCRATCH_PARENT
"""
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None
SOURCE = Path(__file__).resolve().parents[1] / "link/locachy-build"
sys.path.insert(0, str(SOURCE.parent))
import locachy_transaction


class LocalBuild(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="local-build-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.bin = self.root / "bin"
        self.bin.mkdir()
        self.bdir = self.root / "builder"
        self.home = self.bdir / "home"
        self.handover = self.bdir / "out"
        self.home.mkdir(parents=True)
        self.handover.mkdir()
        self.recipe = self.root / "recipe"
        self.recipe.mkdir()
        (self.recipe / "PKGBUILD").write_text("# fixture: real makepkg is deliberately never run\n")
        (self.recipe / "guard.patch").write_text("patch data\n")
        self.info = self.root / "fixture.srcinfo"
        self.info.write_text("pkgbase = example\npkgver = 1\npkgrel = 1\n"
                             "\tdepends = installed\n\tmakedepends = repo-tool>=2\n"
                             "\tcheckdepends = aur-tool\n\tdepends_aarch64 = wrong-arch\n"
                             "\tdepends_x86_64 = repo-lib\npkgname = example\n")
        self.log = self.root / "calls"
        self.env = dict(os.environ, PATH=str(self.bin) + os.pathsep + os.environ["PATH"],
                        LOCACHY_BUILD_STAGE="chroot", TEST_ROOT=str(self.root),
                        TEST_HOME=str(self.home), TEST_INFO=str(self.info), TEST_LOG=str(self.log),
                        TEST_PYTHON=sys.executable)
        text = SOURCE.read_text().replace("bdir=/var/lib/locachy/builder", f"bdir={self.bdir}")
        text = text.replace("out=/var/cache/locachy-pkgs", f"out={self.root / 'cache'}")
        text = text.replace("/run/locachy-recipe", str(self.recipe))
        text = text.replace("/run/locachy-local.srcinfo", str(self.root / "generated.srcinfo"))
        self.script = self.root / "locachy-build"
        self.script.write_text(text)
        for sibling in ("locachy_aur.py", "locachy_config.py", "locachy_rc.sh", "locachy_sys.py", "locachy_transaction.py", "locachy_upstream.py"):
            shutil.copyfile(SOURCE.with_name(sibling), self.script.with_name(sibling))
        self.command("id", 'case "$1" in -u|-g) echo 123 ;; *) exit 1 ;; esac')
        self.command("uname", 'echo x86_64')
        self.command("install", 'last=; for a do case "$a" in /*) mkdir -p "$a" ;; esac; done')
        self.command("chown", ':')
        self.command("find", ':')
        self.command("setpriv", 'while [ "$1" != --reset-env ]; do shift; done; shift; '
                                  'printf "builder HOME=%s command=%s\\n" "$TEST_HOME" "$*" >>"$TEST_LOG"; '
                                  'exec env HOME="$TEST_HOME" "$@"')
        self.command("makepkg", 'if [ "$1" = --printsrcinfo ]; then cat "$TEST_INFO"; else '
                                 'echo "makepkg $* HOME=$HOME PKGDEST=$PKGDEST" >>"$TEST_LOG"; '
                                 'test "${TEST_FAIL_BUILD:-0}" != 1 || exit 7; '
                                 'printf package >"$PKGDEST/example-1-1-x86_64.pkg.tar.zst"; fi')
        self.command("pacman", 'echo "pacman $*" >>"$TEST_LOG"; '
                                'case "$1:$2" in -T:installed) exit 0 ;; -T:*) exit 1 ;; '
                                '-Sp:aur-tool) exit 1 ;; *) exit 0 ;; esac')
        self.command("pikaur", 'echo "pikaur $*" >>"$TEST_LOG"; '
                                'mkdir -p "$TEST_HOME/.cache/pikaur/pkg"; '
                                'echo dependency >"$TEST_HOME/.cache/pikaur/pkg/aur-tool-1-1-x86_64.pkg.tar.zst"')
        # aur_keys (the AUR's .SRCINFO of the AUR dependencies): TEST_AUR_KEYS.
        # Real python3 runs plan.json helpers and publish_untrusted (writing untrusted-keys).
        self.command("python3", 'case "$*" in '
                     '*"locachy_transaction.py"*|*"${LOCACHY_BUILD_PREPARE:-/no-plan}/plan.json"*|*"untrusted-keys"*) exec "$TEST_PYTHON" "$@" ;; '
                     'esac; '
                     'cat >/dev/null; echo "aur_keys $*" >>"$TEST_LOG"; printf "%b" "${TEST_AUR_KEYS:-}"')
        # The build user's keyring: the keys listed in TEST_KEYRING.
        self.keyring = self.root / "keyring"
        self.keyring.write_text("")
        self.env["TEST_KEYRING"] = str(self.keyring)
        self.command("gpg", 'echo "gpg $*" >>"$TEST_LOG"; case "$*" in *--list-keys*) '
                            'for k do :; done; grep -qx "$k" "$TEST_KEYRING" ;; esac')

    def command(self, name, body):
        path = self.bin / name
        path.write_text("#!/bin/sh\nset -eu\n" + body + "\n")
        path.chmod(0o755)

    def run_stage(self):
        return subprocess.run(["bash", str(self.script), "--local", "example"],
                              env=self.env, text=True, capture_output=True)

    def test_local_recipe_deps_and_makepkg_are_inside_builder_stage(self):
        result = self.run_stage()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.log.read_text()
        self.assertIn("pacman -S --needed --noconfirm --asdeps repo-lib repo-tool>=2", calls)
        self.assertIn("pikaur -S --aur --noconfirm --user-id 123 --group-id 123 --home-dir " + str(self.home) +
                      " --build-gpgdir " + str(self.home) + "/.gnupg aur-tool", calls)
        self.assertIn("makepkg --force --noconfirm HOME=" + str(self.home), calls)
        self.assertNotIn("wrong-arch", calls)
        self.assertEqual((self.home / "local/example/guard.patch").read_text(), "patch data\n")
        self.assertTrue((self.handover / "example-1-1-x86_64.pkg.tar.zst").is_file())
        self.assertTrue((self.handover / "aur-tool-1-1-x86_64.pkg.tar.zst").is_file())
        self.assertIn("makepkg --printsrcinfo", calls)
        self.assertIn("locachy_aur.py keys aur-tool", calls)

    def test_untrusted_source_keys_stop_before_anything_is_built(self):
        own, dependency = "3C2C43D9447D5938EF4551EBE23B7E70B467F0BF", "07948FFA64160A425BCD27EAC732B1D1C28F4E2F"
        self.info.write_text(self.info.read_text() + "\tvalidpgpkeys = " + own.lower() + "\n")
        self.env["TEST_AUR_KEYS"] = "aur-tool " + dependency + "\\n"
        result = self.run_stage()
        self.assertEqual(result.returncode, 3, result.stdout + result.stderr)
        self.assertEqual(sorted((self.handover / "untrusted-keys").read_text().splitlines()),
                         ["aur-tool " + dependency, "example " + own])
        calls = self.log.read_text()
        self.assertNotIn("--recv-keys", calls)  # nothing is fetched, let alone trusted, by a build
        self.assertNotIn("pikaur -S", calls)
        self.assertNotIn("makepkg --force", calls)
        self.assertFalse((self.handover / "example-1-1-x86_64.pkg.tar.zst").exists())
        # Trusted (in the build user's keyring): built, and checked with them.
        (self.handover / "untrusted-keys").unlink()
        self.log.unlink()
        self.keyring.write_text(own + "\n" + dependency + "\n")
        result = self.run_stage()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.log.read_text()
        self.assertIn("makepkg --force --noconfirm", calls)
        self.assertNotIn("--skippgpcheck", calls)
        self.assertFalse((self.handover / "untrusted-keys").exists())
        # Not a full fingerprint: refused.
        self.log.unlink()
        self.info.write_text(self.info.read_text().replace(own.lower(), "B467F0BF"))
        result = self.run_stage()
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("invalid source PGP fingerprint B467F0BF", result.stderr)
        self.assertNotIn("makepkg --force", self.log.read_text())

    def test_trust_key_asks_and_adds_only_what_is_answered_y(self):
        key, other = "40BBCBED223F5EB2A03EF657D7D7A110ABC79A6C", "07948FFA64160A425BCD27EAC732B1D1C28F4E2F"
        (self.bdir / "untrusted-keys").write_text(f"lyrebird-proxy {key}\nlyrebird-proxy {other}\n")
        self.command("getent", 'exit 0')
        # A separate keyring per call (--homedir) gets what the keyserver has;
        # the build user's (no --homedir) is TEST_KEYRING.
        self.command("gpg", 'echo "gpg $*" >>"$TEST_LOG"; for k do :; done\n'
                            'case "$*" in\n'
                            '*--recv-keys*) exit 0 ;;\n'
                            '*--with-colons*) echo "fpr:::::::::$k:" ;;\n'
                            '*--homedir*--fingerprint*) echo "pub   ed25519 2023-01-01"; echo "uid   Upstream Maintainer" ;;\n'
                            '*--export*) echo "key $k" ;;\n'
                            '*--import*) sed "s/^key //" >>"$TEST_KEYRING" ;;\n'
                            '*--list-keys*) grep -qx "$k" "$TEST_KEYRING" ;;\n'
                            '*--kill*) ;;\n'
                            'esac')
        self.command("gpgconf", ':')
        env = dict(self.env)
        env.pop("LOCACHY_BUILD_STAGE")
        result = subprocess.run(["bash", str(self.script), "--trust-key", key.lower(), other],
                                env=env, text=True, capture_output=True, input="y\nn\n")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)  # one was not trusted
        self.assertIn("Upstream Maintainer", result.stdout)
        self.assertIn(key + ": trusted", result.stdout)
        self.assertIn(other + ": not trusted", result.stdout)
        self.assertEqual(self.keyring.read_text().split(), [key])
        self.assertEqual((self.bdir / "untrusted-keys").read_text(), f"lyrebird-proxy {other}\n")
        calls = self.log.read_text()
        for server in ("keys.openpgp.org", "keyserver.ubuntu.com"):  # every copy, merged
            self.assertIn(f"--keyserver hkps://{server} --recv-keys {key}", calls)
        # Trusted already: brought up to date (the same key's newer copy), not asked again.
        result = subprocess.run(["bash", str(self.script), "--trust-key", key],
                                env=env, text=True, capture_output=True, input="")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(key + ": trusted already; brought up to date from keys.openpgp.org, keyserver.ubuntu.com",
                      result.stdout)
        self.assertNotIn("[y/N]", result.stdout)
        result = subprocess.run(["bash", str(self.script), "--trust-key", "B467F0BF"],
                                env=env, text=True, capture_output=True, input="y\n")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("not a full fingerprint: B467F0BF", result.stderr)

    def test_check_keys_lists_untrusted_keys_and_builds_imports_trusts_nothing(self):
        """locachy-pkg apply's check before host changes: the AUR's keys for
        the packages, looked up in the build user's keyring and nowhere else,
        as the build user in locachy-net; each one not there on a line of its
        own (package, recipe, fingerprint, upstream, signed sources)."""
        key, trusted = "5A618CE840883942BAF1334F009DE379FD9B7B90", "07948FFA64160A425BCD27EAC732B1D1C28F4E2F"
        upstream = "https://gitlab.torproject.org/tpo/anti-censorship/pluggable-transports/lyrebird"
        signed = f"git+{upstream}.git#tag=lyrebird-0.6.2?signed"
        self.env["TEST_AUR_KEYS"] = (f"lyrebird-proxy {key.lower()} lyrebird-proxy {upstream} {signed}\\n"
                                     f"go-tool {trusted} lyrebird-proxy - -\\n")
        self.keyring.write_text(trusted + "\n")
        netns = self.root / "netns"
        netns.touch()
        self.script.write_text(self.script.read_text().replace("/run/netns/locachy-net", str(netns)))
        self.command("getent", 'exit 0')
        self.command("gpgconf", 'echo "gpgconf $*" >>"$TEST_LOG"')
        self.command("ip", 'echo "ip $*" >>"$TEST_LOG"; shift 3; exec "$@"')
        tmp = self.root / "tmp"
        tmp.mkdir()
        env = dict(self.env, TMPDIR=str(tmp))
        env.pop("LOCACHY_BUILD_STAGE")
        result = subprocess.run(["bash", str(self.script), "--check-keys", "lyrebird-proxy"],
                                env=env, text=True, capture_output=True)
        self.assertEqual(result.returncode, 3, result.stdout + result.stderr)
        self.assertEqual(result.stdout, f"lyrebird-proxy\tlyrebird-proxy\t{key}\t{upstream}\t{signed}\n")
        self.assertEqual((self.bdir / "untrusted-keys").read_text(), f"lyrebird-proxy {key}\n")
        calls = self.log.read_text()
        self.assertIn("ip netns exec locachy-net setpriv", calls)
        self.assertIn("locachy_aur.py keys lyrebird-proxy", calls)  # the AUR's answers: read by the build user
        for word in ("pikaur", "makepkg", "pacman", "--recv-keys", "--import", "--lsign", "--keyserver", "--edit-key"):
            self.assertNotIn(word, calls)
        gpg = [c for c in calls.splitlines() if c.startswith("gpg ")]
        self.assertEqual(gpg, [f"gpg --batch --list-keys {key}", f"gpg --batch --list-keys {trusted}"])
        self.assertEqual(list(tmp.iterdir()), [])  # its scratch is gone
        self.assertFalse((self.handover / "untrusted-keys").exists())  # no build's hand-over is touched
        # Trusted by a person (in the keyring): nothing to show, status 0.
        self.keyring.write_text(trusted + "\n" + key + "\n")
        result = subprocess.run(["bash", str(self.script), "--check-keys", "lyrebird-proxy"],
                                env=env, text=True, capture_output=True)
        self.assertEqual((result.returncode, result.stdout), (0, ""), result.stderr)
        self.assertFalse((self.bdir / "untrusted-keys").exists())  # none waits for trust any more
        # The AUR not answering is no answer about trust: a failure, not 0.
        self.command("python3", 'cat >/dev/null; exit 1')
        result = subprocess.run(["bash", str(self.script), "--check-keys", "lyrebird-proxy"],
                                env=env, text=True, capture_output=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn("the AUR did not answer for: lyrebird-proxy", result.stderr)
        for bad in ("../x", "-r"):
            result = subprocess.run(["bash", str(self.script), "--check-keys", bad], env=env, text=True,
                                    capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("not a package name", result.stderr)

    def test_key_lookup_code_names_no_fetch_import_or_trust(self):
        """The helpers every key lookup runs (check_keys, aur_keys) and the
        --check-keys mode: GnuPG only lists keys there; no keyserver, import or
        trust operation, and no variable or option that skips the lookup."""
        text = SOURCE.read_text()
        start = text.index("\ncheck_keys() {")
        helpers = text[start:text.index("\naur_patched()", start)]
        aur_module = (SOURCE.parent / "locachy_aur.py").read_text()
        mode = text[text.index('\nif [ "${1:-}" = --check-keys ]; then'):]
        mode = mode[:mode.index("\nfi\n") + 4]
        for region in (helpers, aur_module, mode):
            code = "\n".join(line for line in region.splitlines() if not line.lstrip().startswith("#"))
            for word in ("--import", "--recv-keys", "--trust", "--lsign", "--keyserver", "--edit-key",
                         "--skippgpcheck", "LOCACHY_"):
                self.assertNotIn(word, code)
            for call in re.findall(r"\bgpg\b[^\n]*", code):
                self.assertTrue(call.startswith("gpg --batch --list-keys"), call)
        self.assertIn("gpg --batch --list-keys", helpers)
        self.assertIn('keys=$(aur_keys "${lookup[@]}" "$@") || die', mode)

    def test_build_user_keyring_is_opened_and_closed_by_every_build(self):
        """Locks a build root's keyboxd left (killed with its PID namespace,
        under another host name) are removed before any key is looked up;
        the build user's daemons are ended when the build ends, stopped for
        keys too, so that it leaves none."""
        (self.bin / "find").unlink()  # the real one: it removes the locks
        self.command("gpgconf", 'echo "gpgconf $*" >>"$TEST_LOG"')
        keys = self.home / ".gnupg/public-keys.d"
        keys.mkdir(parents=True)
        (keys / "pubring.db").write_text("the keys\n")
        stale = keys / ".#lk0x00007fc4940022c0.archiso.5"
        stale.write_text("         5\narchiso\n")
        os.link(stale, keys / "pubring.db.lock")
        (self.home / ".gnupg/trustdb.gpg.lock").write_text("         9\narchiso\n")
        own = "3C2C43D9447D5938EF4551EBE23B7E70B467F0BF"
        self.info.write_text(self.info.read_text() + "\tvalidpgpkeys = " + own + "\n")
        result = self.run_stage()
        self.assertEqual(result.returncode, 3, result.stdout + result.stderr)
        self.assertEqual(sorted(p.name for p in keys.iterdir()), ["pubring.db"])
        self.assertEqual((keys / "pubring.db").read_text(), "the keys\n")
        self.assertFalse((self.home / ".gnupg/trustdb.gpg.lock").exists())
        calls = self.log.read_text().splitlines()
        opened = calls.index(next(c for c in calls if c.endswith("command=gpgconf --kill all")))
        looked = calls.index(next(c for c in calls if c.startswith("gpg --batch --list-keys")))
        self.assertLess(opened, looked)
        self.assertEqual(calls[-2:], ["builder HOME=" + str(self.home) + " command=gpgconf --kill all",
                                      "gpgconf --kill all"])

    def test_every_run_starts_from_clean_aur_clones(self):
        """A VCS recipe's build leaves pikaur's clone changed (pkgver() writes
        PKGBUILD, pikaur .SRCINFO); once the AUR recipe changes, git refuses
        the next pull and the whole update stops. The real reset_pikaur_home,
        on real git clones: the next pull succeeds, a broken clone goes."""
        git = ["git", "-c", "user.name=t", "-c", "user.email=t@t", "-c", "init.defaultBranch=master"]
        aur = self.root / "aur"
        subprocess.run(git + ["init", "-q", str(aur)], check=True)
        (aur / "PKGBUILD").write_text("pkgver=1\n")
        (aur / ".SRCINFO").write_text("pkgver = 1\n")
        subprocess.run(git + ["-C", str(aur), "add", "."], check=True)
        subprocess.run(git + ["-C", str(aur), "commit", "-qm", "1"], check=True)
        repos = self.home / ".local/share/pikaur/aur_repos"
        repos.mkdir(parents=True)
        clone = repos / "vcs-git"
        subprocess.run(git + ["clone", "-q", str(aur), str(clone)], check=True)
        (clone / "PKGBUILD").write_text("pkgver=1.r5\n")  # makepkg's pkgver()
        (clone / ".SRCINFO").write_text("pkgver = 1.r5\n")  # pikaur after the build
        (clone / "src").mkdir()  # an untracked leftover
        (aur / ".SRCINFO").write_text("pkgver = 2\n")  # the AUR recipe changes
        subprocess.run(git + ["-C", str(aur), "commit", "-qam", "2"], check=True)
        refused = subprocess.run(git + ["-C", str(clone), "pull", "-q"], capture_output=True, text=True)
        self.assertNotEqual(refused.returncode, 0)  # the failure seen on a machine
        broken = repos / "broken"
        (broken / ".git").mkdir(parents=True)  # git cannot clean it
        # A configured meson tree from the last build, pointing at the old layout.
        stale = self.home / ".cache/pikaur/build/vcs-git/src/build"
        stale.mkdir(parents=True)
        (stale / "build.ninja").write_text("# regenerate from src/vcs\n")
        text = SOURCE.read_text()
        function = re.search(r"^reset_pikaur_home\(\) \{\n.*?^\}\n", text, re.S | re.M).group(0)
        script = ("set -e\nas_builder() { \"$@\"; }\n" + function + "reset_pikaur_home\n")
        user = subprocess.run(["id", "-un"], capture_output=True, text=True, check=True).stdout.strip()
        result = subprocess.run(["bash", "-c", script], env={"PATH": os.environ["PATH"], "home": str(self.home),
                                "user": user, "HOME": str(self.root)}, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse((clone / "src").exists() or broken.exists())
        self.assertFalse((self.home / ".cache/pikaur/build").exists())
        pulled = subprocess.run(git + ["-C", str(clone), "pull", "-q"], capture_output=True, text=True)
        self.assertEqual(pulled.returncode, 0, pulled.stderr)
        self.assertEqual((clone / ".SRCINFO").read_text(), "pkgver = 2\n")

    def test_makepkg_failure_is_propagated(self):
        self.env["TEST_FAIL_BUILD"] = "1"
        result = self.run_stage()
        self.assertEqual(result.returncode, 7, result.stdout + result.stderr)
        self.assertFalse((self.handover / "example-1-1-x86_64.pkg.tar.zst").exists())

    def test_install_exact_artifact_resolves_repo_runtime_deps_in_netns(self):
        # Execute only the real installation tail, not mounts or a build.
        # The namespace/file paths are private fixtures in this script.
        text = SOURCE.read_text()
        marker = '\nif [ "$local_recipe" = 1 ]; then\n    name=$2\n    if [ "$inst" = 1 ]; then'
        tail = marker + text.split(marker, 1)[1]
        tail = tail.replace('/run/netns/locachy-net', str(self.root / "netns"))
        (self.root / "netns").touch()
        records = self.root / "records"
        records.mkdir()
        (records / "example.build.json").write_text('{"version":"1-1"}')
        artifact = self.handover / "example-1-1-x86_64.pkg.tar.zst"
        artifact.write_text("package")
        install_script = self.root / "install-local"
        install_script.write_text('#!/bin/bash\nset -euo pipefail\n'
                                  f'local_recipe=1; inst=1; artifact={artifact}; artifacts=({artifact}); '
                                  f'outputs=(example); records={records}; out={self.handover}\n'
                                  'set -- --local example\n' + tail)
        self.command("bsdtar", 'printf "pkgname = example\\npkgver = 1-1\\ndepend = installed\\ndepend = repo-tool>=2\\n"')
        self.command("ip", 'echo "ip $*" >>"$TEST_LOG"; shift 3; exec "$@"')
        self.command("install", 'while [ "$1" != 0 ]; do case "$1" in -m|-o|-g) shift 2 ;; *) break ;; esac; done; cp "$1" "$2"')
        env = dict(self.env)
        env.pop("LOCACHY_BUILD_STAGE")
        result = subprocess.run(["bash", str(install_script)], env=env, text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.log.read_text()
        self.assertIn("pacman -T repo-tool>=2", calls)
        self.assertIn("pacman -Sp repo-tool>=2", calls)
        self.assertIn("ip netns exec locachy-net pacman -U --noconfirm --asdeps " + str(artifact), calls)
        self.assertNotIn("pacman -S --", calls)
        self.assertTrue((records / "example.json").is_file())

    def test_failed_file_listing_never_reaches_host_install(self):
        # Execute the actual AUR installation tail with a resolver that emits
        # one valid-looking path and then fails. mapfile/process substitution
        # used to hide that failure and install the partial list.
        text = SOURCE.read_text()
        marker = 'elif [ "$inst" = 1 ]; then\n    listing='
        tail = 'if [ "$inst" = 1 ]; then\n    listing=' + text.split(marker, 1)[1]
        resolver = self.root / 'partial-resolver'
        resolver.write_text('#!/bin/sh\necho /partial.pkg.tar.zst\nexit 23\n')
        resolver.chmod(0o755)
        tail = tail.replace('"$0" --files / "$@"', str(resolver) + ' --files / "$@"')
        script = self.root / 'install-failed-list'
        script.write_text('#!/bin/bash\nset -euo pipefail\ninst=1\n'
                          'die() { echo "$*" >&2; exit 1; }\nset -- example\n' + tail)
        env = dict(self.env)
        env.pop('LOCACHY_BUILD_STAGE')
        result = subprocess.run(['bash', str(script)], env=env, text=True, capture_output=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(self.log.exists())
        self.assertIn('cannot resolve built package files', result.stderr)

    def test_invalid_local_names_rejected_before_build_environment(self):
        env = dict(self.env)
        env.pop("LOCACHY_BUILD_STAGE")
        for name in ("../outside", "-option", "a/b"):
            result = subprocess.run(["bash", str(self.script), "--local", name],
                                    env=env, text=True, capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertTrue("--local takes one package name" in result.stderr or "usage: locachy-build" in result.stderr)
        self.assertFalse(self.log.exists())


class KeyringPath(unittest.TestCase):
    def test_installer_key_root_uses_the_already_open_home(self):
        text = SOURCE.read_text()
        function = text[text.index("\nkeyring_open() {"):].split("\n}\n", 1)[0] + "\n}\n"
        with tempfile.TemporaryDirectory(prefix="keyring-path-", dir=SCRATCH) as temp:
            home = Path(temp) / "home"
            home.mkdir()
            script = '''set -e
home=$1
key_uid=$2
as_builder() {
    if [ "$1" = install ]; then
        if [ -n "$key_uid" ]; then
            [ "${@: -1}" = .gnupg ] || return 1
            (cd "$home" && "$@")
        else
            [ "${@: -1}" = "$home/.gnupg" ] || return 1
            "$@"
        fi
    fi
}
''' + function + "keyring_open\n"
            for key_uid in ("123", ""):
                with self.subTest(key_uid=key_uid):
                    result = subprocess.run(["bash", "-c", script, "keyring-path", str(home), key_uid],
                                            capture_output=True, text=True)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertTrue((home / ".gnupg").is_dir())
                    self.assertEqual((home / ".gnupg").stat().st_mode & 0o777, 0o700)


class BuildUserKeyring(unittest.TestCase):
    """locachy-build's keyring_open and keyring_close with the real GnuPG, a
    keyboxd keyring as GnuPG 2.4 makes one, and build roots of their own (a
    user, PID and host name namespace each): the installer's (host name
    archiso), then the installed system's (locachy)."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="keyring-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.home = Path(self.tmp.name) / "home"
        (self.home / ".gnupg").mkdir(mode=0o700, parents=True)
        (self.home / ".gnupg/common.conf").write_text("use-keyboxd\n")
        text = SOURCE.read_text()
        self.functions = "".join(text[text.index(f"\n{name}() {{"):].split("\n}\n", 1)[0] + "\n}\n"
                                 for name in ("keyring_open", "keyring_close"))
        probe = subprocess.run(["unshare", "--user", "--map-root-user", "--mount", "--uts", "--pid", "--fork", "true"],
                               capture_output=True)
        if probe.returncode or not shutil.which("gpg"):
            self.skipTest("needs gpg and unprivileged user namespaces")

    def root(self, host, script):
        """script in a build root named host; its processes are killed with it. The
        name is set by sethostname(2) through Python, not hostname(1) (inetutils,
        which a build root may lack); a root whose name was not set exits 97
        before the script runs. A private mount namespace hides host /run/user
        (systemd --user's socket-activated keyboxd) as a real build root does."""
        hide = ("mount -t tmpfs -o mode=0755 tmpfs /run/user 2>/dev/null || true\n"
                if not self.home.resolve().is_relative_to(Path("/run/user"))
                else "[ -d /run/user/0/gnupg ] && mount -t tmpfs -o mode=0700 tmpfs /run/user/0/gnupg 2>/dev/null || true\n")
        prelude = (hide + f'home={self.home}\nas_builder() {{ env -i HOME="$home" PATH=/usr/bin:/bin "$@"; }}\n'
                   + self.functions
                   + f"python3 -c 'import socket, sys; socket.sethostname(sys.argv[1])' {host} "
                   + f'&& [ "$(uname -n)" = {host} ] || exit 97\n')
        return subprocess.run(["timeout", "120", "unshare", "--user", "--map-root-user", "--mount", "--uts", "--pid",
                               "--fork", "--kill-child", "bash", "-c", prelude + script],
                              capture_output=True, text=True)

    def test_a_keyring_left_locked_under_another_host_name_is_read_again(self):
        made = self.root("archiso", 'as_builder gpg --batch --passphrase "" --quick-gen-key '
                                    '"Upstream <upstream@example.org>" ed25519 sign never && '
                                    'as_builder gpg --batch --with-colons --list-keys | awk -F: \'$1 == "fpr" {print $10; exit}\'')
        self.assertEqual(made.returncode, 0, made.stderr)
        key = made.stdout.strip()
        lock = self.home / ".gnupg/public-keys.d/pubring.db.lock"
        self.assertTrue(lock.exists())  # its keyboxd killed with the root: the lock stays
        before = self.root("locachy", f"as_builder timeout 20 gpg --batch --list-keys {key}")
        self.assertNotIn(before.returncode, (0, 97), before.stderr)  # another host's lock: no key can be read
        opened = self.root("locachy", f"keyring_open; as_builder gpg --batch --list-keys {key} >/dev/null; s=$?; "
                                      "keyring_close; exit $s")
        self.assertEqual(opened.returncode, 0, opened.stderr)
        self.assertFalse(lock.exists())
        # Closed in the installer's root, read on the installed system as it is.
        closed = self.root("archiso", f"keyring_open; as_builder gpg --batch --list-keys {key} >/dev/null; keyring_close")
        self.assertEqual(closed.returncode, 0, closed.stderr)
        self.assertFalse(lock.exists())
        after = self.root("locachy", f"as_builder timeout 20 gpg --batch --list-keys {key}")
        self.assertEqual(after.returncode, 0, after.stderr)


class AurCoinstallElfCheck(unittest.TestCase):
    """Run locachy-build's exact embedded AUR co-install ELF check against a
    target and pre-update roots with compiled ELFs and shimmed chroot/pacman.

    The chroot shim maps guest paths for real readelf and ldd, sets
    LD_LIBRARY_PATH for that fixture root, and supplies deterministic package
    listings, loader errors and linker caches.
    """

    OPENER = '>>"$run/gate/$name/runner.log" 2>&1 <<\'PY\'\n'
    NO_PROOF = "not already absent on pre-update host and not provided by optdepends"

    def setUp(self):
        self.cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
        if not self.cc:
            self.skipTest("no host C compiler (cc, gcc, or clang) on PATH")
        self.assertTrue(shutil.which("readelf") and shutil.which("ldd"),
                        "the ELF gate needs readelf and ldd on PATH (binutils, glibc)")
        self.tmp = tempfile.TemporaryDirectory(prefix="aur-elf-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)
        self.root = self.base / "root"
        self.host_root = self.base / "host"
        (self.host_root / "usr/lib").mkdir(parents=True)
        self.calls = self.base / "calls"
        self.lib_dir = self.root / "usr/lib"
        self.bin_dir = self.root / "usr/bin"
        self.lib_dir.mkdir(parents=True)
        self.bin_dir.mkdir(parents=True)
        self.shim_bin = self.base / "shim-bin"
        self.shim_bin.mkdir()
        self.builds_json = self.base / "builds.json"
        self.builds_json.write_text("{}\n")
        self.soname = "liboptional.so.1"
        self.stub = self.lib_dir / self.soname
        self.plugin = "/usr/lib/demo-app/plugin.so"
        self.prog = self.bin_dir / "demo"
        self.compile_elf(self.stub, "int backend(void) { return 42; }", "-shared", "-fPIC", "-nostdlib",
                         f"-Wl,-soname,{self.soname}")
        self.compile_elf(self.prog, "int backend(void);\nint main(void) { return backend() - 42; }",
                         "-fPIE", "-pie", str(self.stub))
        self.install_shims()
        self.assertIn("check-aur-elfs", SOURCE.read_text())

    def compile_elf(self, path, source, *flags):
        path.parent.mkdir(parents=True, exist_ok=True)
        c_file = self.base / "fixture.c"
        c_file.write_text(source)
        result = subprocess.run([self.cc, str(c_file), "-Wl,--no-as-needed", *flags, "-o", str(path)],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def build_plugin(self, guest_path, *flags):
        self.compile_elf(self.root / guest_path.lstrip("/"),
                         "int backend(void);\nint plugin(void) { return backend(); }",
                         "-shared", "-fPIC", "-nostdlib", str(self.stub), *flags)

    def install_shims(self):
        chroot_shim = self.shim_bin / "chroot"
        chroot_shim.write_text("""#!/bin/bash
set -euo pipefail
root=$1; shift
cmd=$1; shift
side=host
if [ "$root" = "$TEST_BASE/root" ]; then side=target; fi
printf '%s %s %s\\n' "$side" "$cmd" "$*" >>"$TEST_BASE/calls"
case "$cmd" in
    pacman)
        case "$1" in
            -Qlq) exec cat "$TEST_BASE/$2.files" ;;
            -Si)
                shift; test "$1" = --; shift
                status=0
                for name; do
                    if [ -f "$TEST_BASE/$name.sync" ]; then
                        cat "$TEST_BASE/$name.sync"
                    else
                        printf "error: package '%s' was not found\\n" "$name" >&2
                        status=1
                    fi
                done
                exit "$status" ;;
        esac ;;
    ldconfig) test "$1" = -p; exec cat "$TEST_BASE/$side.cache" ;;
    readelf)
        if [ "$side" = target ] && [ "$2" = "$TEST_READ_ELF_FAILURE" ]; then
            printf '%s\\n' 'cannot read dynamic section' >&2; exit 1
        fi
        exec readelf "$1" "$root$2" ;;
    ldd|*/ld-linux*.so.*)
        error=$TEST_HOST_LOADER_ERROR
        if [ "$side" = target ]; then error=$TEST_LOADER_ERROR; fi
        if [ -n "$error" ]; then
            printf '%s\\n' "$error" >&2; exit 127
        fi
        if [ "$cmd" = ldd ]; then
            exec env LD_LIBRARY_PATH="$root/usr/lib" ldd "$root$1"
        fi
        exec env LD_LIBRARY_PATH="$root/usr/lib" "$cmd" --list "$root$2" ;;
esac
printf 'unexpected chroot command: %s\\n' "$cmd" >&2
exit 98
""")
        chroot_shim.chmod(0o755)

    def preupdate_file(self, guest_path):
        old = self.host_root / guest_path.lstrip("/")
        old.parent.mkdir(parents=True, exist_ok=True)
        return Path(shutil.copyfile(self.root / guest_path.lstrip("/"), old))

    def run_check(self, guest_paths, *, host_root=None, host_sonames=(), target_sonames=(),
                  local_db=None, sync_provides=None, loader_error="", host_loader_error="", readelf_failure=""):
        local = self.root / "var/lib/pacman/local"
        if local.exists():
            shutil.rmtree(local)
        records = {"demo-aur": {}, **(local_db or {})}
        for name, fields in records.items():
            desc = local / f"{name}-1-1" / "desc"
            desc.parent.mkdir(parents=True)
            fields = {"NAME": (name,), **fields}
            desc.write_text("".join(f"%{key}%\n" + "\n".join(values) + "\n\n" for key, values in fields.items()))
        for record in self.base.glob("*.sync"):
            record.unlink()
        for name, provides in (sync_provides or {}).items():
            (self.base / f"{name}.sync").write_text(f"Name            : {name}\nProvides        : {provides}\n"
                                                   "Depends On      : liboptional.so\n\n")
        self.calls.write_text("")
        (self.base / "demo-aur.files").write_text("".join(p + "\n" for p in guest_paths))
        for side, sonames in (("host", host_sonames), ("target", target_sonames)):
            (self.base / f"{side}.cache").write_text("".join(f"\t{s} (ELF) => /usr/lib/{s}\n" for s in sonames))
        env = dict(os.environ, PATH=str(self.shim_bin) + os.pathsep + os.environ["PATH"],
                   TEST_BASE=str(self.base), TEST_LOADER_ERROR=loader_error,
                   TEST_HOST_LOADER_ERROR=host_loader_error, TEST_READ_ELF_FAILURE=readelf_failure,
                   LOCACHY_ELF_CHECK_HOST_ROOT=str(host_root if host_root is not None else self.host_root))
        return subprocess.run(
            [sys.executable, "-IB", str(SOURCE.with_name("locachy_transaction.py")), "check-aur-elfs",
             str(self.root), "demo-aur", str(self.builds_json)],
            env=env, text=True, capture_output=True,
        )

    def assert_rejected(self, result, guest_path, reason, pkg="demo-aur"):
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertNotIn(f"skipped optional module {guest_path} (", result.stdout)
        self.assertIn(f"{pkg}: {guest_path}: {reason}", result.stderr)

    def assert_skipped(self, result, guest_path, proof):
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(result.stderr, "")
        self.assertIn(f"aur-coinstall-elf-check: demo-aur: skipped optional module {guest_path} "
                      f"({proof} backend: {self.soname})", result.stdout)
        self.assertIn("aur-coinstall-elf-check: demo-aur: checked 0 dynamic ELF file(s) across", result.stdout)

    def test_resolved_elf_passes_and_skips_symlinks_and_non_elf_files(self):
        note = self.root / "usr/share/demo/readme.txt"
        note.parent.mkdir(parents=True)
        note.write_text("plain text, not an ELF\n")
        link = self.bin_dir / "demo-link"
        link.symlink_to("demo")
        result = self.run_check([
            "/usr/",
            "/usr/bin/",
            "/usr/bin/demo",
            "/usr/bin/demo-link",
            "/usr/share/demo/readme.txt",
        ])
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("aur-coinstall-elf-check: demo-aur: checked 1 dynamic ELF file(s) across demo-aur",
                      result.stdout)
        self.assertEqual(result.stderr, "")

    def test_corrupt_private_elf_fails_closed(self):
        path = self.root / self.plugin.lstrip("/")
        path.parent.mkdir(parents=True)
        path.write_bytes(b"\x7fELF\x02\x01")
        self.assert_rejected(self.run_check([self.plugin]), self.plugin, "cannot inspect ELF header:")

    def test_unresolved_pie_is_required_even_with_declared_optdepend(self):
        self.stub.unlink()
        result = self.run_check(["/usr/bin/demo"], **self.optional_backend())
        self.assert_rejected(result, "/usr/bin/demo", f"{self.soname} => not found")
        self.assertNotIn("pacman -Si", self.calls.read_text())
        self.assertIn("aur-coinstall-elf-check: demo-aur: checked 1 dynamic ELF file(s) across demo-aur",
                      result.stdout)

    def optional_backend(self, provide="liboptional.so=1-64"):
        return {"local_db": {"demo-aur": {"OPTDEPENDS": ("backend: optional support",)}},
                "sync_provides": {"backend": provide}}

    def test_et_exec_without_interp_is_still_required(self):
        # Change only the ELF header of the linked PIE, then supply its loader error.
        # This isolates ET_EXEC from PT_INTERP without requiring a custom linker script.
        elf = bytearray(self.prog.read_bytes())
        endian = "<" if elf[5] == 1 else ">"
        phoff = struct.unpack_from(endian + ("I" if elf[4] == 1 else "Q"), elf, 28 if elf[4] == 1 else 32)[0]
        phsize, phnum = struct.unpack_from(endian + "HH", elf, 42 if elf[4] == 1 else 54)
        struct.pack_into(endian + "H", elf, 16, 2)  # ET_EXEC
        for offset in range(phoff, phoff + phsize * phnum, phsize):
            if struct.unpack_from(endian + "I", elf, offset)[0] == 3:  # PT_INTERP
                struct.pack_into(endian + "I", elf, offset, 0)  # PT_NULL
        self.prog.write_bytes(elf)
        self.stub.unlink()
        reason = f"{self.soname} => not found"
        self.assert_rejected(self.run_check(["/usr/bin/demo"], loader_error=reason, **self.optional_backend()),
                             "/usr/bin/demo", reason)

    def test_new_or_previously_clean_private_module_cannot_lose_undeclared_backend(self):
        self.build_plugin(self.plugin)
        result = self.run_check([self.plugin])
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("checked 1 dynamic ELF file(s) across demo-aur", result.stdout)
        self.assertNotIn("ldconfig", self.calls.read_text())
        self.stub.unlink()
        self.assert_rejected(self.run_check([self.plugin]), self.plugin, self.NO_PROOF)
        old = self.host_root / self.plugin.lstrip("/")
        # Keep libc as a resolved dependency of the old module so ldd traces it.
        self.compile_elf(old, "int plugin(void) { return 42; }", "-shared", "-fPIC")
        result = self.run_check([self.plugin], host_root=self.host_root)
        self.assert_rejected(result, self.plugin, self.NO_PROOF)
        self.assertIn(f"host ldd {self.plugin}", self.calls.read_text())

    def test_same_file_already_missing_backend_can_be_skipped_in_either_directory(self):
        paths = [self.plugin, "/usr/lib/plugin.so"]
        for path in paths:
            self.build_plugin(path)
            self.preupdate_file(path)
        self.stub.unlink()
        result = self.run_check(paths)
        for path in paths:
            self.assert_skipped(result, path, "already-absent")
            self.assertIn(f"host readelf -d {path}", self.calls.read_text())
        self.assertNotIn("pacman -Si", self.calls.read_text())

    def test_preexisting_optional_module_cannot_gain_an_undeclared_missing_backend(self):
        self.build_plugin(self.plugin)
        self.preupdate_file(self.plugin)
        extra = self.lib_dir / "libnew.so.2"
        self.compile_elf(extra, "int new_backend(void) { return 2; }", "-shared", "-fPIC", "-nostdlib",
                         f"-Wl,-soname,{extra.name}")
        self.build_plugin(self.plugin, str(extra))
        self.stub.unlink()
        extra.unlink()
        error = (f"{self.plugin}: error while loading shared libraries: {self.soname}: "
                 "cannot open shared object file: No such file or directory")
        result = self.run_check([self.plugin], loader_error=error, **self.optional_backend())
        self.assert_rejected(result, self.plugin, self.NO_PROOF)
        # If the old file also needed both, readelf can prove the hidden backend was absent then too.
        self.preupdate_file(self.plugin)
        result = self.run_check([self.plugin], loader_error=error, host_loader_error=error)
        self.assert_skipped(result, self.plugin, "already-absent")

    def test_preupdate_loader_must_report_only_missing_libraries(self):
        self.build_plugin(self.plugin)
        self.preupdate_file(self.plugin)
        self.stub.unlink()
        error = f"{self.soname} => not found\n{self.plugin}: undefined symbol: backend"
        for settings in ({}, self.optional_backend()):
            with self.subTest(optional=bool(settings)):
                result = self.run_check([self.plugin], host_loader_error=error, **settings)
                self.assert_rejected(result, self.plugin, "cannot compare pre-update ELF:")
                self.assertIn("undefined symbol: backend", result.stderr)
                self.assertNotIn("pacman -Si", self.calls.read_text())

    def test_host_cache_regression_cannot_be_excused_by_either_proof(self):
        self.build_plugin(self.plugin)
        self.preupdate_file(self.plugin)
        self.stub.unlink()
        result = self.run_check([self.plugin], host_sonames=[self.soname], **self.optional_backend())
        self.assert_rejected(result, self.plugin, f"pre-update host provided: {self.soname}")
        self.assertNotIn("pacman -Si", self.calls.read_text())

    def test_host_origin_regression_cannot_be_excused_by_optdepends(self):
        self.build_plugin(self.plugin, "-Wl,-rpath,$ORIGIN/backends")
        # The private backend is neither cached nor next to the module itself.
        host_plugin = self.host_root / self.plugin.lstrip("/")
        backend_dir = host_plugin.parent / "backends"
        backend_dir.mkdir(parents=True)
        shutil.copyfile(self.stub, backend_dir / self.soname)
        self.stub.unlink()
        settings = self.optional_backend()
        self.assert_skipped(self.run_check([self.plugin], **settings), self.plugin, "uninstalled optdepend")
        self.preupdate_file(self.plugin)
        result = self.run_check([self.plugin], **settings)
        self.assert_rejected(result, self.plugin, f"pre-update host provided: {self.soname}")
        self.assertIn(f"host ldd {self.plugin}", self.calls.read_text())

    def test_loader_missing_backend_diagnostic_with_exit_127(self):
        self.build_plugin(self.plugin)
        self.stub.unlink()
        error = (f"{self.plugin}: error while loading shared libraries: {self.soname}: "
                 "cannot open shared object file: No such file or directory")
        # On glibc hosts with a direct loader, use its --list test hook.
        loader = {"x86_64": "ld-linux-x86-64.so.2", "aarch64": "ld-linux-aarch64.so.1"}.get(os.uname().machine)
        if loader:
            (self.lib_dir / loader).touch()
            (self.host_root / "usr/lib" / loader).touch()
        self.preupdate_file(self.plugin)
        result = self.run_check([self.plugin], loader_error=error, host_loader_error=error)
        self.assert_skipped(result, self.plugin, "already-absent")
        if loader:
            self.assertIn(f"host /usr/lib/{loader} --list {self.plugin}", self.calls.read_text())
        result = self.run_check([self.plugin], host_sonames=[self.soname], loader_error=error)
        self.assert_rejected(result, self.plugin, error)

    def test_missing_backend_with_other_loader_errors_is_not_optional(self):
        self.build_plugin(self.plugin)
        self.stub.unlink()
        for error in (f"{self.plugin}: undefined symbol: backend",
                      f"{self.soname} => not found\n{self.plugin}: wrong ELF class: ELFCLASS32"):
            with self.subTest(error=error):
                self.assert_rejected(self.run_check([self.plugin], loader_error=error, **self.optional_backend()),
                                     self.plugin, error.splitlines()[-1])
                self.assertNotIn("pacman -Si", self.calls.read_text())

    def test_incomplete_elf_metadata_cannot_be_excused_by_optdepends(self):
        self.build_plugin(self.plugin)
        self.stub.unlink()
        result = self.run_check([self.plugin], readelf_failure=self.plugin, **self.optional_backend())
        self.assert_rejected(result, self.plugin, "cannot read ELF dependencies: cannot read dynamic section")
        self.assert_rejected(result, self.plugin, f"{self.soname} => not found")
        self.assertNotIn("pacman -Si", self.calls.read_text())

    def test_declared_optdepends_cover_new_private_and_public_modules_in_one_query(self):
        public = "/usr/lib/plugin.so"
        for path in (self.plugin, public):
            self.build_plugin(path)
        self.stub.unlink()
        local_db = {"demo-aur": {"OPTDEPENDS": ("aaa-unknown: unavailable", "backend>=2: optional support")},
                    "demo-aur-similar": {"OPTDEPENDS": ("wrong: not this package",)}}
        for provides in ("liboptional.so=1-64", "liboptional.so=1", "lib:liboptional.so.1"):
            with self.subTest(provides=provides):
                result = self.run_check([self.plugin, public], local_db=local_db,
                                        sync_provides={"backend": f"unrelated\n                  {provides}"})
                for path in (self.plugin, public):
                    self.assert_skipped(result, path, "uninstalled optdepend")
                self.assertEqual([c for c in self.calls.read_text().splitlines() if "pacman -Si" in c],
                                 ["target pacman -Si -- aaa-unknown backend"])

    def test_direct_alpm_v2_optdepend_matches_only_the_exact_soname(self):
        self.build_plugin(self.plugin)
        self.stub.unlink()
        for dep in (f"lib:{self.soname}", "lib:liboptional.so.2", "lib:liboptional.so"):
            with self.subTest(dep=dep):
                result = self.run_check([self.plugin],
                                        local_db={"demo-aur": {"OPTDEPENDS": (f"{dep}: optional support",)}})
                if dep == f"lib:{self.soname}":
                    self.assert_skipped(result, self.plugin, "uninstalled optdepend")
                else:
                    self.assert_rejected(result, self.plugin, self.NO_PROOF)
                self.assertNotIn("pacman -Si", self.calls.read_text())

    def test_wrong_soname_or_similarly_named_package_does_not_prove_optionality(self):
        path = "/usr/lib/plugin.so"
        self.build_plugin(path)
        self.stub.unlink()
        for provides in ("liboptional.so=2-64", "liboptional.so=1-32", "liboptional.so"):
            with self.subTest(provides=provides):
                result = self.run_check([path], **self.optional_backend(provides))
                self.assert_rejected(result, path, self.NO_PROOF)
                self.assertIn("target pacman -Si -- backend", self.calls.read_text())
        result = self.run_check([path], local_db={"demo-aur-similar": {"OPTDEPENDS": ("backend: wrong",)}},
                                sync_provides={"backend": "liboptional.so=1-64"})
        self.assert_rejected(result, path, self.NO_PROOF)
        self.assertNotIn("pacman -Si", self.calls.read_text())

    def test_installed_package_soname_dependencies_make_a_module_required(self):
        for filename in ("libplugin.so.3", "libplugin.so", "different.so"):
            path = "/usr/lib/" + filename
            flags = ("-Wl,-soname,libplugin.so.3",) if filename == "different.so" else ()
            self.build_plugin(path, *flags)
            self.preupdate_file(path)
        self.stub.unlink()
        for filename in ("libplugin.so.3", "libplugin.so", "different.so"):
            deps = ("libplugin.so=3-64", "libplugin.so")
            if filename != "libplugin.so":
                deps += ("libplugin.so.3", "lib:libplugin.so.3")
            for dep in deps:
                with self.subTest(filename=filename, dep=dep):
                    settings = self.optional_backend()
                    settings["local_db"]["demo-aur-similar"] = {"DEPENDS": (dep,)}
                    path = "/usr/lib/" + filename
                    result = self.run_check([path], **settings)
                    self.assert_rejected(result, path, "required by another installed package")
                    self.assertNotIn("pacman -Si", self.calls.read_text())
                    self.assertNotIn("host ldd", self.calls.read_text())
        settings = self.optional_backend()
        settings["local_db"]["demo-aur"]["DEPENDS"] = ("libplugin.so=3-64",)
        path = "/usr/lib/libplugin.so.3"
        self.assert_skipped(self.run_check([path], **settings), path, "already-absent")

    def test_preupdate_symlink_and_escaped_parent_are_not_the_same_elf(self):
        self.build_plugin(self.plugin)
        outside = self.base / "outside"
        outside.mkdir()
        old = self.preupdate_file(self.plugin)
        inside = old.rename(old.with_name("renamed.so"))
        self.stub.unlink()
        old.symlink_to(inside.name)
        self.assert_rejected(self.run_check([self.plugin]), self.plugin, self.NO_PROOF)
        old.unlink()
        inside.rename(outside / old.name)
        old.parent.rmdir()
        old.parent.symlink_to(outside, target_is_directory=True)
        self.assert_rejected(self.run_check([self.plugin]), self.plugin, self.NO_PROOF)
        self.assertNotIn("host ldd", self.calls.read_text())

    def test_private_helper_referenced_by_basename_or_soname_is_required(self):
        for name, flags in (("libhelper.so", ()), ("different-filename.so", ("-Wl,-soname,libhelper.so",))):
            with self.subTest(name=name):
                helper_path = self.lib_dir / "demo-app" / name
                helper = "/" + helper_path.relative_to(self.root).as_posix()
                self.build_plugin(helper, *flags)
                self.preupdate_file(helper)
                helper_link = helper_path.parent / "libhelper.so"
                if flags:
                    helper_link.symlink_to(name)
                self.compile_elf(self.prog, "int plugin(void);\nint main(void) { return plugin(); }",
                                 "-L" + str(helper_path.parent), "-l:" + name,
                                 "-Wl,-rpath,$ORIGIN/../lib/demo-app", "-Wl,-rpath-link," + str(self.lib_dir))
                # The linked executable in the main package protects the helper in an extra artifact.
                self.builds_json.write_text(json.dumps({"demo-aur": {"extra_artifacts": [{"name": "demo-extra"}]}}))
                (self.base / "demo-extra.files").write_text(helper + "\n")
                missing = self.stub.with_suffix(".unused")
                self.stub.rename(missing)
                result = self.run_check(["/usr/bin/demo"])
                self.assert_rejected(result, helper, f"{self.soname} => not found", pkg="demo-extra")
                self.assertNotIn("host ldd", self.calls.read_text())
                missing.rename(self.stub)
                helper_path.unlink()
                if flags:
                    helper_link.unlink()

    def test_missing_backend_listed_in_target_is_not_an_uninstalled_backend(self):
        self.build_plugin(self.plugin)
        self.preupdate_file(self.plugin)
        sibling = (self.root / self.plugin.lstrip("/")).with_name(self.soname)
        self.stub.rename(sibling)
        reason = f"{self.soname} => not found"
        self.assert_rejected(self.run_check([self.plugin], **self.optional_backend()), self.plugin, reason)
        sibling.unlink()
        result = self.run_check([self.plugin], target_sonames=[self.soname], **self.optional_backend())
        self.assert_rejected(result, self.plugin, reason)

    def test_direct_needed_regression_hidden_by_the_first_loader_error(self):
        extra_name = "libprevious.so.1"
        extra = self.lib_dir / extra_name
        self.compile_elf(extra, "int previous(void) { return 1; }", "-shared", "-fPIC", "-nostdlib",
                         f"-Wl,-soname,{extra_name}")
        self.build_plugin(self.plugin, str(extra))
        self.stub.unlink()
        extra.unlink()
        error = (f"{self.plugin}: error while loading shared libraries: {self.soname}: "
                 "cannot open shared object file: No such file or directory")
        result = self.run_check([self.plugin], host_sonames=[extra_name], loader_error=error,
                                **self.optional_backend())
        self.assert_rejected(result, self.plugin, f"pre-update host provided: {extra_name}")
        result = self.run_check([self.plugin], host_sonames=[extra_name], target_sonames=[extra_name],
                                loader_error=error, **self.optional_backend())
        self.assert_skipped(result, self.plugin, "uninstalled optdepend")

    def test_live_host_loader_does_not_chroot_slash(self):
        machine = {"x86_64": 62, "aarch64": 183}.get(os.uname().machine, 0)
        cmd = locachy_transaction._aur_elf_resolve_cmd("/", 2, machine, self.plugin)
        self.assertIsNotNone(cmd)
        self.assertNotEqual(cmd[0], "chroot")
        self.assertEqual(cmd[-1], self.plugin)

    def test_elf_program_headers_in_both_classes_and_byte_orders(self):
        # These minimal headers isolate PT_INTERP parsing from the host's toolchain and ABI.
        path = self.base / "elf"
        for ei_class, layout, header_size, entry_size in ((1, "I", 52, 32), (2, "Q", 64, 56)):
            for encoding, endian in ((1, "<"), (2, ">")):
                for p_type in (1, 3):
                    with self.subTest(ei_class=ei_class, endian=endian, p_type=p_type):
                        ident = b"\x7fELF" + bytes((ei_class, encoding, 1)) + bytes(9)
                        header = struct.pack(endian + "HHI" + layout * 3 + "IHHHHHH", 3, 62, 1,
                                             0, header_size, 0, 0, header_size, entry_size, 1, 0, 0, 0)
                        path.write_bytes(ident + header + struct.pack(endian + "I", p_type) + bytes(entry_size - 4))
                        self.assertEqual(locachy_transaction._aur_elf_info(path), (ei_class, 62, 3, p_type == 3))


if __name__ == "__main__":
    unittest.main()
