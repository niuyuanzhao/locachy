"""Shared, durable configuration transactions for LOCachy.

The lock protocol is intentionally the same as base/rc.c: resolve and open the
stable ``TARGET.lock`` beside the target, flock it, read and validate the target,
transform a complete byte string, write a unique same-directory temporary, fsync
the temporary, replace the target, then fsync the directory; ``remove`` unlinks
under the same lock and fsyncs the directory.  These locks
coordinate LOCachy writers; arbitrary writers that ignore the lock are detected
when possible by the target identity/metadata check but cannot be excluded.
"""
from __future__ import annotations

import argparse
import contextlib
import errno
import fcntl
import hashlib
import importlib.machinery
import importlib.util
import json
import os
from pathlib import Path
import re
import stat
import sys
import tempfile
from typing import Any, Callable, Iterable, Mapping, Optional, Union

RC_CONF = "/etc/locachy/rc.conf"
MACHINES_DIR = "/usr/local/share/locachy/machines"
PACKAGE_MANIFEST = "/etc/locachy/packages"
LIB_DIR = "/usr/local/lib/locachy"
BIN_DIR = "/usr/local/bin"
ANY = object()
UNCHANGED = object()
_NAME_CHARS = frozenset("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_")
_MACHINE_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,62}$")
_APP_NAME_RE = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9._-]{0,62}$")
_PROC_FD_RE = re.compile(r"/proc/self/fd/([0-9]+)")


class ConflictError(OSError):
    """The expected version or target identity no longer matches."""

    def __init__(self, path: str):
        super().__init__(errno.ESTALE, os.strerror(errno.ESTALE), path)


class TransactionError(OSError):
    """A transaction could not publish its complete replacement."""


def _target(path: Union[str, os.PathLike[str]]) -> tuple[str, str, str]:
    raw = os.fspath(path)
    if not os.path.isabs(raw):
        raise ValueError("configuration path must be absolute")
    parent, name = os.path.split(raw)
    if not name or name in (".", ".."):
        raise ValueError("configuration path has no regular target name")
    parent = os.path.realpath(parent)
    if not os.path.isdir(parent):
        raise FileNotFoundError(parent)
    target = os.path.join(parent, name)
    lock = target + ".lock"
    return parent, target, lock


def _open_lock(lock_path: str, nonblocking: bool = False) -> int:
    fd = os.open(lock_path, os.O_RDWR | os.O_CREAT | os.O_CLOEXEC | os.O_NOFOLLOW, 0o600)
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode) or st.st_nlink != 1 or st.st_uid != os.geteuid():
            raise OSError(errno.EINVAL, "configuration lock must be a private owned regular file", lock_path)
        os.fchmod(fd, 0o600)
        fcntl.flock(fd, fcntl.LOCK_EX | (fcntl.LOCK_NB if nonblocking else 0))
        return fd
    except BaseException:
        os.close(fd)
        raise


@contextlib.contextmanager
def file_lock(path: Union[str, os.PathLike[str]], *, nonblocking: bool = False):
    """Hold an exclusive flock on path for the duration of the with block.

    The lock file is opened O_NOFOLLOW and must be a private (0600), owned,
    single-link regular file, as every configuration lock. With nonblocking,
    BlockingIOError is raised when another holder has it. Yields the fd.
    """
    raw = os.fspath(path)
    if not os.path.isabs(raw):
        raise ValueError("lock path must be absolute")
    parent = os.path.dirname(raw)
    if parent and not os.path.isdir(parent):
        os.makedirs(parent, mode=0o755, exist_ok=True)
    fd = _open_lock(raw, nonblocking=nonblocking)
    try:
        yield fd
    finally:
        try:
            fcntl.flock(fd, fcntl.LOCK_UN)
        finally:
            os.close(fd)


def _regular_stat(target: str) -> Optional[os.stat_result]:
    """The target's lstat when it is a regular file, None when it is absent;
    a symlink or any other kind of file is refused."""
    try:
        before = os.lstat(target)
    except FileNotFoundError:
        return None
    if not stat.S_ISREG(before.st_mode):
        raise OSError(errno.EINVAL, "configuration target is not a regular file", target)
    return before


