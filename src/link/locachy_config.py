"""Shared, durable configuration transactions for LOCachy.

The lock protocol is intentionally the same as base/rc.c: resolve and open the
stable ``TARGET.lock`` beside the target, flock it, read and validate the target,
transform a complete byte string, write a unique same-directory temporary, fsync
the temporary, replace the target, then fsync the directory; ``remove`` unlinks
under the same lock and fsyncs the directory.  These locks
coordinate LOCachy writers; arbitrary writers that ignore the lock are detected
when possible by the target identity/metadata check but cannot be excluded.
"""
import argparse
import contextlib
import ctypes
from dataclasses import dataclass
import errno
from functools import partial
import gettext
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import sys
import time
from typing import Any, Callable, Iterable, Mapping, Optional, Union

if __name__ == "__main__":  # Direct invocation under -I.
    sys.dont_write_bytecode = True
    sys.path.insert(0, str(Path(__file__).resolve().parent))

RC_CONF = "/etc/locachy/rc.conf"
AUR_PROVIDERS = "/etc/locachy/aur-providers.conf"
APP_CONFIGS = "/etc/locachy/containers"
MACHINES_DIR = "/usr/local/share/locachy/machines"
PACKAGE_MANIFEST = "/etc/locachy/packages"
ANY = object()
UNCHANGED = object()
RAISE_IF_MISSING = object()
_NAME_CHARS = frozenset("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_")
_MACHINE_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,62}$")
_APP_NAME_RE = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9._-]{0,62}$")
_ = gettext.gettext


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
    from locachy_sys import LockSpec, flock_at
    # Keep compatibility with base/rc.c, which normalizes an owned lock.
    with flock_at(None, raw, LockSpec(owners=frozenset({os.geteuid()})), mode=0o600,
                  deadline=time.monotonic() if nonblocking else None) as lock:
        try:
            yield lock.fd
        finally:
            lock.unlock()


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
        with open(fd, "rb", closefd=False) as f:
            data = f.read()
        if b"\0" in data:
            raise ValueError("configuration contains NUL bytes")
        return data, before
    finally:
        os.close(fd)


def _same(a: os.stat_result, b: os.stat_result) -> bool:
    return (a.st_dev, a.st_ino, a.st_mode, a.st_uid, a.st_gid, a.st_size,
            a.st_mtime_ns, a.st_ctime_ns, a.st_nlink) == (b.st_dev, b.st_ino, b.st_mode,
                                                         b.st_uid, b.st_gid, b.st_size,
                                                         b.st_mtime_ns, b.st_ctime_ns, b.st_nlink)


def transaction(path: Union[str, os.PathLike[str]],
                callback: Callable[[Optional[bytes]], Union[bytes, bytearray, memoryview, object]],
                *, mode: int = 0o644, preserve_mode: bool = True, validate_staged=None,
                expected=ANY) -> bool:
    """Run callback under the shared lock and publish its complete bytes.

    callback receives bytes, or None when the target is absent. Return
    UNCHANGED to skip publication. Returns True when published and False when
    unchanged. The callback must not perform I/O that can wait for another
    LOCachy domain or reacquire this configuration lock. Existing mode is
    preserved unless preserve_mode is False; mode is set before publication.
    validate_staged(fd), if supplied, sees a borrowed read-only descriptor of
    the actual staged inode; raising aborts before replacement. An expected
    snapshot of None (absent) or bytes is checked before invoking callback.
    """
    parent, target, lock_path = _target(path)
    with file_lock(lock_path):
        original, before = _snapshot(target)
        if expected is not ANY and original != (None if expected is None else bytes(expected)):
            raise ConflictError(os.fspath(path))
        old_mode = stat.S_IMODE(before.st_mode) if before is not None else None
        result = callback(original)
        if result is UNCHANGED:
            if old_mode is None or preserve_mode or old_mode == mode:
                return False
            result = original
        if result is None or not isinstance(result, (bytes, bytearray, memoryview)):
            raise TypeError("configuration transaction must return bytes or UNCHANGED")
        result = bytes(result)
        if b"\0" in result:
            raise ValueError("configuration contains NUL bytes")
        from locachy_sys import owned_fd
        with owned_fd(os.open(parent, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC | os.O_NOFOLLOW)) as dirfd:
            atomic_write_bytes_at(dirfd, os.path.basename(target), result,
                                  old_mode if preserve_mode and old_mode is not None else mode,
                                  owner=(before.st_uid, before.st_gid) if before is not None else None,
                                  _expected=before, _validate_staged=validate_staged)
        return True


