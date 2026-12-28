#!/usr/bin/env python3
"""The app presets' catalog (link/locachy_apps.py) and the updater's apps
target (locachy-pkg), with local git repositories as the apps repository: no
network, no root, no package manager.
  python3 -B tools/test-apps-catalog.py SCRATCH_PARENT
"""
import contextlib
import importlib.machinery
import importlib.util
import io
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.dont_write_bytecode = True
SOURCE = Path(__file__).resolve().parents[1]
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None


def load(name, path):
    loader = importlib.machinery.SourceFileLoader(name, str(path))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader(loader.name, loader))
    loader.exec_module(module)
    return module


apps = load("locachy_apps", SOURCE / "link/locachy_apps.py")
pkg = load("apps_package_tool", SOURCE / "link/locachy-pkg")
HELPER = SOURCE / "link/locachy_apps.py"
EDGE = ('# LOCachy preset: Microsoft Edge, on the network.\npackage="microsoft-edge-stable-bin"\nextras=""\n'
        'command="/usr/bin/microsoft-edge-stable"\narguments="--ozone-platform=wayland"\nnetwork="1"\n'
        'camera="1"\ndirectories=""\n')
GIMP = '# LOCachy preset: GIMP.\npackage="gimp"\nextras=""\ncommand="/usr/bin/gimp"\narguments=""\nnetwork="0"\n'
MPV = '# LOCachy preset: mpv.\npackage="mpv"\ncommand="/usr/bin/mpv"\nnetwork="1"\n'
FOOT = 'host="1"\npackage="foot"\ncommand="/usr/bin/foot"\ndesktop="foot.desktop"\n'
BUILDS = ("make.sh", "locachy-boot", "pacman", "locachy-build", "checkupdates")


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="apps-catalog-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name).resolve()
        self.apps_dir = self.root / "apps"
        self.conf = self.root / "containers"
        self.conf.mkdir()
        self.signers = self.root / "trusted-signers"
        env = mock.patch.dict(os.environ, {"HOME": str(self.root), "GIT_CONFIG_NOSYSTEM": "1",
                                           "LOCACHY_APP_RUNTIME": str(self.root / "run"),
                                           "GIT_AUTHOR_NAME": "test", "GIT_AUTHOR_EMAIL": "test@example.invalid",
                                           "GIT_COMMITTER_NAME": "test",
                                           "GIT_COMMITTER_EMAIL": "test@example.invalid"})
        env.start()
        self.addCleanup(env.stop)
        for name in ("LOCACHY_APPS_REPO", "LOCACHY_APPS_BRANCH", "LOCACHY_APPS_CATALOG"):
            os.environ.pop(name, None)
        self.remote = self.root / "remote"
        self.git("init", "-q", "-b", "main", str(self.remote))
        self.c1 = self.commit({"FORMAT": "1\n", "apps/edge.conf": EDGE, "apps/gimp.conf": GIMP,
                               "apps/mpv.conf": MPV}, "First presets")
        self.url = f"file://{self.remote}"

    def git(self, *args, cwd=None):
        return subprocess.run(["git", *args], cwd=cwd, check=True, capture_output=True, text=True).stdout.strip()

    def commit(self, files, message):
        for name, text in files.items():
            path = self.remote / name
            if text is None:
                path.unlink()
                continue
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text)
        self.git("add", "-A", cwd=self.remote)
        self.git("commit", "-q", "-m", message, cwd=self.remote)
        return self.git("rev-parse", "HEAD", cwd=self.remote)

    def catalog(self):
        return self.apps_dir / "catalog"

    def install(self):
        """The remote's head, checked and applied: (commit, changed)."""
        found = apps.check(str(self.apps_dir), self.url, "main", str(self.conf), str(self.signers))
        return found["commit"], apps.apply(str(self.apps_dir), found["commit"], str(self.conf),
                                           str(self.signers), self.url, "main")


