#!/usr/bin/env python3
"""locachy_board: the kernel that a board's own distribution makes, as the pacman package linux-board.

The repository (rc.conf board_kernel_repo) has Alpine's format: its signed index and its device packages say
which kernel is for which board. apk-tools checks, downloads and unpacks; this module finds the board's kernel,
makes a pacman package of it and keeps the repository layer that has it ([board], locachy-repos).

  find [COMPATIBLE...]             the kernel for this board, or for a board with these DeviceTree names
  refresh                          bring the layer to the newest version (root)
  convert APK DIR [COMPATIBLE...]  make the pacman package of a downloaded, checked .apk in DIR
  trust-key FINGERPRINT            accept the key offered in board-keys/ (root)
Exit status 3: the repository's key has to be accepted first.
"""
import argparse
import base64
import collections
import contextlib
import datetime
import fnmatch
import gzip
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))
import locachy_config  # noqa: E402
import locachy_stack  # noqa: E402
import locachy_sys as lsys  # noqa: E402

PACKAGE = lsys.BOARD_KERNEL
LAYER_DIR = Path(lsys.BOARD_LAYER)
KEYS_DIR = Path("/etc/locachy/board-keys")  # the accepted keys, by the names signatures have
OFFERED_KEYS = HERE / "board-keys"
KEY_OWNER = "postmarketOS (now Nura), https://postmarketos.org"
REPOSITORY = "https://mirror.nura.eco/postmarketos/main"  # board_kernel_repo when rc.conf has none
DEVICE_TREES = ("boot/dtbs", "usr/lib/modules/*/dtbs")  # where installed kernels have theirs
SMALL = 8 << 20  # bytes: the most the index, or a package of a few settings, may have
IMAGES = ("*.efi", "vmlinuz*", "Image*")  # in /boot; the first pattern that is there


class BoardError(RuntimeError):
    """No kernel for this board, or none that can be used; the text says why."""


class KeyNeeded(BoardError):
    """The repository's key is not accepted yet: a person decides."""

    def __init__(self, path, fingerprint, owner):
        super().__init__(f"the key of {owner} is not accepted yet: SHA-256 {fingerprint}")
        self.path, self.fingerprint, self.owner = str(path), fingerprint, owner


def offered_key():
    """The key LOCachy's source offers; fingerprint: the SHA-256 of its DER form."""
    path = next(OFFERED_KEYS.glob("*.rsa.pub"), None)
    if path is None:
        raise BoardError(f"this installation is damaged: it offers no key in {OFFERED_KEYS}")
    der = base64.b64decode("".join(line for line in path.read_text().splitlines() if not line.startswith("-")))
    return KeyNeeded(path, hashlib.sha256(der).hexdigest(), KEY_OWNER)


def accept_key(fingerprint):
    """Accept the offered key when fingerprint is its own."""
    key = offered_key()
    if fingerprint.lower() != key.fingerprint:
        raise BoardError(f"no key with the fingerprint {fingerprint} is offered")
    lsys.ensure_dir(KEYS_DIR, 0o755)
    locachy_config.atomic_write_bytes(KEYS_DIR / Path(key.path).name, Path(key.path).read_bytes())


def _run(*argv, check=True):
    """What argv prints; BoardError with what it says when it fails."""
    result = lsys.capture_command(argv, text=True, check=False, timeout=3600, cwd="/", env=dict(os.environ, LC_ALL="C"))
    if check and result.returncode == -signal.SIGXFSZ:
        raise BoardError("a download is larger than the repository's index says")
    if check and result.returncode:
        raise BoardError(result.stderr.strip().removeprefix("locachy_board: ") or f"{argv}: status {result.returncode}")
    return result.stdout


def _nobody(*argv, net=False, check=True):
    """_run as nobody (by root) and, with net, where the network is: for whatever reads the repository's files
    before they are LOCachy's own package."""
    argv = lsys.nobody_argv(argv) if os.geteuid() == 0 else argv
    return _run(*(lsys.in_net(argv) if net else argv), check=check)


