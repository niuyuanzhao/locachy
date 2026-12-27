#!/usr/bin/env python3
"""locachy_board with the real tools: apk, openssl, repo-add and pacman on a small repository in Alpine's
format, served over https and signed with keys made here. The board is found, the kernel checked, made a
package and installed; whatever is not as signed is refused and leaves the layer as it was.
  python3 -B tools/test-board-kernel.py [SCRATCH_PARENT]
Run it as root too: root's downloads and conversion run as nobody. SCRATCH_PARENT must let nobody through.
"""
import functools
import gzip
import hashlib
import http.server
import io
import os
from pathlib import Path
import shutil
import ssl
import subprocess
import sys
import tarfile
import tempfile
import threading
import unittest
from unittest import mock
import zlib

sys.dont_write_bytecode = True
SOURCE = Path(__file__).resolve().parents[1]
SCRATCH = sys.argv.pop(1) if len(sys.argv) > 1 else None
sys.path.insert(0, str(SOURCE / "link"))
import locachy_board as board  # noqa: E402
import locachy_config  # noqa: E402
import locachy_stack as stack  # noqa: E402
import locachy_sys as lsys  # noqa: E402

boot = lsys.load_helper("test-boot-kernel.py", __file__)
repos = lsys.load_helper("locachy-repos", board.__file__)
ARCH = lsys.arch_info()["arch"]
TABLET = ["acme,slate-rev2", "acme,slate", "chips,c100"]
MISSING = [tool for tool in ("apk", "openssl", "repo-add", "pacman", "bsdtar", "setpriv", "prlimit") if not shutil.which(tool)]
AS_ROOT = [] if os.geteuid() == 0 else ["unshare", "--user", "--map-root-user"]


def run(*argv, **kwargs):
    done = subprocess.run([str(arg) for arg in argv], capture_output=True, **kwargs)
    if done.returncode:
        raise AssertionError(f"{argv}: {done.stdout.decode()}{done.stderr.decode()}")
    return done.stdout


def segment(entries, last=False):
    """A gzip member with a tar of entries {name: bytes, or a link's target}. The last one, the data, ends the
    archive and has the directories and each file's checksum, as abuild-tar writes them."""
    raw, made = io.BytesIO(), set(entries)
    with tarfile.open(fileobj=raw, mode="w", format=tarfile.PAX_FORMAT) as tar:
        for name, data in entries.items():
            for parent in [str(path) for path in Path(name).parents][-2::-1] if last and name[:1] not in "./" else ():
                if parent not in made:
                    made.add(parent)
                    info = tarfile.TarInfo(parent)
                    info.type, info.mode = tarfile.DIRTYPE, 0o755
                    tar.addfile(info)
            info = tarfile.TarInfo(name)
            if last:
                info.pax_headers = {"APK-TOOLS.checksum.SHA1": hashlib.sha1(data.encode() if isinstance(data, str) else data).hexdigest()}
            if isinstance(data, str):
                info.type, info.linkname = tarfile.SYMTYPE, data
                tar.addfile(info)
            else:
                info.size, info.mode = len(data), 0o644
                tar.addfile(info, io.BytesIO(data))
        end = tar.offset
    return gzip.compress(raw.getvalue() if last else raw.getvalue()[:end])


def signature(key, data):
    return segment({f".SIGN.RSA.{key.name}.rsa.pub": run("openssl", "dgst", "-sha1", "-sign", key, input=data)})


def kernel_files(release="7.3.7-acme", names=("acme,slate-rev2\0acme,slate\0chips,c100",), image=None, **more):
    """A kernel package's files: a gzip image, a DeviceTree per compatible list, a module and depmod's empty files."""
    modules = f"usr/lib/modules/{release}/"
    return {"boot/vmlinuz": gzip.compress(boot.efi_program()) if image is None else image,
            **{f"boot/dtbs/chips/c100-{index}.dtb": boot.device_tree(name) for index, name in enumerate(names)},
            modules + "kernel/drivers/a.ko.zst": b"module", modules + "modules.order": b"kernel/drivers/a.ko\n",
            modules + "modules.builtin": b"", modules + "modules.dep": b"", modules + "modules.alias": b"", **more}


