#!/usr/bin/env python3
"""Shared native multi-disk storage volume library for LOCachy.

Manages secondary internal disks (NVMe, SATA, SAS, VirtIO, etc.) and multi-disk
Btrfs arrays without relying on volatile kernel device paths (/dev/nvmeXn1 or
/dev/sdX). Every volume member is tracked in /etc/locachy/volumes.json by
GPT PARTUUID and LUKS2/filesystem UUID, mounted under /srv/storage/<name>, and
optionally bind-projected into ~/Drives/<name> depending on its role:

  - data:    desktop & system data (/srv/storage/<name> + ~/Drives/<name>);
             refused by locachy-compute --volume and compute_storage.
  - compute: compute-only storage (/srv/storage/<name> only, never projected
             into ~/Drives); allowed for locachy-compute.
  - shared:  dual access (/srv/storage/<name> + ~/Drives/<name>) and allowed
             for locachy-compute.
"""
from __future__ import annotations

from collections.abc import Iterable
from contextlib import contextmanager, nullcontext, suppress
from functools import partial
from itertools import count
import ctypes
import errno
import gettext
import os
from pathlib import Path
import re
import secrets
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import time
from typing import Any

sys.dont_write_bytecode = True
# Its sibling helper modules (link/locachy_*.py) first, wherever this module was loaded from.
if os.path.dirname(os.path.realpath(__file__)) not in sys.path:
    sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
import locachy_config  # noqa: E402
import locachy_sys as lsys  # noqa: E402

_ = gettext.gettext

SCHEMA_VERSION = 1
VOLUMES_MAX_BYTES = 256 * 1024

DEFAULT_VOLUMES_FILE = "/etc/locachy/volumes.json"
DEFAULT_KEYS_DIR = "/etc/locachy/keys"
DEFAULT_STORAGE_ROOT = "/srv/storage"
DEFAULT_RC_CONF = "/etc/locachy/rc.conf"
DEFAULT_COMPUTE_BASE = "/var/lib/locachy/compute"
_VOLUME_PODMAN_SUBDIR = Path("locachy-compute/podman")
DEFAULT_WINMAINT_STATE = "/var/lib/locachy/winmaint/state.json"
DEFAULT_DRIVES_DISKS = "/run/locachy/drives-disks"
DEFAULT_DRIVES_BIN = "/usr/local/lib/locachy/drives"
DEFAULT_USER_UID = lsys.PRIMARY_UID

SKIP_BLOCK_PREFIXES = ("loop", "ram", "zram", "sr")
_NON_TARGET_PREFIXES = (*SKIP_BLOCK_PREFIXES, "fd", "dm-", "md")

SYS_BLOCK_DIR = "/sys/class/block"
SYS_DEV_BLOCK = "/sys/dev/block"
SYS_BTRFS_DIR = "/sys/fs/btrfs"
ARCHISO_DIR = Path("/run/archiso")
MEDIUM_DISK = ARCHISO_DIR / "medium-disk"
SYS_DM_MISC_DEV = "/sys/class/misc/device-mapper/dev"
DEV_DIR = "/dev"
DEV_MAPPER_DIR = "/dev/mapper"
RUN_CRYPTSETUP_DIR = "/run/cryptsetup"

# Maintenance Windows (locachy-winmaint): the GPT names of its partitions (it finds
# its triplet by them), and the reason a disk holding them is never formatted.
WINMAINT_PART_LABELS = ("LOCACHY_WIN_ESP", "LOCACHY_WIN_MSR", "LOCACHY_WIN_C")
WINMAINT_REASON = "Maintenance Windows"
# A disk with any other mount, active swap, or a holder (LVM, md, dm-crypt,
# any non-partition child) on it is in use: never formatted, though not a
# system disk.
IN_USE_PREFIX = "in use: "

VOLUME_NAME_RE = re.compile(r"^[a-z0-9][a-z0-9._-]{0,31}$")
UUID_RE = re.compile(r"^[0-9A-Za-z-]{4,64}$")

VALID_TOPOLOGIES = ("single", "btrfs-array")
VALID_FS = ("ext4", "btrfs", "xfs", "ntfs", "exfat", "vfat")
NON_POSIX_COMPUTE_FS = frozenset(("vfat", "msdos", "exfat", "ntfs", "ntfs3", "fuseblk"))
VALID_FORMAT_FS = ("ext4", "btrfs")
VALID_RAIDS = ("single", "raid0", "raid1", "raid10")
VALID_ROLES = ("data", "shared", "compute")
VALID_ENCRYPT = ("none", "luks")
VALID_MODES = ("format", "attach", "array")

# GPT partition type GUID for Linux filesystem data.
GPT_TYPE_LINUX_DATA = "0FC63DAF-8483-4772-8E79-3D69D8477DE4"
GPT_ENTRY_BYTES = 16384          # 128 entries x 128 bytes
PART_ALIGN_BYTES = 1048576       # 1 MiB partition alignment
MIN_VOLUME_BYTES = 1073741824    # a volume keeps at least 1 GiB

# Linux mount(2) flags.
MS_RDONLY = 1
MS_NOSUID = 2
MS_NODEV = 4
MS_NOEXEC = 8
MS_REMOUNT = 32
MS_NOSYMFOLLOW = 256
MS_NOATIME = 1024
MS_NODIRATIME = 2048
MS_BIND = 4096
MS_REC = 16384
MS_PRIVATE = 1 << 18
MS_SHARED = 1 << 20
MS_RELATIME = 1 << 21
MS_STRICTATIME = 1 << 24
UMOUNT_NOFOLLOW = 8
# open_tree(2), mount_setattr(2) and move_mount(2).
AT_FDCWD = -100
OPEN_TREE_CLONE = 1
AT_EMPTY_PATH = 0x1000
MOUNT_ATTR_NOSUID = 2
MOUNT_ATTR_NODEV = 4
MOVE_MOUNT_BY_FDS = 0x4 | 0x40


class StorageError(RuntimeError):
    """Raised on invalid storage configuration, policy violation, or OS failure."""


class MissingMembersError(StorageError):
    """Raised when one or more backing member devices are absent during mount."""


def _test_env(var: str) -> str:
    """Return test-seam env var value, ignored when running on the real LOCachy host root."""
    return "" if lsys.is_host_init_root() else os.environ.get(var, "").strip()


_abs_env = partial(lsys.env_path, must_be_abs=True, err_cls=StorageError)


def mountinfo_entries(path=None, *, strict=False) -> list[dict[str, Any]]:
    return lsys.mountinfo_entries(path, strict=strict, env_var=None if lsys.is_host_init_root() else "LOCACHY_STORAGE_MOUNTINFO", err_cls=StorageError)


def mountinfo_for(path, *, exact=False, mountinfo=None, strict=False, resolve=True) -> dict[str, Any] | None:
    return lsys.mountinfo_for(path, exact=exact, mountinfo=mountinfo, strict=strict, resolve=resolve,
                              env_var=None if lsys.is_host_init_root() else "LOCACHY_STORAGE_MOUNTINFO", err_cls=StorageError)


flatten_blockdevices = lsys.flatten_blockdevices
_run = partial(lsys.capture_tool, err_cls=StorageError)


def _resolved_path(root: str | os.PathLike[str] | None = None, default: str = "", *, env_vars: tuple[str, ...] = ()) -> Path:
    if root is not None:
        target = Path(root)
        if not target.is_absolute():
            raise StorageError(f"target root must be an absolute path: {root!r}")
        if target != Path("/"):
            return target / default.lstrip("/")
    for var in env_vars:
        if os.environ.get(var, "").strip():
            return _abs_env(var, default)
    return Path(default)


storage_root_path = partial(_resolved_path, default=DEFAULT_STORAGE_ROOT, env_vars=("LOCACHY_STORAGE_ROOT",))
rc_conf_path = partial(_resolved_path, default=DEFAULT_RC_CONF, env_vars=("LOCACHY_STORAGE_RC", "LOCACHY_RC_CONF"))
_volumes_path = partial(_resolved_path, default=DEFAULT_VOLUMES_FILE, env_vars=("LOCACHY_VOLUMES_FILE",))


def winmaint_part_uuids(root: str | os.PathLike[str] | None = None, *, strict: bool = True) -> set[str]:
    """Read recorded PARTUUIDs; only an absent claim is silently empty."""
    path = _resolved_path(root, DEFAULT_WINMAINT_STATE)
    try:
        state = locachy_config.read_json_record(path, default={})
        parts = state.get("partitions")
        if parts is None:
            return set()
        return {str(p["part_guid"]).lower() for p in parts.values() if isinstance(p, dict) and p.get("part_guid")}
    except (OSError, ValueError, AttributeError) as exc:
        msg = f"cannot read Maintenance Windows claims {path}: {exc}"
        if strict:
            raise StorageError(msg) from exc
        print(f"locachy-storage: warning: {msg}", file=sys.stderr)
        return set()


def is_winmaint_partition(node: dict[str, Any], recorded: set[str] | frozenset[str] = frozenset()) -> bool:
    """A partition of Maintenance Windows: by its GPT name, or by a PARTUUID recorded in state.json."""
    if node.get("type") != "part":
        return False
    return (str(node.get("partlabel") or "") in WINMAINT_PART_LABELS
            or str(node.get("partuuid") or "").lower() in recorded)


def holds_winmaint_partition(node, *, recorded=frozenset()):
    return any(is_winmaint_partition(item, recorded) for item in flatten_blockdevices([node]))


def _drives_path(name: str | None = None, *, required: bool = False) -> Path | None:
    """~/Drives (or ~/Drives/NAME); returns None if the user has no home unless required."""
    if env_val := os.environ.get("LOCACHY_DRIVES_DIR", "").strip():
        top = _abs_env("LOCACHY_DRIVES_DIR", env_val)
    else:
        top = None
        with suppress(KeyError):
            if home := lsys.primary_user(DEFAULT_USER_UID).pw_dir:
                top = Path(home) / "Drives"
        if top is None:
            if required:
                raise StorageError(f"cannot determine primary user home directory (uid {DEFAULT_USER_UID})")
            return None
    return top if name is None else top / name


def _primary_user_uid_gid() -> tuple[int, int]:
    try:
        pw = lsys.primary_user(DEFAULT_USER_UID)
        return pw.pw_uid, pw.pw_gid
    except KeyError:
        return DEFAULT_USER_UID, DEFAULT_USER_UID


def _lock_volumes(root=None):
    if lsys.is_host_init_root() and os.readlink("/proc/self/ns/mnt") != os.readlink("/proc/1/ns/mnt"):
        # A terminal's shell has mounts of its own: a change is made in the host's.
        cwd = os.getcwd()
        with lsys.owned_fd(os.open("/proc/1/ns/mnt", os.O_RDONLY | os.O_CLOEXEC)) as host:
            os.setns(host, os.CLONE_NEWNS)
        os.chdir(cwd)
    # Keep the original lock name so older volume tools serialize with us.
    vfile = _volumes_path(root)
    return locachy_config.file_lock(vfile.with_name(f".{vfile.name}.lock"))


def _write_keyfile(path: Path, key_bytes: bytes) -> None:
    try:
        locachy_config.ensure_private_dir(path.parent)
    except OSError as exc:
        if exc.errno == errno.ENOTDIR:
            raise StorageError(f"keys path is not a directory: {path.parent}") from exc
        raise
    if os.path.lexists(path) and (path.is_symlink() or path.read_bytes() != key_bytes):
        # Kept by "remove", it can be the only key to the data of an earlier volume of this name.
        kept = next(p for n in count(1) if not os.path.lexists(p := path.with_name(f"{path.name}.{n}")))
        os.rename(path, kept)
        print(f"locachy-storage: kept the earlier key of this name as {kept}", file=sys.stderr)
    locachy_config.atomic_write_bytes(path, key_bytes, mode=0o600, dir_sync_ignore=(errno.EINVAL, errno.EROFS))


# ---- Schema validation & config I/O ----

def validate_volume_name(name: str) -> str:
    if not isinstance(name, str) or not VOLUME_NAME_RE.fullmatch(name):
        raise StorageError(f"invalid volume name {name!r}: must match ^[a-z0-9][a-z0-9._-]{{0,31}}$")
    return name


def validate_role(role: str) -> str:
    if role not in VALID_ROLES:
        raise StorageError(f"invalid role {role!r}; expected one of {', '.join(VALID_ROLES)}")
    return role


