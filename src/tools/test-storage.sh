#!/bin/sh
# End-to-end rootless tests for LOCachy multi-disk storage volumes
# (locachy_storage.py + locachy-storage + real mkfs.ext4 / mkfs.btrfs profiles).
# Runs on Linux without root privileges or host mutations.
set -eu
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
if [ "$(uname -s)" != Linux ]; then
    echo "SKIP: test-storage.sh requires Linux"
    exit 77
fi
if [ $# -ge 1 ]; then
    mkdir -p "$1"
    out=$(CDPATH= cd -- "$1" && pwd)
else
    out=$(mktemp -d "${TMPDIR:-/tmp}/locachy-storage-test.XXXXXX")
    trap 'rm -rf "$out"' EXIT
fi

fails=0
note() {
    echo "$1: $2"
    [ "$1" != FAIL ] || fails=$((fails + 1))
}

python3 -I -B -c 'import ast, sys
for path in sys.argv[1:]:
    ast.parse(open(path, encoding="utf-8").read(), path)' \
    "$src/link/locachy_sys.py" "$src/link/locachy_storage.py" "$src/link/locachy-storage" "$src/link/locachy-compute"
note PASS "syntax: locachy_sys.py, locachy_storage.py, locachy-storage, locachy-compute parse cleanly"

cat >"$out/driver.py" <<'PYEOF'
import contextlib
import errno
import fcntl
from functools import partial
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import sys
import time
from unittest.mock import ANY, Mock, call, patch

OUT = Path(sys.argv[1])
SRC = Path(sys.argv[2])
CLI = str(SRC / "link" / "locachy-storage")

spec = importlib.util.spec_from_file_location("locachy_storage", SRC / "link" / "locachy_storage.py")
st = importlib.util.module_from_spec(spec)
spec.loader.exec_module(st)
# Do not use real boot markers or holder IDs when the test supplies fake devices.
st.ARCHISO_DIR = OUT / "no-archiso"
st.MEDIUM_DISK = st.ARCHISO_DIR / "medium-disk"
st.SYS_DEV_BLOCK = OUT / "no-sys-dev-block"

fails = 0


def check(name, ok, detail=""):
    global fails
    print(("PASS" if ok else "FAIL") + ": " + name + ("" if ok or not detail else " -- " + detail), flush=True)
    if not ok:
        fails += 1


def shared_lock_available(path):
    with path.open("r") as fd:
        try:
            fcntl.flock(fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
        except BlockingIOError:
            return False
    return True


def expect_error(name, fn, substr=""):
    try:
        fn()
    except st.StorageError as exc:
        ok = (not substr) or (substr.lower() in str(exc).lower())
        check(name, ok, f"got: {exc}")
        return
    except Exception as exc:
        check(name, False, f"unexpected exception {type(exc).__name__}: {exc}")
        return
    check(name, False, "expected StorageError, succeeded instead")


manifest = OUT / "owned-volumes.json"
manifest.unlink(missing_ok=True)
owned = [sys.executable, CLI, "owned-uuids", "--manifest", str(manifest)]
res = subprocess.run(owned, capture_output=True, text=True, timeout=5)
check("owned-uuids: missing manifest is empty", res.returncode == 0 and res.stdout == "", res.stderr)
manifest.write_text(json.dumps({"schema": 1, "volumes": [{
    "name": "archive", "role": "data", "topology": "single", "fs": "ext4", "encrypt": "luks",
    "auto_mount": False, "fs_uuid": "CCCC-0003",
    "members": [{"part_uuid": "AAAA-0001", "luks_uuid": "BBBB-0002", "mapper": "locachy-vol-archive-1"}],
}]}))
res = subprocess.run(owned, capture_output=True, text=True, timeout=5)
check("owned-uuids: all three identifiers, one per line, even with auto_mount=false",
      res.returncode == 0 and res.stdout == "aaaa-0001\nbbbb-0002\ncccc-0003\n", res.stderr)
for message, payload in (
    ("duplicate key", '{"schema":1,"volumes":[{}],"volumes":[]}'),
    ("must be a list", '{"schema":1,"volumes":{}}'),
    ("invalid fs_uuid", '{"schema":1,"volumes":[{"name":"v","role":"data","topology":"single",'
                        '"fs":"ext4","fs_uuid":1234,"members":[{}]}]}'),
    ("exceeds", " " * (st.VOLUMES_MAX_BYTES + 1)),
):
    manifest.write_text(payload)
    res = subprocess.run(owned, capture_output=True, text=True, timeout=5)
    check(f"owned-uuids: {message} is reported without partial output",
          res.returncode != 0 and res.stdout == "" and message in res.stderr, res.stderr)

subid_file = OUT / "subid-fixture"
subid_file.write_text("\n#ignored:1:2\noperator:100000:10\n1234:200000:20\n"
                      "other:300000:30\noperator:-1:1\noperator:9:0\noperator:invalid:9\n"
                      "operator:9:9:extra\n", encoding="utf-8")
check("subids: accepts valid ranges only and treats a missing file as empty",
      st.lsys.subid_ranges(subid_file) == [("operator", 100000, 10), ("1234", 200000, 20), ("other", 300000, 30)]
      and st.lsys.subid_ranges(OUT / "no-subid-file") == [])
with patch.object(st.lsys.pwd, "getpwuid", return_value=Mock(pw_name="operator")):
    check("subids: matches username and numeric UID, returning half-open bounds",
          st.lsys.operator_subid_bounds(1234, "uid", path=subid_file) == [(100000, 100010), (200000, 200020)])
with patch.object(st.lsys.pwd, "getpwuid", side_effect=KeyError):
    check("subids: unknown account still matches its numeric UID",
          st.lsys.operator_subid_bounds(1234, "gid", path=subid_file) == [(200000, 200020)])

# 1. Schema validation: invalid names, roles, topologies, RAID constraints
expect_error("schema: rejects uppercase/slash volume name",
             lambda: st.validate_volume_name("Bad/Name"))
expect_error("schema: rejects '..' volume name",
             lambda: st.validate_volume_name(".."))
expect_error("schema: rejects invalid role",
             lambda: st.validate_role("desktop"))
expect_error("schema: rejects btrfs-array with non-btrfs fs",
             lambda: st.validate_volume_entry({
                 "name": "arr", "topology": "btrfs-array", "fs": "ext4", "raid": "raid1",
                 "role": "shared", "encrypt": "none", "auto_mount": True, "fs_uuid": "1111-2222",
                 "members": [
                     {"part_uuid": "aaaa-1111", "luks_uuid": "", "mapper": "", "keyfile": ""},
                     {"part_uuid": "aaaa-2222", "luks_uuid": "", "mapper": "", "keyfile": ""},
                 ],
             }), "btrfs")
expect_error("schema: rejects btrfs-array raid10 with fewer than 4 members",
             lambda: st.validate_volume_entry({
                 "name": "arr10", "topology": "btrfs-array", "fs": "btrfs", "raid": "raid10",
                 "role": "compute", "encrypt": "none", "auto_mount": True, "fs_uuid": "1111-2222",
                 "members": [
                     {"part_uuid": "aaaa-1111", "luks_uuid": "", "mapper": "", "keyfile": ""},
                     {"part_uuid": "aaaa-2222", "luks_uuid": "", "mapper": "", "keyfile": ""},
                 ],
             }), "at least 4")
check("btrfs-profile: raid0/single still uses raid1 metadata",
      st.btrfs_metadata_profile("raid0", 2) == "raid1"
      and st.btrfs_metadata_profile("single", 2) == "raid1"
      and st.btrfs_metadata_profile("raid1", 3) == "raid1c3")

# 2. Multi-disk fixture: NVMe renumbering swap + duplicate UUID fail-closed + same-parent-disk RAID rejection
fixture_a = {
    "blockdevices": [
        {
            "path": "/dev/nvme0n1", "name": "/dev/nvme0n1", "kname": "nvme0n1", "type": "disk",
            "pkname": None, "partuuid": None, "uuid": None, "fstype": None, "label": None,
            "size": 512000000000, "model": "OS-NVMe", "serial": "S0", "tran": "nvme",
            "mountpoints": [None], "ro": False, "rm": False,
            "children": [
                {
                    "path": "/dev/nvme0n1p1", "type": "part", "pkname": "nvme0n1",
                    "partuuid": "00000000-0000-0000-0000-000000000001", "uuid": "EFI-1",
                    "fstype": "vfat", "label": "ESP", "size": 536870912, "mountpoints": ["/efi"],
                },
                {
                    "path": "/dev/nvme0n1p2", "type": "part", "pkname": "nvme0n1",
                    "partuuid": "00000000-0000-0000-0000-000000000002", "uuid": "ROOT-LUKS-1",
                    "fstype": "crypto_LUKS", "label": "locachy-crypt", "size": 500000000000,
                    "mountpoints": [None],
                    "children": [
                        {
                            "path": "/dev/mapper/locachy-root", "type": "crypt", "fstype": "ext4",
                            "uuid": "ROOT-FS-1", "mountpoints": ["/"],
                        }
                    ],
                },
            ],
        },
        {
            "path": "/dev/nvme1n1", "name": "/dev/nvme1n1", "kname": "nvme1n1", "type": "disk",
            "pkname": None, "partuuid": None, "uuid": None, "fstype": None, "label": None,
            "size": 2000000000000, "model": "Data-NVMe-A", "serial": "SA", "tran": "nvme",
            "mountpoints": [None], "ro": False, "rm": False,
            "children": [
                {
                    "path": "/dev/nvme1n1p1", "type": "part", "pkname": "nvme1n1",
                    "partuuid": "aaaaaaaa-1111-2222-3333-444444444444",
                    "uuid": "ffffffff-1111-2222-3333-444444444444",
                    "fstype": "crypto_LUKS", "label": "locachy-vol-pool-0", "size": 1000000000000,
                    "mountpoints": [None],
                },
                {
                    "path": "/dev/nvme1n1p2", "type": "part", "pkname": "nvme1n1",
                    "partuuid": "aaaaaaaa-1111-2222-3333-555555555555",
                    "uuid": "eeeeeeee-1111-2222-3333-555555555555",
                    "fstype": "ntfs", "label": "ArchiveNTFS", "size": 900000000000,
                    "mountpoints": [None],
                },
            ],
        },
        {
            "path": "/dev/nvme2n1", "name": "/dev/nvme2n1", "kname": "nvme2n1", "type": "disk",
            "pkname": None, "partuuid": None, "uuid": None, "fstype": None, "label": None,
            "size": 2000000000000, "model": "Data-NVMe-B", "serial": "SB", "tran": "nvme",
            "mountpoints": [None], "ro": False, "rm": False,
            "children": [
                {
                    "path": "/dev/nvme2n1p1", "type": "part", "pkname": "nvme2n1",
                    "partuuid": "bbbbbbbb-1111-2222-3333-444444444444",
                    "uuid": "ffffffff-2222-2222-3333-444444444444",
                    "fstype": "crypto_LUKS", "label": "locachy-vol-pool-1", "size": 2000000000000,
                    "mountpoints": [None],
                },
            ],
        },
        {
            "path": "/dev/nvme3n1", "name": "/dev/nvme3n1", "kname": "nvme3n1", "type": "disk",
            "pkname": None, "partuuid": None, "uuid": None, "fstype": None, "label": None,
            "size": 1000000000000, "model": "Blank-NVMe", "serial": "SC", "tran": "nvme",
            "mountpoints": [None], "ro": False, "rm": False,
        },
    ]
}

# Swap nvme1n1 <-> nvme2n1 (simulated multi-NVMe kernel probe reordering across boots)
fixture_swapped = json.loads(json.dumps(fixture_a))
d1, d2 = fixture_swapped["blockdevices"][1], fixture_swapped["blockdevices"][2]
d1["path"] = d1["name"] = "/dev/nvme2n1"
d1["kname"] = "nvme2n1"
d1["children"][0]["path"] = "/dev/nvme2n1p1"
d1["children"][0]["pkname"] = "nvme2n1"
d1["children"][1]["path"] = "/dev/nvme2n1p2"
d1["children"][1]["pkname"] = "nvme2n1"
d2["path"] = d2["name"] = "/dev/nvme1n1"
d2["kname"] = "nvme1n1"
d2["children"][0]["path"] = "/dev/nvme1n1p1"
d2["children"][0]["pkname"] = "nvme1n1"

sample_vol = st.validate_volume_entry({
    "name": "pool",
    "topology": "btrfs-array",
    "fs": "btrfs",
    "raid": "raid1",
    "role": "shared",
    "encrypt": "luks",
    "auto_mount": True,
    "fs_uuid": "99999999-1111-2222-3333-444444444444",
    "members": [
        {
            "part_uuid": "aaaaaaaa-1111-2222-3333-444444444444",
            "luks_uuid": "ffffffff-1111-2222-3333-444444444444",
            "mapper": "locachy-vol-pool-0",
            "keyfile": "/etc/locachy/keys/vol-pool-0.key",
        },
        {
            "part_uuid": "bbbbbbbb-1111-2222-3333-444444444444",
            "luks_uuid": "ffffffff-2222-2222-3333-444444444444",
            "mapper": "locachy-vol-pool-1",
            "keyfile": "/etc/locachy/keys/vol-pool-1.key",
        },
    ],
})

res_before = st.resolve_volume_members(sample_vol, blockdevices=fixture_a["blockdevices"])
res_after = st.resolve_volume_members(sample_vol, blockdevices=fixture_swapped["blockdevices"])
check("nvme-swap: UUID/PARTUUID resolution tracks members across nvme1n1 <-> nvme2n1 swap",
      res_before[0]["device_path"] == "/dev/nvme1n1p1"
      and res_before[1]["device_path"] == "/dev/nvme2n1p1"
      and res_after[0]["device_path"] == "/dev/nvme2n1p1"
      and res_after[1]["device_path"] == "/dev/nvme1n1p1",
      f"before={res_before} after={res_after}")

# Duplicate UUID fail-closed check (e.g. raw dd clone attached)
fixture_dup = json.loads(json.dumps(fixture_a))
fixture_dup["blockdevices"].append({
    "path": "/dev/nvme4n1", "name": "/dev/nvme4n1", "kname": "nvme4n1", "type": "disk",
    "size": 2000000000000, "model": "Clone", "tran": "nvme", "ro": False, "rm": False,
    "children": [
        {
            "path": "/dev/nvme4n1p1", "type": "part", "pkname": "nvme4n1",
            "partuuid": "aaaaaaaa-1111-2222-3333-444444444444",
            "uuid": "ffffffff-1111-2222-3333-444444444444",
            "fstype": "crypto_LUKS", "size": 1000000000000, "mountpoints": [None],
        },
    ],
})
expect_error("nvme-dup: duplicate member UUID fails closed",
             lambda: st.resolve_volume_members(sample_vol, blockdevices=fixture_dup["blockdevices"]),
             "Ambiguous member UUID")

# Same physical parent disk rejection for btrfs-array (e.g. two partitions on nvme1n1)
expect_error("safety: rejects formatting system/root disk",
             lambda: st._ensure_safe_target_disks(
                 ["/dev/nvme0n1"], mode="format", cfg={"schema": 1, "volumes": []},
                 blockdevices=fixture_a["blockdevices"]
             ), "protected")
expect_error("safety: rejects two members from same physical parent disk in btrfs-array",
             lambda: st._ensure_safe_target_disks(
                 ["/dev/nvme1n1p1", "/dev/nvme1n1p2"], mode="array", cfg={"schema": 1, "volumes": []},
                 blockdevices=fixture_a["blockdevices"]
             ))
# Verify same-parent-disk check specifically when two partitions share _top_disk even if node type check is bypassed:
same_disk_fixture = json.loads(json.dumps(fixture_a["blockdevices"]))
same_disk_fixture[1]["children"][0]["type"] = "disk"
same_disk_fixture[1]["children"][1]["type"] = "disk"
same_disk_fixture[1]["children"][0]["_top_disk"] = "/dev/nvme1n1"
expect_error("safety: btrfs-array rejects duplicate disk entries",
             lambda: st._ensure_safe_target_disks(
                 ["/dev/nvme3n1", "/dev/nvme3n1"], mode="array", cfg={"schema": 1, "volumes": []},
                 blockdevices=fixture_a["blockdevices"]
             ), "duplicate device")
# Also verify with two child partitions forced to type=disk sharing the same top disk
two_parts_same_parent = [
    {
        "path": "/dev/nvme9n1", "type": "disk", "size": 1000, "ro": False, "rm": False,
        "children": [
            {"path": "/dev/nvme9n1p1", "type": "disk", "size": 500, "ro": False},
            {"path": "/dev/nvme9n1p2", "type": "disk", "size": 500, "ro": False},
        ],
    }
]
# Override flatten behavior by passing nodes directly through a tree where top_disk matches parent
flat_same = [
    {"path": "/dev/nvme9n1", "type": "disk", "size": 1000, "ro": False, "rm": False, "children": [
        {"path": "/dev/nvme9n1p1", "type": "part", "size": 500, "ro": False},
        {"path": "/dev/nvme9n1p2", "type": "part", "size": 500, "ro": False},
    ]}
]
# Check that flatten_blockdevices assigns the same _top_disk to both partitions of nvme9n1
fl = st.flatten_blockdevices(flat_same)
p_nodes = [n for n in fl if n["type"] == "part"]
check("safety: flatten_blockdevices maps sibling partitions to identical _top_disk",
      len(p_nodes) == 2 and p_nodes[0]["_top_disk"] == p_nodes[1]["_top_disk"] == "/dev/nvme9n1")

# Verify root_is_encrypted detects LUKS-backed root
check("root-encrypt: detects LUKS2-backed root filesystem", st.root_is_encrypted(fixture_a["blockdevices"]))

# 3. parse_volume_spec tests
s_fmt = st.parse_volume_spec("name=data,mode=format,dev=/dev/nvme1n1,fs=ext4,role=shared,encrypt=auto")
check("install-spec: parses format spec",
      s_fmt["name"] == "data" and s_fmt["mode"] == "format" and s_fmt["devs"] == ["/dev/nvme1n1"]
      and s_fmt["fs"] == "ext4" and s_fmt["role"] == "shared" and s_fmt["encrypt"] == "auto")

s_att = st.parse_volume_spec("name=archive,mode=attach,dev=/dev/nvme1n1p1,role=shared")
check("install-spec: parses attach spec",
      s_att["name"] == "archive" and s_att["mode"] == "attach" and s_att["devs"] == ["/dev/nvme1n1p1"]
      and s_att["role"] == "shared" and s_att["encrypt"] == "none")

s_arr = st.parse_volume_spec("name=pool,mode=array,devs=/dev/nvme1n1+/dev/nvme2n1,raid=raid1,role=compute,encrypt=auto")
check("install-spec: parses btrfs array spec",
      s_arr["name"] == "pool" and s_arr["mode"] == "array"
      and s_arr["devs"] == ["/dev/nvme1n1", "/dev/nvme2n1"]
      and s_arr["fs"] == "btrfs" and s_arr["raid"] == "raid1" and s_arr["role"] == "compute")

expect_error("install-spec: rejects unknown key",
             lambda: st.parse_volume_spec("name=x,mode=format,dev=/dev/nvme1n1,bogus=1"), "unknown key")
expect_error("install-spec: rejects raid10 with only 2 devices",
             lambda: st.parse_volume_spec("name=x,mode=array,devs=/dev/nvme1n1+/dev/nvme2n1,raid=raid10"), "at least 4")

volume_spec = st.parse_volume_spec("name=data,mode=format,dev=/dev/vdb,compute_storage=1", encrypt_root=True)
for option in ("auto_mount=no", "mount_options=noatime", "reserve_tail_mib=1024"):
    expect_error(f"spec: {option.partition('=')[0]} is locachy-storage's alone, never silently dropped",
                 lambda option=option: st.parse_volume_spec("name=x,mode=format,dev=/dev/vdb," + option), "unknown key")
check("volume spec resolves root encryption and retains installer and storage fields",
      volume_spec["encrypt"] == "auto" and volume_spec["effective_encrypt"] == "luks"
      and volume_spec["compute_storage"])
expect_error("volume spec rejects duplicate array devices",
             lambda: st.parse_volume_spec("name=a,mode=array,devs=/dev/vdb+/dev/vdb"), "duplicate device")
expect_error("volume spec prevents filesystem changes on attach",
             lambda: st.parse_volume_spec("name=a,mode=attach,dev=/dev/vdb1,fs=ext4"), "preserves")

# Use the real volume lock and config publication but double destructive disk I/O.
fixture_root = OUT / "create-fixture"
volume_lock_file = fixture_root / "etc/locachy/.volumes.json.lock"
first = dict(path="/dev/vdb", size=8 * 1024**3, fstype="ext4", uuid="aaaaaaaa-0000-0000-0000-000000000001")
second = dict(path="/dev/vdc", size=8 * 1024**3)
fs_id = "bbbbbbbb-0000-0000-0000-000000000001"

def partition(disk, label, *_plan):
    if shared_lock_available(volume_lock_file):
        raise AssertionError("partitioning ran outside the volume lock")
    return disk + "1", "cccccccc-0000-0000-0000-00000000000" + ("1" if disk == first["path"] else "2")

with patch.object(st, "_ensure_safe_target_disks") as safe, \
     patch.object(st.shutil, "which", side_effect=lambda tool: "/usr/bin/" + tool) as which, \
     patch.object(st, "_partition_single_gpt", side_effect=partition) as gpt, \
     patch.object(st, "_run") as cmd, patch.object(st, "_format_luks_member", return_value="") as luks, \
     patch.object(st, "_probe_output", return_value=fs_id + "\n") as probe, patch.object(st, "_chown_fresh_filesystem") as chown, \
     patch.object(st, "_close_luks_member") as close, patch.object(st, "save_config", wraps=st.save_config) as save:
    opts = dict(blockdevices=[], root=fixture_root, role="shared", no_mount=True)
    safe.return_value = ([first], [])
    attach = st.create_volume(name="attach-fixture", mode="attach", devs=[first["path"]], **opts)
    check("volume attach publishes the existing filesystem without partitioning or formatting",
          attach["fs_uuid"] == first["uuid"] and not gpt.called and not cmd.called and not chown.called
          and save.call_count == 1)
    single = st.create_volume(name="single-fixture", mode="format", devs=[first["path"]], encrypt="luks", **opts)
    check("single-format uses the unsuffixed GPT/LUKS labels and publishes once",
          single["encrypt"] == "luks" and gpt.call_args.args[1] == "locachy-single-fixture"
          and luks.call_args.kwargs["label"] == "locachy-vol-single-fixture"
          and cmd.call_args.args[0][0] == "mkfs.ext4" and save.call_count == 2)
    check("a formatted volume records the UUID that blkid reads from it",
          single["fs_uuid"] == fs_id and probe.call_args.args[0] ==
          ["blkid", "-o", "value", "-s", "UUID", "/dev/mapper/locachy-vol-single-fixture-0"], str(probe.call_args))
    safe.return_value = ([first, second], [])
    array = st.create_volume(name="array-fixture", mode="array", devs=[first["path"], second["path"]],
                             encrypt="luks", **opts)
    check("array formats indexed members and publishes once",
          array["topology"] == "btrfs-array" and len(array["members"]) == 2 and save.call_count == 3
          and [call.args[1] for call in gpt.call_args_list[-2:]] == ["locachy-array-fixture-0", "locachy-array-fixture-1"]
          and [call.kwargs["label"] for call in luks.call_args_list[-2:]] ==
          ["locachy-vol-array-fixture-0", "locachy-vol-array-fixture-1"])
    close.reset_mock()
    cmd.side_effect = st.StorageError("fixture mkfs failure")
    expect_error("array failure is surfaced without publishing", lambda: st.create_volume(
        name="failed-array", mode="array", devs=[first["path"], second["path"]], encrypt="luks", **opts), "mkfs failure")
    check("array failure closes opened mappers in member order",
          close.call_args_list == [call("locachy-vol-failed-array-0"), call("locachy-vol-failed-array-1")]
          and save.call_count == 3)
    cmd.side_effect = None
    safe.return_value = ([first], [])
    close.side_effect = st.StorageError("fixture mapper busy")
    expect_error("post-publish mapper close failure says the volume remains registered", lambda: st.create_volume(
        name="busy-mapper", mode="format", devs=[first["path"]], encrypt="luks", **opts), "is registered")
    check("post-publish failure preserves the registered volume",
          st.get_volume("busy-mapper", root=fixture_root) is not None and save.call_count == 4)
    close.side_effect = None
    gpt.reset_mock()
    which.side_effect = lambda tool: None if tool == "mkfs.btrfs" else "/usr/bin/" + tool
    expect_error("a missing filesystem tool is found before the disk is touched", lambda: st.create_volume(
        name="no-tool", mode="format", devs=[first["path"]], fs="btrfs", encrypt="luks", **opts), "not found: mkfs.btrfs")
    check("nothing was partitioned without the filesystem tool", not gpt.called)
    which.side_effect = lambda tool: "/usr/bin/" + tool
    # Attaching with a passphrase: the new key is published only once it opens the volume.
    safe.return_value = ([{**first, "fstype": "crypto_LUKS"}], [])
    secret = OUT / "passphrase"
    secret.write_text("x")
    attach_keys = fixture_root / "etc/locachy/keys"
    st._write_keyfile(attach_keys / "vol-again-0.key", b"the only key")
    cmd.side_effect = st.StorageError("No key available with this passphrase.")
    again = lambda: st.create_volume(name="again", mode="attach", devs=[first["path"]], passphrase_file=str(secret), **opts)
    expect_error("attach with a wrong passphrase is refused", again, "No key available")
    check("a wrong passphrase leaves the kept key and no other file",
          {p.name: p.read_bytes() for p in attach_keys.glob("vol-again*")} == {"vol-again-0.key": b"the only key"},
          str(sorted(p.name for p in attach_keys.glob("vol-again*"))))
    cmd.side_effect = None
    probe.side_effect = ["ext4\n", fs_id + "\n"]
    with patch.object(st, "_unlock_luks_member", return_value="/dev/mapper/locachy-vol-again-0") as unlock:
        again()
    new_key = (attach_keys / "vol-again-0.key").read_bytes()
    check("attach with the right passphrase publishes the new key and keeps the earlier one",
          len(new_key) == 64 and (attach_keys / "vol-again-0.key.1").read_bytes() == b"the only key"
          and unlock.call_args.args[2] == str(attach_keys / "vol-again-0.key")
          and sorted(p.name for p in attach_keys.glob("vol-again*")) == ["vol-again-0.key", "vol-again-0.key.1"])
    # Attaching with a keyfile: tried first too, before anything is renamed.
    held = {p.name: p.read_bytes() for p in attach_keys.iterdir()}
    st.remove_volume("again", root=fixture_root)
    cmd.reset_mock()
    cmd.side_effect = st.StorageError("No key available with this passphrase.")
    other = lambda: st.create_volume(name="again", mode="attach", devs=[first["path"]], keyfile=str(secret), **opts)
    expect_error("attach with a keyfile that does not fit is refused", other, "No key available")
    check("a keyfile that does not fit is only tried, and leaves every kept key under its name",
          "--test-passphrase" in cmd.call_args.args[0] and {p.name: p.read_bytes() for p in attach_keys.iterdir()} == held)
    cmd.side_effect = None
    probe.side_effect = ["ext4\n", fs_id + "\n"]
    with patch.object(st, "_unlock_luks_member", return_value="/dev/mapper/locachy-vol-again-0"):
        other()
    check("attach with a keyfile that fits publishes it and keeps the earlier key",
          (attach_keys / "vol-again-0.key").read_bytes() == b"x" and (attach_keys / "vol-again-0.key.2").read_bytes() == new_key)

# 4. --root target creation + keyfile permissions (0700 dir / 0600 keyfile) + CLI status/list-disks/set-role/set-compute-storage/remove
fixture_file = OUT / "lsblk.json"
fixture_file.write_text(json.dumps(fixture_a), encoding="utf-8")

target_root = OUT / "target-root"
target_root.mkdir(parents=True)

cli_env = dict(os.environ, LOCACHY_STORAGE_LSBLK_JSON=str(fixture_file))

def run_cli(*args):
    return subprocess.run(["python3", CLI, *args], env=cli_env, capture_output=True, text=True, timeout=30)

r_ld = run_cli("list-disks", "--json", "--root", str(target_root))
ld_data = json.loads(r_ld.stdout) if r_ld.returncode == 0 else []
disk_paths = [d["path"] for d in ld_data]
check("cli: list-disks excludes system/root disk and lists secondary NVMe disks",
      r_ld.returncode == 0 and "/dev/nvme0n1" not in disk_paths
      and "/dev/nvme1n1" in disk_paths and "/dev/nvme3n1" in disk_paths,
      r_ld.stdout + r_ld.stderr)
check("cli: list-disks reports serial and free_tail_bytes for every disk",
      bool(ld_data) and all("serial" in d and d["serial"] and "free_tail_bytes" in d for d in ld_data),
      json.dumps(ld_data)[:300])

# Attach existing NTFS partition into --root target without formatting
r_att = run_cli("create", "--name", "archive", "--mode", "attach", "--role", "data",
                "--dev", "/dev/nvme1n1p2", "--root", str(target_root), "--no-mount")
vjson_path = target_root / "etc/locachy/volumes.json"
vjson_mode = stat.S_IMODE(vjson_path.stat().st_mode) if vjson_path.is_file() else 0
check("cli: create --mode attach --root writes volumes.json (0644) with PARTUUID & fs_uuid",
      r_att.returncode == 0 and vjson_path.is_file() and vjson_mode == 0o644,
      r_att.stdout + r_att.stderr)

loaded = json.loads(vjson_path.read_text(encoding="utf-8"))
check("cli: attached volume records exact PARTUUID, fs_uuid, ntfs, zero device paths",
      loaded["schema"] == 1
      and len(loaded["volumes"]) == 1
      and loaded["volumes"][0]["fs"] == "ntfs"
      and loaded["volumes"][0]["members"][0]["part_uuid"] == "aaaaaaaa-1111-2222-3333-555555555555"
      and "/dev/" not in json.dumps(loaded),
      json.dumps(loaded))

# Verify keyfile creation enforces 0700 keys dir and 0600 keyfile
kdir = target_root / "etc/locachy/keys"
kf_path = kdir / "vol-pool-0.key"
st._write_keyfile(kf_path, b"K" * 64)
check("keys: key directory is 0700 and keyfile is 0600",
      stat.S_IMODE(kdir.stat().st_mode) == 0o700
      and stat.S_IMODE(kf_path.stat().st_mode) == 0o600
      and len(kf_path.read_bytes()) == 64)
# "remove" keeps a key: a new volume of the same name must not destroy it.
kept_dir = OUT / "kept-keys"
for text in (b"first", b"first", b"second", b"third"):
    st._write_keyfile(kept_dir / "vol-pool-0.key", text)
check("keys: a different key of the same name is kept beside the new one, never overwritten",
      {p.name: p.read_bytes() for p in kept_dir.iterdir()} ==
      {"vol-pool-0.key": b"third", "vol-pool-0.key.1": b"first", "vol-pool-0.key.2": b"second"},
      str(sorted(p.name for p in kept_dir.iterdir())))

# Register an encrypted volume entry referencing that keyfile to test remove preservation
cfg = st.load_config(root=target_root)
cfg["volumes"].append({
    "name": "pool",
    "topology": "btrfs-array",
    "fs": "btrfs",
    "raid": "raid1",
    "role": "shared",
    "encrypt": "luks",
    "auto_mount": True,
    "fs_uuid": "99999999-1111-2222-3333-444444444444",
    "members": [
        {
            "part_uuid": "aaaaaaaa-1111-2222-3333-444444444444",
            "luks_uuid": "ffffffff-1111-2222-3333-444444444444",
            "mapper": "locachy-vol-pool-0",
            "keyfile": "/etc/locachy/keys/vol-pool-0.key",
        },
        {
            "part_uuid": "bbbbbbbb-1111-2222-3333-444444444444",
            "luks_uuid": "ffffffff-2222-2222-3333-444444444444",
            "mapper": "locachy-vol-pool-1",
            "keyfile": "/etc/locachy/keys/vol-pool-1.key",
        },
    ],
    "mount_options": "",
    "created_at": "2026-11-24T00:00:00Z",
})
st.save_config(cfg, root=target_root)

# set-compute-storage role policy: refuse data, accept shared/compute
r_cs_bad = run_cli("set-compute-storage", "archive", "--root", str(target_root))
check("policy: set-compute-storage refuses role='data' volume",
      r_cs_bad.returncode != 0 and "data" in r_cs_bad.stderr, r_cs_bad.stdout + r_cs_bad.stderr)

r_cs_ok = run_cli("set-compute-storage", "pool", "--root", str(target_root))
rc_text = (target_root / "etc/locachy/rc.conf").read_text(encoding="utf-8") if (target_root / "etc/locachy/rc.conf").is_file() else ""
check("policy: set-compute-storage accepts role='shared' and updates rc.conf",
      r_cs_ok.returncode == 0 and 'compute_storage="pool"' in rc_text, r_cs_ok.stdout + r_cs_ok.stderr)

# Cannot downgrade active compute_storage volume to role='data'
r_down = run_cli("set-role", "pool", "data", "--root", str(target_root))
check("policy: set-role refuses downgrading active compute_storage volume to 'data'",
      r_down.returncode != 0 and "compute_storage" in r_down.stderr, r_down.stdout + r_down.stderr)

# set-role toggling data -> shared -> compute on archive
r_sr1 = run_cli("set-role", "archive", "shared", "--root", str(target_root))
r_sr2 = run_cli("set-role", "archive", "compute", "--root", str(target_root))
r_sa = run_cli("set-auto", "archive", "off", "--root", str(target_root))
r_st = run_cli("status", "--json", "--root", str(target_root))
st_data = json.loads(r_st.stdout) if r_st.returncode == 0 else {}
vol_map = {v["name"]: v for v in st_data.get("volumes", [])}
check("cli: set-role, set-auto, and status JSON report expected fields",
      r_sr1.returncode == 0 and r_sr2.returncode == 0 and r_sa.returncode == 0 and r_st.returncode == 0
      and vol_map.get("archive", {}).get("role") == "compute"
      and vol_map.get("archive", {}).get("auto_mount") is False
      and vol_map.get("pool", {}).get("keyfile_on_encrypted_root") is True
      and st_data.get("compute_storage") == "pool",
      r_st.stdout + r_st.stderr)

# Selecting the root disk must override, not reveal, a machine profile default.
rc_path = st.rc_conf_path(root=target_root)
profile = target_root / st.locachy_config.MACHINES_DIR.lstrip("/") / "fixture.conf"
profile.parent.mkdir(parents=True)
profile.write_text('compute_storage="pool"\n', encoding="utf-8")
rc_path.write_text('machine="fixture"\n', encoding="utf-8")
check("offline: reads the profile's compute_storage before overriding it",
      st.read_rc_value("compute_storage", root=target_root) == "pool")
with patch.dict(cli_env, LOCACHY_COMPUTE_RUN="not-an-absolute-path",
                LOCACHY_COMPUTE_CGROUP="not-an-absolute-path"):
    r_cs_none = run_cli("set-compute-storage", "none", "--root", str(target_root))
    check("offline: --root writes an explicit empty setting over the profile without inspecting host compute state",
          r_cs_none.returncode == 0 and json.loads(r_cs_none.stdout) == {"compute_storage": "", "changed": True}
          and 'compute_storage=""' in rc_path.read_text(encoding="utf-8").splitlines()
          and st.read_rc_value("compute_storage", root=target_root) == "", r_cs_none.stdout + r_cs_none.stderr)
    r_cs_stop = run_cli("set-compute-storage", "pool", "--root", str(target_root), "--stop-envs")
    check("cli: set-compute-storage rejects --stop-envs without changing the setting",
          r_cs_stop.returncode != 0 and "unrecognized arguments: --stop-envs" in r_cs_stop.stderr
          and st.read_rc_value("compute_storage", root=target_root) == "", r_cs_stop.stdout + r_cs_stop.stderr)

# Exercise live code against isolated storage, mountinfo and runtime state.
mountinfo = OUT / "compute-mountinfo"
mountpoint = OUT.resolve() / "compute-srv" / "pool"
child = mountpoint / "store"
child.mkdir(parents=True)
mountinfo_path = str(mountpoint).replace(" ", "\\040")
mount_prefix = f"101 1 0:23 / {mountinfo_path}"
setter_run = OUT / "setter-compute-run"
setter_cgroups = OUT / "setter-compute-cgroups"
root_compute = OUT.resolve() / "root-compute"
volume_compute = mountpoint / "locachy-compute"
with patch.dict(os.environ, LOCACHY_VOLUMES_FILE=str(vjson_path), LOCACHY_STORAGE_RC=str(rc_path),
                LOCACHY_STORAGE_ROOT=str(mountpoint.parent), LOCACHY_STORAGE_MOUNTINFO=str(mountinfo),
                LOCACHY_COMPUTE_RUN=str(setter_run), LOCACHY_COMPUTE_CGROUP=str(setter_cgroups)), \
     patch.object(st, "DEFAULT_COMPUTE_BASE", str(root_compute)):
    for mount_opts, super_opts, expected in (("rw,nosuid", "rw", True), ("rw", "rw,nosuid", True),
                                             ("rw", "rw,example=nosuid", False)):
        mountinfo.write_text(f"{mount_prefix} {mount_opts} - btrfs /dev/fixture {super_opts}\n", encoding="utf-8")
        check(f"nosuid: mount={mount_opts} super={super_opts} (direct, descendant and missing leaf)",
              all(st.path_has_nosuid(p) is expected for p in (mountpoint, child, str(child / "missing" / "leaf"))))
    mountinfo.write_text(f"{mount_prefix} rw,nosuid - btrfs /dev/fixture rw\n"
                         f"102 101 0:24 / {mountinfo_path}/store rw - tmpfs tmpfs rw\n", encoding="utf-8")
    check("nosuid: a nested mount overrides its parent", not st.path_has_nosuid(child / "future"))

    mountinfo.write_text("", encoding="utf-8")
    check("nosuid: no mountinfo entry returns false", not st.path_has_nosuid(mountpoint))
    for bad_mi in (OUT / "no-mountinfo-file", mountpoint):
        expect_error(f"nosuid: strict mode reports unreadable mountinfo {bad_mi.name}",
                     lambda: st.path_has_nosuid(mountpoint, mountinfo=bad_mi, strict=True), f"cannot read mountinfo {bad_mi}")
        check(f"nosuid: default mode tolerates unreadable mountinfo {bad_mi.name}",
              not st.path_has_nosuid(mountpoint, mountinfo=bad_mi))
    mountinfo.write_text("100 1 0:22 / / rw - ext4 /dev/fixture rw\n", encoding="utf-8")
    expect_error("live: refuses an unmounted compute target even on a mounted filesystem",
                 lambda: st.set_compute_storage("pool"), "not mounted")
    mountinfo.write_text(f"{mount_prefix} rw - btrfs /dev/fixture rw\n", encoding="utf-8")
    for name in ("off", "None"):
        expect_error(f"live: {name!r} is not an alias for the root store",
                     lambda: st.set_compute_storage(name))
    with patch.object(st, "prepare_podman_store", side_effect=st.StorageError("non-POSIX filesystem")), \
         patch.object(st, "project_to_drives"):
        expect_error("live: refuses a volume that cannot hold the Podman store", lambda: st.set_compute_storage("pool"), "non-POSIX")
        check("live: that refusal leaves the setting", st.read_rc_value("compute_storage") == "")
    with patch.object(st, "prepare_podman_store") as prepare, patch.object(st, "project_to_drives") as project:
        check("live: selects the mounted volume from an empty root store",
              st.set_compute_storage("pool") == {"compute_storage": "pool", "changed": True}
              and 'compute_storage="pool"' in rc_path.read_text(encoding="utf-8").splitlines()
              and not setter_run.exists() and not root_compute.exists())
        check("live: the selected store is ready, and hidden in ~/Drives, before anyone fills it",
              prepare.call_args_list == [call(volume_compute, st._primary_user_uid_gid())]
              and project.call_args_list == ([call("pool", mountpoint)] if st.get_volume("pool")["role"] == "shared" else []))

    with patch.object(st, "umount_volume", side_effect=AssertionError("reached unmount")):
        expect_error("live: refuses to remove the active compute volume",
                     lambda: st.remove_volume("pool"), "clear or change compute_storage")
    check("live: refused removal leaves the active setting and volume intact",
          st.read_rc_value("compute_storage") == "pool" and st.get_volume("pool") is not None)

    (volume_compute / "podman" / "empty").mkdir(parents=True)
    (volume_compute / "images").mkdir()
    (volume_compute / "images.lock").touch()
    (volume_compute / "catalog-cache.json").touch()
    (volume_compute / "images" / "cache.lock").touch()
    original_rc = rc_path.read_bytes()
    for kind in ("images", "envs", "vms", "jobs", "podman"):
        data = volume_compute / kind / "fixture"
        data.parent.mkdir(exist_ok=True)
        data.write_text("compute data", encoding="utf-8")
        expect_error(f"live: refuses to switch away from a volume with data in {kind}/",
                     lambda: st.set_compute_storage("none"), "does not move existing data")
        check(f"live: refusal preserves rc.conf and {kind}/ data",
              rc_path.read_bytes() == original_rc and data.read_text(encoding="utf-8") == "compute data")
        data.unlink()

    # What Podman leaves when its last container and image are gone.
    podman_store = volume_compute / "podman"
    for path, text in {"db.sql": "sqlite", "vfs-containers/containers.json": "[]", "vfs-images/images.json": "[]\n",
                       "vfs-layers/layers.json": "[]", "secrets/secrets.lock": "", "networks/netavark.lock": ""}.items():
        (podman_store / path).parent.mkdir(parents=True, exist_ok=True)
        (podman_store / path).write_text(text, encoding="utf-8")
    for kept in ("vfs/dir", "volumes"):
        (podman_store / kept).mkdir(parents=True)
    check("live: Podman's own files of an emptied store are not data", not st._holds_compute_data(volume_compute))
    for kind in ("containers", "images", "layers"):
        index = podman_store / f"vfs-{kind}/{kind}.json"
        for text in ('[{"id": "0"}]', "not json"):
            index.write_text(text, encoding="utf-8")
            check(f"live: a store whose {kind} index is {text!r} holds data", st._holds_compute_data(volume_compute))
        index.write_text("[]", encoding="utf-8")
    for kept in ("vfs/dir/0123", "volumes/results"):
        (podman_store / kept).mkdir()
        check(f"live: a store with {kept} holds data", st._holds_compute_data(volume_compute))
        (podman_store / kept).rmdir()

    setter_env = setter_cgroups / "env-setter"
    setter_env.mkdir(parents=True)
    active = setter_env / "cgroup.events"
    active.write_text("populated 1\n", encoding="utf-8")
    expect_error("live: refuses to change the store while workloads are active",
                 lambda: st.set_compute_storage("none"), "stop running compute environments and VMs")
    check("live: active workload refusal preserves rc.conf", rc_path.read_bytes() == original_rc)

    setter_run.mkdir()
    setter_lock = setter_run / "migrate.lock"
    with setter_lock.open("a+") as held:
        fcntl.flock(held, fcntl.LOCK_SH | fcntl.LOCK_NB)
        original_inode = setter_lock.stat().st_ino
        with patch.object(st, "write_rc_value", side_effect=AssertionError("a no-op must not write rc.conf")):
            check("live: unchanged setting is a no-op even with a workload and a shared lock",
                  st.set_compute_storage("pool") == {"compute_storage": "pool", "changed": False}
                  and rc_path.read_bytes() == original_rc)
        active.unlink()
        expect_error("live: refuses to change the store while a compute operation holds the shared lock",
                     lambda: st.set_compute_storage("none"), "compute operations are in progress")
        check("live: lock refusal preserves rc.conf", rc_path.read_bytes() == original_rc)

    setter_alias = setter_run / "other-link"
    os.link(setter_lock, setter_alias)
    expect_error("live: refuses a hard-linked maintenance lock",
                 lambda: st.set_compute_storage("none"), "single-link regular file")
    check("live: invalid maintenance lock refusal preserves rc.conf", rc_path.read_bytes() == original_rc)
    setter_alias.unlink()

    def write_under_maintenance_lock(key, value, *, root):
        check("live: holds the exclusive maintenance lock while updating rc.conf",
              not shared_lock_available(setter_lock))
        write_rc(key, value, root=root)

    write_rc = st.write_rc_value
    with patch.object(st, "write_rc_value", side_effect=write_under_maintenance_lock):
        check("live: switches from an empty volume to the root disk and preserves the maintenance lock inode",
              st.set_compute_storage("none") == {"compute_storage": "", "changed": True}
              and 'compute_storage=""' in rc_path.read_text(encoding="utf-8").splitlines()
              and setter_lock.stat().st_ino == original_inode
              and shared_lock_available(setter_lock)
              and not root_compute.exists())
    real_save = st.save_config
    with patch.object(st, "project_to_drives") as project, patch.object(st, "unproject_from_drives") as unproject:
        def publish_then_fail(cfg, *, root):
            real_save(cfg, root=root)
            raise st.StorageError("directory sync failed after rename")

        with patch.object(st, "save_config", side_effect=publish_then_fail):
            expect_error("role: directory sync failure does not undo a published compute role",
                         lambda: st.set_role("pool", "compute"), "directory sync failed")
        check("role: post-rename recovery follows the role actually on disk",
              st.get_volume("pool")["role"] == "compute" and unproject.call_count == 2 and not project.called)
        st.set_role("pool", "shared")
    for guest in (setter_env, setter_cgroups / "vm-setter"):
        guest.mkdir(exist_ok=True)
        (guest / "cgroup.events").write_text("populated 1\n", encoding="utf-8")
    with patch.object(st, "project_to_drives") as projection:
        expect_error("role: a non-default shared volume cannot drop guest access while guests run",
                     lambda: st.set_role("pool", "data"), "env-setter, vm-setter")
        check("role: refused change leaves the volume role and projection untouched",
              st.get_volume("pool")["role"] == "shared" and not projection.called)
        for guest in (setter_env, setter_cgroups / "vm-setter"):
            (guest / "cgroup.events").write_text("populated 0\n", encoding="utf-8")
        check("role: permits the change after the guests stop", st.set_role("pool", "data")["role"] == "data")
        st.set_role("pool", "shared")
    root_data = root_compute / "envs" / "fixture" / "rootfs" / "data"
    root_data.parent.mkdir(parents=True)
    root_data.touch()
    original_rc = rc_path.read_bytes()
    expect_error("live: refuses to switch away from a populated root store",
                 lambda: st.set_compute_storage("pool"), "back up or remove existing compute data first")
    check("live: populated root store refusal preserves rc.conf and data",
          rc_path.read_bytes() == original_rc and root_data.is_file())
rc_path.write_text(rc_text, encoding="utf-8")

# remove default keeps LUKS keyfile intact (and clears compute_storage)
r_rm = run_cli("remove", "pool", "--root", str(target_root))
rc_after = (target_root / "etc/locachy/rc.conf").read_text(encoding="utf-8")
check("remove: default detach preserves LUKS keyfile and clears compute_storage",
      r_rm.returncode == 0 and kf_path.is_file() and "compute_storage=" not in rc_after,
      r_rm.stdout + r_rm.stderr)

# Private Podman bind mount: real directory descriptors, simulated mount table and syscalls.
podman_root = OUT.resolve() / "podman fixture" / "srv" / "storage"
podman_volume = podman_root / "pool"
podman_dir = podman_volume / "locachy-compute" / "podman"
podman_dir.mkdir(parents=True)
podman_dir.chmod(0o700)
podman_uid = podman_dir.stat().st_uid
podman_link = podman_dir.with_name("symlink")
podman_link.symlink_to(podman_dir, target_is_directory=True)
podman_file = podman_dir.with_name("file")
podman_file.touch()
symlink_volume = podman_root / "symlink-volume"
symlink_volume.mkdir()
(symlink_volume / "locachy-compute").symlink_to(podman_dir.parent, target_is_directory=True)
podman_mi = OUT / "podman-mountinfo"
other_mi = OUT / "pause-mountinfo"


def storage_mi(target, opts, *, mount_id=201, parent_id=1, root="/", tags="", fstype="ext4", super_opts="rw"):
    escaped = str(target).replace("\\", "\\134").replace(" ", "\\040")
    fields = f" {tags}" if tags else ""
    return f"{mount_id} {parent_id} 0:25 {root} {escaped} {opts}{fields} - {fstype} /dev/fixture {super_opts}\n"


volume_opts = "rw,nosuid,nodev,noatime"
podman_parent_mi = storage_mi(podman_volume, volume_opts)
podman_root_field = "/locachy-compute/podman"
podman_bind_mi = storage_mi(podman_dir, volume_opts, mount_id=202, parent_id=201, root=podman_root_field)
podman_suid_mi = storage_mi(podman_dir, "rw,nodev,noatime", mount_id=202, parent_id=201, root=podman_root_field)
with patch.dict(os.environ, LOCACHY_STORAGE_ROOT=str(podman_root), LOCACHY_STORAGE_MOUNTINFO=str(podman_mi)), \
     patch.object(st.lsys, "operator_subid_bounds", return_value=[]), \
     patch.object(st, "_syscall_mount") as mount_syscall, patch.object(st, "_syscall_umount2") as umount_syscall:
    podman_mi.write_text(storage_mi(podman_volume, "rw,noatime"), encoding="utf-8")
    other_mi.write_text(podman_parent_mi, encoding="utf-8")
    check("Podman mount: explicit mountinfo overrides the environment fixture",
          not st.path_has_nosuid(podman_dir) and st.path_has_nosuid(podman_dir / "future", mountinfo=other_mi))
    check("Podman mount: already suid is a no-op",
          st.ensure_podman_suid_mount(podman_dir, owner_uid=podman_uid) is False)
    podman_mi.unlink()
    expect_error("Podman mount: refuses unavailable mountinfo",
                 lambda: st.ensure_podman_suid_mount(podman_dir, owner_uid=podman_uid), "cannot read mountinfo")
    podman_mi.write_text("", encoding="utf-8")
    check("Podman mount: no mountinfo entry is a no-op",
          st.ensure_podman_suid_mount(podman_dir, owner_uid=podman_uid) is False)
    podman_mi.write_text(podman_parent_mi, encoding="utf-8")
    for invalid_path in (podman_link, podman_file, podman_dir / "missing"):
        expect_error(f"Podman mount: refuses {invalid_path.name}",
                     lambda: st.ensure_podman_suid_mount(invalid_path, owner_uid=podman_uid))
    expect_error("Podman mount: refuses an intermediate symlink",
                 lambda: st.ensure_podman_suid_mount(symlink_volume / "locachy-compute/podman", owner_uid=podman_uid),
                 "refusing symlink or non-directory component")
    podman_mi.write_text(podman_parent_mi + storage_mi(podman_dir, volume_opts, mount_id=202, parent_id=201),
                         encoding="utf-8")
    expect_error("Podman mount: refuses a pre-existing whole-volume mount",
                 lambda: st.ensure_podman_suid_mount(podman_dir, owner_uid=podman_uid), "whole-volume mount")
    podman_mi.write_text(podman_parent_mi, encoding="utf-8")
    expect_error("Podman mount: refuses a wrong owner",
                 lambda: st.ensure_podman_suid_mount(podman_dir, owner_uid=podman_uid + 1), "owned by UID")
    podman_dir.chmod(0o755)
    expect_error("Podman mount: refuses mode 0755",
                 lambda: st.ensure_podman_suid_mount(podman_dir, owner_uid=podman_uid), "0700")
    podman_dir.chmod(0o700)

    for fstype in ("vfat", "ntfs3"):
        podman_mi.write_text(storage_mi(podman_volume, "rw", fstype=fstype), encoding="utf-8")
        expect_error(f"Podman mount: refuses non-POSIX {fstype} even without nosuid",
                     lambda: st.ensure_podman_suid_mount(podman_dir, owner_uid=podman_uid),
                     f"non-POSIX filesystem {fstype!r}")
    podman_mi.write_text(storage_mi(podman_volume, "rw", super_opts="rw,nosuid"), encoding="utf-8")
    expect_error("Podman mount: refuses superblock nosuid",
                 lambda: st.ensure_podman_suid_mount(podman_dir, owner_uid=podman_uid), "superblock level")
    check("Podman mount: a store directory that is not a mountpoint is not taken for one", not st.is_mountpoint(podman_dir))

    podman_mi.write_text(podman_parent_mi + podman_bind_mi, encoding="utf-8")
    privileged_file = podman_dir / "vfs/entry"
    privileged_file.parent.mkdir()
    privileged_file.touch()
    privileged_file.chmod(0o4755)
    foreign_uid = podman_uid + 999
    entry_ino = privileged_file.stat().st_ino
    real_stat = os.stat

    def foreign_file_owner(path, **kwargs):
        info = real_stat(path, **kwargs)
        if info.st_ino == entry_ino:
            return os.stat_result((*info[:4], foreign_uid, *info[5:]))
        return info

    with patch.object(st.os, "stat", side_effect=foreign_file_owner):
        expect_error("Podman mount: refuses setuid to a foreign UID",
                     lambda: st.ensure_podman_suid_mount(podman_dir, owner_uid=podman_uid), f"setuid for uid {foreign_uid}")
    for cap in (struct.pack("<5I", 2 << 24, 0, 0, 0, 0),
                struct.pack("<6I", 3 << 24, 0, 0, 0, 0, foreign_uid)):
        with patch.object(st.os, "getxattr", return_value=cap):
            expect_error(f"Podman mount: refuses host capabilities (revision {cap[3]})",
                         lambda: st.ensure_podman_suid_mount(podman_dir, owner_uid=podman_uid), "host file capabilities")
    with patch.object(st.os, "getxattr", side_effect=PermissionError(errno.EACCES, "permission denied")):
        expect_error("Podman mount: refuses to proceed when capability metadata cannot be read",
                     lambda: st.ensure_podman_suid_mount(podman_dir, owner_uid=podman_uid), "cannot read security.capability")
    check("Podman mount: no mount or rollback calls on no-op or rejected paths",
          not mount_syscall.called and not umount_syscall.called)

    remount_flags = st.MS_BIND | st.MS_REMOUNT | st.MS_NODEV | st.MS_NOATIME
    podman_mount_calls = [call(ANY, ANY, None, st.MS_BIND, None), call(None, ANY, None, st.MS_PRIVATE, None),
                          call(None, ANY, None, remount_flags, None)]

    def simulate_podman_mount(source, target, fstype, flags, data):
        if flags == st.MS_BIND:
            if source != target or not target.startswith("/proc/self/fd/"):
                raise AssertionError(f"expected fd-pinned self-bind: {source} -> {target}")
            podman_mi.write_text(podman_parent_mi + podman_bind_mi, encoding="utf-8")
        elif flags == remount_flags:
            podman_mi.write_text(podman_parent_mi + podman_suid_mi, encoding="utf-8")

    mount_syscall.side_effect = simulate_podman_mount
    podman_mi.write_text(podman_parent_mi + podman_bind_mi, encoding="utf-8")
    rootless_cap = struct.pack("<6I", 3 << 24, 0, 0, 0, 0, podman_uid)
    with patch.object(st.os, "getxattr", return_value=rootless_cap) as getxattr:
        check("Podman mount: allows operator-owned setuid and operator-rooted v3 capabilities",
              st.ensure_podman_suid_mount(podman_dir, owner_uid=podman_uid) is True
              and getxattr.call_args_list == [call(ANY, "security.capability")]
              and mount_syscall.call_args_list == [call(None, ANY, None, remount_flags, None)])
    privileged_file.unlink()
    privileged_file.parent.rmdir()

    for shared in (False, True):
        tags = "master:2 shared:17" if shared else "master:2"
        podman_mi.write_text(storage_mi(podman_volume, volume_opts, tags=tags), encoding="utf-8")
        mount_syscall.reset_mock()
        check(f"Podman mount: private suid/nodev bind preserves noatime and leaves its parent as it is (shared: {shared})",
              st.ensure_podman_suid_mount(podman_dir, owner_uid=podman_uid) is True
              and mount_syscall.call_args_list == podman_mount_calls and not umount_syscall.called
              and st.path_has_nosuid(podman_volume) and not st.path_has_nosuid(podman_dir))

    hardened = storage_mi(podman_dir, volume_opts + ",nosymfollow", mount_id=202, parent_id=201, root=podman_root_field)
    podman_mi.write_text(podman_parent_mi + hardened, encoding="utf-8")
    mount_syscall.side_effect = None
    mount_syscall.reset_mock()
    expect_error("Podman mount: detects a failed remount on a pre-existing mountpoint",
                 lambda: st.ensure_podman_suid_mount(podman_dir, owner_uid=podman_uid), "remount did not clear nosuid")
    check("Podman mount: preserves nosymfollow and does not stack or roll back an existing mount",
          mount_syscall.call_args_list == [call(None, ANY, None, remount_flags | st.MS_NOSYMFOLLOW, None)]
          and not umount_syscall.called)

    for remount_error in (True, False):
        def fail_podman_remount(source, target, fstype, flags, data):
            if flags == remount_flags:
                if remount_error:
                    raise st.StorageError("bind remount failed")
                return  # The kernel accepted the call, but the fixture still reports nosuid.
            simulate_podman_mount(source, target, fstype, flags, data)

        podman_mi.write_text(podman_parent_mi, encoding="utf-8")
        mount_syscall.side_effect = fail_podman_remount
        mount_syscall.reset_mock()
        umount_syscall.reset_mock()
        reason = "bind remount failed" if remount_error else "remount did not clear nosuid"
        expect_error(f"Podman mount: {reason}",
                     lambda: st.ensure_podman_suid_mount(podman_dir, owner_uid=podman_uid), reason)
        check(f"Podman mount: {reason} rolls back the new bind",
              mount_syscall.call_args_list == podman_mount_calls
              and umount_syscall.call_args_list == [call(str(podman_dir), st.UMOUNT_NOFOLLOW)])

# A projection belongs to a volume only if its superblock source and filesystem root both match.
projection_top = OUT.resolve() / "projection-drives"
projection_leaf = projection_top / "pool"
projection_leaf.mkdir(parents=True)
source_alias = OUT.resolve() / "projection-device"
source_alias.symlink_to("/dev/fixture")
source_mi = storage_mi(podman_volume, volume_opts, root="/@storage")
with patch.dict(os.environ, LOCACHY_STORAGE_ROOT=str(podman_root), LOCACHY_DRIVES_DIR=str(projection_top),
                LOCACHY_STORAGE_MOUNTINFO=str(podman_mi)), patch.object(st, "ensure_drives_top", return_value=projection_top), \
     patch.object(st, "_bind_apart") as mounts, patch.object(st, "_syscall_umount2") as unmounts:
    for conflict in (storage_mi(projection_leaf, volume_opts, root="/@storage").replace("/dev/fixture", "/dev/usb"),
                     storage_mi(projection_leaf, volume_opts, root="/@another-subvolume")):
        podman_mi.write_text(source_mi + conflict, encoding="utf-8")
        expect_error("projection: a foreign same-name mount is not adopted",
                     lambda: st.project_to_drives("pool", podman_volume), "mount conflict")
        expect_error("projection: a foreign same-name mount is not unmounted",
                     lambda: st.unproject_from_drives("pool"), "mount conflict")
        check("projection: a conflict causes no mount or unmount", not mounts.called and not unmounts.called)
    projected_mi = storage_mi(projection_leaf, volume_opts, mount_id=222, root="/@storage").replace(
        "/dev/fixture", str(source_alias).replace(" ", "\\040"))
    podman_mi.write_text(source_mi + projected_mi, encoding="utf-8")
    check("projection: lexical mount normalization still recognizes the same bind",
          st._drives_projection(str(projection_leaf) + "/../pool", str(podman_volume) + "/.") is not None)
    check("projection: the same mount root and resolved source are already projected",
          st.project_to_drives("pool", podman_volume) == projection_leaf and not mounts.called)
    st.unproject_from_drives("pool")
    check("projection: the matching bind is unmounted", unmounts.call_args_list == [call(str(projection_leaf), st.UMOUNT_NOFOLLOW)])
    podman_mi.write_text(source_mi, encoding="utf-8")

    mounts.side_effect = lambda *args: podman_mi.write_text(source_mi + projected_mi, encoding="utf-8")
    unmounts.side_effect = lambda *args: podman_mi.write_text(source_mi, encoding="utf-8")
    with patch.object(st.os, "geteuid", return_value=0), patch.object(st, "_mask_projected_compute_dir") as mask:
        mask.side_effect = st.StorageError("mask failed")
        expect_error("projection: mask failure rolls back the new bind",
                     lambda: st.project_to_drives("pool", podman_volume), "mask failed")
        check("projection: no view remains after the failed mask", not st.is_mountpoint(projection_leaf))
        mask.side_effect = None
        check("projection: the same volume can be projected on retry", st.project_to_drives("pool", podman_volume) == projection_leaf
              and st.is_mountpoint(projection_leaf))

# Exercise the volume lifecycle against the same mount table with real locks and mocked mount operations.
volume_ops = Mock()
volume_cmd = ["mount", "-t", "ext4", "-o", "noatime,nosuid,nodev", "--", "/dev/fixture", str(podman_volume)]
volume_top = call.top(top=podman_root)
volume_projection = call.project("pool", podman_volume)
volume_prepare = call.prepare(podman_dir.parent, (podman_uid, 0))
compute_run = OUT / "unmount-compute-run"
compute_run.mkdir()
compute_cgroups = OUT / "unmount-compute-cgroups"
migration_lock = compute_run / "migrate.lock"
volume_file = OUT / "unmount-volumes.json"
volume_lock = volume_file.with_name(f".{volume_file.name}.lock")
volume_lock.touch()
with patch.dict(os.environ, LOCACHY_VOLUMES_FILE=str(volume_file),
                LOCACHY_STORAGE_ROOT=str(podman_root), LOCACHY_STORAGE_MOUNTINFO=str(podman_mi),
                LOCACHY_COMPUTE_RUN=str(compute_run), LOCACHY_COMPUTE_CGROUP=str(compute_cgroups)), \
     patch.object(st, "get_volume", return_value={"role": "shared", "encrypt": "none", "topology": "single", "fs": "ext4"}) as get_volume, \
     patch.object(st, "resolve_volume_members", return_value=[{"present": True, "device_path": "/dev/fixture"}]), \
     patch.object(st, "_primary_user_uid_gid", return_value=(podman_uid, 0)), \
     patch.object(st, "read_rc_value", return_value="pool") as compute_setting, \
     patch.object(st, "_run", volume_ops.run), patch.object(st, "ensure_drives_top", volume_ops.top), \
     patch.object(st, "project_to_drives", volume_ops.project), patch.object(st, "prepare_podman_store", volume_ops.prepare), \
     patch.object(st, "_syscall_umount2", volume_ops.umount), patch.object(st, "unproject_from_drives", volume_ops.unproject):
    volume_ops.project.return_value = podman_volume
    with patch.object(st.os, "geteuid", return_value=0), \
         patch.object(st, "_lock_volumes", side_effect=contextlib.nullcontext):  # root for the mount, not for lock ownership
        podman_mi.write_text("", encoding="utf-8")
        fresh = st.mount_volume("pool")
        check("Volume mount: the first one shares the volumes' directory; the store is ready before it is projected",
              fresh["already_mounted"] is False
              and volume_ops.mock_calls == [volume_top, call.run(volume_cmd, check=True, timeout=60),
                                            volume_prepare, volume_projection]
              and compute_setting.call_args_list == [call("compute_storage")])
        podman_mi.write_text(storage_mi(podman_root / "beside", volume_opts), encoding="utf-8")
        volume_ops.reset_mock()
        st.mount_volume("pool")
        check("Volume mount: nothing is stacked over a volume that is mounted already", not volume_ops.top.called)

        podman_mi.write_text(podman_parent_mi, encoding="utf-8")
        volume_ops.reset_mock()
        volume_ops.prepare.side_effect = st.StorageError("cannot clear nosuid")
        with contextlib.redirect_stderr(io.StringIO()) as log:
            existing = st.mount_volume("pool")
        check("Volume mount: already mounted still prepares Podman and reports failure as a warning",
              existing["already_mounted"] is True and volume_ops.mock_calls == [volume_prepare, volume_projection]
              and "warning:" in log.getvalue() and "cannot clear nosuid" in log.getvalue())

        volume_ops.reset_mock()
        compute_setting.return_value = "other"
        st.mount_volume("pool")
        check("Volume mount: no Podman setup on an inactive storage volume", volume_ops.mock_calls == [volume_projection])

    volume_unmount = call.run(["umount", str(podman_volume)], check=True, timeout=60)
    podman_unmount = call.umount(str(podman_dir), st.UMOUNT_NOFOLLOW)
    volume = get_volume.return_value

    def require_volume_lock():
        if shared_lock_available(volume_lock):
            raise AssertionError("a competing volume operation could acquire the lock")

    def get_locked_volume(_name):
        require_volume_lock()
        return volume

    with patch.dict(os.environ, LOCACHY_DRIVES_DIR=str(projection_top)):
        conflict = storage_mi(projection_leaf, volume_opts).replace("/dev/fixture", "/dev/foreign")
        podman_mi.write_text(podman_parent_mi + podman_suid_mi + conflict, encoding="utf-8")
        volume_ops.reset_mock()
        expect_error("unmount: rejects foreign projection before touching the Podman mount",
                     lambda: st.umount_volume("pool"), "mount conflict")
        check("unmount: conflict performs no mount changes", not volume_ops.mock_calls)

    get_volume.side_effect = get_locked_volume
    podman_mi.write_text(podman_parent_mi + podman_suid_mi, encoding="utf-8")
    volume_ops.reset_mock()
    with migration_lock.open("a+") as held:
        fcntl.flock(held, fcntl.LOCK_SH | fcntl.LOCK_NB)
        expect_error("Volume unmount: refuses while a compute start holds the shared lock",
                     lambda: st.umount_volume("pool"), "compute operations are in progress; retry unmount when they finish")
        check("Volume unmount: blocked by a shared holder leaves the volume untouched and releases the volume lock",
              not volume_ops.mock_calls and shared_lock_available(volume_lock))

    env_group = compute_cgroups / "env-fixture"
    env_group.mkdir(parents=True)
    populated = env_group / "cgroup.events"
    populated.write_text("populated 1\nfrozen 0\n", encoding="utf-8")
    volume_ops.reset_mock()
    expect_error("Volume unmount: refuses active workloads on the mounted Podman store, even if rc.conf differs",
                 lambda: st.umount_volume("pool"), "backs active compute workloads")
    check("Volume unmount: active workloads leave the volume untouched and release the volume lock",
          not volume_ops.mock_calls and shared_lock_available(volume_lock) and shared_lock_available(migration_lock))
    podman_mi.write_text(podman_parent_mi, encoding="utf-8")
    compute_setting.return_value = "pool"
    expect_error("Volume unmount: refuses active workloads on the configured compute store without a Podman bind",
                 lambda: st.umount_volume("pool"), "backs active compute workloads")
    lsys = st.lsys
    check("cgroup wait times out while the subtree is populated",
          not lsys.cgroup_wait_empty(env_group, deadline=time.monotonic() + 0.01))
    populated.write_text("populated 0\n", encoding="utf-8")
    check("cgroup wait sees an empty group and permits only explicitly absent groups",
          lsys.cgroup_wait_empty(env_group, deadline=time.monotonic())
          and lsys.cgroup_wait_empty(env_group / "removed", deadline=time.monotonic(), missing="gone"))
    with patch.object(lsys, "_read_cgroup_events", side_effect=PermissionError(errno.EACCES, "denied")):
        expect_error("cgroup permission errors do not permit unmount", lambda: st.umount_volume("pool"),
                     "cannot check for active compute workloads")
    for proc_path in (compute_cgroups / "vm-fixture/cgroup.procs", env_group / "podman/libpod-fixture/cgroup.procs"):
        proc_path.parent.mkdir(parents=True)
        proc_path.write_text("12345\n", encoding="utf-8")
        expect_error(f"Volume unmount: refuses a live PID in {proc_path.parent.name}",
                     lambda: st.umount_volume("pool"), "backs active compute workloads")
        proc_path.unlink()
    populated.write_text("populated 1\n", encoding="utf-8")
    podman_mi.write_text(podman_parent_mi + podman_suid_mi, encoding="utf-8")
    volume_ops.reset_mock()
    unmount_calls = [podman_unmount, call.unproject("pool"), volume_unmount]

    def check_unmount_locks(*args, maintenance=True, **kwargs):
        require_volume_lock()
        if maintenance and shared_lock_available(migration_lock):
            raise AssertionError("a compute start could acquire the maintenance lock before unmount finished")

    for op in (volume_ops.umount, volume_ops.unproject, volume_ops.run):
        op.side_effect = partial(check_unmount_locks, maintenance=False)
    with patch.object(st, "load_config", return_value={"volumes": [{"name": "pool"}]}):
        check("Volume unmount: shutdown skips the interactive workload check",
              st.umount_all() == {"unmounted": ["pool"], "errors": {}}
              and os.environ.pop("DM_DISABLE_UDEV", "") == "1"  # udevd has ended: nothing waits for it
              and volume_ops.mock_calls == unmount_calls and shared_lock_available(volume_lock))
    populated.unlink()
    volume_ops.reset_mock()

    def check_active_under_lock():
        check_unmount_locks()
        return workloads_active()

    for op in (volume_ops.umount, volume_ops.unproject, volume_ops.run):
        op.side_effect = check_unmount_locks
    workloads_active = st._compute_workloads_active
    with patch.object(st, "_compute_workloads_active", side_effect=check_active_under_lock) as active_check:
        check("Volume unmount: checks workloads and unmounts Podman before the volume under both locks",
              st.umount_volume("pool")["unmounted"] is True
              and active_check.call_count == 1 and volume_ops.mock_calls == unmount_calls)
    check("Volume unmount: both locks can be acquired after unmount completes",
          shared_lock_available(volume_lock) and shared_lock_available(migration_lock))
    podman_mi.write_text(podman_parent_mi, encoding="utf-8")
    volume_ops.reset_mock()
    st.umount_volume("pool")
    check("Volume unmount: a store directory that is not a mountpoint is skipped",
          volume_ops.mock_calls == [call.unproject("pool"), volume_unmount], str(volume_ops.mock_calls))
    podman_mi.write_text(podman_parent_mi + podman_suid_mi, encoding="utf-8")
    volume_ops.reset_mock()

    def busy_podman(*args):
        check_unmount_locks()
        raise st.StorageError("Device or resource busy")

    volume_ops.umount.side_effect = busy_podman
    expect_error("Volume unmount: reports a busy Podman mount", lambda: st.umount_volume("pool"), "resource busy")
    check("Volume unmount: a busy Podman mount leaves the volume and projection alone, and releases both locks",
          volume_ops.mock_calls == [podman_unmount]
          and shared_lock_available(volume_lock) and shared_lock_available(migration_lock))

real_open = os.open
with patch.object(st.lsys, "is_host_init_root", return_value=True), patch.object(st.os, "setns") as setns, \
     patch.object(st.os, "open", side_effect=lambda path, *a, **k: real_open(str(path).replace("/proc/1/", "/proc/self/"), *a, **k)), \
     patch.object(st.os, "chdir") as chdir, patch.object(st.os, "readlink", side_effect=["mnt:[2]", "mnt:[1]", "mnt:[1]", "mnt:[1]"]):
    for _shell in range(2):
        with st._lock_volumes(target_root):
            pass
    check("a change made in a terminal, with mounts of its own, is made in the host's, once",
          setns.call_args_list == [call(ANY, os.CLONE_NEWNS)] and chdir.call_args_list == [call(os.getcwd())])

# 5. Real mkfs.ext4 and mkfs.btrfs -d raid1 -m raid1 on sparse image files
if shutil.which("mkfs.ext4"):
    ext4_img = OUT / "disk-ext4.img"
    with open(ext4_img, "wb") as fh:
        fh.truncate(32 * 1024 * 1024)
    p_ext4 = subprocess.run(["mkfs.ext4", "-F", "-L", "data", str(ext4_img)], capture_output=True, text=True)
    p_blkid = subprocess.run(["blkid", "-o", "value", "-s", "TYPE", str(ext4_img)], capture_output=True, text=True)
    check("mkfs: real mkfs.ext4 formats sparse image cleanly",
          p_ext4.returncode == 0 and p_blkid.stdout.strip() == "ext4",
          p_ext4.stderr + p_blkid.stdout)
else:
    print("SKIP: mkfs.ext4 not installed", flush=True)

if shutil.which("mkfs.btrfs"):
    b1 = OUT / "btrfs-a.img"
    b2 = OUT / "btrfs-b.img"
    for p in (b1, b2):
        with open(p, "wb") as fh:
            fh.truncate(256 * 1024 * 1024)
    mprof = st.btrfs_metadata_profile("raid1", 2)
    p_btrfs = subprocess.run(
        ["mkfs.btrfs", "-f", "-L", "pool", "-d", "raid1", "-m", mprof, str(b1), str(b2)],
        capture_output=True, text=True,
    )
    out_txt = p_btrfs.stdout + p_btrfs.stderr
    # Verify both disks share the same Btrfs fsid and metadata/data profiles are RAID1
    u1 = subprocess.run(["blkid", "-o", "value", "-s", "UUID", str(b1)], capture_output=True, text=True).stdout.strip()
    u2 = subprocess.run(["blkid", "-o", "value", "-s", "UUID", str(b2)], capture_output=True, text=True).stdout.strip()
    check("mkfs: real mkfs.btrfs -d raid1 -m raid1 creates 2-disk RAID1 array with shared UUID",
          p_btrfs.returncode == 0
          and bool(u1) and u1 == u2
          and "Data:" in out_txt and "RAID1" in out_txt
          and "Metadata:" in out_txt,
          f"rc={p_btrfs.returncode} u1={u1} u2={u2} out={out_txt[:300]!r}")
else:
    print("SKIP: mkfs.btrfs not installed", flush=True)

# 5.5 Reserved tail layout (format_plan + sfdisk GPT on a sparse image + free_tail_bytes)
plan_full = st.format_plan(200 * 1024**3, 512, 0)
plan_res = st.format_plan(200 * 1024**3, 512, 50 * 1024)
check("reserve-tail: format_plan aligns end to 1 MiB and leaves requested tail >= 50 GiB",
      plan_full["full_disk"] is True
      and plan_res["full_disk"] is False
      and (plan_res["end_lba"] + 1) % 2048 == 0
      and plan_res["reserved_tail_bytes"] >= 50 * 1024**3
      and plan_res["size_bytes"] >= 1024**3,
      str(plan_res))

plan_4k = st.format_plan(200 * 1024**3, 4096, 50 * 1024)
check("reserve-tail: 4096-byte logical sectors align to 1 MiB and reserve >= 50 GiB",
      (plan_4k["end_lba"] + 1) % 256 == 0
      and plan_4k["reserved_tail_bytes"] >= 50 * 1024**3
      and plan_4k["log_sec"] == 4096,
      str(plan_4k))

expect_error("reserve-tail: rejects negative --reserve-tail-mib",
             lambda: st.format_plan(200 * 1024**3, 512, -1), "0 or more")
expect_error("reserve-tail: rejects reservation leaving < 1 GiB for volume",
             lambda: st.format_plan(2 * 1024**3, 512, 1500), "less than 1 GiB")

# CLI refuses --reserve-tail-mib on --mode attach before touching any disk
r_rt_bad = run_cli("create", "--name", "badrt", "--mode", "attach", "--role", "shared",
                   "--dev", "/dev/nvme1n1p2", "--reserve-tail-mib", "1024", "--root", str(target_root), "--no-mount")
check("reserve-tail: CLI rejects --reserve-tail-mib with --mode attach",
      r_rt_bad.returncode != 0 and "mode format" in r_rt_bad.stderr, r_rt_bad.stdout + r_rt_bad.stderr)

# Real GPT partitioning with sfdisk on a sparse 2 GiB image leaving a 512 MiB tail
if shutil.which("sfdisk"):
    tail_img = OUT / "tail-disk.img"
    tail_size = 2 * 1024**3
    with open(tail_img, "wb") as fh:
        fh.truncate(tail_size)
    tplan = st.format_plan(tail_size, 512, 512)
    script = (
        f"label: gpt\nstart={tplan['start_lba']}, size={tplan['size_sectors']}, "
        f"type={st.GPT_TYPE_LINUX_DATA}, name=\"locachy-data\"\n"
    )
    p_sf = subprocess.run(["sfdisk", "--no-reread", str(tail_img)], input=script, capture_output=True, text=True)
    p_dump = subprocess.run(["sfdisk", "-J", str(tail_img)], capture_output=True, text=True)
    pt = json.loads(p_dump.stdout)["partitiontable"] if p_dump.returncode == 0 else {}
    parts = pt.get("partitions") or []
    p1 = parts[0] if parts else {}
    free_after = st.free_tail_bytes({
        "size": tail_size,
        "log-sec": 512,
        "children": [{"type": "part", "start": p1.get("start"), "size": int(p1.get("size", 0)) * 512}],
    })
    check("reserve-tail: real sfdisk GPT leaves >= 512 MiB unallocated tail after p1",
          p_sf.returncode == 0
          and len(parts) == 1
          and p1.get("start") == tplan["start_lba"]
          and p1.get("size") == tplan["size_sectors"]
          and free_after is not None and free_after >= 512 * 1024**2,
          f"rc={p_sf.returncode} p1={p1} free_after={free_after} err={p_sf.stderr}")
else:
    print("SKIP: sfdisk not installed", flush=True)

# free_tail_bytes returns None when a partition lacks START, and exact unallocated bytes on a blank disk
check("free-tail: blank disk reports usable bytes; missing START reports None",
      (st.free_tail_bytes({"size": 10 * 1024**3, "log-sec": 512, "children": []}) or 0) > 9 * 1024**3
      and st.free_tail_bytes({"size": 10 * 1024**3, "log-sec": 512, "children": [{"type": "part", "size": 1024**3}]}) is None)

# The live-medium probe must protect every physical ancestor, even when copied to RAM.
archiso = OUT / "archiso-fixture"
marker = archiso / "medium-disk"
archiso.mkdir()
mounted = lambda source: {"filesystems": [{"target": str(archiso / "bootmnt"), "source": source}]}
with patch.object(st, "ARCHISO_DIR", archiso), patch.object(st, "MEDIUM_DISK", marker):
    sources = {"/dev/mapper/live": "/dev/mapper/live crypt\n/dev/sda1 part\n/dev/sda disk\n/dev/sdb1 part\n/dev/sdb disk\n",
               "/dev/sr0": "/dev/sr0 rom\n", "/dev/loop7": "/dev/loop7 loop\n",
               "/dev/nvme3n1": "/dev/nvme3n1 disk\n"}
    check("live medium: protect every underlying disk", st.live_medium_disks(mounted("/dev/mapper/live"),
          output=lambda argv: sources[argv[-1]]) == {"/dev/sda", "/dev/sdb"})
    check("live medium: an optical disc is its own whole device", st.live_medium_disks(mounted("/dev/sr0[/medium]"),
          output=lambda argv: sources[argv[-1]]) == {"/dev/sr0"})
    loop = OUT / "live-medium-sysfs/loop10073/loop"
    loop.mkdir(parents=True)
    backing = archiso / "img_dev" / "medium.iso"
    (loop / "backing_file").write_text(str(backing) + "\n")
    old_live = mounted("/dev/loop10073")
    with patch.object(st, "SYS_BLOCK_DIR", loop.parents[1]):
        expect_error("live medium: a boot loop without a reachable backing device is refused", lambda: st.live_medium_disks(
            old_live, output=lambda argv: sources[argv[-1]]), "physical device")
        old_live["filesystems"].append({"target": str(backing.parent), "source": "/dev/nvme3n1"})
        check("live medium: follows a mounted image on older media to its disk", st.live_medium_disks(
            old_live, output=lambda argv: sources[argv[-1]]) == {"/dev/nvme3n1"})
    old_live = {"filesystems": [{"target": str(archiso / "airootfs"), "source": "/dev/loop10073"},
                                {"target": str(archiso / "cowspace"), "source": "tmpfs"}]}
    check("live medium: old copy-to-RAM boot with no marker or medium mount is allowed",
          st.live_medium_disks(old_live, output=lambda argv: sources[argv[-1]]) == set())
    def boot_probe(argv):
        if argv[0] == "findmnt":
            return json.dumps({"filesystems": [{"target": "/", "source": "airootfs"}]})
        if "PTUUID" in ",".join(argv):
            return json.dumps({"blockdevices": [{"path": "/dev/nvme3n1", "type": "disk", "ptuuid": "ca11-ab1e"}]})
        return sources[argv[-1]]

    def format_target():
        return st._ensure_safe_target_disks(["/dev/nvme3n1"], mode="format", cfg={"volumes": []},
                                            blockdevices=fixture_a["blockdevices"])

    with patch.object(st, "_probe_output", side_effect=lambda argv, **_: boot_probe(argv)):
        marker.write_text("CA11-AB1E\n", encoding="utf-8")
        expect_error("live medium: format refuses its unmounted disk after copy to RAM", format_target, "live medium's disk")
        marker.write_text("", encoding="utf-8")
        expect_error("live medium: no destructive target when the medium has no recorded IDs", format_target, "is empty")
        marker.write_text("taken-out\n", encoding="utf-8")
        check("live medium: none is left once the recorded one was taken out", st.live_medium_disks() == set())

# 5.6 Maintenance Windows partitions (locachy-winmaint): never formatted, never attached.
def wm_part(path, uid, label, fstype, size, start, uuid=None):
    return {"path": path, "type": "part", "partuuid": uid, "partlabel": label, "uuid": uuid, "fstype": fstype,
            "label": None, "size": size, "start": start, "mountpoints": [None]}

def wm_disk(path, size, children):
    return {"path": path, "name": path, "kname": path[5:], "type": "disk", "size": size, "model": "WM",
            "serial": path[5:], "tran": "nvme", "log-sec": 512, "mountpoints": [None], "ro": False, "rm": False,
            "children": children}

def triplet(disk, base, start):
    return [wm_part(f"{disk}p{base}", f"{disk[-3:]}00000-0000-0000-0000-00000000000{base}", "LOCACHY_WIN_ESP",
                    "vfat", 128 * 1024**2, start, "AAAA-000" + str(base)),
            wm_part(f"{disk}p{base + 1}", f"{disk[-3:]}00000-0000-0000-0000-00000000000{base + 1}", "LOCACHY_WIN_MSR",
                    None, 16 * 1024**2, start + 262144),
            wm_part(f"{disk}p{base + 2}", f"{disk[-3:]}00000-0000-0000-0000-00000000000{base + 2}", "LOCACHY_WIN_C",
                    "ntfs", 48 * 1024**3, start + 294912, "0123456789ABCDE" + str(base))]

wm_tree = json.loads(json.dumps(fixture_a["blockdevices"])) + [
    # A secondary disk holding only the Maintenance Windows partitions.
    wm_disk("/dev/nvme5n1", 256 * 1024**3, triplet("/dev/nvme5n1", 1, 2048)),
    # A shared disk: a LOCachy volume, the triplet in its reserved tail.
    wm_disk("/dev/nvme6n1", 512 * 1024**3,
            [wm_part("/dev/nvme6n1p1", "61616161-0000-0000-0000-000000000001", "locachy-data", "ext4",
                     400 * 1024**3, 2048, "61616161-aaaa-bbbb-cccc-000000000001")]
            + triplet("/dev/nvme6n1", 2, 838862848)),
    # Windows partitions without their GPT names: known by the PARTUUIDs in state.json.
    wm_disk("/dev/nvme7n1", 256 * 1024**3,
            [wm_part("/dev/nvme7n1p1", "71717171-0000-0000-0000-000000000003", "", "ntfs", 48 * 1024**3, 2048,
                     "7171717171717171")]),
]
wm_root = OUT / "wm-root"
wm_state = wm_root / "var/lib/locachy/winmaint/state.json"
wm_state.parent.mkdir(parents=True)
wm_state.write_text(json.dumps({"schema": 1, "disk": "/dev/nvme7n1", "partitions": {
    "c": {"part_guid": "71717171-0000-0000-0000-000000000003", "sectors": 48 * 2097152}}}), encoding="utf-8")
cfg = st.load_config(root=wm_root)
cfg["volumes"].append(st.validate_volume_entry({
    "name": "data", "topology": "single", "fs": "ext4", "raid": "", "role": "shared", "encrypt": "none",
    "auto_mount": True, "fs_uuid": "61616161-aaaa-bbbb-cccc-000000000001",
    "members": [{"part_uuid": "61616161-0000-0000-0000-000000000001", "luks_uuid": "", "mapper": "", "keyfile": ""}],
    "mount_options": "", "created_at": "2026-11-24T00:00:00Z"}))
st.save_config(cfg, root=wm_root)

def wm_disks(root=wm_root):
    return {d["path"]: d for d in st.list_disks(root=root, blockdevices=wm_tree)}

ld = wm_disks()
d5, d6, d7 = ld.get("/dev/nvme5n1", {}), ld.get("/dev/nvme6n1", {}), ld.get("/dev/nvme7n1", {})
check("winmaint: a disk with only Windows partitions is listed, never available for format, and says why",
      d5 and not d5["available_for_format"] and d5["maintenance_windows"] and not d5["system"]
      and "Maintenance Windows" in d5["in_use_reason"], json.dumps(d5)[:400])
check("winmaint: its Windows ESP, MSR and C: (vfat, ntfs) are never attachable",
      d5 and all(p["maintenance_windows"] and not p["attachable"] for p in d5["partitions"]), json.dumps(d5)[:400])
check("winmaint: the shared disk shows its volume and Maintenance Windows",
      d6 and not d6["available_for_format"] and "volume:data" in d6["in_use_reason"]
      and "Maintenance Windows" in d6["in_use_reason"], json.dumps(d6)[:400])
check("winmaint: a partition recorded in state.json counts without its GPT name; without the record it does not",
      d7 and d7["maintenance_windows"] and not d7["partitions"][0]["attachable"]
      and wm_disks(OUT / "no-state-root")["/dev/nvme7n1"]["available_for_format"], json.dumps(d7)[:400])

# Any other mount or a holder (LVM, md, dm-crypt) makes a disk in use: never
# offered for format nor formatted, and not reported as a system disk.
def busy_part(path, n, fstype, **extra):
    return dict(wm_part(path, f"b{n}b{n}b{n}b{n}-0000-0000-0000-00000000000{n}", "", fstype, 64 * 1024**3, 2048), **extra)

busy_tree = [
    wm_disk("/dev/sdb", 64 * 1024**3, [busy_part("/dev/sdb1", 1, "ext4", mountpoints=["/mnt/backup"])]),
    wm_disk("/dev/sdc", 64 * 1024**3, [busy_part("/dev/sdc1", 2, "LVM2_member", children=[
        {"path": "/dev/mapper/vg-lv", "name": "vg-lv", "type": "lvm", "mountpoints": [None]}])]),
    wm_disk("/dev/sde", 64 * 1024**3, [busy_part("/dev/sde1", 3, "ext4")]),
]
bd = {d["path"]: d for d in st.list_disks(root=OUT / "busy-root", blockdevices=busy_tree)}
sb, sc, se = bd.get("/dev/sdb", {}), bd.get("/dev/sdc", {}), bd.get("/dev/sde", {})
check("in use: a disk with a partition mounted elsewhere is never available for format, and says where",
      sb and not sb["available_for_format"] and not sb["system"] and "mounted at /mnt/backup" in sb["in_use_reason"],
      json.dumps(sb)[:400])
check("in use: a disk held by LVM is never available for format",
      sc and not sc["available_for_format"] and "held by lvm" in sc["in_use_reason"], json.dumps(sc)[:400])
check("in use: an idle disk stays available for format", se and se["available_for_format"], json.dumps(se)[:400])
for disk, why in (("/dev/sdb", "mounted at /mnt/backup"), ("/dev/sdc", "held by lvm")):
    expect_error(f"in use: format refuses {disk} ({why})",
                 lambda disk=disk: st._ensure_safe_target_disks([disk], mode="format", cfg={"schema": 1, "volumes": []},
                                                                blockdevices=busy_tree), why)
expect_error("in use: attach refuses a mounted partition",
             lambda: st._ensure_safe_target_disks(["/dev/sdb1"], mode="attach", cfg={"schema": 1, "volumes": []},
                                                  blockdevices=busy_tree), "mounted at /mnt/backup")
nodes, _ = st._ensure_safe_target_disks(["/dev/sde1"], mode="attach", cfg={"schema": 1, "volumes": []},
                                        blockdevices=busy_tree)
check("in use: an idle partition can still be attached", [n["path"] for n in nodes] == ["/dev/sde1"])
# Device-mapper may hold an otherwise attachable filesystem before it appears in lsblk.
claim_tree = [wm_disk("/dev/sdf", 64 * 1024**3, [busy_part("/dev/sdf1", 4, "ext4", **{"maj:min": "8:81"})])]
holders = OUT / "sys-dev-block/8:81/holders"
holders.mkdir(parents=True)
(holders / "dm-7").symlink_to("../../../dm-7")  # Kernel-reported holder: its presence is enough.
with patch.object(st, "SYS_DEV_BLOCK", OUT / "sys-dev-block"):
    expect_error("attach refuses a kernel holder absent from lsblk", lambda: st.create_volume(
        name="held", mode="attach", role="data", devs=["/dev/sdf1"], root=OUT / "held-target",
        no_mount=True, blockdevices=claim_tree), "held by dm-7")
    (OUT / "dm-7/dm").mkdir(parents=True)
    (OUT / "dm-7/dm/name").write_text("backup-disk\n")
    (holders / "dm-7").unlink()
    (holders / "dm-7").symlink_to(OUT / "dm-7")
    check("a device-mapper holder is named by its mapping",
          st.busy_reason(*st.busy_nodes(claim_tree[0]["children"][0])[0]) == "held by dm-7 (backup-disk) /dev/sdf1")
    check("kernel holder makes the partition unattachable in inventory", not st.list_disks(
        root=OUT / "held-target", blockdevices=claim_tree)[0]["partitions"][0]["attachable"])
# A mounted Btrfs on /dev/sdb1 and /dev/sde1: lsblk shows its mount point at the first alone, the kernel lists both.
for member in ("sdb1", "sde1"):
    (OUT / "sys-btrfs/e6637f8e-8e41-40ef-b658-3b5acb94f808/devices" / member).mkdir(parents=True)
(OUT / "sys-btrfs/features").mkdir()
with patch.object(st, "SYS_BTRFS_DIR", str(OUT / "sys-btrfs")):
    se = {d["path"]: d for d in st.list_disks(root=OUT / "busy-root", blockdevices=busy_tree)}["/dev/sde"]
    check("in use: a disk with another device of a mounted Btrfs is never available for format",
          not se["available_for_format"] and "held by btrfs /dev/sde1" in se["in_use_reason"]
          and not se["partitions"][0]["attachable"], json.dumps(se)[:400])
    for mode, device in (("format", "/dev/sde"), ("attach", "/dev/sde1")):
        expect_error(f"in use: {mode} refuses {device} (held by btrfs)",
                     lambda mode=mode, device=device: st._ensure_safe_target_disks(
                         [device], mode=mode, cfg={"schema": 1, "volumes": []}, blockdevices=busy_tree), "held by btrfs")
    check("mounted devices: findmnt's SOURCE of a subvolume names every device of its Btrfs",
          st.mounted_devices("/dev/sde1[/@]") == ["/dev/sdb1", "/dev/sde1"]
          and st.mounted_devices("/dev/sdc1[/arm/root]") == st.mounted_devices("/dev/sdc1") == ["/dev/sdc1"])

def no_disk_writes(*a, **k):
    raise AssertionError("reached partitioning")

real_partition, st._partition_single_gpt = st._partition_single_gpt, no_disk_writes
try:
    st.remove_volume("data", root=wm_root)
    ld = wm_disks()
    d6 = ld.get("/dev/nvme6n1", {})
    p6 = {p["path"]: p for p in d6.get("partitions", [])}
    check("winmaint: after remove data the shared disk is still never available for format",
          d6 and not d6["available_for_format"] and d6["in_use_reason"] == "Maintenance Windows", json.dumps(d6)[:400])
    check("winmaint: after remove data its data partition can be attached again, its Windows partitions cannot",
          p6.get("/dev/nvme6n1p1", {}).get("attachable") is True
          and not any(p6[x]["attachable"] for x in ("/dev/nvme6n1p2", "/dev/nvme6n1p3", "/dev/nvme6n1p4")),
          json.dumps(p6)[:400])
    for name, disk in (("only-windows", "/dev/nvme5n1"), ("shared", "/dev/nvme6n1")):
        expect_error(f"winmaint: create --mode format refuses the {name} disk before any write",
                     lambda disk=disk: st.create_volume(name="x", mode="format", role="shared", devs=[disk],
                                                        encrypt="none", root=str(wm_root), no_mount=True,
                                                        blockdevices=wm_tree), "Maintenance Windows")
    expect_error("winmaint: an array member disk holding Windows partitions is refused",
                 lambda: st.create_volume(name="arr", mode="array", role="compute", devs=["/dev/nvme3n1", "/dev/nvme5n1"],
                                          encrypt="none", root=str(wm_root), no_mount=True, blockdevices=wm_tree),
                 "Maintenance Windows")
    for part in ("/dev/nvme5n1p3", "/dev/nvme5n1p1", "/dev/nvme7n1p1"):
        expect_error(f"winmaint: attach refuses {part}",
                     lambda part=part: st.create_volume(name="win", mode="attach", role="data", devs=[part],
                                                        root=str(wm_root), no_mount=True, blockdevices=wm_tree),
                     "Maintenance Windows")
    nodes, _ = st._ensure_safe_target_disks(["/dev/nvme6n1p1"], mode="attach", cfg={"schema": 1, "volumes": []},
                                            blockdevices=wm_tree)
    check("winmaint: another partition on a Maintenance Windows disk can still be attached",
          [n["path"] for n in nodes] == ["/dev/nvme6n1p1"])
    # A volume that resolves to a Windows partition is never wiped (checked before anything changes).
    live_vfile = OUT / "wm-live/volumes.json"
    os.environ["LOCACHY_VOLUMES_FILE"] = str(live_vfile)
    st.save_config({"schema": 1, "volumes": [st.validate_volume_entry({
        "name": "winc", "topology": "single", "fs": "ntfs", "raid": "", "role": "data", "encrypt": "none",
        "auto_mount": False, "fs_uuid": "0123456789ABCDE1",
        "members": [{"part_uuid": "5n100000-0000-0000-0000-000000000003", "luks_uuid": "", "mapper": "",
                     "keyfile": ""}],
        "mount_options": "", "created_at": "2026-11-24T00:00:00Z"})]})
    expect_error("winmaint: remove --wipe refuses a member that is a Maintenance Windows partition",
                 lambda: st.remove_volume("winc", wipe=True, blockdevices=wm_tree), "Maintenance Windows")
    check("winmaint: the refused wipe left the volume registered",
          [v["name"] for v in st.load_config()["volumes"]] == ["winc"])
    del os.environ["LOCACHY_VOLUMES_FILE"]
finally:
    st._partition_single_gpt = real_partition

wm_file = OUT / "lsblk-winmaint.json"
wm_file.write_text(json.dumps({"blockdevices": wm_tree}), encoding="utf-8")
wm_env = dict(os.environ, LOCACHY_STORAGE_LSBLK_JSON=str(wm_file))
r_wm = subprocess.run(["python3", CLI, "list-disks", "--root", str(wm_root)], env=wm_env, capture_output=True,
                      text=True, timeout=30)
wm_lines = r_wm.stdout.splitlines()
check("winmaint: list-disks text says in-use (Maintenance Windows) and marks the Windows partitions",
      r_wm.returncode == 0
      and any(l.startswith("/dev/nvme5n1\t") and l.endswith("in-use (Maintenance Windows)") for l in wm_lines)
      and any(l.strip().startswith("/dev/nvme5n1p3") and "Maintenance Windows (never attached)" in l for l in wm_lines),
      r_wm.stdout + r_wm.stderr)
r_wm_st = subprocess.run(["python3", CLI, "status", "--json", "--root", str(wm_root)], env=wm_env,
                         capture_output=True, text=True, timeout=30)
wm_st = {d["path"]: d for d in json.loads(r_wm_st.stdout)["available_disks"]} if r_wm_st.returncode == 0 else {}
check("winmaint: status --json lists the disk with its reason",
      wm_st.get("/dev/nvme5n1", {}).get("in_use_reason") == "Maintenance Windows", r_wm_st.stdout[:300] + r_wm_st.stderr)
r_wm_att = subprocess.run(["python3", CLI, "create", "--name", "winc", "--mode", "attach", "--role", "data",
                           "--dev", "/dev/nvme5n1p3", "--root", str(wm_root), "--no-mount"], env=wm_env,
                          capture_output=True, text=True, timeout=30)
check("winmaint: CLI create --mode attach refuses Windows C: with the reason",
      r_wm_att.returncode != 0 and "Maintenance Windows" in r_wm_att.stderr
      and "winc" not in (wm_root / "etc/locachy/volumes.json").read_text(encoding="utf-8"),
      r_wm_att.stdout + r_wm_att.stderr)

readonly_disk = wm_disk("/dev/sdf", 64 << 30, [dict(busy_part("/dev/sdf1", 4, "ext4"), ro=True, uuid="abcd-1234")])
readonly_create = partial(st.create_volume, mode="attach", role="data", devs=["/dev/sdf1"], blockdevices=[readonly_disk])
check("attach: accepts plain registration of a read-only partition",
      readonly_create(name="readonly-offline", root=OUT / "readonly-target", no_mount=True)["fs_uuid"] == "abcd-1234")
with patch.dict(os.environ, LOCACHY_VOLUMES_FILE=str(OUT / "readonly-live.json")), \
     patch.object(st, "mount_volume") as mount_readonly:
    expect_error("attach: refuses to initiate a read-write mount of a read-only partition",
                 lambda: readonly_create(name="readonly-rw"), "read-only")
    check("attach: accepts a read-only mount of a read-only partition",
          readonly_create(name="readonly-ro", mount_options="ro")["mount_options"] == "ro"
          and mount_readonly.call_args_list == [call("readonly-ro")])

# 5.7 Pre-udev boot auto-mount: null lsblk metadata enriched by blkid/sfdisk,
#     sysfs dm lookup for missing /dev/mapper/<name>, and bounded missing-member retry.
preudev_tree = [
    {
        "path": "/dev/nvme1n1", "name": "/dev/nvme1n1", "kname": "nvme1n1", "type": "disk",
        "pkname": None, "partuuid": None, "partlabel": None, "uuid": None, "fstype": None, "label": None,
        "size": 2000000000000, "model": "Data-NVMe", "serial": "SDATA", "tran": "nvme",
        "mountpoints": [None], "ro": False, "rm": False,
        "children": [
            {
                "path": "/dev/nvme1n1p1", "name": "/dev/nvme1n1p1", "kname": "nvme1n1p1", "type": "part",
                "pkname": "nvme1n1", "partuuid": None, "partlabel": None, "uuid": None, "fstype": None,
                "label": None, "size": 2000000000000, "mountpoints": [None],
            }
        ],
    }
]
with patch.object(st, "_run", side_effect=st.StorageError("required tool not found: blkid")):
    check("pre-udev: a probe that cannot run finds nothing", st._probe_quiet(["blkid", "/dev/nvme1n1p1"]) == "")
with patch.object(st.lsys, "probe_blkid", side_effect=lambda p, **_kw: (
        {"UUID": "4f55d91e-27a0-4cd7-9a30-7d4582c9d26d", "TYPE": "crypto_LUKS"}
        if p == "/dev/nvme1n1p1" else {})), \
     patch.object(st.lsys, "probe_sfdisk_parts", side_effect=lambda d, **_kw: (
        {"/dev/nvme1n1p1": {"partuuid": "65c9f417-e3a3-401e-9365-f1cd7026059d", "partlabel": "locachy-data"}}
        if d == "/dev/nvme1n1" else {})):
    with patch.object(st.lsys, "lsblk_devices", return_value=preudev_tree), \
         patch.dict(os.environ, {"LOCACHY_STORAGE_ENRICH_FIXTURE": "1"}):
        enriched = st.probe_lsblk("pre-udev fixture")
    pnode = enriched[0]["children"][0]
    vol_omen = st.validate_volume_entry({
        "name": "data", "topology": "single", "fs": "btrfs", "raid": "", "role": "shared",
        "encrypt": "luks", "auto_mount": True, "fs_uuid": "5f83c5d4-5408-4882-840a-be89699d8f53",
        "members": [{
            "part_uuid": "65c9f417-e3a3-401e-9365-f1cd7026059d",
            "luks_uuid": "4f55d91e-27a0-4cd7-9a30-7d4582c9d26d",
            "mapper": "locachy-vol-data-0",
            "keyfile": "/etc/locachy/keys/vol-data-0.key",
        }],
        "mount_options": "", "created_at": "2026-11-26T13:42:58Z",
    })
    res_pre = st.resolve_volume_members(vol_omen, blockdevices=enriched)
    check("pre-udev: blkid+sfdisk enrichment fills null lsblk fields and resolves LUKS member",
          pnode["uuid"] == "4f55d91e-27a0-4cd7-9a30-7d4582c9d26d"
          and pnode["partuuid"] == "65c9f417-e3a3-401e-9365-f1cd7026059d"
          and pnode["fstype"] == "crypto_LUKS"
          and res_pre[0]["present"] is True
          and res_pre[0]["device_path"] == "/dev/nvme1n1p1",
          f"pnode={pnode} res={res_pre}")

# The real probe must request PARTTYPE and still recognize an ESP when its GPT name is arbitrary.
parttype = "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"
esp_item = busy_part("/dev/sdf1", 4, "vfat", partlabel="unusual", uuid="ABCD-1234")

def lsblk_with_esp(columns, **kwargs):
    if "PARTTYPE" not in columns.split(","):
        raise AssertionError("the real lsblk probe must request PARTTYPE")
    return [wm_disk("/dev/sdf", 64 * 1024**3, [dict(esp_item, parttype=parttype)])]

with patch.object(st.lsys, "lsblk_devices", side_effect=lsblk_with_esp), \
     patch.object(st, "live_medium_disks", return_value=set()), patch.object(st, "_partition_single_gpt", side_effect=no_disk_writes):
    expect_error("format recognizes an unmounted ESP by its GPT type instead of its name", lambda: st.create_volume(
        name="efi", mode="format", role="data", devs=["/dev/sdf"], root=OUT / "esp-target", no_mount=True),
        "EFI System Partition")
for fstype in ("crypto_LUKS", "LVM2_member", "linux_raid_member"):
    closed = [wm_disk("/dev/sdf", 64 * 1024**3, [busy_part("/dev/sdf1", 4, fstype)])]
    shown = {d["path"]: d for d in st.list_disks(root=OUT / "busy-root", blockdevices=closed)}["/dev/sdf"]
    check(f"a disk with a closed {fstype} partition is listed as not available, with the reason",
          not shown["available_for_format"] and not shown["in_use"] and shown["in_use_reason"] == f"/dev/sdf1 holds {fstype}",
          json.dumps(shown)[:400])
    expect_error(f"format refuses a disk with a closed {fstype} partition and says how to clear it",
                 lambda closed=closed: st._ensure_safe_target_disks(
                     ["/dev/sdf"], mode="format", cfg={"schema": 1, "volumes": []}, blockdevices=closed),
                 f"/dev/sdf1 holds {fstype}. If nothing on it is needed any more, clear it first: sudo wipefs -a /dev/sdf")

# Sysfs dm/name discovery for pre-udev mapper nodes
fake_sys_block = OUT / "fake-sys-block"
(fake_sys_block / "dm-2" / "dm").mkdir(parents=True)
(fake_sys_block / "dm-2" / "dm" / "name").write_text("locachy-vol-data-0\n", encoding="utf-8")
(fake_sys_block / "dm-2" / "dev").write_text("253:2\n", encoding="utf-8")
orig_sys_block = st.SYS_BLOCK_DIR
try:
    st.SYS_BLOCK_DIR = str(fake_sys_block)
    dm_hit = st._find_dm_for_mapper("locachy-vol-data-0")
    dm_miss = st._find_dm_for_mapper("locachy-vol-other-0")
    check("pre-udev: _find_dm_for_mapper locates active dm-2 device from sysfs",
          dm_hit == ("dm-2", 253, 2) and dm_miss is None, f"hit={dm_hit} miss={dm_miss}")
finally:
    st.SYS_BLOCK_DIR = orig_sys_block

# mount_all bounded retry: retries MissingMembersError, does NOT retry plain StorageError,
# and mount_volume itself raises MissingMembersError when member devices are absent.
retry_vfile = OUT / "retry-volumes.json"
retry_sroot = OUT / "retry-srv"
retry_mi = OUT / "retry-mountinfo"
retry_sroot.mkdir(parents=True, exist_ok=True)
retry_mi.write_text("", encoding="utf-8")
empty_lsblk = OUT / "empty-lsblk.json"
empty_lsblk.write_text(json.dumps({"blockdevices": []}), encoding="utf-8")
os.environ["LOCACHY_VOLUMES_FILE"] = str(retry_vfile)
os.environ["LOCACHY_STORAGE_ROOT"] = str(retry_sroot)
os.environ["LOCACHY_STORAGE_MOUNTINFO"] = str(retry_mi)
os.environ["LOCACHY_STORAGE_LSBLK_JSON"] = str(empty_lsblk)
os.environ["LOCACHY_STORAGE_MOUNT_RETRY_S"] = "0.01"
st.save_config({"schema": 1, "volumes": [vol_omen]})
try:
    raised_exc = None
    try:
        st.mount_volume("data")
    except Exception as exc:
        raised_exc = exc
    check("pre-udev: mount_volume raises MissingMembersError (not plain StorageError) when members are absent",
          type(raised_exc) is st.MissingMembersError and "missing 1/1 member(s)" in str(raised_exc),
          f"exc={type(raised_exc).__name__}: {raised_exc}")

    attempts = {"data": 0}
    orig_mount_vol = st.mount_volume
    def fake_mount_vol(name, **kw):
        attempts[name] = attempts.get(name, 0) + 1
        if attempts[name] == 1:
            raise st.MissingMembersError("volume 'data': missing 1/1 member(s): 4f55d91e")
        return {"name": name, "mountpoint": "/srv/storage/data", "drives_path": "", "already_mounted": False}
    try:
        st.mount_volume = fake_mount_vol
        mres = st.mount_all()
        check("pre-udev: mount_all retries MissingMembersError and succeeds on attempt 2",
              attempts["data"] == 2 and mres["mounted"] == ["data"] and not mres["errors"],
              f"attempts={attempts} res={mres}")

        plain_attempts = {"data": 0}
        def fake_mount_vol_plain(name, **kw):
            plain_attempts[name] = plain_attempts.get(name, 0) + 1
            raise st.StorageError("volume 'data': missing 1/1 member(s): 4f55d91e")
        st.mount_volume = fake_mount_vol_plain
        mres_plain = st.mount_all()
        check("pre-udev: mount_all does NOT retry plain StorageError even with missing-member text",
              plain_attempts["data"] == 1
              and not mres_plain["mounted"]
              and "data" in mres_plain["errors"]
              and "missing 1/1 member(s)" in mres_plain["errors"]["data"],
              f"attempts={plain_attempts} res={mres_plain}")
    finally:
        st.mount_volume = orig_mount_vol
finally:
    for k in (
        "LOCACHY_VOLUMES_FILE",
        "LOCACHY_STORAGE_ROOT",
        "LOCACHY_STORAGE_MOUNTINFO",
        "LOCACHY_STORAGE_LSBLK_JSON",
        "LOCACHY_STORAGE_MOUNT_RETRY_S",
    ):
        os.environ.pop(k, None)

# 5.8 Btrfs device stats parser & status_report health semantics
btrfs_counters = ("write_io_errs", "read_io_errs", "flush_io_errs", "corruption_errs", "generation_errs")


def btrfs_stats(**devices):
    """_btrfs_device_stats of what `btrfs device stats` prints for {device: its five counters}."""
    text = "".join(f"[/dev/mapper/{dev.replace('_', '-')}].{name:<16s} {n}\n"
                   for dev, numbers in devices.items() for name, n in zip(btrfs_counters, numbers))
    with patch.object(st, "_probe_output", return_value=text) as probe:
        parsed = st._btrfs_device_stats(Path("/srv/storage/pool"))
    check("btrfs-stats: asks btrfs for the mounted volume's counters",
          probe.call_args.args[0] == ["btrfs", "device", "stats", "/srv/storage/pool"], str(probe.call_args))
    return parsed


p_zero = btrfs_stats(locachy_vol_pool_0=(0, 0, 0, 0, 0), locachy_vol_pool_1=(0, 0, 0, 0, 0))
p_err = btrfs_stats(locachy_vol_pool_0=(2, 0, 0, 1, 0))
check("btrfs-stats: zero and nonzero counters of every device",
      p_zero == {"devices": {f"/dev/mapper/locachy-vol-pool-{i}": dict.fromkeys(btrfs_counters, 0) for i in (0, 1)},
                 "total_errors": 0}
      and p_err is not None and p_err["total_errors"] == 3
      and p_err["devices"]["/dev/mapper/locachy-vol-pool-0"]["write_io_errs"] == 2
      and p_err["devices"]["/dev/mapper/locachy-vol-pool-0"]["corruption_errs"] == 1,
      f"zero={p_zero} err={p_err}")
for garbage in ("", "ERROR: not a btrfs filesystem\n", "[/dev/x].write_io_errs    many\n"):
    with patch.object(st, "_probe_output", return_value=garbage):
        check(f"btrfs-stats: None on {garbage.strip() or 'no output'!r}", st._btrfs_device_stats(Path("/srv/storage/pool")) is None)
with patch.object(st, "_run", side_effect=st.StorageError("required tool not found: btrfs")):
    check("btrfs-stats: None when btrfs cannot run", st._btrfs_device_stats(Path("/srv/storage/pool")) is None)

# status_report health on a mounted btrfs volume across probe failure / zero errors / nonzero errors
btrfs_vfile = OUT / "btrfs-health-volumes.json"
btrfs_sroot = OUT / "btrfs-health-srv"
btrfs_drives = OUT / "btrfs-health-drives"
btrfs_rc = OUT / "btrfs-health-rc.conf"
btrfs_mp = btrfs_sroot / "pool"
btrfs_mp.mkdir(parents=True, exist_ok=True)
btrfs_drives.mkdir(parents=True, exist_ok=True)
btrfs_mi = OUT / "btrfs-health-mountinfo"
btrfs_mi_mp = str(btrfs_mp).replace(" ", "\\040")
btrfs_mi.write_text(
    f"999 1 0:99 / {btrfs_mi_mp} rw,noatime - btrfs /dev/mapper/locachy-vol-pool-0 rw\n",
    encoding="utf-8",
)
os.environ["LOCACHY_VOLUMES_FILE"] = str(btrfs_vfile)
os.environ["LOCACHY_STORAGE_ROOT"] = str(btrfs_sroot)
os.environ["LOCACHY_DRIVES_DIR"] = str(btrfs_drives)
os.environ["LOCACHY_STORAGE_RC"] = str(btrfs_rc)
os.environ["LOCACHY_STORAGE_MOUNTINFO"] = str(btrfs_mi)
st.save_config({"schema": 1, "volumes": [sample_vol]})
orig_btrfs_stats = st._btrfs_device_stats
try:
    st._btrfs_device_stats = lambda mp: None
    err_buf = io.StringIO()
    with contextlib.redirect_stderr(err_buf):
        rep_none = st.status_report(blockdevices=fixture_a["blockdevices"])
    v_none = rep_none["volumes"][0]
    check("btrfs-health: mounted btrfs with unprobeable stats reports 'unknown' and warns on stderr",
          v_none["mounted"] is True
          and v_none["health"] == "unknown"
          and v_none["btrfs_stats"] is None
          and "failed to probe btrfs device stats" in err_buf.getvalue(),
          f"vol={v_none} stderr={err_buf.getvalue()!r}")

    zero_stats = {"devices": {"/dev/mapper/locachy-vol-pool-0": {"write_io_errs": 0}}, "total_errors": 0}
    st._btrfs_device_stats = lambda mp: zero_stats
    err_buf = io.StringIO()
    with contextlib.redirect_stderr(err_buf):
        rep_zero = st.status_report(blockdevices=fixture_a["blockdevices"])
    v_zero = rep_zero["volumes"][0]
    check("btrfs-health: mounted btrfs with zero errors reports 'healthy' without the probe warning",
          v_zero["mounted"] is True
          and v_zero["health"] == "healthy"
          and v_zero["btrfs_stats"] == zero_stats
          and "failed to probe btrfs device stats" not in err_buf.getvalue(),
          f"vol={v_zero} stderr={err_buf.getvalue()!r}")

    io_err_stats = {"devices": {"/dev/mapper/locachy-vol-pool-0": {"read_io_errs": 4}}, "total_errors": 4}
    st._btrfs_device_stats = lambda mp: io_err_stats
    err_buf = io.StringIO()
    with contextlib.redirect_stderr(err_buf):
        rep_err = st.status_report(blockdevices=fixture_a["blockdevices"])
    v_err = rep_err["volumes"][0]
    check("btrfs-health: mounted btrfs with nonzero errors reports 'io-errors' without the probe warning",
          v_err["mounted"] is True
          and v_err["health"] == "io-errors"
          and v_err["btrfs_stats"] == io_err_stats
          and "failed to probe btrfs device stats" not in err_buf.getvalue(),
          f"vol={v_err} stderr={err_buf.getvalue()!r}")

    btrfs_mi.write_text("", encoding="utf-8")
    left_open = dict(st.resolve_volume_members(st.load_config()["volumes"][0], blockdevices=fixture_a["blockdevices"])[0],
                     mapper="locachy-vol-pool-0", mapper_open=True)
    with patch.object(st, "resolve_volume_members", return_value=[left_open]):
        v_open = st.status_report(blockdevices=fixture_a["blockdevices"])["volumes"][0]
    check("status: an unmounted volume whose LUKS mapping is open says so",
          not v_open["mounted"] and v_open["health"] == "still open" and "locachy-vol-pool-0" in v_open["error"], str(v_open))
finally:
    st._btrfs_device_stats = orig_btrfs_stats
    for k in (
        "LOCACHY_VOLUMES_FILE",
        "LOCACHY_STORAGE_ROOT",
        "LOCACHY_DRIVES_DIR",
        "LOCACHY_STORAGE_RC",
        "LOCACHY_STORAGE_MOUNTINFO",
    ):
        os.environ.pop(k, None)

# 5.9 Shared disk classification from drives.c (published file + --classify fallback),
#     dm-crypt holder attachability, and read_rc_value fail-closed on OSError.
cls_tree = [
    {"path": "/dev/sdu", "kname": "sdu", "type": "disk", "size": 64 * 1024**3, "tran": "sata", "ro": False, "rm": False, "mountpoints": [None]},
    {"path": "/dev/sdv", "kname": "sdv", "type": "disk", "size": 64 * 1024**3, "tran": "sata", "ro": False, "rm": False, "mountpoints": [None]},
    {"path": "/dev/sdw", "kname": "sdw", "type": "disk", "size": 64 * 1024**3, "tran": "sbp2", "ro": False, "rm": False, "mountpoints": [None]},
    {"path": "/dev/sdx", "kname": "sdx", "type": "disk", "size": 64 * 1024**3, "tran": "usb", "ro": False, "rm": False, "mountpoints": [None]},
    {"path": "/dev/mmcblk0", "kname": "mmcblk0", "type": "disk", "size": 64 * 1024**3, "tran": "mmc", "ro": False, "rm": False, "mountpoints": [None]},
    {"path": "/dev/mmcblk0boot0", "kname": "mmcblk0boot0", "type": "disk", "size": 4 * 1024**2, "tran": "mmc", "ro": True, "rm": False, "mountpoints": [None]},
    {"path": "/dev/mmcblk1", "kname": "mmcblk1", "type": "disk", "size": 64 * 1024**3, "tran": "mmc", "ro": False, "rm": False, "mountpoints": [None]},
    {"path": "/dev/sdd", "kname": "sdd", "type": "disk", "size": 64 * 1024**3, "tran": "sata", "ro": False, "rm": False, "mountpoints": [None],
     "children": [{"path": "/dev/sdd1", "kname": "sdd1", "type": "part", "size": 60 * 1024**3, "fstype": "crypto_LUKS",
                   "partuuid": "dddd-1111", "uuid": "dddd-2222", "mountpoints": [None],
                   "children": [{"path": "/dev/mapper/foreign", "name": "foreign", "type": "crypt", "mountpoints": [None]}]}]},
]
drives_disks_file = OUT / "drives-disks"
drives_disks_file.write_text(
    "sdu\tsystem\t30\n"
    "sdv\tesata\t40\n"
    "sdw\tfirewire\t50\n"
    "sdx\tusb\t10\n"
    "mmcblk0\tsystem\t60\n"
    "mmcblk0boot0\tsystem\t61\n"
    "mmcblk1\tsd\t70\n",
    encoding="utf-8",
)
fake_drives_bin = OUT / "fake-drives"
fake_drives_bin.write_text(
    "#!/bin/sh\n"
    "[ \"$1\" = --classify ] || exit 2\n"
    "shift\n"
    "for d in \"$@\"; do\n"
    "  case \"$d\" in\n"
    "    sdd) printf '%s\\tsystem\\t80\\n' \"$d\" ;;\n"
    "    *) printf '%s\\tusb\\t90\\n' \"$d\" ;;\n"
    "  esac\n"
    "done\n",
    encoding="utf-8",
)
fake_drives_bin.chmod(0o755)
os.environ["LOCACHY_DRIVES_DISKS"] = str(drives_disks_file)
os.environ["LOCACHY_DRIVES_BIN"] = str(fake_drives_bin)
try:
    cls_disks = {d["path"]: d for d in st.list_disks(root=OUT / "cls-root", blockdevices=cls_tree)}
    check("classifier: published drives-disks + --classify keeps internal SATA/eMMC/sdd and excludes eSATA/FireWire/USB/SD/boot0",
          set(cls_disks.keys()) == {"/dev/sdu", "/dev/mmcblk0", "/dev/sdd"},
          f"got={sorted(cls_disks.keys())}")
    sdd = cls_disks.get("/dev/sdd", {})
    sdd1 = (sdd.get("partitions") or [{}])[0]
    check("in use: foreign dm-crypt holder marks disk in_use/unformattable and partition unattachable",
          sdd and sdd["in_use"] and not sdd["available_for_format"]
          and "held by crypt" in sdd["in_use_reason"]
          and sdd1.get("attachable") is False,
          f"sdd={sdd}")
finally:
    os.environ.pop("LOCACHY_DRIVES_DISKS", None)
    os.environ.pop("LOCACHY_DRIVES_BIN", None)

rc_dir = OUT / "rc-is-a-dir"
rc_dir.mkdir(exist_ok=True)
os.environ["LOCACHY_STORAGE_RC"] = str(rc_dir)
try:
    expect_error("rc: read_rc_value surfaces OSError instead of returning empty string",
                 lambda: st.read_rc_value("compute_storage"), "cannot read")
finally:
    os.environ.pop("LOCACHY_STORAGE_RC", None)

sys.exit(0 if fails == 0 else 1)
PYEOF

unit_rc=0
python3 "$out/driver.py" "$out" "$src" >"$out/unit.log" 2>&1 || unit_rc=$?
grep -E '^(PASS|FAIL|SKIP): ' "$out/unit.log" || cat "$out/unit.log"
sub_fails=$(awk '/^FAIL: /{n++} END{print n+0}' "$out/unit.log")
sub_passes=$(awk '/^PASS: /{n++} END{print n+0}' "$out/unit.log")
fails=$((fails + sub_fails))
if [ "$unit_rc" -ne 0 ]; then
    note FAIL "unit driver exited $unit_rc (crash or failed check): $(tail -n 10 "$out/unit.log" | tr '\n' ' ')"
fi
if [ "$sub_passes" -eq 0 ]; then
    note FAIL "unit driver printed no PASS lines (exit $unit_rc)"
fi

# 6. Live ~/Drives bind projection toggle via set-role inside unprivileged user/mount namespace
if unshare --user --map-auto --map-root-user --mount --propagation private true >/dev/null 2>&1; then
    cat >"$out/ns_driver.py" <<'PYEOF'
import json
import os
from pathlib import Path
import subprocess
import sys
import time
from unittest.mock import patch

OUT = Path(sys.argv[1])
SRC = Path(sys.argv[2])
CLI = str(SRC / "link" / "locachy-storage")

sroot = OUT / "ns-srv"
home = OUT / "ns-home"
drives = home / "Drives"
vfile = OUT / "ns-volumes.json"
rcfile = OUT / "ns-rc.conf"
fixture = OUT / "lsblk.json"
sroot.mkdir(parents=True, exist_ok=True)
home.mkdir(parents=True, exist_ok=True)

mp = sroot / "scratch"
mp.mkdir(parents=True, exist_ok=True)
subprocess.run(["mount", "-t", "tmpfs", "tmpfs", str(mp)], check=True)
(mp / "hello.txt").write_text("projected-ok\n", encoding="utf-8")

vfile.write_text(json.dumps({
    "schema": 1,
    "volumes": [{
        "name": "scratch",
        "topology": "single",
        "fs": "ext4",
        "raid": "",
        "role": "compute",
        "encrypt": "none",
        "auto_mount": True,
        "fs_uuid": "44444444-1111-2222-3333-444444444444",
        "members": [{"part_uuid": "cccc1111-1111-2222-3333-444444444444", "luks_uuid": "", "mapper": "", "keyfile": ""}],
        "mount_options": "",
        "created_at": "2026-11-24T00:00:00Z",
    }],
}), encoding="utf-8")

env = dict(os.environ,
           LOCACHY_VOLUMES_FILE=str(vfile),
           LOCACHY_STORAGE_ROOT=str(sroot),
           LOCACHY_DRIVES_DIR=str(drives),
           LOCACHY_STORAGE_RC=str(rcfile),
           LOCACHY_COMPUTE_RUN=str(OUT / "ns-compute-run"),
           LOCACHY_COMPUTE_CGROUP=str(OUT / "ns-compute-cgroup"),
           LOCACHY_STORAGE_LSBLK_JSON=str(fixture))

fails = 0
def check(name, ok, detail=""):
    global fails
    print(("PASS" if ok else "FAIL") + ": " + name + ("" if ok or not detail else " -- " + detail), flush=True)
    if not ok:
        fails += 1

def run(*args):
    return subprocess.run(["python3", CLI, *args], env=env, capture_output=True, text=True, timeout=30)

# Set up the shared root before the competing volume arrives, like the drives daemon.
sys.path.insert(0, str(SRC / "link"))
from locachy_storage import ensure_drives_top
ensure_drives_top(top=drives)

# A foreign volume pre-empting the same leaf is not mounted over or unmounted.
leaf = drives / "scratch"
leaf.mkdir()
subprocess.run(["mount", "-t", "tmpfs", "foreign", str(leaf)], check=True)
(leaf / "foreign.txt").touch()
for argv in (("set-role", "scratch", "shared"), ("umount", "scratch")):
    conflict = run(*argv)
    check(f"projection: {argv[0]} reports foreign mount, leaves both volumes and role intact",
          conflict.returncode != 0 and "mount conflict" in conflict.stderr and (leaf / "foreign.txt").is_file()
          and (mp / "hello.txt").is_file() and json.loads(vfile.read_text())["volumes"][0]["role"] == "compute",
          conflict.stdout + conflict.stderr)
subprocess.run(["umount", str(leaf)], check=True)

# Toggle compute -> shared: projects into ~/Drives/scratch with nosuid,nodev
r1 = run("set-role", "scratch", "shared")
proj_file = leaf / "hello.txt"
mi_lines = Path("/proc/self/mountinfo").read_text(encoding="utf-8").splitlines()
proj_opts = ""
for ln in mi_lines:
    parts = ln.split()
    if len(parts) >= 6 and parts[4] == str(drives / "scratch"):
        proj_opts = parts[5]
check("projection: set-role compute->shared live-projects volume into ~/Drives/<name> with nosuid,nodev",
      r1.returncode == 0
      and proj_file.is_file()
      and proj_file.read_text(encoding="utf-8").strip() == "projected-ok"
      and "nosuid" in proj_opts.split(",")
      and "nodev" in proj_opts.split(","),
      f"rc={r1.returncode} opts={proj_opts!r} out={r1.stdout} err={r1.stderr}")

# Toggle shared -> data: remains projected into ~/Drives/scratch
r2 = run("set-role", "scratch", "data")
check("projection: set-role shared->data keeps ~/Drives/<name> projection",
      r2.returncode == 0 and proj_file.is_file(), r2.stdout + r2.stderr)

# Toggle data -> compute: removes ~/Drives/scratch bind projection cleanly
r3 = run("set-role", "scratch", "compute")
check("projection: set-role data->compute removes ~/Drives/<name> projection cleanly",
      r3.returncode == 0 and not (drives / "scratch").exists() and (mp / "hello.txt").is_file(),
      r3.stdout + r3.stderr)

# A volume with the Podman store in it, mounted before two services start: the unmount reaches the slave.
import locachy_storage as st
os.environ.update(env, LOCACHY_STORAGE_ROOT=str(OUT / "ns-shared"))
vol, device = OUT / "ns-shared/keep", "/dev/mapper/locachy-vol-ns-keep"
store = vol / "locachy-compute/podman"
vol.mkdir(parents=True)
ensure_drives_top(top=vol.parent)
subprocess.run(["mount", "-t", "tmpfs", "-o", "nosuid,nodev,mode=755", device, str(vol)], check=True)
st.prepare_podman_store(store.parent, (0, 0))
(store / "layer").touch()
shown = st.project_to_drives("keep", vol)
check("store: set-ID works in it alone, and ~/Drives shows neither it nor its mount",
      not st.path_has_nosuid(store) and st.path_has_nosuid(vol) and st.path_has_nosuid(shown)
      and (store / "layer").is_file() and not any((shown / "locachy-compute").iterdir()))
services = {}
for how in ("slave", "private"):
    services[how] = subprocess.Popen(["unshare", "--mount", "--propagation", how, "sleep", "60"])
    while Path(f"/proc/{services[how].pid}/comm").read_text() != "sleep\n":
        time.sleep(0.01)
both = st._mount_holders(device)
st._syscall_umount2(str(store))
st.unproject_from_drives("keep")
subprocess.run(["umount", str(vol)], check=True)
left = st._mount_holders(device)
check("unmount: a namespace that follows the host's lets go of the volume, its store and its projection",
      len(both) == 3 and not any(f"pid {services['slave'].pid}," in name for name in left), f"{both} {left}")
check("unmount: what still holds the volume is named", len(left) == 1
      and left[0].startswith(f"sleep (pid {services['private'].pid}, "), str(left))
with patch.object(st, "_find_dm_for_mapper", return_value=("dm-9", 253, 9)), \
     patch.object(st, "_run", side_effect=st.StorageError("Device or resource busy")):
    try:
        st._close_luks_member("locachy-vol-ns-keep")
        message = ""
    except st.StorageError as exc:
        message = str(exc)
check("unmount: a mapping that cannot be closed says who holds it", "still open" in message and left[0] in message, message)
for service in services.values():
    service.kill()
    service.wait()

sys.exit(0 if fails == 0 else 1)
PYEOF
    ns_rc=0
    unshare --user --map-auto --map-root-user --mount --propagation private \
        python3 "$out/ns_driver.py" "$out" "$src" >"$out/ns.log" 2>&1 || ns_rc=$?
    grep -E '^(PASS|FAIL|SKIP): ' "$out/ns.log" || cat "$out/ns.log"
    ns_fails=$(awk '/^FAIL: /{n++} END{print n+0}' "$out/ns.log")
    ns_passes=$(awk '/^PASS: /{n++} END{print n+0}' "$out/ns.log")
    fails=$((fails + ns_fails))
    if [ "$ns_rc" -ne 0 ]; then
        note FAIL "projection driver exited $ns_rc (crash or failed check): $(tail -n 10 "$out/ns.log" | tr '\n' ' ')"
    fi
    if [ "$ns_passes" -eq 0 ]; then
        note FAIL "projection driver printed no PASS lines (exit $ns_rc)"
    fi
else
    note SKIP "projection: unprivileged user/mount namespace unavailable"
fi

echo "storage tests: $fails failed"
[ "$fails" -eq 0 ]