class Machine(unittest.TestCase):
    """What the other tools ask locachy_sys.py about the board and its kernel."""

    def test_what_the_firmware_calls_the_machine(self):
        with tempfile.TemporaryDirectory(dir=SCRATCH) as root:
            self.assertEqual(lsys.board_aliases(root), [])
            for path, text in (("sys/firmware/devicetree/base/compatible", "acme,slate-rev2\0acme,slate\0"),
                               ("sys/class/dmi/id/modalias", "dmi:bvnAcme:pnSlate:\n")):
                (Path(root) / path).parent.mkdir(parents=True)
                (Path(root) / path).write_text(text)
            self.assertEqual(lsys.board_aliases(root), ["of:acme,slate-rev2", "of:acme,slate", "dmi:bvnAcme:pnSlate:"])
        self.assertEqual(run(sys.executable, "-I", SOURCE / "link/locachy_sys.py", "board-aliases").decode().splitlines(), lsys.board_aliases())

    def test_the_kernel_that_runs(self):
        for owners, kept, there, want in (("linux-lts\nlinux-lts\n", "", True, "linux-lts"), ("extra-modules\n", "", True, "linux-board"),
                                          ("", "linux-lts", True, "linux-lts"), ("", "", True, "linux-board"), ("", "", False, "")):
            with mock.patch.object(lsys, "capture_command", return_value=mock.Mock(stdout=owners)), \
                    mock.patch.object(lsys, "read_text_or", return_value=kept), mock.patch.object(Path, "is_dir", return_value=there):
                self.assertEqual(lsys.running_kernel(), want)

    def test_the_chosen_kernel_replaces_the_default_one(self):
        for arch, default in (("x86_64", "linux-cachyos-bore"), ("aarch64", "linux-aarch64")):
            names = ["base", "linux-cachyos-bore", "kmod"]
            self.assertEqual(lsys.filter_base_packages(names, arch), ["base", default, "kmod"])
            self.assertEqual(lsys.filter_base_packages(names, arch, "linux-board"), ["base", "linux-board", "kmod"])