def validate_volume_entry(vol: dict[str, Any]) -> dict[str, Any]:
    if not isinstance(vol, dict):
        raise StorageError("volume entry must be a JSON object")
    name = validate_volume_name(str(vol.get("name", "")))
    topology, fs, raid = str(vol.get("topology", "")), str(vol.get("fs", "")), str(vol.get("raid", "") or "")
    if topology not in VALID_TOPOLOGIES:
        raise StorageError(_("volume {name!r}: invalid topology {topology!r}").format(name=name, topology=topology))
    if topology == "single" and raid:
        raise StorageError(f"volume {name!r}: single topology must have empty raid field, got {raid!r}")
    role, encrypt = str(vol.get("role", "")), str(vol.get("encrypt", "none"))
    auto_mount = vol.get("auto_mount", True)
    if not isinstance(auto_mount, bool):
        raise StorageError(f"volume {name!r}: auto_mount must be a boolean")
    fs_uuid = vol.get("fs_uuid", "")
    if not isinstance(fs_uuid, str) or (fs_uuid and not UUID_RE.fullmatch(fs_uuid)):
        raise StorageError(f"volume {name!r}: invalid fs_uuid {fs_uuid!r}")
    members = vol.get("members")
    if not isinstance(members, list) or not members:
        raise StorageError(f"volume {name!r}: members must be a non-empty list")
    _volume_layout("array" if topology == "btrfs-array" else "attach", fs, raid, role, encrypt, len(members))

    clean_members: list[dict[str, str]] = []
    seen_uuids: dict[str, set[str]] = {"part_uuid": set(), "luks_uuid": set()}
    seen_mappers: set[str] = set()
    for idx, mem in enumerate(members):
        if not isinstance(mem, dict):
            raise StorageError(f"volume {name!r}: member {idx} must be a JSON object")
        uuids = {k: mem.get(k, "") for k in ("part_uuid", "luks_uuid")}
        mapper, keyfile = str(mem.get("mapper", "") or ""), str(mem.get("keyfile", "") or "")
        for key, value in uuids.items():
            if not isinstance(value, str) or (value and not UUID_RE.fullmatch(value)):
                raise StorageError(_("volume {name!r}: member {idx} has invalid {key} {value!r}").format(name=name, idx=idx, key=key, value=value))
        if not any(uuids.values()) and not fs_uuid:
            raise StorageError(f"volume {name!r}: member {idx} must identify a device via part_uuid, luks_uuid, or volume fs_uuid")
        if encrypt == "luks":
            if not any(uuids.values()):
                raise StorageError(f"volume {name!r}: LUKS member {idx} requires luks_uuid or part_uuid")
            if not mapper or "/" in mapper or ".." in mapper:
                raise StorageError(f"volume {name!r}: LUKS member {idx} has invalid mapper name {mapper!r}")
            if keyfile and not os.path.isabs(keyfile):
                raise StorageError(f"volume {name!r}: LUKS member {idx} keyfile must be absolute: {keyfile!r}")
            if mapper in seen_mappers:
                raise StorageError(f"volume {name!r}: duplicate mapper name {mapper!r}")
            seen_mappers.add(mapper)
        for key, value in uuids.items():
            if value:
                if value.lower() in seen_uuids[key]:
                    raise StorageError(_("volume {name!r}: duplicate member {key} {value!r}").format(name=name, key=key, value=value))
                seen_uuids[key].add(value.lower())
        clean_members.append(dict(uuids, mapper=mapper, keyfile=keyfile))

    mount_options = str(vol.get("mount_options", "") or "")
    if any(ch in mount_options for ch in ("\n", "\r", "\x00")):
        raise StorageError(f"volume {name!r}: invalid characters in mount_options")
    _validated_extra_mount_options(mount_options)
    return {
        "name": name, "topology": topology, "fs": fs, "raid": raid, "role": role,
        "encrypt": encrypt, "auto_mount": auto_mount, "fs_uuid": fs_uuid,
        "members": clean_members, "mount_options": mount_options,
        "created_at": str(vol.get("created_at", "") or lsys.utc_now()),
    }


def _validate_config(data: dict[str, Any]) -> dict[str, Any]:
    if not isinstance(data, dict):
        raise StorageError("volumes config must be a JSON object")
    schema = data.get("schema")
    if type(schema) is not int or schema != SCHEMA_VERSION:
        raise StorageError(f"unsupported volumes.json schema: {schema!r} (expected {SCHEMA_VERSION})")
    raw_vols = data.get("volumes")
    if not isinstance(raw_vols, list):
        raise StorageError("volumes.json 'volumes' must be a list")
    clean: list[dict[str, Any]] = []
    seen_names: set[str] = set()
    for item in raw_vols:
        vol = validate_volume_entry(item)
        if vol["name"] in seen_names:
            raise StorageError(f"duplicate volume name: {vol['name']!r}")
        seen_names.add(vol["name"])
        clean.append(vol)
    return {"schema": SCHEMA_VERSION, "volumes": clean}


def load_config(root: str | os.PathLike[str] | None = None, *, manifest: Path | None = None) -> dict[str, Any]:
    def unique_keys(pairs):
        if repeated := [key for i, (key, _value) in enumerate(pairs) if key in dict(pairs[:i])]:
            raise ValueError(f"duplicate key {repeated[0]!r}")
        return dict(pairs)

    return _validate_config(locachy_config.read_json_record(
        manifest if manifest is not None else _volumes_path(root),
        policy=locachy_config.RecordPolicy(VOLUMES_MAX_BYTES, single_link=False),
        default={"schema": SCHEMA_VERSION, "volumes": []}, err_cls=StorageError, object_pairs_hook=unique_keys))


def save_config(cfg: dict[str, Any], root: str | os.PathLike[str] | None = None) -> Path:
    validated = _validate_config(cfg)
    vfile = _volumes_path(root)
    locachy_config.write_json_record(vfile, validated, mode=0o644, locked=False, sort_keys=False,
                                     dir_sync_ignore=(errno.EINVAL, errno.EROFS))
    return vfile


def get_volume(name: str, root: str | os.PathLike[str] | None = None) -> dict[str, Any] | None:
    validate_volume_name(name)
    return next((v for v in load_config(root=root)["volumes"] if v["name"] == name), None)


def volume_mountpoint(name: str, root: str | os.PathLike[str] | None = None) -> Path:
    return storage_root_path(root=root) / validate_volume_name(name)


def read_rc_value(key: str, root: str | os.PathLike[str] | None = None) -> str:
    """KEY from rc.conf layered over its machine profile (locachy_config.read_rc).
    An unreadable rc.conf is an error, never an empty value (fail closed)."""
    path = rc_conf_path(root=root)
    try:
        return lsys.read_rc_layered(key, rc=path, mdir=_resolved_path(root, locachy_config.MACHINES_DIR))
    except OSError as exc:
        raise StorageError(f"cannot read {path}: {exc}") from exc


def write_rc_value(key: str, value: str | None, root: str | os.PathLike[str] | None = None) -> None:
    path = rc_conf_path(root=root)
    try:
        lsys.write_rc_key(key, value, rc=path)
    except (OSError, ValueError) as exc:
        raise StorageError(f"failed to update {path}: {exc}") from exc


# ---- Block device discovery & UUID/PARTUUID resolution ----

def _probe_output(argv, *, timeout=15, check=False, quiet=False):
    try:
        proc = _run(argv, timeout=timeout, check=check)
        return proc.stdout.decode("utf-8", errors="replace") if proc.returncode == 0 else ""
    except StorageError:
        if quiet:
            return ""
        raise


_probe_quiet = partial(_probe_output, quiet=True)


def probe_lsblk(fixture_path: str | os.PathLike[str] | None = None) -> list[dict[str, Any]]:
    """Return the lsblk tree, filling gaps in udev data (opt-in for fixtures)."""
    fixture = fixture_path or _test_env("LOCACHY_STORAGE_LSBLK_JSON")
    tree = lsys.lsblk_devices(
        "PATH,NAME,KNAME,TYPE,PKNAME,MAJ:MIN,PARTTYPE,PARTUUID,PARTLABEL,UUID,FSTYPE,LABEL,SIZE,START,LOG-SEC,MODEL,SERIAL,TRAN,"
        "MOUNTPOINTS,RO,RM", fixture=fixture, output=partial(_probe_output, timeout=30, check=True),
    )
    if fixture and os.environ.get("LOCACHY_STORAGE_ENRICH_FIXTURE") != "1":
        return tree
    return lsys.enrich_blockdevices(tree, blkid=partial(lsys.probe_blkid, output=_probe_quiet),
                                    sfdisk=partial(lsys.probe_sfdisk_parts, output=_probe_quiet), sys_block=SYS_BLOCK_DIR)


def is_mountpoint(path: Path | str) -> bool:
    return mountinfo_for(path, exact=True) is not None


def _has_nosuid(mount: dict[str, Any]) -> bool:
    return any("nosuid" in mount.get(key, "").split(",") for key in ("mount_opts", "super_opts"))


def path_has_nosuid(
    path: str | os.PathLike[str], *, mountinfo: str | os.PathLike[str] | None = None,
    strict: bool = False,
) -> bool:
    """Check both mount option fields for the nearest existing path."""
    cur = Path(path)
    while not os.path.exists(cur):
        if cur == cur.parent:
            return False
        cur = cur.parent
    mi = mountinfo_for(cur, mountinfo=mountinfo, strict=strict)
    return mi is not None and _has_nosuid(mi)


def root_is_encrypted(blockdevices: list[dict[str, Any]] | None = None) -> bool:
    """Return True if '/' is backed by a dm-crypt / crypt node."""
    stack = [(dev, False) for dev in (blockdevices if blockdevices is not None else probe_lsblk())]
    while stack:
        node, inside_crypt = stack.pop()
        now_crypt = inside_crypt or node.get("type") == "crypt" or node.get("fstype") == "crypto_LUKS"
        mps = node.get("mountpoints") or ([node.get("mountpoint")] if node.get("mountpoint") else [])
        if now_crypt and "/" in mps:
            return True
        stack.extend((c, now_crypt) for c in (node.get("children") or []))
    return False


def _btrfs_members(path: str) -> list[str]:
    """The devices of the mounted Btrfs that path is a device of ([] when of none), from the kernel:
    lsblk and findmnt show a Btrfs on several devices at one of them only."""
    name = os.path.basename(os.path.realpath(path))
    return next((["/dev/" + member for member in members] for fs in Path(SYS_BTRFS_DIR).glob("*/devices")
                 if name in (members := sorted(os.listdir(fs)))), [])


def mounted_devices(source: str) -> list[str]:
    """The devices of a mounted filesystem, from findmnt's SOURCE of it: DEVICE, or DEVICE[/SUBDIRECTORY]
    for a bind mount or a Btrfs subvolume."""
    device = re.sub(r"\[/.*\]$", "", source)
    return _btrfs_members(device) or [device]


def busy_nodes(node: dict[str, Any]) -> list[tuple[str, str, str]]:
    """Everything that keeps NODE or a part of it in use, in tree order, as
    (path, kind, detail). kind "mount": detail is the mount point ("[SWAP]" for
    swap). kind "holder": detail is the holder's type (lvm, crypt, raid1, ...).

    This is the one in-use rule, shared by the storage volumes and by
    locachy-install: a mount point on the node or anywhere below it, a
    holder below it that is not a partition, or a mounted Btrfs it is part of.
    """
    found: list[tuple[str, str, str]] = []
    for index, item in enumerate(flatten_blockdevices([node])):  # the first is NODE itself
        if index and (kind := str(item.get("type") or "")) not in ("disk", "part"):
            found.append((item["path"], "holder", kind))
        found.extend((item["path"], "mount", str(mp)) for mp in item["mountpoints"])
        # The kernel can already have a holder that a udev/lsblk snapshot omits.
        if dev_id := item.get("maj:min"):
            try:
                for holder in sorted((Path(SYS_DEV_BLOCK) / dev_id / "holders").iterdir()):
                    mapping = lsys.read_text_or(holder / "dm/name").strip()
                    found.append((item["path"], "holder", f"{holder.name} ({mapping})" if mapping else holder.name))
            except FileNotFoundError:
                if Path(SYS_DEV_BLOCK, dev_id).exists():
                    raise
        if not item["mountpoints"] and _btrfs_members(item["path"]):
            found.append((item["path"], "holder", "btrfs"))
    return found


def busy_reason(path, kind, detail, *, inventory=False):
    if kind == "holder":
        reason = f"held by {detail} {path}".rstrip()
    elif detail == "[SWAP]":
        return "active swap"
    elif inventory and detail in ("/", "/efi", "/boot"):
        return f"system mount {detail}"
    elif inventory and detail.startswith(("/run/archiso", "/run/initramfs")):
        return f"live medium {detail}"
    else:
        reason = f"mounted at {detail}"
    return IN_USE_PREFIX + reason if inventory else reason


def _volume_ids(volumes):
    for vol in volumes:
        if vol.get("fs_uuid"):
            yield "fs_uuid", vol["fs_uuid"].lower(), vol["name"]
        for mem in vol.get("members", []):
            for key in ("part_uuid", "luks_uuid"):
                if mem.get(key):
                    yield key, mem[key].lower(), vol["name"]


def owned_uuids(manifest: Path) -> list[str]:
    """Return all registered identifiers, without accessing block devices."""
    return sorted({uuid for _, uuid, _ in _volume_ids(load_config(manifest=manifest)["volumes"])})


def _disk_system_reasons(
    tree: list[dict[str, Any]],
    volumes: list[dict[str, Any]],
    winmaint_uuids: set[str] | frozenset[str] = frozenset(),
) -> dict[str, list[str]]:
    """Return mapping of top-level disk path -> list of reasons it is held/system."""
    by_id = {(key, uuid): name for key, uuid, name in _volume_ids(volumes)}
    reasons: dict[str, list[str]] = {}
    for dev in tree:
        if dev.get("type") != "disk":
            continue
        dpath = str(dev.get("path") or dev.get("name") or "")
        seen = dict.fromkeys(busy_reason(*item, inventory=True) for item in busy_nodes(dev))
        for node in flatten_blockdevices([dev]):
            part, uuid = (str(node.get(k) or "").lower() for k in ("partuuid", "uuid"))
            seen.update((f"volume:{by_id[key]}", None) for key in (("part_uuid", part), ("luks_uuid", uuid), ("fs_uuid", uuid)) if key in by_id)
            if is_winmaint_partition(node, winmaint_uuids):
                seen[WINMAINT_REASON] = None
        if seen:
            reasons[dpath] = list(seen)
    return reasons


def device_identity(path):
    """Stable for the life of this kernel disk, plus the on-disk identity of a partition."""
    try:
        device = os.stat(path)
        if not stat.S_ISBLK(device.st_mode):
            raise ValueError(_("not a block device"))
        sysfs = (Path(SYS_DEV_BLOCK) / f"{os.major(device.st_rdev)}:{os.minor(device.st_rdev)}").resolve(strict=True)
        partition = lsys.read_text_or(sysfs / "partition")
        disk = sysfs.parent if partition else sysfs
        seq = int((disk / "diskseq").read_text(encoding="ascii"))
        uuid = lsys.probe_blkid(path, output=_probe_output).get("PART_ENTRY_UUID", "") if partition else ""
        if partition and not uuid:
            raise ValueError(_("cannot read the partition UUID"))
        if int((disk / "diskseq").read_text(encoding="ascii")) != seq or not os.path.samestat(device, os.stat(path)):
            raise ValueError(_("the block device changed during inspection"))
        return [seq, partition, uuid.lower()]
    except (OSError, ValueError, StorageError) as error:
        raise StorageError(_("cannot identify target {path}: {error}").format(path=path, error=error)) from error