def compatible(dtb):
    """The root node's compatible strings of a flattened DeviceTree, [] without one."""
    word = lambda at: int.from_bytes(dtb[at:at + 4], "big")
    at, names = (dtb.find(b"\0", word(8) + 4) + 4) & ~3, word(12)  # after the root node's name
    while word(0) == 0xD00DFEED and word(at) == 3:  # FDT_PROP: the value's size, the name's offset, the value
        if dtb.startswith(b"compatible\0", names + word(at + 8)):
            return dtb[at + 12:at + 12 + word(at + 4)].decode("ascii", "replace").rstrip("\0").split("\0")
        at = (at + 12 + word(at + 4) + 3) & ~3
    return []


def _board(aliases=None):
    """The board's compatible strings, from lsys.board_aliases or as given."""
    names = [name.removeprefix("of:") for name in (lsys.board_aliases() if aliases is None else aliases)
             if not name.startswith("dmi:")]
    if not names:
        raise BoardError("this machine has no DeviceTree, by which a board's own kernel is found")
    return names


def _name(dependency):
    """The package name in a dependency or a provided name, which may have a version."""
    return re.split("[<>=~]", dependency)[0]


def _exact(board):
    """board without its last string: the chip's, which every board with that chip has."""
    return board[:-1] or board


class _Index:
    """The repository's index, signed by an accepted key and no older than the last one. work: a new
    directory for this run; what is downloaded is in work/net."""

    def __init__(self, work, last):
        self.url, self.net = lsys.read_rc_layered("board_kernel_repo") or REPOSITORY, Path(work) / "net"
        if not re.fullmatch(r"https://[!-~]+", self.url):
            raise BoardError(f"board_kernel_repo is not an https address: {self.url}")
        if not shutil.which("apk"):
            raise BoardError("apk-tools is not installed")
        accepted = [path.read_bytes() for path in KEYS_DIR.glob("*.rsa.pub")]
        if not accepted:
            raise offered_key()
        self.net.mkdir()
        if os.geteuid() == 0:
            os.chown(self.net, lsys.NOBODY_ID, lsys.NOBODY_ID)
        self.apk("add", "--initdb", "--usermode", "--no-network")  # an empty package database, which apk wants
        try:
            described = self.apk("update", net=True).partition(" [")[0]
        except BoardError as error:
            if "UNTRUSTED" in str(error) and Path((key := offered_key()).path).read_bytes() not in accepted:
                raise key from error  # the repository has a new key, and this source offers it
            raise
        try:
            self.date = datetime.datetime.fromisoformat(described)
            older = last.get("repository") == self.url and self.date < datetime.datetime.fromisoformat(last["date"])
        except (TypeError, ValueError) as error:
            raise BoardError(f"{self.url}: its index has no date: {described[:80]!r}") from error
        if older:
            raise BoardError(f"{self.url}: its index of {self.date} is older than the last one, of {last['date']}")
        self.packages = {entry["name"]: entry for entry in json.loads(self.apk(
            "query", "--from", "repositories", "--format", "json", "--all-matches", "--fields",
            "name,version,description,url,file-size,depends,provides,provider-priority", "*"))}
        self.called = collections.defaultdict(list)  # name: the package with it, else those that provide it
        for name, entry in self.packages.items():
            for provided in map(_name, entry.get("provides", ())):
                self.called[provided].append(name)
        self.called.update((name, [name]) for name in self.packages)

    def apk(self, *args, net=False, limit=SMALL):
        """An apk command on this repository; no file it writes becomes larger than limit."""
        return _nobody("prlimit", f"--fsize={limit}", "--", "apk", "--root", self.net, "--cache-dir", self.net,
                       "--keys-dir", KEYS_DIR, "--arch", lsys.arch_info()["arch"], "--repository", self.url, *args, net=net)

    def kernels(self, name, seen=()):
        """{kernel: the priority of the package that asks for it}, of a device package and those it depends on."""
        found = {}
        for package in (package for wanted in self.packages[name].get("depends", ()) for package in self.called[_name(wanted)]):
            if package.startswith("linux-") and not package.startswith("linux-firmware"):
                found[package] = self.packages[name].get("provider-priority", 0)
            elif package.startswith(("device-", "soc-")) and package not in seen:
                found.update(self.kernels(package, (*seen, name)))
        return found

    def device_trees(self):
        """{device package: the patterns of the DeviceTree files its kernel needs (deviceinfo_dtb)}."""
        names = [name for name in self.packages if name.startswith("device-") and self.kernels(name)]
        self.apk("fetch", "--output", self.net, *names, net=True)
        # fetch has checked them. A status of 1 is usual: most have a link of the same name, and the first stays.
        _nobody("apk", "--allow-untrusted", "extract", "--no-chown", "--destination", self.net,
                *(self.net / f"{name}-{self.packages[name]['version']}.apk" for name in names), check=False)
        info_dir = self.net / "usr/share/deviceinfo"
        name_set, found = set(names), {}
        if info_dir.is_dir() and not info_dir.is_symlink():
            for dirpath, dirnames, filenames in os.walk(info_dir, followlinks=False):
                dirnames[:] = [d for d in sorted(dirnames) if not os.path.islink(os.path.join(dirpath, d))]
                for fname in sorted(filenames):
                    if fname not in name_set:
                        continue
                    fpath = os.path.join(dirpath, fname)
                    if os.path.islink(fpath) or not os.path.isfile(fpath):
                        continue
                    try:
                        with open(fpath, encoding="utf-8", errors="replace") as fh:
                            for line in fh:
                                if line.startswith("deviceinfo_dtb="):
                                    found[fname] = line.rstrip("\r\n").partition("=")[2].strip('"').split()
                    except OSError:
                        continue
        if not found:
            raise BoardError(f"{self.url}: no device package could be read that names a DeviceTree file")
        return found

    def ways(self, board, known):
        """The device packages for the board, surest first: the last answer while it is unchanged; the name, or
        a name provided; the DeviceTree file an installed kernel has for the board; the chip in such a name."""
        yield [name for name, entry in self.packages.items() if f"{name}-{entry['version']}" == known]
        for name in _exact(board):
            called = self.called["device-" + name.replace(",", "-")]
            yield [name for name in self.packages if name in called or name.startswith(tuple(c + "-kernel-" for c in called))]
        wanted = self.device_trees()
        files = collections.defaultdict(list)
        for tree in (tree for pattern in DEVICE_TREES for tree in Path("/").glob(pattern)):
            for path in tree.rglob("*.dtb"):
                files[(compatible(path.read_bytes()) or [""])[0]].append(f"/{path.relative_to(tree)}")
        for name in _exact(board):
            yield [device for device, patterns in wanted.items() if any(
                fnmatch.fnmatchcase(file, f"*/{pattern}.dtb") for file in files[name] for pattern in patterns)]
        chips = [name.rpartition(",")[2] for name in board[1:] or board]
        yield [device for device, patterns in wanted.items() if any(chip in p for chip in chips for p in patterns)]

    def find(self, board, known=""):
        """The board's kernel: {name, version, device, url, size}. A device package may prefer one of several."""
        for devices in self.ways(board, known):
            asked = [(priority, kernel, device) for device in devices for kernel, priority in self.kernels(device).items()]
            if asked:
                break
        else:
            raise BoardError(f"{self.url} (index of {self.date}) has no kernel for this board ({', '.join(board)})")
        preferred = {kernel: device for priority, kernel, device in asked if priority == max(asked)[0]}
        if len(preferred) > 1:
            raise BoardError(f"{self.url} has several kernels for this board, and prefers none: {', '.join(sorted(preferred))}")
        (name, device), = preferred.items()
        entry = self.packages[name]
        return {"name": name, "version": entry["version"], "device": f"{device}-{self.packages[device]['version']}",
                "url": f"{self.url}/{lsys.arch_info()['arch']}/{name}-{entry['version']}.apk", "size": entry["file-size"]}