def atomic_write_bytes(path: Union[str, os.PathLike[str]], data: Union[bytes, bytearray, memoryview],
                       mode: int = 0o644, *, dir_fsync: bool = True, exclusive: bool = False,
                       owner: Optional[tuple[int, int]] = None, parent_nofollow: bool = False,
                       dir_sync_ignore=(), parent_mode=0o755, times_ns=None, file_fsync=True) -> None:
    """Replace path with data atomically: atomic_write_bytes_at in its parent
    directory, which is made when missing. Not locked: for files that have a
    single writer under a domain lock, or use transaction() for shared state.
    Symlinks and non-regular targets are refused. exclusive: refuse to replace
    an existing target (FileExistsError). parent_nofollow refuses a symlinked
    final parent as well (not suitable for a pinned /proc/self/fd path).
    times_ns optionally preserves source timestamps on the staged inode.
    """
    raw = os.fspath(path)
    if not os.path.isabs(raw):
        raw = os.path.abspath(raw)
    parent, name = os.path.split(raw)
    os.makedirs(parent, mode=parent_mode, exist_ok=True)
    flags = os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC
    from locachy_sys import owned_fd
    with owned_fd(os.open(parent, flags | (os.O_NOFOLLOW if parent_nofollow else 0))) as dirfd:
        atomic_write_bytes_at(dirfd, name, data, mode, dir_fsync=dir_fsync, exclusive=exclusive, owner=owner,
                              dir_sync_ignore=dir_sync_ignore, times_ns=times_ns, file_fsync=file_fsync)


def atomic_write_bytes_at(dir_fd: int, name: str, data: Union[bytes, bytearray, memoryview],
                          mode: int = 0o644, *, dir_fsync: bool = True, exclusive: bool = False,
                          owner: Optional[tuple[int, int]] = None, _expected: object = ANY,
                          _validate_staged=None, dir_sync_ignore=(), times_ns=None, file_fsync=True) -> None:
    """Replace name in the open directory dir_fd with data atomically: a unique
    temporary made beside it (O_EXCL, no-follow), written and fsynced with owner
    (or the write fails) and mode set, renamed over name, then dir_fd fsynced (dir_fsync).
    Every step is relative to dir_fd, so no path above name is resolved again and
    whoever owns the directory cannot redirect the write. name is one path
    component. Not locked (as atomic_write_bytes). Symlinks and non-regular
    targets are refused. exclusive: refuse to replace an existing target
    (FileExistsError). When neither no-replace rename nor hard links work,
    exclusive creation still avoids overwriting, but is visible while writing.
    """
    if not name or name in (".", "..") or "/" in name:
        raise ValueError(_("not a file name: {name!r}").format(name=name))
    def current():
        try:
            info = os.stat(name, dir_fd=dir_fd, follow_symlinks=False)
        except FileNotFoundError:
            info = None
        if _expected is not ANY and info is not _expected and not (
                isinstance(_expected, os.stat_result) and info is not None and _same(info, _expected)):
            raise ConflictError(name)
        return info

    from locachy_sys import owned_fd, sync_directory, write_all

    data = bytes(data)
    before = current()
    if before is not None and not stat.S_ISREG(before.st_mode):
        raise OSError(errno.EINVAL, "configuration target is not a regular file", name)
    if exclusive and before is not None:
        raise FileExistsError(errno.EEXIST, os.strerror(errno.EEXIST), name)
    for _attempt in range(100):
        temporary = f".{name}.tmp.{os.urandom(6).hex()}"
        try:
            fd = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC,
                         0o600, dir_fd=dir_fd)
            break
        except FileExistsError:
            continue
    else:
        raise FileExistsError(errno.EEXIST, "no free temporary name", name)

    def write(fd):
        write_all(fd, data, err_msg="incomplete write", filename=name)
        if owner is not None:
            os.fchown(fd, *owner)
        os.fchmod(fd, mode)
        if times_ns is not None:
            os.utime(fd, ns=times_ns)
        if file_fsync:
            os.fsync(fd)

    try:
        write(fd)
        if _validate_staged is not None:
            validate_staged(dir_fd, temporary, _validate_staged, expected=os.fstat(fd))
        os.close(fd)
        fd = -1
        if exclusive:
            unsupported = (errno.EINVAL, errno.EOPNOTSUPP, errno.ENOSYS)
            try:
                _renameat2(temporary, name, 1, dir_fd)  # RENAME_NOREPLACE
            except OSError as exc:
                if exc.errno not in unsupported:
                    raise
                try:
                    os.link(temporary, name, src_dir_fd=dir_fd, dst_dir_fd=dir_fd, follow_symlinks=False)
                except OSError as exc:
                    if exc.errno not in (*unsupported, errno.EPERM):
                        raise
                    out = os.open(name, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC,
                                  0o600, dir_fd=dir_fd)
                    complete = False
                    try:
                        with owned_fd(out):
                            try:
                                write(out)
                                complete = True
                            finally:
                                if not complete:
                                    os.unlink(name, dir_fd=dir_fd)  # Do not upload a partial file on close.
                    except OSError:
                        if complete:  # The write finished, but close failed.
                            os.unlink(name, dir_fd=dir_fd)
                        raise
                os.unlink(temporary, dir_fd=dir_fd)
        else:
            if _expected is not ANY:
                current()
            os.replace(temporary, name, src_dir_fd=dir_fd, dst_dir_fd=dir_fd)
        temporary = ""
        if dir_fsync:
            sync_directory(dir_fd, ignore_errno=dir_sync_ignore)
    except BaseException:
        if fd >= 0:
            os.close(fd)
        if temporary:
            with contextlib.suppress(FileNotFoundError):
                os.unlink(temporary, dir_fd=dir_fd)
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
    return transaction(raw, lambda old: UNCHANGED if old == payload else payload, mode=mode, preserve_mode=False)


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
    add, remove_names = list(add), list(remove)
    parent = os.path.dirname(raw)
    if not os.path.isdir(parent):
        if not (create or add):
            return False
        os.makedirs(parent, mode=0o755, exist_ok=True)
    return transaction(raw, lambda original: (
        UNCHANGED if (text := None if original is None else original.decode("utf-8", errors="replace")) is None
        and not (create or (add and transform is None))
        else (UNCHANGED if (new := transform(text) if transform is not None
                            else edit_manifest_text(text, add=add, remove=remove_names, header=header)) is None
              or new == text else new.encode("utf-8"))))