def require_device_identity(path, expected):
    if expected is not None and device_identity(path) != expected:
        raise StorageError(_("target {path} changed since it was checked; no write was started on it").format(path=path))


def block_ancestors(source, *, output, columns="MAJ:MIN"):
    """All inverse lsblk rows, not just the first PKNAME of a stacked device."""
    raw = output(["lsblk", "--inverse", "--noheadings", "--raw", "--output", columns, source])
    rows = {row.strip() for row in raw.splitlines() if row.strip()}
    if not rows:
        raise ValueError(f"lsblk names no block device for {source}")
    return rows


def live_medium_disks(mounts=None, *, include_running=False, columns="PATH", output=None) -> set[str]:
    """Physical devices backing the live boot, even after archiso releases the medium.

    The installer also asks for the running root and every ancestor's device ID.
    A loop-mounted image is not evidence of the physical disk it was read from.
    Recorded IDs that no disk has: a system in memory whose medium was taken out.
    """
    query = output if output is not None else partial(_probe_output, timeout=30, check=True)
    try:
        mounts = lsys.findmnt_json("TARGET,SOURCE", output=query) if mounts is None else mounts
        marker = Path(MEDIUM_DISK)
        try:
            ids = {value.lower() for value in marker.read_text(encoding="utf-8").split()}
        except FileNotFoundError:
            ids = None
        if ids == set():
            raise StorageError(_("the live medium record {marker} is empty").format(marker=marker))
        live, boot, running = set(), set(), set()
        if ids:
            devices = flatten_blockdevices(lsys.lsblk_devices("PATH,TYPE,PTUUID,UUID", output=query))
            live.update(d["path"] for d in devices if ids.intersection(
                str(d.get(key) or "").lower() for key in ("ptuuid", "uuid")))
        table = mounts["filesystems"]

        for item in table:
            target, source = item["target"], item.get("source") or ""
            if target == "/" and include_running and source.startswith("/dev/"):
                running.update(mounted_devices(source))
            elif target in (str(ARCHISO_DIR / "bootmnt"), str(ARCHISO_DIR / "img_dev")) and source != "tmpfs":
                seen = set()
                cur = source
                while cur.startswith("/dev/"):
                    dev = os.path.realpath(cur.split("[/", 1)[0])
                    name = os.path.basename(dev)
                    if not re.fullmatch(r"loop[0-9]+", name):
                        boot.update(mounted_devices(cur))
                        break
                    if dev in seen:
                        raise StorageError(_("cannot identify the physical device behind live mount {source}").format(source=dev))
                    seen.add(dev)
                    backing = (Path(SYS_BLOCK_DIR) / name / "loop/backing_file").read_text(encoding="utf-8").rstrip("\n")
                    if not backing.startswith("/"):
                        raise StorageError(_("cannot identify the physical device behind live mount {source}").format(source=dev))
                    backing = Path(backing)
                    mount = max((entry for entry in table if backing.is_relative_to(entry["target"])),
                                key=lambda entry: len(entry["target"]), default={})
                    cur = mount.get("source") or ""
                else:
                    raise StorageError(_("cannot identify the physical device behind live mount {source}").format(source=dev if seen else cur))
            elif target.startswith("/run/initramfs/") and source.startswith("/dev/"):
                live.update(mounted_devices(source))
        rows = []
        for src in sorted(live | boot):
            ancestry = [row.split() for row in block_ancestors(src, output=query, columns=f"{columns},TYPE")]
            if any(len(row) != 2 for row in ancestry):
                raise StorageError(_("lsblk did not report both device identity and type for the live medium"))
            if src in boot and not any(kind in ("disk", "rom") for _dev, kind in ancestry):
                raise StorageError(_("no physical disk could be identified for the live mount from {source}").format(source=src))
            rows.extend(ancestry)
        physical = {device for device, kind in rows if kind in ("disk", "rom")}
        if not include_running:
            return physical
        return ({device for device, _kind in rows}
                | {ancestor for src in running for ancestor in block_ancestors(src, output=query, columns=columns)})
    except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError, StorageError) as exc:
        raise StorageError(_("cannot identify the live medium; refusing to guess: {error}").format(error=exc)) from exc


def _is_virtual_disk(name: str) -> bool:
    """A kernel name that is no whole disk of its own: loop, zram, md, an eMMC's boot areas, ..."""
    return name.startswith(_NON_TARGET_PREFIXES) or (name.startswith("mmcblk") and ("boot" in name or "rpmb" in name))


def _is_removable_disk(dev: dict[str, Any], *transports: str) -> bool:
    return (dev.get("rm") in (True, 1, "1")
            or str(dev.get("tran") or "").lower() in ("usb", "sbp2", "firewire", *transports))


def list_disks(root: str | os.PathLike[str] | None = None, *,
               blockdevices: list[dict[str, Any]] | None = None,
               include_system: bool = False) -> list[dict[str, Any]]:
    """List internal block disks with partitions, system-use status, and managed state."""
    live = blockdevices is None and not _test_env("LOCACHY_STORAGE_LSBLK_JSON")
    tree = blockdevices if blockdevices is not None else probe_lsblk()
    cfg = load_config(root=root)
    winmaint_uuids = winmaint_part_uuids(root, strict=False)
    sys_reasons = _disk_system_reasons(tree, cfg["volumes"], winmaint_uuids)
    disks = [(str(dev.get("kname") or os.path.basename(str(dev.get("path") or ""))), dev)
             for dev in tree if dev.get("type") == "disk"]
    parse_kinds = lambda text: {
        parts[0]: (parts[1], int(parts[2]) if len(parts) >= 3 and parts[2].isdigit() else 0)
        for line in text.splitlines()
        if len(parts := line.strip().split("\t")) >= 2 and parts[0] and parts[1]
    }

    state_path = os.environ.get("LOCACHY_DRIVES_DISKS", "").strip() or (DEFAULT_DRIVES_DISKS if live else "")
    drives_kinds = {}
    # Ignore a published classification for another disk that held this name.
    for kname, (kind, seq) in (parse_kinds(lsys.read_text_or(state_path)) if state_path else {}).items():
        now = lsys.read_text_or(Path(SYS_BLOCK_DIR) / kname / "diskseq") if live and seq > 0 else ""
        if not now.isdigit() or int(now) == seq:
            drives_kinds[kname] = kind
    missing = [k for k, _dev in disks if k and k not in drives_kinds]
    drives_bin = _test_env("LOCACHY_DRIVES_BIN") or (DEFAULT_DRIVES_BIN if live else "")
    if missing and drives_bin and os.access(drives_bin, os.X_OK):
        with suppress(StorageError):
            entries = parse_kinds(_probe_output([drives_bin, "--classify", *missing], timeout=10))
            drives_kinds.update((kname, kind) for kname, (kind, _) in entries.items())
    # Existing display precedence: PARTUUID first, then either UUID kind in manifest order.
    managed = {(key == "part_uuid", uuid): name for key, uuid, name in _volume_ids(cfg["volumes"])}

    out: list[dict[str, Any]] = []
    for base, dev in disks:
        if (_is_virtual_disk(base) or int(dev.get("size") or 0) <= 0
                or (drives_kinds[base] != "system" if base in drives_kinds else _is_removable_disk(dev, "mmc"))):
            continue
        dpath = str(dev.get("path") or "")
        reasons = list(sys_reasons.get(dpath, []))
        is_system = any(not r.startswith(("volume:", IN_USE_PREFIX)) and r != WINMAINT_REASON for r in reasons)
        if is_system and not include_system:
            continue
        parts = []
        for child in dev.get("children") or []:
            if child.get("type") != "part":
                continue
            pu, uu = str(child.get("partuuid") or ""), str(child.get("uuid") or "")
            mvol = managed.get((True, pu.lower())) or managed.get((False, uu.lower()), "")
            winmaint = is_winmaint_partition(child, winmaint_uuids)
            fst = str(child.get("fstype") or "")
            parts.append({
                "path": str(child.get("path") or ""), "size": int(child.get("size") or 0),
                "fstype": fst, "label": str(child.get("label") or ""), "part_uuid": pu, "uuid": uu,
                "mountpoints": [m for m in (child.get("mountpoints") or []) if m],
                "managed_volume": mvol, "maintenance_windows": winmaint,
                "attachable": not is_system and not mvol and not busy_nodes(child) and not winmaint and fst in (*VALID_FS, "crypto_LUKS"),
            })
        content = "" if reasons else protected_content(flatten_blockdevices([dev]))
        out.append({
            "path": dpath, "model": str(dev.get("model") or "").strip(), "serial": str(dev.get("serial") or "").strip(),
            "size": int(dev.get("size") or 0), "log_sec": int(dev.get("log-sec") or 512),
            "free_tail_bytes": free_tail_bytes(dev), "tran": str(dev.get("tran") or "").strip(),
            "ro": bool(dev.get("ro")), "system": is_system,
            "managed_volumes": sorted({r.split(":", 1)[1] for r in reasons if r.startswith("volume:")}),
            "maintenance_windows": WINMAINT_REASON in reasons, "in_use": bool(reasons),
            "in_use_reason": ", ".join(reasons) or content,
            "available_for_format": not reasons and not content and not bool(dev.get("ro")),
            "partitions": parts,
        })
    return out


def resolve_volume_members(vol: dict[str, Any], *,
                           blockdevices: list[dict[str, Any]] | None = None) -> list[dict[str, Any]]:
    """Resolve all members of a volume and return per-member resolution dicts."""
    flat = flatten_blockdevices(blockdevices if blockdevices is not None else probe_lsblk())
    encrypt, vol_fs_uuid = vol["encrypt"], (vol.get("fs_uuid") or "").lower()
    results: list[dict[str, Any]] = []
    for idx, mem in enumerate(vol["members"]):
        luks_uuid, part_uuid = (mem.get("luks_uuid") or "").lower(), (mem.get("part_uuid") or "").lower()
        lookups = ([("uuid", luks_uuid, ("part", "disk")), ("partuuid", part_uuid, ("part", "disk"))]
                   if encrypt == "luks" else
                   ([("partuuid", part_uuid, ("part", "disk"))] if part_uuid else [("uuid", vol_fs_uuid, ("part", "disk", "crypt"))]))
        matches: list[dict[str, Any]] = []
        for field, target, types in lookups:
            if target and not matches:
                matches = [d for d in flat if (d.get(field) or "").lower() == target and d.get("type") in types]
        by_path = {str(m.get("path") or ""): m for m in matches if m.get("path")}
        if len(by_path) > 1:
            ident = luks_uuid or part_uuid or vol_fs_uuid
            raise StorageError(f"Ambiguous member UUID {ident}: matched multiple devices ({', '.join(sorted(by_path))})")
        dev = next(iter(by_path.values())) if by_path else None
        if dev is not None:
            if encrypt == "luks":
                if (fst := str(dev.get("fstype") or "")) and fst != "crypto_LUKS":
                    raise StorageError(f"member {dev['path']} expected crypto_LUKS, found fstype={fst!r}")
            elif part_uuid and vol_fs_uuid:
                if (dev_uuid := str(dev.get("uuid") or "").lower()) and dev_uuid != vol_fs_uuid:
                    raise StorageError(f"member {dev['path']} UUID mismatch: expected {vol_fs_uuid}, found {dev_uuid}")
        mapper = mem.get("mapper", "")
        mapper_path = f"/dev/mapper/{mapper}" if mapper else ""
        results.append({
            "index": idx, "part_uuid": mem.get("part_uuid", ""), "luks_uuid": mem.get("luks_uuid", ""),
            "mapper": mapper, "mapper_path": mapper_path,
            "mapper_open": bool(mapper_path and os.path.exists(mapper_path)),
            "keyfile": mem.get("keyfile", ""),
            "keyfile_present": bool(mem.get("keyfile") and Path(mem["keyfile"]).is_file()),
            "present": dev is not None, "device_path": dev["path"] if dev else "",
            "parent_disk": dev.get("_top_disk", "") if dev else "",
            "size": int(dev.get("size") or 0) if dev else 0, "fstype": str(dev.get("fstype") or "") if dev else "",
            "read_only": bool(dev and dev.get("ro")),
        })
    return results


# ---- Syscall mount / ~/Drives projection ----

_libc = ctypes.CDLL(None, use_errno=True)


def _syscall_mount(source: str | None, target: str, fstype: str | None, flags: int, data: str | None = None) -> None:
    rc = _libc.mount(
        ctypes.c_char_p(source.encode("utf-8") if source is not None else None), ctypes.c_char_p(target.encode("utf-8")),
        ctypes.c_char_p(fstype.encode("utf-8") if fstype is not None else None), ctypes.c_ulong(flags),
        ctypes.c_char_p(data.encode("utf-8") if data is not None else None),
    )
    if rc != 0:
        raise StorageError(f"mount({source!r} -> {target!r}, {fstype!r}): {os.strerror(ctypes.get_errno())}")


def _syscall_umount2(target: str, flags: int = UMOUNT_NOFOLLOW) -> None:
    if _libc.umount2(ctypes.c_char_p(target.encode("utf-8")), ctypes.c_int(flags)) != 0:
        raise StorageError(f"umount2({target!r}): {os.strerror(ctypes.get_errno())}")