def _last():
    """What refresh() recorded beside the layer: repository, date, board, device, version and file."""
    return locachy_config.read_json(LAYER_DIR / ".state.json", {})


def find(aliases=None):
    """The kernel the repository has for this board (lsys.board_aliases, or the names given)."""
    with tempfile.TemporaryDirectory(prefix="locachy-board-") as work:
        os.chmod(work, 0o755)
        return _Index(work, _last()).find(_board(aliases))


def pacman_version(upstream, old=""):
    """upstream's version as pacman orders it: 7.3_rc7 is before 7.3 only without the "_". One lower than old
    (the kernel was renamed or withdrawn) gets the next epoch, so that it is an upgrade."""
    version, _, build = re.sub(r"_(?=alpha|beta|pre|rc)", "", upstream).rpartition("-r")
    epoch, new = old.rpartition(":")[0], f"{version}-{build}"
    new = f"{epoch}:{new}" if epoch else new
    return f"{int(epoch or 0) + 1}:{version}-{build}" if old and locachy_stack.vercmp(new, old) < 0 else new


def convert(apk, outdir, board, version=""):
    """The pacman package, in outdir, of the kernel in apk, which `apk fetch` has checked. board: compatible
    strings, one of which a DeviceTree of the kernel must have. Nothing from apk is executed."""
    apk, outdir = Path(apk).absolute(), Path(outdir).absolute()
    with tempfile.TemporaryDirectory(prefix=".convert-", dir=outdir) as work:
        tree, root = Path(work) / "apk", Path(work) / "root"
        tree.mkdir()
        info = collections.defaultdict(str, (
            line.split(" = ", 1) for line in _run("bsdtar", "-xOqf", apk, ".PKGINFO").splitlines() if " = " in line))
        _run("apk", "--allow-untrusted", "extract", "--no-chown", "--destination", tree, apk)
        for root_dir, dirnames, filenames in os.walk(tree, followlinks=False):
            for entry in (*dirnames, *filenames):
                if os.path.islink(os.path.join(root_dir, entry)):
                    raise BoardError(f"{info['pkgname']} contains a symlink ({entry})")
        images = next(filter(None, ([p for p in tree.glob("boot/" + pattern) if p.is_file() and not p.is_symlink()] for pattern in IMAGES)), [])
        releases = [p for pattern in ("usr/lib/modules/*", "lib/modules/*") for p in tree.glob(pattern) if p.is_dir() and not p.is_symlink()]
        if len(images) != 1 or len(releases) != 1:
            raise BoardError(f"{info['pkgname']} has {len(images)} kernel images and {len(releases)} module directories; one of each is needed")
        image = images[0].read_bytes()
        image = gzip.decompress(image) if image[:2] == b"\x1f\x8b" else image
        header = int.from_bytes(image[60:64], "little")
        if image[:2] != b"MZ" or image[header:header + 4] != b"PE\0\0":
            raise BoardError(f"{info['pkgname']} is not an EFI program, so this system cannot start it")
        trees = {dtb: compatible(dtb.read_bytes()) for dtb in tree.glob("boot/**/*.dtb") if dtb.is_file() and not dtb.is_symlink()}
        if not any(names[:1] == [name] for names in trees.values() for name in _exact(board)):
            raise BoardError(f"{info['pkgname']} {info['pkgver']} has no DeviceTree for this board ({', '.join(board)})")
        modules = root / "usr/lib/modules" / releases[0].name
        (modules / "dtbs").mkdir(parents=True)
        (modules / "vmlinuz").write_bytes(image)
        for path in releases[0].iterdir():  # the other files are depmod's, which pacman's hook runs
            if path.name in ("modules.order", "modules.builtin", "modules.builtin.modinfo") or path.is_dir() and not path.is_symlink():
                path.rename(modules / path.name)
        for dtb in trees:
            parts = dtb.relative_to(tree / "boot").parts
            target = modules / "dtbs" / Path(*parts[parts[0].startswith("dtbs"):])
            target.parent.mkdir(parents=True, exist_ok=True)
            dtb.rename(target)
        size = 0
        for path in (root, *root.rglob("*")):
            if not path.is_symlink():
                path.chmod(0o755 if path.is_dir() else 0o644)
                size += path.stat().st_size if path.is_file() else 0
        version = version or pacman_version(info["pkgver"])
        (root / ".PKGINFO").write_text("".join(f"{key} = {value}\n" for key, value in (
            ("pkgname", PACKAGE), ("pkgbase", PACKAGE), ("xdata", "pkgtype=pkg"), ("pkgver", version),
            ("pkgdesc", f"{info['pkgdesc']} ({info['pkgname']} {info['pkgver']})"), ("url", info["url"]),
            ("builddate", info["builddate"]), ("packager", info["maintainer"] or KEY_OWNER), ("size", size),
            ("arch", info["arch"]), ("license", info["license"]),
            ("provides", f"{info['pkgname']}={version.rpartition(':')[2]}"), ("depend", "kmod"))))
        owner = ("--uid", "0", "--gid", "0", "--uname", "root", "--gname", "root")
        _run("bsdtar", "-czf", root / ".MTREE", "--format=mtree", "--options=!all,use-set,type,uid,gid,mode,time,size,sha256,link",
             *owner, "-C", root, ".PKGINFO", "usr")
        made = Path(work) / f"{PACKAGE}-{version}-{info['arch']}.pkg.tar.zst"
        _run("bsdtar", "--zstd", "-cf", made, *owner, "-C", root, ".PKGINFO", ".MTREE", "usr")
        return made.rename(outdir / made.name)


