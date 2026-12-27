#!/usr/bin/env python3
"""locachy_stack without the network: the newest version of each package wins
across the layers, an exact tie goes to the higher layer, libalpm decides the
order, and the merged database is what pacman then resolves.

  python3 -B tools/test-stack-merge.py [SCRATCH_PARENT]
  unshare --user --map-root-user python3 -B tools/test-stack-merge.py [SCRATCH_PARENT]

Fixture databases are built as pacman builds them (a gzipped tar of
NAME-VERSION/desc entries). The pacman checks run only when pacman is here.
Run it as root too (a user namespace's will do): root's extraction is the one
that would try to restore the entries' owners.
"""
import contextlib
import http.server
import importlib.machinery
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import threading
import unittest
from unittest import mock

sys.dont_write_bytecode = True
SOURCE = Path(__file__).resolve().parents[1]
loader = importlib.machinery.SourceFileLoader("locachy_stack", str(SOURCE / "link/locachy_stack.py"))
spec = importlib.util.spec_from_loader(loader.name, loader)
stack = importlib.util.module_from_spec(spec)
loader.exec_module(stack)
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None
HAVE_PACMAN = shutil.which("pacman") is not None and shutil.which("pacman-conf") is not None
HAVE_GPG = shutil.which("gpg") is not None and shutil.which("pacman-key") is not None


def desc(name, version):
    """A sync database entry with the fields a real one has (pacman -Sp needs them)."""
    return (f"%FILENAME%\n{name}-{version}-x86_64.pkg.tar.zst\n\n%NAME%\n{name}\n\n"
            f"%BASE%\n{name}\n\n%VERSION%\n{version}\n\n%DESC%\nfixture\n\n"
            f"%CSIZE%\n1024\n\n%ISIZE%\n4096\n\n%SHA256SUM%\n{'0' * 64}\n\n"
            f"%ARCH%\nx86_64\n\n%BUILDDATE%\n1700000000\n\n%PACKAGER%\nfixture\n\n").encode()


def write_db(path, packages):
    """packages: [(name, version)] as a repository database: NAME-VERSION/desc
    entries, owned by uid 1000 as CachyOS's are (root in a user namespace
    cannot restore that owner; the merge must not try)."""
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w:gz") as tar:
        for name, version in packages:
            data = desc(name, version)
            info = tarfile.TarInfo(f"{name}-{version}/desc")
            info.size = len(data)
            info.uid = info.gid = 1000
            tar.addfile(info, io.BytesIO(data))
    Path(path).write_bytes(buffer.getvalue())


def serve(root, requests=None):
    """An HTTP mirror of root, answering If-Modified-Since as a real one does;
    (path, status) of each request appended to requests."""
    class Handler(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *a, **kw):
            super().__init__(*a, directory=str(root), **kw)

        def log_request(self, code="-", size="-"):
            if requests is not None:
                requests.append((self.path, int(code)))

        def log_message(self, *a):
            pass
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv


def db_packages(path):
    found = []
    with tarfile.open(path, "r:gz") as tar:
        for member in tar.getmembers():
            if member.name.endswith("/desc"):
                text = tar.extractfile(member).read().decode()
                name = text.split("%NAME%\n", 1)[1].split("\n", 1)[0]
                version = text.split("%VERSION%\n", 1)[1].split("\n", 1)[0]
                found.append((name, version))
    return sorted(found)