class Validation(Base):
    def tree(self, files, fmt="1\n"):
        tree = Path(tempfile.mkdtemp(dir=self.root))
        if fmt is not None:
            (tree / "FORMAT").write_text(fmt)
        (tree / "apps").mkdir()
        for name, data in files.items():
            (tree / "apps" / name).write_bytes(data if isinstance(data, bytes) else data.encode())
        return tree

    def refused(self, said, files=None, fmt="1\n", tree=None):
        tree = tree or self.tree({"edge.conf": EDGE} if files is None else files, fmt)
        with self.assertRaises(apps.CatalogError) as caught:
            apps.validate_tree(str(tree))
        self.assertIn(said, str(caught.exception))
        # The command says the same and fails: the whole catalog refused.
        p = subprocess.run([sys.executable, "-I", "-B", str(HELPER), "validate", str(tree)], capture_output=True, text=True)
        self.assertEqual((p.returncode, p.stdout), (1, ""))
        self.assertIn(said, p.stderr)

    def test_each_rule(self):
        fmt, presets = apps.validate_tree(str(self.tree({"edge.conf": EDGE, "gimp.conf": GIMP})))
        self.assertEqual((fmt, sorted(presets)), ("1", ["edge", "gimp"]))
        p = subprocess.run([sys.executable, "-I", "-B", str(HELPER), "validate", str(self.tree({"edge.conf": EDGE}))],
                           capture_output=True, text=True)
        self.assertEqual((p.returncode, p.stdout), (0, "OK 1 app presets, format 1\n"))
        self.refused("not compatible: format 6", fmt="6\n")
        self.refused("not compatible: format 1", fmt=" 1\n")
        self.refused("no FORMAT", fmt=None)
        tree = self.tree({})
        self.refused("no presets in apps", tree=tree)
        shutil.rmtree(tree / "apps")
        self.refused("no apps directory", tree=tree)
        (tree / "apps").symlink_to(self.remote / "apps")
        self.refused("no apps directory", tree=tree)
        for name in ("Edge.conf", "edge.txt", ".conf", "-x.conf", "a" * 64 + ".conf"):
            self.refused("not a preset's name", {"edge.conf": EDGE, name: GIMP})
        tree = self.tree({"edge.conf": EDGE})
        (tree / "apps/link.conf").symlink_to(tree / "apps/edge.conf")
        self.refused("link.conf: not a regular file", tree=tree)
        tree = self.tree({"edge.conf": EDGE})
        (tree / "apps/dir.conf").mkdir()
        self.refused("dir.conf: not a regular file", tree=tree)
        self.refused("more than 16384 bytes", {"edge.conf": EDGE + "#" * 16384 + "\n"})
        self.refused("edge.conf: not UTF-8", {"edge.conf": EDGE.encode() + b"# \xff\n"})
        lines = {"package=edge": 'line 9: not KEY="VALUE"', ' network="1"': 'not KEY="VALUE"',
                 'network="1"\r': 'not KEY="VALUE"', 'Network="1"': 'not KEY="VALUE"',
                 'foo="1"': "unknown key foo", 'packages="a b"': "unknown key packages",
                 'network="0"': "network a second time",
                 'host="1"': "host requires format 2",
                 'tor="1"': "tor requires format 3",
                 'arguments="$(touch x)"': "arguments has a quote, backslash, $, backquote or control character",
                 'arguments="a\\b"': "backslash", 'arguments="`id`"': "backquote",
                 'arguments="a"b"': "quote", 'arguments="a\x01"': "control character"}
        for line, said in lines.items():
            text = EDGE.replace('arguments="--ozone-platform=wayland"\n', "") if line.startswith("arguments") else EDGE
            self.refused(said, {"edge.conf": text + line + "\n"})
        values = {"package": [("two names", "package is not one package name"), ("-x", "package is not")],
                  "extras": [("ok -bad", "extras is not package names")],
                  "command": [("usr/bin/x", "command is not an absolute path"), ("/usr/../bin/x", "command is not"),
                              ("/usr/bin/a b", "command is not"), ("/", "command is not")],
                  "arguments": [("x" * 1001, "arguments is not at most 1000 bytes")],
                  "network": [("2", "network is not 0 or 1")], "camera": [("yes", "camera is not 0 or 1")],
                  "directories": [("Documents", "directories is not absolute paths"),
                                  ("/a:/b/../c", "directories is not"), ("/a::/b", "directories is not")]}
        for key, cases in values.items():
            for value, said in cases:
                text = "".join(line + "\n" for line in EDGE.splitlines() if not line.startswith(key + "="))
                self.refused(said, {"edge.conf": text + f'{key}="{value}"\n'})
        self.refused("x11 is not 0 or 1", {"edge.conf": EDGE + 'x11="true"\n'})
        self.refused("desktop is not desktop file names", {"edge.conf": EDGE + 'desktop="edge.desktop edge"\n'})
        apps.validate_tree(str(self.tree({"edge.conf": EDGE.replace(
            'directories=""', 'directories="/home/user/Projects:/srv/x y"') + 'x11="1"\ndesktop="a.desktop b-c.desktop"\n'})))
        self.refused("edge.conf: no package", {"edge.conf": EDGE.replace('package="microsoft-edge-stable-bin"\n', "")})
        self.refused("edge.conf: no command",
                     {"edge.conf": EDGE.replace('command="/usr/bin/microsoft-edge-stable"\n', "")})
        # The first invalid file rejects them all.
        self.refused("a.conf: line 1: unknown key foo", {"a.conf": 'foo="1"\n', "edge.conf": EDGE, "z.conf": "x\n"})

    def test_format_two_accepts_host_modes_but_format_one_still_refuses_them(self):
        for mode in ("0", "1"):
            text = FOOT.replace('host="1"', f'host="{mode}"')
            tree = self.tree({"foot.conf": text}, fmt="2\n")
            self.assertEqual(apps.validate_tree(str(tree)), ("2", {"foot": text.encode()}))
            self.refused("host requires format 2", {"foot.conf": text})
        self.refused("host is not 0 or 1", {"foot.conf": FOOT.replace('host="1"', 'host="yes"')}, fmt="2\n")
        for key in ("gamepad", "seat_stop"):
            vals = apps.preset_values("pad", (FOOT + f'{key}="1"\n').encode(), fmt="3")
            self.assertEqual(vals[key], "1")
            self.refused(f"{key} is not 0 or 1", {"pad.conf": FOOT + f'{key}="yes"\n'}, fmt="3")
        dest = self.root / "format-two-catalog"
        apps.write_catalog({"foot": FOOT.encode()}, str(dest), apps.new_meta("2", "medium"))
        self.assertEqual(sorted(apps.read_catalog(str(dest))), ["foot"])
        apps.copy_catalog(str(dest), str(self.root / "format-two-copy"))
        self.assertEqual(apps.read_meta(str(self.root / "format-two-copy"))["format"], "2")
        # Metadata is authoritative even for an installed catalog: do not let
        # an old-format file smuggle in the new access key.
        (dest / "CATALOG").write_text('format="1"\norigin="medium"\n')
        with self.assertRaisesRegex(apps.CatalogError, "host requires format 2"):
            apps.read_catalog(str(dest))

    def test_format_three_accepts_tor_modes_while_older_formats_refuse_them(self):
        for mode in ("0", "1"):
            text = EDGE + f'tor="{mode}"\n'
            tree = self.tree({"tor-browser.conf": text}, fmt="3\n")
            self.assertEqual(apps.validate_tree(str(tree)), ("3", {"tor-browser": text.encode()}))
            for old_fmt in ("1\n", "2\n"):
                self.refused("tor requires format 3", {"tor-browser.conf": text}, fmt=old_fmt)
        self.refused("tor is not 0 or 1", {"tor-browser.conf": EDGE + 'tor="yes"\n'}, fmt="3\n")
        dest = self.root / "format-three-catalog"
        apps.write_catalog({"tor-browser": (EDGE + 'tor="1"\n').encode()}, str(dest), apps.new_meta("3", "medium"))
        self.assertEqual(sorted(apps.read_catalog(str(dest))), ["tor-browser"])
        (dest / "CATALOG").write_text('format="2"\norigin="medium"\n')
        with self.assertRaisesRegex(apps.CatalogError, "tor requires format 3"):
            apps.read_catalog(str(dest))

    def test_format_four_accepts_optional_while_older_formats_refuse_it(self):
        text = EDGE + 'optional="movit calf"\n'
        tree = self.tree({"edge.conf": text}, fmt="4\n")
        self.assertEqual(apps.validate_tree(str(tree)), ("4", {"edge": text.encode()}))
        for old_fmt in ("1\n", "2\n", "3\n"):
            self.refused("optional requires format 4", {"edge.conf": text}, fmt=old_fmt)
        self.refused("optional is not package names", {"edge.conf": EDGE + 'optional="ok -bad"\n'}, fmt="4\n")
        dest = self.root / "format-four-catalog"
        apps.write_catalog({"edge": text.encode()}, str(dest), apps.new_meta("4", "medium"))
        self.assertEqual(sorted(apps.read_catalog(str(dest))), ["edge"])
        (dest / "CATALOG").write_text('format="3"\norigin="medium"\n')
        with self.assertRaisesRegex(apps.CatalogError, "optional requires format 4"):
            apps.read_catalog(str(dest))

    def test_the_catalog_command_writes_a_new_catalog_only_from_a_valid_tree(self):
        dest = self.root / "catalog"
        tree = self.tree({"edge.conf": EDGE})
        command = [sys.executable, "-I", "-B", str(HELPER), "catalog", str(tree), str(dest), "medium",
                   "https://example.invalid/apps.git", "main", "a" * 40]
        self.assertEqual(subprocess.run(command, capture_output=True).returncode, 0)
        self.assertEqual((dest / "edge.conf").read_text(), EDGE)
        meta = apps.read_meta(str(dest))
        self.assertEqual((meta["origin"], meta["commit"], meta["format"]), ("medium", "a" * 40, "1"))
        self.assertEqual(sorted(apps.read_catalog(str(dest))), ["edge"])
        p = subprocess.run(command, capture_output=True, text=True)
        self.assertEqual(p.returncode, 1)  # never over an existing one
        bad = self.tree({"edge.conf": EDGE}, fmt="6\n")
        p = subprocess.run(command[:5] + [str(bad), str(self.root / "other")] + command[7:], capture_output=True,
                           text=True)
        self.assertEqual((p.returncode, p.stderr), (1, "not compatible: format 6\n"))
        self.assertFalse((self.root / "other").exists())
        p = subprocess.run(command[:7] + ["somewhere"] + command[8:], capture_output=True, text=True)
        self.assertEqual(p.returncode, 1)


