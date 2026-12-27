#!/usr/bin/env python3
"""Drive archive-worker (progs/archive-worker.c) through archive-proto.h on
real archives in a scratch directory: listing, Ark's extraction rules and
questions, what a hostile archive cannot do, passwords, writing, adding,
removing, volumes, testing and hashes; with 7-Zip when a worker built with
-DARCHIVE_7Z_TEST_PATH is given too; with --stub-7z, a worker built with
-DARCHIVE_7Z_TEST_PATH='"STUB"' and the stand-in 7-Zip the test writes at STUB
(7-Zip's warnings, status 1, on an archive whose file list is encrypted).
  python3 -I tools/test-archive-worker.py WORKER SCRATCH_PARENT [WORKER_7Z] [--stub-7z WORKER_STUB STUB]
"""
import hashlib
import io
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile
import zlib

ARGS = sys.argv[1:]
STUB_7Z = None
if "--stub-7z" in ARGS:
    i = ARGS.index("--stub-7z")
    STUB_7Z = (ARGS[i + 1], ARGS[i + 2])
    del ARGS[i:i + 3]
WORKER, SCRATCH = ARGS[0], ARGS[1]
WORKER_7Z = ARGS[2] if len(ARGS) > 2 else None
del sys.argv[1:]
WORKER_PARTIAL = 4

# 7-Zip as the worker calls it, for the --stub-7z worker: the password on its
# standard input; "l" lists one encrypted entry, "x" extracts it and ends as
# 7-Zip does when it went on past an archive warning (status 1).
STUB_7Z_SCRIPT = r"""#!/bin/sh
IFS= read -r pw || pw=
[ "$pw" = pw7 ] || { printf 'ERROR: Wrong password : docs/a.txt\n'; exit 2; }
case "$1" in
l)
    # 7-Zip can use CRLF; the final record may end at EOF instead.
    printf 'Path = docs/a.txt\r\nSize = 6\r\nModified = 2026-01-02 03:04:05\r\nAttributes = A\r\nEncrypted = +'
    if [ -e "${0}.list-warn" ]; then
        printf '\r\n\r\nWARNING: listing notes\r\n'
        exit 1
    fi
    exit 0 ;;
x)
    for a in "$@"; do case "$a" in -o*) out=${a#-o} ;; esac; done
    mkdir -p "$out/docs" && printf 'alpha\n' > "$out/docs/a.txt" || exit 2
    printf '\nWARNINGS:\nThere are data after the end of archive\n\nEverything is Ok\n\nWarnings: 1\n'
    exit 1 ;;
esac
exit 7
"""


def unescape(field):
    out, i = [], 0
    while i < len(field):
        c = field[i]
        if c == "\\" and i + 1 < len(field):
            n = field[i + 1]
            if n == "t":
                out.append("\t")
            elif n == "n":
                out.append("\n")
            elif n == "x":
                out.append(chr(int(field[i + 2:i + 4], 16)))
                i += 2
            else:
                out.append(n)
            i += 2
            continue
        out.append(c)
        i += 1
    return "".join(out)