class Merge(unittest.TestCase):
    def setUp(self):
        self.base = Path(tempfile.mkdtemp(prefix="stack-test-", dir=SCRATCH))
        # A cleanup, so that those a test adds (its gpg agent stopped) run first.
        self.addCleanup(shutil.rmtree, self.base, ignore_errors=True)
        self.source = self.base / "source"
        self.target = self.base / "target"
        self.source.mkdir()
        self.target.mkdir()

    def layers(self, **repos):
        for repo, packages in repos.items():
            write_db(self.source / f"{repo}.db", packages)
            (self.source / f"{repo}.db.sig").write_bytes(b"signature of " + repo.encode())

    def merged(self, order):
        summary = stack.merge(str(self.source), str(self.target), order)
        return {repo: db_packages(self.target / f"{repo}.db") for repo in order}, summary

    def signing_key(self):
        """A pacman gpgdir trusting one generated key, and sign(path) with it."""
        gpgdir = self.base / "gnupg"
        gpgdir.mkdir(mode=0o700)
        self.addCleanup(subprocess.run, ["gpgconf", "--homedir", str(gpgdir), "--kill", "all"],
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        env = dict(os.environ, GNUPGHOME=str(gpgdir))
        subprocess.run(["gpg", "--batch", "--passphrase", "", "--quick-generate-key",
                        "Mirror Test <mirror@test>", "default", "default", "never"],
                       env=env, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        fpr = [l.split(":")[9] for l in subprocess.check_output(
            ["gpg", "--list-keys", "--with-colons"], env=env, text=True).splitlines() if l.startswith("fpr:")][0]
        subprocess.run(["gpg", "--import-ownertrust"], env=env, input=f"{fpr}:6:\n",
                       text=True, check=True, stderr=subprocess.DEVNULL)
        subprocess.run(["gpg", "--batch", "--export", "-o", str(gpgdir / "pubring.gpg")], env=env, check=True)

        def sign(path):
            subprocess.run(["gpg", "--batch", "--yes", "--detach-sign", "-o", str(path) + ".sig", str(path)],
                           env=env, check=True, stderr=subprocess.DEVNULL)
        return gpgdir, sign

    def test_newer_lower_layer_wins(self):
        self.layers(top=[("openssl", "3.6.5-1.1")], bottom=[("openssl", "4.1.0-1")])
        got, _ = self.merged(["top", "bottom"])
        self.assertEqual(got["top"], [])
        self.assertEqual(got["bottom"], [("openssl", "4.1.0-1")])

    def test_exact_tie_goes_to_the_higher_layer(self):
        self.layers(top=[("zlib", "1.3.2-1")], bottom=[("zlib", "1.3.2-1")])
        got, _ = self.merged(["top", "bottom"])
        self.assertEqual(got["top"], [("zlib", "1.3.2-1")])
        self.assertEqual(got["bottom"], [])

    def test_rebuild_suffix_is_newer_than_its_release(self):
        # ALHP's rebuilds carry .1: 3.6.5-1.1 is newer than 3.6.5-1, so the layer above wins.
        self.layers(top=[("coreutils", "9.12-2.1")], bottom=[("coreutils", "9.12-2")])
        got, _ = self.merged(["top", "bottom"])
        self.assertEqual(got["top"], [("coreutils", "9.12-2.1")])
        self.assertEqual(got["bottom"], [])

    def test_older_upper_layer_is_replaced_by_newer_lower_one(self):
        self.layers(top=[("tor", "0.4.9.14-1.1")], bottom=[("tor", "0.4.9.16-1")])
        got, _ = self.merged(["top", "bottom"])
        self.assertEqual(got["top"], [])
        self.assertEqual(got["bottom"], [("tor", "0.4.9.16-1")])

    def test_epoch_beats_a_higher_plain_version(self):
        self.layers(top=[("vim", "9.2-1")], bottom=[("vim", "1:9.1-1")])
        got, _ = self.merged(["top", "bottom"])
        self.assertEqual(got["bottom"], [("vim", "1:9.1-1")])
        self.assertEqual(got["top"], [])

    def test_package_in_one_layer_stays_there(self):
        self.layers(top=[("libfoo", "1-1.1")], bottom=[("libbar", "2-1")])
        got, _ = self.merged(["top", "bottom"])
        self.assertEqual(got["top"], [("libfoo", "1-1.1")])
        self.assertEqual(got["bottom"], [("libbar", "2-1")])

    def test_the_boards_kernel_comes_from_its_layer_alone_and_nothing_else_does(self):
        self.layers(core=[("linux-board", "99-1"), ("linux", "7-1")], board=[("linux-board", "7.3-0"), ("linux", "8-1")])
        for order in (["core", "board"], ["board", "core"]):
            got, _ = self.merged(order)
            self.assertEqual(got, {"core": [("linux", "7-1")], "board": [("linux-board", "7.3-0")]})
        self.assertEqual(self.merged(["core"])[0], {"core": [("linux", "7-1")]})  # nor while the layer is not there

    def test_each_name_is_in_exactly_one_layer_afterwards(self):
        self.layers(a=[("p", "2-1"), ("q", "1-1.1")], b=[("p", "1-1"), ("q", "1-1"), ("r", "5-1")],
                    c=[("p", "2-1"), ("r", "4-1")])
        got, _ = self.merged(["a", "b", "c"])
        held = sorted(name for packages in got.values() for name, _ in packages)
        self.assertEqual(held, ["p", "q", "r"])
        self.assertEqual(dict(got["a"]), {"p": "2-1", "q": "1-1.1"})
        self.assertEqual(got["b"], [("r", "5-1")])
        self.assertEqual(got["c"], [])

    def test_unchanged_database_keeps_its_signature_and_time(self):
        # The mirror's time, as pacman set it: a refresh then finds it up to date.
        self.layers(only=[("x", "1-1")])
        for name in ("only.db", "only.db.sig"):
            os.utime(self.source / name, (1700000000, 1700000000))
        self.merged(["only"])
        self.assertEqual((self.target / "only.db.sig").read_bytes(), b"signature of only")
        for name in ("only.db", "only.db.sig"):
            self.assertEqual((self.target / name).stat().st_mtime, 1700000000)

    def test_rewritten_database_has_no_signature_and_time_0(self):
        # Older than any mirror's copy: a plain pacman -Sy fetches it again
        # whole, never pairing it with the mirror's signature.
        self.layers(top=[("p", "1-1.1")], bottom=[("p", "1-1"), ("keep", "3-1")])
        (self.target / "bottom.db.sig").write_bytes(b"signature of an older bottom")
        self.merged(["top", "bottom"])
        self.assertFalse((self.target / "bottom.db.sig").exists())
        self.assertTrue((self.target / "top.db.sig").exists())
        self.assertEqual((self.target / "bottom.db").stat().st_mtime, 0)
        self.assertNotEqual((self.target / "top.db").stat().st_mtime, 0)

    def test_in_place_merge_keeps_unchanged_signatures_and_drops_losers(self):
        self.layers(top=[("p", "1-1.1")], bottom=[("p", "1-1"), ("keep", "3-1")])
        summary = stack.merge(str(self.source), str(self.source), ["top", "bottom"])
        self.assertEqual(summary["top"], (1, 0))
        self.assertEqual(summary["bottom"], (1, 1))
        self.assertEqual(db_packages(self.source / "bottom.db"), [("keep", "3-1")])
        self.assertEqual((self.source / "top.db.sig").read_bytes(), b"signature of top")

    def test_removed_repository_database_is_dropped_from_target(self):
        self.layers(keep=[("a", "1-1")])
        write_db(self.target / "gone.db", [("z", "1-1")])
        stack.merge(str(self.source), str(self.target), ["keep"])
        self.assertFalse((self.target / "gone.db").exists())

    def test_copy_an_interrupted_merge_left_is_removed(self):
        self.layers(keep=[("a", "1-1")])
        (self.target / "keep.db.locachy-new").write_bytes(b"half written")
        self.merged(["keep"])
        self.assertFalse((self.target / "keep.db.locachy-new").exists())
        self.assertEqual(db_packages(self.target / "keep.db"), [("a", "1-1")])

    def test_record_and_published_mismatch(self):
        self.layers(keep=[("a", "1-1")])
        self.merged(["keep"])
        record = self.base / "published.json"
        stack.record(str(self.target), str(record))
        with mock.patch.object(stack, "repositories", lambda config: ["keep"]):
            self.assertIsNone(stack.published_mismatch(str(self.target), "pacman.conf", str(record)))
            write_db(self.target / "keep.db", [("a", "2-1")])
            self.assertIn("keep.db is not the database LOCachy published",
                          stack.published_mismatch(str(self.target), "pacman.conf", str(record)))
            # Nothing recorded yet: nothing to compare with.
            self.assertIsNone(stack.published_mismatch(str(self.target), "pacman.conf", str(self.base / "absent.json")))
            (self.base / "broken.json").write_text("{")
            self.assertIn("unreadable", stack.published_mismatch(str(self.target), "pacman.conf",
                                                                 str(self.base / "broken.json")))
        with mock.patch.object(stack, "repositories", mock.Mock(side_effect=OSError("no pacman-conf"))):
            self.assertIn("cannot be checked", stack.published_mismatch(str(self.target), "pacman.conf", str(record)))
        json.loads(record.read_text())

    @unittest.skipUnless(HAVE_PACMAN, "pacman is not installed here")
    def test_pacman_resolves_the_merged_databases(self):
        # As LOCachy uses it: the merged set is a dbpath's sync directory, read
        # by pacman directly (no -Sy on it).
        self.layers(top=[("app", "2-1.1")], bottom=[("app", "2-1"), ("lib", "1-1")])
        conf = self.base / "pacman.conf"
        conf.write_text("[options]\nArchitecture = x86_64\nSigLevel = Never\n"
                        "[top]\nServer = file:///nonexistent\n[bottom]\nServer = file:///nonexistent\n")
        dbpath = self.base / "db"
        (dbpath / "local").mkdir(parents=True)
        stack.merge(str(self.source), str(dbpath / "sync"), stack.repositories(str(conf)))
        pacman = ["pacman", "--config", str(conf), "--dbpath", str(dbpath), "--logfile", "/dev/null"]
        listed = subprocess.run(pacman + ["-Sl"], capture_output=True, text=True)
        self.assertEqual(listed.returncode, 0, listed.stderr)
        self.assertIn("top app 2-1.1", listed.stdout)
        self.assertNotIn("bottom app", listed.stdout)
        self.assertIn("bottom lib 1-1", listed.stdout)
        picked = subprocess.run(pacman + ["-Sp", "--print-format", "%r/%n %v", "app", "lib"],
                                capture_output=True, text=True)
        self.assertEqual(picked.returncode, 0, picked.stderr)
        self.assertEqual(sorted(picked.stdout.split("\n")[:-1]), ["bottom/lib 1-1", "top/app 2-1.1"])

    def test_cli_merge_and_record_match_make_root_invocation(self):
        self.layers(top=[("app", "2-1.1")], bottom=[("app", "2-1"), ("lib", "1-1")])
        conf = self.base / "pacman.conf"
        conf.write_text("[options]\nArchitecture = x86_64\nSigLevel = Never\n"
                        "[top]\nServer = file:///nonexistent\n[bottom]\nServer = file:///nonexistent\n")
        merged = self.base / "cli-sync"
        record = self.base / "published.json"
        r = subprocess.run([sys.executable, "-I", str(SOURCE / "link/locachy_stack.py"), "merge",
                            "--config", str(conf), "--from", str(self.source), "--to", str(merged)],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertEqual(db_packages(merged / "top.db"), [("app", "2-1.1")])
        self.assertEqual(db_packages(merged / "bottom.db"), [("lib", "1-1")])
        r = subprocess.run([sys.executable, "-I", str(SOURCE / "link/locachy_stack.py"), "record",
                            "--sync", str(merged), "--file", str(record)],
                           capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIsNone(stack.published_mismatch(str(merged), str(conf), str(record)))

    @unittest.skipUnless(HAVE_PACMAN and HAVE_GPG, "pacman and gpg are required")
    def test_fetch_merged_clean_staging_and_pgp_mirror_fallback(self):
        gpgdir, sign = self.signing_key()

        # Mirror 1: valid 'top', INVALID PGP signature on 'bottom' (HTTP 200 skewed .db + .sig)
        # Mirror 2: valid 'top' and valid 'bottom'
        m1 = self.base / "m1"
        m2 = self.base / "m2"
        for root, repo, pkgs in (
            (m1, "top", [("a", "2-1.1")]),
            (m1, "bottom", [("a", "2-1"), ("b", "1-1")]),
            (m2, "top", [("a", "2-1.1")]),
            (m2, "bottom", [("a", "2-1"), ("b", "1-1")]),
        ):
            rdir = root / repo
            rdir.mkdir(parents=True, exist_ok=True)
            write_db(rdir / f"{repo}.db", pkgs)
            sign(rdir / f"{repo}.db")
        # Corrupt m1/bottom/bottom.db after signing to simulate CDN/mirror .db vs .db.sig mismatch
        bad_db = m1 / "bottom/bottom.db"
        bad_db.write_bytes(bad_db.read_bytes() + b"skew")

        s1, s2 = serve(m1), serve(m2)
        try:
            ml = self.base / "mirrorlist"
            ml.write_text(f"Server = http://127.0.0.1:{s1.server_address[1]}/$repo\n"
                          f"Server = http://127.0.0.1:{s2.server_address[1]}/$repo\n")
            conf = self.base / "pacman.conf"
            conf.write_text("[options]\nArchitecture = x86_64\nSigLevel = Required DatabaseOptional\n"
                            "DownloadUser = root\n"
                            f"[top]\nInclude = {ml}\n[bottom]\nInclude = {ml}\n")

            raw = self.base / "raw"
            merged = self.base / "merged"
            # Pre-seed dirty raw/sync with corrupt .db, stale .sig, and leftover .part:
            # with no record of a merge that read them, none is staged, so pacman never
            # validates stale local files, and the .part is not kept.
            (raw / "sync").mkdir(parents=True)
            (raw / "sync/top.db").write_bytes(b"corrupt_old_db")
            shutil.copyfile(m1 / "top/top.db.sig", raw / "sync/top.db.sig")
            (raw / "sync/bottom.db.part").write_bytes(b"stale_part")

            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                stack.fetch_merged(conf, merged, raw_dir=raw, gpgdir=gpgdir,
                                   disable_sandbox_filesystem=True, show_output=True)
            self.assertEqual(len(db_packages(merged / "sync/top.db")), 1)
            # Visible fallback logged for 'bottom'; no bogus pre-download error for 'top'
            self.assertIn("bottom: PGP signature invalid on", err.getvalue())
            self.assertIn(f"127.0.0.1:{s2.server_address[1]}/bottom", err.getvalue())
            self.assertNotIn("top: signature", err.getvalue())
            self.assertFalse((raw / "sync/bottom.db.part").exists())
            self.assertEqual(db_packages(merged / "sync/bottom.db"), [("b", "1-1")])

            # Fail closed when ALL mirrors serve invalid PGP signatures; previous raw/sync stays intact.
            # Both mirrors' bottom is newer than the copy kept from the refresh above, so it is
            # fetched, not kept on a 304: the kept copy is dropped first, then each mirror fails.
            prev_bottom = (raw / "sync/bottom.db").read_bytes()
            bad_db2 = m2 / "bottom/bottom.db"
            bad_db2.write_bytes(bad_db2.read_bytes() + b"skew2")
            newer = (raw / "sync/bottom.db").stat().st_mtime + 60
            for db in (bad_db, bad_db2):
                os.utime(db, (newer, newer))
            err = io.StringIO()
            with contextlib.redirect_stderr(err), self.assertRaises(RuntimeError) as ctx:
                stack.fetch_merged(conf, merged, raw_dir=raw, gpgdir=gpgdir,
                                   disable_sandbox_filesystem=True)
            self.assertIn("signature from", str(ctx.exception))
            self.assertIn("bottom: did not verify with the copy kept from the last refresh", err.getvalue())
            self.assertIn("bottom: PGP signature invalid on", err.getvalue())
            self.assertEqual((raw / "sync/bottom.db").read_bytes(), prev_bottom)
        finally:
            s1.shutdown()
            s1.server_close()
            s2.shutdown()
            s2.server_close()

    @unittest.skipUnless(HAVE_PACMAN and HAVE_GPG, "pacman and gpg are required")
    def test_fetch_merged_keeps_what_the_mirror_says_is_unchanged(self):
        # pacman -Sy over the last merge's databases: the mirror's 304 keeps a
        # copy (bytes, time, no merge), a newer database is fetched, a raw copy
        # the record does not vouch for is never staged, and a kept copy the
        # mirror's signature no longer verifies is fetched again whole.
        gpgdir, sign = self.signing_key()
        mirror, old = self.base / "mirror", 1700000000

        def publish(repo, packages, when, signed):
            rdir = mirror / repo
            rdir.mkdir(parents=True, exist_ok=True)
            write_db(rdir / f"{repo}.db", packages)
            if signed:
                sign(rdir / f"{repo}.db")
            for path in rdir.iterdir():
                os.utime(path, (when, when))
            return (rdir / f"{repo}.db").read_bytes()

        publish("top", [("a", "2-1.1")], old, signed=True)
        publish("bottom", [("a", "2-1"), ("b", "1-1")], old, signed=False)
        requests = []
        srv = serve(mirror, requests)
        self.addCleanup(srv.server_close)
        self.addCleanup(srv.shutdown)
        conf = self.base / "pacman.conf"
        conf.write_text("[options]\nArchitecture = x86_64\nSigLevel = Required DatabaseOptional\n"
                        "DownloadUser = root\n" + "".join(
                            f"[{repo}]\nServer = http://127.0.0.1:{srv.server_address[1]}/$repo\n"
                            for repo in ("top", "bottom")))
        raw, merged = self.base / "raw", self.base / "merged"

        def fetch():
            """({repo: merged packages}, merges run, {path: [status, ...]}, stderr) of one refresh."""
            requests.clear()
            err = io.StringIO()
            with contextlib.redirect_stderr(err), mock.patch.object(stack, "merge", wraps=stack.merge) as merge:
                stack.fetch_merged(conf, merged, raw_dir=raw, gpgdir=gpgdir,
                                   disable_sandbox_filesystem=True)
            statuses = {}
            for path, code in requests:
                statuses.setdefault(path, []).append(code)
            counts = {repo: len(db_packages(merged / "sync" / f"{repo}.db")) for repo in ("top", "bottom")}
            return counts, merge.call_count, statuses, err.getvalue()

        def kept(name):
            path = raw / "sync" / name
            return path.read_bytes(), path.stat().st_mtime

        summary, merges, got, _ = fetch()
        self.assertEqual(summary, {"top": 1, "bottom": 1})
        self.assertEqual((merges, got["/top/top.db"], got["/bottom/bottom.db"]), (1, [200], [200]))
        self.assertEqual((raw / "sync/top.db").stat().st_mtime, old)  # the mirror's time, as pacman sets it
        first = {name: kept(name) for name in ("top.db", "top.db.sig", "bottom.db")}
        merged_inode = (merged / "sync/bottom.db").stat().st_ino

        # Nothing changed on the mirror: both kept on its 304, as they were; the merge is not run again.
        summary, merges, got, _ = fetch()
        self.assertEqual(summary, {"top": 1, "bottom": 1})
        self.assertEqual((merges, got["/top/top.db"], got["/bottom/bottom.db"]), (0, [304], [304]))
        self.assertEqual({name: kept(name) for name in first}, first)
        self.assertEqual((merged / "sync/bottom.db").stat().st_ino, merged_inode)

        # A newer bottom is fetched, top still kept, and the merge runs on the new set.
        new_bottom = publish("bottom", [("a", "2-1"), ("b", "1-1"), ("c", "1-1")], old + 100, signed=False)
        summary, merges, got, _ = fetch()
        self.assertEqual((merges, got["/top/top.db"], got["/bottom/bottom.db"]), (1, [304], [200]))
        self.assertEqual(kept("bottom.db"), (new_bottom, old + 100))
        self.assertEqual(db_packages(merged / "sync/bottom.db"), [("b", "1-1"), ("c", "1-1")])

        # A raw copy that is not the recorded one (cut short, its time kept) is never staged: it
        # is fetched whole. The set is then the recorded merge's again, so no merge runs.
        (raw / "sync/bottom.db").write_bytes(new_bottom[:20])
        os.utime(raw / "sync/bottom.db", (old + 100, old + 100))
        summary, merges, got, _ = fetch()
        self.assertEqual((merges, got["/top/top.db"], got["/bottom/bottom.db"]), (0, [304], [200]))
        self.assertEqual(kept("bottom.db"), (new_bottom, old + 100))

        # The mirror's top changes under an older time: its 304 keeps the copy, which the
        # mirror's new signature does not verify. Fetched again whole from the same mirror.
        new_top = publish("top", [("a", "2-1.2")], old - 100, signed=True)
        summary, merges, got, err = fetch()
        self.assertEqual(got["/top/top.db"], [304, 200])
        self.assertIn("top: did not verify with the copy kept from the last refresh", err)
        self.assertNotIn("PGP signature invalid on", err)
        self.assertEqual(kept("top.db"), (new_top, old - 100))
        self.assertEqual((merges, summary), (1, {"top": 1, "bottom": 2}))

    def test_trusted_fingerprints_parsing(self):
        kdir = self.base / "keyrings"
        kdir.mkdir()
        f1 = "a" * 40
        f2 = "0123456789abcdef0123456789ABCDEF01234567"
        f3 = "f" * 40
        (kdir / "alpha-trusted").write_text(
            f"# comment line\n\n  {f1}:4:\n"
            f"not-a-fingerprint:4:\n"
            f"{'b' * 39}:4:\n"
            f"{'c' * 41}:4:\n"
            f"{f2}:4:extra\n"
            f"{f1.upper()}:4:\n",
            encoding="utf-8",
        )
        (kdir / "beta-trusted").write_text(
            f"{f2.lower()}:4:\n  {f3}\n",
            encoding="utf-8",
        )
        # Non-matching names and symlinks are ignored.
        (kdir / "ignored.txt").write_text("9" * 40 + ":4:\n", encoding="utf-8")
        (kdir / "link-trusted").symlink_to(kdir / "beta-trusted")
        self.assertEqual(stack.trusted_fingerprints(kdir), [f1.upper(), f2.upper(), f3.upper()])
        self.assertEqual(stack.trusted_fingerprints(self.base / "missing-keyrings"), [])

    def test_keyring_packages_mixed_owned_and_unowned(self):
        kdir = self.base / "keyrings"
        kdir.mkdir()
        (kdir / "first.gpg").write_bytes(b"k1")
        (kdir / "second.gpg").write_bytes(b"k2")
        (kdir / "unowned.gpg").write_bytes(b"k3")
        (kdir / "symlink.gpg").symlink_to(kdir / "first.gpg")
        seen_cmd = []

        def fake_run(cmd, **kwargs):
            seen_cmd.append(cmd)
            return subprocess.CompletedProcess(
                cmd, 1,
                stdout="second-keyring\nfirst-keyring\n\nfirst-keyring\ninvalid pkg name\n",
                stderr="error: No package owns .../unowned.gpg\n",
            )

        with mock.patch.object(stack.subprocess, "run", side_effect=fake_run):
            pkgs = stack.keyring_packages(db_path=self.base / "db", keyrings_dir=kdir)
        self.assertEqual(pkgs, ["first-keyring", "second-keyring"])
        self.assertEqual(seen_cmd[0][:4], ["pacman", "--dbpath", str(self.base / "db"), "-Qoq"])
        self.assertEqual(seen_cmd[0][4:], [str(kdir / "first.gpg"), str(kdir / "second.gpg"), str(kdir / "unowned.gpg")])
        self.assertEqual(stack.keyring_packages(db_path=self.base / "db", keyrings_dir=self.base / "empty"), [])
        with mock.patch.object(stack.subprocess, "run", side_effect=FileNotFoundError):
            self.assertEqual(stack.keyring_packages(db_path=self.base / "db", keyrings_dir=kdir), [])

    def test_damaged_keyring_packages_detects_qkk_failures(self):
        kdir = self.base / "keyrings"

        def fake_run(cmd, **kwargs):
            pkg = cmd[-1]
            if pkg == "good-keyring":
                return subprocess.CompletedProcess(cmd, 0, stdout="good-keyring: 5 total files, 0 altered files\n", stderr="")
            if pkg == "bad-rc-keyring":
                return subprocess.CompletedProcess(
                    cmd, 1,
                    stdout="bad-rc-keyring: 5 total files, 1 altered file\n",
                    stderr=f"warning: bad-rc-keyring: {kdir}/bad.gpg (No such file or directory)\n",
                )
            return subprocess.CompletedProcess(
                cmd, 0,
                stdout=f"warning: warn-keyring: {kdir}/warn.gpg (Size mismatch)\n",
                stderr="",
            )

        with mock.patch.object(stack.subprocess, "run", side_effect=fake_run):
            damaged = stack.damaged_keyring_packages(
                ["warn-keyring", "good-keyring", "bad-rc-keyring", "bad-rc-keyring"],
                db_path=self.base / "db",
                keyrings_dir=kdir,
            )
        self.assertEqual(damaged, ["bad-rc-keyring", "warn-keyring"])

    @unittest.skipUnless(HAVE_PACMAN and HAVE_GPG, "pacman, pacman-key and gpg are required")
    def test_rebuild_gpgdir_replaces_corrupt_dir_and_preserves_on_failure(self):
        # Generate a real signing key and export it as a minimal pacman keyring.
        gen_home = self.base / "gen-gnupg"
        gen_home.mkdir(mode=0o700)
        gen_env = dict(os.environ, GNUPGHOME=str(gen_home), LC_ALL="C")
        try:
            subprocess.run(["gpg", "--batch", "--passphrase", "", "--quick-generate-key",
                            "Rebuild Test <rebuild@test>", "default", "default", "never"],
                           env=gen_env, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            fpr = [l.split(":")[9] for l in subprocess.check_output(
                ["gpg", "--list-keys", "--with-colons"], env=gen_env, text=True).splitlines()
                if l.startswith("fpr:")][0]
            kdir = self.base / "keyrings"
            kdir.mkdir(mode=0o755)
            subprocess.run(["gpg", "--batch", "--export", "-o", str(kdir / "test.gpg"), fpr],
                           env=gen_env, check=True)
            (kdir / "test-trusted").write_text(f"{fpr}:4:\n", encoding="utf-8")

            # Build a signed repository database to verify end-to-end with pacman -Sy.
            repo_root = self.base / "repo"
            rdir = repo_root / "sample"
            rdir.mkdir(parents=True)
            write_db(rdir / "sample.db", [("pkg", "1.0-1")])
            subprocess.run(["gpg", "--batch", "--yes", "--detach-sign",
                            "-o", str(rdir / "sample.db.sig"), str(rdir / "sample.db")],
                           env=gen_env, check=True, stderr=subprocess.DEVNULL)
        finally:
            subprocess.run(["gpgconf", "--homedir", str(gen_home), "--kill", "all"],
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

        # Seed a corrupted gpgdir that rebuild_gpgdir must atomically replace.
        gpgdir = self.base / "gnupg"
        gpgdir.mkdir(mode=0o755)
        (gpgdir / "pubring.gpg").write_bytes(b"corrupted-keyring-bytes")
        (gpgdir / "trustdb.gpg").write_bytes(b"corrupted-trustdb-bytes")

        names = stack.rebuild_gpgdir(gpgdir, kdir, refresh=False, lock_db=None)
        self.assertEqual(names, ["test"])
        self.assertFalse(list(gpgdir.glob("S.*")))
        self.assertEqual(gpgdir.stat().st_mode & 0o777, 0o755)
        self.assertEqual((gpgdir / "pubring.gpg").stat().st_mode & 0o777, 0o644)

        # Verify the rebuilt gpgdir actually validates the signed DB via pacman -Sy.
        conf = self.base / "pacman-rebuild.conf"
        conf.write_text(
            "[options]\nArchitecture = x86_64\nSigLevel = Required DatabaseRequired\n"
            f"GPGDir = {gpgdir}\n"
            f"[sample]\nServer = file://{repo_root}/$repo\n",
            encoding="utf-8",
        )
        dbpath = self.base / "rebuild-db"
        (dbpath / "sync").mkdir(parents=True)
        (dbpath / "local").mkdir(parents=True)
        p = subprocess.run(
            ["pacman", "-Sy", "--disable-sandbox-filesystem", "--dbpath", str(dbpath),
             "--logfile", "/dev/null", "--config", str(conf), "--gpgdir", str(gpgdir)],
            stdin=subprocess.DEVNULL, capture_output=True, text=True,
            env=dict(os.environ, LC_ALL="C"),
        )
        subprocess.run(["gpgconf", "--homedir", str(gpgdir), "--kill", "all"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(db_packages(dbpath / "sync/sample.db"), [("pkg", "1.0-1")])

        # Failure safety: empty keyrings dir and corrupt .gpg must leave original gpgdir untouched.
        before_pub = (gpgdir / "pubring.gpg").read_bytes()
        before_trust = (gpgdir / "trustdb.gpg").read_bytes()

        empty_kdir = self.base / "empty-keyrings"
        empty_kdir.mkdir()
        with self.assertRaises(RuntimeError):
            stack.rebuild_gpgdir(gpgdir, empty_kdir, refresh=False, lock_db=None)
        self.assertEqual((gpgdir / "pubring.gpg").read_bytes(), before_pub)
        self.assertEqual((gpgdir / "trustdb.gpg").read_bytes(), before_trust)

        corrupt_kdir = self.base / "corrupt-keyrings"
        corrupt_kdir.mkdir()
        (corrupt_kdir / "broken.gpg").write_bytes(b"not-a-valid-openpgp-keyring")
        (corrupt_kdir / "broken-trusted").write_text("0" * 40 + ":4:\n", encoding="utf-8")
        with self.assertRaises(RuntimeError):
            stack.rebuild_gpgdir(gpgdir, corrupt_kdir, refresh=False, lock_db=None)
        self.assertEqual((gpgdir / "pubring.gpg").read_bytes(), before_pub)
        self.assertEqual((gpgdir / "trustdb.gpg").read_bytes(), before_trust)
        self.assertFalse(list(self.base.glob(".gnupg.locachy-new-*")))

    def test_merge_rejects_bsdtar_directive_injection_entries(self):
        """A malicious sync DB with a top-level entry starting with '-' (e.g.
        '-C' or '-T') must be rejected before bsdtar -T - repacking."""
        bad_db = self.source / "evil.db"
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode="w:gz") as tar:
            for member_name, body in (("-C/desc", desc("-C", "1-1")),
                                      ("good-1-1/desc", desc("good", "1-1"))):
                info = tarfile.TarInfo(member_name)
                info.size = len(body)
                tar.addfile(info, io.BytesIO(body))
        bad_db.write_bytes(buf.getvalue())
        self.layers(other=[("good", "2-1")])
        with self.assertRaisesRegex(RuntimeError, "invalid repository database entry"):
            stack.merge(str(self.source), str(self.target), ["evil", "other"])

    def test_place_file_refuses_symlinks_and_preserves_mtime(self):
        src = self.base / "src.bin"
        src.write_bytes(b"payload")
        os.utime(src, (1700000123, 1700000123))
        dst = self.base / "dst.bin"
        stack.place_file(src, dst)
        self.assertEqual(dst.read_bytes(), b"payload")
        self.assertEqual(dst.stat().st_mtime, 1700000123)
        self.assertEqual(dst.stat().st_mode & 0o777, 0o644)
        link_src = self.base / "link-src"
        link_src.symlink_to(src)
        with self.assertRaises(OSError):
            stack.place_file(link_src, dst)
        link_dst = self.base / "link-dst"
        link_dst.symlink_to(self.base / "victim")
        with self.assertRaises(OSError):
            stack.place_file(src, link_dst)
        self.assertFalse((self.base / "victim").exists())

        private = self.base / "private.bin"
        stack.place_file(src, private, mode=0o600, preserve_times=False)
        self.assertEqual(private.read_bytes(), b"payload")
        self.assertEqual(private.stat().st_mode & 0o777, 0o600)
        with self.assertRaises(OSError):
            stack.place_file(src, link_dst, mode=0o600, preserve_times=False)
        self.assertFalse((self.base / "victim").exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)
