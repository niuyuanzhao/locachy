#!/usr/bin/env python3
"""Tests for link/locachy-ime-deploy and link/93-locachy-ime-deploy.hook.

Exercises schema_list filtering before/after Chinese schema installation,
atomic staging that preserves the previous build on failure, stamp-based
idempotence, --force redeploy, hook offline/container skipping, and (when
/usr/bin/rime_deployer is installed) real librime deployment.
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

SOURCE = Path(__file__).resolve().parents[1]
DEPLOY_SCRIPT = SOURCE / "link/locachy-ime-deploy"
HOOK_FILE = SOURCE / "link/93-locachy-ime-deploy.hook"


def _make_stub_deployer(path: Path, log_file: Path, *, fail: bool = False, require_installed: bool = True) -> Path:
    """Fake rime_deployer validating every schema_list entry exists in user or shared dir."""
    path.write_text(
        "#!/usr/bin/env python3\n"
        "import os, pathlib, re, sys\n"
        f"log = pathlib.Path({str(log_file)!r})\n"
        'with log.open("a", encoding="utf-8") as f:\n'
        '    f.write(" ".join(sys.argv[1:]) + "\\n")\n'
        f"if {fail!r}:\n"
        '    sys.stderr.write("stub deployer failure: simulated crash\\n")\n'
        "    sys.exit(1)\n"
        "mode = sys.argv[1]\n"
        'if mode == "--build":\n'
        "    user_dir, shared_dir = pathlib.Path(sys.argv[2]), pathlib.Path(sys.argv[3])\n"
        "    build = user_dir / 'build'\n"
        "    build.mkdir(parents=True, exist_ok=True)\n"
        "    default_custom = (user_dir / 'default.custom.yaml').read_text(encoding='utf-8')\n"
        "    schemas = re.findall(r'^\\s*-\\s*schema:\\s*([A-Za-z0-9_.-]+)', default_custom, re.M)\n"
        f"    if {require_installed!r}:\n"
        "        for sid in schemas:\n"
        "            if not ((user_dir / f'{sid}.schema.yaml').is_file() or (shared_dir / f'{sid}.schema.yaml').is_file()):\n"
        "                sys.stderr.write(f'[error] missing input schema: {sid}\\n')\n"
        "                sys.exit(1)\n"
        "    (build / 'default.yaml').write_text('schema_list: ' + ','.join(schemas) + '\\n', encoding='utf-8')\n"
        "    for sid in schemas:\n"
        "        src_yaml = (user_dir / f'{sid}.schema.yaml') if (user_dir / f'{sid}.schema.yaml').is_file() else (shared_dir / f'{sid}.schema.yaml')\n"
        "        txt = src_yaml.read_text(encoding='utf-8')\n"
        "        m_p = re.search(r'^\\s+prism:\\s*([A-Za-z0-9_.-]+)', txt, re.M)\n"
        "        m_d = re.search(r'^\\s+dictionary:\\s*([A-Za-z0-9_.-]+)', txt, re.M)\n"
        "        prism = m_p.group(1) if m_p else (m_d.group(1) if m_d else sid)\n"
        "        (build / f'{sid}.schema.yaml').write_text(f'schema:\\n  schema_id: {sid}\\ntranslator:\\n  dictionary: {prism}\\n', encoding='utf-8')\n"
        "        (build / f'{prism}.prism.bin').write_bytes(b'Rime::Prism/5.0\\0' + prism.encode())\n"
        'elif mode == "--compile":\n'
        "    schema_path, user_dir = pathlib.Path(sys.argv[2]), pathlib.Path(sys.argv[3])\n"
        "    sid = schema_path.name[:-len('.schema.yaml')]\n"
        "    build = user_dir / 'build'\n"
        "    build.mkdir(parents=True, exist_ok=True)\n"
        "    (build / f'{sid}.schema.yaml').write_text(f'schema:\\n  schema_id: {sid}\\ntranslator:\\n  dictionary: {sid}\\n', encoding='utf-8')\n"
        "    (build / f'{sid}.prism.bin').write_bytes(b'Rime::Prism/5.0\\0' + sid.encode())\n",
        encoding="utf-8",
    )
    path.chmod(0o755)
    return path


class ImeDeployTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="ime-deploy-")
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.user_dir = self.root / "user"
        self.shared_dir = self.root / "shared"
        self.plugins_dir = self.root / "plugins"
        self.shared_dir.mkdir()
        self.plugins_dir.mkdir()
        self.words = self.root / "words"
        self.words.write_text("apple\nbanana\ncherry\n", encoding="utf-8")
        self.librime = self.root / "librime.so.1.18.0"
        self.librime.write_bytes(b"fake-librime")
        self.rime_pc = self.root / "rime.pc"
        self.rime_pc.write_text("Name: rime\nVersion: 1.18.0\n", encoding="utf-8")
        self.log = self.root / "deployer.log"
        self.deployer = _make_stub_deployer(self.root / "rime_deployer", self.log)

    def _run(self, *extra, deployer=None, words=None):
        cmd = [
            sys.executable, "-I", str(DEPLOY_SCRIPT),
            "--source", str(SOURCE),
            "--user-dir", str(self.user_dir),
            "--shared-dir", str(self.shared_dir),
            "--words", str(words if words is not None else self.words),
            "--deployer", str(deployer if deployer is not None else self.deployer),
            "--librime", str(self.librime),
            "--plugins-dir", str(self.plugins_dir),
            "--rime-pc", str(self.rime_pc),
            "--no-signal",
            *extra,
        ]
        return subprocess.run(cmd, capture_output=True, text=True, timeout=30)

    def _calls(self) -> list[str]:
        return self.log.read_text(encoding="utf-8").splitlines() if self.log.is_file() else []

    def test_before_and_after_rime_frost_install_and_removal(self):
        # 1. Before rime-frost is installed (only luna_pinyin_simp + words): must succeed with zero missing-schema errors.
        (self.shared_dir / "luna_pinyin_simp.schema.yaml").write_text("schema:\n  schema_id: luna_pinyin_simp\n", encoding="utf-8")
        res = self._run()
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("deployed luna_pinyin_simp, easy_en", res.stdout)
        self.assertEqual(len(self._calls()), 1)
        default_custom = (self.user_dir / "default.custom.yaml").read_text(encoding="utf-8")
        self.assertNotIn("schema: rime_frost", default_custom)
        self.assertIn("schema: luna_pinyin_simp", default_custom)
        self.assertIn("schema: easy_en", default_custom)
        self.assertFalse((self.user_dir / "rime_frost.custom.yaml").exists())
        self.assertEqual((self.user_dir / "build/.librime-version").read_text(encoding="utf-8").strip(), "1.18.0")
        self.assertTrue((self.user_dir / "build/luna_pinyin_simp.prism.bin").is_file())
        self.assertTrue((self.user_dir / "build/easy_en.prism.bin").is_file())

        # 2. Unchanged second run is an instant no-op.
        res = self._run()
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(len(self._calls()), 1)

        # 3. Installing rime-frost later triggers redeploy with rime_frost.custom.yaml and switches schema_list.
        (self.shared_dir / "rime_frost.schema.yaml").write_text("schema:\n  schema_id: rime_frost\n", encoding="utf-8")
        res = self._run()
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(len(self._calls()), 2)
        default_custom = (self.user_dir / "default.custom.yaml").read_text(encoding="utf-8")
        self.assertIn("schema: rime_frost", default_custom)
        self.assertNotIn("schema: luna_pinyin_simp", default_custom)
        self.assertIn("schema: easy_en", default_custom)
        self.assertTrue((self.user_dir / "rime_frost.custom.yaml").is_file())
        self.assertTrue((self.user_dir / "build/rime_frost.prism.bin").is_file())

        # 4. --force redeploys even when nothing changed.
        res = self._run("--force")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(len(self._calls()), 3)

        # 5. Removing rime-frost cleans up rime_frost.custom.yaml and falls back cleanly without error.
        (self.shared_dir / "rime_frost.schema.yaml").unlink()
        res = self._run()
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(len(self._calls()), 4)
        self.assertFalse((self.user_dir / "rime_frost.custom.yaml").exists())
        self.assertNotIn("schema: rime_frost", (self.user_dir / "default.custom.yaml").read_text(encoding="utf-8"))
        self.assertTrue((self.user_dir / "build/luna_pinyin_simp.prism.bin").is_file())

    def test_failed_redeploy_preserves_existing_build_and_reports_error(self):
        (self.shared_dir / "rime_frost.schema.yaml").write_text("schema:\n  schema_id: rime_frost\n", encoding="utf-8")
        self.assertEqual(self._run().returncode, 0)
        sentinel = self.user_dir / "build/sentinel.marker"
        sentinel.write_text("keep-me\n", encoding="utf-8")

        bad_deployer = _make_stub_deployer(self.root / "bad_deployer", self.log, fail=True)
        res = self._run("--force", deployer=bad_deployer)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("simulated crash", res.stderr)
        self.assertTrue(sentinel.is_file(), "failed redeploy destroyed existing build/")
        self.assertEqual([p for p in self.user_dir.glob(".deploy.*") if p.name != ".deploy.lock"], [])

    def test_missing_words_omits_easy_en_without_error(self):
        (self.shared_dir / "luna_pinyin_simp.schema.yaml").write_text("schema:\n  schema_id: luna_pinyin_simp\n", encoding="utf-8")
        res = self._run(words=self.root / "no-such-words")
        self.assertEqual(res.returncode, 0, res.stderr)
        default_custom = (self.user_dir / "default.custom.yaml").read_text(encoding="utf-8")
        self.assertNotIn("schema: easy_en", default_custom)
        self.assertIn("schema: luna_pinyin_simp", default_custom)
        self.assertFalse((self.user_dir / "easy_en.schema.yaml").exists())

    def test_force_without_deployer_reports_error(self):
        missing = self.root / "no-such-deployer"
        res = self._run("--force", deployer=missing)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("is not installed", res.stderr)
        res_quiet = self._run(deployer=missing)
        self.assertEqual(res_quiet.returncode, 0, res_quiet.stderr)

    def test_hook_file_and_offline_skip(self):
        text = HOOK_FILE.read_text(encoding="utf-8")
        self.assertIn("Type = Path", text)
        for op in ("Operation = Install", "Operation = Upgrade", "Operation = Remove"):
            self.assertIn(op, text)
        for target in ("usr/share/rime-data/*", "usr/lib/librime.so*", "usr/lib/rime-plugins/*",
                       "usr/bin/rime_deployer", "usr/share/dict/words"):
            self.assertIn(f"Target = {target}", text)
        self.assertIn("When = PostTransaction", text)
        self.assertIn("Exec = /usr/local/lib/locachy/locachy-ime-deploy --hook", text)

        # Outside a live LOCachy PID 1 root (test environment), --hook exits 0 without touching user_dir.
        res = self._run("--hook")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(self._calls(), [])

    def test_real_rime_deployer_without_rime_frost(self):
        real_deployer = Path("/usr/bin/rime_deployer")
        real_shared = Path("/usr/share/rime-data")
        if not (real_deployer.is_file() and os.access(real_deployer, os.X_OK)
                and (real_shared / "luna_pinyin_simp.schema.yaml").is_file()):
            self.skipTest("host has no real rime_deployer and rime-data")
        # Stage a shared dir that deliberately lacks rime_frost.schema.yaml.
        shared = self.root / "real-shared"
        shutil.copytree(real_shared, shared, symlinks=True)
        (shared / "rime_frost.schema.yaml").unlink(missing_ok=True)
        res = subprocess.run([
            sys.executable, "-I", str(DEPLOY_SCRIPT),
            "--source", str(SOURCE),
            "--user-dir", str(self.user_dir),
            "--shared-dir", str(shared),
            "--words", str(self.words),
            "--no-signal",
        ], capture_output=True, text=True, timeout=60)
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        self.assertTrue((self.user_dir / "build/default.yaml").is_file())
        self.assertTrue((self.user_dir / "build/easy_en.prism.bin").is_file())
        self.assertTrue((self.user_dir / "build/luna_pinyin_simp.prism.bin").is_file())
        self.assertNotIn("missing input schema", res.stderr)



class FrostRecipeTests(unittest.TestCase):
    """aur-patches/rime-frost-git.sed: short replies the dictionary lacks."""

    RECIPE = ('_pkgbase=rime-frost\nbuild() {\n  cd "${_pkgbase}" || return\n\n  :\n}\n'
              'package() {\n  cd "${_pkgbase}" || return\n}\n')

    def test_words_without_a_weight_are_added(self):
        patched = subprocess.run(["sed", "-f", SOURCE / "aur-patches/rime-frost-git.sed"], input=self.RECIPE,
                                 check=True, capture_output=True, text=True).stdout
        self.assertEqual(patched.partition("package() {")[2], self.RECIPE.partition("package() {")[2])
        with tempfile.TemporaryDirectory() as root:
            tree = Path(root, "rime-frost")
            (tree / "cn_dicts").mkdir(parents=True)
            (tree / "rime_frost.dict.yaml").write_text(
                "---\nname: rime_frost\nimport_tables:\n  - cn_dicts/base  # words\n  # - cn_dicts/large\n...\n", encoding="utf-8")
            table = "---\nname: {}\n...\n{}"
            (tree / "cn_dicts/base.dict.yaml").write_text(
                table.format("base", "会的\thui de\t12\n是的\tshi de\t0\n可以\tke yi\t9\n"), encoding="utf-8")
            (tree / "cn_dicts/large.dict.yaml").write_text(table.format("large", "要的\tyao de\t7\n"), encoding="utf-8")
            subprocess.run(["bash", "-euc", patched + "build"], cwd=root, check=True)
            header, _, rows = (tree / "cn_dicts/replies.dict.yaml").read_text(encoding="utf-8").partition("\n...\n")
            self.assertIn("name: replies", header)
            rows = [row.split("\t") for row in rows.splitlines()]
            words = {row[0] for row in rows}
            self.assertTrue(all(len(row) == 3 and int(row[2]) > 0 for row in rows))
            self.assertEqual(len(words), len(rows))
            # Missing, of no weight, and in a table that is not used; not one that has a weight.
            self.assertLessEqual({"可以的", "是的", "要的"}, words)
            self.assertNotIn("会的", words)
            self.assertEqual((tree / "rime_frost.dict.yaml").read_text(encoding="utf-8").count("\n  - cn_dicts/replies\n"), 1)


if __name__ == "__main__":
    unittest.main()