def run(args, answers=(), worker=None, home=None, first_line=None, extra_env=None):
    """The worker's messages (type, fields), its status, and the questions;
    first_line: what it reads first without asking (create -P's password)."""
    env = {"PATH": "/usr/bin", "LANG": "C.UTF-8", "HOME": home or os.environ.get("HOME", "/")}
    env.update(extra_env or {})
    p = subprocess.Popen([worker or WORKER] + [str(a) for a in args], stdin=subprocess.PIPE,
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
    answers = list(answers)
    msgs, asked = [], []
    if first_line is not None:
        p.stdin.write(first_line + "\n")
        p.stdin.flush()
    for line in p.stdout:
        f = line.rstrip("\n").split("\t")
        msg = (f[0], [unescape(x) for x in f[1:]])
        msgs.append(msg)
        if f[0] == "Q":
            asked.append(msg[1])
            p.stdin.write((answers.pop(0) if answers else "c") + "\n")
            p.stdin.flush()
    p.stdin.close()
    p.wait(timeout=60)
    return msgs, p.returncode, asked


def entries(msgs):
    return {m[1][0]: m[1] for m in msgs if m[0] == "E"}


def first(msgs, kind):
    return next((m[1] for m in msgs if m[0] == kind), None)


class Worker(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="archive-", dir=SCRATCH))
        self.src = self.tmp / "src"
        (self.src / "docs/deep").mkdir(parents=True)
        (self.src / "docs/a.txt").write_text("alpha\n")
        (self.src / "docs/deep/b.txt").write_text("beta\n")
        (self.src / "top.txt").write_text("top\n")
        os.symlink("docs/a.txt", self.src / "link")

    def tearDown(self):
        shutil.rmtree(self.tmp)

    def tar(self, name, members, mode="w:gz"):
        path = self.tmp / name
        with tarfile.open(path, mode) as t:
            for m in members:
                t.add(self.src / m, arcname=m)
        return path

    def test_list_reports_entries_and_format(self):
        arc = self.tar("multi.tar.gz", ["docs", "top.txt", "link"])
        msgs, rc, _ = run(["list", arc])
        self.assertEqual(rc, 0, msgs)
        e = entries(msgs)
        self.assertEqual(e["docs"][1], "d")
        self.assertEqual(e["docs/deep/b.txt"][1:3], ["f", "5"])
        self.assertEqual(e["link"][1], "l")
        self.assertEqual(e["link"][7], "docs/a.txt")
        fmt = first(msgs, "F")
        self.assertIn("pax", fmt[0].lower())
        self.assertEqual(fmt[1], "gzip")
        self.assertEqual(fmt[2:6], ["libarchive", "0", "0", "1"])

    def test_extract_here_follows_arks_subfolder_rules(self):
        multi = self.tar("multi.tar.gz", ["docs", "top.txt"])
        single = self.tar("single.tar.gz", ["docs"])
        one = self.tar("one.tar.gz", ["top.txt"])
        dest = self.tmp / "out"
        for arc in (multi, single, one):
            msgs, rc, _ = run(["extract", "-p", "-s", arc, dest])
            self.assertEqual(rc, 0, msgs)
        self.assertTrue((dest / "multi/docs/deep/b.txt").is_file())
        self.assertTrue((dest / "multi/top.txt").is_file())
        self.assertTrue((dest / "docs/a.txt").is_file())
        self.assertTrue((dest / "top.txt").is_file())
        # The folder is there now: into "docs (1)", as KIO names it.
        msgs, rc, _ = run(["extract", "-p", "-s", single, dest])
        self.assertEqual(first(msgs, "D")[0], str(dest / "docs (1)"))
        self.assertTrue((dest / "docs (1)/docs/deep/b.txt").is_file())
        msgs, rc, _ = run(["extract", "-p", "-s", multi, dest])
        self.assertTrue((dest / "multi (1)/top.txt").is_file())

    def test_selected_entries_paths_and_root_node(self):
        arc = self.tar("multi.tar.gz", ["docs", "top.txt"])
        dest = self.tmp / "sel"
        msgs, rc, _ = run(["extract", "-p", "-b", "docs", arc, dest, "docs/deep"])
        self.assertEqual(rc, 0, msgs)
        self.assertEqual(sorted(str(p.relative_to(dest)) for p in dest.rglob("*")), ["deep", "deep/b.txt"])
        flat = self.tmp / "flat"
        run(["extract", arc, flat, "docs"])
        self.assertEqual(sorted(p.name for p in flat.iterdir()), ["a.txt", "b.txt"])

    def test_overwrite_question(self):
        arc = self.tar("one.tar.gz", ["top.txt"])
        dest = self.tmp / "q"
        dest.mkdir()
        (dest / "top.txt").write_text("mine\n")
        msgs, rc, asked = run(["extract", "-p", arc, dest], ["s"])
        self.assertEqual(rc, 1, msgs)  # all requested entries were skipped
        self.assertEqual(asked, [["exists", "top.txt", "0"]])
        self.assertEqual((dest / "top.txt").read_text(), "mine\n")
        run(["extract", "-p", arc, dest], ["rcopy.txt"])
        self.assertEqual((dest / "copy.txt").read_text(), "top\n")
        run(["extract", "-p", arc, dest], ["o"])
        self.assertEqual((dest / "top.txt").read_text(), "top\n")
        msgs, rc, _ = run(["extract", "-p", arc, dest], ["c"])
        self.assertEqual(rc, 2)

    def test_hostile_paths_stay_inside(self):
        path = self.tmp / "evil.tar"
        outside = self.tmp / "outside"
        outside.mkdir()
        with tarfile.open(path, "w") as t:
            for name, data in (("../escape.txt", b"x"), (str(self.tmp / "abs.txt"), b"y")):
                info = tarfile.TarInfo(name)
                info.size = len(data)
                t.addfile(info, io.BytesIO(data))
            link = tarfile.TarInfo("ln")
            link.type = tarfile.SYMTYPE
            link.linkname = str(outside)
            t.addfile(link)
            info = tarfile.TarInfo("ln/through.txt")
            info.size = 1
            t.addfile(info, io.BytesIO(b"z"))
        dest = self.tmp / "evil-out"
        msgs, rc, _ = run(["extract", "-p", path, dest])
        self.assertEqual(rc, WORKER_PARTIAL, msgs)
        self.assertFalse((self.tmp / "escape.txt").exists())
        self.assertEqual(list(outside.iterdir()), [])
        # An absolute path is taken as one inside the archive (Ark).
        self.assertTrue((dest / str(self.tmp / "abs.txt").lstrip("/")).is_file())
        self.assertTrue(any(m[0] == "W" and m[1][0] == "ln/through.txt" for m in msgs))

    def test_rewrite_refuses_an_incomplete_archive(self):
        path = self.tmp / "incomplete.tar"
        with tarfile.open(path, "w") as out:
            for name in ("kept.txt", "removed.txt", "../unlisted.txt"):
                info = tarfile.TarInfo(name)
                info.size = 1
                out.addfile(info, io.BytesIO(b"x"))
        original = path.read_bytes()
        for request in (["delete", path, "removed.txt"], ["add", path, self.src, "top.txt"]):
            msgs, rc, _ = run(request)
            self.assertEqual(rc, 1, msgs)
            self.assertIn("original archive is unchanged", first(msgs, "X")[0])
            self.assertEqual(path.read_bytes(), original)
        self.assertEqual(run(["test", path])[1], 1)
        self.assertFalse(list(self.tmp.glob(".*")))
        print("PASS refused archive paths prevent rewrites and a successful integrity result")

    def test_extract_metadata_warning_and_data_failure_preserve_contents(self):
        # Drive actual libarchive calls, injecting a warning after the data is closed.
        code = self.tmp / "warn.c"
        library = self.tmp / "warn.so"
        code.write_text(r'''#define _GNU_SOURCE
#include <archive.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdlib.h>
int archive_write_finish_entry(struct archive *a) {
    int (*finish)(struct archive *) = dlsym(RTLD_NEXT, "archive_write_finish_entry");
    int rc = finish(a);
    if (rc != ARCHIVE_OK || !getenv("FINISH_WARNING")) return rc;
    archive_set_error(a, ENOTSUP, "cannot restore attributes");
    return ARCHIVE_WARN;
}
int archive_read_next_header(struct archive *a, struct archive_entry **e) {
    int (*next)(struct archive *, struct archive_entry **) = dlsym(RTLD_NEXT, "archive_read_next_header");
    int rc = next(a, e);
    if (rc != ARCHIVE_OK || !getenv("HEADER_WARNING")) return rc;
    archive_set_error(a, ENOTSUP, "entry attributes were incomplete");
    return ARCHIVE_WARN;
}
''')
        subprocess.run(["cc", "-shared", "-fPIC", code, "-ldl", "-o", library], check=True)
        archive = self.tar("overwrite.tar", ["top.txt"], mode="w")
        dest = self.tmp / "overwrites"
        dest.mkdir()
        target = dest / "top.txt"
        target.write_text("original\n")
        env = {"LD_PRELOAD": str(library), "FINISH_WARNING": "1"}
        msgs, rc, _ = run(["extract", "-p", archive, dest], ["o"], extra_env=env)
        self.assertEqual(rc, WORKER_PARTIAL, msgs)
        self.assertEqual(target.read_text(), "top\n")
        self.assertIn(("W", ["top.txt", "cannot restore attributes"]), msgs)
        env = {"LD_PRELOAD": str(library), "HEADER_WARNING": "1"}
        msgs, rc, _ = run(["list", archive], extra_env=env)
        self.assertEqual(rc, 0, msgs)
        self.assertIn("top.txt", entries(msgs))
        self.assertEqual([m for m in msgs if m[0] == "W"], [("W", ["top.txt", "entry attributes were incomplete"])])
        original = archive.read_bytes()
        self.assertEqual(run(["add", archive, self.src, "docs"], extra_env=env)[1], 1)
        self.assertEqual(archive.read_bytes(), original)
        encrypted = self.tmp / "overwrite.zip"
        self.assertEqual(run(["create", "-P", encrypted, self.src, "top.txt"], first_line="pw")[1], 0)
        target.write_text("original\n")
        self.assertEqual(run(["extract", "-p", encrypted, dest], ["o", "c"])[1], 3)
        self.assertEqual(target.read_text(), "original\n")
        self.assertEqual(list(dest.iterdir()), [target])

    def test_rewrite_preserves_sparse_offsets_and_refuses_dangling_links(self):
        data = self.src / "sparse"
        with data.open("wb") as out:
            out.write(b"first")
            out.seek(1024 * 1024)
            out.write(b"last")
        arc = self.tmp / "sparse.tar"
        subprocess.run(["tar", "--format=pax", "--sparse", "-cf", arc, "-C", self.src, "sparse", "top.txt"], check=True)
        self.assertEqual(run(["delete", arc, "top.txt"])[1], 0)
        with tarfile.open(arc) as t:
            self.assertEqual(t.extractfile("sparse").read(), data.read_bytes())
        os.link(self.src / "top.txt", self.src / "linked")
        arc = self.tar("links.tar", ["top.txt", "linked"], mode="w")
        original = arc.read_bytes()
        msgs, rc, _ = run(["delete", arc, "top.txt"])
        self.assertEqual(rc, 1, msgs)
        self.assertIn("linked still links to top.txt", first(msgs, "X")[0])
        self.assertEqual(arc.read_bytes(), original)
        self.assertEqual(run(["delete", arc, "linked"])[1], 0)

    def test_compressed_file_is_one_entry(self):
        path = self.tmp / "notes.txt.gz"
        subprocess.run(["sh", "-c", 'printf "hello\\n" | gzip > "$1"', "sh", str(path)], check=True)
        msgs, rc, _ = run(["list", path])
        self.assertIn("notes.txt", entries(msgs))
        dest = self.tmp / "raw"
        run(["extract", "-p", path, dest])
        self.assertEqual((dest / "notes.txt").read_text(), "hello\n")

    def test_create_add_delete_and_levels(self):
        for name, level in (("n.tar.zst", 19), ("n.zip", 0), ("n.7z", 9), ("n.tar", -1)):
            out = self.tmp / name
            args = ["create"] + (["-l", level] if level >= 0 else []) + [out, self.src, "docs", "top.txt", "link"]
            msgs, rc, _ = run(args)
            self.assertEqual(rc, 0, (name, msgs))
            got = entries(run(["list", out])[0])
            self.assertIn("docs/deep/b.txt", got, name)
            self.assertEqual(got["link"][1], "l", name)
        self.assertEqual(run(["create", self.tmp / "n.zip", self.src, "top.txt"])[1], 1)
        self.assertEqual(oct((self.tmp / "n.zip").stat().st_mode & 0o777), "0o644")
        self.assertEqual(run(["create", "-l", "30", self.tmp / "x.tar.gz", self.src, "top.txt"])[1], 1)
        arc = self.tmp / "n.tar.zst"
        (self.tmp / "new.txt").write_text("new\n")
        msgs, rc, _ = run(["add", "-i", "docs/deep", arc, self.tmp, "new.txt"])
        self.assertEqual(rc, 0, msgs)
        got = entries(run(["list", arc])[0])
        self.assertIn("docs/deep/new.txt", got)
        self.assertEqual(first(run(["list", arc])[0], "F")[1], "zstd")
        msgs, rc, _ = run(["delete", arc, "docs/deep"])
        self.assertEqual(rc, 0, msgs)
        got = entries(run(["list", arc])[0])
        self.assertNotIn("docs/deep/b.txt", got)
        self.assertIn("docs/a.txt", got)
        self.assertEqual(run(["delete", arc, "nothing"])[1], 1)
        self.assertEqual([p.name for p in self.tmp.iterdir() if p.name.startswith(".")], [])

    def test_encrypted_zip_asks_for_the_password(self):
        arc = self.tmp / "secret.zip"
        msgs, rc, _ = run(["create", "-P", arc, self.src, "top.txt"], first_line="pw-123")
        self.assertEqual(rc, 0, msgs)
        self.assertEqual(entries(run(["list", arc])[0])["top.txt"][8], "1")
        with zipfile.ZipFile(arc) as z:
            self.assertTrue(z.infolist()[0].flag_bits & 1)
        dest = self.tmp / "dec"
        msgs, rc, asked = run(["extract", "-p", arc, dest], ["pwrong", "ppw-123"])
        self.assertEqual(rc, 0, msgs)
        self.assertEqual(asked, [["password"], ["password", "again"]])
        self.assertEqual((dest / "top.txt").read_text(), "top\n")
        msgs, rc, _ = run(["extract", "-p", arc, self.tmp / "dec2"], ["c"])
        self.assertEqual(rc, 3)
        self.assertFalse((self.tmp / "dec2/top.txt").exists())
        self.assertEqual(run(["test", arc], ["ppw-123"])[1], 0)
        # Added files are encrypted with it too.
        (self.tmp / "more.txt").write_text("more\n")
        self.assertEqual(run(["add", arc, self.tmp, "more.txt"], ["ppw-123"])[1], 0)
        self.assertEqual(entries(run(["list", arc])[0])["more.txt"][8], "1")

    def test_target_replaced_between_lock_and_publish_is_refused_and_kept(self):
        # add asks for the password of this encrypted zip after it has taken
        # the folder's lock and read the archive: that question is the barrier.
        # Another writer then replaces the archive (a new file, the same bytes),
        # and the publish must refuse rather than write over it.
        arc = self.tmp / "race.zip"
        msgs, rc, _ = run(["create", "-P", arc, self.src, "top.txt"], first_line="pw-123")
        self.assertEqual(rc, 0, msgs)
        other = self.tmp / "other.zip"
        shutil.copyfile(arc, other)
        kept = other.read_bytes()
        (self.tmp / "more.txt").write_text("more\n")  # a file that is there: only the race refuses
        env = {"PATH": "/usr/bin", "LANG": "C.UTF-8", "HOME": os.environ.get("HOME", "/")}
        p = subprocess.Popen([WORKER, "add", str(arc), str(self.tmp), "more.txt"], stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
        msgs = []
        for line in p.stdout:
            f = line.rstrip("\n").split("\t")
            msgs.append(f)
            if f[0] == "Q":
                os.replace(other, arc)
                p.stdin.write("ppw-123\n")
                p.stdin.flush()
        p.stdin.close()
        p.wait(timeout=60)
        self.assertNotEqual(p.returncode, 0, msgs)
        self.assertTrue(any(m[0] == "X" and "changed while the operation was in progress" in m[1] for m in msgs), msgs)
        self.assertEqual(arc.read_bytes(), kept)
        self.assertEqual([x.name for x in self.tmp.iterdir() if x.name.startswith(".")], [])
        print("PASS target replaced between lock and publish: refused, the replacement kept")

    def test_volumes_written_and_read(self):
        big = self.src / "big.bin"
        big.write_bytes(os.urandom(300000))
        arc = self.tmp / "vol.zip"
        msgs, rc, _ = run(["create", "-l", "0", "-v", "100000", arc, self.src, "big.bin"])
        self.assertEqual(rc, 0, msgs)
        self.assertEqual(first(msgs, "D")[0], str(arc) + ".001")
        parts = sorted(p.name for p in self.tmp.glob("vol.zip.*"))
        self.assertEqual(parts, ["vol.zip.001", "vol.zip.002", "vol.zip.003", "vol.zip.004"])
        msgs, rc, _ = run(["list", self.tmp / "vol.zip.001"])
        self.assertEqual(first(msgs, "F")[5], "4")
        self.assertEqual(first(msgs, "F")[4], "1")
        dest = self.tmp / "vol-out"
        self.assertEqual(run(["extract", "-p", self.tmp / "vol.zip.001", dest])[1], 0)
        self.assertEqual((dest / "big.bin").read_bytes(), big.read_bytes())

    def test_damage_found_by_test(self):
        arc = self.tmp / "d.zip"
        with zipfile.ZipFile(arc, "w", zipfile.ZIP_DEFLATED) as z:
            z.writestr("data.txt", "0123456789" * 2000)
        self.assertEqual(run(["test", arc])[1], 0)
        raw = bytearray(arc.read_bytes())
        raw[60] ^= 0xFF
        arc.write_bytes(raw)
        msgs, rc, _ = run(["test", arc])
        self.assertEqual(rc, 1, msgs)
        self.assertTrue(any(m[0] == "W" for m in msgs))

    def test_unreadable_entry_fails_the_add_and_keeps_the_archive(self):
        # A folder whose contents cannot be read: what is left out is named
        # (W), the add and the create fail (X), and the archive is unchanged.
        if os.geteuid() == 0:
            self.skipTest("root reads what the mode forbids")
        locked = self.src / "locked"
        locked.mkdir()
        (locked / "secret.txt").write_text("s\n")
        arc = self.tar("base.tar", ["top.txt"], mode="w")
        kept = arc.read_bytes()
        try:
            locked.chmod(0)
            msgs, rc, _ = run(["add", arc, self.src, "docs", "locked"])
            self.assertEqual(rc, 1, msgs)
            self.assertTrue(any(m[0] == "W" for m in msgs), msgs)
            self.assertTrue(any(m[0] == "X" and "could not be added" in m[1][0] for m in msgs), msgs)
            self.assertEqual(arc.read_bytes(), kept)
            made = self.tmp / "new.tar"
            msgs, rc, _ = run(["create", made, self.src, "top.txt", "locked"])
            self.assertEqual(rc, 1, msgs)
            self.assertTrue(any(m[0] == "X" and "could not be added" in m[1][0] for m in msgs), msgs)
            self.assertFalse(made.exists())
            self.assertEqual([p.name for p in self.tmp.iterdir() if p.name.startswith(".")], [])
        finally:
            locked.chmod(0o755)
        print("PASS unreadable folder: add and create fail naming what was left out; the archive is unchanged")

    def test_hash_and_remove(self):
        arc = self.tar("h.tar.gz", ["top.txt"])
        data = arc.read_bytes()
        h = first(run(["hash", arc])[0], "H")
        self.assertEqual(h, [hashlib.md5(data).hexdigest(), hashlib.sha1(data).hexdigest(),
                             hashlib.sha256(data).hexdigest()])
        home = self.tmp / "home"
        preview = home / ".cache/locachy/archive/p1"
        preview.mkdir(parents=True)
        (preview / "f").write_text("x")
        self.assertEqual(run(["remove", self.src], home=str(home))[1], 1)
        self.assertTrue(self.src.exists())
        self.assertEqual(run(["remove", preview], home=str(home))[1], 0)
        self.assertFalse(preview.exists())

    @unittest.skipUnless(WORKER_7Z, "no worker built with a 7-Zip")
    def test_7zip_for_encrypted_7z(self):
        arc = self.tmp / "s.7z"
        msgs, rc, _ = run(["create", "-P", "-H", arc, self.src, "docs", "top.txt"], first_line="pw7",
                           worker=WORKER_7Z)
        self.assertEqual(rc, 0, msgs)
        # Without 7-Zip the encrypted file list cannot be read.
        msgs, rc, _ = run(["list", arc])
        self.assertEqual(rc, 1)
        msgs, rc, asked = run(["list", arc], ["pbad", "ppw7"], worker=WORKER_7Z)
        self.assertEqual(rc, 0, msgs)
        self.assertEqual(asked, [["password"], ["password", "again"]])
        self.assertIn("docs/deep/b.txt", entries(msgs))
        self.assertEqual(first(msgs, "F")[2:5], ["7-Zip", "1", "0"])
        dest = self.tmp / "s-out"
        (dest / "s").mkdir(parents=True)
        msgs, rc, _ = run(["extract", "-p", "-s", arc, dest], ["ppw7"], worker=WORKER_7Z)
        self.assertEqual(rc, 0, msgs)
        self.assertEqual((dest / "s (1)/docs/deep/b.txt").read_text(), "beta\n")
        self.assertEqual([p.name for p in (dest / "s (1)").iterdir() if p.name.startswith(".")], [])
        self.assertEqual(run(["test", arc], ["ppw7"], worker=WORKER_7Z)[1], 0)
        (self.tmp / "add.txt").write_text("added\n")
        msgs, rc, _ = run(["add", "-i", "docs", arc, self.tmp, "add.txt"], ["ppw7"], worker=WORKER_7Z)
        self.assertEqual(rc, 0, msgs)
        (self.tmp / "@notes.txt").write_text("ordinary file name\n")
        msgs, rc, _ = run(["add", arc, self.tmp, "@notes.txt"], ["ppw7"], worker=WORKER_7Z)
        self.assertEqual(rc, 0, msgs)
        msgs, rc, _ = run(["delete", arc, "@notes.txt"], ["ppw7"], worker=WORKER_7Z)
        self.assertEqual(rc, 1, msgs)
        self.assertIn("entry names starting with '@'", first(msgs, "X")[0])
        msgs, rc, _ = run(["delete", arc, "top.txt"], ["ppw7"], worker=WORKER_7Z)
        self.assertEqual(rc, 0, msgs)
        got = entries(run(["list", arc], ["ppw7"], worker=WORKER_7Z)[0])
        self.assertIn("docs/add.txt", got)
        self.assertIn("@notes.txt", got)
        self.assertNotIn("top.txt", got)
        # Still encrypted: libarchive still cannot read its list.
        self.assertEqual(run(["list", arc])[1], 1)

    @unittest.skipUnless(STUB_7Z, "no worker built with the stand-in 7-Zip")
    def test_7zip_warnings_reported_with_the_partial_result(self):
        # RAR's main header with its password flag: libarchive cannot read the
        # file list, so 7-Zip lists and extracts it; it warns and ends with 1.
        worker, stub = STUB_7Z
        Path(stub).write_text(STUB_7Z_SCRIPT)
        os.chmod(stub, 0o755)
        head = bytes([0x73]) + (0x0080).to_bytes(2, "little") + (13).to_bytes(2, "little") + bytes(6)
        arc = self.tmp / "s.rar"
        arc.write_bytes(b"Rar!\x1a\x07\x00" + (zlib.crc32(head) & 0xFFFF).to_bytes(2, "little") + head)
        dest = self.tmp / "w-out"
        msgs, rc, _ = run(["extract", "-p", arc, dest, "@notes.txt"], ["ppw7"], worker=worker)
        self.assertEqual(rc, 1, msgs)
        self.assertIn("entry names starting with '@'", first(msgs, "X")[0])
        self.assertEqual(list(dest.iterdir()) if dest.exists() else [], [])
        msgs, rc, asked = run(["extract", "-p", arc, dest], ["ppw7"], worker=worker)
        self.assertEqual(rc, WORKER_PARTIAL, msgs)
        self.assertEqual(asked, [["password"]])
        self.assertEqual((dest / "docs/a.txt").read_text(), "alpha\n")
        self.assertIn(("W", ["", "There are data after the end of archive"]), msgs)
        self.assertEqual(first(msgs, "D"), [str(dest)])
        self.assertEqual([p.name for p in dest.iterdir() if p.name.startswith(".")], [])
        marker = Path(f"{stub}.list-warn")
        marker.touch()
        try:
            msgs, rc, _ = run(["list", arc], ["ppw7"], worker=worker)
            self.assertEqual(rc, 0, msgs)
            self.assertIn("docs/a.txt", entries(msgs))
            self.assertEqual(first(msgs, "W"), ["", "listing notes"])
        finally:
            marker.unlink()
        print("PASS 7-Zip status 1: the extracted files kept, its warnings reported (W), not a plain done")


if __name__ == "__main__":
    unittest.main()