def sha256_file(path: Union[str, os.PathLike[str]]) -> str:
    """Streaming SHA-256 hex digest of a file."""
    with open(path, "rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def valid_app_name(name: str) -> bool:
    """A container/app configuration name: [A-Za-z0-9._-], at most 63
    characters, not starting with '.' or '-', not a 'window-' name."""
    return bool(isinstance(name, str) and _APP_NAME_RE.fullmatch(name) and not name.startswith("window-"))


def _name(name: str) -> bytes:
    if not name or any(c not in _NAME_CHARS for c in name):
        raise ValueError("invalid configuration name")
    return name.encode("ascii")


def _changes(changes: Union[Mapping[str, Optional[Union[str, bytes]]], Iterable[tuple[str, Optional[Union[str, bytes]]]]],
             *, plain=False):
    items = changes.items() if isinstance(changes, Mapping) else changes
    out = {}
    for name, value in items:
        if plain and (not name or any(c in name for c in "=\r\n\0")):
            raise ValueError("invalid key-value name")
        key = name.encode("utf-8") if plain else _name(name)
        if key in out:
            raise ValueError("duplicate configuration name")
        if value is not None:
            value = value if isinstance(value, bytes) else value.encode("utf-8")
            if any(c in value for c in (b"\r", b"\n", b"\0")) or (b'"' in value and not plain):
                raise ValueError("configuration value contains quote or newline")
        out[key] = value
    return out


def _rewrite_lines(original: Optional[bytes], changes, *, plain=False, ensure_newline=False) -> bytes:
    """Replace the first occurrence, discard duplicates, append new keys."""
    pattern, quote = (rb"([^#=][^=]*)=", b"") if plain else (rb"[ \t]*([A-Za-z0-9_]+)=", b'"')
    pending = changes.copy()
    out = bytearray()
    parts = (original or b"").split(b"\n")
    for index, part in enumerate(parts):
        last = index == len(parts) - 1
        if last and not part:
            break
        match = re.match(pattern, part.removesuffix(b"\r"))
        key = match[1] if match else None
        if key not in changes:
            out.extend(part if last else part + b"\n")
        elif (value := pending.pop(key, None)) is not None:
            out.extend(key + b"=" + quote + value + quote + b"\n")
    for key, value in pending.items():
        if value is not None:
            if out and not out.endswith(b"\n"):
                out.extend(b"\n")
            out.extend(key + b"=" + quote + value + quote + b"\n")
    if ensure_newline and out and not out.endswith(b"\n"):
        out.extend(b"\n")
    return bytes(out)


def edit_conf_bytes(original: Optional[bytes], changes) -> bytes:
    """Edit only the named keys; preserve unrelated lines byte for byte."""
    return _rewrite_lines(original, _changes(changes))


def update(path: Union[str, os.PathLike[str]], changes, expected=ANY, *, mode=0o644, preserve_mode=True,
           plain=False) -> bool:
    """Set NAME="VALUE" lines, or with plain KEY=VALUE ones, and remove those whose value is None, atomically
    under TARGET.lock. A file with values gets its directory made."""
    normalized = _changes(changes, plain=plain)
    has_values = any(v is not None for v in normalized.values())
    parent = os.path.dirname(os.path.abspath(os.fspath(path)))
    if not os.path.isdir(parent):
        if not has_values:
            return False
        os.makedirs(parent, mode=0o755, exist_ok=True)
    return transaction(path, lambda original: _rewrite_lines(original, normalized, plain=plain, ensure_newline=not plain)
                       if original is not None or has_values else UNCHANGED,
                       mode=mode, preserve_mode=preserve_mode, expected=expected)


def compare_exchange(path: Union[str, os.PathLike[str]], expected, replacement: Union[bytes, bytearray, memoryview]) -> bool:
    return transaction(path, lambda _old: replacement, expected=expected)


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
    with file_lock(lock_path):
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
        try:
            now = os.lstat(target)
        except FileNotFoundError:
            raise ConflictError(target)
        if not _same(now, before):
            raise ConflictError(target)
        os.unlink(target)
        from locachy_sys import sync_directory
        sync_directory(parent, nofollow=True)
        return True


def parse_conf_text(text: str) -> dict[str, str]:
    """Parse NAME="VALUE" / NAME=VALUE lines matching base/rc.c conf_read semantics."""
    values: dict[str, str] = {}
    for raw in text.split("\n"):
        s = raw.split("\r", 1)[0].lstrip(" \t")
        if not s or s.startswith("#"):
            continue
        pos, n = 0, len(s)
        while pos < n and s[pos] in _NAME_CHARS:
            pos += 1
        if pos == 0 or pos >= n or s[pos] != "=":
            continue
        name, val_part = s[:pos], s[pos + 1:]
        if val_part.startswith('"'):
            close = val_part.find('"', 1)
            if close < 0:
                continue
            value, rest = val_part[1:close], val_part[close + 1:].lstrip(" \t")
        else:
            end = next((i for i, ch in enumerate(val_part) if ch in " \t#"), len(val_part))
            value, rest = val_part[:end], val_part[end:].lstrip(" \t")
        if not rest or rest.startswith("#"):
            values[name] = value
    return values


def read_conf_file(path: Union[str, os.PathLike[str]], *, missing_ok=True) -> dict[str, str]:
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as f:
            return parse_conf_text(f.read())
    except FileNotFoundError:
        if not missing_ok:
            raise
        return {}


def parse_kv_text(text: str) -> dict[str, str]:
    """Parse plain KEY=VALUE lines matching base/rc.c conf_kv_read semantics."""
    lines = text.replace("\r\n", "\n").replace("\r", "\n").split("\n")
    keys = (line.partition("=") for line in lines if not line.startswith("#"))
    return {key: value for key, sep, value in keys if key and sep}


def read_kv_file(path: Union[str, os.PathLike[str]]) -> dict[str, str]:
    try:
        return parse_kv_text(Path(path).read_text(encoding="utf-8", errors="replace"))
    except FileNotFoundError:
        return {}


PROFILE_ONLY = ("description", "brand", "arch", "board", "machine")  # about the profile itself; base/rc.c has the same


def read_rc(
    path: Union[str, os.PathLike[str]] = RC_CONF,
    *,
    machine_dir: Optional[Union[str, os.PathLike[str]]] = MACHINES_DIR,
    missing_ok=True,
) -> dict[str, str]:
    """Read NAME="VALUE" config entries layered over the machine profile.

    When the config selects a valid machine= profile, entries from
    <machine_dir>/<machine>.conf (excluding PROFILE_ONLY) come first and
    every entry in path overrides them, an explicit key="" included: the same
    replay order as base/rc.c rc_read. machine_dir=None reads path alone;
    missing_ok=False requires the primary config, not the optional profile.
    """
    rc_values = read_conf_file(path, missing_ok=missing_ok)
    if machine_dir is None:
        return rc_values
    mach = rc_values.get("machine", "")
    if not mach or ".." in mach or not _MACHINE_RE.fullmatch(mach):
        return rc_values
    mpath = os.path.join(os.fspath(machine_dir), f"{mach}.conf")
    merged = {
        k: v for k, v in read_conf_file(mpath).items()
        if k not in PROFILE_ONLY
    }
    merged.update(rc_values)
    return merged


def ensure_private_dir(path, mode=0o700, *, forbidden_mode=None, err_cls=None) -> Path:
    """Compatibility for the previous release's private directory policy."""
    from locachy_sys import open_checked_dir, owned_fd, sync_directory
    path = Path(path)
    owner = os.geteuid()
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        with owned_fd(open_checked_dir(path.parent, owner=None, forbidden_mode=0)) as parent:
            try:
                fd = open_checked_dir(path.name, dir_fd=parent, owner=owner, forbidden_mode=0, create_mode=mode, new=True)
                created = True
            except FileExistsError:
                fd = open_checked_dir(path.name, dir_fd=parent, owner=owner, forbidden_mode=forbidden_mode or 0)
                created = False
            with owned_fd(fd):
                if (created or forbidden_mode is None) and stat.S_IMODE(os.fstat(fd).st_mode) != mode:
                    os.fchmod(fd, mode)
                if created:
                    sync_directory(parent)
    except OSError as exc:
        if err_cls is None:
            raise
        raise err_cls(str(exc)) from exc
    return path


def _renameat2(left, right, flags, dir_fd=-100):  # AT_FDCWD
    rename = getattr(ctypes.CDLL(None, use_errno=True), "renameat2", None)
    if rename is None:
        raise OSError(errno.ENOSYS, os.strerror(errno.ENOSYS))
    if rename(dir_fd, os.fsencode(left), dir_fd, os.fsencode(right), flags) != 0:
        error = ctypes.get_errno()
        raise OSError(error, os.strerror(error), left, None, right)


def exchange_paths(left, right) -> None:
    """Swap two existing paths atomically; the caller owns locking and fsync."""
    try:
        _renameat2(left, right, 2)  # RENAME_EXCHANGE
    except OSError as exc:
        if exc.errno == errno.ENOSYS and exc.filename is None:
            raise RuntimeError("atomic path exchange requires renameat2") from exc
        raise


@dataclass(frozen=True)
class RecordPolicy:
    max_bytes: int
    owners: frozenset[int] | None = None
    forbidden_mode: int = 0
    single_link: bool = True


@contextlib.contextmanager
def _open_record_at(dirfd, name, policy):
    name = os.fsdecode(name)
    if dirfd is not None and (name in ("", ".", "..") or "/" in name):
        raise ValueError(_("not a file name: {name!r}").format(name=name))
    fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC, dir_fd=dirfd)
    try:
        info = os.fstat(fd)
        if (not stat.S_ISREG(info.st_mode) or (policy.single_link and info.st_nlink != 1)
                or (policy.owners is not None and info.st_uid not in policy.owners)
                or info.st_mode & policy.forbidden_mode):
            raise OSError(errno.EINVAL, _("unsafe record file"), name)
        if info.st_size > policy.max_bytes:
            raise ValueError(_("record exceeds {limit} bytes: {name}").format(limit=policy.max_bytes, name=name))
        yield fd, info
    finally:
        os.close(fd)