def _publish(work, made, previous):
    """Put the package and its databases in the layer, each by rename, and remove all but it and the previous one."""
    target = LAYER_DIR / made.name
    os.replace(made, target)
    lsys.check_trusted_path(target, owners=(os.geteuid(), lsys.NOBODY_ID))  # a regular file, not a link
    os.chown(target, os.geteuid(), os.getegid())
    target.chmod(0o644)
    _run("repo-add", "--quiet", work / "board.db.tar.gz", target)
    for name in ("board.files", "board.db"):
        locachy_stack.place_file(work / f"{name}.tar.gz", LAYER_DIR / name)
    for path in LAYER_DIR.glob("*.pkg.tar.zst"):
        if path.name not in (made.name, previous) and made.name != previous:
            path.unlink()


def _update(last):
    """Make the layer have the newest kernel for this board, and record what it was made from."""
    board = _board()
    with tempfile.TemporaryDirectory(prefix=".work-", dir=LAYER_DIR) as work:
        os.chmod(work, 0o755)
        index = _Index(work, last)
        kernel = index.find(board, last.get("device", "") if last.get("board") == board else "")
        version = pacman_version(kernel["version"], last.get("version") or lsys.installed_pkg_version(PACKAGE))
        file = last.get("file", "")
        if version != last.get("version") or not all((LAYER_DIR / name).is_file() for name in (file, "board.db", "board.files")):
            index.apk("fetch", "--output", index.net, kernel["name"], net=True, limit=kernel["size"])
            for module in ("locachy_board.py", "locachy_config.py", "locachy_stack.py", "locachy_sys.py"):  # HERE may be root's alone
                locachy_stack.place_file(HERE / module, Path(work) / module)
            _nobody(sys.executable, "-I", Path(work) / "locachy_board.py", "convert", "--version", version, "--",
                    index.net / f"{kernel['name']}-{kernel['version']}.apk", index.net, *board)
            made, = index.net.glob("*.pkg.tar.zst")
            _publish(Path(work), made, file)
            file = made.name
        locachy_config.write_json_atomic(LAYER_DIR / ".state.json", {
            "repository": index.url, "date": index.date.isoformat(), "board": board, "device": kernel["device"],
            "version": version, "file": file}, locked=False)