@unittest.skipIf(MISSING, f"needs {', '.join(MISSING)}")
class Board(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory(prefix="board-kernel-", dir=SCRATCH)
        cls.addClassCleanup(tmp.cleanup)
        cls.shared = Path(tmp.name)
        cls.shared.chmod(0o755)
        for name in ("board.example", "other", "builder"):
            run("openssl", "genrsa", "-out", cls.shared / name, "2048")
            run("openssl", "rsa", "-in", cls.shared / name, "-pubout", "-out", cls.shared / f"{name}.rsa.pub")
        run("openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-subj", "/CN=localhost", "-days", "2", "-addext",
            "subjectAltName=DNS:localhost", "-keyout", cls.shared / "tls.key", "-out", cls.shared / "tls.crt")

    def setUp(self):
        self.d = Path(tempfile.mkdtemp(prefix="case-", dir=self.shared))
        self.d.chmod(0o755)
        self.files, self.requests = self.d / "srv/main" / ARCH, []
        self.files.mkdir(parents=True)
        self.url = f"https://localhost:{self.serve()}/main"
        self.offered, self.keys, self.layer = self.d / "offered", self.d / "etc/board-keys", self.d / "cache/board"
        for path in (self.offered, self.keys.parent, self.layer.parent):
            path.mkdir()
        self.key = self.shared / "board.example"
        shutil.copy(self.shared / "board.example.rsa.pub", self.offered)
        self.rc, self.conf = self.d / "rc.conf", self.d / "pacman.conf"
        self.rc.write_text(f'board_kernel_repo="{self.url}"\n')
        self.conf.write_text(f"[options]\nArchitecture = {ARCH}\nDisableSandbox\nSigLevel = Never\n\n[base]\nServer = file://{self.d}/base\n")
        self.networked, network = [], lambda argv, **_: self.networked.append([str(a) for a in argv]) or [str(a) for a in argv]
        for target, name, value in (
                (board, "LAYER_DIR", self.layer), (board, "KEYS_DIR", self.keys), (board, "OFFERED_KEYS", self.offered),
                (board, "DEVICE_TREES", (str(self.d / "installed/dtbs").lstrip("/"),)), (repos, "PACMAN_CONF", str(self.conf)),
                (lsys, "BOARD_LAYER", str(self.layer)), (lsys, "in_net", network),
                (lsys, "board_aliases", lambda: [*("of:" + name for name in TABLET), "dmi:bvnAcme"]),
                (lsys, "read_rc_layered", functools.partial(lsys.read_rc_layered, rc=self.rc, mdir=self.d))):
            patch = mock.patch.object(target, name, value)
            patch.start()
            self.addCleanup(patch.stop)
        environment = mock.patch.dict(os.environ, SSL_CERT_FILE=str(self.shared / "tls.crt"))
        environment.start()
        self.addCleanup(environment.stop)

    def serve(self):
        case = self

        class Handler(http.server.SimpleHTTPRequestHandler):
            def __init__(self, *args):
                super().__init__(*args, directory=str(case.d / "srv"))

            def log_request(self, code="-", size="-"):
                case.requests.append(self.path.rpartition("/")[2])

            def log_message(self, *_args):
                pass
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(self.shared / "tls.crt", self.shared / "tls.key")
        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.socket = context.wrap_socket(self.server.socket, server_side=True)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(self.server.shutdown)
        return self.server.server_port

    def apk(self, name, version, files, *, scripts=(), **fields):
        """A package as the project's builders make it: signed with a builder's key, which nobody knows."""
        content = segment(files, last=True)
        info = {"pkgname": name, "pkgver": version, "pkgdesc": f"{name}'s description", "url": "https://example.org",
                "builddate": "1700000000", "size": "4096", "arch": ARCH, "license": "GPL-2.0-only", **fields,
                "datahash": run("sha256sum", input=content).split()[0].decode()}
        lines = [f"{key} = {value}\n" for key, values in info.items() for value in ([values] if isinstance(values, str) else values)]
        control = segment({".PKGINFO": "".join(lines).encode(), **dict(scripts)})
        path = self.files / f"{name}-{version}.apk"
        path.write_bytes(signature(self.shared / "builder", control) + control + content)
        return path

    def publish(self, date="2026-12-01 10:00:00.5+00:00", key=None):
        """The index of the packages there now, signed."""
        index = self.files / "APKINDEX.tar.gz"
        index.unlink(missing_ok=True)
        run("apk", "--allow-untrusted", "index", "--description", date, "--output", index, *sorted(self.files.glob("*.apk")))
        body = index.read_bytes()
        index.write_bytes(signature(key or self.key, body) + body)

    def tablet(self, version="7.3.7-r0", kernel="linux-acme", **more):
        """The usual repository: the tablet's device package, which provides its name, and its kernel."""
        for path in self.files.glob("*.apk"):
            path.unlink()
        self.apk("device-acme-family", f"{version[0]}-r0", {"usr/share/deviceinfo/device-acme-family": b'deviceinfo_dtb="chips/c100-*"\n'},
                 depend=["linux-firmware-acme", kernel], provides=["device-acme-slate=1"])
        self.apk("linux-firmware-acme", "1-r0", {"usr/lib/firmware/a": b"firmware"})
        return self.apk(kernel, version, kernel_files(**more))

    def accept(self):
        board.accept_key(board.offered_key().fingerprint.upper())

    def ready(self, **more):
        """The usual repository, its key accepted and its kernel in the layer; the package's path."""
        self.tablet(**more)
        self.publish()
        self.accept()
        self.assertEqual(board.refresh(), "")
        return self.package()

    def package(self):
        with tarfile.open(self.layer / "board.db") as db:
            desc, = (db.extractfile(member).read().decode() for member in db.getmembers() if member.name.endswith("/desc"))
        return self.layer / desc.split("%FILENAME%\n", 1)[1].split("\n", 1)[0]

    def state(self):
        return {path.name: path.read_bytes() for path in self.layer.iterdir() if path.name != ".state.json"}

    def refused(self, why):
        """refresh() keeps the layer byte for byte and says why; without a layer it is an error."""
        before = self.state()
        self.assertRegex(board.refresh(), why)
        self.assertEqual(self.state(), before)
        shutil.rmtree(self.layer)
        with self.assertRaisesRegex(board.BoardError, why):
            board.refresh()
        self.assertEqual([path.name for path in self.layer.iterdir()], [".lock"])

    def test_the_kernel_becomes_a_package_that_pacman_installs_beside_the_generic_one(self):
        made = self.ready(**{"usr/lib/modules/7.3.7-acme/modules.builtin.modinfo": b"x"})
        self.assertEqual(made.name, f"linux-board-7.3.7-0-{ARCH}.pkg.tar.zst")
        self.assertEqual({path.name for path in self.layer.iterdir()}, {made.name, "board.db", "board.files", ".state.json", ".lock"})
        self.assertTrue(all(path.stat().st_uid == os.geteuid() for path in self.layer.iterdir()))
        modules = "usr/lib/modules/7.3.7-acme/"
        self.assertEqual({name for name in run("bsdtar", "-tf", made).decode().splitlines() if not name.endswith("/")}, {
            ".PKGINFO", ".MTREE", modules + "vmlinuz", modules + "modules.order", modules + "modules.builtin",
            modules + "modules.builtin.modinfo", modules + "kernel/drivers/a.ko.zst", modules + "dtbs/chips/c100-0.dtb"})
        self.assertEqual(run("bsdtar", "-xOf", made, modules + "vmlinuz"), boot.efi_program())
        info = run("bsdtar", "-xOf", made, ".PKGINFO").decode()
        self.assertIn("pkgdesc = linux-acme's description (linux-acme 7.3.7-r0)\n", info)
        self.assertIn("provides = linux-acme=7.3.7-0\n", info)
        # Beside a kernel package that has the same DeviceTree in /boot, as the generic ARM64 one does.
        (self.d / "base").mkdir()
        generic = self.d / "generic"
        (generic / "boot/dtbs/chips").mkdir(parents=True)
        (generic / "boot/dtbs/chips/c100-0.dtb").write_bytes(b"its own")
        for name, version in (("generic", "1-1"), ("kmod", "34-1"), ("linux-board", "99-1")):  # the last must not win
            (generic / ".PKGINFO").write_text(f"pkgname = {name}\npkgbase = {name}\npkgver = {version}\npkgdesc = x\nbuilddate = 1\n"
                                              f"packager = x\nsize = 1\narch = any\n")
            path = self.d / "base" / f"{name}-{version}-any.pkg.tar.gz"
            run("bsdtar", "-czf", path, "-C", generic, ".PKGINFO", *(["boot"] if name == "generic" else []))
            run("repo-add", "--quiet", self.d / "base/base.db.tar.gz", path)
        view, root = self.d / "view", self.d / "root"
        stack.fetch_merged(self.conf, view, net=lambda cmd: [*AS_ROOT, *cmd])
        self.assertEqual(stack.sync_versions(self.conf, view)["linux-board"], "7.3.7-0")
        (root / "var/lib/pacman").mkdir(parents=True)
        shutil.copytree(view / "sync", root / "var/lib/pacman/sync")
        pacman = [*AS_ROOT, "pacman", "--config", self.conf, "--root", root, "--cachedir", self.d / "pkg", "--noconfirm"]
        (self.d / "pkg").mkdir()
        run(*pacman, "-S", "generic", "linux-board")
        self.assertIn(b"0 altered files", run(*pacman, "-Qkk", "linux-board"))
        self.assertEqual((root / modules / "dtbs/chips/c100-0.dtb").read_bytes(), boot.device_tree("acme,slate-rev2\0acme,slate\0chips,c100"))
        self.assertEqual((root / "boot/dtbs/chips/c100-0.dtb").read_bytes(), b"its own")

    def test_pacman_conf_has_the_layer_only_while_its_database_is_there(self):
        before = self.conf.read_text()
        self.ready()
        self.assertEqual(self.conf.read_text(), before + f"\n[board]\nSigLevel = Never\nServer = file://{self.layer}\n")
        board.refresh()
        self.assertEqual(self.conf.read_text().count("[board]"), 1)
        (self.layer / "board.db").unlink()
        repos.update_board_section()
        self.assertEqual(self.conf.read_text(), before)

    def test_an_unchanged_kernel_is_not_downloaded_again(self):
        self.ready()
        before, self.requests[:] = self.state(), []
        self.assertEqual(board.refresh(), "")
        self.assertEqual((self.state(), self.requests), (before, ["APKINDEX.tar.gz"]))

    def test_only_a_key_that_a_person_accepted_counts(self):
        self.tablet()
        self.publish()
        with self.assertRaises(board.KeyNeeded) as needed:
            board.refresh()
        self.assertEqual(self.requests, [])
        der = run("openssl", "pkey", "-pubin", "-in", self.offered / "board.example.rsa.pub", "-outform", "DER")
        self.assertEqual(needed.exception.fingerprint, run("sha256sum", input=der).split()[0].decode())
        with self.assertRaisesRegex(board.BoardError, "no key with the fingerprint"):
            board.accept_key("0" * 64)
        self.assertFalse(self.keys.exists())
        old = os.umask(0o077)
        self.addCleanup(os.umask, old)
        self.accept()
        self.assertEqual(board.refresh(), "")
        self.assertEqual({path.stat().st_mode & 0o777 for path in (self.keys, self.layer)}, {0o755})
        self.assertEqual({path.stat().st_mode & 0o777 for path in self.layer.iterdir() if path.name != ".lock"}, {0o644})
        # The project signs with a new key, which a later source offers: that one is asked for.
        self.publish("2026-12-02 10:00:00+00:00", key=self.shared / "other")
        (self.offered / "board.example.rsa.pub").unlink()
        shutil.copy(self.shared / "other.rsa.pub", self.offered)
        with self.assertRaises(board.KeyNeeded):
            board.refresh()
        self.accept()
        self.assertEqual(board.refresh(), "")

    def test_a_damaged_installation_says_so(self):
        (self.offered / "board.example.rsa.pub").unlink()
        with self.assertRaisesRegex(board.BoardError, "installation is damaged") as damaged:
            board.refresh()
        self.assertNotIsInstance(damaged.exception, board.KeyNeeded)

    def test_the_exit_status_and_the_report_of_a_key_that_is_needed(self):
        with mock.patch("sys.stderr", io.StringIO()) as err, mock.patch("sys.stdout", io.StringIO()) as out:
            self.assertEqual(board.main(["refresh"]), 3)
        self.assertEqual(out.getvalue(), "")
        self.assertIn(f"Source key to trust: linux-board {board.offered_key().fingerprint.upper()}\n", err.getvalue())
        self.assertRegex(err.getvalue(), r"/locachy-build --trust-key ")

    def test_an_index_that_is_not_as_signed_is_refused(self):
        self.ready()
        index = self.files / "APKINDEX.tar.gz"
        good = index.read_bytes()
        for what, change in {
                "a changed byte": lambda: index.write_bytes(good[:-60] + bytes([good[-60] ^ 1]) + good[-59:]),
                "no signature": lambda: run("apk", "--allow-untrusted", "index", "--output", index, *self.files.glob("*.apk")),
                "another key under the accepted name": lambda: self.publish(key=Path(shutil.copy(self.shared / "other", self.d / "board.example")))}.items():
            with self.subTest(what):
                before = self.state()
                change()
                self.assertRegex(board.refresh(), "APKINDEX.*(UNTRUSTED signature|BAD signature|format is invalid)")
                self.assertEqual(self.state(), before)
        self.refused("APKINDEX")

    def test_an_older_index_is_a_replay(self):
        self.ready()
        self.tablet("9.0-r0")
        self.publish("2026-11-30 10:00:00+00:00")
        before = self.state()
        self.assertRegex(board.refresh(), "older than the last one")
        self.assertEqual(self.state(), before)
        # Another repository has its own dates.
        self.rc.write_text(f'board_kernel_repo="{self.url}/"\n')
        self.assertEqual(board.refresh(), "")

    def test_a_package_that_the_index_does_not_vouch_for_is_refused(self):
        self.ready()
        path = self.tablet("7.4-r0", **{"boot/config": os.urandom(9000)})  # the changed ones are smaller
        self.publish("2026-12-02 10:00:00+00:00")
        good = path.read_bytes()
        members = zlib.decompressobj(31)
        members.decompress(good)
        control = zlib.decompressobj(31)
        control.decompress(members.unused_data)
        for what, why, change in (
                ("its data", "integrity error", lambda: path.write_bytes(
                    good[:-len(control.unused_data)] + segment(kernel_files("6.6.6-evil"), last=True))),
                ("its control part", "integrity error",
                 lambda: self.apk("linux-acme", "7.4-r0", kernel_files(), scripts={".pre-install": b"evil"})),
                ("another version", "integrity error", lambda: self.apk("linux-acme", "7.3.7-r0", kernel_files()).rename(path)),
                ("longer than the index says", "larger than the .* index says", lambda: path.write_bytes(good + bytes(1 << 20)))):
            with self.subTest(what):
                change()
                self.assertNotEqual(path.read_bytes(), good)
                before = self.state()
                self.assertRegex(board.refresh(), why + ".*; linux-board stays at 7.3.7-0")
                self.assertEqual(self.state(), before)
        path.write_bytes(good)
        self.assertEqual(board.refresh(), "")
        self.assertIn("-7.4-0-", self.package().name)

    def test_without_the_server_the_last_package_stays(self):
        self.ready()
        self.server.shutdown()
        self.server.server_close()
        self.refused("APKINDEX")

    def test_the_layer_keeps_the_package_before_and_no_older_one(self):
        self.accept()
        for day, version in ((1, "7.3.7-r0"), (2, "7.3.8-r0"), (3, "7.3.9-r1")):
            self.tablet(version)
            self.publish(f"2026-12-0{day} 10:00:00+00:00")
            self.assertEqual(board.refresh(), "")
        self.assertEqual({path.name for path in self.layer.glob("*.pkg.tar.zst")},
                         {f"linux-board-{version}-{ARCH}.pkg.tar.zst" for version in ("7.3.8-0", "7.3.9-1")})
        self.assertIn("-7.3.9-1-", self.package().name)
        (self.layer / "board.db").unlink()  # made again, and still two
        self.assertEqual(board.refresh(), "")
        self.assertEqual(len(list(self.layer.glob("*.pkg.tar.zst"))), 2)

    def test_a_renamed_kernel_with_a_lower_version_is_an_upgrade(self):
        self.ready()
        for day, version, kernel, want in ((2, "7.2.9-r4", "linux-newname", "1:7.2.9-4"), (3, "7.2.9-r4", "linux-newname", "1:7.2.9-4"),
                                           (4, "7.3-r0", "linux-newname", "1:7.3-0")):
            self.tablet(version, kernel=kernel)
            self.publish(f"2026-12-0{day} 10:00:00+00:00")
            self.assertEqual(board.refresh(), "")
            self.assertEqual(self.package().name, f"linux-board-{want}-{ARCH}.pkg.tar.zst")

    def test_versions_keep_their_order(self):
        order = ["7.2-r0", "7.3_alpha1-r0", "7.3_beta2-r0", "7.3_rc6-r0", "7.3_rc7-r0", "7.3_rc7-r1", "7.3-r0", "7.3_git20261019-r0", "7.3.1-r0", "7.3.10-r0"]
        for one, other in zip(order, order[1:]):
            self.assertEqual(stack.vercmp(board.pacman_version(one), board.pacman_version(other)), -1, (one, other))

    def test_the_board_is_found_by_name_file_and_chip(self):
        def device(name, words="", **fields):
            self.apk("device-" + name, "1-r0", {f"usr/share/deviceinfo/device-{name}": f'deviceinfo_dtb="{words}"\n'.encode(),
                                               "usr/share/deviceinfo/deviceinfo": f"device-{name}"}, **fields)
        for kernel in ("linux-one", "linux-two", "linux-three"):
            self.apk(kernel, "1-r0", kernel_files())
        device("acme-slate", depend="linux-one")
        device("acme-family", depend=["soc-chips"], provides="device-acme-mini=1-r0")
        self.apk("soc-chips", "1-r0", {"a": b""}, depend="linux-virtual")
        self.apk("linux-real", "1-r0", kernel_files(), provides="linux-virtual=1")
        device("acme-pick", depend=["device-acme-pick-kernel"])
        for name, priority in (("one", "1"), ("two", "3")):
            device(f"acme-pick-kernel-{name}", depend=f"linux-{name}", provides="device-acme-pick-kernel", provider_priority=priority)
        device("acme-both", depend=["linux-one", "linux-two"])
        device("acme-elsewhere", depend=["linux-not-here"])
        device("maker-board", "chips/c200-board* c200-plain", depend="linux-two")
        device("maker-other", "chips/c200-other chips/c300-*", depend="linux-three")
        self.publish()
        self.accept()
        installed = self.d / "installed/dtbs/chips"
        installed.mkdir(parents=True)
        (installed / "c200-board-v2.dtb").write_bytes(boot.device_tree("shop,thing\0chips,c200"))
        (installed / "c200-plain.dtb").write_bytes(boot.device_tree("shop,plain\0chips,c200"))
        found = lambda *names: board.find([*names])["name"]
        self.assertEqual(found("acme,slate-rev2", "acme,slate", "chips,c100"), "linux-one")   # its name, less exact
        self.assertEqual(found("of:acme,mini", "of:chips,c100", "dmi:x"), "linux-real")       # names that are provided
        self.assertEqual(found("acme,pick", "chips,c100"), "linux-two")                       # the one its maker prefers
        self.assertEqual(found("shop,thing", "chips,c200"), "linux-two")                      # an installed kernel's file
        self.assertEqual(found("shop,plain", "chips,c200"), "linux-two")
        self.assertEqual(found("shop,new", "chips,c300"), "linux-three")                      # the chip in a file's name
        for names, why in ((("acme,both", "chips,c100"), "several kernels .* linux-one, linux-two"),
                           (("shop,unknown", "chips,c200"), "several kernels .* linux-three, linux-two"),
                           (("shop,unknown", "chips,c999"), "no kernel for this board .*shop,unknown"),
                           (("acme,elsewhere", "chips,c999"), "no kernel for this board"), (("dmi:x",), "no DeviceTree")):
            with self.assertRaisesRegex(board.BoardError, why):
                board.find([*names])

    def test_a_board_that_is_dropped_keeps_its_kernel(self):
        self.ready()
        for path in self.files.glob("*.apk"):
            path.unlink()
        self.apk("device-shop-thing", "1-r0", {"usr/share/deviceinfo/device-shop-thing": b'deviceinfo_dtb="x"\n'}, depend="linux-one")
        self.apk("linux-one", "1-r0", kernel_files())
        self.publish("2026-12-02 10:00:00+00:00")
        self.refused(r"index of 2026-12-02 .* no kernel for this board")

    def test_what_makes_a_kernel_usable(self):
        out = self.d / "out"
        out.mkdir()
        convert = lambda files: board.convert(self.apk("linux-acme", "7.3-r0", files), out, TABLET)
        plain, modules = boot.efi_program(), "usr/lib/modules/7.3-acme/"
        for files in (kernel_files(image=plain), kernel_files(image=b"\x02neither", **{"boot/linux.efi": plain}),
                      {name: data for name, data in kernel_files().items() if not name.endswith("modules.order")}):
            self.assertEqual(run("bsdtar", "-xOf", convert(files), "*/vmlinuz"), plain)
        # A tree that names its kernel's maker, and files beside it.
        flat = kernel_files("7.3-acme", names=(), **{"boot/dtbs-acme/a.dtb": boot.device_tree("acme,slate"), "boot/b.dtb": boot.device_tree("acme,b")})
        self.assertLess({modules + "dtbs/a.dtb", modules + "dtbs/b.dtb"}, set(run("bsdtar", "-tf", convert(flat)).decode().splitlines()))
        here = os.getcwd()
        self.addCleanup(os.chdir, here)
        os.chdir(self.d)
        self.assertEqual(board.convert(self.apk("linux-acme", "7.3-r0", kernel_files(), license=[]).relative_to(self.d), "out", TABLET).parent, out)
        before = sorted(out.iterdir())
        for files, why in ((kernel_files(image=b"\x7fELF"), "not an EFI program"),
                           (kernel_files(image=gzip.compress(b"MZ" + bytes(80))), "not an EFI program"),
                           (kernel_files(**{"usr/lib/modules/7.4/modules.order": b""}), "1 kernel images and 2 module directories"),
                           (kernel_files(**{"boot/vmlinuz-2": plain}), "2 kernel images"),
                           (kernel_files(names=("acme,other\0acme,slate\0chips,c100", "chips,c100")), "no DeviceTree for this board"),
                           (kernel_files(names=()), "no DeviceTree for this board")):
            with self.subTest(why), self.assertRaisesRegex(board.BoardError, why):
                convert(files)
            self.assertEqual(sorted(out.iterdir()), before)

    def test_nothing_leaves_the_directory_and_no_script_runs(self):
        outside, out = self.d / "outside", self.d / "out"
        for path in (outside, out):
            path.mkdir()
        script = f"#!/bin/sh\ntouch {outside}/ran\n".encode()
        for name, files in {"up": {"../../../../outside/evil": b"x"}, "absolute": {f"{outside}/evil": b"x"},
                            "link": {"boot/dtbs/out": str(outside), "boot/dtbs/out/evil": b"x"}}.items():
            with self.subTest(name):
                apk = self.apk("linux-acme", "7.3-r0", {**files, **kernel_files()}, scripts={".pre-install": script, ".post-install": script})
                try:
                    made = board.convert(apk, out, TABLET)
                except board.BoardError:
                    continue
                self.assertFalse([entry for entry in run("bsdtar", "-tf", made).decode().splitlines()
                                  if not entry.startswith((".PKGINFO", ".MTREE", "usr/")) or "evil" in entry])
        self.assertEqual(list(outside.iterdir()), [])

    def test_convert_rejects_symlink_entries_inside_apk(self):
        out = self.d / "out-sym"
        out.mkdir()
        secret = self.d / "host-secret"
        secret.write_bytes(boot.efi_program())
        for label, extra in (
            ("symlinked-image", {**{k: v for k, v in kernel_files().items() if k != "boot/vmlinuz"},
                                 "boot/vmlinuz": str(secret)}),
            ("symlinked-dtb", {**kernel_files(), "boot/dtbs/evil.dtb": str(secret)}),
            ("symlinked-modules", {**{k: v for k, v in kernel_files().items() if not k.startswith("usr/lib/modules/")},
                                   "usr/lib/modules/7.3.7-acme": str(self.d)}),
        ):
            with self.subTest(label):
                apk = self.apk("linux-acme", "7.3-r0", extra)
                with self.assertRaisesRegex(board.BoardError, "symlink"):
                    board.convert(apk, out, TABLET)
        self.assertEqual(list(out.iterdir()), [])

    def test_the_network_is_used_only_where_it_is_and_by_nobody(self):
        self.ready()
        verbs = {next(word for word in argv if word in ("update", "fetch")) for argv in self.networked}
        self.assertEqual(verbs, {"update", "fetch"})
        if os.geteuid() == 0:
            self.assertTrue(all(argv[0] == "setpriv" and "--no-new-privs" in argv for argv in self.networked))
        self.rc.write_text('board_kernel_repo="http://localhost/main"\n')
        self.assertRegex(board.refresh(), "not an https address")

    @unittest.skipUnless(os.geteuid() == 0, "only root's conversion runs as nobody")
    def test_the_source_may_lie_where_nobody_cannot_read(self):
        private = self.d / "private"
        private.mkdir(mode=0o700)
        with mock.patch.object(board, "HERE", shutil.copytree(SOURCE / "link", private / "link")), \
                mock.patch.object(board, "__file__", str(private / "link/locachy_board.py")), \
                mock.patch.object(lsys.load_helper("locachy-repos", private / "link/x"), "PACMAN_CONF", str(self.conf)):
            self.ready()
            self.tablet("7.4-r0", image=b"no program")
            self.publish("2026-12-02 10:00:00+00:00")
            self.assertRegex(board.refresh(), "linux-acme is not an EFI program")

    def test_runs_at_once(self):
        self.tablet()
        self.publish()
        self.accept()
        notes = []
        threads = [threading.Thread(target=lambda: notes.append(board.refresh())) for _ in range(3)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        self.assertEqual(notes, [""] * 3)
        self.assertEqual(self.requests.count("linux-acme-7.3.7-r0.apk"), 1)
        self.assertFalse(list(self.layer.glob(".work-*")))

    def test_the_written_default_is_the_one_in_the_code(self):
        self.assertEqual(locachy_config.read_conf_file(SOURCE / "rc.conf")["board_kernel_repo"], board.REPOSITORY)


if __name__ == "__main__":
    unittest.main()