class Catalog(Base):
    def test_check_and_apply_install_the_catalog(self):
        found = apps.check(str(self.apps_dir), self.url, "main", str(self.conf), str(self.signers))
        self.assertEqual((found["old"], found["commit"], found["merges"]), ("none", self.c1, []))
        self.assertEqual(found["label"], f"{self.c1[:7]} (First presets)")
        self.assertFalse(self.catalog().exists())  # Check changes nothing
        self.assertEqual(apps.apply(str(self.apps_dir), self.c1, str(self.conf), str(self.signers),
                                    self.url, "main"), [])
        self.assertEqual(sorted(apps.read_catalog(str(self.catalog()))), ["edge", "gimp", "mpv"])
        meta = apps.read_meta(str(self.catalog()))
        self.assertEqual((meta["origin"], meta["repo"], meta["branch"], meta["commit"]),
                         ("repository", self.url, "main", self.c1))
        self.assertIsNone(apps.check(str(self.apps_dir), self.url, "main", str(self.conf), str(self.signers)))

    def test_incompatible_format_keeps_the_old_catalog(self):
        self.install()
        before = {p.name: p.read_bytes() for p in self.catalog().iterdir()}
        c2 = self.commit({"FORMAT": "6\n", "apps/edge.conf": EDGE.replace("wayland", "x11")}, "Format six")
        with self.assertRaisesRegex(apps.CatalogError, "not compatible: format 6"):
            apps.check(str(self.apps_dir), self.url, "main", str(self.conf), str(self.signers))
        with self.assertRaisesRegex(apps.CatalogError, "not compatible: format 6"):
            apps.apply(str(self.apps_dir), c2, str(self.conf), str(self.signers), self.url, "main")
        self.assertEqual({p.name: p.read_bytes() for p in self.catalog().iterdir()}, before)

    def test_interrupted_switch_leaves_a_complete_catalog(self):
        self.install()
        before = {p.name: p.read_bytes() for p in self.catalog().iterdir()}
        c2 = self.commit({"apps/edge.conf": EDGE.replace('camera="1"', 'camera="0"'), "apps/mpv.conf": None},
                         "Edge without the cameras, no mpv")
        apps.fetch(str(self.apps_dir), self.url, "main")
        real = apps.cfg.exchange_paths

        def stopped(new, current):
            raise OSError("stopped before the switch")
        with mock.patch.object(apps.cfg, "exchange_paths", stopped), self.assertRaises(OSError):
            apps.apply(str(self.apps_dir), c2, str(self.conf), str(self.signers), self.url, "main")
        self.assertEqual({p.name: p.read_bytes() for p in self.catalog().iterdir()}, before)
        self.assertEqual(sorted(apps.read_catalog(str(self.catalog()))), ["edge", "gimp", "mpv"])

        def after(new, current):
            real(new, current)
            raise OSError("stopped after the switch")
        with mock.patch.object(apps.cfg, "exchange_paths", after), self.assertRaises(OSError):
            apps.apply(str(self.apps_dir), c2, str(self.conf), str(self.signers), self.url, "main")
        self.assertEqual(sorted(apps.read_catalog(str(self.catalog()))), ["edge", "gimp"])
        self.assertEqual(apps.read_meta(str(self.catalog()))["commit"], c2)
        self.assertIn('camera="0"', (self.catalog() / "edge.conf").read_text())
        # Interrupted switch cleans up its staging dir on exception, and a leftover
        # directory from an earlier hard kill (SIGKILL) is removed by the next switch.
        self.assertFalse(list(self.apps_dir.glob(".apps-*")))
        stale = self.apps_dir / ".apps-interrupted"
        stale.mkdir()
        (stale / "edge.conf").write_text("stale\n")
        apps.apply(str(self.apps_dir), c2, str(self.conf), str(self.signers), self.url, "main")
        self.assertFalse(list(self.apps_dir.glob(".apps-*")))
        self.assertEqual(sorted(p.name for p in self.apps_dir.iterdir()), ["baseline", "catalog", "repo.git"])

    def test_remote_advancing_after_check_still_applies_the_checked_commit(self):
        self.install()
        c2 = self.commit({"apps/gimp.conf": GIMP.replace('network="0"', 'network="1"')}, "GIMP on the network")
        found = apps.check(str(self.apps_dir), self.url, "main", str(self.conf), str(self.signers))
        self.assertEqual(found["commit"], c2)
        self.commit({"apps/gimp.conf": GIMP.replace('extras=""', 'extras="gimp-help-en"')}, "Newer still")
        apps.apply(str(self.apps_dir), c2, str(self.conf), str(self.signers), self.url, "main")
        self.assertEqual(apps.read_meta(str(self.catalog()))["commit"], c2)
        self.assertEqual((self.catalog() / "gimp.conf").read_text(), GIMP.replace('network="0"', 'network="1"'))
        with self.assertRaisesRegex(apps.CatalogError, "check again"):
            apps.apply(str(self.apps_dir), "f" * 40, str(self.conf), str(self.signers), self.url, "main")

    def test_signature_required_when_trusted_signers_is_not_empty(self):
        self.signers.write_text("")
        self.install()  # empty: not required
        self.commit({"apps/gimp.conf": GIMP.replace("GIMP", "GIMP, unsigned")}, "Unsigned")
        self.signers.write_text("test@example.invalid ssh-ed25519 "
                                "AAAAC3NzaC1lZDI1NTE5AAAAIAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\n")
        with self.assertRaisesRegex(apps.CatalogError, "failed signature verification"):
            apps.check(str(self.apps_dir), self.url, "main", str(self.conf), str(self.signers))
        if not shutil.which("ssh-keygen"):
            self.skipTest("no ssh-keygen: a signed commit is not made")
        key = self.root / "signing-key"
        subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", "test", "-f", str(key)], check=True)
        self.signers.write_text('test@example.invalid namespaces="git" ' + Path(str(key) + ".pub").read_text())
        for name, value in (("gpg.format", "ssh"), ("user.signingkey", str(key)), ("commit.gpgsign", "true")):
            self.git("config", name, value, cwd=self.remote)
        signed = self.commit({"apps/gimp.conf": GIMP.replace("GIMP", "GIMP, signed")}, "Signed")
        found = apps.check(str(self.apps_dir), self.url, "main", str(self.conf), str(self.signers))
        self.assertEqual(found["commit"], signed)
        apps.apply(str(self.apps_dir), signed, str(self.conf), str(self.signers), self.url, "main")
        self.assertIn("GIMP, signed", (self.catalog() / "gimp.conf").read_text())

    def test_merge_follows_untouched_keys_and_keeps_the_users(self):
        self.install()
        edge = EDGE.replace("# LOCachy preset", "# mine\n# LOCachy preset").replace(
            'arguments="--ozone-platform=wayland"', 'arguments="--ozone-platform=wayland --incognito"')
        configurations = {"edge.conf": edge, "gimp.conf": GIMP, "mpv.conf": MPV,
                          "mine.conf": 'package="hello"\ncommand="/usr/bin/hello"\n',
                          "firefox.conf": 'package="firefox"\ncommand="/usr/bin/firefox"\nnetwork="0"\n',
                          "foot.conf": FOOT}
        for name, text in configurations.items():
            (self.conf / name).write_text(text)
        new_edge = EDGE.replace('arguments="--ozone-platform=wayland"', 'arguments="--enable-features=X"').replace(
            'directories=""\n', 'x11="1"\n')
        c2 = self.commit({"apps/edge.conf": new_edge, "apps/gimp.conf": GIMP.replace('extras=""', 'extras="gimp-help-en"'),
                          "apps/mpv.conf": None,
                          "apps/firefox.conf": 'package="firefox"\ncommand="/usr/bin/firefox"\nnetwork="1"\n',
                          "apps/foot.conf": 'package="foot"\ncommand="/usr/bin/foot"\nnetwork="0"\n'},
                         "Edge on X11, GIMP's help, no mpv")
        found = apps.check(str(self.apps_dir), self.url, "main", str(self.conf), str(self.signers))
        # x11="1" is a privilege escalation (absent -> "1") and is not auto-merged;
        # dropping directories="" is not an escalation and merges normally.
        self.assertEqual(found["merges"], [("edge", ["directories"], "microsoft-edge-stable-bin",
                                            "microsoft-edge-stable-bin"),
                                           ("gimp", ["extras"], "gimp", "gimp gimp-help-en")])
        self.assertEqual(apps.apply(str(self.apps_dir), c2, str(self.conf), str(self.signers), self.url, "main"),
                         [("edge", ["directories"]), ("gimp", ["extras"])])
        edge_now = (self.conf / "edge.conf").read_text()
        self.assertIn("# mine\n", edge_now)  # comments stay
        self.assertIn('arguments="--ozone-platform=wayland --incognito"', edge_now)  # changed: kept
        self.assertNotIn("directories=", edge_now)  # untouched and gone from the preset: removed
        self.assertNotIn('x11="1"', edge_now)  # silent escalation blocked
        self.assertEqual(apps.cfg.parse_conf_text(edge_now)["camera"], "1")
        self.assertEqual((self.conf / "gimp.conf").read_text(), GIMP.replace('extras=""', 'extras="gimp-help-en"'))
        for name in ("mpv.conf", "mine.conf", "firefox.conf", "foot.conf"):  # left as they are
            self.assertEqual((self.conf / name).read_text(), configurations[name], name)
        self.assertEqual((self.apps_dir / "baseline/edge.conf").read_text(), new_edge)
        self.assertFalse((self.apps_dir / "baseline/firefox.conf").exists())
        # The baseline is the base from now on: a key the user changed since
        # stays theirs, the preset's other non-escalating changes follow.
        (self.conf / "edge.conf").write_text(edge_now + 'x11="0"\n')
        c3 = self.commit({"apps/edge.conf": new_edge.replace('camera="1"', 'camera="0"')}, "Edge without cameras")
        self.assertEqual(apps.apply(str(self.apps_dir), apps.fetch(str(self.apps_dir), self.url, "main"),
                                    str(self.conf), str(self.signers), self.url, "main"), [("edge", ["camera"])])
        self.assertEqual(apps.read_meta(str(self.catalog()))["commit"], c3)
        values = apps.cfg.parse_conf_text((self.conf / "edge.conf").read_text())
        self.assertEqual((values["camera"], values["x11"]), ("0", "0"))
        # Adding new directories or flipping bool privilege keys 0 -> 1 never auto-merges.
        for key in ("network", "x11", "camera", "screencast", "gamepad"):
            self.assertEqual(apps.merge_changes({key: "0"}, {key: "0"}, {key: "1"}), {})
            self.assertEqual(apps.merge_changes({key: "1"}, {key: "1"}, {key: "0"}), {key: "0"})
        self.assertEqual(apps.merge_changes({"directories": "/a"}, {"directories": "/a"}, {"directories": "/a:/b"}), {})
        self.assertEqual(apps.merge_changes({"directories": "/a:/b"}, {"directories": "/a:/b"}, {"directories": "/a"}),
                         {"directories": "/a"})

    def test_format_five_microphone_merges_without_widening(self):
        self.install()
        (self.conf / "edge.conf").write_text(EDGE)
        (self.conf / "mpv.conf").write_text(MPV + 'microphone="1"\n')
        (self.conf / "gimp.conf").write_text(GIMP + 'microphone="0"\n')
        c2 = self.commit({"FORMAT": "5\n", "apps/edge.conf": EDGE + 'microphone="0"\n',
                          "apps/mpv.conf": MPV + 'microphone="0"\n',
                          "apps/gimp.conf": GIMP + 'microphone="1"\nscreencast="1"\n'}, "Microphone presets")
        with mock.patch.object(apps, "FORMATS", ("1", "2", "3", "4")):
            with self.assertRaisesRegex(apps.CatalogError, "not compatible: format 5"):
                apps.check(str(self.apps_dir), self.url, "main", str(self.conf), str(self.signers))
        self.assertEqual(apps.read_meta(str(self.catalog()))["commit"], self.c1)
        self.assertEqual(apps.apply(str(self.apps_dir), c2, str(self.conf), str(self.signers), self.url, "main"),
                         [("edge", ["microphone"])])
        self.assertEqual(apps.read_meta(str(self.catalog()))["format"], "5")
        self.assertEqual((self.conf / "edge.conf").read_text(), EDGE + 'microphone="0"\n')
        self.assertEqual((self.conf / "mpv.conf").read_text(), MPV + 'microphone="1"\n')
        self.assertEqual((self.conf / "gimp.conf").read_text(), GIMP + 'microphone="0"\n')
        for new in ({}, {"microphone": "1"}):
            self.assertEqual(apps.merge_changes({"microphone": "0"}, {"microphone": "0"}, new), {})
        self.assertEqual(apps.merge_changes({}, {}, {"microphone": "1"}), {"microphone": "1"})
        with self.assertRaisesRegex(apps.CatalogError, "microphone requires format 5"):
            apps.preset_values("edge", (EDGE + 'microphone="0"\n').encode(), "4")

    def test_apply_only_canonicalizes_edited_lines(self):
        self.install()
        path = self.conf / "edge.conf"
        untouched = b'  host=1\t# keep spelling\r\n\ttor="0"\r\n own_tor=1\r\ninvalid="unterminated'
        old = EDGE.replace("\n", "\r\n").encode() + untouched
        path.write_bytes(old)
        new = EDGE.replace('camera="1"', 'camera="0"')
        commit = self.commit({"apps/edge.conf": new}, "Change the camera default")
        cells = apps.check(str(self.apps_dir), self.url, "main", str(self.conf), str(self.signers))
        self.assertEqual(cells["merges"][0][:2], ("edge", ["camera"]))
        self.assertEqual(apps.apply(str(self.apps_dir), commit, str(self.conf), str(self.signers), self.url, "main"),
                         [("edge", ["camera"])])
        self.assertEqual(path.read_bytes(), old.replace(b'camera="1"\r\n', b'camera="0"\n'))

    def test_a_grant_revoked_while_the_catalog_is_applied_stays_revoked(self):
        # The merges are read, then the grant is revoked before the configuration
        # is written (the switch is the hook): Apply must merge what is there
        # now, so the revoked host mode is not put back.
        self.install()
        (self.conf / "edge.conf").write_text(EDGE + 'host="1"\n')
        commit = self.commit({"apps/edge.conf": EDGE.replace('arguments="--ozone-platform=wayland"',
                                                             'arguments="--ozone-platform=x11"')},
                             "Edge on X11")
        found = apps.check(str(self.apps_dir), self.url, "main", str(self.conf), str(self.signers))
        self.assertEqual(found["commit"], commit)
        real_switch = apps.switch

        def revoke_then_switch(*args, **kwargs):
            self.assertEqual((self.apps_dir / "baseline/edge.conf").read_text(), EDGE)
            text = (self.conf / "edge.conf").read_text()
            (self.conf / "edge.conf").write_text(text.replace('host="1"', 'host="0"').replace(
                'arguments="--ozone-platform=wayland"', 'arguments="--ozone-platform=wayland --incognito"'))
            return real_switch(*args, **kwargs)
        with mock.patch.object(apps, "switch", revoke_then_switch):
            changed = apps.apply(str(self.apps_dir), commit, str(self.conf), str(self.signers),
                                 self.url, "main")
        values = apps.cfg.parse_conf_text((self.conf / "edge.conf").read_text())
        self.assertEqual(values["host"], "0")
        self.assertEqual(values["arguments"], "--ozone-platform=wayland --incognito")
        self.assertEqual(changed, [])
        print("PASS a grant revoked while the catalog is applied stays revoked")

    def test_catalog_updates_keep_host_permission_in_both_directions(self):
        self.install()
        (self.conf / "edge.conf").write_text(EDGE)
        granted = EDGE.replace('arguments="--ozone-platform=wayland"', 'arguments="--ozone-platform=wayland --new"') + 'host="1"\n'
        c2 = self.commit({"FORMAT": "2\n", "apps/edge.conf": granted}, "Request real-system access")
        found = apps.check(str(self.apps_dir), self.url, "main", str(self.conf), str(self.signers))
        self.assertEqual(found["reviews"], [("edge", False, True)])
        self.assertEqual(found["merges"], [("edge", ["arguments"], "microsoft-edge-stable-bin",
                                           "microsoft-edge-stable-bin")])
        apps.apply(str(self.apps_dir), c2, str(self.conf), str(self.signers), self.url, "main")
        current = (self.conf / "edge.conf").read_text()
        self.assertNotIn("host=", current)
        self.assertIn("--new", current)
        self.assertEqual((self.apps_dir / "baseline/edge.conf").read_text(), granted)
        # Even after the new baseline has host=1, another update cannot grant it.
        self.commit({"apps/edge.conf": granted.replace("--new", "--next")}, "Later update")
        found = apps.check(str(self.apps_dir), self.url, "main", str(self.conf), str(self.signers))
        self.assertEqual(found["reviews"], [("edge", False, True)])
        self.install()
        self.assertNotIn("host=", (self.conf / "edge.conf").read_text())
        # A grant confirmed by the user then follows ordinary recipe updates.
        (self.conf / "edge.conf").write_text((self.conf / "edge.conf").read_text() + 'host="1"\n')
        self.commit({"apps/edge.conf": granted.replace("--new", "--last")}, "Authorized app update")
        found = apps.check(str(self.apps_dir), self.url, "main", str(self.conf), str(self.signers))
        self.assertEqual(found["reviews"], [])
        self.install()
        self.assertEqual(apps.cfg.parse_conf_text((self.conf / "edge.conf").read_text())["host"], "1")
        self.assertIn("--last", (self.conf / "edge.conf").read_text())
        # Removing host from a later recipe must not revoke the existing grant.
        self.commit({"apps/edge.conf": EDGE}, "Request isolated access")
        found = apps.check(str(self.apps_dir), self.url, "main", str(self.conf), str(self.signers))
        self.assertEqual(found["reviews"], [("edge", True, False)])
        self.install()
        self.assertIn('host="1"', (self.conf / "edge.conf").read_text())
        for current_host in ('host="0"\n', 'host="1"\n', ""):
            current = apps.cfg.parse_conf_text(EDGE + current_host)
            self.assertEqual(apps.merge_changes(current, {"host": "1"}, {}), {})

    def test_copy_into_a_new_system(self):
        self.install()
        target = self.root / "target/var/lib/locachy/apps/catalog"
        apps.copy_catalog(str(self.catalog()), str(target))
        self.assertEqual(sorted(apps.read_catalog(str(target))), ["edge", "gimp", "mpv"])
        self.assertEqual(apps.read_meta(str(target))["commit"], self.c1)
        (self.catalog() / "CATALOG").unlink()
        with self.assertRaisesRegex(apps.CatalogError, "no CATALOG"):
            apps.copy_catalog(str(self.catalog()), str(self.root / "other"))

    def test_bootstrap_takes_the_old_presets_but_never_replaces_a_catalog(self):
        legacy = self.root / "share-containers"
        legacy.mkdir()
        for name, text in (("foot.conf", FOOT), ("edge.conf", EDGE), ("gimp.conf", GIMP)):
            (legacy / name).write_text(text)
        commit_file = self.root / "source-commit"
        commit_file.write_text("b" * 40 + "\n")
        said = apps.bootstrap(str(legacy), str(self.apps_dir), str(commit_file))
        self.assertIn("the 2 of the system before are the catalog", said)
        self.assertEqual(sorted(apps.read_catalog(str(self.catalog()))), ["edge", "gimp"])  # foot: the system's
        meta = apps.read_meta(str(self.catalog()))
        self.assertEqual((meta["origin"], meta["commit"], meta["system_commit"]), ("bootstrap", "", "b" * 40))
        before = {p.name: p.read_bytes() for p in self.catalog().iterdir()}
        (legacy / "edge.conf").write_text(EDGE.replace("wayland", "x11"))
        self.assertIn("left as it is", apps.bootstrap(str(legacy), str(self.apps_dir), str(commit_file)))
        self.assertEqual({p.name: p.read_bytes() for p in self.catalog().iterdir()}, before)
        only_host = self.root / "only-host"
        only_host.mkdir()
        (only_host / "foot.conf").write_text(FOOT)
        empty = self.root / "empty-apps"
        self.assertIn("none to keep", apps.bootstrap(str(only_host), str(empty), str(commit_file)))
        self.assertFalse(empty.exists())
        # make.sh: the old presets are read before it replaces them, and only
        # the host programs' go there.
        make = (SOURCE / "make.sh").read_text()
        self.assertLess(make.index('locachy_apps.py" bootstrap /usr/local/share/locachy/containers'),
                        make.index("rm -rf /usr/local/share/locachy/containers"))
        self.assertIn("grep -q '^host=\"1\"' \"$preset\" || install -m 644 \"$preset\" "
                      "/usr/local/share/locachy/containers/", make)
        self.assertEqual(sorted(p.name for p in (SOURCE / "containers").glob("*.conf")), ["code.conf", "foot.conf", "steam.conf"])
        # install-pkg-tools installs every link/locachy_*.py helper module, locachy_apps.py among them.
        tools = (SOURCE / "link/install-pkg-tools").read_text()
        self.assertIn('"$src"/link/locachy_*.py', tools)
        self.assertTrue((SOURCE / "link/locachy_apps.py").is_file())

    def test_retired_preset_store_migration_keeps_user_state_and_old_merge_base(self):
        make = (SOURCE / "make.sh").read_text()
        start = make.index("for old in /usr/local/share/locachy/containers/*.conf;")
        end = make.index('\nif python3 -I "$src/link/locachy_apps.py" bootstrap', start)
        shared = self.root / "share-containers"
        shared.mkdir()
        src = self.root / "src"
        (src / "containers").mkdir(parents=True)
        (src / "containers/foot.conf").write_text(FOOT)
        (shared / "foot.conf").write_text(FOOT)
        (self.conf / "foot.conf").write_text(FOOT)
        original = FOOT.replace("foot", "retiredapp")
        (shared / "retiredapp.conf").write_text(original)
        config = original.replace('command="/usr/bin/retiredapp"', 'command="/usr/bin/custom-retiredapp"')
        (self.conf / "retiredapp.conf").write_text(config)
        data = self.root / "state/retiredapp/data"
        data.mkdir(parents=True)
        (data / "keep").write_text("user data")
        step = make[start:end].replace("/usr/local/share/locachy/containers", str(shared))
        step = step.replace("/etc/locachy/containers", str(self.conf))
        step = step.replace("/var/lib/locachy/apps", str(self.apps_dir))
        for _ in range(2):
            p = subprocess.run(["sh", "-euc", step], env=dict(os.environ, src=str(src)),
                               capture_output=True, text=True, timeout=10)
            self.assertEqual(p.returncode, 0, p.stderr)
            self.assertFalse((shared / "retiredapp.conf").exists())
            self.assertTrue((shared / "foot.conf").exists())
            self.assertFalse((self.apps_dir / "baseline/foot.conf").exists())
            self.assertEqual((self.conf / "retiredapp.conf").read_text(), config)
            self.assertEqual((self.apps_dir / "baseline/retiredapp.conf").read_text(), original)
            self.assertEqual((data / "keep").read_text(), "user data")
        self.commit({"FORMAT": "2\n", "apps/retiredapp.conf": original + 'arguments="--ozone-platform=wayland"\n'},
                    "Retired app in store")
        _, changed = self.install()
        self.assertEqual(changed, [("retiredapp", ["arguments"])])
        values = apps.cfg.parse_conf_text((self.conf / "retiredapp.conf").read_text())
        self.assertEqual(values["command"], "/usr/bin/custom-retiredapp")
        self.assertEqual(values["host"], "1")
        self.assertEqual(values["arguments"], "--ozone-platform=wayland")

    def test_make_keeps_the_old_presets_when_no_catalog_is_made(self):
        """make.sh's preset step, run on private files: a failed bootstrap
        keeps the old presets there for the next run to try again; a done one
        leaves only the host programs' there."""
        make = (SOURCE / "make.sh").read_text()
        start = make.index('if python3 -I "$src/link/locachy_apps.py" bootstrap')
        end = make.index("\ndone\n", start) + len("\ndone\n")
        legacy = self.root / "share-containers"
        src = self.root / "src"
        (src / "containers").mkdir(parents=True)
        (src / "containers/foot.conf").write_text(FOOT)
        (src / "containers/edge.conf").write_text(EDGE)  # not a host program: never put there
        for bootstrap, there in (("false", ["edge.conf", "foot.conf", "gimp.conf"]), ("true", ["foot.conf"])):
            shutil.rmtree(legacy, ignore_errors=True)
            legacy.mkdir()
            for name, text in (("foot.conf", FOOT), ("edge.conf", EDGE), ("gimp.conf", GIMP)):
                (legacy / name).write_text(text)
            step = make[start:end].replace("/usr/local/share/locachy/containers", str(legacy))
            step = step.replace('python3 -I "$src/link/locachy_apps.py"', bootstrap)
            r = subprocess.run(["sh", "-euc", step], env=dict(os.environ, src=str(src)),
                               capture_output=True, text=True, timeout=10)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(sorted(p.name for p in legacy.iterdir()), there)
            self.assertEqual((legacy / "edge.conf").read_text() if bootstrap == "false" else EDGE, EDGE)
            self.assertEqual("they stay in" in r.stderr, bootstrap == "false")