DEFAULT_RECORD_POLICY = RecordPolicy(1 << 20)


def read_record_bytes(path, *, policy=DEFAULT_RECORD_POLICY, default=RAISE_IF_MISSING, dir_fd=None, expected=None):
    """Read bounded record bytes without following the leaf. Only absence uses default."""
    with contextlib.ExitStack() as stack:
        try:
            fd, before = stack.enter_context(_open_record_at(dir_fd, path, policy))
        except FileNotFoundError:
            if expected is not None:
                raise ConflictError(path) from None
            if default is RAISE_IF_MISSING:
                raise
            return default
        if expected is not None and not _same(before, expected):
            raise ConflictError(path)
        with open(fd, "rb", closefd=False) as stream:
            data = stream.read(policy.max_bytes + 1)
    if len(data) > policy.max_bytes:
        raise ValueError(_("record exceeds {limit} bytes: {name}").format(limit=policy.max_bytes, name=path))
    return data


def read_json_record(path, *, policy=DEFAULT_RECORD_POLICY, err_cls=None,
                     default=RAISE_IF_MISSING, dir_fd=None, object_pairs_hook=None, expected=None, expect_dict=False):
    """Read a bounded no-follow JSON record, optionally matching a prior stat. Only absence uses default."""
    absent = object()
    try:
        data = read_record_bytes(path, policy=policy, dir_fd=dir_fd, expected=expected,
                                 default=RAISE_IF_MISSING if default is RAISE_IF_MISSING else absent)
        if data is absent:
            return default
        obj = json.loads(data.decode("utf-8"), object_pairs_hook=object_pairs_hook)
        if expect_dict and not isinstance(obj, dict):
            raise ValueError(_("not a JSON object: {path}").format(path=path))
        return obj
    except (OSError, ValueError, RecursionError) as exc:
        if err_cls is None:
            raise
        raise err_cls(_("cannot read {path}: {error}").format(path=path, error=exc)) from exc