def refresh():
    """Bring the layer to the newest kernel for this board, and pacman.conf's section with it. "", or why the
    layer stays as it is. BoardError when there is no layer to stay; KeyNeeded without an accepted key."""
    lsys.ensure_dir(LAYER_DIR, 0o755)
    note = ""
    with locachy_config.file_lock(LAYER_DIR / ".lock"):
        for path in LAYER_DIR.glob(".work-*"):  # an interrupted run's
            lsys.remove_path(path)
        last = _last()
        try:
            _update(last)
        except KeyNeeded:
            raise
        except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as error:
            if not (LAYER_DIR / "board.db").is_file():
                raise BoardError(str(error)) from error
            note = f"{error}; {PACKAGE} stays at {last.get('version', 'its version')}"
        lsys.load_helper("locachy-repos", __file__).update_board_section()
    return note


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    names = ("compatible", dict(nargs="*"))
    lsys.add_subcommands(parser.add_subparsers(dest="command", required=True), {
        "find": dict(args=(names,), func=lambda a: lsys.print_json(find(a.compatible or None))),
        "refresh": dict(func=lambda a: print(refresh() or f"{PACKAGE} {_last()['version']}: up to date")),
        "convert": dict(args=(("--version", dict(default="")), ("apk",), ("dir",), names),
                        func=lambda a: print(convert(a.apk, a.dir, _board(a.compatible or None), a.version))),
        "trust-key": dict(args=(("fingerprint",),), func=lambda a: accept_key(a.fingerprint)),
    })
    args = parser.parse_args(argv)
    try:
        args.func(args)
    except KeyNeeded as key:
        import locachy_transaction
        with contextlib.redirect_stdout(sys.stderr):
            return locachy_transaction.refuse_board_key(key, shutil.which("locachy-build") or HERE / "locachy-build")
    return 0


if __name__ == "__main__":
    sys.exit(lsys.run_cli("locachy_board", main, sys.argv[1:]))
