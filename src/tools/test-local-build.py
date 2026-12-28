#!/usr/bin/env python3
"""Run locachy-build's chroot-stage logic with subprocess command doubles.
The stage's /run and state paths are rewritten only in a scratch script;
no mount, user switch, package manager or PKGBUILD execution takes place.
  python3 -B tools/test-local-build.py SCRATCH_PARENT
"""
import contextlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest import mock
from urllib.parse import parse_qs, unquote, urlparse

SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None
SOURCE = Path(__file__).resolve().parents[1] / "link/locachy-build"
sys.path.insert(0, str(SOURCE.parent))
import locachy_aur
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
        for sibling in ("locachy_aur.py", "locachy_config.py", "locachy_network.py", "locachy_rc.sh", "locachy_stack.py", "locachy_sys.py", "locachy_transaction.py", "locachy_upstream.py"):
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
                                'case "$1:${2:-}" in -T:*) shift; s=0; for d; do [ "$d" = installed ] || { echo "$d"; s=127; }; done; exit $s ;; '
                                '-Sp:aur-tool) exit 1 ;; -Qq:) echo example ;; -Q:) echo "base 1" ;; *) exit 0 ;; esac')
        self.command("pikaur", 'echo "pikaur $*" >>"$TEST_LOG"; '
                                'mkdir -p "$TEST_HOME/.cache/pikaur/pkg"; '
                                'echo dependency >"$TEST_HOME/.cache/pikaur/pkg/aur-tool-1-1-x86_64.pkg.tar.zst"')
        # aur_keys (the AUR's .SRCINFO of the AUR dependencies): TEST_AUR_KEYS.
        # Real python3 runs plan.json helpers and the locked key notice updates.
        self.command("python3", 'case "$*" in '
                     '*"locachy_transaction.py"*|*"locachy_sys.py arch "*|*"${LOCACHY_BUILD_PREPARE:-/no-plan}/plan.json"*|*"untrusted-keys"*) exec "$TEST_PYTHON" "$@" ;; '
                     '*"locachy_aur.py resolve-deps"*) '
                     '  echo "aur_resolve_deps $*" >>"$TEST_LOG"; '
                     '  if [ -n "${TEST_AUR_RESOLVE+x}" ]; then printf "%b" "$TEST_AUR_RESOLVE"; '
                     '  elif case "$*" in *--include-roots*) true ;; *) false ;; esac; then '
                     '    seen=0; for a do '
                     '      if [ "$seen" = 1 ]; then case "$a" in --*) ;; *) printf "%s\\n" "$a" ;; esac; '
                     '      elif [ "$a" = resolve-deps ]; then seen=1; fi; '
                     '    done; '
                     '  fi ;; '
                     '*"locachy_aur.py patched"*) '
                     '  echo "aur_patched $*" >>"$TEST_LOG"; printf "%b" "${TEST_AUR_PATCHED:-}" ;; '
                     '*) cat >/dev/null; echo "aur_keys $*" >>"$TEST_LOG"; printf "%b" "${TEST_AUR_KEYS:-}" ;; '
                     'esac')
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
        # The package's log has when makepkg itself began and ended (tools/UPDATES.md).
        self.assertRegex(result.stdout, r"(?s)example: makepkg start \d+\.\d+\n.*example: makepkg end \d+\.\d+\n")
        self.assertEqual((self.home / "local/example/guard.patch").read_text(), "patch data\n")
        self.assertTrue((self.handover / "example-1-1-x86_64.pkg.tar.zst").is_file())
        self.assertTrue((self.handover / "aur-tool-1-1-x86_64.pkg.tar.zst").is_file())
        self.assertIn("makepkg --printsrcinfo", calls)
        self.assertIn("locachy_aur.py keys aur-tool", calls)

    def test_another_architecture_builds_archs_recipes_and_assumes_its_own_packages(self):
        """A tracked recipe that names only x86_64 is built all the same (makepkg --ignorearch), with this
        architecture's dependencies, on a base for which pacman is told of its kernel's initramfs generator
        too. x86-64 has neither."""
        plan = self.root / "plan"
        plan.mkdir()
        (plan / "plan.json").write_text(json.dumps({"recipes": {"example": {"candidate": {"package_version": "1-1"}}}}))
        self.env["LOCACHY_BUILD_PREPARE"] = str(plan)
        facts = (SOURCE.with_name("locachy_sys.py")).read_text()
        self.assertEqual(facts.count("\nimport os\n"), 1)
        for arch, assumed, flags, dependency, other in (
                ("x86_64", "--assume-installed initramfs", "", "repo-lib", "wrong-arch"),
                ("aarch64", "--assume-installed initramfs --assume-installed mkinitcpio=99", "--ignorearch ",
                 "wrong-arch", "repo-lib")):
            with self.subTest(arch=arch):
                self.command("uname", f"echo {arch}")
                self.script.with_name("locachy_sys.py").write_text(facts.replace(
                    "\nimport os\n", f'\nimport os\nos.uname = lambda: os.uname_result(("Linux", "fixture", "1", "1", "{arch}"))\n'))
                self.log.unlink(missing_ok=True)
                result = self.run_stage()
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                calls = self.log.read_text()
                self.assertIn(f"pacman -Su --noscriptlet --noconfirm --ignore example {assumed} --assume-installed example=1-1\n", calls)
                self.assertIn(f"makepkg {flags}--force --noconfirm HOME=", calls)
                installed = next(c for c in calls.splitlines() if c.startswith("pacman -S --needed --noconfirm --asdeps "))
                self.assertIn(dependency, installed.split())
                self.assertNotIn(other, installed.split())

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
        self.assertEqual((self.bdir / "untrusted-keys.lock").stat().st_mode & 0o777, 0o600)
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

    def test_trust_key_asks_for_the_board_kernels_key_and_leaves_gnupg_out(self):
        """The key the board's kernel comes with is not an OpenPGP one: shown with its owner, asked for, accepted in
        its own place; no key server and no keyring. Other fingerprints of its length still are GnuPG's."""
        board, other = "AB" * 32, "CD" * 32
        accepted = self.root / "accepted"
        self.script.with_name("locachy_board.py").write_text(
            "from types import SimpleNamespace\n"
            f"offered_key = lambda: SimpleNamespace(fingerprint={board.lower()!r}, owner='Acme Linux', path='/keys/acme.pub')\n"
            f"accept_key = lambda fingerprint: open({str(accepted)!r}, 'a').write(fingerprint + '\\n')\n")
        self.command("getent", 'exit 0')
        self.command("gpgconf", ':')
        self.command("curl", 'exit 22')
        self.command("gpg", 'echo "gpg $*" >>"$TEST_LOG"; case "$*" in *--recv-keys*|*--list-keys*) exit 2 ;; esac')
        env = dict(self.env)
        env.pop("LOCACHY_BUILD_STAGE")
        listed = self.bdir / "untrusted-keys"
        listed.write_text(f"linux-board {board}\nlyrebird-proxy {other}\n")
        trust = lambda answer, *keys: subprocess.run(["bash", str(self.script), "--trust-key", *keys],
                                                     env=env, text=True, capture_output=True, input=answer)
        result = trust("n\n", board.lower())
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn(f"{board}: the key of Acme Linux (/keys/acme.pub)", result.stdout)
        self.assertIn("its owner can replace the kernel", result.stdout)
        self.assertIn(f"{board}: not trusted", result.stdout)
        self.assertFalse(accepted.exists())
        self.assertIn(board, listed.read_text())
        result = trust("y\n", board)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(f"{board}: trusted", result.stdout)
        self.assertEqual(accepted.read_text(), board + "\n")
        self.assertEqual(listed.read_text(), f"lyrebird-proxy {other}\n")
        self.assertNotIn(board, self.log.read_text() if self.log.exists() else "")  # nothing asked GnuPG about it
        result = trust("y\n", other)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn(f"{other}: no keyserver gave it", result.stdout)
        self.assertIn(f"--recv-keys {other}", self.log.read_text())
        self.assertEqual(accepted.read_text(), board + "\n")

    def test_trust_key_uses_recipe_pgp_key_and_reports_uidless_keyserver_honestly(self):
        key = "0365461DD812EA3A40C43C62D7D87F1F4D766DC1"
        records = self.root / "records"
        self.script.write_text(self.script.read_text().replace("records=/var/lib/locachy/local-packages", f"records={records}"))
        self.command("getent", 'exit 0')
        self.command("gpgconf", ':')
        # Block real network in locachy_network's curl helper for the negative case.
        self.command("curl", 'exit 22')
        # Fake gpg: keys.openpgp.org returns a UID-less key (exits 0, imports nothing);
        # keyserver.ubuntu.com returns 404 (exit 2); --homedir --import loads keys into
        # a per-homedir file while builder --import (no --homedir) writes TEST_KEYRING.
        self.command("gpg", 'echo "gpg $*" >>"$TEST_LOG"\n'
                            'hd=; prev=\n'
                            'for a do [ "$prev" = --homedir ] && hd=$a; prev=$a; k=$a; done\n'
                            'case "$*" in\n'
                            '*--keyserver*keys.openpgp.org*--recv-keys*)\n'
                            '  if [ -n "$hd" ] && grep -qx "$k" "$hd/keys" 2>/dev/null; then exit 0; fi\n'
                            '  echo "gpg: key ${k:24}: new key but contains no user ID - skipped" >&2\n'
                            '  echo "gpg:           w/o user IDs: 1" >&2; exit 0 ;;\n'
                            '*--keyserver*keyserver.ubuntu.com*--recv-keys*) exit 2 ;;\n'
                            '*--homedir*--import*) sed "s/^key //" >>"$hd/keys" ;;\n'
                            '*--homedir*--with-colons*) [ -n "$hd" ] && grep -qx "$k" "$hd/keys" 2>/dev/null && echo "fpr:::::::::$k:" || exit 2 ;;\n'
                            '*--homedir*--fingerprint*) echo "pub   ed25519 2026-12-02"; echo "uid   Upstream <u@example.test>" ;;\n'
                            '*--homedir*--export*) echo "key $k" ;;\n'
                            '*--import*) sed "s/^key //" >>"$TEST_KEYRING" ;;\n'
                            '*--list-keys*) grep -qx "$k" "$TEST_KEYRING" ;;\n'
                            'esac')
        env = dict(self.env)
        env.pop("LOCACHY_BUILD_STAGE")
        (self.bdir / "untrusted-keys").write_text(f"demo {key}\n")

        # Without a local keys/pgp file, a UID-less keyserver copy is reported honestly
        # rather than misreported as "gave another key".
        result = subprocess.run(["bash", str(self.script), "--trust-key", key],
                                env=env, text=True, capture_output=True, input="y\n")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("returned a key with no user ID (skipped by gpg)", result.stdout)
        self.assertNotIn("gave another key", result.stdout)
        self.assertEqual(self.keyring.read_text().split(), [])

        # With the sealed upstream keys/pgp/<FPR>.asc on disk, --trust-key loads it,
        # merges keyserver updates, asks [y/N], and trusts only on y.
        asc = records / "upstream/demo/candidates/deadbeef/upstream/keys/pgp" / f"{key}.asc"
        asc.parent.mkdir(parents=True)
        asc.write_text(f"key {key}\n")
        result = subprocess.run(["bash", str(self.script), "--trust-key", key],
                                env=env, text=True, capture_output=True, input="n\n")
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("from recipe keys/pgp, keys.openpgp.org:", result.stdout)
        self.assertIn(key + ": not trusted", result.stdout)
        self.assertEqual(self.keyring.read_text().split(), [])

        result = subprocess.run(["bash", str(self.script), "--trust-key", key],
                                env=env, text=True, capture_output=True, input="y\n")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(key + ": trusted", result.stdout)
        self.assertEqual(self.keyring.read_text().split(), [key])
        self.assertEqual((self.bdir / "untrusted-keys").read_text(), "")

        # Unit-test locachy_aur.key_file Arch GitLab and AUR upstream fallbacks directly.
        untrusted = self.bdir / "untrusted-keys"
        untrusted.write_text(f"libinput {key}\n")
        fetched_urls = []
        data = locachy_aur.key_file(
            key, self.root / "empty-records", SOURCE.parents[1] / "pkgbuilds", untrusted,
            fetch_upstream=lambda url, **_: (fetched_urls.append(url), b"ARMORED-KEY")[1],
        )
        self.assertEqual(data, b"ARMORED-KEY")
        self.assertEqual(fetched_urls, [
            "https://gitlab.archlinux.org/api/v4/projects/archlinux%2Fpackaging%2Fpackages%2Flibinput"
            f"/repository/files/keys%2Fpgp%2F{key}.asc/raw?ref=main"
        ])
        untrusted.write_text(f"split-pkg {key}\n")
        aur_urls = []
        def fake_aur_get(url):
            aur_urls.append(url)
            if "/rpc/v5/info" in url:
                return json.dumps({"results": [{"Name": "split-pkg", "PackageBase": "split-base"}]})
            return "AUR-ARMORED-KEY"
        data = locachy_aur.key_file(
            key, self.root / "empty-records", self.root / "empty-recipes", untrusted, get=fake_aur_get
        )
        self.assertEqual(data, b"AUR-ARMORED-KEY")
        self.assertIn(f"https://aur.archlinux.org/cgit/aur.git/plain/keys/pgp/{key}.asc?h=split-base", aur_urls)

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
        """The helpers every key lookup runs (check_keys, run_aur_capture) and the
        --check-keys mode: GnuPG only lists keys there; no keyserver, import or
        trust operation, and no variable or option that skips the lookup."""
        text = SOURCE.read_text()
        start = text.index("\ncheck_keys() {")
        helpers = text[start:text.index("\n# Capture output of an AUR helper call", start)]
        capture = text[text.index("\nrun_aur_capture() {"):]
        capture = capture[:capture.index("\n}\n") + 3]
        aur_module = (SOURCE.parent / "locachy_aur.py").read_text()
        mode = text[text.index('\nif [ "${1:-}" = --check-keys ]; then'):]
        mode = mode[:mode.index("\nfi\n") + 4]
        for region in (helpers, capture, aur_module, mode):
            code = "\n".join(line for line in region.splitlines() if not line.lstrip().startswith("#"))
            for word in ("--import", "--recv-keys", "--trust", "--lsign", "--keyserver", "--edit-key",
                         "--skippgpcheck", "LOCACHY_"):
                self.assertNotIn(word, code)
            for call in re.findall(r"\bgpg\b[^\n]*", code):
                self.assertTrue(call.startswith("gpg --batch --list-keys"), call)
        self.assertIn("gpg --batch --list-keys", helpers)
        # The lookup's answer: exit 4 (a provider to choose) passes through,
        # any other failure stops the run; only an answer is checked.
        self.assertIn('run_aur_capture keys "$failed" keys "${lookup[@]}" "${providers_opt[@]}" "$@"', mode)
        self.assertIn('cmd=("${aur_runner[@]}" python3 -I "$helper" keys) ;;', capture)
        self.assertIn('helper=$4/link/locachy_aur.py', capture)
        self.assertIn('_out=$("${cmd[@]}" "$@") || _rc=$?', capture)
        self.assertIn('if [ "$_rc" -eq 4 ]; then', capture)
        self.assertIn('[ "$_rc" -eq 0 ] || die "$_msg"', capture)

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

    def test_pool_takes_declared_tools_and_no_build_step_and_defers_the_rest(self):
        # The makepkg configuration check runs makepkg's own library.
        if not Path("/usr/share/makepkg/util/config.sh").is_file():
            self.skipTest("makepkg is not installed here")
        fifo = self.root / "jobserver"
        os.mkfifo(fifo)
        config = self.root / "makepkg.conf"
        text = self.script.read_text().replace("/run/locachy-jobserver", str(fifo))
        text = text.replace("/run/locachy-makepkg.conf", str(config))
        # The target's Ninja and Cargo: these fixtures, found on PATH.
        self.script.write_text(text.replace('"/usr/bin/$kind"', '"$kind"'))
        self.command("ninja", "echo 1.12.1")
        self.command("cargo", 'echo "cargo 1.83.0 (5ffbef321 2024-10-29)"')
        # No AUR dependency: a pooled worker would defer that for its own reason.
        self.info.write_text("pkgbase = example\npkgver = 1\npkgrel = 1\n\tdepends = installed\npkgname = example\n")

        def build(kind):
            self.log.unlink(missing_ok=True)
            env = dict(self.env, LOCACHY_BUILD_JOBSERVER=str(fifo), LOCACHY_BUILD_REPO_ONLY="1",
                       LOCACHY_BUILD_JOBSERVER_KIND=kind)
            return subprocess.run(["bash", str(self.script), "--local", "example"],
                                  env=env, text=True, capture_output=True, stdin=subprocess.DEVNULL)

        deferred = build("")
        self.assertEqual(deferred.returncode, 76, deferred.stdout + deferred.stderr)
        self.assertIn('example: serial build required: its upstream.json declares no "jobserver"', deferred.stderr)
        self.assertNotIn("makepkg --force", self.log.read_text())
        self.assertFalse(config.exists())

        pooled = build("none")
        self.assertEqual(pooled.returncode, 0, pooled.stdout + pooled.stderr)
        self.assertIn("example: using the shared FIFO jobserver", pooled.stdout)
        self.assertIn(f"makepkg --config {config} --force --noconfirm", self.log.read_text())
        settings = config.read_text()
        self.assertIn(f"--jobserver-auth=fifo:{fifo}", settings)
        self.assertIn("CARGO_BUILD_JOBS=1", settings)
        self.assertTrue((self.handover / "example-1-1-x86_64.pkg.tar.zst").is_file())

        old_ninja = build("ninja")
        self.assertEqual(old_ninja.returncode, 76, old_ninja.stdout + old_ninja.stderr)
        self.assertIn("target ninja 1.12.1 lacks FIFO jobserver support (need 1.13.0 or newer)", old_ninja.stderr)
        cargo = build("cargo")
        self.assertEqual(cargo.returncode, 0, cargo.stdout + cargo.stderr)
        # Cargo borrows its jobs from the pool: no single-job cap for it.
        self.assertNotIn("CARGO_BUILD_JOBS", config.read_text())

    def test_install_exact_artifact_resolves_repo_runtime_deps_in_netns(self):
        # Execute only the real installation tail, not mounts or a build.
        # The namespace/file paths are private fixtures in this script.
        text = SOURCE.read_text()
        marker = '\nif [ "$request" = local ]; then\n    name=$2\n    if [ "$inst" = 1 ]; then'
        # The script's own way to the network (its net, set at the top), then the tail.
        net = re.search(r"^net=\(\)\n[^\n]*\n", text, re.M).group(0)
        tail = net + marker + text.split(marker, 1)[1]
        tail = tail.replace('/run/netns/locachy-net', str(self.root / "netns"))
        (self.root / "netns").touch()
        records = self.root / "records"
        records.mkdir()
        (records / "example.build.json").write_text('{"version":"1-1"}')
        artifact = self.handover / "example-1-1-x86_64.pkg.tar.zst"
        artifact.write_text("package")
        install_script = self.root / "install-local"
        install_script.write_text('#!/bin/bash\nset -euo pipefail\n'
                                  f'request=local; inst=1; artifact={artifact}; artifacts=({artifact}); '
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

    def test_aur_build_prebuilds_preferred_providers_before_pikaur_sw(self):
        """Normal AUR builds resolve and build+install preferred AUR dep
        providers in topological order before pikaur -Sw, and still stop on
        untrusted keys before resolving or building anything."""
        self.env["TEST_AUR_RESOLVE"] = "leaf-bin\\nmid-bin\\n"
        self.command("gpgconf", ":")
        key = "3C2C43D9447D5938EF4551EBE23B7E70B467F0BF"
        self.env["TEST_AUR_KEYS"] = f"leaf-bin {key}\\n"
        stopped = subprocess.run(["bash", str(self.script), "demo-app"],
                                 env=self.env, text=True, capture_output=True)
        self.assertEqual(stopped.returncode, 3, stopped.stdout + stopped.stderr)
        stopped_calls = self.log.read_text()
        self.assertNotIn("aur_resolve_deps", stopped_calls)
        self.assertNotIn("pikaur ", stopped_calls)

        self.log.unlink()
        (self.handover / "untrusted-keys").unlink()
        self.keyring.write_text(key + "\n")
        result = subprocess.run(["bash", str(self.script), "demo-app"],
                                env=self.env, text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.log.read_text()
        pre_leaf = (f"pikaur -S --aur --noconfirm --asdeps --user-id 123 --group-id 123 --home-dir {self.home} "
                    f"--build-gpgdir {self.home}/.gnupg leaf-bin")
        pre_mid = (f"pikaur -S --aur --noconfirm --asdeps --user-id 123 --group-id 123 --home-dir {self.home} "
                   f"--build-gpgdir {self.home}/.gnupg mid-bin")
        main_sw = (f"pikaur -Sw --aur --noconfirm --user-id 123 --group-id 123 --home-dir {self.home} "
                   f"--build-gpgdir {self.home}/.gnupg demo-app")
        self.assertIn(pre_leaf, calls)
        self.assertIn(pre_mid, calls)
        self.assertIn(main_sw, calls)
        self.assertLess(calls.index("aur_keys "), calls.index("aur_resolve_deps "))
        self.assertLess(calls.index(pre_leaf), calls.index(pre_mid))
        self.assertLess(calls.index(pre_mid), calls.index(main_sw))

    def test_aur_build_checks_runtime_deps_of_requested_packages_only(self):
        """pikaur hands over every split output; a sibling nobody requested (a
        lib32-* output while multilib is off) must not fail the AUR build with
        its runtime depends, while a missing one of the requested package still does."""
        if not shutil.which("bsdtar"):
            self.skipTest("bsdtar not on PATH")
        self.command("gpgconf", ":")
        fixtures = self.root / "fixtures"
        fixtures.mkdir()
        write_pkg = AurProvidesResolution.write_pkg
        write_pkg(self, fixtures, "lib32-demo-app-1-1-x86_64.pkg.tar.zst", "lib32-demo-app", "1-1", depends=["lib32-gone"])
        self.env["TEST_FIXTURES"] = str(fixtures)
        self.command("pikaur", 'echo "pikaur $*" >>"$TEST_LOG"; mkdir -p "$TEST_HOME/.cache/pikaur/pkg"; '
                               'cp "$TEST_FIXTURES"/*.pkg.tar.zst "$TEST_HOME/.cache/pikaur/pkg/"')
        self.command("pacman", 'echo "pacman $*" >>"$TEST_LOG"; '
                               'case "$1:$*" in -T:*) exit 127 ;; -Sp:*-gone*) exit 1 ;; *) exit 0 ;; esac')
        for depends, status in ((["repo-lib"], 0), (["repo-lib", "demo-gone"], 1)):
            with self.subTest(depends=depends):
                write_pkg(self, fixtures, "demo-app-1-1-x86_64.pkg.tar.zst", "demo-app", "1-1", depends=depends)
                self.log.unlink(missing_ok=True)
                result = subprocess.run(["bash", str(self.script), "demo-app"], stdin=subprocess.DEVNULL,
                                        env=self.env, text=True, capture_output=True)
                self.assertEqual(result.returncode, status, result.stdout + result.stderr)
                calls = self.log.read_text()
                self.assertNotIn("lib32-gone", calls + result.stdout + result.stderr)
                if status:
                    self.assertIn("resolve-deps --include-roots demo-gone", calls)
                    self.assertIn("unresolved runtime AUR dependencies after build: demo-gone", result.stderr)
                else:
                    self.assertNotIn("--include-roots", calls)

    def test_local_build_resolves_virtual_aur_dep_before_keys_and_pikaur(self):
        self.info.write_text("pkgbase = example\npkgver = 1\npkgrel = 1\n"
                             "\tdepends = virt-rt>=2\npkgname = example\n")
        self.command("pacman", 'echo "pacman $*" >>"$TEST_LOG"; '
                               'case "$1:$2" in -T:*) shift; s=0; for d; do [ "$d" = installed ] || { echo "$d"; s=127; }; done; exit $s ;; -Sp:virt-rt*) exit 1 ;; *) exit 0 ;; esac')
        self.env["TEST_AUR_RESOLVE"] = "virt-rt-bin\\n"
        result = self.run_stage()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.log.read_text()
        self.assertIn("locachy_aur.py resolve-deps --include-roots virt-rt>=2", calls)
        self.assertIn("locachy_aur.py keys virt-rt-bin", calls)
        self.assertIn(f"pikaur -S --aur --noconfirm --user-id 123 --group-id 123 --home-dir {self.home} "
                      f"--build-gpgdir {self.home}/.gnupg virt-rt-bin", calls)
        self.assertLess(calls.index("resolve-deps --include-roots virt-rt>=2"),
                        calls.index("locachy_aur.py keys virt-rt-bin"))

    def test_broken_pikaur_falls_back_to_makepkg_bootstrap(self):
        """If host Python upgraded and broke pikaur, locachy-build detects the
        probe failure and rebuilds unpatched packages via makepkg (build_one)."""
        self.command("gpgconf", ":")
        self.command("pikaur", 'echo "pikaur $*" >>"$TEST_LOG"; echo "ModuleNotFoundError: pikaur" >&2; exit 1')
        self.command("git", 'echo "git $*" >>"$TEST_LOG"; for d; do :; done; mkdir -p "$d"')
        self.command("makepkg",
                     'echo "makepkg $*" >>"$TEST_LOG"; '
                     'if [ "${1:-}" = --printsrcinfo ]; then '
                     '  printf "pkgbase = pikaur\\npkgname = pikaur\\n\\tdepends = pyalpm\\n"; '
                     'else printf rebuilt >"$PKGDEST/pikaur-1.34-1-any.pkg.tar.zst"; fi')
        self.command("pacman", 'echo "pacman $*" >>"$TEST_LOG"; '
                               'case "$1:$2" in -T:*) exit 0 ;; *) exit 0 ;; esac')
        result = subprocess.run(["bash", str(self.script), "pikaur"],
                                env=self.env, text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        calls = self.log.read_text()
        self.assertIn("pikaur --version", calls)
        self.assertNotIn("pikaur -Sw", calls)
        self.assertIn("git clone -q --depth=1 -- https://aur.archlinux.org/pikaur.git", calls)
        self.assertIn("makepkg -f --noconfirm --nocheck", calls)
        self.assertTrue((self.handover / "pikaur-1.34-1-any.pkg.tar.zst").is_file())

    def test_locachy_app_files_listing_fails_closed(self):
        app_text = SOURCE.with_name("locachy-app").read_text()
        self.assertNotIn("mapfile -t files < <(/usr/local/bin/locachy-build --files", app_text)
        marker = '            if [ $# -gt 0 ]; then\n                listing=$(/usr/local/bin/locachy-build --files'
        self.assertIn(marker, app_text)
        start = app_text.index(marker)
        end = app_text.index('                $in_build pacman -D --asexplicit', start)
        snippet = app_text[start:end]
        for label, body, expect_ok in (("partial-error", 'echo /partial.pkg.tar.zst\nexit 1\n', False),
                                       ("empty-success", 'exit 0\n', False),
                                       ("valid-listing", 'echo /ok.pkg.tar.zst\nexit 0\n', True)):
            with self.subTest(case=label):
                stub = self.root / f"stub-build-{label}"
                stub.write_text("#!/bin/sh\n" + body)
                stub.chmod(0o755)
                block = snippet.replace("/usr/local/bin/locachy-build", str(stub))
                inner = (f"root={self.root}\nin_build=\ncache_args=()\n"
                         'pacman() { echo "pacman $*" >>"$TEST_LOG"; }\n'
                         + block + "\nfi\n")
                if self.log.exists():
                    self.log.unlink()
                res = subprocess.run(["bash", "-euc", inner, "bash", "demo-app"],
                                     env=self.env, text=True, capture_output=True)
                if expect_ok:
                    self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
                    self.assertIn("pacman -U --needed --noconfirm --asdeps /ok.pkg.tar.zst", self.log.read_text())
                else:
                    self.assertNotEqual(res.returncode, 0, res.stdout + res.stderr)
                    self.assertFalse(self.log.exists())


class KeyringPath(unittest.TestCase):
    def test_installer_key_root_uses_the_already_open_home(self):
        text = SOURCE.read_text()
        functions = ''.join(text[text.index(f"\n{name}() {{"):].split("\n}\n", 1)[0] + "\n}\n"
                            for name in ("keyring_open", "keyring_close"))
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
''' + functions + "keyring_open\n"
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
        self.assertIn("check-pkg-elfs", SOURCE.read_text())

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
            [sys.executable, "-IB", str(SOURCE.with_name("locachy_transaction.py")), "check-pkg-elfs",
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

    def test_check_pkg_elfs_fails_closed_for_local_package_with_unresolved_library(self):
        self.assertIn("check-pkg-elfs", SOURCE.read_text())
        self.stub.unlink()
        (self.base / "local-pkg.files").write_text("/usr/bin/demo\n")
        local = self.root / "var/lib/pacman/local"
        if local.exists():
            shutil.rmtree(local)
        desc = local / "local-pkg-1-1/desc"
        desc.parent.mkdir(parents=True)
        desc.write_text("%NAME%\nlocal-pkg\n\n%VERSION%\n1-1\n\n")
        env = dict(os.environ, PATH=str(self.shim_bin) + os.pathsep + os.environ["PATH"],
                   TEST_BASE=str(self.base), TEST_LOADER_ERROR="", TEST_HOST_LOADER_ERROR="",
                   TEST_READ_ELF_FAILURE="", LOCACHY_ELF_CHECK_HOST_ROOT=str(self.host_root))
        res = subprocess.run(
            [sys.executable, "-IB", str(SOURCE.with_name("locachy_transaction.py")), "check-pkg-elfs",
             str(self.root), "local-pkg"],
            env=env, text=True, capture_output=True,
        )
        self.assert_rejected(res, "/usr/bin/demo", f"{self.soname} => not found", pkg="local-pkg")


class AurProvidesResolution(unittest.TestCase):
    """Zero-guess AUR provides resolution, recorded provider choices, stale
    choice refusal, key lookup of resolved providers, CLI exit-4 propagation,
    and cached-files resolution."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="aur-provides-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)

    def make_get(self, catalog, srcinfo=None):
        srcinfo = srcinfo or {}

        def fake_get(url):
            parsed = urlparse(url)
            if parsed.path == "/rpc/v5/info":
                names = parse_qs(parsed.query).get("arg[]", [])
                return json.dumps({"version": 5, "type": "multiinfo",
                                   "results": [catalog[n] for n in names if n in catalog]})
            if parsed.path.startswith("/rpc/v5/search/"):
                term = unquote(parsed.path.split("/rpc/v5/search/", 1)[1])
                if parse_qs(parsed.query).get("by") == ["provides"]:
                    hits = [pkg for pkg in catalog.values()
                            if any(p.partition("=")[0] == term for p in pkg.get("Provides", ()))]
                    return json.dumps({"version": 5, "type": "search", "results": hits})
            if parsed.path == "/cgit/aur.git/plain/.SRCINFO":
                base = parse_qs(parsed.query).get("h", [""])[0]
                if base in srcinfo:
                    return srcinfo[base]
            raise AssertionError(f"unexpected AUR URL: {url}")

        return fake_get

    def pkg(self, name, version="1.0-1", *, base=None, depends=(), provides=(),
            votes=10, popularity=1.0, out_of_date=None, description=""):
        return {
            "Name": name,
            "PackageBase": base or name,
            "Version": version,
            "Depends": list(depends),
            "Provides": list(provides),
            "NumVotes": votes,
            "Popularity": popularity,
            "OutOfDate": out_of_date,
            "Description": description,
        }

    def test_providers_file_read_set_clear_and_validation(self):
        conf = self.root / "aur-providers.conf"
        self.assertEqual(locachy_aur.read_providers(conf), {})
        locachy_aur.set_provider("rt", "rt-prebuilt", conf)
        locachy_aur.set_provider("helper", "helper-alt", conf)
        self.assertEqual(locachy_aur.read_providers(conf), {"rt": "rt-prebuilt", "helper": "helper-alt"})
        locachy_aur.set_provider("rt", "rt-source", conf)
        self.assertEqual(locachy_aur.read_providers(conf), {"rt": "rt-source", "helper": "helper-alt"})
        locachy_aur.set_provider("rt", None, conf)
        self.assertEqual(locachy_aur.read_providers(conf), {"helper": "helper-alt"})
        for bad_cap, bad_pkg in (("../bad", "ok"), ("ok", "bad/pkg"), ("-opt", "ok"), ("", "ok")):
            with self.assertRaises(ValueError):
                locachy_aur.set_provider(bad_cap, bad_pkg, conf)

    def test_dep_satisfied_by_version_and_provides_rules(self):
        self.assertTrue(locachy_aur.dep_satisfied_by("rt>=2.0", "rt", "2.0-1"))
        self.assertTrue(locachy_aur.dep_satisfied_by("rt=2.0", "rt", "2.0-3"))
        self.assertFalse(locachy_aur.dep_satisfied_by("rt=2.0-1", "rt", "2.0-3"))
        self.assertTrue(locachy_aur.dep_satisfied_by("rt>=2.0", "rt-prebuilt", "2.1-1", ["rt=2.1"]))
        self.assertFalse(locachy_aur.dep_satisfied_by("rt>=2.0", "rt-prebuilt", "2.1-1", ["rt=1.9"]))
        self.assertTrue(locachy_aur.dep_satisfied_by("rt", "rt-prebuilt", "2.1-1", ["rt"]))
        self.assertFalse(locachy_aur.dep_satisfied_by("rt>=2.0", "rt-prebuilt", "2.1-1", ["rt"]))

    def test_single_provides_candidate_resolves_automatically(self):
        only_one = {"electron45-bin": self.pkg("electron45-bin", "45.0-1", provides=["electron45=45.0"])}
        got = locachy_aur.resolve_aur_packages(["electron45>=45.0"], strict=True, providers={},
                                               get=self.make_get(only_one))
        self.assertEqual(got["electron45>=45.0"]["Name"], "electron45-bin")

    def test_multiple_candidates_never_guess_and_respect_recorded_choice(self):
        catalog = {
            "virt": self.pkg("virt", "2.0-1", votes=20, popularity=2.0, description="Source\tbuild"),
            "virt-prebuilt": self.pkg("virt-prebuilt", "2.0-1", provides=["virt=2.0"],
                                      votes=100, popularity=5.0, description="Prebuilt\nruntime"),
            "virt-alt": self.pkg("virt-alt", "2.0-1", provides=["virt=2.0"],
                                 votes=50, out_of_date=1700000000, description="Outdated fork"),
        }
        get = self.make_get(catalog)
        with self.assertRaises(locachy_aur.AmbiguousProviderError) as ctx:
            locachy_aur.resolve_aur_packages(["virt>=2.0"], strict=True, providers={}, get=get)
        self.assertEqual(len(ctx.exception.ambiguous), 1)
        cap, spec, ordered, previous = ctx.exception.ambiguous[0]
        self.assertEqual((cap, spec, previous), ("virt", "virt>=2.0", ""))
        self.assertEqual([p["Name"] for p in ordered], ["virt-prebuilt", "virt", "virt-alt"])
        formatted = locachy_aur.format_provider_choices(ctx.exception.ambiguous)
        self.assertEqual(formatted.splitlines(), [
            "AUR provider to choose: virt virt>=2.0",
            "AUR provider option: virt\tvirt-prebuilt\t2.0-1\t100\t0\tPrebuilt runtime",
            "AUR provider option: virt\tvirt\t2.0-1\t20\t0\tSource build",
            "AUR provider option: virt\tvirt-alt\t2.0-1\t50\t1\tOutdated fork",
        ])

        # Recording a choice picks that package even when another has more votes or a -bin name.
        for chosen in ("virt", "virt-alt", "virt-prebuilt"):
            res = locachy_aur.resolve_aur_packages(["virt>=2.0"], strict=True,
                                                   providers={"virt": chosen}, get=get)
            self.assertEqual(res["virt>=2.0"]["Name"], chosen)

    def test_a_package_an_app_configuration_names_is_chosen_already(self):
        """An app built again alone finds the providers its configuration names; two apps that name two still ask."""
        conf = self.root / "containers"
        conf.mkdir()
        get = self.make_get({"rt": self.pkg("rt", "2.0-1"),
                             "rt-fast": self.pkg("rt-fast", "2.0-1", provides=["rt=2.0"], votes=90)})
        pick = lambda choices={}: locachy_aur.resolve_aur_packages(["rt>=2.0"], strict=True, providers=choices, get=get)["rt>=2.0"]["Name"]
        with mock.patch.object(locachy_aur.locachy_config, "APP_CONFIGS", str(conf)):
            self.assertRaises(locachy_aur.AmbiguousProviderError, pick)
            (conf / "one.conf").write_text('package="app"\nextras="other rt-fast"\noptional="rt"\n')
            self.assertEqual(pick(), "rt-fast")
            self.assertEqual(locachy_aur.chosen_provider("rt", {"rt": 1, "rt-fast": 2}, {}), "rt-fast")
            self.assertEqual(pick({"rt": "rt"}), "rt")  # a recorded choice comes first
            (conf / "two.conf").write_text('package="rt"\n')
            self.assertRaises(locachy_aur.AmbiguousProviderError, pick)

    def test_stale_recorded_choice_reprompts_with_one_or_many_candidates(self):
        # Recorded choice no longer satisfies version constraint; 2 remaining candidates.
        multi = {
            "rt": self.pkg("rt", "2.1-1", votes=30),
            "rt-fast": self.pkg("rt-fast", "2.1-1", provides=["rt=2.1"], votes=50),
            "rt-old": self.pkg("rt-old", "1.5-1", provides=["rt=1.5"], votes=90),
        }
        with self.assertRaises(locachy_aur.AmbiguousProviderError) as ctx:
            locachy_aur.resolve_aur_packages(["rt>=2.0"], strict=True,
                                             providers={"rt": "rt-old"}, get=self.make_get(multi))
        cap, spec, ordered, previous = ctx.exception.ambiguous[0]
        self.assertEqual((cap, spec, previous), ("rt", "rt>=2.0", "rt-old"))
        self.assertEqual([p["Name"] for p in ordered], ["rt-fast", "rt"])
        formatted = locachy_aur.format_provider_choices(ctx.exception.ambiguous)
        self.assertIn("AUR provider to choose: rt rt>=2.0 rt-old\n", formatted)

        # Recorded choice vanished from AUR leaving only 1 candidate: MUST still re-prompt.
        single = {"rt": self.pkg("rt", "2.1-1", votes=30)}
        with self.assertRaises(locachy_aur.AmbiguousProviderError) as ctx:
            locachy_aur.resolve_aur_packages(["rt>=2.0"], strict=True,
                                             providers={"rt": "rt-vanished"}, get=self.make_get(single))
        cap, spec, ordered, previous = ctx.exception.ambiguous[0]
        self.assertEqual((cap, spec, previous), ("rt", "rt>=2.0", "rt-vanished"))
        self.assertEqual([p["Name"] for p in ordered], ["rt"])
        self.assertIn("recorded 'rt-vanished' no longer satisfies it", str(ctx.exception))
        self.assertIn("AUR provider to choose: rt rt>=2.0 rt-vanished\n",
                      locachy_aur.format_provider_choices(ctx.exception.ambiguous))

    def test_explicit_root_in_batch_disambiguates_dependency_without_prompting(self):
        catalog = {
            "app": self.pkg("app", "1.0-1", depends=["libfoo>=1.0"]),
            "libfoo": self.pkg("libfoo", "1.2-1"),
            "libfoo-alt": self.pkg("libfoo-alt", "1.2-1", provides=["libfoo=1.2"], votes=999),
        }
        get = self.make_get(catalog)
        with mock.patch.object(locachy_aur, "pacman_found", return_value=False):
            # Requesting app alone is ambiguous on libfoo.
            with self.assertRaises(locachy_aur.AmbiguousProviderError):
                locachy_aur.resolve_deps(["app"], providers={}, get=get)
            # Requesting libfoo alongside app disambiguates libfoo without prompting.
            order = locachy_aur.resolve_deps(["libfoo", "app"], providers={}, get=get)
            self.assertEqual(order, [])
            packages, _ = locachy_aur.dependency_closure(
                {"libfoo": {"libfoo"}, "app": {"app"}},
                lambda dep: (dep, True),
                providers={}, exact_roots={"libfoo", "app"}, get=get,
            )
            self.assertEqual(sorted(packages), ["app", "libfoo"])

    def test_resolve_deps_topological_order_and_keys_of_recorded_and_unique_providers(self):
        key = "3C2C43D9447D5938EF4551EBE23B7E70B467F0BF"
        catalog = {
            "app": self.pkg("app", "1.0-1", depends=["mid>=1.0"]),
            "mid": self.pkg("mid", "1.0-1", depends=["leaf"]),
            "mid-prebuilt": self.pkg("mid-prebuilt", "1.0-1", depends=["leaf"], provides=["mid=1.0"]),
            "leaf-only": self.pkg("leaf-only", "1.0-1", provides=["leaf=1.0"]),
        }
        srcinfo = {
            "app": "pkgbase = app\n\turl = https://example.test/app\npkgname = app\n",
            "mid-prebuilt": "pkgbase = mid-prebuilt\n\turl = https://example.test/mid\npkgname = mid-prebuilt\n",
            "leaf-only": (f"pkgbase = leaf-only\n\turl = https://example.test/leaf\n"
                          f"\tsource = https://example.test/leaf.tar.gz.sig\n"
                          f"\tvalidpgpkeys = {key}\npkgname = leaf-only\n"),
        }
        get = self.make_get(catalog, srcinfo)
        with mock.patch.object(locachy_aur, "pacman_found", return_value=False):
            # Ambiguous mid raises AmbiguousProviderError in keys() too.
            with self.assertRaises(locachy_aur.AmbiguousProviderError):
                locachy_aur.keys(["app"], providers={}, get=get)
            # Recorded choice for mid + unique provides for leaf resolves both.
            order = locachy_aur.resolve_deps(["app"], providers={"mid": "mid-prebuilt"}, get=get)
            self.assertEqual(order, ["leaf-only", "mid-prebuilt"])
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                locachy_aur.keys(["app"], providers={"mid": "mid-prebuilt"}, get=get)
        self.assertIn(f"leaf-only {key} app https://example.test/leaf https://example.test/leaf.tar.gz.sig",
                      buf.getvalue())

    def test_cli_providers_management_and_exit_4_propagation(self):
        conf = self.root / "aur-providers.conf"
        aur_py = str(SOURCE.with_name("locachy_aur.py"))
        res = subprocess.run([sys.executable, "-I", aur_py, "set-provider", "--providers", str(conf), "rt", "rt-alt"],
                             capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)
        res = subprocess.run([sys.executable, "-I", aur_py, "providers", "--providers", str(conf)],
                             capture_output=True, text=True)
        self.assertEqual((res.returncode, res.stdout), (0, "rt=rt-alt\n"), res.stderr)
        res = subprocess.run([sys.executable, "-I", aur_py, "clear-provider", "--providers", str(conf), "rt"],
                             capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)
        res = subprocess.run([sys.executable, "-I", aur_py, "providers", "--providers", str(conf)],
                             capture_output=True, text=True)
        self.assertEqual((res.returncode, res.stdout), (0, ""), res.stderr)

        # Verify locachy_aur.py __main__ exits 4 and emits structured provider lines on AmbiguousProviderError.
        driver = (
            "import json, runpy, subprocess, sys, unittest.mock as m\n"
            "from urllib.parse import parse_qs, urlparse\n"
            f"sys.path.insert(0, {str(SOURCE.parent)!r})\n"
            "import locachy_network\n"
            "catalog = {\n"
            "    'demo': {'Name': 'demo', 'PackageBase': 'demo', 'Version': '1-1', 'Depends': ['rt>=2']},\n"
            "    'rt-a': {'Name': 'rt-a', 'PackageBase': 'rt-a', 'Version': '2-1', 'Provides': ['rt=2'], 'NumVotes': 10, 'Popularity': 1.0, 'Description': 'A'},\n"
            "    'rt-b': {'Name': 'rt-b', 'PackageBase': 'rt-b', 'Version': '2-1', 'Provides': ['rt=2'], 'NumVotes': 5, 'Popularity': 0.5, 'Description': 'B'},\n"
            "}\n"
            "def fake_fetch(url):\n"
            "    parsed = urlparse(url)\n"
            "    if parsed.path.startswith('/rpc/v5/search/'):\n"
            "        return json.dumps({'version': 5, 'type': 'search', 'results': [{'Name': 'rt-a'}, {'Name': 'rt-b'}]})\n"
            "    names = parse_qs(parsed.query).get('arg[]', [])\n"
            "    return json.dumps({'version': 5, 'type': 'multiinfo', 'results': [catalog[n] for n in names if n in catalog]})\n"
            f"sys.argv = [{aur_py!r}, 'keys', '--providers', {str(conf)!r}, 'demo']\n"
            "with m.patch.object(locachy_network, 'https_argv', side_effect=lambda url, **kw: [url]), \\\n"
            "     m.patch.object(locachy_network.locachy_sys, 'capture_command', side_effect=lambda cmd, **kw: subprocess.CompletedProcess(cmd, 0, stdout=fake_fetch(cmd[0]).encode(), stderr=b'')), \\\n"
            "     m.patch.object(subprocess, 'run', return_value=subprocess.CompletedProcess([], 1, stdout='', stderr='')):\n"
            f"    runpy.run_path({aur_py!r}, run_name='__main__')\n"
        )
        locachy_aur.set_provider("rt", "rt-stale", conf)
        res = subprocess.run([sys.executable, "-I", "-c", driver], capture_output=True, text=True)
        self.assertEqual(res.returncode, 4, res.stdout + res.stderr)
        self.assertIn("AUR provider to choose: rt rt>=2 rt-stale\n", res.stdout)
        self.assertIn("AUR provider option: rt\trt-a\t2-1\t10\t0\tA\n", res.stdout)
        self.assertIn("AUR provider option: rt\trt-b\t2-1\t5\t0\tB\n", res.stdout)
        self.assertIn("recorded choice 'rt-stale' no longer satisfies rt>=2", res.stderr)
        locachy_aur.set_provider("rt", None, conf)

        # Verify locachy-build --check-keys propagates exit 4 and stdout without running gpg/pikaur,
        # and --providers / --set-provider / --clear-provider work on the host CLI.
        bdir = self.root / "builder"
        home = bdir / "home"
        home.mkdir(parents=True)
        bin_dir = self.root / "bin"
        bin_dir.mkdir()
        calls_log = self.root / "calls"
        netns = self.root / "netns"
        netns.touch()
        script = self.root / "locachy-build"
        text = SOURCE.read_text().replace("bdir=/var/lib/locachy/builder", f"bdir={bdir}")
        text = text.replace("/run/netns/locachy-net", str(netns))
        script.write_text(text)
        for sibling in ("locachy_aur.py", "locachy_config.py", "locachy_rc.sh", "locachy_stack.py",
                        "locachy_sys.py", "locachy_transaction.py", "locachy_upstream.py"):
            shutil.copyfile(SOURCE.with_name(sibling), script.with_name(sibling))

        def cmd(name, body):
            p = bin_dir / name
            p.write_text("#!/bin/sh\nset -eu\n" + body + "\n")
            p.chmod(0o755)

        cmd("id", 'case "$1" in -u) echo 0 ;; -g) echo 0 ;; *) exit 1 ;; esac')
        cmd("uname", "echo x86_64")  # wherever this runs: on another machine locachy-build asks python3 for its package facts
        cmd("getent", "exit 0")
        cmd("install", 'for a do case "$a" in /*) mkdir -p "$a" ;; esac; done')
        cmd("find", ":")
        cmd("gpgconf", 'echo "gpgconf $*" >>"$TEST_LOG"')
        cmd("gpg", 'echo "gpg $*" >>"$TEST_LOG"; exit 1')
        cmd("pikaur", 'echo "pikaur $*" >>"$TEST_LOG"; exit 1')
        cmd("ip", 'shift 3; exec "$@"')
        cmd("setpriv", 'while [ "$1" != --reset-env ]; do shift; done; shift; exec "$@"')
        cmd("python3", (
            'case "$*" in\n'
            '*"locachy_aur.py keys"*)\n'
            '  printf "AUR provider to choose: virt virt>=2\\n"\n'
            '  printf "AUR provider option: virt\\tvirt-a\\t2-1\\t10\\t0\\tOption A\\n"\n'
            '  exit 4 ;;\n'
            '*"locachy_aur.py providers"*|*"locachy_aur.py set-provider"*|*"locachy_aur.py clear-provider"*)\n'
            '  exec "$TEST_PYTHON" "$@" --providers "$TEST_PROVIDERS" ;;\n'
            'esac\n'
            'exit 1'
        ))
        env = dict(os.environ, PATH=str(bin_dir) + os.pathsep + os.environ["PATH"],
                   TEST_LOG=str(calls_log), TEST_PYTHON=sys.executable, TEST_PROVIDERS=str(conf))
        res = subprocess.run(["bash", str(script), "--check-keys", "demo-app"],
                             env=env, capture_output=True, text=True)
        self.assertEqual(res.returncode, 4, res.stdout + res.stderr)
        self.assertIn("AUR provider to choose: virt virt>=2\n", res.stdout)
        self.assertIn("AUR provider option: virt\tvirt-a\t2-1\t10\t0\tOption A\n", res.stdout)
        self.assertNotIn("gpg ", calls_log.read_text() if calls_log.exists() else "")
        self.assertNotIn("pikaur ", calls_log.read_text() if calls_log.exists() else "")

        # Host CLI provider management via locachy-build.
        res = subprocess.run(["bash", str(script), "--set-provider", "virt", "virt-a"],
                             env=env, capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("recorded AUR provider: virt -> virt-a", res.stdout)
        res = subprocess.run(["bash", str(script), "--providers"], env=env, capture_output=True, text=True)
        self.assertEqual((res.returncode, res.stdout), (0, "virt=virt-a\n"), res.stderr)
        res = subprocess.run(["bash", str(script), "--clear-provider", "virt"],
                             env=env, capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("cleared AUR provider: virt", res.stdout)
        res = subprocess.run(["bash", str(script), "--providers"], env=env, capture_output=True, text=True)
        self.assertEqual((res.returncode, res.stdout), (0, ""), res.stderr)

    def write_pkg(self, directory, filename, pkgname, pkgver, *, depends=(), provides=()):
        lines = [f"pkgname = {pkgname}", f"pkgver = {pkgver}"]
        lines.extend(f"depend = {d}" for d in depends)
        lines.extend(f"provides = {p}" for p in provides)
        payload = ("\n".join(lines) + "\n").encode("utf-8")
        archive = directory / filename
        with tarfile.open(archive, "w") as tf:
            info = tarfile.TarInfo(".PKGINFO")
            info.size = len(payload)
            tf.addfile(info, io.BytesIO(payload))
        return archive

    def test_cached_files_uses_unique_or_recorded_provider_and_fails_closed(self):
        if not shutil.which("bsdtar"):
            self.skipTest("bsdtar not on PATH")
        cache = self.root / "cache"
        cache.mkdir()
        app_pkg = self.write_pkg(cache, "demo-app-1-1.pkg.tar.zst", "demo-app", "1-1", depends=["virt-rt>=2.0"])
        rt_src = self.write_pkg(cache, "virt-rt-2.1-1.pkg.tar.zst", "virt-rt", "2.1-1")
        rt_alt = self.write_pkg(cache, "virt-rt-prebuilt-2.1-1.pkg.tar.zst", "virt-rt-prebuilt", "2.1-1",
                                provides=["virt-rt=2.1"])
        single_app = self.write_pkg(cache, "single-app-1-1.pkg.tar.zst", "single-app", "1-1", depends=["uniq-rt>=1.0"])
        uniq_rt = self.write_pkg(cache, "uniq-rt-pkg-1.2-1.pkg.tar.zst", "uniq-rt-pkg", "1.2-1",
                                 provides=["uniq-rt=1.2"])
        no_ver = self.write_pkg(cache, "need-ver-1-1.pkg.tar.zst", "need-ver", "1-1", depends=["only-unver>=1.0"])
        self.write_pkg(cache, "only-unver-pkg-1-1.pkg.tar.zst", "only-unver-pkg", "1-1", provides=["only-unver"])
        broken = self.write_pkg(cache, "broken-app-1-1.pkg.tar.zst", "broken-app", "1-1", depends=["missing-dep"])
        # Real makepkg .PKGINFO emits "url = " when a PKGBUILD sets no url;
        # an unrelated cached archive with empty fields must not break lookups.
        empty_url = cache / "ccache-ext-3-1-any.pkg.tar.zst"
        with tarfile.open(empty_url, "w") as tf:
            payload = b"# Generated by makepkg 7.1.0\npkgname = ccache-ext\npkgver = 3-1\nurl = \npkgdesc = \n"
            info = tarfile.TarInfo(".PKGINFO")
            info.size = len(payload)
            tf.addfile(info, io.BytesIO(payload))

        real_run = subprocess.run
        fake_run = lambda cmd, *a, **kw: real_run(cmd, *a, **kw) if cmd[0] == "bsdtar" else subprocess.CompletedProcess(cmd, 1)
        with mock.patch.object(locachy_transaction.subprocess, "run", side_effect=fake_run):
            # Single matching provides archive resolves automatically.
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                locachy_transaction._cached_files(cache, self.root, ["single-app"], providers={})
            self.assertEqual(buf.getvalue().splitlines(), [str(single_app), str(uniq_rt)])

            # Stale recorded provider fails closed with zero stdout even when only 1 archive matches.
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                with self.assertRaises(locachy_transaction.TransactionError):
                    locachy_transaction._cached_files(cache, self.root, ["single-app"],
                                                      providers={"uniq-rt": "uniq-rt-gone"})
            self.assertEqual(buf.getvalue(), "")

            # Multiple cached providers with no recorded choice fail closed with zero stdout.
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                with self.assertRaises(locachy_transaction.TransactionError):
                    locachy_transaction._cached_files(cache, self.root, ["demo-app"], providers={})
            self.assertEqual(buf.getvalue(), "")

            # Recorded choice picks the matching cached archive.
            for chosen_name, expected_rt in (("virt-rt", rt_src), ("virt-rt-prebuilt", rt_alt)):
                buf = io.StringIO()
                with contextlib.redirect_stdout(buf):
                    locachy_transaction._cached_files(cache, self.root, ["demo-app"],
                                                      providers={"virt-rt": chosen_name})
                self.assertEqual(buf.getvalue().splitlines(), [str(app_pkg), str(expected_rt)])

            # Unversioned provides and missing deps emit zero stdout on failure.
            for pkg_name in ("need-ver", "broken-app"):
                buf = io.StringIO()
                with contextlib.redirect_stdout(buf):
                    with self.assertRaises(locachy_transaction.TransactionError):
                        locachy_transaction._cached_files(cache, self.root, [pkg_name], providers={})
                self.assertEqual(buf.getvalue(), "", f"partial stdout emitted for {pkg_name} ({no_ver}, {broken})")

            # A malformed cached archive names the offending file in TransactionError.
            bad_arc = cache / "corrupt-1-1.pkg.tar.zst"
            with tarfile.open(bad_arc, "w") as tf:
                payload = b"not a valid pkginfo line\n"
                info = tarfile.TarInfo(".PKGINFO")
                info.size = len(payload)
                tf.addfile(info, io.BytesIO(payload))
            with self.assertRaisesRegex(locachy_transaction.TransactionError, r"corrupt-1-1\.pkg\.tar\.zst"):
                locachy_transaction._cached_files(cache, self.root, ["single-app"], providers={})

    def test_missing_pkg_deps_reports_unsatisfied_runtime_pkginfo_deps_only(self):
        """Post-build .PKGINFO scan reports runtime deps missing from pacman and
        built/cached archives, ignoring unrelated archives in extra_dirs."""
        if not shutil.which("bsdtar"):
            self.skipTest("bsdtar not on PATH")
        built = self.root / "built"
        extra = self.root / "extra"
        built.mkdir()
        extra.mkdir()
        self.write_pkg(built, "dyn-app-1-1-x86_64.pkg.tar.zst", "dyn-app", "1-1",
                       depends=["repo-lib", "inst-lib", "dyn-rt", "cached-rt"])
        self.write_pkg(extra, "cached-rt-bin-1-1-x86_64.pkg.tar.zst", "cached-rt-bin", "1-1",
                       provides=["cached-rt=1.0"])
        self.write_pkg(extra, "unrelated-1-1-x86_64.pkg.tar.zst", "unrelated", "1-1",
                       depends=["should-not-appear"])

        def fake_pacman(action, dep, view=()):
            return (action == "-T" and dep == "inst-lib") or (action == "-Sp" and dep == "repo-lib")

        with mock.patch.object(locachy_aur, "pacman_found", side_effect=fake_pacman):
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                self.assertEqual(locachy_transaction._cli(["missing-pkg-deps", "--extra", str(extra), str(built), "dyn-app"]), 0)
            self.assertEqual(buf.getvalue().splitlines(), ["dyn-rt"])

            # Without extra_dirs (as during --prepare), cached-rt is also reported.
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                self.assertEqual(locachy_transaction._cli(["missing-pkg-deps", str(built), "dyn-app"]), 0)
            self.assertEqual(buf.getvalue().splitlines(), ["dyn-rt", "cached-rt"])

            # Once a provider for dyn-rt is built into built_dir, nothing remains missing with extra_dirs.
            self.write_pkg(built, "dyn-rt-bin-2-1-x86_64.pkg.tar.zst", "dyn-rt-bin", "2-1",
                           provides=["dyn-rt=2.0"], depends=["repo-lib"])
            buf = io.StringIO()
            with contextlib.redirect_stdout(buf):
                self.assertEqual(locachy_transaction._cli(["missing-pkg-deps", "--extra", str(extra), str(built), "dyn-app"]), 0)
            self.assertEqual(buf.getvalue().splitlines(), [])

    def test_missing_pkg_deps_checks_only_what_requested_packages_need(self):
        """Split outputs nobody requested (a lib32-* sibling while multilib is
        off) add no runtime dependencies. The requested package's, and those of
        the built outputs it needs (the closure _seal_staging seals), still count."""
        if not shutil.which("bsdtar"):
            self.skipTest("bsdtar not on PATH")
        built = self.root / "built"
        built.mkdir()
        app = self.write_pkg(built, "split-app-1-1-x86_64.pkg.tar.zst", "split-app", "1-1",
                             depends=["repo-lib", "split-data"], provides=["split-alias=1"])
        data = self.write_pkg(built, "split-data-1-1-any.pkg.tar.zst", "split-data", "1-1", depends=["data-rt"])
        self.write_pkg(built, "lib32-split-app-1-1-x86_64.pkg.tar.zst", "lib32-split-app", "1-1",
                       depends=["lib32-gone"])

        def missing(*names, repo=("repo-lib", "data-rt")):
            found = lambda action, dep, view=(): action == "-Sp" and dep in repo
            buf = io.StringIO()
            with mock.patch.object(locachy_aur, "pacman_found", side_effect=found), contextlib.redirect_stdout(buf):
                self.assertEqual(locachy_transaction._cli(["missing-pkg-deps", "--", str(built), *names]), 0)
            return buf.getvalue().splitlines()

        self.assertEqual(missing("split-app"), [])
        self.assertEqual(missing("split-alias"), [])  # requested under a name the built output provides
        self.assertEqual(missing("split-app", "lib32-split-app"), ["lib32-gone"])  # requested: checked
        self.assertEqual(missing("split-app", repo=("repo-lib",)), ["data-rt"])  # a needed sibling's depend
        self.write_pkg(built, app.name, "split-app", "1-1", depends=["repo-lib", "split-data", "app-gone"])
        self.assertEqual(missing("split-app"), ["app-gone"])
        # The prepared build seals the same closure.
        run = self.root / "run"
        shutil.copytree(built, run / "out")
        (run / "sealed").mkdir()
        with contextlib.redirect_stdout(io.StringIO()):
            locachy_transaction._seal_staging(run, "aur", "split-app")
        self.assertEqual(sorted(p.name for p in (run / "sealed").iterdir()), sorted([app.name, data.name]))

    def test_installation_db_keys_skips_git_tracked_and_split_local_recipes(self):
        """Source-key preflight must never query the AUR for provider 'git'
        local recipes (such as gamescope-session-locachy) or their split outputs."""
        src = SOURCE.parents[1]
        key = "0123456789ABCDEF0123456789ABCDEF01234567"
        catalog = {
            "real-aur": {"Name": "real-aur", "PackageBase": "real-aur", "Version": "1-1"},
        }
        srcinfo = {
            "real-aur": (f"pkgbase = real-aur\n\turl = https://example.test/aur\n"
                         f"\tsource = https://example.test/aur.tar.gz.sig\n"
                         f"\tvalidpgpkeys = {key}\npkgname = real-aur\n"),
        }
        queried_urls = []
        base_get = self.make_get(catalog, srcinfo)

        def get(url):
            queried_urls.append(url)
            return base_get(url)

        repo_pkgs = {"7zip", "base", "steam", "mangohud"}
        view = (str(self.root / "pacman.conf"), str(self.root / "merged"), str(src))
        buf = io.StringIO()
        asked = []

        def pacman(argv):
            self.assertEqual(argv[:8], ["pacman", "--config", view[0], "--dbpath", view[1], "-Sp", "--noconfirm", "--"])
            asked.append(argv[8:])
            unknown = [name for name in argv[8:] if name not in repo_pkgs]
            return subprocess.CompletedProcess(argv, bool(unknown), "", "".join(f"error: target not found: {name}\n" for name in unknown))

        with mock.patch.object(locachy_aur.lsys, "run_english", side_effect=pacman), contextlib.redirect_stdout(buf):
            locachy_aur.keys(
                ["7zip", "base", "gamescope-session-locachy",
                 "gpu-unlock-dkms", "gpu-unlock-firmware", "steam", "mangohud", "real-aur"],
                view, providers={}, get=get,
            )
        self.assertIn(f"real-aur {key} real-aur https://example.test/aur https://example.test/aur.tar.gz.sig",
                      buf.getvalue())
        self.assertEqual(asked, [["7zip", "base", "mangohud", "real-aur", "steam"], ["7zip", "base", "mangohud", "steam"]])
        # When pacman fails for another reason, it is asked for each name.
        broken = subprocess.CompletedProcess([], 1, "", "error: unresolvable package conflicts detected\n")
        with mock.patch.object(locachy_aur.lsys, "run_english", return_value=broken), \
             mock.patch.object(locachy_aur, "pacman_found", side_effect=lambda action, dep, v: (action, v, dep) == ("-Sp", view, "base")):
            self.assertEqual(locachy_aur.in_repositories({"steam", "base"}, view), {"base"})
        joined = "\n".join(queried_urls)
        self.assertIn("real-aur", joined)
        for local_or_repo in ("gamescope-session-locachy", "gpu-unlock", "7zip", "base", "steam"):
            self.assertNotIn(local_or_repo, joined)

        # In --installation-db mode, a lookup failure reports preflight failure instead of listing every repo package.
        bdir = self.root / "preflight-builder"
        (bdir / "home").mkdir(parents=True)
        bin_dir = self.root / "preflight-bin"
        bin_dir.mkdir()
        script = self.root / "preflight-build"
        script.write_text(SOURCE.read_text().replace("bdir=/var/lib/locachy/builder", f"bdir={bdir}"))
        shutil.copyfile(SOURCE.parent / "locachy_rc.sh", self.root / "locachy_rc.sh")
        for name, body in (
            ("uname", "echo x86_64"),  # wherever this runs, as above
            ("getent", "exit 0"),
            ("setpriv", 'while [ "$1" != --reset-env ]; do shift; done; shift; exec "$@"'),
            ("install", "exit 0"),
            ("gpgconf", "exit 0"),
            ("find", "exit 0"),
            ("python3", 'echo "locachy-aur: the AUR returned no recipe for: missing-aur" >&2; exit 1'),
        ):
            p = bin_dir / name
            p.write_text("#!/bin/sh\n" + body + "\n")
            p.chmod(0o755)
        env = dict(os.environ, PATH=str(bin_dir) + os.pathsep + os.environ["PATH"])
        res = subprocess.run(["bash", str(script), "--check-keys", "--installation-db",
                              str(self.root / "p.conf"), str(self.root / "db"), str(src),
                              "7zip", "base", "missing-aur"],
                             env=env, capture_output=True, text=True)
        self.assertEqual(res.returncode, 1)
        self.assertIn("the AUR returned no recipe for: missing-aur", res.stderr)
        self.assertIn("source-key preflight lookup failed", res.stderr)
        self.assertNotIn("7zip base", res.stderr)


class BuildRootResolvConf(unittest.TestCase):
    """locachy-build's ns-stage resolv.conf selection: only uses
    /etc/netns/locachy-net/resolv.conf when /run/netns/locachy-net exists;
    otherwise uses /etc/resolv.conf, preferring /run/systemd/resolve/resolv.conf
    when /etc/resolv.conf only points at the 127.0.0.53 stub."""

    def extract_resolv_block(self):
        text = SOURCE.read_text()
        start = text.index("    if [ -e /run/netns/locachy-net ] && [ -f /etc/netns/locachy-net/resolv.conf ]; then")
        end = text.index('    cp -f "$0" "$root/usr/local/bin/locachy-build"', start)
        return text[start:end]

    def run_selection(self, *, netns_exists, netns_resolv=None, etc_resolv=None, systemd_resolv=None):
        with tempfile.TemporaryDirectory(prefix="build-resolv-", dir=SCRATCH) as tmp:
            base = Path(tmp)
            netns_marker = base / "run-netns-locachy-net"
            netns_file = base / "etc-netns-resolv.conf"
            etc_file = base / "etc-resolv.conf"
            systemd_file = base / "systemd-resolv.conf"
            root = base / "root"
            (root / "etc").mkdir(parents=True)
            if netns_exists:
                netns_marker.touch()
            if netns_resolv is not None:
                netns_file.write_text(netns_resolv, encoding="utf-8")
            if etc_resolv is not None:
                etc_file.write_text(etc_resolv, encoding="utf-8")
            if systemd_resolv is not None:
                systemd_file.write_text(systemd_resolv, encoding="utf-8")
            block = self.extract_resolv_block()
            block = (block
                     .replace('"$root/etc/resolv.conf"', '"$root/__TARGET_RESOLV__"')
                     .replace("/run/netns/locachy-net", str(netns_marker))
                     .replace("/etc/netns/locachy-net/resolv.conf", str(netns_file))
                     .replace("/run/systemd/resolve/resolv.conf", str(systemd_file))
                     .replace("/etc/resolv.conf", str(etc_file))
                     .replace('"$root/__TARGET_RESOLV__"', '"$root/etc/resolv.conf"'))
            script = f'set -euo pipefail\ndie() {{ echo "$*" >&2; exit 1; }}\nroot={root}\n{block}'
            res = subprocess.run(["bash", "-c", script], capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stderr)
            return (root / "etc/resolv.conf").read_text(encoding="utf-8")

    def test_uses_netns_resolv_only_when_netns_exists(self):
        stale_netns = "# Generated by resolvconf\n"
        host_dns = "nameserver 9.9.9.9\n"
        # Rescue/chroot: stale /etc/netns/locachy-net/resolv.conf exists, /run/netns/locachy-net does NOT.
        self.assertEqual(
            self.run_selection(netns_exists=False, netns_resolv=stale_netns, etc_resolv=host_dns),
            host_dns,
        )
        # Live host with locachy-net active: uses /etc/netns/locachy-net/resolv.conf.
        active_netns = "nameserver 1.1.1.1\n"
        self.assertEqual(
            self.run_selection(netns_exists=True, netns_resolv=active_netns, etc_resolv=host_dns),
            active_netns,
        )

    def test_prefers_systemd_upstream_resolv_when_etc_is_stub_only(self):
        stub = "nameserver 127.0.0.53\noptions edns0 trust-ad\n"
        upstream = "nameserver 8.8.8.8\n"
        self.assertEqual(
            self.run_selection(netns_exists=False, etc_resolv=stub, systemd_resolv=upstream),
            upstream,
        )
        # If /etc/resolv.conf already has a non-stub nameserver, keep /etc/resolv.conf.
        mixed = "nameserver 127.0.0.53\nnameserver 192.0.2.1\n"
        self.assertEqual(
            self.run_selection(netns_exists=False, etc_resolv=mixed, systemd_resolv=upstream),
            mixed,
        )

    def test_falls_back_to_systemd_resolv_when_etc_is_empty_comment_only_or_missing(self):
        upstream = "nameserver 8.8.8.8\n"
        for label, etc_content in (("empty", ""), ("comment-only", "# Generated by NetworkManager\n\n"), ("missing", None)):
            with self.subTest(case=label):
                self.assertEqual(
                    self.run_selection(netns_exists=False, etc_resolv=etc_content, systemd_resolv=upstream),
                    upstream,
                )


if __name__ == "__main__":
    unittest.main()