def validate_staged(dirfd, name, validator, *, expected=None, policy=None):
    """Validate a pinned-directory artifact through a borrowed read-only fd.

    Reject a replaced name or changed metadata before returning. The caller
    must keep the staging directory protected through the eventual rename.
    """
    with _open_record_at(dirfd, name, policy or RecordPolicy(sys.maxsize)) as (fd, before):
        if expected is not None and not _same(before, expected):
            raise ConflictError(name)
        result = validator(fd)
        after = os.stat(name, dir_fd=dirfd, follow_symlinks=False)
        if not _same(before, after):
            raise ConflictError(name)
        return result


def _read_json_file(path, default=None):
    """Ordinary JSON files may be symlinks; use read_json_record for trusted state."""
    try:
        with open(path, "r", encoding="utf-8") as fh:
            return json.load(fh)
    except FileNotFoundError:
        if default is RAISE_IF_MISSING:
            raise
        return default


read_json = _read_json_file


def json_bytes(obj, *, indent=2, sort_keys=True, compact=False, newline=True):
    """Encode JSON consistently for atomic records and their fingerprints."""
    return (json.dumps(obj, indent=indent, sort_keys=sort_keys, separators=(",", ":") if compact else None)
            + ("\n" if newline else "")).encode("utf-8")


def _write_json(path, obj, mode=0o644, *, locked=True, indent=2, sort_keys=True, compact=False,
                exclusive=False, parent_nofollow=False, dir_fd=None, owner=None, dir_sync_ignore=(),
                expected=ANY, parent_mode=0o755, err_cls=None) -> bool:
    """Serialize obj as UTF-8 JSON and publish it atomically.

    With locked=True (default), writes through transaction() under TARGET.lock
    and applies mode on newly created files. With locked=False (for callers
    already holding a domain lock), uses atomic_write_bytes(); with dir_fd as
    well, path is a name in that open directory (atomic_write_bytes_at). owner
    (unlocked writes, as atomic_write_bytes) is set before the file is renamed in.
    With a dir_fd and non-exclusive write, expected may be the prior stat
    (or None for absence), checked before preparing and publishing the replacement.
    """
    try:
        if expected is not ANY and (dir_fd is None or exclusive):
            raise ValueError("expected requires a non-exclusive dir_fd write")
        if locked and (dir_fd is not None or owner is not None):
            raise ValueError("dir_fd and owner apply to unlocked writes: pass locked=False")
        if parent_nofollow and (dir_fd is not None or (locked and not exclusive)):
            raise ValueError("parent_nofollow applies to unlocked writes by path")
        if locked and not exclusive and dir_sync_ignore:
            raise ValueError(_("ignoring directory sync errors requires an unlocked write"))
        payload = json_bytes(obj, indent=indent, sort_keys=sort_keys, compact=compact)
        if dir_fd is not None:
            atomic_write_bytes_at(dir_fd, os.fspath(path), payload, mode, exclusive=exclusive, owner=owner,
                                  _expected=expected, dir_sync_ignore=dir_sync_ignore)
        else:
            raw = os.path.abspath(os.fspath(path))
            if locked and not exclusive:
                os.makedirs(os.path.dirname(raw), mode=parent_mode, exist_ok=True)
                return transaction(raw, lambda _old: payload, mode=mode)
            atomic_write_bytes(raw, payload, mode=mode, exclusive=exclusive, owner=owner,
                               parent_nofollow=parent_nofollow, dir_sync_ignore=dir_sync_ignore, parent_mode=parent_mode)
        return True
    except (OSError, TypeError, ValueError, RecursionError) as exc:
        if err_cls is None:
            raise
        raise err_cls(_("cannot write {path}: {error}").format(path=path, error=exc)) from exc