def _bind_apart(source: Path, target_fd: int) -> None:
    """Show the mount SOURCE at TARGET_FD too, nosuid,nodev and outside its peer group: what is mounted
    in one of them (the Podman store, the tmpfs over it) must not appear in the other."""
    attrs = struct.pack("=4Q", MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV, 0, MS_PRIVATE, 0)
    tree = _libc.open_tree(AT_FDCWD, os.fsencode(source), OPEN_TREE_CLONE | os.O_CLOEXEC)
    if tree < 0:
        raise StorageError(f"open_tree({str(source)!r}): {os.strerror(ctypes.get_errno())}")
    with lsys.owned_fd(tree):
        for name, args in (("mount_setattr", (tree, b"", AT_EMPTY_PATH, attrs, ctypes.c_size_t(len(attrs)))),
                           ("move_mount", (tree, b"", target_fd, b"", MOVE_MOUNT_BY_FDS))):
            if getattr(_libc, name)(*args) < 0:
                raise StorageError(f"{name}({str(source)!r}): {os.strerror(ctypes.get_errno())}")


@contextmanager
def _bind_remount_at(target, fd, reopen, *, bind_flags, rollback=True, rollback_note=None):
    """Keep the original target pinned until we reopen onto its new mount."""
    if bind_flags:
        at = f"/proc/self/fd/{fd}"
        _syscall_mount(at, at, None, bind_flags, None)
    try:
        with lsys.owned_fd(reopen()) as mounted_fd:
            yield mounted_fd, f"/proc/self/fd/{mounted_fd}"
    except BaseException as exc:
        if bind_flags and rollback:
            try:
                _syscall_umount2(str(target), UMOUNT_NOFOLLOW)
            except StorageError as rollback_exc:
                exc.add_note(f"{rollback_note or 'Cannot roll back bind mount'}: {rollback_exc}")
        raise