class Updater(Base):
    """locachy-pkg's apps target, its plan rows and their application."""

    def setUp(self):
        super().setUp()
        self.rc = self.root / "rc.conf"
        self.rc.write_text(f'apps_repo="{self.url}"\n')
        self.src = self.root / "src"
        self.src.mkdir()
        (self.root / "built-host").write_text("host-current\n")
        for name, value in (("APPS_DIR", self.apps_dir), ("CONF_DIR", self.conf), ("RC_CONF", self.rc),
                            ("TRUSTED_SIGNERS", self.signers), ("SRC", self.src),
                            ("STATE_DIR", self.root / "state"), ("PLAN_FILE", self.root / "plan"),
                            ("LOCAL_RECORDS", self.root / "records"), ("MANIFEST", self.root / "packages"),
                            ("BUILT_HOST_FILE", self.root / "built-host"),
                            ("SOURCE_UNBUILT_FILE", self.root / "source-unbuilt"),
                            ("SOURCE_COMMIT_FILE", self.root / "source-commit"),
                            ("SOURCE_PENDING_FILE", self.root / "source-pending"),
                            ("SOURCE_REPO_DIR", self.root / "repo")):
            self.patch(name, str(value))
        self.patch("in_net", lambda command: command)
        self.patch("on_host_root", lambda: False)
        self.patch("local_packages", lambda db: {})
        self.patch("repo_updates", lambda: ([], {}))
        self.patch("aur_versions", lambda names: self.fail(f"AUR asked for {names}"))
        self.patch("host_hash", lambda: "host-current")
        self.patch("run", lambda command, net=False: self.fail(f"ran {command}"))

    def patch(self, name, value):
        p = mock.patch.object(pkg, name, value)
        p.start()
        self.addCleanup(p.stop)

    def quiet(self):
        stack = contextlib.ExitStack()
        out, err = io.StringIO(), io.StringIO()
        stack.enter_context(contextlib.redirect_stdout(out))
        stack.enter_context(contextlib.redirect_stderr(err))
        return stack, out, err

    def test_plan_rows_notes_and_off(self):
        stack, _, err = self.quiet()
        with stack:
            rows = pkg.plan()
        self.assertEqual(rows, [("apps", "repo", "locachy-apps", "none", f"{self.c1[:7]} (First presets)"),
                                ("apps", "catalog", "app presets from branch main", "none", self.c1)])
        self.assertIn(f"locachy-pkg: app presets from {self.url} (main)", err.getvalue())
        self.assertEqual(pkg.targets_of(rows), ["apps"])
        for off in ("off", "0", ""):
            self.rc.write_text(f'apps_repo="{off}"\n')
            self.assertEqual(pkg.apps_rows(), [])
        self.rc.write_text(f'apps_repo="{self.url}"\napps_branch="a..b"\n')
        with self.quiet()[0]:
            self.assertEqual(pkg.apps_rows(), [("apps", "note", f"not checked: apps_branch 'a..b' in {self.rc} "
                                                "is not a branch name", "", "")])

    def test_fetch_failure_keeps_the_old_catalog_with_a_note(self):
        self.install()
        before = {p.name: p.read_bytes() for p in self.catalog().iterdir()}
        gone = self.root / "gone"
        self.rc.write_text(f'apps_repo="file://{gone}"\n')
        stack, out, err = self.quiet()
        with stack:
            rows = pkg.plan()
            pkg.print_plan(rows, "2026-10-30 10:00")
        self.assertEqual(len(rows), 1, rows)
        target, kind, what, old, new = rows[0]
        self.assertEqual((target, kind, old, new), ("apps", "note", "", ""))
        self.assertTrue(what.startswith(f"not checked: could not fetch file://{gone} (main): "), what)
        self.assertIn("locachy-pkg: app presets not checked: could not fetch", err.getvalue())
        self.assertIn("Note: apps " + what + "\n", out.getvalue())
        self.assertEqual(pkg.targets_of(rows), [])
        self.assertEqual({p.name: p.read_bytes() for p in self.catalog().iterdir()}, before)
        # Invalid or unsigned content: a note too, the catalog as it was.
        self.rc.write_text(f'apps_repo="{self.url}"\n')
        self.commit({"apps/edge.conf": EDGE + 'host="1"\n'}, "Edge a host program")
        with self.quiet()[0]:
            self.assertEqual(pkg.apps_rows(), [("apps", "note", "not checked: edge.conf: line 9: host requires format 2",
                                                "", "")])
        self.assertEqual({p.name: p.read_bytes() for p in self.catalog().iterdir()}, before)

    def test_bootstrap_catalog_is_noted_until_one_from_the_repository(self):
        legacy = self.root / "legacy"
        legacy.mkdir()
        (legacy / "edge.conf").write_text(EDGE)
        apps.bootstrap(str(legacy), str(self.apps_dir), str(self.root / "source-commit"))
        note = ("apps", "note", "bootstrap catalog from the system source, not from the apps repository", "", "")
        with self.quiet()[0]:
            rows = pkg.plan()
        self.assertIn(("apps", "catalog", "app presets from branch main", "bootstrap", self.c1), rows)
        self.assertEqual(rows[-1], note)
        self.rc.write_text('apps_repo="off"\n')
        self.assertEqual(pkg.plan(), [])  # off: nothing, not even the note
        self.rc.write_text(f'apps_repo="file://{self.root / "gone"}"\n')
        with self.quiet()[0]:
            rows = pkg.plan()
        self.assertEqual([r[2][:12] for r in rows], ["not checked:", note[2][:12]])

    def test_a_merge_that_changes_packages_rebuilds_the_container_in_the_same_apply(self):
        self.install()
        (self.conf / "gimp.conf").write_text(GIMP)
        self.commit({"apps/gimp.conf": GIMP.replace('extras=""', 'extras="gimp-help-en"')}, "GIMP's help")
        with self.quiet()[0]:
            rows = pkg.plan()
        self.assertIn(("apps", "merge", "gimp", "extras", ""), rows)
        self.assertIn(("gimp", "rebuild", "its preset names other packages", "gimp", "gimp gimp-help-en"), rows)
        self.assertEqual(pkg.targets_of(rows), ["apps", "gimp"])
        stack, out, _ = self.quiet()
        with stack:
            pkg.print_plan(rows, "2026-10-30 10:00")
        self.assertIn("  merge gimp: extras as its new preset has them\n", out.getvalue())
        self.assertIn(f"  app presets from branch main ({self.c1[:7]} -> ", out.getvalue())
        built = []
        self.patch("run", lambda command, net=False: built.append(command) or 0)
        pkg.save_plan(rows)
        with self.quiet()[0]:
            self.assertEqual(pkg.cmd_apply([]), 0)
        self.assertIn('extras="gimp-help-en"', (self.conf / "gimp.conf").read_text())
        self.assertEqual(built, [["/usr/local/bin/locachy-app", "build", "gimp"]])
        # A merge that keeps the packages rebuilds nothing.
        self.commit({"apps/gimp.conf": GIMP.replace('extras=""', 'extras="gimp-help-en"').replace(
            'arguments=""', 'arguments="--no-splash"')}, "GIMP without splash")
        with self.quiet()[0]:
            rows = pkg.apps_rows()
        self.assertIn(("apps", "merge", "gimp", "arguments", ""), rows)
        self.assertFalse(any(r[1:3] == ("rebuild", pkg.PRESET_REBUILD) for r in rows))

    def test_authorized_host_recipe_packages_rebuild_through_apply(self):
        self.commit({"FORMAT": "2\n", "apps/hosty.conf": FOOT.replace("foot", "hosty")}, "Host-access recipe")
        self.install()
        (self.conf / "hosty.conf").write_text(FOOT.replace("foot", "hosty"))
        self.commit({"apps/hosty.conf": FOOT.replace("foot", "hosty") + 'extras="git"\n'}, "Host app needs git")
        with self.quiet()[0]:
            rows = pkg.plan()
        self.assertIn(("apps", "merge", "hosty", "extras", ""), rows)
        self.assertIn(("hosty", "rebuild", pkg.PRESET_REBUILD, "hosty", "hosty git"), rows)
        self.assertEqual(pkg.targets_of(rows), ["apps", "hosty"])
        built = []
        self.patch("run", lambda command, net=False: built.append(command) or 0)
        pkg.save_plan(rows)
        with self.quiet()[0]:
            self.assertEqual(pkg.cmd_apply([]), 0)
        self.assertEqual(built, [["/usr/local/bin/locachy-app", "build", "hosty"]])
        values = apps.cfg.parse_conf_text((self.conf / "hosty.conf").read_text())
        self.assertEqual((values["host"], values["extras"]), ("1", "git"))

    def test_requested_access_change_is_visible_in_the_update_plan(self):
        self.install()
        (self.conf / "edge.conf").write_text(EDGE)
        self.commit({"FORMAT": "2\n", "apps/edge.conf": EDGE + 'host="1"\n'}, "Request host access")
        with self.quiet()[0]:
            rows = pkg.apps_rows()
        note = ("apps", "note", "edge: preset requests real-system access; review Access in packages; current access is kept",
                "", "")
        self.assertIn(note, rows)
        self.assertFalse(any(row[1] == "merge" for row in rows))
        self.install()
        self.assertNotIn("host=", (self.conf / "edge.conf").read_text())

    def test_requested_tor_grant_change_is_visible_in_the_update_plan_and_never_merged(self):
        self.install()
        (self.conf / "edge.conf").write_text(EDGE + 'tor="1"\n')
        self.commit({"FORMAT": "3\n", "apps/edge.conf": EDGE + 'tor="1"\nown_tor="1"\n'}, "Request its own Tor")
        with self.quiet()[0]:
            rows = pkg.apps_rows()
        note = ("apps", "note", "edge: preset requests its own Tor; review Tor in packages; current Tor grant is kept",
                "", "")
        self.assertIn(note, rows)
        self.install()
        self.assertNotIn("own_tor=", (self.conf / "edge.conf").read_text())
        self.commit({"FORMAT": "3\n", "apps/edge.conf": EDGE}, "Withdraw its Tor")
        with self.quiet()[0]:
            rows = pkg.apps_rows()
        self.assertIn(("apps", "note", "edge: preset requests no Tor; review Tor in packages; current Tor grant is kept",
                       "", ""), rows)

    def test_apps_only_apply_builds_nothing_and_applies_the_checked_commit(self):
        self.install()
        (self.conf / "edge.conf").write_text(EDGE)
        (self.root / "state/edge").mkdir(parents=True)  # built, against this host: nothing else to do
        (self.root / "state/edge/built").write_text('packages="microsoft-edge-stable-bin"\nhost="host-current"\n')
        c2 = self.commit({"apps/edge.conf": EDGE.replace('camera="1"', 'camera="0"')}, "Edge without cameras")
        stack, out, _ = self.quiet()
        with stack:
            self.assertEqual(pkg.cmd_plan([]), 0)
        self.assertEqual(pkg.planned_apps_commit(pkg.read_plan(pkg.PLAN_FILE)[0]), c2)
        c3 = self.commit({"apps/edge.conf": EDGE.replace('camera="1"', 'camera="0"').replace("Edge", "Edge 3")},
                         "Newer")
        commands = []
        real = subprocess.Popen

        def popen(args, *a, **kw):
            commands.append(list(args) if isinstance(args, (list, tuple)) else [args])
            return real(args, *a, **kw)
        stack, out, _ = self.quiet()
        with stack, mock.patch.object(subprocess, "Popen", popen), \
                mock.patch.object(pkg, "write_source_unbuilt", lambda *a, **kw: self.fail("unbuilt marker")), \
                mock.patch.object(pkg, "rebuild_locachy", lambda force=False: self.fail("make.sh")):
            self.assertEqual(pkg.cmd_apply([]), 0)
        said = out.getvalue()
        self.assertIn("===> apps\n===> apps: catalog " + c2[:7] + " installed\n"
                      "===> apps: edge: camera as its new preset has them\n===> apps: done\n", said)
        self.assertIn("===> all done", said)
        for command in commands:
            for word in command:
                self.assertFalse(str(word).endswith(BUILDS), command)
        self.assertFalse(Path(pkg.SOURCE_UNBUILT_FILE).exists())
        self.assertEqual(apps.read_meta(str(self.catalog()))["commit"], c2)  # the checked one
        self.assertIn('camera="0"', (self.conf / "edge.conf").read_text())
        rows, _ = pkg.read_plan(pkg.PLAN_FILE)  # the Check after it offers the newer one
        self.assertEqual(pkg.planned_apps_commit(rows), c3)

    def test_a_failed_apps_update_stops_nothing_else(self):
        self.install()
        (self.conf / "gimp.conf").write_text(GIMP)
        rows = [("apps", "catalog", "app presets from branch main", self.c1[:7], "e" * 40),
                ("apps", "merge", "gimp", "extras", ""),
                ("gimp", "rebuild", pkg.PRESET_REBUILD, "gimp", "gimp gimp-help-en"),
                ("host", "repo", "base", "1", "2"), ("locachy", "rebuild", "its programs", "", "")]
        pkg.save_plan(rows)
        applied = []
        real = pkg.apply_target
        self.patch("apply_target", lambda t, r: real(t, r) if t == "apps" else applied.append(t) or 0)
        refreshed = []
        self.patch("plan", lambda **kw: refreshed.append(kw) or [])
        stack, out, err = self.quiet()
        with stack:
            self.assertEqual(pkg.cmd_apply([]), 1)
        self.assertEqual(applied, ["host", "locachy"])  # not gimp: its merge was not done
        self.assertEqual(len(refreshed), 1)  # host and locachy succeeded: refresh/settle plan
        self.assertIn("===> apps: not done", out.getvalue())
        self.assertIn("===> not done: apps", out.getvalue())
        self.assertIn("app presets not updated, the installed catalog stays", err.getvalue())
        self.assertEqual(apps.read_meta(str(self.catalog()))["commit"], self.c1)

    def test_a_replan_after_the_source_uses_the_pinned_commit_without_fetching(self):
        self.install()
        c2 = self.commit({"apps/gimp.conf": GIMP.replace('network="0"', 'network="1"')}, "GIMP on the network")
        with self.quiet()[0]:
            pkg.save_plan(pkg.plan())
        self.commit({"apps/gimp.conf": GIMP.replace("GIMP", "GIMP 3")}, "Newer")
        self.rc.write_text(f'apps_repo="file://{self.root / "gone"}"\n')  # a fetch would fail: a note
        rows = pkg.plan(check_source=False, apps_commit=pkg.planned_apps_commit(pkg.read_plan(pkg.PLAN_FILE)[0]))
        self.assertIn(("apps", "catalog", "app presets from branch main", self.c1[:7], c2), rows)
        self.assertFalse(any(r[1] == "note" for r in rows))
        # Not in repo.git (the earlier plan was the old updater's, or none):
        # the apps part waits for the next Check.
        self.assertEqual(pkg.plan(check_source=False, apps_commit="f" * 40), [])
        self.assertEqual(pkg.plan(check_source=False), [])
        # cmd_apply's second phase passes the pinned commit on.
        seen = []
        self.patch("plan", lambda check_source=True, apps_commit=None:
                   seen.append((check_source, apps_commit)) or pkg.Plan(inputs=pkg.plan_inputs()))
        with self.quiet()[0]:
            self.assertEqual(pkg.cmd_apply([], after_source=True), 0)  # that plan is empty: nothing to apply
        self.assertEqual(seen, [(False, c2)])

    def test_search_offers_real_system_recipes_from_the_catalog(self):
        catalog = self.root / "search-catalog"
        catalog.mkdir()
        (catalog / "edge.conf").write_text(EDGE)
        (catalog / "foot.conf").write_text(FOOT)
        (catalog / "CATALOG").write_text('format="2"\norigin="medium"\n')
        nothing = lambda *a, **kw: subprocess.CompletedProcess(a, 1, "", "")
        no_answer = pkg.locachy_network.TransferError("offline")
        stack, out, _ = self.quiet()
        with stack, mock.patch.dict(os.environ, {"LOCACHY_APPS_CATALOG": str(catalog)}), \
                mock.patch.object(pkg.subprocess, "run", nothing), \
                mock.patch.object(pkg.locachy_network, "fetch_https", side_effect=no_answer):
            self.assertEqual(pkg.cmd_search(["edge"]), 0)
            self.assertEqual(pkg.cmd_search(["foot"]), 0)
        self.assertEqual(out.getvalue().splitlines(), [
            "edge\trecipe\tmicrosoft-edge-stable-bin\t\t/usr/bin/microsoft-edge-stable\t--ozone-platform=wayland\t1\t"
            "LOCachy preset: Microsoft Edge, on the network.",
            "foot\trecipe\tfoot\t\t/usr/bin/foot\t\t1\t"])
        self.assertNotIn("LOCACHY_PRESETS", (SOURCE / "link/locachy-pkg").read_text())

    def test_catalog_directories_are_0755_under_umask_077(self):
        old_umask = os.umask(0o077)
        try:
            (self.conf / "edge.conf").write_text(EDGE)
            self.install()
            c2 = self.commit({"apps/edge.conf": EDGE.replace('network="1"', 'network="0"')}, "Edge offline")
            apps.fetch(str(self.apps_dir), self.url, "main")
            apps.apply(str(self.apps_dir), c2, str(self.conf), str(self.signers), self.url, "main")
        finally:
            os.umask(old_umask)
        for path in (self.apps_dir, self.catalog(), self.apps_dir / "repo.git", self.apps_dir / "baseline"):
            self.assertEqual(os.stat(path).st_mode & 0o777, 0o755, f"{path} mode")


if __name__ == "__main__":
    unittest.main()