write_json_atomic = _write_json
write_json_record = partial(_write_json, mode=0o600)


def _cli(argv: Optional[list[str]] = None) -> int:
    argv = sys.argv[1:] if argv is None else argv
    # Compatibility for earlier tools until make.sh runs: --path FILE set [--] KEY VALUE..., get --path FILE OPTIONS KEY
    if argv[:1] == ["--path"] and argv[2:3] == ["set"]:
        pairs = argv[4:] if argv[3:4] == ["--"] else argv[3:]
        argv = ["change", argv[1], *map("=".join, zip(pairs[0::2], pairs[1::2], strict=True))]
    elif argv[:2] == ["get", "--path"]:
        argv = ["get", argv[2], argv[-1]]
    parser = argparse.ArgumentParser(prog="locachy_config", description="Read or atomically update LOCachy config files.")
    sub = parser.add_subparsers(dest="cmd", required=True)
    for name, help_text, arg_defs in (
        ("get", "Print KEY's value in the file alone, empty when it has none", (("key", {}),)),
        ("change", "Set KEY=VALUE or remove KEY in one transaction", (("edits", {"nargs": "+", "metavar": "KEY[=VALUE]"}),)),
        ("parse", "Read a config file under TARGET.lock and emit KEY\\0VALUE\\0", ()),
        ("read-rc", "Read layered rc.conf and emit KEY\\0VALUE\\0",
            (("mdir", {"nargs": "?", "default": MACHINES_DIR}), ("--lines", {"nargs": "+", "metavar": "KEY"}))),
        ("remove", "Remove a config file under TARGET.lock", ()),
    ):
        p = sub.add_parser(name, help=help_text)
        p.add_argument("target")
        for flag, kw in arg_defs:
            p.add_argument(flag, **kw)

    args = parser.parse_args(argv)
    try:
        if args.cmd == "get":
            print(read_conf_file(args.target).get(args.key, ""))
        elif args.cmd == "change":
            update(os.path.abspath(args.target),
                   [tuple(e.split("=", 1)) if "=" in e else (e, None) for e in args.edits])
        elif args.cmd == "remove":
            remove(args.target)
        else:
            if args.cmd == "parse":
                seen: list[bytes] = []
                transaction(args.target, lambda orig: (seen.append(bytes(orig)) if orig is not None else None) and UNCHANGED or UNCHANGED)
                values = parse_conf_text(seen[0].decode("utf-8")) if seen else {}
            else:
                values = read_rc(args.target, machine_dir=args.mdir)
                if args.lines:
                    for key in args.lines:
                        _name(key)
                        value = values.get(key, "")
                        if "\0" in value:
                            raise ValueError("configuration contains NUL bytes")
                        print(f"{key}={value}")
                    return 0
            out = sys.stdout.buffer
            for key, value in values.items():
                if "\0" in key or "\0" in value:
                    raise ValueError("configuration contains NUL bytes")
                out.write(key.encode("utf-8") + b"\0" + value.encode("utf-8") + b"\0")
            out.flush()
        return 0
    except (OSError, ValueError) as exc:
        print(f"locachy_config: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(_cli())