def ensure_drives_top(*, top: Path | None = None) -> Path:
    """Ensure ~/Drives (or TOP: /srv/storage) exists as a root-owned 0755 shared mountpoint: a mount in it,
    and its unmount, follow in the namespaces of the services and programs started since."""
    top = top if top is not None else _drives_path(required=True)
    if not top.parent.is_dir():
        raise StorageError(f"user home directory does not exist: {top.parent}")
    with suppress(FileExistsError):
        os.mkdir(top, 0o755)
    reopen = partial(os.open, top, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
    with lsys.owned_fd(reopen()) as fd:
        st_before = os.fstat(fd)
        if os.geteuid() == 0:
            os.fchown(fd, 0, 0)
        os.fchmod(fd, 0o755)
        bind = MS_BIND | MS_REC if mountinfo_for(top, exact=True, strict=True) is None else 0
        with _bind_remount_at(top, fd, reopen, bind_flags=bind, rollback=False) as (mounted_fd, at):
            if not os.path.samestat(os.fstat(mounted_fd), st_before):
                raise StorageError(f"{top} changed unexpectedly during mount setup")
            _syscall_mount(None, at, None, MS_SHARED, None)
    return top


_VFS_OPT_FLAGS = (
    ("ro", MS_RDONLY), ("nosuid", MS_NOSUID), ("nodev", MS_NODEV), ("noexec", MS_NOEXEC),
    ("nosymfollow", MS_NOSYMFOLLOW), ("noatime", MS_NOATIME), ("nodiratime", MS_NODIRATIME),
    ("relatime", MS_RELATIME), ("strictatime", MS_STRICTATIME),
)


def ensure_podman_suid_mount(podman_dir: Path | str, *, owner_uid: int) -> bool:
    """Enable setuid on a private Podman store without relaxing its backing mount."""
    target_path = Path(podman_dir)
    try:
        with lsys.owned_fd(lsys.open_dir_nofollow(target_path, err_cls=StorageError)) as fd:
            st = os.fstat(fd)
            if not stat.S_ISDIR(st.st_mode) or st.st_uid != owner_uid or stat.S_IMODE(st.st_mode) != 0o700:
                raise StorageError(f"{target_path} must be a mode 0700 directory owned by UID {owner_uid}")

            target_path = Path(os.path.normpath(str(podman_dir)))
            mi = mountinfo_for(str(target_path), strict=True, resolve=False)
            if mi is None:
                return False
            if mi.get("fstype", "") in NON_POSIX_COMPUTE_FS:
                raise StorageError(
                    f"{target_path} is on non-POSIX filesystem {mi['fstype']!r}; "
                    "compute containers require a Linux POSIX filesystem"
                )
            already_mounted = os.path.normpath(mi["mountpoint"]) == str(target_path)
            if already_mounted and mi.get("root", "/") == "/":
                raise StorageError(f"refusing to clear nosuid on whole-volume mount {target_path}; use a subdirectory bind mount")
            if not _has_nosuid(mi):
                return False
            if "nosuid" in mi.get("super_opts", "").split(","):
                raise StorageError(f"{target_path} is on a filesystem mounted nosuid at superblock level; cannot clear nosuid")

            # Refuse nested mounts and privileges outside the rootless ID mapping.
            try:
                owner_gid = lsys.primary_user(owner_uid).pw_gid
            except KeyError:
                owner_gid = st.st_gid
            uid_ranges, gid_ranges = lsys.operator_subid_bounds(owner_uid, "uid"), lsys.operator_subid_bounds(owner_uid, "gid")
            for top, dirs, files, dfd in os.fwalk(".", dir_fd=fd, follow_symlinks=False,
                                                  onerror=lambda exc: (_ for _ in ()).throw(exc)):
                for entry in dirs + files:
                    rel = Path(top) / entry
                    est = os.stat(entry, dir_fd=dfd, follow_symlinks=False)
                    if est.st_dev != st.st_dev:
                        raise StorageError(f"nested mount at {target_path / rel} inside Podman store; refusing to clear nosuid")
                    if not stat.S_ISREG(est.st_mode):
                        continue
                    if est.st_mode & stat.S_ISUID and est.st_uid != owner_uid and not any(lo <= est.st_uid < hi for lo, hi in uid_ranges):
                        raise StorageError(f"refusing to clear nosuid: {target_path / rel} is setuid for uid {est.st_uid}")
                    if est.st_mode & stat.S_ISGID and est.st_gid != owner_gid and not any(lo <= est.st_gid < hi for lo, hi in gid_ranges):
                        raise StorageError(f"refusing to clear nosuid: {target_path / rel} is setgid for gid {est.st_gid}")
                    with lsys.owned_fd(os.open(entry, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC,
                                               dir_fd=dfd)) as efd:
                        opened = os.fstat(efd)
                        if ((opened.st_dev, opened.st_ino, opened.st_mode, opened.st_uid, opened.st_gid)
                                != (est.st_dev, est.st_ino, est.st_mode, est.st_uid, est.st_gid)):
                            raise StorageError(f"{target_path / rel} changed during Podman store verification")
                        try:
                            val = os.getxattr(efd, "security.capability")
                        except OSError as exc:
                            if exc.errno not in (errno.ENODATA, errno.EOPNOTSUPP, errno.ENOSYS):
                                raise StorageError(f"cannot read security.capability on {target_path / rel}: {exc}") from exc
                            val = None
                        if val is not None and (len(val) != 24 or struct.unpack_from("<I", val, 0)[0] >> 24 != 3
                                                or struct.unpack_from("<I", val, 20)[0] != owner_uid):
                            raise StorageError(f"refusing to clear nosuid: {target_path / rel} carries host file capabilities")

            # A shared parent copies the new mount to other namespaces as it is now, with nosuid; clearing that
            # below is this mount's alone.
            reopen = partial(lsys.open_dir_nofollow, target_path, err_cls=StorageError)
            with _bind_remount_at(target_path, fd, reopen, bind_flags=0 if already_mounted else MS_BIND,
                                  rollback_note="Cannot roll back Podman bind mount") as (remount_fd, at):
                st2 = os.fstat(remount_fd)
                if (
                    (st2.st_dev, st2.st_ino) != (st.st_dev, st.st_ino)
                    or st2.st_uid != owner_uid
                    or stat.S_IMODE(st2.st_mode) != 0o700
                ):
                    raise StorageError(f"{target_path} changed unexpectedly during mount setup")
                remount_mi = mountinfo_for(target_path, exact=True, strict=True)
                if remount_mi is None or remount_mi.get("root", "/") == "/":
                    raise StorageError(f"{target_path} is not a subdirectory bind mount; refusing to clear nosuid")
                if not already_mounted or any(tag.startswith("shared:") for tag in remount_mi.get("opt_fields", [])):
                    _syscall_mount(None, at, None, MS_PRIVATE, None)
                opts = {tok.strip() for tok in remount_mi.get("mount_opts", "").split(",")}
                flags = sum(bit for name, bit in _VFS_OPT_FLAGS if name in opts)
                _syscall_mount(None, at, None, (flags & ~MS_NOSUID) | MS_NODEV | MS_BIND | MS_REMOUNT, None)
                remounted = mountinfo_for(target_path, exact=True, strict=True)
                if (remounted is None or remounted["mount_id"] != remount_mi["mount_id"] or _has_nosuid(remounted)):
                    raise StorageError(f"remount did not clear nosuid on {target_path}")
    except OSError as exc:
        raise StorageError(f"cannot prepare Podman mount at {target_path}: {exc}") from exc
    return True


def open_store_dir(path: Path, mode: int, dir_fd: int | None = None, *, owner: tuple[int, int] | None = None,
                   new: bool = False, err_cls=StorageError) -> int:
    """Create and set mode on a pinned directory; new directories must still be ours."""
    if dir_fd is None:
        path.parent.mkdir(parents=True, exist_ok=True)
        with lsys.owned_fd(lsys.open_dir_nofollow(path.parent, err_cls=err_cls, search_ancestors=True, path_only=True)) as parent:
            return open_store_dir(path, mode, parent, owner=owner, new=new, err_cls=err_cls)
    try:
        fd = lsys.open_checked_dir(path.name, dir_fd=dir_fd, owner=os.geteuid() if new else None,
                                   forbidden_mode=0, create_mode=mode, new=new)
    except OSError as exc:
        if exc.errno not in (errno.ELOOP, errno.ENOTDIR):
            raise
        raise err_cls(f"cannot use {path} as a directory: {exc.strerror} "
                      "(a symlink or another file there is refused)") from exc
    try:
        st = os.fstat(fd)
        if owner is not None:
            os.fchown(fd, *owner)
        if (owner is not None or st.st_uid == os.geteuid()) and stat.S_IMODE(st.st_mode) != mode:
            os.fchmod(fd, mode)
    except BaseException:
        os.close(fd)
        raise
    return fd


def prepare_podman_store(base: Path, owner: tuple[int, int]) -> bool:
    """The Podman store under BASE as containers need it, the operator's and with set-ID, before anyone fills it."""
    try:
        with lsys.owned_fd(open_store_dir(base, 0o755, owner=owner)) as base_fd:
            os.close(open_store_dir(Path("podman"), 0o700, base_fd, owner=owner))
    except OSError as exc:
        raise StorageError(f"cannot prepare the Podman store under {base}: {exc}") from exc
    return ensure_podman_suid_mount(base / "podman", owner_uid=owner[0])


def _mask_projected_compute_dir(leaf_path: Path) -> None:
    """Hide ~/Drives/<name>/locachy-compute behind an empty read-only tmpfs so uid 1000
    cannot rename a pre-existing setuid binary into the suid-enabled Podman store via ~/Drives."""
    compute_sub = leaf_path / _VOLUME_PODMAN_SUBDIR.parent
    try:
        st = os.lstat(compute_sub)
    except FileNotFoundError:
        return
    if not stat.S_ISDIR(st.st_mode) or is_mountpoint(compute_sub):
        return
    with lsys.owned_fd(os.open(compute_sub, os.O_PATH | os.O_NOFOLLOW | os.O_DIRECTORY | os.O_CLOEXEC)) as fd:
        _syscall_mount("hidden", f"/proc/self/fd/{fd}", "tmpfs",
                       MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, "size=4k,mode=0555")


def _drives_projection(leaf: Path, source: Path, *, mounting=False) -> dict[str, Any] | None:
    mounts = mountinfo_entries(strict=True)
    projected, original = ([m for m in mounts if os.path.normpath(m["mountpoint"]) == target]
                           for target in map(os.path.normpath, (leaf, source)))
    if not projected:
        if mounting and len(original) != 1:
            raise StorageError(_("cannot identify the volume mount at {source}; refusing to project it").format(source=source))
        return None

    if len(projected) == len(original) == 1 and (
            os.path.realpath(projected[0]["source"]), projected[0]["root"], projected[0]["majmin"], projected[0]["fstype"]
    ) == (
            os.path.realpath(original[0]["source"]), original[0]["root"], original[0]["majmin"], original[0]["fstype"]
    ):
        return projected[0]
    other = projected[-1]
    raise StorageError(_("mount conflict at {path}: {device} (root {root}) is not the projection of {source}; "
                         "unmount the conflicting volume first").format(
        path=leaf, device=other["source"], root=other["root"], source=source))


def project_to_drives(name: str, src_mount: Path) -> Path:
    """Bind-project /srv/storage/<name> into ~/Drives/<name> safely (O_NOFOLLOW)."""
    validate_volume_name(name)
    top = ensure_drives_top()
    leaf_path = top / name
    with lsys.owned_fd(os.open(top, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)) as topfd:
        with suppress(FileExistsError):
            os.mkdir(name, 0o755, dir_fd=topfd)
        if new := _drives_projection(leaf_path, src_mount, mounting=True) is None:
            with lsys.owned_fd(os.open(name, os.O_PATH | os.O_NOFOLLOW | os.O_DIRECTORY | os.O_CLOEXEC, dir_fd=topfd)) as fd:
                _bind_apart(src_mount, fd)
    try:
        if os.geteuid() == 0:
            _mask_projected_compute_dir(leaf_path)
    except BaseException:
        if new:
            _syscall_umount2(str(leaf_path), UMOUNT_NOFOLLOW)
        raise
    return leaf_path


def unproject_from_drives(name: str) -> None:
    """Remove ~/Drives/<name> bind projection and empty directory if present."""
    leaf = _drives_path(validate_volume_name(name))
    if leaf is None or not leaf.parent.is_dir():
        return
    if projection := _drives_projection(leaf, volume_mountpoint(name)):
        masked = leaf / _VOLUME_PODMAN_SUBDIR.parent
        mask = mountinfo_for(masked, exact=True, strict=True)
        if mask and (mask["source"], mask["fstype"], mask["root"], mask["parent_id"]) == (
                "hidden", "tmpfs", "/", projection["mount_id"]):
            _syscall_umount2(str(masked), UMOUNT_NOFOLLOW)
        _syscall_umount2(str(leaf), UMOUNT_NOFOLLOW)
    try:
        topfd = os.open(leaf.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
    except OSError:
        return
    with lsys.owned_fd(topfd):
        try:
            os.rmdir(name, dir_fd=topfd)
        except OSError as exc:
            if exc.errno not in (errno.ENOENT, errno.ENOTEMPTY, errno.EBUSY):
                raise StorageError(f"cannot remove projected dir {leaf}: {exc}") from exc


# ---- Mount options & filesystem helpers ----

def btrfs_metadata_profile(raid: str, member_count: int) -> str:
    """Validate member count and choose the Btrfs metadata profile."""
    if raid not in VALID_RAIDS:
        raise StorageError(f"invalid btrfs raid profile: {raid!r}")
    if member_count < (minimum := 4 if raid == "raid10" else 2):
        raise StorageError(_("btrfs-array with raid={raid} requires at least {count} member disks").format(
            raid=raid, count=minimum))
    return "raid1c3" if raid == "raid1" and member_count >= 3 else "raid1"


def _volume_layout(mode, fs, raid, role, encrypt, count):
    validate_role(role)
    allowed = {"array": ("btrfs",), "format": VALID_FORMAT_FS, "attach": VALID_FS}
    if mode not in allowed:
        raise StorageError(_("invalid mode {mode!r}; expected one of {modes}").format(mode=mode, modes=", ".join(VALID_MODES)))
    # Attach has no specified filesystem until the existing member is probed.
    if not (mode == "attach" and fs is None) and fs not in allowed[mode]:
        raise StorageError(_("mode={mode!r} requires a filesystem in {choices}, got {fs!r}").format(
            mode=mode, choices=", ".join(allowed[mode]), fs=fs))
    if encrypt not in VALID_ENCRYPT:
        raise StorageError(_("invalid encrypt mode {encrypt!r}; expected none, luks, or auto").format(encrypt=encrypt))
    if mode == "array":
        return btrfs_metadata_profile(raid, count)
    if count != 1:
        raise StorageError(_("mode={mode!r} accepts exactly one device").format(mode=mode))
    return ""


def _find_dm_for_mapper(mapper: str) -> tuple[str, int, int] | None:
    """Locate an active device-mapper device by dm/name in sysfs."""
    sdir = Path(SYS_BLOCK_DIR)
    if not mapper or not sdir.is_dir():
        return None
    for entry in sorted(sdir.glob("dm-*")):
        if lsys.read_text_or(entry / "dm" / "name") == mapper:
            parts = lsys.read_text_or(entry / "dev").split(":", 1)
            if len(parts) == 2 and parts[0].isdigit() and parts[1].isdigit():
                return entry.name, int(parts[0]), int(parts[1])
    return None


def _unlock_luks_member(dev_path: str, mapper: str, keyfile: str, passphrase_file: str = "", *, readonly=False) -> str:
    mapper_path = os.path.join(DEV_MAPPER_DIR, mapper)
    for opened in (False, True):
        if os.path.exists(mapper_path):
            return mapper_path
        if (found := _find_dm_for_mapper(mapper)) is not None:
            dm_kname, maj, min_no = found
            with suppress(OSError):
                os.makedirs(DEV_MAPPER_DIR, mode=0o755, exist_ok=True)
            dm_node, dev_id = os.path.join(DEV_DIR, dm_kname), os.makedev(maj, min_no)
            for node in (dm_node, mapper_path):
                if not os.path.exists(node):
                    with suppress(OSError):
                        os.mknod(node, stat.S_IFBLK | 0o600, dev_id)
            if resolved := next((n for n in (mapper_path, dm_node) if os.path.exists(n)), ""):
                return resolved
        if opened:
            break
        # Prepare device-mapper control node and lock dir before udev-client starts.
        misc_dev = Path(SYS_DM_MISC_DEV)
        if not misc_dev.is_file() and shutil.which("modprobe"):
            for mod in ("dm_mod", "dm_crypt"):
                with suppress(StorageError):
                    _run(["modprobe", mod], check=False, timeout=15)
        for dpath, mode in ((DEV_MAPPER_DIR, 0o755), (RUN_CRYPTSETUP_DIR, 0o700)):
            with suppress(OSError):
                os.makedirs(dpath, mode=mode, exist_ok=True)
                if mode == 0o700:
                    os.chmod(dpath, mode)
        ctrl = os.path.join(DEV_MAPPER_DIR, "control")
        if not os.path.exists(ctrl) and misc_dev.is_file():
            parts = lsys.read_text_or(misc_dev).split(":", 1)
            if len(parts) == 2 and parts[0].isdigit() and parts[1].isdigit():
                with suppress(OSError):
                    os.mknod(ctrl, stat.S_IFCHR | 0o600, os.makedev(int(parts[0]), int(parts[1])))
        key = next((p for p in (keyfile, passphrase_file) if p and Path(p).is_file()), None)
        if key is None:
            raise StorageError(f"LUKS keyfile missing for {mapper}: {keyfile!r}")
        _run(["cryptsetup", "open", "--type", "luks2", "--readonly" if readonly else "--allow-discards",
              "--disable-external-tokens", "--key-file", key, dev_path, mapper], check=True, timeout=120)
    raise StorageError(f"cryptsetup opened {mapper}, but {mapper_path} did not appear")


def _mount_holders(device: str) -> list[str]:
    """One process of each mount namespace that still has DEVICE mounted."""
    device, seen, holders = os.path.realpath(device), set(), []
    for pid in sorted(int(name) for name in os.listdir("/proc") if name.isdigit()):
        with suppress(OSError):
            if (ns := os.readlink(f"/proc/{pid}/ns/mnt")) in seen:
                continue
            seen.add(ns)
            if any(os.path.realpath(m["source"]) == device for m in mountinfo_entries(f"/proc/{pid}/mountinfo")):
                holders.append(f"{lsys.read_text_or(f'/proc/{pid}/comm')} (pid {pid}, "
                               f"{lsys.read_text_or(f'/proc/{pid}/cgroup').removeprefix('0::/')})")
    return holders


def _close_luks_member(mapper: str) -> None:
    path = os.path.join(DEV_MAPPER_DIR, mapper)
    if mapper and (os.path.exists(path) or _find_dm_for_mapper(mapper) is not None):
        try:
            _run(["cryptsetup", "close", mapper], check=True, timeout=60)
        except StorageError as exc:
            if not (holders := _mount_holders(path)):
                raise
            raise StorageError(_("LUKS mapping {mapper} is still open: its filesystem is still mounted for {holders}")
                               .format(mapper=mapper, holders=", ".join(holders))) from exc


_FORBIDDEN_MOUNT_OPTS = frozenset({"suid", "dev", "exec", "defaults", "user", "users", "owner", "group"})


def _validated_extra_mount_options(raw: str) -> list[str]:
    """Parse user-supplied mount_options and reject security-weakening options."""
    out: list[str] = []
    for tok in (t.strip() for t in raw.split(",")):
        if not tok:
            continue
        key = tok.split("=", 1)[0].strip().lower()
        if key in _FORBIDDEN_MOUNT_OPTS or tok.startswith("-") or any(c in tok for c in "\n\r\x00 \t"):
            raise StorageError(f"refusing unsafe mount option {tok!r}")
        if tok not in out:
            out.append(tok)
    return out


def _readonly_mount(options):
    return next((opt for opt in reversed(options) if opt in ("rw", "ro")), "rw") == "ro"


def mount_volume(name: str, *, degraded: bool = False, passphrase_file: str = "") -> dict[str, Any]:
    """Unlock (if LUKS), mount /srv/storage/<name>, and project to ~/Drives if role permits."""
    with _lock_volumes():
        if (vol := get_volume(name)) is None:
            raise StorageError(f"volume not found: {name}")
        mp = volume_mountpoint(name)
        already_mounted = is_mountpoint(mp)
        if not already_mounted:
            resolved = resolve_volume_members(vol)
            present = [m for m in resolved if m["present"]]
            missing = [m for m in resolved if not m["present"]]
            if missing and not (vol["topology"] == "btrfs-array" and degraded and present):
                missing_ids = ", ".join(m["luks_uuid"] or m["part_uuid"] or f"#{m['index']}" for m in missing)
                hint = " (pass --degraded explicitly to mount a degraded btrfs array)" if vol["topology"] == "btrfs-array" and present else ""
                raise MissingMembersError(f"volume {name!r}: missing {len(missing)}/{len(resolved)} member(s): {missing_ids}{hint}")
        newly_opened: list[str] = []
        try:
            if not already_mounted:
                dev_paths: list[str] = []
                extra_opts = _validated_extra_mount_options(vol.get("mount_options", ""))
                readonly = _readonly_mount(extra_opts)
                for m in present:
                    if m.get("read_only") and not readonly:
                        raise StorageError(_("{path}: read-only").format(path=m["device_path"]))
                    if vol["encrypt"] == "luks":
                        was_open = m["mapper_open"]
                        dev_paths.append(_unlock_luks_member(m["device_path"], m["mapper"], m["keyfile"],
                                                            passphrase_file=passphrase_file, readonly=readonly))
                        if not was_open:
                            newly_opened.append(m["mapper"])
                    else:
                        dev_paths.append(m["device_path"])
                if vol["topology"] == "btrfs-array":
                    _run(["btrfs", "device", "scan", *dev_paths], check=True, timeout=60)
                mp.mkdir(parents=True, exist_ok=True)
                # Only before the first volume: it would stack a second copy of those that are mounted already.
                if os.geteuid() == 0 and not any(Path(m["mountpoint"]).is_relative_to(mp.parent) for m in mountinfo_entries(strict=True)):
                    ensure_drives_top(top=mp.parent)
                os.chmod(mp, 0o755)
                fs = vol["fs"]
                uid, gid = _primary_user_uid_gid()
                uid_gid = [f"uid={uid}", f"gid={gid}"]
                fs_options = {
                    "btrfs": ["noatime", "compress=zstd", "discard=async"], "ext4": ["noatime"], "xfs": ["noatime"],
                    "ntfs": [*uid_gid, "dmask=022", "fmask=133"], "exfat": [*uid_gid, "dmask=022", "fmask=133"],
                    "vfat": [*uid_gid, "umask=022", "showexec", "utf8", "shortname=mixed", "flush"],
                }
                opt_list = [*fs_options[fs], *(["degraded"] if fs == "btrfs" and degraded else [])]
                opt_list.extend(tok for tok in extra_opts if tok not in opt_list)
                for req in ("nosuid", "nodev"):
                    if req in opt_list:
                        opt_list.remove(req)
                    opt_list.append(req)
                _run(["mount", "-t", "ntfs3" if fs == "ntfs" else fs, "-o", ",".join(opt_list), "--", dev_paths[0], str(mp)], check=True, timeout=60)
            role = vol["role"]
            if os.geteuid() == 0 and role in ("shared", "compute"):
                try:
                    if read_rc_value("compute_storage") == name:
                        prepare_podman_store(mp / _VOLUME_PODMAN_SUBDIR.parent, _primary_user_uid_gid())
                except StorageError as exc:
                    print(f"locachy-storage: warning: cannot prepare Podman store on {name}: {exc}", file=sys.stderr)
            projected = str(project_to_drives(name, mp)) if role in ("data", "shared") else ""
            return dict(name=name, mountpoint=str(mp), drives_path=projected, already_mounted=already_mounted)
        except Exception:
            if not already_mounted and is_mountpoint(mp):
                with suppress(StorageError):
                    _run(["umount", str(mp)], check=False, timeout=30)
            for mapper in newly_opened:
                with suppress(StorageError):
                    _close_luks_member(mapper)
            raise


# Also called by the last release's compute tool during package installation.
def _compute_workloads_active(prefixes=("env-", "vm-"), *, include_group_procs=True, names=False) -> bool | list[str]:
    """Read live cgroup state rather than stored process records."""
    default_root = "/sys/fs/cgroup/locachy-compute"
    root = _abs_env("LOCACHY_COMPUTE_CGROUP", default_root)

    def fixture_active(group):
        # A fixture lacks the kernel-populated bit, not permission or parse checks.
        paths = [group] if include_group_procs else []
        try:
            with os.scandir(group / "podman") as entries:
                paths.extend(Path(entry.path) for entry in entries if entry.name.startswith("libpod-")
                             and entry.is_dir(follow_symlinks=False))
        except FileNotFoundError:
            pass
        for path in paths:
            try:
                if [int(pid) for pid in (path / "cgroup.procs").read_text(encoding="utf-8").split()]:
                    return True
            except FileNotFoundError:
                continue
        return False

    try:
        mount = mountinfo_for(root, mountinfo="/proc/self/mountinfo", strict=True) if root != Path(default_root) else None
        fixture = mount is not None and mount["fstype"] not in ("cgroup", "cgroup2", "sysfs")
        active = lsys.active_subtrees(root, prefix=prefixes, missing="gone",
                                      fixture_active=fixture_active if fixture else None)
    except (OSError, ValueError) as exc:
        raise StorageError(f"cannot check for active compute workloads under {root}: {exc}") from exc
    return active if names else bool(active)


def _compute_maintenance_lock(action: str):
    """Exclude compute operations while holding the volumes lock; never wait."""
    # Keep the inode shared by compute processes across live upgrades.
    path = _abs_env("LOCACHY_COMPUTE_RUN", "/run/locachy/compute") / "migrate.lock"
    try:
        if action == "set-role":
            # Serialize also with the first start, using compute's public-read lock.
            if not path.parent.exists():
                lsys.ensure_dir(path.parent, 0o711)
            with lsys.owned_fd(lsys.open_dir_nofollow(path.parent)) as parent:
                lsys.check_trusted_path(parent, want_dir=True, owners=(os.geteuid(),), err_cls=StorageError,
                                        label=str(path.parent))
                return lsys.flock_at(parent, path.name, lsys.LockSpec(mode=0o644, writable=False),
                                     deadline=time.monotonic(), mode=0o644)
        return lsys.flock_at(None, path, lsys.LockSpec(create=False, writable=False), deadline=time.monotonic())
    except FileNotFoundError:
        if action == "set-role":
            raise
        return nullcontext()  # Compute has not created its lock yet.
    except BlockingIOError as exc:
        raise StorageError(f"compute operations are in progress; retry {action} when they finish") from exc
    except OSError as exc:
        raise StorageError(_("cannot acquire compute maintenance lock {path} (requires a single-link regular file): {error}")
                           .format(path=path, error=exc)) from exc


def umount_volume(
    name: str, *, close_luks: bool = True, _locked: bool = False, _for_shutdown: bool = False,
) -> dict[str, Any]:
    """Unproject ~/Drives/<name>, unmount /srv/storage/<name>, and close LUKS mappers."""
    with nullcontext() if _locked else _lock_volumes():
        vol = get_volume(name)
        if vol is None:
            raise StorageError(f"volume not found: {name}")

        mp = volume_mountpoint(name)
        podman_dir = mp / _VOLUME_PODMAN_SUBDIR
        with nullcontext() if _for_shutdown else _compute_maintenance_lock("unmount"):
            if not _for_shutdown:
                backs_compute = (read_rc_value("compute_storage") == name
                                 or mountinfo_for(podman_dir, exact=True, strict=True) is not None)
                if backs_compute and _compute_workloads_active():
                    raise StorageError(f"volume {name!r} backs active compute workloads; stop running containers and VMs before unmounting")
            if (leaf := _drives_path(name)) is not None:
                _drives_projection(leaf, mp)
            if is_mountpoint(podman_dir):
                _syscall_umount2(str(podman_dir), UMOUNT_NOFOLLOW)
            unproject_from_drives(name)
            if is_mountpoint(mp):
                _run(["umount", str(mp)], check=True, timeout=60)

            if close_luks and vol["encrypt"] == "luks":
                for mem in vol["members"]:
                    _close_luks_member(mem.get("mapper", ""))

        return {"name": name, "unmounted": True}


def _mount_batch(*, shutdown: bool) -> dict[str, Any]:
    """Mount auto volumes or unmount all in reverse order; collect per-volume errors."""
    vols = load_config()["volumes"]
    done, skipped, pending, errors = [], [], [], {}
    if shutdown:
        os.environ["DM_DISABLE_UDEV"] = "1"  # process 1 has ended udevd: cryptsetup must not wait for it
        action = partial(umount_volume, close_luks=True, _for_shutdown=True)
        pending = [vol["name"] for vol in reversed(vols)]
        retry_sleep = 0
    else:
        action = mount_volume
        for vol in vols:
            (pending if vol.get("auto_mount", True) else skipped).append(vol["name"])
        # Give asynchronously discovered member devices up to two short retries.
        try:
            retry_sleep = float(os.environ.get("LOCACHY_STORAGE_MOUNT_RETRY_S", "0.5"))
        except ValueError:
            retry_sleep = 0.5
    for attempt in range(3 if retry_sleep > 0 else 1):
        if not pending:
            break
        if attempt:
            time.sleep(retry_sleep)
        batch, pending = pending, []
        for name in batch:
            try:
                action(name)
                errors.pop(name, None)
                done.append(name)
            except Exception as exc:
                errors[name] = str(exc)
                if not shutdown and isinstance(exc, MissingMembersError):
                    pending.append(name)
    return {"unmounted": done, "errors": errors} if shutdown else {
        "mounted": done, "skipped": skipped, "errors": errors,
    }


mount_all = partial(_mount_batch, shutdown=False)
umount_all = partial(_mount_batch, shutdown=True)


# ---- Partitioning, formatting, attachment, creation ----

_PROTECTED_INACTIVE_FSTYPES = frozenset({"crypto_LUKS", "LVM2_member", "linux_raid_member"})
_PROTECTED_ESP_PARTTYPES = frozenset({"c12a7328-f81f-11d2-ba4b-00a0c93ec93b", "0xef"})


def _is_esp(node):
    return (str(node.get("parttype") or "").lower() in _PROTECTED_ESP_PARTTYPES
            or "efi system" in str(node.get("parttypename") or "").lower()
            or str(node.get("partlabel") or "").upper() in ("EFI", "ESP", "EFI SYSTEM PARTITION"))


def validate_target_device(path, node, kinds, ancestors, live, *, writing=True):
    """The shared preconditions for storage and installer target selection."""
    kind = node.get("type")
    if kind not in kinds:
        reason = ({("disk",): _("not a whole disk"), ("part",): _("not a partition")}.get(kinds)
                  or _("unexpected block device type {kind}").format(kind=kind))
        raise ValueError(f"{path}: {reason}")
    if ancestors & live:
        raise ValueError(_("{path}: on the running system's or the live medium's disk").format(path=path))
    if writing and node.get("ro"):
        raise ValueError(_("{path}: read-only").format(path=path))


def check_attach_target(node):
    """A data volume must not consume a system partition."""
    if (_is_esp(node) or str(node.get("fstype") or "").strip() == "swap"
            or "swap" in str(node.get("parttypename") or "").lower()):
        raise StorageError(_("{path} cannot be attached (swap or EFI partition)").format(path=node["path"]))


def protected_content(nodes: Iterable[dict[str, Any]]) -> str:
    """What keeps a disk that is not in use from being formatted: of its flattened NODES (the
    disk and its partitions), the first that another system or a closed stack still needs."""
    for node in nodes:
        if (fstype := node.get("fstype")) in _PROTECTED_INACTIVE_FSTYPES:
            return _("{path} holds {fs}").format(path=node["path"], fs=fstype)
        if _is_esp(node):
            return _("{path} is an EFI System Partition").format(path=node["path"])
    return ""


def _ensure_safe_target_disks(
    devs: list[str], *, mode: str, cfg: dict[str, Any], blockdevices: list[dict[str, Any]],
    winmaint_uuids: set[str] | frozenset[str] = frozenset(), writing=True,
) -> tuple[list[dict[str, Any]], set[str]]:
    """Validate candidate devices are real, non-system, unmanaged, and distinct."""
    by_path = {d["path"]: d for d in flatten_blockdevices(blockdevices) if d.get("path")}
    sys_reasons = _disk_system_reasons(blockdevices, cfg["volumes"], winmaint_uuids)
    medium_disks = {os.path.realpath(d) for d in live_medium_disks()}
    resolved_nodes, parent_disks, seen_devs = [], set(), set()

    for raw in devs:
        dpath = os.path.realpath(raw) if os.path.exists(raw) else raw
        node = by_path.get(dpath) or by_path.get(raw)
        if node is None:
            raise StorageError(f"block device not found: {raw}")
        canonical = node["path"]
        if canonical in seen_devs:
            raise StorageError(f"duplicate device specified: {canonical}")
        seen_devs.add(canonical)
        top_disk = node.get("_top_disk") or canonical
        top_node = by_path.get(top_disk) or node
        if _is_virtual_disk(str(top_node.get("kname") or os.path.basename(top_disk))):
            raise StorageError(f"refusing virtual/eMMC-boot device {canonical}")
        if _is_removable_disk(top_node):
            raise StorageError(f"refusing removable/external device {canonical}")
        try:
            validate_target_device(canonical, node, ("part", "disk") if mode == "attach" else ("disk",),
                                   {os.path.realpath(top_disk)}, medium_disks, writing=writing)
        except ValueError as exc:
            raise StorageError(str(exc)) from exc
        reasons = sys_reasons.get(top_disk, [])
        if mode in ("format", "array"):
            if WINMAINT_REASON in reasons:
                raise StorageError(f"refusing to format {canonical}: it holds Maintenance Windows partitions (locachy-winmaint); formatting would erase Windows")
            if reasons:
                raise StorageError(f"refusing to format protected/in-use disk {canonical}: {', '.join(reasons)}")
            if content := protected_content(d for d in by_path.values() if d["_top_disk"] == top_disk):
                raise StorageError(_("refusing to format {disk}: {content}. If nothing on it is needed any more, clear it first: "
                                     "sudo wipefs -a {disk}").format(disk=canonical, content=content))
        elif mode == "attach":
            if is_winmaint_partition(node, winmaint_uuids) or (node.get("type") == "disk" and WINMAINT_REASON in reasons):
                raise StorageError(f"refusing to attach {canonical}: it is or holds a Maintenance Windows partition (locachy-winmaint)")
            if non_vol := [r for r in reasons if not r.startswith(("volume:", IN_USE_PREFIX)) and r != WINMAINT_REASON]:
                raise StorageError(f"refusing to attach partition on system disk {top_disk}: {', '.join(non_vol)}")
            if busy := busy_nodes(node):
                raise StorageError(f"refusing to attach {canonical}: {busy_reason(*busy[0])}")
            part, nuuid = (str(node.get(k) or "").lower() for k in ("partuuid", "uuid"))
            identifiers = (("part_uuid", part), ("luks_uuid", nuuid), ("fs_uuid", nuuid))
            for key, uuid, name in _volume_ids(cfg["volumes"]):
                if (key, uuid) in identifiers:
                    raise StorageError(f"device {canonical} is already registered in volume {name!r}")
            check_attach_target(node)
        if mode == "array" and top_disk in parent_disks:
            raise StorageError(f"refusing to put two members from the same physical disk ({top_disk}) into a btrfs-array")
        parent_disks.add(top_disk)
        resolved_nodes.append(node)
    return resolved_nodes, parent_disks


def partition_tail(first_lba: int, last_lba: int, ends: Iterable[int], *, alignment: int = 1) -> tuple[int, int]:
    """Return free sectors and starting LBA from inclusive GPT bounds/partition ends."""
    end = max(ends, default=None)
    start = max(alignment, first_lba) if end is None else ((end + alignment) // alignment) * alignment
    return max(0, last_lba - start + 1), start


def free_tail_bytes(dev: dict[str, Any], *, alignment_bytes: int = 1) -> int | None:
    """Infer GPT bounds. lsblk START is in 512-byte units, not logical sectors."""
    log = int(dev.get("log-sec") or 512)
    entries = GPT_ENTRY_BYTES // log
    total = int(dev.get("size") or 0) // log
    first = 2 + entries
    ends = [first - 1]
    for child in dev.get("children") or []:
        if child.get("type") == "part":
            if child.get("start") is None:
                return None
            ends.append(int(child["start"]) * 512 // log + int(child.get("size") or 0) // log - 1)
    return partition_tail(first, total - entries - 2, ends, alignment=max(1, alignment_bytes // log))[0] * log


def format_plan(size_bytes: int, log_sec: int | None, reserve_mib: int = 0) -> dict[str, Any]:
    """Partition layout for mode=format: whole disk, or all but a 1 MiB-aligned reserved tail."""
    if not isinstance(reserve_mib, int) or isinstance(reserve_mib, bool):
        raise StorageError("--reserve-tail-mib must be an integer")
    if reserve_mib < 0:
        raise StorageError("--reserve-tail-mib must be 0 or more")
    log = int(log_sec or 512)
    if log not in (512, 4096):
        raise StorageError(f"unsupported logical sector size: {log}")
    total, align, entries = int(size_bytes) // log, PART_ALIGN_BYTES // log, GPT_ENTRY_BYTES // log
    first, last_usable = align, total - entries - 2
    full_disk = reserve_mib == 0
    end = last_usable if full_disk else ((last_usable + 1 - reserve_mib * PART_ALIGN_BYTES // log) // align) * align - 1
    size_sectors = end - first + 1
    if size_sectors * log < MIN_VOLUME_BYTES:
        raise StorageError(f"reserving {reserve_mib} MiB leaves less than 1 GiB for the volume on a {size_bytes}-byte disk")
    return {
        "full_disk": full_disk, "start_lba": first, "end_lba": end, "size_sectors": size_sectors,
        "size_bytes": size_sectors * log, "reserved_tail_bytes": (total - (end + 1) - (entries + 1)) * log, "log_sec": log,
    }


def _partition_single_gpt(disk: str, part_name: str, plan: dict[str, Any] | None = None) -> tuple[str, str]:
    """Create a fresh GPT table with one Linux data partition; returns (part_path, part_uuid)."""
    _run(["wipefs", "--all", "--force", disk], check=True, timeout=60)
    bounds = "" if plan is None or plan["full_disk"] else f"start={plan['start_lba']}, size={plan['size_sectors']}, "
    script = f'label: gpt\n{bounds}type={GPT_TYPE_LINUX_DATA}, name="{part_name}"\n'
    _run(["sfdisk", "--wipe", "always", disk], input_data=script, check=True, timeout=60)
    if shutil.which("udevadm"):
        _run(["udevadm", "settle", "--timeout=10"], check=False, timeout=15)
    part_path = lsys.partition_path(disk)
    deadline = time.monotonic() + 10.0
    while time.monotonic() < deadline and not os.path.exists(part_path):
        time.sleep(0.1)
    if not os.path.exists(part_path):
        raise StorageError(f"partition device did not appear: {part_path}")
    part_uuid = lsys.probe_blkid(part_path, tag="PARTUUID", direct=False, output=_probe_output)
    if not part_uuid:
        raise StorageError(f"failed to read PARTUUID for new partition {part_path}")
    return part_path, part_uuid


def _format_luks_member(part_path: str, mapper: str, keyfile_host: Path, *,
                        label: str, passphrase_file: str = "") -> str:
    """Format a partition as LUKS2 with a 64-byte random keyfile (and optional recovery passphrase)."""
    _write_keyfile(keyfile_host, secrets.token_bytes(64))
    _run(["cryptsetup", "luksFormat", "--type", "luks2", "--batch-mode", "--label", label[:47],
          "--key-file", str(keyfile_host), part_path], check=True, timeout=180)
    if passphrase_file:
        if not Path(passphrase_file).is_file():
            raise StorageError(f"passphrase file not found: {passphrase_file}")
        _run(["cryptsetup", "luksAddKey", "--batch-mode", "--key-file", str(keyfile_host),
              part_path, str(passphrase_file)], check=True, timeout=180)
    luks_uuid = _run(["cryptsetup", "luksUUID", part_path], check=True, timeout=30).stdout.decode("utf-8").strip()
    if not luks_uuid:
        raise StorageError(f"failed to read LUKS UUID from {part_path}")
    _unlock_luks_member(part_path, mapper, str(keyfile_host))
    return luks_uuid


def _chown_fresh_filesystem(dev_path: str, fstype: str) -> None:
    """Chown root directory of freshly formatted ext4/btrfs volume to uid:gid 1000:1000."""
    uid, gid = _primary_user_uid_gid()
    with tempfile.TemporaryDirectory(prefix="locachy-vol-init-") as tmp:
        _run(["mount", "-t", fstype, dev_path, tmp], check=True, timeout=60)
        try:
            os.chown(tmp, uid, gid)
            os.chmod(tmp, 0o755)
        finally:
            _run(["umount", tmp], check=True, timeout=60)


def create_volume(
    *, name: str, mode: str, role: str, devs: list[str], fs: str = "ext4", raid: str = "raid1",
    encrypt: str = "auto", passphrase_file: str = "", keyfile: str = "",
    root: str | os.PathLike[str] | None = None, no_mount: bool = False, auto_mount: bool = True,
    mount_options: str = "", blockdevices: list[dict[str, Any]] | None = None, reserve_tail_mib: int = 0,
    target_devices=None, before_format=None,
) -> dict[str, Any]:
    """Create (format/array) or attach an existing partition as a LOCachy storage volume."""
    validate_volume_name(name)
    array = mode == "array"
    fs = "btrfs" if array else fs
    meta_profile = _volume_layout(mode, None if mode == "attach" else fs, raid, role,
                                  "none" if encrypt == "auto" else encrypt, len(devs))
    options = _validated_extra_mount_options(mount_options)
    is_target_install = root is not None and str(Path(root)) != "/"
    if reserve_tail_mib and mode != "format":
        raise StorageError("--reserve-tail-mib applies only to --mode format")

    with _lock_volumes(root):
        cfg = load_config(root=root)
        if any(v["name"] == name for v in cfg["volumes"]):
            raise StorageError(f"volume already exists: {name}")
        tree = blockdevices if blockdevices is not None else probe_lsblk()
        nodes, _tree = _ensure_safe_target_disks(devs, mode=mode, cfg=cfg, blockdevices=tree,
                                          winmaint_uuids=winmaint_part_uuids(root), writing=mode != "attach")
        if mode == "attach" and nodes[0].get("ro") and (
                (nodes[0].get("fstype") == "crypto_LUKS" and passphrase_file and not keyfile)
                or (not (no_mount or is_target_install) and not _readonly_mount(options))):
            raise StorageError(_("{path}: read-only").format(path=nodes[0]["path"]))
        enc_resolved = ("luks" if root_is_encrypted(tree) else "none") if encrypt == "auto" else encrypt
        plans = [format_plan(int(n.get("size") or 0), n.get("log-sec"), reserve_tail_mib) for n in nodes] if mode == "format" else [None] * len(nodes)
        if mode != "attach" and enc_resolved == "luks" and passphrase_file and not Path(passphrase_file).is_file():
            raise StorageError(f"passphrase file not found: {passphrase_file}")
        for tool in ("sfdisk", f"mkfs.{fs}", *(("cryptsetup",) if enc_resolved == "luks" else ())) if mode != "attach" else ():
            if not shutil.which(tool):
                raise StorageError(_("required tool not found: {tool}").format(tool=tool))
        expected = target_devices or {}
        for raw in devs:
            require_device_identity(raw, expected.get(raw))
        kdir_host = _resolved_path(root, DEFAULT_KEYS_DIR, env_vars=("LOCACHY_KEYS_DIR",))
        opened_mappers: list[str] = []
        try:
            record_dir = Path(DEFAULT_KEYS_DIR) if is_target_install else kdir_host
            targets, members = [], []
            part_ids = {}
            for idx, (raw, node, plan) in enumerate(zip(devs, nodes, plans)):
                path, suffix = node["path"], (f"-{idx}" if array else "")
                identity = expected.get(raw)
                require_device_identity(path, identity)
                if mode == "attach":
                    part_uuid, use_luks = str(node.get("partuuid") or ""), node.get("fstype") == "crypto_LUKS"
                else:
                    use_luks = enc_resolved == "luks"
                    if idx == 0 and before_format is not None:
                        before_format()
                    path, part_uuid = _partition_single_gpt(path, f"locachy-{name}{suffix}", *(plan,) if plan is not None else ())
                    if identity is not None:
                        parent_seq = identity[0]
                        identity = device_identity(path)
                        if identity != [parent_seq, "1", part_uuid.lower()]:
                            raise StorageError(_("new partition {path} is not on the checked target disk").format(path=path))
                part_ids[path] = identity
                member = dict(part_uuid=part_uuid, luks_uuid="", mapper="", keyfile="")
                if use_luks:
                    mapper, host_key = f"locachy-vol-{name}-{idx}", kdir_host / f"vol-{name}-{idx}.key"
                    if mode != "attach":
                        require_device_identity(path, identity)
                        luks_uuid = _format_luks_member(path, mapper, host_key, label=f"locachy-vol-{name}{suffix}",
                                                        passphrase_file=passphrase_file)
                        path = f"/dev/mapper/{mapper}"
                    else:
                        if not (secret := keyfile or passphrase_file):
                            raise StorageError(f"attaching LUKS2 partition {path} requires --keyfile or --passphrase-file")
                        if not Path(secret).is_file():
                            raise StorageError(f"{'keyfile' if keyfile else 'passphrase file'} not found: {secret}")
                        new_key = host_key.with_name(host_key.name + ".new")  # published once it opens the volume
                        _write_keyfile(new_key, Path(keyfile).read_bytes() if keyfile else secrets.token_bytes(64))
                        try:
                            require_device_identity(path, identity)
                            _run(["cryptsetup", "open", "--test-passphrase", "--type", "luks2", "--disable-external-tokens",
                                  "--key-file", str(new_key), path] if keyfile else
                                 ["cryptsetup", "luksAddKey", "--batch-mode", "--key-file", passphrase_file, path, str(new_key)],
                                 check=True, timeout=180)
                            _write_keyfile(host_key, new_key.read_bytes())
                        finally:
                            new_key.unlink(missing_ok=True)
                        luks_uuid = str(node.get("uuid") or "")
                        path = _unlock_luks_member(path, mapper, str(host_key), readonly=bool(node.get("ro")) or _readonly_mount(options))
                    opened_mappers.append(mapper)
                    member.update(luks_uuid=luks_uuid, mapper=mapper, keyfile=str(record_dir / host_key.name))
                targets.append(path)
                members.append(member)
            target = targets[0]
            if mode == "attach":
                if members[0]["mapper"]:
                    fs, fs_uuid = (lsys.probe_blkid(target, tag=tag, direct=False, output=_probe_output)
                                   for tag in ("TYPE", "UUID"))
                    if fs not in VALID_FS:
                        raise StorageError(f"unsupported filesystem {fs!r} inside LUKS2 partition {nodes[0]['path']}")
                else:
                    fs, fs_uuid = (str(nodes[0].get(key) or "") for key in ("fstype", "uuid"))
                    if fs not in VALID_FS:
                        raise StorageError(f"cannot attach {target}: unsupported or missing filesystem ({fs!r})")
            else:
                cmd = (["mkfs.ext4", "-F", "-L", name[:16]] if fs == "ext4" else
                       ["mkfs.btrfs", "-f", "-L", name[:255], *(["-d", raid, "-m", meta_profile] if array else [])])
                for path, identity in part_ids.items():
                    require_device_identity(path, identity)
                _run([*cmd, *targets], check=True, timeout=300)
                if not (fs_uuid := lsys.probe_blkid(target, tag="UUID", direct=False, output=_probe_output)):
                    raise StorageError(f"failed to read {'btrfs filesystem' if array else 'filesystem'} UUID on {target}")
                if array:
                    _run(["btrfs", "device", "scan", *targets], check=False, timeout=60)
                _chown_fresh_filesystem(target, fs)
            vol = validate_volume_entry({
                "name": name, "topology": "btrfs-array" if array else "single", "fs": fs,
                "raid": raid if array else "", "role": role,
                "encrypt": "luks" if members[0]["mapper"] else "none", "auto_mount": auto_mount,
                "fs_uuid": fs_uuid, "members": members, "mount_options": mount_options, "created_at": lsys.utc_now(),
            })
            cfg["volumes"].append(vol)
            save_config(cfg, root=root)
        except Exception as error:
            # Keep the keys: a failed publish does not undo LUKS formatting or enrollment.
            failures = []
            for mapper in opened_mappers:
                try:
                    _close_luks_member(mapper)
                except StorageError as exc:
                    failures.append(f"{mapper}: {exc}")
            if failures:
                raise StorageError(_("{error}; failed to close LUKS mappers: {failures}").format(
                    error=error, failures="; ".join(failures))) from error
            raise
        if no_mount or is_target_install:
            for mapper in opened_mappers:
                try:
                    _close_luks_member(mapper)
                except StorageError as exc:
                    raise StorageError(_("volume {name} is registered, but LUKS mapper {mapper} did not close: {error}")
                                       .format(name=name, mapper=mapper, error=exc)) from exc
    if not no_mount and not is_target_install:
        mount_volume(name)
    return vol


# ---- Mutating operations ----

def _set_volume(field, name, value, *, root=None):
    validate_volume_name(name)
    val = validate_role(value) if field == "role" else bool(value)
    with _lock_volumes(root):
        cfg = load_config(root=root)
        target = next((vol for vol in cfg["volumes"] if vol["name"] == name), None)
        if target is None:
            raise StorageError(f"volume not found: {name}")
        live_role = field == "role" and (root is None or Path(root) == Path("/"))
        revokes_compute = field == "role" and val == "data" and target["role"] != "data"
        with _compute_maintenance_lock("set-role") if live_role and revokes_compute else nullcontext():
            if field == "role" and val == "data" and read_rc_value("compute_storage", root=root) == name:
                raise StorageError(f"volume {name!r} is configured as compute_storage; clear or change compute_storage before setting role='data'")
            if live_role and revokes_compute and (guests := _compute_workloads_active(names=True)):
                raise StorageError(_("cannot set role='data' for {volume}: running compute guests: {guests}. "
                                     "Stop all running compute guests before changing this role.")
                                   .format(volume=name, guests=", ".join(guests)))
            mounted = live_role and mountinfo_for(mp := volume_mountpoint(name), exact=True, strict=True)
            try:
                if mounted:
                    project_to_drives(name, mp) if val in ("data", "shared") else unproject_from_drives(name)
                target[field] = val
                save_config(cfg, root=root)
            except BaseException as error:
                if mounted:
                    try:
                        prev_role = get_volume(name, root=root)["role"]
                        project_to_drives(name, mp) if prev_role in ("data", "shared") else unproject_from_drives(name)
                    except Exception as rollback:
                        error.add_note(_("could not restore the projection for {name}: {error}").format(
                            name=name, error=rollback))
                raise
        return target


set_role = partial(_set_volume, "role")
set_auto_mount = partial(_set_volume, "auto_mount")


def _holds_compute_data(base: Path) -> bool:
    """Whether BASE has more than a fresh store: empty directories, locks and the catalog cache."""
    kinds = {"images", "envs", "vms", "jobs", "podman"}
    store = base / "podman"
    # Skip Podman only if both its indexes and its data directories are empty.
    with suppress(OSError, ValueError):
        if (all(locachy_config.read_json_record(store / f"vfs-{kind}/{kind}.json") == []
                for kind in ("containers", "images", "layers"))
                and not any(os.listdir(store / kept) for kept in ("vfs/dir", "volumes"))):
            kinds.remove("podman")
    errors: list[OSError] = []
    try:
        try:
            base_fd = lsys.open_dir_nofollow(base, err_cls=StorageError)
        except FileNotFoundError:
            return False
        with lsys.owned_fd(base_fd):
            for path, dirs, files, fd in os.fwalk(".", dir_fd=base_fd, onerror=errors.append):
                if path == ".":
                    dirs[:] = [n for n in dirs if n in kinds]
                    if kinds.intersection(files):
                        return True
                    files = []
                if (any(not stat.S_ISDIR(os.stat(n, dir_fd=fd, follow_symlinks=False).st_mode) for n in dirs)
                        or any((n != "catalog-cache.json" and not n.endswith(".lock"))
                               or not stat.S_ISREG(os.stat(n, dir_fd=fd, follow_symlinks=False).st_mode)
                               for n in files)):
                    return True
            if errors:
                raise errors[0]
    except OSError as exc:
        raise StorageError(f"cannot inspect compute storage at {base}: {exc}") from exc
    return False


def set_compute_storage(name: str, *, root: str | os.PathLike[str] | None = None) -> dict[str, Any]:
    """Select the default compute store without moving any data."""
    is_live = root is None or str(Path(root)) == "/"
    with _lock_volumes(root):
        target = "" if name in ("", "none") else name
        if target:
            vol, target_mp = resolve_compute_volume(target, root=root, require_mounted=is_live)
        current = read_rc_value("compute_storage", root=root)
        if target == current:
            return {"compute_storage": target, "changed": False}

        with _compute_maintenance_lock("set-compute-storage") if is_live else nullcontext():
            if is_live:
                if _compute_workloads_active():
                    raise StorageError("stop running compute environments and VMs before changing compute_storage")
                mp = volume_mountpoint(current) if current else None
                base = Path(DEFAULT_COMPUTE_BASE) if mp is None else mp / _VOLUME_PODMAN_SUBDIR.parent
                if (mp is None or mountinfo_for(mp, exact=True, strict=True) is not None) and _holds_compute_data(base):
                    raise StorageError(
                        f"compute storage at {base} already holds data; set-compute-storage only selects the default store "
                        "before it is populated and does not move existing data; back up or remove existing compute data first"
                    )
                if target:  # as mounting it does; a volume that cannot hold the store is refused here
                    prepare_podman_store(target_mp / _VOLUME_PODMAN_SUBDIR.parent, _primary_user_uid_gid())
                    if vol["role"] == "shared":
                        project_to_drives(target, target_mp)  # hides the store there
            write_rc_value("compute_storage", target, root=root)
        return {"compute_storage": target, "changed": True}


def remove_volume(
    name: str, *, wipe: bool = False, delete_key: bool = False,
    root: str | os.PathLike[str] | None = None, blockdevices: list[dict[str, Any]] | None = None,
) -> dict[str, Any]:
    """Detach (or wipe) a registered volume; detach preserves LUKS keyfiles by default."""
    validate_volume_name(name)
    is_live = root is None or str(Path(root)) == "/"
    with _lock_volumes(root):
        cfg = load_config(root=root)
        idx = next((i for i, v in enumerate(cfg["volumes"]) if v["name"] == name), -1)
        if idx < 0:
            raise StorageError(f"volume not found: {name}")
        vol = cfg["volumes"][idx]
        if read_rc_value("compute_storage", root=root) == name:
            if is_live:
                raise StorageError(f"volume {name!r} is the active compute_storage; clear or change compute_storage before removing the volume")
            write_rc_value("compute_storage", None, root=root)
        wiped_devs, keys_deleted, keys_kept = [], [], []
        if wipe and is_live:
            medium_disks = {os.path.realpath(disk) for disk in live_medium_disks()}
            tree = blockdevices if blockdevices is not None else probe_lsblk()
            nodes = {d["path"]: d for d in flatten_blockdevices(tree)}
            recorded = winmaint_part_uuids(root)
            for m in resolve_volume_members(vol, blockdevices=tree):
                if not m["device_path"]:  # not connected
                    continue
                node = nodes[m["device_path"]]
                if os.path.realpath(m["parent_disk"]) in medium_disks:
                    raise StorageError(_("refusing to wipe {path}: on the live medium's disk").format(path=m["device_path"]))
                if holds_winmaint_partition(node, recorded=recorded):
                    raise StorageError(f"refusing to wipe {m['device_path']}: it is a Maintenance Windows partition")
                wiped_devs.append(m["device_path"])
        if is_live:
            umount_volume(name, close_luks=True, _locked=True)
        for path in wiped_devs:
            _run(["wipefs", "--all", "--force", path], check=True, timeout=60)
        for mem in vol["members"]:
            if not (kf := mem.get("keyfile", "")):
                continue
            kf_path = Path(kf) if is_live else _resolved_path(root, kf)
            if kf_path.is_file():
                if wipe or delete_key:
                    kf_path.unlink()
                    keys_deleted.append(str(kf_path))
                else:
                    keys_kept.append(str(kf_path))
        del cfg["volumes"][idx]
        save_config(cfg, root=root)
        return {"name": name, "removed": True, "wiped_devices": wiped_devs, "keys_deleted": keys_deleted, "keys_kept": keys_kept}


# ---- Status & health reporting ----


def _btrfs_device_stats(mp: Path) -> dict[str, Any] | None:
    """Each device's error counters, from btrfs' lines "[DEVICE].COUNTER  NUMBER"; None when it prints none."""
    stats: dict[str, dict[str, int]] = {}
    for line in _probe_output(["btrfs", "device", "stats", str(mp)], quiet=True).splitlines():
        if m := re.fullmatch(r"\[([^\]]+)\]\.([A-Za-z0-9_]+)\s+([0-9]+)", line.strip()):
            stats.setdefault(m[1], {})[m[2]] = int(m[3])
    return {"devices": stats, "total_errors": sum(sum(counters.values()) for counters in stats.values())} if stats else None


def status_report(root: str | os.PathLike[str] | None = None, *,
                  blockdevices: list[dict[str, Any]] | None = None) -> dict[str, Any]:
    """Build full structured JSON status report of volumes, disks, and compute_storage."""
    tree = blockdevices if blockdevices is not None else probe_lsblk()
    cfg = load_config(root=root)
    enc_root, active_compute, is_live = root_is_encrypted(tree), read_rc_value("compute_storage", root=root), root is None or str(Path(root)) == "/"

    vol_reports: list[dict[str, Any]] = []
    for vol in cfg["volumes"]:
        name, mp = vol["name"], volume_mountpoint(vol["name"], root=root)
        mounted, drives_p, drives_projected = is_live and is_mountpoint(mp), "", False
        errors, members_info = [], []
        if is_live and (leaf := _drives_path(name)) is not None:
            drives_p = str(leaf)
            try:
                drives_projected = _drives_projection(leaf, mp) is not None
            except StorageError as exc:
                errors.append(str(exc))
        try:
            members_info = resolve_volume_members(vol, blockdevices=tree)
        except StorageError as exc:
            errors.append(str(exc))
        still_open = [m["mapper"] for m in members_info if m["mapper_open"]] if is_live and not mounted else []

        present_count, total_count = sum(1 for m in members_info if m["present"]), len(vol["members"])
        degraded = bool(members_info) and 0 < present_count < total_count
        health = ("error" if errors else "still open" if still_open else "missing" if (bool(members_info) and present_count == 0)
                  else "degraded" if degraded else "healthy")
        if still_open:
            errors.append(_("not mounted, but its LUKS mapping is still open: {mappers}").format(mappers=", ".join(still_open)))
        usage = {"total_bytes": 0, "used_bytes": 0, "avail_bytes": 0}
        if mounted:
            with suppress(OSError):
                sv = os.statvfs(mp)
                usage = {"total_bytes": sv.f_frsize * sv.f_blocks,
                         "used_bytes": max(0, sv.f_frsize * (sv.f_blocks - sv.f_bfree)),
                         "avail_bytes": sv.f_frsize * sv.f_bavail}
        btrfs_stats = None
        if mounted and vol["fs"] == "btrfs":
            btrfs_stats = _btrfs_device_stats(mp)
            if btrfs_stats is None:
                health = "unknown" if health == "healthy" else health
                print(f"locachy-storage: warning: failed to probe btrfs device stats for {name} ({mp})", file=sys.stderr)
            elif btrfs_stats.get("total_errors", 0) > 0 and health == "healthy":
                health = "io-errors"

        vol_reports.append({
            **{k: vol[k] for k in ("name", "topology", "fs", "raid", "role", "encrypt", "auto_mount", "fs_uuid", "mount_options", "created_at")},
            "mountpoint": str(mp), "mounted": mounted,
            "drives_path": drives_p if vol["role"] in ("data", "shared") else "",
            "drives_projected": drives_projected, "health": health, "degraded": degraded, "error": "; ".join(errors),
            "members_present": present_count, "members_total": total_count, "members": members_info,
            "usage": usage, "btrfs_stats": btrfs_stats,
            "keyfile_on_encrypted_root": enc_root if vol["encrypt"] == "luks" else None,
        })

    return {
        "schema": SCHEMA_VERSION, "root_encrypted": enc_root, "compute_storage": active_compute,
        "storage_root": str(storage_root_path(root=root)), "volumes": vol_reports,
        "available_disks": list_disks(root=root, blockdevices=tree, include_system=False),
    }


# ---- Compute integration helpers ----

def resolve_compute_volume(
    name: str,
    *,
    require_mounted: bool = True,
    root: str | os.PathLike[str] | None = None,
) -> tuple[dict[str, Any], Path]:
    """Validate that a named volume exists, allows compute access, and is mounted."""
    vol = get_volume(name, root=root)
    if vol is None:
        raise StorageError(f"storage volume not found: {name!r}")
    if vol["role"] not in ("shared", "compute"):
        raise StorageError(
            f"storage volume {name!r} has role={vol['role']!r}; compute access requires role 'shared' or 'compute'"
        )
    mp = volume_mountpoint(name, root=root)
    if require_mounted and not is_mountpoint(mp):
        raise StorageError(f"storage volume {name!r} is not mounted at {mp}")
    return vol, mp


def parse_compute_volume_spec(spec: str) -> dict[str, str]:
    """Parse NAME[:CONTAINER_PATH[:ro|rw]] for locachy-compute --volume."""
    if not spec or not isinstance(spec, str):
        raise StorageError("empty volume spec")
    parts = spec.split(":")
    if len(parts) > 3:
        raise StorageError(f"invalid volume spec {spec!r}; expected NAME[:CONTAINER_PATH[:ro|rw]]")
    name = validate_volume_name(parts[0])
    target = parts[1] if len(parts) >= 2 and parts[1] else f"/volumes/{name}"
    mode = parts[2] if len(parts) == 3 else "rw"
    if mode not in ("ro", "rw"):
        raise StorageError(f"invalid volume mode {mode!r}; expected ro or rw")
    if not os.path.isabs(target):
        raise StorageError(f"container path must be absolute: {target!r}")
    norm_target = os.path.normpath(target)
    if norm_target == "/" or ".." in norm_target.split("/"):
        raise StorageError(f"invalid container path: {target!r}")
    return {"name": name, "target": norm_target, "mode": mode}


# ---- Installer CLI spec parser ----

def parse_volume_spec(raw: str, *, encrypt_root: bool = False) -> dict[str, Any]:
    """Parse one --extra-volume specification; batch constraints belong to the installer.

    Supported formats:
      name=data,mode=format,dev=/dev/nvme1n1,fs=ext4,role=shared,encrypt=auto
      name=archive,mode=attach,dev=/dev/nvme1n1p1,role=shared
      name=pool,mode=array,devs=/dev/nvme1n1+/dev/nvme2n1,raid=raid1,role=compute,encrypt=auto
    """
    if not isinstance(raw, str) or not raw.strip():
        raise StorageError("empty install volume spec")
    kv: dict[str, str] = {}
    for item in raw.split(","):
        k, sep, v = (field.strip() for field in item.partition("="))
        if not sep or not k:
            raise StorageError(f"invalid install spec token {item!r}; expected key=value")
        if k in kv:
            raise StorageError(f"duplicate key {k!r} in install spec: {raw!r}")
        kv[k] = v

    if unknown := kv.keys() - {"name", "mode", "dev", "devs", "fs", "raid", "role", "encrypt", "compute_storage"}:
        raise StorageError(f"unknown key(s) in install spec: {', '.join(sorted(unknown))}")

    name = validate_volume_name(kv.get("name", ""))
    mode = kv.get("mode", "")
    defaults = {"array": ("btrfs", "raid1", "auto"), "format": ("ext4", "", "auto"), "attach": ("", "", "none")}
    if mode not in defaults:
        raise StorageError(f"install spec {name!r}: invalid mode {mode!r}; expected format, attach, or array")
    role = kv.get("role", "shared")

    compute_storage = kv.get("compute_storage", "0")
    if compute_storage not in ("0", "1"):
        raise StorageError(_("install spec {name!r}: compute_storage must be 0 or 1").format(name=name))
    if compute_storage == "1" and role not in ("shared", "compute"):
        raise StorageError(_("install spec {name!r}: compute_storage=1 requires role 'shared' or 'compute'").format(name=name))

    if mode == "array":
        if "dev" in kv:
            raise StorageError(_("install spec {name!r}: mode=array requires devs=DEV1+DEV2..., not dev").format(name=name))
        devs = [part.strip() for part in kv.get("devs", "").split("+") if part.strip()]
    else:
        if "devs" in kv or "raid" in kv:
            raise StorageError(_("install spec {name!r}: mode={mode} does not accept devs or raid").format(name=name, mode=mode))
        devs = [kv.get("dev", "")]
    if not devs or any(not dev.startswith("/dev/") or dev == "/dev/" for dev in devs):
        raise StorageError(_("install spec {name!r}: expected device paths under /dev/").format(name=name))
    if len(set(devs)) != len(devs):
        raise StorageError(_("install spec {name!r}: duplicate device in array devs").format(name=name))

    fs, raid, encrypt = (kv.get(k, default) for k, default in zip(("fs", "raid", "encrypt"), defaults[mode]))
    if mode == "attach":
        if "fs" in kv or encrypt not in ("", "auto", "none"):
            raise StorageError(_("install spec {name!r}: mode=attach preserves the existing filesystem and encryption").format(name=name))
        encrypt = "none"
    effective = ("luks" if encrypt_root else "none") if encrypt == "auto" else encrypt
    _volume_layout(mode, None if mode == "attach" else fs, raid, role, effective, len(devs))
    return {
        "name": name, "mode": mode, "devs": devs, "fs": fs, "raid": raid, "role": role, "encrypt": encrypt,
        "effective_encrypt": effective, "compute_storage": compute_storage == "1",
    }
