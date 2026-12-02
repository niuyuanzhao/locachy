#!/usr/bin/env python3
"""Run locachy-build's chroot-stage logic with subprocess command doubles.
The stage's /run and state paths are rewritten only in a scratch script;
no mount, user switch, package manager or PKGBUILD execution takes place.
  python3 -B tools/test-local-build.py SCRATCH_PARENT
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None
SOURCE = Path(__file__).resolve().parents[1] / "link/locachy-build"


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
        self.command("python3", 'case "$*" in *"${LOCACHY_BUILD_PREPARE:-/no-plan}/plan.json"*) '
                     'exec "$TEST_PYTHON" "$@";; esac; '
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
        self.assertIn("aur_keys -I - aur-tool", calls)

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
        self.assertIn("command=python3 -I - lyrebird-proxy", calls)  # the AUR's answers: read by the build user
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
        start = text.index('\n# "NAME FINGERPRINT [NEEDED')
        helpers = text[start:text.index("\nPY\n}\n", start) + 5]
        mode = text[text.index('\nif [ "${1:-}" = --check-keys ]; then'):]
        mode = mode[:mode.index("\nfi\n") + 4]
        for region in (helpers, mode):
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
        probe = subprocess.run(["unshare", "--user", "--map-root-user", "--uts", "--pid", "--fork", "true"],
                               capture_output=True)
        if probe.returncode or not shutil.which("gpg"):
            self.skipTest("needs gpg and unprivileged user namespaces")

    def root(self, host, script):
        """script in a build root named host; its processes are killed with it. The
        name is set by sethostname(2) through Python, not hostname(1) (inetutils,
        which a build root may lack); a root whose name was not set exits 97
        before the script runs."""
        prelude = (f'home={self.home}\nas_builder() {{ env -i HOME="$home" PATH=/usr/bin:/bin "$@"; }}\n'
                   + self.functions
                   + f"python3 -c 'import socket, sys; socket.sethostname(sys.argv[1])' {host} "
                   + f'&& [ "$(uname -n)" = {host} ] || exit 97\n')
        return subprocess.run(["timeout", "120", "unshare", "--user", "--map-root-user", "--uts", "--pid", "--fork",
                               "--kill-child", "bash", "-c", prelude + script], capture_output=True, text=True)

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
    fixture root with compiled dynamic ELFs and shimmed chroot/pacman.

    The embedded program runs `chroot ROOT pacman -Qlq PKG`,
    `chroot ROOT readelf -d PATH`, and `chroot ROOT ldd PATH` (falling back
    from /usr/lib/ld-linux-*.so.* --list when that loader is absent inside
    the fixture root). A private bin directory prepended to PATH supplies:
      - `chroot`: drops ROOT, maps absolute guest paths into ROOT for
        readelf/ldd, and sets LD_LIBRARY_PATH to ROOT/usr/lib only for ldd
        so the host loader resolves the fixture's own shared-object stub;
      - `pacman`: handles `-Qlq PKG` by printing the fixture's listing file.
    """

    OPENER = 'python3 -I - "$root" "$name" "$run/sealed/builds.json" >>"$run/gate/$name/runner.log" 2>&1 <<\'PY\'\n'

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
        self.lib_dir = self.root / "usr/lib"
        self.bin_dir = self.root / "usr/bin"
        self.lib_dir.mkdir(parents=True)
        self.bin_dir.mkdir(parents=True)
        self.shim_bin = self.base / "shim-bin"
        self.shim_bin.mkdir()
        self.listing = self.base / "pacman-files.txt"
        self.builds_json = self.base / "builds.json"
        self.builds_json.write_text("{}\n")
        self.soname = "liblocachy_test_stub.so.1"
        self.stub = self.lib_dir / self.soname
        self.prog = self.bin_dir / "demo"
        self.build_fixture_elfs()
        self.install_shims()
        text = SOURCE.read_text()
        start = text.index(self.OPENER) + len(self.OPENER)
        self.check_program = text[start:text.index("\nPY\n", start)]

    def build_fixture_elfs(self):
        stub_c = self.base / "stub.c"
        stub_c.write_text("int locachy_test_stub(void) { return 42; }\n")
        prog_c = self.base / "prog.c"
        prog_c.write_text("int locachy_test_stub(void);\nint main(void) { return locachy_test_stub() - 42; }\n")
        stub_res = subprocess.run(
            [self.cc, "-shared", "-fPIC", f"-Wl,-soname,{self.soname}", str(stub_c), "-o", str(self.stub)],
            capture_output=True, text=True,
        )
        self.assertEqual(stub_res.returncode, 0, stub_res.stderr)
        # Disable --as-needed and RPATH so DT_NEEDED records only the soname and
        # resolution depends strictly on the fixture library directory.
        prog_res = subprocess.run(
            [self.cc, str(prog_c), "-Wl,--no-as-needed", str(self.stub), "-o", str(self.prog)],
            capture_output=True, text=True,
        )
        self.assertEqual(prog_res.returncode, 0, prog_res.stderr)

    def install_shims(self):
        # Use bash so mapped argument arrays preserve paths verbatim.
        chroot_shim = self.shim_bin / "chroot"
        chroot_shim.write_text(
            "#!/bin/bash\n"
            "set -euo pipefail\n"
            'root=$1; shift\n'
            'cmd=$1; shift\n'
            'if [ "$cmd" = pacman ]; then\n'
            '    exec "$cmd" "$@"\n'
            'fi\n'
            'args=()\n'
            'for a in "$@"; do\n'
            '    if [[ "$a" == /* ]]; then\n'
            '        args+=("$root$a")\n'
            '    else\n'
            '        args+=("$a")\n'
            '    fi\n'
            'done\n'
            'case "$cmd" in\n'
            '    readelf) exec readelf "${args[@]}" ;;\n'
            '    ldd) exec env LD_LIBRARY_PATH="$root/usr/lib" ldd "${args[@]}" ;;\n'
            '    *) echo "unexpected chroot command: $cmd" >&2; exit 98 ;;\n'
            'esac\n'
        )
        chroot_shim.chmod(0o755)
        pacman_shim = self.shim_bin / "pacman"
        pacman_shim.write_text(
            "#!/bin/sh\n"
            "set -eu\n"
            'if [ "${1:-}" = -Qlq ] && [ "${2:-}" = demo-aur ]; then\n'
            '    exec cat "$TEST_PACMAN_FILES"\n'
            'fi\n'
            'echo "unexpected pacman args: $*" >&2\n'
            'exit 97\n'
        )
        pacman_shim.chmod(0o755)

    def run_check(self, guest_paths):
        self.listing.write_text("".join(p + "\n" for p in guest_paths))
        env = dict(os.environ, PATH=str(self.shim_bin) + os.pathsep + os.environ["PATH"],
                   TEST_PACMAN_FILES=str(self.listing))
        return subprocess.run(
            [sys.executable, "-I", "-", str(self.root), "demo-aur", str(self.builds_json)],
            input=self.check_program, env=env, text=True, capture_output=True,
        )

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

    def test_unresolved_dt_needed_fails_and_names_file_and_library(self):
        self.stub.unlink()
        result = self.run_check(["/usr/bin/demo"])
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("aur-coinstall-elf-check: demo-aur: checked 1 dynamic ELF file(s) across demo-aur",
                      result.stdout)
        self.assertIn(f"demo-aur: /usr/bin/demo: {self.soname} => not found", result.stderr)


if __name__ == "__main__":
    unittest.main()
