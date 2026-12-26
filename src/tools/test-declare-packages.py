#!/usr/bin/env python3
"""declare-packages: what LOCachy's base list and modules add is declared in
the manifest once, for the modules a system has; nothing is installed.
  python3 -B tools/test-declare-packages.py SCRATCH_PARENT
"""
import contextlib
import importlib.machinery
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.dont_write_bytecode = True
SOURCE = Path(__file__).resolve().parents[1]
loader = importlib.machinery.SourceFileLoader("declare_packages", str(SOURCE / "link/declare-packages"))
spec = importlib.util.spec_from_loader(loader.name, loader)
declare = importlib.util.module_from_spec(spec)
loader.exec_module(declare)
manifest_names = declare.cfg.manifest_names
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None


def machine(arch):
    """This process as on a machine of arch (its uname)."""
    return mock.patch.object(os, "uname", lambda: os.uname_result(("Linux", "fixture", "1", "1", arch)))


class DeclarePackages(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="declare-packages-", dir=SCRATCH)
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.src = self.root / "src"
        (self.src / "link").mkdir(parents=True)
        self.manifest = self.root / "packages"
        self.record = self.root / "state/declared-packages.json"
        self.define(["base", "linux-default"], {"desktop": ["labwc-locachy", "swaybg"],
                                                "view": ["libmupdf", "libarchive"],
                                                "audio": ["pipewire", "wiremix"]})
        (self.src / declare.BASELINE).write_text(json.dumps(
            {"base": ["base", "linux-default"],
             "modules": {"desktop": ["labwc-locachy", "swaybg"], "view": ["libmupdf", "libarchive"],
                         "audio": ["pipewire", "wiremix"]}}))

    def define(self, base, modules):
        (self.src / "packages").write_text("# the base\n" + "".join(p + "\n" for p in base))
        (self.src / "link/modules.json").write_text(json.dumps({n: {"packages": p} for n, p in modules.items()}))

    def run_declare(self):
        with contextlib.redirect_stdout(io.StringIO()):
            return declare.declare(self.src, self.manifest, self.record)

    def leaves(self):
        return manifest_names(self.manifest.read_text())

    def test_additions_of_declared_modules_once_and_removal_stays(self):
        # A system from before: its kernel swapped, the desktop and view modules on, audio off.
        self.manifest.write_text("base\nlinux-lts\nlabwc-locachy\nswaybg\nlibmupdf libarchive\n")
        self.define(["base", "linux-default", "sbctl"],
                    {"desktop": ["labwc-locachy", "xorg-xwayland", "swaybg"],
                     "view": ["libmupdf", "libarchive", "libraw", "chmlib"],
                     "audio": ["pipewire", "wiremix", "sof-firmware"]})
        groups = self.run_declare()
        self.assertEqual(groups, [("base", ["sbctl"]), ("module desktop", ["xorg-xwayland"]),
                                  ("module view", ["libraw", "chmlib"])])
        text = self.manifest.read_text()
        self.assertIn("# Added by a LOCachy update: module view\nlibraw\nchmlib\n", text)
        self.assertNotIn("linux-default", self.leaves())  # the swapped-out kernel stays out
        self.assertNotIn("sof-firmware", self.leaves())  # audio is not on this system
        self.assertEqual(json.loads(self.record.read_text())["modules"]["view"],
                         ["libmupdf", "libarchive", "libraw", "chmlib"])
        self.assertEqual(self.run_declare(), [])
        self.assertEqual(self.manifest.read_text(), text)
        # The user removes libraw: the next run leaves it removed.
        self.manifest.write_text(text.replace("libraw\n", ""))
        self.assertEqual(self.run_declare(), [])
        self.assertNotIn("libraw", self.leaves())
        # A later addition to the view module is declared, once.
        self.define(["base", "linux-default", "sbctl"],
                    {"desktop": ["labwc-locachy", "xorg-xwayland", "swaybg"],
                     "view": ["libmupdf", "libarchive", "libraw", "chmlib", "djvulibre"],
                     "audio": ["pipewire", "wiremix", "sof-firmware"]})
        self.assertEqual(self.run_declare(), [("module view", ["djvulibre"])])
        self.assertNotIn("libraw", self.leaves())

    def test_module_turned_on_later_counts_from_then(self):
        self.manifest.write_text("base\nlinux-default\n")
        self.define(["base", "linux-default"], {"desktop": ["labwc-locachy", "swaybg"],
                                                "view": ["libmupdf", "libarchive", "libraw"],
                                                "audio": ["pipewire", "wiremix"]})
        self.assertEqual(self.run_declare(), [])
        self.assertEqual(self.leaves(), ["base", "linux-default"])
        # Turned on (settings declares its packages), then the module grows.
        self.manifest.write_text("base\nlinux-default\nlibmupdf\nlibarchive\nlibraw\n")
        self.define(["base", "linux-default"], {"desktop": ["labwc-locachy", "swaybg"],
                                                "view": ["libmupdf", "libarchive", "libraw", "chmlib"],
                                                "audio": ["pipewire", "wiremix"]})
        self.assertEqual(self.run_declare(), [("module view", ["chmlib"])])

    def test_no_manifest_or_not_a_regular_file(self):
        self.assertEqual(self.run_declare(), [])
        self.assertFalse(self.record.exists())
        other = self.root / "other"
        other.write_text("base\n")
        self.manifest.symlink_to(other)
        with self.assertRaisesRegex(OSError, "not a regular file"):
            self.run_declare()
        self.assertFalse(self.record.exists())
        self.assertEqual(other.read_text(), "base\n")

    def test_shipped_definitions_declare_what_came_after_08d2a66(self):
        """The real source on a system installed at 08d2a66 with desktop and view."""
        base = json.loads((SOURCE / declare.BASELINE).read_text())
        self.assertEqual(base["commit"], "08d2a66")
        kept = [p for p in base["base"] if not p.startswith("linux-cachyos")] + ["linux-lts"]
        self.manifest.write_text("".join(p + "\n" for p in kept + base["modules"]["desktop"] +
                                         base["modules"]["view"]))
        # Published for x86-64 alone then.
        with machine("x86_64"), contextlib.redirect_stdout(io.StringIO()):
            groups = dict(declare.declare(SOURCE, self.manifest, self.record))
            current = declare.definitions(SOURCE)
        self.assertEqual(groups.get("module desktop"), ["xorg-xwayland", "xorg-xhost", "xdg-desktop-portal-gtk"])
        self.assertEqual(groups.get("module view"), ["libraw", "chmlib"])
        self.assertNotIn("module audio", groups)
        self.assertFalse(any(p.startswith("linux-cachyos") for p in self.leaves()))
        self.assertEqual(groups.get("base", []), [p for p in current["base"] if p not in base["base"]])

    def test_an_aarch64_system_gets_its_own_base_and_modules(self):
        """The shipped definitions on a new aarch64 system (its first run: no record): nothing of the
        x86-64 list or of a module it has not is declared, then or later."""
        with machine("aarch64"):
            current = declare.definitions(SOURCE)
            own = current["base"] + current["modules"]["desktop"]
            self.manifest.write_text("".join(p + "\n" for p in own))
            with contextlib.redirect_stdout(io.StringIO()):
                groups = declare.declare(SOURCE, self.manifest, self.record)
                self.assertEqual(declare.declare(SOURCE, self.manifest, self.record), [])
        self.assertEqual(groups, [])
        self.assertEqual(self.leaves(), own)
        self.assertIn("linux-aarch64", own)
        self.assertFalse({"linux-cachyos-bore", "cachyos-keyring", "archlinux-keyring", "intel-ucode", "amd-ucode"} & set(own))
        self.assertFalse({"gaming", "winmaint"} & set(current["modules"]))
        self.assertEqual(json.loads(self.record.read_text()), current)

    def test_a_required_module_comes_once_with_the_one_requiring_it(self):
        """Chinese Pinyin requires the CJK fonts: a system that has Pinyin but
        not the fonts gets them declared once; one the user removed stays out."""
        def modules(requires):
            entries = {"desktop": {"packages": ["labwc-locachy"]},
                       "cjk-fonts": {"packages": ["noto-fonts-cjk"], "fontconfig_lang": "zh"},
                       "ime": {"packages": ["librime", "words"], "choice": "ime"},
                       "ime-zh": {"packages": ["rime-frost-git"], "choice": "ime"}}
            if requires:
                entries["ime-zh"]["requires"] = ["ime", "cjk-fonts"]
            (self.src / "link/modules.json").write_text(json.dumps(entries))
        asked = []
        has_font = False
        def fontconfig_has(lang):
            asked.append(lang)
            return has_font
        original = declare.fontconfig_has
        declare.fontconfig_has = fontconfig_has
        self.addCleanup(setattr, declare, "fontconfig_has", original)
        (self.src / "packages").write_text("base\n")
        modules(False)
        self.manifest.write_text("base\nlibrime\nwords\nrime-frost-git\n")
        self.assertEqual(self.run_declare(), [])
        modules(True)
        self.assertEqual(self.run_declare(), [("module cjk-fonts (required by ime-zh)", ["noto-fonts-cjk"])])
        self.assertEqual(asked, ["zh"])
        self.assertIn("noto-fonts-cjk", self.leaves())
        self.assertEqual(json.loads(self.record.read_text())["requires"], {"ime-zh": ["ime", "cjk-fonts"]})
        self.manifest.write_text(self.manifest.read_text().replace("noto-fonts-cjk\n", ""))
        self.assertEqual(self.run_declare(), [])
        self.assertNotIn("noto-fonts-cjk", self.leaves())
        # Without Pinyin declared the requirement brings nothing.
        self.record.unlink()
        self.manifest.write_text("base\nlibrime\nwords\n")
        self.assertEqual(self.run_declare(), [])
        self.assertNotIn("noto-fonts-cjk", self.leaves())
        # Another CJK family fontconfig has (WenQuanYi, Source Han) is enough.
        self.record.unlink()
        self.manifest.write_text("base\nlibrime\nwords\nrime-frost-git\nwqy-zenhei\n")
        has_font = True
        self.assertEqual(self.run_declare(), [])
        self.assertNotIn("noto-fonts-cjk", self.leaves())

    def test_chinese_pinyin_requires_the_cjk_fonts_everywhere(self):
        """modules.json says it; make-root.sh (the installers' WITH_IME) and
        settings' Chinese Pinyin install what it says."""
        modules = json.loads((SOURCE / "link/modules.json").read_text())
        self.assertEqual(modules["ime-zh"]["requires"], ["ime", "cjk-fonts"])
        self.assertEqual(modules["cjk-fonts"]["fontconfig_lang"], "zh")
        self.assertTrue(all(modules[m].get("choice") == "ime" for m in ("ime", "ime-zh")))
        # make-root.sh's module step, as the installers run it.
        script = (SOURCE / "make-root.sh").read_text()
        step = script[script.index('python3 -I -B - "$s" '):]
        step = step[step.index("<<'PY'\n") + 7:step.index("\nPY\n")]
        self.assertTrue(step.strip(), "extracted make-root.sh module selection step is empty")
        for ime, wanted, unwanted in (("zh", {"librime", "words", "rime-frost-git", "noto-fonts-cjk"}, set()),
                                      ("en", {"librime", "words"}, {"rime-frost-git", "noto-fonts-cjk"}),
                                      ("0", set(), {"librime", "noto-fonts-cjk"})):
            root = self.root / ("make-root-" + ime)
            (root / "link").mkdir(parents=True)
            for helper in ("locachy_config.py", "locachy_sys.py", "locachy_upstream.py"):
                (root / "link" / helper).symlink_to(SOURCE / "link" / helper)
            (root / "link/modules.json").write_text(json.dumps(modules))
            (root / "packages").write_text("base\n")
            (root / "rc.conf").write_text("")
            result = subprocess.run([sys.executable, "-I", "-c", step, str(root), "1", "", "", ime],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            leaves = set(manifest_names((root / "packages").read_text()))
            self.assertTrue(wanted <= leaves, (ime, leaves))
            self.assertFalse(unwanted & leaves, (ime, leaves))
        # settings reads the modules (packages, requires, fontconfig_lang) from
        # the installed modules.json itself: no copy of the lists to compare.
        settings = (SOURCE / "progs/settings.c").read_text()
        self.assertIn('"/usr/local/share/locachy/modules.json"', settings)
        self.assertNotIn("#define CJK_FONT_PACKAGES", settings)
        self.assertIn("font_lang_present(lang)", settings)  # the module's fontconfig_lang

    def test_extdisplay_module_brings_what_make_builds_it_with_and_its_home_entry(self):
        """make.sh builds the receiver only with json-c and FFmpeg, and home lists
        only rc.conf's program_ keys: the module carries both, and settings' row
        installs the same packages and sets the same key."""
        module = json.loads((SOURCE / "link/modules.json").read_text())["extdisplay"]
        self.assertLessEqual({"ffmpeg", "json-c", "avahi", "botan"}, set(module["packages"]))
        make = (SOURCE / "make.sh").read_text()
        self.assertIn('EXTDISPLAY_PKGS="json-c libavcodec libavutil libswscale avahi-core"', make)
        # Pairing by code (Botan's SPAKE2+) in the broker and the sender.
        self.assertIn("pkg-config --exists $EXTDISPLAY_PKGS openssl botan-3", make)
        self.assertIn('"$src/progs/extdisplay-pair.c"', make)
        self.assertIn('"$lib/extdisplay-advertise"', make)
        self.assertIn('"$src/progs/extdisplay-discovery.c"', make)
        self.assertIn('"$src/progs/extdisplay-advertise.c"', make)
        self.assertIn('$(pkg-config --libs avahi-core)', make)
        # The receiver is installed as /usr/local/bin/extdisplay ($bin of make.sh).
        self.assertTrue("-o /usr/local/bin/extdisplay " in make or '-o "$bin/extdisplay" ' in make)
        self.assertIn("bin=/usr/local/bin ", make)
        # Its two ways of use are two entries of home, one program.
        self.assertEqual(module["rc"], {"program_extdisplay": "/usr/local/bin/extdisplay",
                                        "program_sendscreen": "/usr/local/bin/extdisplay --send"})
        # settings' row installs the module's packages and sets its rc keys from
        # modules.json (it keeps no copy of either).
        self.assertNotIn('"program_extdisplay", "/usr/local/bin/extdisplay"',
                         (SOURCE / "progs/settings.c").read_text())


if __name__ == "__main__":
    unittest.main()