def _snapshot(target: str) -> tuple[Optional[bytes], Optional[os.stat_result]]:
    before = _regular_stat(target)
    if before is None:
        return None, None
    fd = os.open(target, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    try:
        opened = os.fstat(fd)
        if (opened.st_dev, opened.st_ino) != (before.st_dev, before.st_ino):
            raise ConflictError(target)
        chunks = []
        while True:
            chunk = os.read(fd, 1024 * 1024)
            if not chunk:
                break
            chunks.append(chunk)
        data = b"".join(chunks)
        if b"\0" in data:
            raise ValueError("configuration contains NUL bytes")
        return data, before
    finally:
        os.close(fd)


def _same(a: os.stat_result, b: os.stat_result) -> bool:
    return (a.st_dev, a.st_ino, a.st_mode, a.st_uid, a.st_gid, a.st_size,
            a.st_mtime_ns, a.st_ctime_ns) == (b.st_dev, b.st_ino, b.st_mode,
                                               b.st_uid, b.st_gid, b.st_size,
                                               b.st_mtime_ns, b.st_ctime_ns)


def _still_target(target: str, before: Optional[os.stat_result]) -> None:
    try:
        now = os.lstat(target)
    except FileNotFoundError:
        if before is None:
            return
        raise ConflictError(target)
    if before is None or not _same(now, before):
        raise ConflictError(target)


def _sync_directory(parent: Union[str, int]) -> None:
    """fsync a directory given as an open directory fd, as /proc/self/fd/N (the
    kernel's link to such an fd, which a no-follow open refuses: fd N itself is
    synced), or as a path, opened with no-follow."""
    if isinstance(parent, str) and _PROC_FD_RE.fullmatch(parent):
        parent = int(parent.rsplit("/", 1)[1])
    if isinstance(parent, int):
        os.fsync(parent)
        return
    dirfd = os.open(parent, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC | os.O_NOFOLLOW)
    try:
        os.fsync(dirfd)
    finally:
        os.close(dirfd)


def _publish(parent: str, target: str, data: bytes, before: Optional[os.stat_result]) -> None:
    _still_target(target, before)
    fd, temporary = tempfile.mkstemp(prefix=f".{os.path.basename(target)}.tmp.", dir=parent)
    try:
        view = memoryview(data)
        while view:
            n = os.write(fd, view)
            if n <= 0:
                raise OSError(errno.EIO, "incomplete configuration write", target)
            view = view[n:]
        if before is not None:
            os.fchown(fd, before.st_uid, before.st_gid)
        os.fchmod(fd, stat.S_IMODE(before.st_mode) if before is not None else 0o644)
        os.fsync(fd)
        os.close(fd)
        fd = -1
        _still_target(target, before)
        os.replace(temporary, target)
        temporary = ""
        _sync_directory(parent)
    except BaseException:
        if fd >= 0:
            os.close(fd)
        if temporary:
            try:
                os.unlink(temporary)
            except FileNotFoundError:
                pass
        raise


def transaction(path: Union[str, os.PathLike[str]],
                callback: Callable[[Optional[bytes]], Union[bytes, bytearray, memoryview, object]]) -> bool:
    """Run callback under the shared lock and publish its complete bytes.

    callback receives bytes, or None when the target is absent. Return
    UNCHANGED to skip publication. Returns True when published and False when
    unchanged. The callback must not perform I/O that can wait for another
    LOCachy domain or reacquire this configuration lock.
    """
    parent, target, lock_path = _target(path)
    lockfd = _open_lock(lock_path)
    try:
        original, before = _snapshot(target)
        result = callback(original)
        if result is UNCHANGED:
            return False
        if result is None or not isinstance(result, (bytes, bytearray, memoryview)):
            raise TypeError("configuration transaction must return bytes or UNCHANGED")
        result = bytes(result)
        if b"\0" in result:
            raise ValueError("configuration contains NUL bytes")
        _publish(parent, target, result, before)
        return True
    finally:
        fcntl.flock(lockfd, fcntl.LOCK_UN)
        os.close(lockfd)


def atomic_write_bytes(path: Union[str, os.PathLike[str]], data: Union[bytes, bytearray, memoryview],
                       mode: int = 0o644, *, dir_fsync: bool = True, exclusive: bool = False,
                       owner: Optional[tuple[int, int]] = None) -> None:
    """Replace path with data atomically: atomic_write_bytes_at in its parent
    directory, which is made when missing. Not locked: for files that have a
    single writer under a domain lock, or use transaction() for shared state.
    Symlinks and non-regular targets are refused. exclusive: refuse to replace
    an existing target (FileExistsError)."""
    raw = os.fspath(path)
    if not os.path.isabs(raw):
        raw = os.path.abspath(raw)
    parent, name = os.path.split(raw)
    os.makedirs(parent, mode=0o755, exist_ok=True)
    dirfd = os.open(parent, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        atomic_write_bytes_at(dirfd, name, data, mode, dir_fsync=dir_fsync, exclusive=exclusive, owner=owner)
    finally:
        os.close(dirfd)


def atomic_write_bytes_at(dir_fd: int, name: str, data: Union[bytes, bytearray, memoryview],
                          mode: int = 0o644, *, dir_fsync: bool = True, exclusive: bool = False,
                          owner: Optional[tuple[int, int]] = None) -> None:
    """Replace name in the open directory dir_fd with data atomically: a unique
    temporary made beside it (O_EXCL, no-follow), written and fsynced with owner
    (when root) and mode set, renamed over name, then dir_fd fsynced (dir_fsync).
    Every step is relative to dir_fd, so no path above name is resolved again and
    whoever owns the directory cannot redirect the write. name is one path
    component. Not locked (as atomic_write_bytes). Symlinks and non-regular
    targets are refused. exclusive: refuse to replace an existing target
    (FileExistsError)."""
    if not name or name in (".", "..") or "/" in name:
        raise ValueError(f"not a file name: {name!r}")
    try:
        before = os.stat(name, dir_fd=dir_fd, follow_symlinks=False)
    except FileNotFoundError:
        before = None
    if before is not None and not stat.S_ISREG(before.st_mode):
        raise OSError(errno.EINVAL, "configuration target is not a regular file", name)
    if exclusive and before is not None:
        raise FileExistsError(errno.EEXIST, os.strerror(errno.EEXIST), name)
    for _ in range(100):
        temporary = f".{name}.tmp.{os.urandom(6).hex()}"
        try:
            fd = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC,
                         0o600, dir_fd=dir_fd)
            break
        except FileExistsError:
            continue
    else:
        raise FileExistsError(errno.EEXIST, "no free temporary name", name)
    try:
        view = memoryview(bytes(data))
        while view:
            n = os.write(fd, view)
            if n <= 0:
                raise OSError(errno.EIO, "incomplete write", name)
            view = view[n:]
        if owner is not None and os.geteuid() == 0:
            os.fchown(fd, *owner)
        os.fchmod(fd, mode)
        os.fsync(fd)
        os.close(fd)
        fd = -1
        if exclusive:
            os.link(temporary, name, src_dir_fd=dir_fd, dst_dir_fd=dir_fd, follow_symlinks=False)
            os.unlink(temporary, dir_fd=dir_fd)
        else:
            os.replace(temporary, name, src_dir_fd=dir_fd, dst_dir_fd=dir_fd)
        temporary = ""
        if dir_fsync:
            _sync_directory(dir_fd)
    except BaseException:
        if fd >= 0:
            os.close(fd)
        if temporary:
            try:
                os.unlink(temporary, dir_fd=dir_fd)
            except FileNotFoundError:
                pass
        raise


def write_dropin(path: Union[str, os.PathLike[str]], text: Optional[str], *, mode: int = 0o644) -> bool:
    """Create, replace or (text None) remove a managed configuration file such
    as a modprobe.d / modules-load.d drop-in, under its TARGET.lock with the
    durable transaction. Returns True when the file changed."""
    raw = os.path.abspath(os.fspath(path))
    parent = os.path.dirname(raw)
    if text is None:
        if not os.path.isdir(parent):
            return False
        return remove(raw)
    os.makedirs(parent, mode=0o755, exist_ok=True)
    payload = text.encode("utf-8")
    changed = transaction(raw, lambda old: UNCHANGED if old == payload else payload)
    if stat.S_IMODE(os.stat(raw).st_mode) != mode:
        os.chmod(raw, mode)
    return changed


def manifest_names(text: str) -> list[str]:
    """The package names a /etc/locachy/packages text declares, in order (a
    line may hold several, whitespace apart; # starts a comment)."""
    return [name for line in text.splitlines() for name in line.split("#", 1)[0].split()]


def edit_manifest_text(text: Optional[str], *, add: Iterable[str] = (), remove: Iterable[str] = (),
                       header: str = "") -> str:
    """The manifest text with remove's names taken out (other names a line held
    stay, one per line after its comment) and add's missing names appended
    (after header, a comment line, when given)."""
    remove_set = set(remove)
    kept: list[str] = []
    for line in (text or "").splitlines():
        here = line.split("#", 1)[0].split()
        if not set(here) & remove_set:
            kept.append(line)
            continue
        comment = line.split("#", 1)[1].strip() if "#" in line else ""
        if comment:
            kept.append(f"# {comment}")
        kept.extend(n for n in here if n not in remove_set)
    if header and remove_set:
        # A tool's own group comment goes with the last name it heads.
        mark = header if header.startswith("#") else f"# {header}"
        kept = [line for i, line in enumerate(kept)
                if line.strip() != mark or (i + 1 < len(kept) and manifest_names(kept[i + 1]))]
    present = set(manifest_names("\n".join(kept)))
    missing = list(dict.fromkeys(n for n in add if n not in present))
    if missing:
        if header:
            kept.append(header if header.startswith("#") else f"# {header}")
        kept.extend(missing)
    return "\n".join(kept) + ("\n" if kept else "")


def update_package_manifest(path: Union[str, os.PathLike[str]] = PACKAGE_MANIFEST, *,
                            add: Iterable[str] = (), remove: Iterable[str] = (), header: str = "",
                            transform: Optional[Callable[[Optional[str]], Optional[str]]] = None,
                            create: bool = False) -> bool:
    """The one editor of /etc/locachy/packages: under packages.lock with the
    durable transaction (unique temporary, fsync, rename, directory fsync),
    keeping comments, order, mode and owner.

    transform(text_or_None) -> new text or None (unchanged) gives full control;
    otherwise remove and add as edit_manifest_text. An absent manifest is
    created only when create (or add without remove) asks for it. A symlink or
    other non-regular manifest is refused. Returns True when published."""
    raw = os.path.abspath(os.fspath(path))
    add = list(add)
    remove_names = list(remove)

    def apply(original):
        text = None if original is None else original.decode("utf-8", errors="replace")
        if text is None and not (create or (add and transform is None)):
            return UNCHANGED
        if transform is not None:
            new = transform(text)
        else:
            new = edit_manifest_text(text, add=add, remove=remove_names, header=header)
        if new is None or new == text:
            return UNCHANGED
        return new.encode("utf-8")

    parent = os.path.dirname(raw)
    if not os.path.isdir(parent):
        if not (create or add):
            return False
        os.makedirs(parent, mode=0o755, exist_ok=True)
    return transaction(raw, apply)


def sha256_file(path: Union[str, os.PathLike[str]]) -> str:
    """Streaming SHA-256 hex digest of a file."""
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def valid_app_name(name: str) -> bool:
    """A container/app configuration name: [A-Za-z0-9._-], at most 63
    characters, not starting with '.' or '-', not a 'window-' name."""
    return bool(isinstance(name, str) and _APP_NAME_RE.fullmatch(name) and not name.startswith("window-"))


def _as_bytes(value: Optional[Union[str, bytes]]) -> Optional[bytes]:
    if value is None:
        return None
    if isinstance(value, bytes):
        out = value
    else:
        out = value.encode("utf-8")
    if any(c in out for c in (b'"', b"\r", b"\n", b"\0")):
        raise ValueError("configuration value contains quote or newline")
    return out


def _name(name: str) -> bytes:
    if not name or any(c not in "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_" for c in name):
        raise ValueError("invalid configuration name")
    return name.encode("ascii")


def _changes(changes: Union[Mapping[str, Optional[Union[str, bytes]]], Iterable[tuple[str, Optional[Union[str, bytes]]]]]):
    items = list(changes.items()) if isinstance(changes, Mapping) else list(changes)
    out = []
    seen = set()
    for name, value in items:
        key = _name(name)
        if key in seen:
            raise ValueError("duplicate configuration name")
        seen.add(key)
        out.append((key, _as_bytes(value)))
    return out


def _update_bytes(original: Optional[bytes], changes) -> bytes:
    data = original or b""
    changes_by_name = dict(changes)
    done = set()
    out = bytearray()
    parts = data.split(b"\n")
    for index, part in enumerate(parts):
        if index == len(parts) - 1 and not part:
            break
        line = part + (b"\n" if index < len(parts) - 1 else b"")
        body = line[:-1] if line.endswith(b"\n") else line
        body = body[:-1] if body.endswith(b"\r") else body
        pos = 0
        while pos < len(body) and body[pos] in b" \t":
            pos += 1
        end = pos
        while end < len(body) and (body[end:end + 1].isalnum() or body[end:end + 1] == b"_"):
            end += 1
        key = body[pos:end] if end > pos and end < len(body) and body[end:end + 1] == b"=" else None
        if key not in changes_by_name:
            out.extend(line)
        elif key not in done:
            done.add(key)
            value = changes_by_name[key]
            if value is not None:
                out.extend(key + b'=\"' + value + b'\"\n')
    if out and not out.endswith(b"\n"):
        out.extend(b"\n")
    for key, value in changes:
        if key not in done and value is not None:
            out.extend(key + b'=\"' + value + b'\"\n')
    return bytes(out)


def update(path: Union[str, os.PathLike[str]], changes, expected=ANY) -> bool:
    normalized = _changes(changes)

    def apply(original):
        if expected is not ANY:
            if expected is None:
                if original is not None:
                    raise ConflictError(os.fspath(path))
            elif original != bytes(expected):
                raise ConflictError(os.fspath(path))
        result = _update_bytes(original, normalized)
        if original is None and not result:
            return UNCHANGED  # only removals from an absent file: nothing to create
        return result

    return transaction(path, apply)


def compare_exchange(path: Union[str, os.PathLike[str]], expected, replacement: Union[bytes, bytearray, memoryview]) -> bool:
    expected_bytes = None if expected is None else bytes(expected)
    replacement_bytes = bytes(replacement)

    def apply(original):
        if expected is None:
            if original is not None:
                raise ConflictError(os.fspath(path))
        elif original != expected_bytes:
            raise ConflictError(os.fspath(path))
        return replacement_bytes

    return transaction(path, apply)


def remove(path: Union[str, os.PathLike[str]], expected=ANY) -> bool:
    """Remove a configuration file under its stable lock.

    expected: ANY removes the regular file that is there without reading it
    (a damaged one, with NUL bytes say, can still be removed); bytes removes
    only that exact content (ConflictError otherwise, nothing removed); None
    requires the file to be absent. Returns True when removed, False when it
    was already absent. Under the lock the target's identity and metadata are
    checked again just before the unlink (ConflictError when they changed).
    Symlinks and non-regular targets are refused, never removed. TARGET.lock
    stays: it is the stable lock and is never unlinked. When the directory
    fsync fails after the unlink, OSError is raised: the file is gone but its
    removal is not confirmed durable, and a retry returns False.
    A removal is no tombstone: a later writer creates the name again, so
    callers keep their domain lock (lock order: domain lock, then this lock).
    """
    parent, target, lock_path = _target(path)
    lockfd = _open_lock(lock_path)
    try:
        if expected is ANY:
            before = _regular_stat(target)
        else:
            original, before = _snapshot(target)
            if expected is None:
                if before is not None:
                    raise ConflictError(os.fspath(path))
                return False
            if before is None or original != bytes(expected):
                raise ConflictError(os.fspath(path))
        if before is None:
            return False
        _still_target(target, before)
        os.unlink(target)
        _sync_directory(parent)
        return True
    finally:
        fcntl.flock(lockfd, fcntl.LOCK_UN)
        os.close(lockfd)


def _parse_conf_text(text: str) -> dict[str, str]:
    """Parse NAME="VALUE" / NAME=VALUE lines matching base/rc.c conf_read semantics."""
    values: dict[str, str] = {}
    for raw in text.split("\n"):
        line = raw.split("\r", 1)[0]
        s = line.lstrip(" \t")
        if not s or s.startswith("#"):
            continue
        pos = 0
        n = len(s)
        while pos < n and s[pos] in _NAME_CHARS:
            pos += 1
        if pos == 0 or pos >= n or s[pos] != "=":
            continue
        name = s[:pos]
        val_part = s[pos + 1:]
        if val_part.startswith('"'):
            close = val_part.find('"', 1)
            if close < 0:
                continue
            value = val_part[1:close]
            rest = val_part[close + 1:].lstrip(" \t")
        else:
            end = 0
            vn = len(val_part)
            while end < vn and val_part[end] not in (" ", "\t", "#"):
                end += 1
            value = val_part[:end]
            rest = val_part[end:].lstrip(" \t")
        if rest and not rest.startswith("#"):
            continue
        values[name] = value
    return values


parse_conf_text = _parse_conf_text


def _read_conf_file(path: Union[str, os.PathLike[str]]) -> dict[str, str]:
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            return _parse_conf_text(f.read())
    except FileNotFoundError:
        return {}


read_conf_file = _read_conf_file


def read_rc(
    path: Union[str, os.PathLike[str]] = RC_CONF,
    *,
    machine_dir: Optional[Union[str, os.PathLike[str]]] = MACHINES_DIR,
) -> dict[str, str]:
    """Read NAME="VALUE" config entries layered over the machine profile.

    When the config selects a valid machine= profile, entries from
    <machine_dir>/<machine>.conf (excluding description/brand/machine) come first and
    every entry in path overrides them, an explicit key="" included: the same
    replay order as base/rc.c rc_read. machine_dir=None reads path alone.
    """
    rc_values = _read_conf_file(path)
    if machine_dir is None:
        return rc_values
    mach = rc_values.get("machine", "")
    if not mach or ".." in mach or not _MACHINE_RE.fullmatch(mach):
        return rc_values
    mpath = os.path.join(os.fspath(machine_dir), f"{mach}.conf")
    merged = {
        k: v for k, v in _read_conf_file(mpath).items()
        if k not in ("description", "brand", "machine")
    }
    merged.update(rc_values)
    return merged


def rc_update(changes, expected=ANY) -> bool:
    return update(RC_CONF, changes, expected=expected)


def load_helper(
    name: str,
    script_file: Optional[Union[str, os.PathLike[str]]] = None,
    *,
    module_name: Optional[str] = None,
    extra_dirs: Iterable[Union[str, os.PathLike[str]]] = (),
):
    """Load a sibling LOCachy Python module or script without relying on PYTHONPATH.

    Searches Path(script_file).resolve().parent (when given), any extra_dirs,
    then /usr/local/lib/locachy (and /usr/local/bin for extensionless tools).
    Caches loaded modules in sys.modules under module_name (default: stem of name).
    """
    mod_name = module_name or Path(name).stem.replace("-", "_")
    cached = sys.modules.get(mod_name)
    if cached is not None:
        return cached
    candidates_dirs: list[Path] = []
    if script_file is not None:
        candidates_dirs.append(Path(os.fspath(script_file)).resolve().parent)
    candidates_dirs.extend(Path(os.fspath(d)) for d in extra_dirs)
    candidates_dirs.append(Path(LIB_DIR))
    if not name.endswith(".py"):
        candidates_dirs.append(Path(BIN_DIR))
    filenames = [name] if name.endswith(".py") else [f"{name}.py", name]
    seen_dirs: set[Path] = set()
    for directory in candidates_dirs:
        if directory in seen_dirs:
            continue
        seen_dirs.add(directory)
        for fname in filenames:
            cand = directory / fname
            if not cand.is_file():
                continue
            if cand.suffix == ".py":
                spec = importlib.util.spec_from_file_location(mod_name, str(cand))
            else:
                loader = importlib.machinery.SourceFileLoader(mod_name, str(cand))
                spec = importlib.util.spec_from_loader(mod_name, loader)
            if spec is None or spec.loader is None:
                continue
            module = importlib.util.module_from_spec(spec)
            sys.modules[mod_name] = module
            try:
                spec.loader.exec_module(module)
            except BaseException:
                sys.modules.pop(mod_name, None)
                raise
            return module
    raise RuntimeError(f"{name} is not installed")


def ensure_private_dir(path: Union[str, os.PathLike[str]], mode: int = 0o700) -> Path:
    """Create or verify a non-symlink directory owned by geteuid() with mode."""
    p = Path(os.fspath(path))
    if os.path.lexists(p):
        st = os.lstat(p)
        if not stat.S_ISDIR(st.st_mode):
            raise OSError(errno.ENOTDIR, "not a directory", str(p))
        if st.st_uid != os.geteuid():
            raise PermissionError(errno.EPERM, f"directory not owned by uid {os.geteuid()}", str(p))
        if stat.S_IMODE(st.st_mode) != mode:
            os.chmod(p, mode)
    else:
        p.parent.mkdir(parents=True, exist_ok=True)
        os.mkdir(p, mode)
        os.chmod(p, mode)
        _sync_directory(str(p.parent))
    return p


def read_json(path: Union[str, os.PathLike[str]], default: Any = None) -> Any:
    """Read and parse a UTF-8 JSON file, returning default when absent."""
    try:
        with open(path, "r", encoding="utf-8") as fh:
            return json.load(fh)
    except FileNotFoundError:
        return default


def write_json_atomic(
    path: Union[str, os.PathLike[str]],
    obj: Any,
    mode: int = 0o644,
    *,
    locked: bool = True,
    indent: Optional[int] = 2,
    sort_keys: bool = True,
    exclusive: bool = False,
    dir_fd: Optional[int] = None,
    owner: Optional[tuple[int, int]] = None,
) -> bool:
    """Serialize obj as UTF-8 JSON and publish it atomically.

    With locked=True (default), writes through transaction() under TARGET.lock
    and applies mode on newly created files. With locked=False (for callers
    already holding a domain lock), uses atomic_write_bytes(); with dir_fd as
    well, path is a name in that open directory (atomic_write_bytes_at). owner
    (unlocked writes, as atomic_write_bytes) is set before the file is renamed in.
    """
    if locked and (dir_fd is not None or owner is not None):
        raise ValueError("dir_fd and owner apply to unlocked writes: pass locked=False")
    payload = (json.dumps(obj, indent=indent, sort_keys=sort_keys) + "\n").encode("utf-8")
    if dir_fd is not None:
        atomic_write_bytes_at(dir_fd, os.fspath(path), payload, mode, exclusive=exclusive, owner=owner)
        return True
    raw = os.path.abspath(os.fspath(path))
    if not locked or exclusive:
        atomic_write_bytes(raw, payload, mode=mode, exclusive=exclusive, owner=owner)
        return True
    parent = os.path.dirname(raw)
    if parent:
        os.makedirs(parent, mode=0o755, exist_ok=True)
    existed = os.path.lexists(raw)
    changed = transaction(raw, lambda _old: payload)
    if not existed and stat.S_IMODE(os.stat(raw).st_mode) != mode:
        os.chmod(raw, mode)
    return changed


def _emit_nul_pairs(values: Mapping[str, str]) -> None:
    out = sys.stdout.buffer
    for key, value in values.items():
        if "\0" in key or "\0" in value:
            raise ValueError("configuration contains NUL bytes")
        out.write(key.encode("utf-8") + b"\0" + value.encode("utf-8") + b"\0")
    out.flush()


def _cli(argv: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(prog="locachy_config", description="Read or atomically update LOCachy config files.")
    parser.add_argument("--path", default=RC_CONF, help="Target configuration file path (default: /etc/locachy/rc.conf)")
    parser.add_argument("--machine-dir", default=MACHINES_DIR,
                        help="Machine profiles directory for layered reads (default: %(default)s)")
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_get = sub.add_parser("get", help="Read a key value")
    p_get.add_argument("--path", dest="sub_path", default=None)
    p_get.add_argument("--machine-dir", dest="sub_machine_dir", default=None)
    p_get.add_argument("--default", default=None)
    p_get.add_argument("key")

    p_set = sub.add_parser("set", help="Set one or more KEY VALUE pairs atomically under TARGET.lock")
    p_set.add_argument("--path", dest="sub_path", default=None)
    p_set.add_argument("pairs", nargs="+", metavar="KEY VALUE")

    p_unset = sub.add_parser("unset", help="Remove one or more keys atomically under TARGET.lock")
    p_unset.add_argument("--path", dest="sub_path", default=None)
    p_unset.add_argument("keys", nargs="+", metavar="KEY")

    p_parse = sub.add_parser("parse", help="Read a config file under TARGET.lock and emit KEY\\0VALUE\\0")
    p_parse.add_argument("target")

    p_read_rc = sub.add_parser("read-rc", help="Read layered rc.conf and emit KEY\\0VALUE\\0")
    p_read_rc.add_argument("target")
    p_read_rc.add_argument("mdir", nargs="?", default=MACHINES_DIR)

    p_rm = sub.add_parser("remove", help="Remove a config file under TARGET.lock")
    p_rm.add_argument("target")

    args = parser.parse_args(argv)
    target = args.sub_path if getattr(args, "sub_path", None) is not None else args.path

    try:
        if args.cmd == "get":
            mdir = args.sub_machine_dir if args.sub_machine_dir is not None else args.machine_dir
            values = read_rc(target, machine_dir=mdir)
            if args.key in values:
                sys.stdout.write(values[args.key] + "\n")
                return 0
            if args.default is not None:
                sys.stdout.write(args.default + "\n")
                return 0
            return 1
        if args.cmd == "parse":
            seen: list[bytes] = []

            def _read(original):
                if original is not None:
                    seen.append(bytes(original))
                return UNCHANGED

            transaction(args.target, _read)
            _emit_nul_pairs(_parse_conf_text(seen[0].decode("utf-8")) if seen else {})
            return 0
        if args.cmd == "read-rc":
            _emit_nul_pairs(read_rc(args.target, machine_dir=args.mdir))
            return 0
        if args.cmd == "set":
            if len(args.pairs) % 2 != 0:
                parser.error("set requires KEY VALUE pairs")
            changes = [(args.pairs[i], args.pairs[i + 1]) for i in range(0, len(args.pairs), 2)]
            update(target, changes)
            return 0
        if args.cmd == "unset":
            parent = os.path.dirname(os.path.abspath(target))
            if not os.path.isdir(parent):
                return 0
            update(target, [(k, None) for k in args.keys])
            return 0
        if args.cmd == "remove":
            remove(args.target)
            return 0
    except (OSError, ValueError) as exc:
        print(f"locachy_config: {exc}", file=sys.stderr)
        return 1
    return 2


if __name__ == "__main__":
    raise SystemExit(_cli())
