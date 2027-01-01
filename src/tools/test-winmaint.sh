#!/usr/bin/env bash
# Automated rootless test suite for Maintenance Windows tail partition subsystem.
# Covers:
#   1. Pure-Python GPT builder, CRC32, sfdisk -V, exact Disk/Partition GUID preservation
#      and complete isolation of LOCachy p1/p2/p3 in virtual dm-linear disk layout
#   2. Online create, format, sanitize-esp (Layer-1 BOOTX64.EFI stripping), and online reclaim
#   3. Shrink plan calculation + init.c shrink-plan parser & ESP disambiguation (musl-gcc & gcc)
#   4. autounattend.xml XML well-formedness & Windows hardening/Layer-4 seed image
#   5. locachy-efi --ensure-first, --bootnext-entry, and --remove-entry (mocked efibootmgr)
#   6. Exclusive lock refusal of boot-once while VM lock is held
#   7. locachy-boot lean vs shrink-armed initramfs packing
#   8. boot-default (Windows first until switched back): state, status, guard/heal/boot-once
#      respecting the mode; the Windows-side Return to LOCachy and guard scripts; driver-seed;
#      the locachy-winiso lookup of vm (mocked)
set -euo pipefail

SRC=$(cd "$(dirname "$0")/.." && pwd)
offered=$(python3 -IB "$SRC/link/locachy_sys.py" arch has_winmaint)
if [ "$offered" != 1 ]; then
    echo "SKIP: Maintenance Windows is for x86-64 machines only (link/locachy_sys.py, has_winmaint); this one is $(uname -m)"
    exit 77
fi
TMP=$(mktemp -d "${TMPDIR:-/tmp}/test-winmaint.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

echo "=== [1/7] Syntax checks ==="
sh -n "$SRC/link/locachy-boot"
python3 -B -c 'import ast, sys
for path in sys.argv[1:]:
    ast.parse(open(path, encoding="utf-8").read(), path)' \
    "$SRC/link/locachy-winmaint" "$SRC/link/locachy-winiso" "$SRC/link/locachy-efi"
echo "PASS syntax checks (locachy-boot, locachy-winmaint, locachy-winiso, locachy-efi)"

echo "=== [2/7] Python unit, GPT, dm-linear, seed, EFI & lock tests ==="
missing=()
for tool in mkfs.fat mcopy mdel mdir mmd mtype; do
    command -v "$tool" >/dev/null || missing+=("$tool")
done
if ((${#missing[@]})); then
    printf 'FAIL Winmaint FAT image prerequisites missing: %s. Install dosfstools and mtools, then rerun.\n' "${missing[*]}" >&2
    exit 1
fi
python3 -u -B - "$SRC" "$TMP" <<'PY'
import contextlib
import fcntl
import importlib.machinery
import importlib.util
import io
import json
import os
from pathlib import Path
import pwd
import stat
import subprocess
import sys
import types
import unittest
from unittest import mock
import xml.etree.ElementTree as ET

SRC = Path(sys.argv[1])
TMP = Path(sys.argv[2])

def load_script(name, path):
    loader = importlib.machinery.SourceFileLoader(name, str(path))
    spec = importlib.util.spec_from_loader(loader.name, loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod

wm = load_script("locachy_winmaint", SRC / "link/locachy-winmaint")
efi = load_script("locachy_efi", SRC / "link/locachy-efi")


class WinmaintTests(unittest.TestCase):
    # Fixture values are independent of the production descriptor so a change to
    # a published partition name or GPT type cannot silently update expectations.
    LABEL_ESP, LABEL_MSR, LABEL_C = "LOCACHY_WIN_ESP", "LOCACHY_WIN_MSR", "LOCACHY_WIN_C"
    GPT_TYPE_ESP = "c12a7328-f81f-11d2-ba4b-00a0c93ec93b"
    GPT_TYPE_MSR = "e3c9e316-0b5c-4db8-817d-f92df00215ae"
    GPT_TYPE_BASIC = "ebd0a0a2-b9e5-4433-87c0-68b6b72699c7"

    def make_phys_disk(self, name, size_gib=64, root_gib=8):
        img = TMP / name
        with open(img, "wb") as f:
            f.truncate(size_gib * 1024 * 1024 * 1024)
        script = (
            "label: gpt\n"
            ",512M,U\n"
            ",4G,S\n"
            f",{root_gib}G,L\n"
        )
        subprocess.run(["sfdisk", "-q", str(img)], input=script, text=True, check=True)
        return img

    def test_01_create_virtual_gpt_guid_preservation_and_isolation(self):
        phys = self.make_phys_disk("phys-create.img", size_gib=64, root_gib=8)
        gpt_before = wm.parse_gpt_disk(phys)
        self.assertEqual(len(gpt_before["partitions"]), 3)
        self.assertEqual(gpt_before["source"], "raw_gpt")

        # Write unmistakable sentinels in LOCachy p1/p2/p3.
        with open(phys, "r+b") as f:
            for idx, tag in enumerate((b"LOCACHY_P1_ESP_SECRET", b"LOCACHY_P2_SWAP_SECRET", b"LOCACHY_P3_LUKS_SECRET")):
                f.seek(gpt_before["partitions"][idx]["start_lba"] * 512)
                f.write(tag)

        # Online create tail triplet via CLI --image mode.
        state_file = TMP / "state-create.json"
        rc = wm.main(["create", "--size-gib", "48", "--image", str(phys), "--state-file", str(state_file)])
        self.assertEqual(rc, 0)
        v = subprocess.run(["sfdisk", "-V", str(phys)], capture_output=True, text=True)
        self.assertEqual(v.returncode, 0, v.stdout + v.stderr)

        gpt_after = wm.parse_gpt_disk(phys)
        self.assertEqual(gpt_after["disk_guid"], gpt_before["disk_guid"])
        triplet = wm.find_winmaint_triplet(gpt_after)
        self.assertIsNotNone(triplet)
        self.assertEqual(triplet["esp"]["partn"], 4)
        self.assertEqual(triplet["msr"]["partn"], 5)
        self.assertEqual(triplet["c"]["partn"], 6)
        self.assertEqual(triplet["esp"]["sectors"], 128 * 2048)
        self.assertEqual(triplet["msr"]["sectors"], 16 * 2048)
        self.assertEqual(triplet["c"]["sectors"], 48 * 1024 * 2048)

        # Verify state.json matches physical GPT.
        state = wm.load_state(state_file)
        wm.verify_state_against_gpt(state, gpt_after)

        # Put sentinel markers in p4, p5, p6.
        with open(phys, "r+b") as f:
            f.seek((triplet["msr"]["start_lba"] + 1) * 512)
            f.write(b"WIN_MSR_SENTINEL")
            f.seek((triplet["c"]["start_lba"] + 1) * 512)
            f.write(b"WIN_C_SENTINEL")

        # Build virtual GPT head/tail blobs and assemble a sparse dm-linear equivalent image.
        head_out = TMP / "gpt-head.img"
        tail_out = TMP / "gpt-tail.img"
        triplet["esp"]["attributes"] = 1  # Preserve a nonzero physical GPT attribute in the VM.
        head_bytes, tail_bytes, layout = wm.build_virtual_gpt_blobs(gpt_after["disk_guid"], triplet)
        head_out.write_bytes(head_bytes)
        tail_out.write_bytes(tail_bytes)

        # Verify dm-linear table mentions ONLY loop head, p4, p5, p6, loop tail (never p1/p2/p3).
        table = wm.dm_linear_table("/dev/loop0", "/dev/nvme0n1p4", "/dev/nvme0n1p5", "/dev/nvme0n1p6", "/dev/loop1", layout)
        self.assertEqual(table, "0 2048 linear /dev/loop0 0\n"
                               "2048 262144 linear /dev/nvme0n1p4 0\n"
                               "264192 32768 linear /dev/nvme0n1p5 0\n"
                               "296960 100663296 linear /dev/nvme0n1p6 0\n"
                               "100960256 2048 linear /dev/loop1 0\n")
        for forbidden in ("nvme0n1p1", "nvme0n1p2", "nvme0n1p3"):
            self.assertNotIn(forbidden, table)

        # Assemble sparse virtual disk image with exact dm-linear offsets (only copying non-zero sectors).
        virt = TMP / "virt-dm.img"
        with open(virt, "wb") as vf, open(phys, "rb") as pf:
            vf.truncate(layout["total_sectors"] * 512)
            vf.seek(0)
            vf.write(head_bytes)
            # Copy first 4 MiB of p4 (FAT metadata) and sentinel sectors of p5/p6.
            pf.seek(triplet["esp"]["start_lba"] * 512)
            vf.seek(layout["esp"]["start_lba"] * 512)
            vf.write(pf.read(4 * 1024 * 1024))
            pf.seek((triplet["msr"]["start_lba"] + 1) * 512)
            vf.seek((layout["msr"]["start_lba"] + 1) * 512)
            vf.write(pf.read(512))
            pf.seek((triplet["c"]["start_lba"] + 1) * 512)
            vf.seek((layout["c"]["start_lba"] + 1) * 512)
            vf.write(pf.read(512))
            vf.seek(layout["tail_start"] * 512)
            vf.write(tail_bytes)

        v2 = subprocess.run(["sfdisk", "-V", str(virt)], capture_output=True, text=True)
        self.assertEqual(v2.returncode, 0, v2.stdout + v2.stderr)

        vg = wm.parse_gpt_disk(virt)
        self.assertEqual(vg["disk_guid"], gpt_after["disk_guid"])
        vt = wm.find_winmaint_triplet(vg)
        self.assertIsNotNone(vt)
        for partn, key in enumerate(("esp", "msr", "c"), 1):
            self.assertEqual(vt[key]["partn"], partn)
            self.assertEqual(vt[key]["attributes"], triplet[key]["attributes"])
            self.assertEqual(vt[key]["part_guid"], triplet[key]["part_guid"])
            self.assertEqual(vt[key]["type_guid"], triplet[key]["type_guid"])
            self.assertEqual(vt[key]["sectors"], triplet[key]["sectors"])
            self.assertEqual(vt[key]["name"], triplet[key]["name"])

        # Confirm virtual disk contains p5/p6 sentinels and NONE of p1/p2/p3 secrets.
        with open(virt, "rb") as vf:
            vf.seek((layout["msr"]["start_lba"] + 1) * 512)
            self.assertTrue(vf.read(16) == b"WIN_MSR_SENTINEL")
            vf.seek((layout["c"]["start_lba"] + 1) * 512)
            self.assertTrue(vf.read(14) == b"WIN_C_SENTINEL")
            vf.seek(0)
            head_chunk = vf.read(4 * 1024 * 1024)
            for secret in (b"LOCACHY_P1_ESP_SECRET", b"LOCACHY_P2_SWAP_SECRET", b"LOCACHY_P3_LUKS_SECRET"):
                self.assertNotIn(secret, head_chunk)
        print("PASS pure-Python GPT builder + sfdisk -V + exact Disk/Part GUID preservation + p1/p2/p3 isolation")

    def test_02_sanitize_esp_strips_bootx64_and_keeps_bootmgfw(self):
        phys = self.make_phys_disk("phys-esp.img", size_gib=64, root_gib=8)
        gpt, triplet = wm.append_tail_triplet_sfdisk(phys, 48, is_image=True)
        wm.format_winmaint_esp_and_msr(phys, triplet)
        offset = triplet["esp"]["start_lba"]
        spec = f"{phys}@@{offset * 512}"
        self.assertIs(wm.esp_boot_files(phys, offset_bytes=offset * 512)["bootmgfw_present"], False)
        self.assertIsNone(wm.esp_boot_files(phys)["bootmgfw_present"])
        subprocess.run(["mmd", "-i", spec, "::/EFI", "::/EFI/BOOT", "::/EFI/Microsoft", "::/EFI/Microsoft/Boot"], check=True)
        stub = TMP / "stub.efi"
        stub.write_bytes(b"MZ-stub")
        subprocess.run(["mcopy", "-i", spec, str(stub), "::/EFI/BOOT/BOOTX64.EFI"], check=True)
        subprocess.run(["mcopy", "-i", spec, str(stub), "::/EFI/Microsoft/Boot/bootmgfw.efi"], check=True)

        argv = ["sanitize-esp", "--image", str(phys)]
        with wm.winmaint_lock(phys.with_name(phys.name + ".winmaint.lock")), contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(wm.main(argv), 1)
        # QEMU also holds an fcntl byte-range lock on its raw backing file.
        with subprocess.Popen([sys.executable, "-c", "import fcntl,sys; f=open(sys.argv[1],'rb'); "
                               "fcntl.lockf(f,fcntl.LOCK_SH); print('held',flush=True); sys.stdin.read()", str(phys)],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as holder:
            try:
                self.assertEqual(holder.stdout.readline().strip(), "held")
                with contextlib.redirect_stderr(io.StringIO()) as errors:
                    self.assertEqual(wm.main(argv), 1)
                self.assertIn("is in use", errors.getvalue())
            finally:
                holder.stdin.close()
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(wm.main(argv), 0)
        info = json.loads(out.getvalue())
        self.assertTrue(any(p.lower().endswith("/bootx64.efi") for p in info["removed"]), info)
        self.assertTrue(info["bootmgfw_present"])

        # Second call is idempotent: nothing left to remove, bootmgfw still present.
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            self.assertEqual(wm.main(argv), 0)
        info2 = json.loads(out.getvalue())
        self.assertEqual(info2["removed"], [])
        self.assertTrue(info2["bootmgfw_present"])
        print("PASS Layer-1 sanitize-esp strips p4 \\EFI\\BOOT\\BOOTX64.EFI while keeping bootmgfw.efi")

    def test_03_online_reclaim_deletes_triplet_and_grows_root(self):
        phys = self.make_phys_disk("phys-reclaim.img", size_gib=64, root_gib=8)
        gpt0 = wm.parse_gpt_disk(phys)
        p3_before = gpt0["partitions"][2]
        gpt1, triplet = wm.append_tail_triplet_sfdisk(phys, 48, is_image=True)
        state = wm.state_from_gpt(gpt1, phys, on_root_disk=True, root_part_uuid=p3_before["part_guid"])

        # Tampered GUID in state must refuse without deleting anything.
        bad_state = json.loads(json.dumps(state))
        bad_state["partitions"]["c"]["part_guid"] = "00000000-0000-0000-0000-000000000001"
        with self.assertRaisesRegex(RuntimeError, "GUID mismatch"):
            wm.reclaim_tail_triplet(phys, bad_state, is_image=True, grow_root=True)

        command = wm.run_cmd

        def interrupted(cmd, **kwargs):
            if "-N" in cmd:
                raise wm.WinMaintError("interrupted before root GPT grow")
            return command(cmd, **kwargs)

        with mock.patch.object(wm, "run_cmd", side_effect=interrupted), self.assertRaisesRegex(wm.WinMaintError, "interrupted"):
            wm.reclaim_tail_triplet(phys, state, is_image=True, grow_root=True)
        self.assertIsNone(wm.find_winmaint_triplet(wm.parse_gpt_disk(phys)))
        res = wm.reclaim_tail_triplet(phys, state, is_image=True, grow_root=True)
        self.assertEqual(res["deleted"], [4, 5, 6])
        self.assertTrue(res["grew_root"])
        with mock.patch.object(wm, "run_cmd") as no_write:
            self.assertEqual(wm.reclaim_tail_triplet(phys, state, is_image=True, grow_root=True), res)
            no_write.assert_not_called()

        v = subprocess.run(["sfdisk", "-V", str(phys)], capture_output=True, text=True)
        self.assertEqual(v.returncode, 0, v.stdout + v.stderr)
        gpt2 = wm.parse_gpt_disk(phys)
        self.assertEqual(len(gpt2["partitions"]), 3)
        self.assertEqual(gpt2["disk_guid"], gpt0["disk_guid"])
        self.assertEqual(gpt2["partitions"][0]["part_guid"], gpt0["partitions"][0]["part_guid"])
        self.assertEqual(gpt2["partitions"][1]["part_guid"], gpt0["partitions"][1]["part_guid"])
        self.assertEqual(gpt2["partitions"][2]["part_guid"], p3_before["part_guid"])
        self.assertGreater(gpt2["partitions"][2]["sectors"], p3_before["sectors"] + 48 * 1024 * 2048)
        print("PASS online reclaim deletes verified tail triplet and grows root partition with intact GUIDs")

    def test_04_shrink_plan_validation_and_free_space_guard(self):
        # 200 GiB root partition, 40 GiB used, request 48 GiB Windows C: -> succeeds (LUKS & plain).
        root_uuid = "11223344-5566-7788-99aa-bbccddeeff00"
        gib = 1024 ** 3
        p_luks = wm.compute_shrink_plan(
            root_part_uuid=root_uuid, root_luks=True,
            cur_part_sectors=200 * 1024 * 2048,
            fs_total_bytes=199 * gib, fs_used_bytes=40 * gib, fs_min_bytes=42 * gib,
            win_c_gib=48,
        )
        self.assertEqual(p_luks["root_luks"], 1)
        self.assertGreater(p_luks["part_target_sectors"], p_luks["luks_target_sectors"])
        self.assertGreaterEqual(p_luks["luks_target_sectors"], p_luks["fs_target_kib"] * 2)

        # Already-shrunk ext4 (e.g. interrupted offline shrink or manual resize2fs) still succeeds.
        p_eq = wm.compute_shrink_plan(
            root_part_uuid=root_uuid, root_luks=True,
            cur_part_sectors=200 * 1024 * 2048,
            fs_total_bytes=p_luks["fs_target_kib"] * 1024, fs_used_bytes=40 * gib, fs_min_bytes=42 * gib,
            win_c_gib=48,
        )
        self.assertEqual(p_eq, p_luks)
        p_smaller = wm.compute_shrink_plan(
            root_part_uuid=root_uuid, root_luks=True,
            cur_part_sectors=200 * 1024 * 2048,
            fs_total_bytes=120 * gib, fs_used_bytes=40 * gib, fs_min_bytes=42 * gib,
            win_c_gib=48,
        )
        self.assertEqual(p_smaller, p_luks)

        # Refuse if < 8 GiB free would remain on LOCachy root.
        with self.assertRaisesRegex(RuntimeError, "Not enough free space"):
            wm.compute_shrink_plan(
                root_part_uuid=root_uuid, root_luks=True,
                cur_part_sectors=60 * 1024 * 2048,
                fs_total_bytes=59 * gib, fs_used_bytes=8 * gib, fs_min_bytes=8 * gib,
                win_c_gib=48,
            )

        # Refuse size below minimum 40 GiB.
        with self.assertRaises(ValueError):
            wm.compute_shrink_plan(
                root_part_uuid=root_uuid, root_luks=False,
                cur_part_sectors=200 * 1024 * 2048,
                fs_total_bytes=199 * gib, fs_used_bytes=10 * gib, fs_min_bytes=10 * gib,
                win_c_gib=32,
            )
        print("PASS shrink-plan math (incl. already-shrunk ext4) and 8 GiB free-space / 40 GiB minimum guards")

    def test_05_seed_image_autounattend_xml_and_hardening(self):
        seed = TMP / "seed.img"
        rc = wm.main(["build-seed", "--output", str(seed)])
        self.assertEqual(rc, 0)
        self.assertEqual(seed.stat().st_size, 16 * 1024 * 1024)

        part = f"{seed}@@{wm.SEED_PART_OFFSET_BYTES}"
        xml_text = subprocess.run(["mtype", "-i", part, "::/autounattend.xml"],
                                  capture_output=True, text=True, check=True).stdout
        root = ET.fromstring(xml_text)
        self.assertTrue(root.tag.endswith("unattend"))
        for needle in ("PreventDeviceEncryption", "HiberbootEnabled", "RealTimeIsUniversal",
                       "BypassNRO", "locachy-postinstall.cmd"):
            self.assertIn(needle, xml_text)

        cmd_text = subprocess.run(["mtype", "-i", part, "::/locachy-postinstall.cmd"],
                                  capture_output=True, text=True, check=True).stdout
        for needle in ("powercfg /h off", "HiberbootEnabled", "RealTimeIsUniversal",
                       "PreventDeviceEncryption", "standby-timeout-ac 0", "locachy-win-shutdown",
                       "locachy-register"):
            self.assertIn(needle, cmd_text)
        registration = subprocess.run(["mtype", "-i", part, "::/locachy-register.ps1"],
                                      capture_output=True, text=True, check=True).stdout
        self.assertEqual(registration, wm.REGISTER_PS1)

        ps_text = subprocess.run(["mtype", "-i", part, "::/locachy-win-shutdown.ps1"],
                                 capture_output=True, text=True, check=True).stdout
        self.assertIn("bcdedit /enum firmware", ps_text)
        self.assertIn("LOCachy Maintenance Windows", ps_text)
        self.assertIn("/addfirst", ps_text)
        print("PASS seed image autounattend.xml XML well-formedness and Windows hardening/Layer-4 scripts")

    def test_06_efi_ensure_first_bootnext_only_and_remove(self):
        esp = TMP / "efi-esp"
        (esp / "EFI/locachy").mkdir(parents=True)
        (esp / "EFI/locachy/locachy.efi").write_bytes(b"MZ-locachy")
        (esp / "EFI/locachy/locachy-prev.efi").write_bytes(b"MZ-prev")
        fw = TMP / "efi-fw"
        ev = fw / "efivars"
        ev.mkdir(parents=True)

        p1_guid = "8129ca5c-784a-47e7-921a-d7a952726599"
        p4_guid = "a1b2c3d4-e5f6-4708-9a0b-c1d2e3f45678"
        order = ["0005", "0001", "0002", "0004"]
        bootnext = None
        records = [
            f"Boot0001* LOCachy\tHD(1,GPT,{p1_guid},0x800,0x100000)/File(\\EFI\\locachy\\locachy.efi)\n",
            f"Boot0002* LOCachy (Previous)\tHD(1,GPT,{p1_guid},0x800,0x100000)/File(\\EFI\\locachy\\locachy-prev.efi)\n",
            f"Boot0004* Other OS\tHD(2,GPT,11111111-2222-3333-4444-555555555555,0x800,0x100000)/File(\\EFI\\other\\grub.efi)\n",
            f"Boot0005* Windows Boot Manager\tHD(4,GPT,{p4_guid},0x800,0x40000)/File(\\EFI\\Microsoft\\Boot\\bootmgfw.efi)\n",
        ]
        next_num = 6
        real_stat = os.stat

        def fake_stat(path, *a, **kw):
            if str(path) == "/dev/nvme0n1p1":
                return types.SimpleNamespace(st_mode=stat.S_IFBLK | 0o600, st_rdev=os.makedev(259, 1))
            return real_stat(path, *a, **kw)

        def fake_cmd(args):
            nonlocal order, bootnext, records, next_num
            if args[0] == "findmnt":
                target = args[args.index("--mountpoint") + 1]
                if target == str(esp):
                    return json.dumps({"filesystems": [{"target": str(esp), "source": "/dev/nvme0n1p1",
                                                        "fstype": "vfat", "options": "rw", "maj:min": "259:1"}]})
                return json.dumps({"filesystems": [{"target": str(ev), "fstype": "efivarfs", "options": "rw"}]})
            if args[0] == "lsblk":
                if args[-1] == "/dev/nvme0n1p1":
                    return json.dumps({"blockdevices": [{"path": "/dev/nvme0n1p1", "type": "part",
                                                         "pkname": "/dev/nvme0n1", "partn": 1,
                                                         "partuuid": p1_guid, "parttype": efi.ESP_TYPE,
                                                         "pttype": "gpt", "maj:min": "259:1"}]})
                return json.dumps({"blockdevices": [{"type": "disk"}]})
            self.assertEqual(args[0], "efibootmgr")
            if args[1:] == ["--verbose"]:
                bn = f"BootNext: {bootnext}\n" if bootnext else ""
                return f"BootCurrent: 0001\n{bn}BootOrder: {','.join(order)}\n" + "".join(records)
            if "--create-only" in args:
                num = f"{next_num:04X}"
                next_num += 1
                lbl = args[args.index("--label") + 1]
                ldr = args[args.index("--loader") + 1]
                part = args[args.index("--part") + 1]
                g = p4_guid if int(part) == 4 else p1_guid
                records.append(f"Boot{num}* {lbl}\tHD({part},GPT,{g},0x800,0x40000)/File({ldr})\n")
            elif "--bootorder" in args:
                order = [x for x in args[-1].split(",") if x]
            elif "--bootnext" in args:
                bootnext = args[-1].upper()
            elif "--delete-bootnext" in args:
                bootnext = None
            elif "--delete-bootnum" in args:
                num = args[args.index("--bootnum") + 1].upper()
                records = [r for r in records if not r.startswith(f"Boot{num}")]
            elif "--active" in args:
                num = args[args.index("--bootnum") + 1].upper()
                records = [r.replace(f"Boot{num} ", f"Boot{num}*") for r in records]
            else:
                self.fail(f"Unexpected efibootmgr args: {args}")
            return ""

        with mock.patch.object(efi, "EFI", fw), \
             mock.patch.object(efi, "EFIVARS", ev), \
             mock.patch.object(efi, "EFI_LOCK_PATH", str(TMP / "efi.lock")), \
             mock.patch.object(efi, "command", fake_cmd), \
             mock.patch.object(efi.os, "stat", fake_stat), \
             contextlib.redirect_stdout(io.StringIO()):
            # 1) Layer-4 heal strips Windows entry on p4_guid from BootOrder and puts LOCachy first.
            efi.ensure_first(esp, winmaint_guid=p4_guid)
            self.assertEqual(order, ["0001", "0002", "0004"])
            self.assertNotIn("0005", order)

            # 2) Layer-3 BootNext-only creates entry without touching BootOrder and sets BootNext.
            num = efi.set_windows_first("/dev/nvme0n1", 4, p4_guid, esp=esp, bootnext=True, label=efi.WINMAINT_LABEL)
            self.assertEqual(bootnext, num)
            self.assertEqual(order, ["0001", "0002", "0004"])
            self.assertNotIn(num, order)

            # 3) Reclaim remove_entry clears BootNext and deletes p4 entries while keeping LOCachy intact.
            efi.remove_entry(partuuid=p4_guid)
            self.assertIsNone(bootnext)
            self.assertEqual(order, ["0001", "0002", "0004"])
            _, _, remaining = efi.parse_entries(fake_cmd(["efibootmgr", "--verbose"]))
            self.assertEqual({r["label"] for r in remaining}, {"LOCachy", "LOCachy (Previous)", "Other OS"})
        print("PASS locachy-efi --ensure-first, --bootnext-entry, and --remove-entry")

    def test_07_exclusive_lock_blocks_boot_once(self):
        lock_file = TMP / "vm.lock"
        # Hold the exclusive flock in a separate child process to simulate a live VM.
        holder = subprocess.Popen(
            [sys.executable, "-c",
             "import fcntl, os, sys, time; "
             "fd = os.open(sys.argv[1], os.O_RDWR | os.O_CREAT, 0o600); "
             "fcntl.flock(fd, fcntl.LOCK_EX); "
             "print('LOCKED', flush=True); "
             "sys.stdin.read()",
             str(lock_file)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
        )
        try:
            self.assertEqual(holder.stdout.readline().strip(), "LOCKED")
            with mock.patch.object(wm, "LOCK_PATH", lock_file):
                self.assertTrue(wm.is_lock_held())
                buf = io.StringIO()
                with contextlib.redirect_stderr(buf):
                    rc = wm.main(["boot-once", "--allow-unprivileged-test", "--skip-esp-check"])
                self.assertNotEqual(rc, 0)
                self.assertIn("lock is busy", buf.getvalue())
        finally:
            holder.stdin.close()
            holder.wait(timeout=5)
        with mock.patch.object(wm, "LOCK_PATH", lock_file):
            self.assertFalse(wm.is_lock_held())
        print("PASS exclusive VM lock blocks boot-once while held and releases cleanly on exit")

    def test_08_resolve_state_disk_swapped_nvme_and_commands(self):
        disk_a = self.make_phys_disk("swap-disk-a.img", size_gib=64, root_gib=8)
        disk_b = self.make_phys_disk("swap-disk-b.img", size_gib=64, root_gib=8)
        gpt_b, _triplet = wm.append_tail_triplet_sfdisk(disk_b, 48, is_image=True)
        state = wm.state_from_gpt(gpt_b, disk_a, on_root_disk=False)
        state_file = TMP / "state-swap.json"
        wm.save_state(state, state_file)
        with open(disk_a, "rb") as f:
            disk_a_head_before = f.read(4096)

        # Direct helper resolves swapped disk to disk_b by Disk GUID.
        resolved, resolved_gpt, triplet = wm.resolve_state_disk(state, disk_candidates=[disk_a, disk_b])
        self.assertEqual(resolved, str(disk_b))
        self.assertEqual(resolved_gpt["disk_guid"], state["disk_guid"])
        self.assertEqual(triplet["esp"]["part_guid"], state["partitions"]["esp"]["part_guid"])
        wrong = dict(state, partitions=dict(state["partitions"], esp=dict(
            state["partitions"]["esp"], part_guid=state["partitions"]["msr"]["part_guid"])))
        with self.assertRaisesRegex(RuntimeError, "Partition esp GUID mismatch"):
            wm.resolve_state_disk(wrong, disk_candidates=[disk_a, disk_b])

        # Read-only status reports resolved_disk without mutating state.json.
        with mock.patch.object(wm, "STATE_FILE", state_file), \
             mock.patch.object(wm, "SHRINK_PLAN_FILE", TMP / "no-shrink-plan"), \
             mock.patch.object(wm, "SHRINK_STATUS_VAR", TMP / "no-shrink-status"), \
             mock.patch.object(wm, "LOCK_PATH", TMP / "swap-status.lock"), \
             mock.patch.object(wm, "detect_root_layout", side_effect=RuntimeError("no root")), \
             mock.patch.object(wm, "candidate_disks", return_value=[]), \
             mock.patch.object(wm, "_is_block_device_path", return_value=True), \
             mock.patch.object(wm, "_whole_disks", return_value=[{"path": str(disk_a)}, {"path": str(disk_b)}]):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = wm.main(["status", "--json"])
            self.assertEqual(rc, 0)
            info = json.loads(out.getvalue())
            self.assertTrue(info["gpt_verified"], info)
            self.assertEqual(info["resolved_disk"], str(disk_b))
            self.assertEqual(info["esp_dev"], wm.partition_child(str(disk_b), 4))
            # state.json keeps the recorded path unchanged during read-only status.
            self.assertEqual(wm.load_state(state_file)["disk"], str(disk_a))

        # boot-once resolves disk_b and passes disk_b (never disk_a) to locachy-efi.
        seen_cmds = []

        def fake_run_cmd(args, **_kw):
            seen_cmds.append(list(args))
            return types.SimpleNamespace(returncode=0, stdout="", stderr="")

        with mock.patch.object(wm, "LOCK_PATH", TMP / "swap-boot.lock"), \
             mock.patch.object(wm, "_is_block_device_path", return_value=True), \
             mock.patch.object(wm, "_whole_disks", return_value=[{"path": str(disk_a)}, {"path": str(disk_b)}]), \
             mock.patch.object(wm, "run_cmd", side_effect=fake_run_cmd):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = wm.main([
                    "boot-once", "--allow-unprivileged-test", "--skip-esp-check",
                    "--state-file", str(state_file),
                ])
            self.assertEqual(rc, 0)
        self.assertEqual(len(seen_cmds), 1)
        efi_call = seen_cmds[0]
        self.assertIn("--bootnext-entry", efi_call)
        self.assertEqual(efi_call[efi_call.index("--disk") + 1], str(disk_b))
        self.assertEqual(efi_call[efi_call.index("--part") + 1], "4")
        with open(disk_a, "rb") as f:
            self.assertEqual(f.read(4096), disk_a_head_before)
        print("PASS swapped-disk resolution finds unique matching disk_guid for status and boot-once")

    def test_09_resolve_state_disk_duplicate_guid_fails_closed(self):
        disk_a = self.make_phys_disk("dup-disk-a.img", size_gib=6, root_gib=1)
        disk_b = self.make_phys_disk("dup-disk-b.img", size_gib=64, root_gib=8)
        gpt_b, _triplet = wm.append_tail_triplet_sfdisk(disk_b, 48, is_image=True)
        # Clone GPT head and tail into a sparse image to simulate a raw dd clone attached simultaneously.
        disk_clone = TMP / "dup-disk-b-clone.img"
        size_b = disk_b.stat().st_size
        with open(disk_b, "rb") as src, open(disk_clone, "wb") as dst:
            dst.truncate(size_b)
            dst.write(src.read(1024 * 1024))
            src.seek(size_b - 1024 * 1024)
            dst.seek(size_b - 1024 * 1024)
            dst.write(src.read(1024 * 1024))

        state_swapped = wm.state_from_gpt(gpt_b, disk_a, on_root_disk=False)
        with self.assertRaisesRegex(RuntimeError, "Ambiguous disk GUID"):
            wm.resolve_state_disk(state_swapped, disk_candidates=[disk_a, disk_b, disk_clone])

        state_direct = wm.state_from_gpt(gpt_b, disk_b, on_root_disk=False)
        with self.assertRaisesRegex(RuntimeError, "Ambiguous disk GUID"):
            wm.resolve_state_disk(state_direct, disk_candidates=[disk_b, disk_clone])
        print("PASS duplicate Disk GUID across two disks fails closed with Ambiguous disk GUID")

    def test_10_resolve_state_disk_missing_guid_fails_closed(self):
        disk_a = self.make_phys_disk("miss-disk-a.img", size_gib=6, root_gib=1)
        disk_c = self.make_phys_disk("miss-disk-c.img", size_gib=6, root_gib=1)
        fake_state = {
            "disk": str(disk_a),
            "disk_guid": "00000000-0000-4000-8000-000000000099",
        }
        with self.assertRaisesRegex(RuntimeError, "Disk GUID"):
            wm.resolve_state_disk(fake_state, disk_candidates=[disk_a, disk_c])
        # Regular-file image path without disk_candidates fails closed without scanning host /dev.
        with self.assertRaisesRegex(RuntimeError, "Disk GUID mismatch"):
            wm.resolve_state_disk(fake_state)
        print("PASS missing Disk GUID fails closed on candidate scan and image mismatch")

    def test_11_secondary_disk_create_reclaim_and_candidate_listing(self):
        # Secondary GPT disk with an existing data partition: create appends the triplet,
        # reclaim removes only the triplet and leaves the data partition untouched.
        sec = TMP / "sec-disk.img"
        with open(sec, "wb") as f:
            f.truncate(64 * 1024 * 1024 * 1024)
        subprocess.run(["sfdisk", "-q", str(sec)], input="label: gpt\n,8G,L\n", text=True, check=True)
        gpt0 = wm.parse_gpt_disk(sec)
        data_part = gpt0["partitions"][0]
        state_file = TMP / "sec-state.json"

        rc = wm.main(["create", "--size-gib", "48", "--image", str(sec), "--state-file", str(state_file)])
        self.assertEqual(rc, 0)
        state = wm.load_state(state_file)
        self.assertFalse(state["on_root_disk"])
        self.assertEqual(state["root_part_uuid"], "")

        # Candidate listing marks root vs secondary, filters live medium, skips unreadable disks.
        small = TMP / "small-disk.img"
        with open(small, "wb") as f:
            f.truncate(8 * 1024 * 1024 * 1024)
        subprocess.run(["sfdisk", "-q", str(small)], input="label: gpt\n,7G,L\n", text=True, check=True)
        live_iso = TMP / "live-medium.img"
        with open(live_iso, "wb") as f:
            f.truncate(2 * 1024 * 1024 * 1024)
        subprocess.run(["sfdisk", "-q", str(live_iso)], input="label: gpt\n,1G,L\n", text=True, check=True)

        fake_disks = [
            {"path": str(small), "model": "Small", "size_bytes": 8 * 1024 ** 3},
            {"path": str(sec), "model": "Second", "size_bytes": 64 * 1024 ** 3},
            {"path": str(live_iso), "model": "LiveUSB", "size_bytes": 2 * 1024 ** 3},
        ]
        with mock.patch.object(wm, "_whole_disks", return_value=fake_disks), \
             mock.patch.object(wm, "live_medium_disks", return_value={str(live_iso)}):
            cands = wm.candidate_disks(root_disk=str(small))
        self.assertEqual([c["path"] for c in cands], [str(small), str(sec)])
        self.assertTrue(cands[0]["is_root"])
        self.assertFalse(cands[1]["is_root"])
        self.assertTrue(cands[1]["has_maintenance_windows"])

        # Reclaiming a secondary disk deletes the triplet and does not grow the data partition.
        res = wm.reclaim_tail_triplet(sec, state, is_image=True, grow_root=True)
        self.assertEqual(res["deleted"], [2, 3, 4])
        self.assertFalse(res["grew_root"])
        gpt_after = wm.parse_gpt_disk(sec)
        self.assertEqual(len(gpt_after["partitions"]), 1)
        self.assertEqual(gpt_after["partitions"][0]["part_guid"], data_part["part_guid"])
        self.assertEqual(gpt_after["partitions"][0]["sectors"], data_part["sectors"])

        # A secondary disk without enough tail space refuses without touching partitions.
        with self.assertRaisesRegex(RuntimeError, "free tail space"):
            wm.append_tail_triplet_sfdisk(small, 40, is_image=True)
        print("PASS secondary-disk create/reclaim leaves existing partitions intact and candidate_disks filters live medium")

    def test_12_create_with_root_targets_chosen_disk_and_refuses_small_disk(self):
        root_disk = self.make_phys_disk("r12-root.img", size_gib=64, root_gib=8)
        sec = self.make_phys_disk("r12-sec.img", size_gib=64, root_gib=8)
        small = self.make_phys_disk("r12-small.img", size_gib=20, root_gib=8)
        root_before = wm.parse_gpt_disk(root_disk)["partitions"]
        small_before = wm.parse_gpt_disk(small)["partitions"]
        target = TMP / "r12-installed"
        shrink_plan = TMP / "r12-no-plan"
        quiet = io.StringIO()
        with mock.patch.object(wm, "is_root", return_value=True), \
             mock.patch.object(wm, "LOCK_PATH", TMP / "r12.lock"), \
             mock.patch.object(wm, "SHRINK_PLAN_FILE", shrink_plan), \
             mock.patch.object(wm, "live_medium_disks", return_value=set()), \
             contextlib.redirect_stdout(quiet), contextlib.redirect_stderr(quiet):
            self.assertEqual(wm.main(["create", "--root", str(target), "--size-gib", "48"]), 1)
            self.assertEqual(wm.main(["create", "--root", str(target), "--disk", str(small), "--size-gib", "48"]), 1)
            self.assertEqual(wm.main(["create", "--root", str(target), "--disk", str(sec), "--size-gib", "48"]), 0)
        self.assertIn("unallocated tail space", quiet.getvalue())
        state = wm.load_state(target / "var/lib/locachy/winmaint/state.json")
        self.assertEqual(state["disk"], str(sec))
        self.assertFalse(state["on_root_disk"])
        self.assertFalse(shrink_plan.exists())
        self.assertEqual((target / "etc/locachy/containers/winmaint.conf").read_text(), wm.CONTAINER_CONF_TEXT)
        self.assertEqual(len(wm.parse_gpt_disk(sec)["partitions"]), 6)
        self.assertEqual(wm.parse_gpt_disk(small)["partitions"], small_before)
        self.assertEqual(wm.parse_gpt_disk(root_disk)["partitions"], root_before)
        print("PASS create --root --disk targets the chosen secondary disk and refuses a disk without tail space")

    def test_13_status_reports_resolved_disk_and_on_root_flag(self):
        disk_b = self.make_phys_disk("r13-b.img", size_gib=64, root_gib=8)
        gpt_b, _triplet = wm.append_tail_triplet_sfdisk(disk_b, 48, is_image=True)
        state = wm.state_from_gpt(gpt_b, disk_b, on_root_disk=False)
        state_file = TMP / "r13-state.json"
        wm.save_state(state, state_file)
        with mock.patch.object(wm, "STATE_FILE", state_file), \
             mock.patch.object(wm, "detect_root_layout", side_effect=RuntimeError("no root")), \
             mock.patch.object(wm, "candidate_disks", return_value=[{"path": str(disk_b), "is_root": False}]), \
             mock.patch.object(wm, "SHRINK_PLAN_FILE", TMP / "r13-no-plan"), \
             mock.patch.object(wm, "SHRINK_STATUS_VAR", TMP / "r13-no-status"), \
             mock.patch.object(wm, "LOCK_PATH", TMP / "r13.lock"):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(wm.main(["status", "--json"]), 0)
        info = json.loads(out.getvalue())
        self.assertTrue(info["gpt_verified"], info)
        self.assertFalse(info["lsblk_matched"], info)
        self.assertEqual(info["resolved_disk"], str(disk_b))
        self.assertFalse(info["on_root_disk"])
        self.assertEqual(info["candidate_disks"][0]["path"], str(disk_b))
        print("PASS status reports resolved_disk, on_root_disk and candidate_disks")

    def test_14_vm_qmp_and_wayland_gtk_display(self):
        import socket as _sock
        import threading

        # On a Wayland session, GTK display disables GL; other displays stay untouched;
        # -qmp is emitted only when requested.
        with mock.patch.dict(os.environ, {"WAYLAND_DISPLAY": "wayland-1"}, clear=False):
            argv = wm.build_qemu_argv("/dev/mapper/x", "/code", "/vars", qmp_sock="/tmp/q.sock")
            # window-close=off: closing the window never pulls Windows' power.
            self.assertEqual(argv[argv.index("-display") + 1], "gtk,gl=off,window-close=off")
            argv_gtk = wm.build_qemu_argv("/dev/mapper/x", "/code", "/vars", display="gtk,zoom-to-fit=on")
            self.assertEqual(argv_gtk[argv_gtk.index("-display") + 1], "gtk,zoom-to-fit=on,window-close=off")
            self.assertEqual(wm.locachy_vm.qemu_gtk_display("gtk,window-close=on"), "gtk,window-close=on")
            self.assertEqual(wm.locachy_vm.qemu_gtk_display("none"), "none")
            self.assertEqual(argv[argv.index("-qmp") + 1], "unix:/tmp/q.sock,server=on,wait=off")
            argv_no_qmp = wm.build_qemu_argv("/dev/mapper/x", "/code", "/vars")
            self.assertNotIn("-qmp", argv_no_qmp)
            argv_sdl = wm.build_qemu_argv("/dev/mapper/x", "/code", "/vars", display="sdl")
            self.assertEqual(argv_sdl[argv_sdl.index("-display") + 1], "sdl,window-close=off")
            argv_sdl_opt = wm.build_qemu_argv("/dev/mapper/x", "/code", "/vars", display="sdl,grab-mod=rctrl")
            self.assertEqual(argv_sdl_opt[argv_sdl_opt.index("-display") + 1], "sdl,grab-mod=rctrl,window-close=off")

        # vm-stop talks QMP: greeting -> qmp_capabilities -> system_powerdown (and quit when still alive).
        sock_path = TMP / "fake-qmp.sock"
        received = []
        ready = threading.Event()

        def serve():
            with _sock.socket(_sock.AF_UNIX, _sock.SOCK_STREAM) as srv:
                srv.bind(str(sock_path))
                srv.listen(4)
                ready.set()
                for _ in range(2):
                    conn, _ = srv.accept()
                    with conn:
                        conn.sendall(b'{"QMP":{"version":{}}}\n')
                        f = conn.makefile("r", encoding="utf-8")
                        for line in f:
                            req = json.loads(line)
                            received.append(req["execute"])
                            conn.sendall(b'{"return":{}}\n')
                            if req["execute"] != "qmp_capabilities":
                                break

        t = threading.Thread(target=serve, daemon=True)
        t.start()
        ready.wait(timeout=5)
        rc = wm.main(["vm-stop", "--qmp-sock", str(sock_path), "--wait", "0.2", "--quit-after"])
        t.join(timeout=5)
        self.assertEqual(rc, 0)
        self.assertEqual(received, ["qmp_capabilities", "system_powerdown", "qmp_capabilities", "quit"])
        # Missing socket is a clean no-op (also exercises LOCACHY_VM_QMP_SOCK).
        with mock.patch.dict(os.environ, {"LOCACHY_VM_QMP_SOCK": str(TMP / "no-such-qmp.sock")}, clear=False):
            self.assertEqual(wm.main(["vm-stop"]), 0)
        with mock.patch.dict(os.environ, {"DISPLAY": ":0"}, clear=False):
            os.environ.pop("WAYLAND_DISPLAY", None)
            argv_x = wm.build_qemu_argv("/dev/mapper/x", "/code", "/vars")
            self.assertEqual(argv_x[argv_x.index("-display") + 1], "gtk,window-close=off")
        print("PASS QEMU GTK display: gl=off on Wayland, window-close=off everywhere; vm-stop QMP shutdown flow")

    def test_15_container_conf_lifecycle_and_vm_sigterm(self):
        import signal as _sig

        root = TMP / "r15-root"
        conf = root / "etc/locachy/containers/winmaint.conf"
        self.assertTrue(wm.write_container_conf(root))
        self.assertEqual(conf.read_text(), wm.CONTAINER_CONF_TEXT)
        # Never overwrites an existing file.
        self.assertFalse(wm.write_container_conf(root))
        # Removes only when vm_kind="winmaint" is present.
        self.assertTrue(wm.remove_container_conf(root))
        self.assertFalse(conf.exists())
        conf.write_text('command="/usr/bin/custom"\n')
        self.assertFalse(wm.write_container_conf(root))
        self.assertFalse(wm.remove_container_conf(root))
        self.assertEqual(conf.read_text(), 'command="/usr/bin/custom"\n')

        # SIGTERM before QEMU starts is recorded and raises SystemExit(128 + SIGTERM) at checkpoint.
        sess_pre = wm.locachy_vm.VMSession()
        sess_pre.forward_stop(_sig.SIGTERM, None)
        with self.assertRaises(SystemExit) as cm:
            sess_pre.checkpoint()
        self.assertEqual(cm.exception.code, 128 + _sig.SIGTERM)

        # SIGTERM while QEMU runs forwards SIGTERM to QEMU without raising.
        sent = []
        sess_run = wm.locachy_vm.VMSession()
        sess_run.qemu = types.SimpleNamespace(poll=lambda: None, send_signal=lambda s: sent.append(s))
        sess_run.forward_stop(_sig.SIGTERM, None)
        self.assertEqual(sent, [_sig.SIGTERM])

        # SIGTERM during cleanup is ignored.
        sess_run.cleaning = True
        sess_run.forward_stop(_sig.SIGTERM, None)
        self.assertEqual(sent, [_sig.SIGTERM])
        print("PASS managed winmaint.conf lifecycle and cmd_vm SIGTERM forwarding/cleanup")

    def test_16_vm_argv_defaults_hyperv_nvme_io_uring_e1000e_std_gpu(self):
        argv = wm.build_qemu_argv("/dev/mapper/x", "/c.fd", "/v.fd", vnc="127.0.0.1:1")
        s = " ".join(argv)
        cpu = argv[argv.index("-cpu") + 1]
        self.assertEqual(cpu, wm.locachy_vm.HYPERV_CPU)
        flags = cpu.split(",")
        for need in ("host", "hv-relaxed", "hv-vapic", "hv-spinlocks=0x1fff", "hv-time", "hv-vpindex", "hv-synic",
                     "hv-stimer", "hv-stimer-direct", "hv-reset", "hv-frequencies", "hv-tlbflush", "hv-ipi"):
            self.assertIn(need, flags)
        # UNVERIFIED on Windows, verified only as QEMU options: no hv-passthrough, no hv-default.
        self.assertNotIn("hv-passthrough", s)
        self.assertNotIn("hv-default", s)
        disk = next(a for a in argv if "id=disk0" in a)
        self.assertIn("aio=io_uring", disk)
        self.assertIn("cache=none", disk)
        self.assertIn("nvme,drive=disk0", s)
        self.assertNotIn("iothread", s)
        self.assertEqual(argv[argv.index("-netdev") + 1], "user,id=net0")
        self.assertIn("e1000e,netdev=net0", s)
        self.assertIn("virtio-rng-pci,rng=rng0", s)
        # The default display adapter is std (QEMU's own VGA with UEFI GOP): no -vga option, no virtio-vga device.
        self.assertNotIn("-vga", argv)
        self.assertNotIn("virtio-vga", s)
        self.assertNotIn("memory-backend", s)
        self.assertNotIn("vhost-user", s)
        print("PASS vm argv defaults: explicit hv-* CPU set (no hv-passthrough, no hv-default), aio=io_uring, "
              "nvme, e1000e, user netdev, virtio-rng, std GPU (virtio-vga only when asked)")

    def test_17_vm_argv_virtio_bus_virtio_nic_passt_virtio_iso_std_gpu(self):
        argv = wm.build_qemu_argv("/dev/mapper/x", "/c.fd", "/v.fd", vnc="127.0.0.1:1",
                                  iso="/iso/win11.iso",
                                  disk_bus="virtio", nic="virtio", net="passt",
                                  passt_sock="/run/x/passt.sock",
                                  virtio_iso="/iso/virtio-win.iso", gpu="std")
        s = " ".join(argv)
        self.assertIn("-object iothread,id=io0", s)
        self.assertIn("virtio-blk-pci,drive=disk0,iothread=io0,discard=on", s)
        self.assertNotIn("nvme,drive=disk0", s)
        self.assertIn("virtio-net-pci,netdev=net0", s)
        self.assertEqual(argv[argv.index("-netdev") + 1],
                         "stream,id=net0,server=off,addr.type=unix,addr.path=/run/x/passt.sock")
        self.assertIn("spawn=deny", argv[argv.index("-sandbox") + 1])
        self.assertIn("file=/iso/win11.iso,format=raw,media=cdrom,readonly=on,if=none,id=cd0", s)
        self.assertIn("ide-cd,drive=cd0,bus=ide.0,bootindex=1", s)
        self.assertIn("file=/iso/virtio-win.iso,format=raw,media=cdrom,readonly=on,if=none,id=cd1", s)
        self.assertIn("ide-cd,drive=cd1,bus=ide.1", s)
        self.assertNotIn("virtio-vga", s)
        self.assertNotIn("-vga", argv)
        argv_nonet = wm.build_qemu_argv("/dev/mapper/x", "/c.fd", "/v.fd", vnc="127.0.0.1:1", net="none")
        self.assertEqual(argv_nonet[argv_nonet.index("-nic") + 1], "none")
        self.assertNotIn("-netdev", argv_nonet)
        for bad in (dict(disk_bus="scsi"), dict(nic="rtl8139"), dict(net="bridge"), dict(gpu="qxl")):
            with self.assertRaises(ValueError):
                wm.build_qemu_argv("/dev/mapper/x", "/c.fd", "/v.fd", **bad)
        print("PASS vm argv: --disk-bus virtio (iothread, discard), --nic virtio, sibling passt stream netdev "
              "(spawn=deny), --no-net, virtio-win CD, std GPU; unknown choices refused")

    def test_18_share_dir_virtiofs_argv_and_parsing(self):
        argv = wm.build_qemu_argv("/dev/mapper/x", "/c.fd", "/v.fd", vnc="127.0.0.1:1",
                                  memory_mib=4096, share_sockets=[("datasets", "/run/x/virtiofs-0.sock")])
        s = " ".join(argv)
        self.assertIn("-object memory-backend-memfd,id=mem,size=4096M,share=on", s)
        self.assertIn("-machine q35,smm=on,memory-backend=mem", s)
        self.assertIn("-chardev socket,id=vfs0,path=/run/x/virtiofs-0.sock", s)
        self.assertIn("-device vhost-user-fs-pci,queue-size=1024,chardev=vfs0,tag=datasets", s)
        stub = TMP / "r18-virtiofsd"
        stub.write_text("#!/bin/sh\nexit 0\n")
        stub.chmod(0o755)
        with mock.patch.dict(os.environ, {"LOCACHY_VIRTIOFSD": str(stub)}):
            self.assertEqual(wm.locachy_vm.find_virtiofsd(), str(stub))
        vargv = wm.locachy_vm.virtiofsd_argv("/srv/data", "/run/x/virtiofs-0.sock", binary="/usr/lib/virtiofsd", sandbox="namespace")
        self.assertEqual(vargv[0], "/usr/lib/virtiofsd")
        for need in ("--socket-path=/run/x/virtiofs-0.sock", "--shared-dir=/srv/data",
                     "--sandbox=namespace", "--cache=auto"):
            self.assertIn(need, vargv)
        share = TMP / "r18-share-src"
        share.mkdir()
        self.assertEqual(wm.parse_share_dirs([f"{share}:work", str(share)]), [
            {"host": str(share.resolve()), "tag": tag, "mode": "rw"} for tag in ("work", "share1")])
        link = share.with_name("r18-share-link")
        link.symlink_to(share)
        self.assertEqual(wm.parse_share_dirs([f"{link}:work"])[0]["host"], str(share.resolve()))  # a link is followed
        for specs, reason in (([f"{share}:work"] * 2, "duplicate --share-dir tag"),
                              (["relative/path"], "--share-dir needs an absolute existing directory"),
                              ([f"{share}:bad tag!"], "invalid --share-dir tag")):
            with self.assertRaisesRegex(ValueError, reason):
                wm.parse_share_dirs(specs)
        print("PASS --share-dir: memfd backend, machine memory-backend, vhost-user-fs-pci, virtiofsd argv, PATH[:TAG]")

    def test_19_vm_dry_run_wires_cli_options_into_argv(self):
        disk_img = self.make_phys_disk("vm-cli.img", size_gib=64, root_gib=8)
        gpt, _triplet = wm.append_tail_triplet_sfdisk(disk_img, 48, is_image=True)
        state = wm.state_from_gpt(gpt, disk_img, on_root_disk=False)
        state_file = TMP / "vm-cli-state.json"
        wm.save_state(state, state_file)
        share = TMP / "vm-cli-share"
        share.mkdir()
        stub = TMP / "vm-cli-virtiofsd"
        stub.write_text("#!/bin/sh\nexit 0\n")
        stub.chmod(0o755)
        code = TMP / "vm-cli-code.fd"
        code.write_bytes(b"c")
        vars_tpl = TMP / "vm-cli-vars.fd"
        vars_tpl.write_bytes(b"v")
        iso = TMP / "vm-cli-virtio.iso"
        iso.write_bytes(b"i")
        out = io.StringIO()
        base_args = ["vm", "--dry-run", "--disk-bus", "virtio", "--nic", "virtio",
                     "--share-dir", f"{share}:work", "--virtio-iso", str(iso),
                     "--no-tpm", "--display", "none"]
        with mock.patch.object(wm, "STATE_FILE", state_file), \
             mock.patch.object(wm, "LOCK_PATH", TMP / "vm-cli.lock"), \
             mock.patch.object(wm.locachy_vm, "find_ovmf_pair", return_value=(str(code), str(vars_tpl))), \
             mock.patch.object(wm.locachy_vm, "qemu_device_names", return_value={"virtio-vga", "virtio-blk-pci"}), \
             mock.patch.object(wm.locachy_vm, "choose_netdev", return_value="passt"), \
             mock.patch.object(wm, "winiso_helper_path", return_value=None), \
             mock.patch.dict(os.environ, {"LOCACHY_VIRTIOFSD": str(stub)}), \
             contextlib.redirect_stdout(out):
            self.assertEqual(wm.main(base_args), 0)
            default = json.loads(out.getvalue())
            out.seek(0)
            out.truncate()
            self.assertEqual(wm.main(base_args + ["--gpu", "virtio-vga"]), 0)
            info = json.loads(out.getvalue())
            out.seek(0)
            out.truncate()
            self.assertEqual(wm.main(base_args + ["--no-net"]), 0)
            no_net_info = json.loads(out.getvalue())
        # The default display adapter is std; virtio-vga is wired only when asked for.
        self.assertNotIn("virtio-vga", " ".join(default["qemu_argv"]))
        self.assertNotIn("-vga", default["qemu_argv"])
        s = " ".join(info["qemu_argv"])
        passt_sock = wm.RUN_DIR / "passt.sock"
        self.assertIn("virtio-blk-pci,drive=disk0,iothread=io0,discard=on", s)
        self.assertIn("virtio-net-pci,netdev=net0", s)
        self.assertIn(f"stream,id=net0,server=off,addr.type=unix,addr.path={passt_sock}", s)
        self.assertIn("spawn=deny", info["qemu_argv"][info["qemu_argv"].index("-sandbox") + 1])
        self.assertEqual(info["passt"], ["passt", "-q", "-f", "--socket", str(passt_sock)])
        self.assertIsNone(no_net_info["passt"])
        self.assertEqual(no_net_info["qemu_argv"][no_net_info["qemu_argv"].index("-nic") + 1], "none")
        self.assertIn(f"file={iso},format=raw,media=cdrom,readonly=on,if=none,id=cd1", s)
        self.assertIn("-vga none", s)
        self.assertIn("-device virtio-vga", s)
        self.assertIn("memory-backend-memfd,id=mem,size=4096M,share=on", s)
        self.assertIn("-device vhost-user-fs-pci,queue-size=1024,chardev=vfs0,tag=work", s)
        self.assertEqual(info["virtiofsd"][0][0], str(stub))
        self.assertIn(f"--shared-dir={share}", info["virtiofsd"][0])
        sock = wm.RUN_DIR / "virtiofs-0.sock"
        self.assertIn(f"--socket-path={sock}", info["virtiofsd"][0])
        self.assertIn(f"socket,id=vfs0,path={sock}", info["qemu_argv"])
        print("PASS vm --dry-run: --disk-bus, --nic, --share-dir (virtiofsd argv too), --virtio-iso, "
              "sibling passt (stream + spawn=deny) and --no-net wired; std GPU by default, virtio-vga with --gpu virtio-vga")

    def test_20_real_qemu_accepts_vm_argv_with_kvm(self):
        import shutil
        import socket
        import threading
        import time

        if not shutil.which("qemu-system-x86_64") or not os.access("/dev/kvm", os.R_OK | os.W_OK):
            self.skipTest("needs qemu-system-x86_64 and /dev/kvm")
        code, vars_tpl = wm.locachy_vm.find_ovmf_pair(secure_boot=True)
        if not code or not vars_tpl:
            self.skipTest("no OVMF firmware")
        disk = TMP / "qemu-parse-disk.raw"
        with open(disk, "wb") as f:
            f.truncate(64 * 1024 * 1024)
        iso = TMP / "qemu-parse-virtio.iso"
        iso.write_bytes(b"")

        def parse_run(argv):
            """Start QEMU paused (-S); alive after 2.5 s means the argv parsed and devices realized."""
            proc = subprocess.Popen([argv[0], "-S", *argv[1:]], stdin=subprocess.DEVNULL,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            time.sleep(2.5)
            exited = proc.poll() is not None
            if not exited:
                proc.kill()
            _out, err = proc.communicate(timeout=10)
            return (exited, err)

        vars_a = TMP / "qemu-parse-vars-a.fd"
        shutil.copyfile(vars_tpl, vars_a)
        argv_a = wm.build_qemu_argv(str(disk), code, str(vars_a), memory_mib=512, cpus=2,
                                    display="none", gpu="std")
        exited_a, err_a = parse_run(argv_a)
        self.assertFalse(exited_a, f"default VM argv rejected by QEMU: {err_a}")
        print("PASS real QEMU accepts the default VM argv: hv-* CPU, aio=io_uring nvme, e1000e, virtio-rng")

        vfs_sock = TMP / "vfs0.sock"
        vfs_sock.unlink(missing_ok=True)
        listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        listener.bind(str(vfs_sock))
        listener.listen(4)
        held = []

        def accept_forever():
            while True:
                try:
                    conn, _addr = listener.accept()
                    held.append(conn)
                except OSError:
                    return

        threading.Thread(target=accept_forever, daemon=True).start()
        vars_b = TMP / "qemu-parse-vars-b.fd"
        shutil.copyfile(vars_tpl, vars_b)
        argv_b = wm.build_qemu_argv(str(disk), code, str(vars_b), memory_mib=512, cpus=2, display="none",
                                    gpu="std", disk_bus="virtio", nic="virtio", net="user",
                                    virtio_iso=str(iso), share_sockets=[("work", str(vfs_sock))])
        try:
            exited_b, err_b = parse_run(argv_b)
        finally:
            for conn in held:
                conn.close()
            listener.close()
            vfs_sock.unlink(missing_ok=True)
        self.assertFalse(exited_b, f"virtio/virtiofs VM argv rejected by QEMU: {err_b}")
        print("PASS real QEMU accepts the virtio-blk iothread, virtio-net, virtio-win CD and memfd/vhost-user-fs argv")

    def test_21_guest_storage_guard_and_seed_layout(self):
        cmd, registration = wm.POSTINSTALL_CMD, wm.REGISTER_PS1
        self.assertIn(r'set "LOCACHY=%SystemRoot%\System32\LOCachy"', cmd)
        self.assertIn("locachy-storage", cmd)
        self.assertNotIn("pnputil", cmd)
        self.assertNotIn("msiexec", cmd)
        self.assertIn("-AllowStartIfOnBatteries -DontStopIfGoingOnBatteries", registration)
        self.assertIn("Register-ScheduledTask -TaskName 'LOCachyStorageBoot' -Action $taskAction -Settings $taskSettings", registration)
        self.assertIn("-Trigger (New-ScheduledTaskTrigger -AtStartup) -User 'SYSTEM'", registration)
        self.assertIn("New-ScheduledTaskAction -Execute $powershell -Argument $argsForRepair", registration)
        self.assertIn("$repair = Join-Path $PSScriptRoot 'locachy-win-shutdown.ps1'", registration)
        self.assertIn("Unregister-ScheduledTask -TaskName 'LOCachyKeepBootOrder'", registration)
        self.assertIn("$scripts = Get-IniSection $scriptsPath 'Shutdown'", registration)
        self.assertIn("Write-IniSection $scriptsPath 'Shutdown' $scripts ([Text.Encoding]::Unicode)", registration)
        self.assertIn("gPCMachineExtensionNames=", registration)
        self.assertIn("$extension = '[{42B5FAAE-6536-11D2-AE5A-0000F87571E3}{40B6664F-4972-11D1-A7CA-0000F87571E3}]'", registration)
        self.assertIn("gpupdate.exe", registration)
        self.assertIn("$gpupdate = Join-Path", registration)
        self.assertLess(registration.index("-InstallShortcut"), registration.index("gpupdate.exe"))
        self.assertLess(registration.index("-InstallShortcut"), registration.index("$gpupdate = Join-Path"))
        self.assertLess(registration.index("$gpupdate = Join-Path"), registration.index("-File $repair"))
        self.assertLess(registration.index("gpupdate.exe"), registration.index("-File $repair"))
        self.assertIn("Test-Path -LiteralPath $gpupdate", registration)
        self.assertIn("Write-LOCachyRegisterLog", registration)
        self.assertNotIn("throw 'Could not refresh local computer policy.'", registration)
        self.assertNotIn("EventID=1074", registration + cmd)
        for script, phase in ((registration, "register"), (wm.SHUTDOWN_PS1, "shutdown"), (wm.STORAGE_PS1, "storage")):
            self.assertEqual(script.count('Add-Content -LiteralPath $logPath'), 1)
            self.assertIn(f'"$stamp [{phase}] $msg"', script)
            self.assertNotIn("@FUNCTION@", script)
        self.assertIn("locachy-storage.ps1", wm.SHUTDOWN_PS1)
        self.assertIn("StartOverride", wm.STORAGE_PS1)
        self.assertIn("'stornvme', 'viostor'", wm.STORAGE_PS1)
        self.assertIn("-Name Start -Value 0 -Type DWord", wm.STORAGE_PS1)
        seed = TMP / "r21-seed.img"
        wm.build_seed_image(seed)
        self.assertEqual(seed.stat().st_size, 16 * 1024 * 1024)
        ps = subprocess.run(["mtype", "-i", f"{seed}@@{wm.SEED_PART_OFFSET_BYTES}", "::/locachy-storage.ps1"],
                            capture_output=True, text=True, check=True).stdout
        self.assertIn("StartOverride", ps)
        print("PASS guest storage guard: install-time and boot-task StartOverride clearing, shutdown hook, "
              "seed carries locachy-storage.ps1 (boot after a VM run is UNVERIFIED on hardware)")

    def test_22_virtio_iso_viostor_and_netkvm_staged_as_winpedriver(self):
        import shutil

        if not shutil.which("xorriso") or not shutil.which("bsdtar"):
            self.skipTest("needs xorriso and bsdtar")
        tree = TMP / "r22-virtio-tree"
        for drv in ("viostor", "NetKVM"):
            for os_dir in ("w11", "w10"):
                d = tree / drv / os_dir / "amd64"
                d.mkdir(parents=True)
                (d / f"{drv.lower()}.inf").write_text(f"; {drv} {os_dir}\n")
                (d / f"{drv.lower()}.sys").write_bytes(b"MZ-test")
            x86 = tree / drv / "w11" / "x86"
            x86.mkdir(parents=True)
            (x86 / "junk.inf").write_text("x86 build, not staged\n")
        (tree / "viogpudo" / "w11" / "amd64").mkdir(parents=True)
        (tree / "viogpudo" / "w11" / "amd64" / "viogpudo.inf").write_text("not staged\n")
        iso = TMP / "r22-virtio-win.iso"
        subprocess.run(["xorriso", "-as", "mkisofs", "-quiet", "-r", "-J", "-o", str(iso), str(tree)], check=True)
        seed = TMP / "r22-seed-drv.img"
        wm.build_seed_image(seed, virtio_iso=str(iso), virtio_os="w11")
        self.assertEqual(seed.stat().st_size, 64 * 1024 * 1024)

        def mtext(path):
            return subprocess.run(["mtype", "-i", f"{seed}@@{wm.SEED_PART_OFFSET_BYTES}", path],
                                  capture_output=True, text=True, check=True).stdout

        self.assertEqual(mtext("::/$WinPEDriver$/viostor/viostor.inf"), "; viostor w11\n")
        self.assertEqual(mtext("::/$WinPEDriver$/NetKVM/netkvm.inf"), "; NetKVM w11\n")
        top = subprocess.run(["mdir", "-b", "-i", f"{seed}@@{wm.SEED_PART_OFFSET_BYTES}", "::/$WinPEDriver$"],
                             capture_output=True, text=True, check=True).stdout.lower()
        self.assertIn("viostor", top)
        self.assertIn("netkvm", top)
        self.assertNotIn("viogpudo", top)
        inner = subprocess.run(["mdir", "-b", "-i", f"{seed}@@{wm.SEED_PART_OFFSET_BYTES}", "::/$WinPEDriver$/viostor"],
                               capture_output=True, text=True, check=True).stdout.lower()
        self.assertNotIn("junk", inner)
        only_w11 = TMP / "r22-w11-only-tree"
        (only_w11 / "viostor" / "w11" / "amd64").mkdir(parents=True)
        (only_w11 / "viostor" / "w11" / "amd64" / "viostor.inf").write_text("w11 only\n")
        iso_w11 = TMP / "r22-w11-only.iso"
        subprocess.run(["xorriso", "-as", "mkisofs", "-quiet", "-r", "-J", "-o", str(iso_w11), str(only_w11)],
                       check=True)
        with self.assertRaisesRegex(RuntimeError, "use --virtio-os"):
            wm.build_seed_image(TMP / "r22-seed-w10.img", virtio_iso=str(iso_w11), virtio_os="w10")
        print("PASS virtio-win viostor and NetKVM amd64 folders staged as $WinPEDriver$ on the seed; "
              "other builds and folders left out")

    def test_23_unprivileged_lsblk_fallback_candidates_status_and_root_layout(self):
        gib = 1024 ** 3
        mib = 1024 ** 2
        nvme0_guid = "11111111-2222-4333-8444-555555555501"
        nvme1_guid = "11111111-2222-4333-8444-555555555502"
        live_guid = "11111111-2222-4333-8444-555555555503"
        root_part_guid = "aaaa1111-2222-4333-8444-555555555501"
        esp_part_guid = "bbbb1111-2222-4333-8444-555555555501"
        msr_part_guid = "bbbb1111-2222-4333-8444-555555555502"
        winc_part_guid = "bbbb1111-2222-4333-8444-555555555503"

        lsblk_tree = {
            "blockdevices": [
                {
                    "path": "/dev/nvme0n1",
                    "type": "disk",
                    "pkname": None,
                    "model": "NVMe Root SSD",
                    "serial": "SER-NVME0",
                    "size": 256 * gib,
                    "pttype": "gpt",
                    "ptuuid": nvme0_guid,
                    "start": None,
                    "partn": None,
                    "partuuid": None,
                    "partlabel": None,
                    "parttype": None,
                    "children": [
                        {
                            "path": "/dev/nvme0n1p1",
                            "type": "part",
                            "pkname": "/dev/nvme0n1",
                            "model": None,
                            "serial": None,
                            "size": 512 * mib,
                            "pttype": "gpt",
                            "ptuuid": nvme0_guid,
                            "start": 2048,
                            "partn": 1,
                            "partuuid": "aaaa0000-2222-4333-8444-555555555500",
                            "partlabel": "LOCACHY_EFI",
                            "parttype": self.GPT_TYPE_ESP,
                        },
                        {
                            "path": "/dev/nvme0n1p2",
                            "type": "part",
                            "pkname": "/dev/nvme0n1",
                            "model": None,
                            "serial": None,
                            "size": 155 * gib,
                            "pttype": "gpt",
                            "ptuuid": nvme0_guid,
                            "start": 2048 + (512 * mib // 512),
                            "partn": 2,
                            "partuuid": root_part_guid,
                            "partlabel": "locachy-root",
                            "parttype": "0fc63daf-8483-4772-8e79-3d69d8477de4",
                        },
                    ],
                },
                {
                    "path": "/dev/nvme1n1",
                    "type": "disk",
                    "pkname": None,
                    "model": "NVMe Secondary SSD",
                    "serial": "SER-NVME1",
                    "size": 128 * gib,
                    "pttype": "gpt",
                    "ptuuid": nvme1_guid,
                    "start": None,
                    "partn": None,
                    "partuuid": None,
                    "partlabel": None,
                    "parttype": None,
                    "children": [
                        {
                            "path": "/dev/nvme1n1p1",
                            "type": "part",
                            "pkname": "/dev/nvme1n1",
                            "model": None,
                            "serial": None,
                            "size": 16 * gib,
                            "pttype": "gpt",
                            "ptuuid": nvme1_guid,
                            "start": 2048,
                            "partn": 1,
                            "partuuid": "bbbb0000-2222-4333-8444-555555555500",
                            "partlabel": "data",
                            "parttype": "0fc63daf-8483-4772-8e79-3d69d8477de4",
                        },
                        {
                            "path": "/dev/nvme1n1p2",
                            "type": "part",
                            "pkname": "/dev/nvme1n1",
                            "model": None,
                            "serial": None,
                            "size": 128 * mib,
                            "pttype": "gpt",
                            "ptuuid": nvme1_guid,
                            "start": 2048 + (16 * gib // 512),
                            "partn": 2,
                            "partuuid": esp_part_guid,
                            "partlabel": self.LABEL_ESP,
                            "parttype": self.GPT_TYPE_ESP,
                        },
                        {
                            "path": "/dev/nvme1n1p3",
                            "type": "part",
                            "pkname": "/dev/nvme1n1",
                            "model": None,
                            "serial": None,
                            "size": 16 * mib,
                            "pttype": "gpt",
                            "ptuuid": nvme1_guid,
                            "start": 2048 + ((16 * gib + 128 * mib) // 512),
                            "partn": 3,
                            "partuuid": msr_part_guid,
                            "partlabel": self.LABEL_MSR,
                            "parttype": self.GPT_TYPE_MSR,
                        },
                        {
                            "path": "/dev/nvme1n1p4",
                            "type": "part",
                            "pkname": "/dev/nvme1n1",
                            "model": None,
                            "serial": None,
                            "size": 64 * gib,
                            "pttype": "gpt",
                            "ptuuid": nvme1_guid,
                            "start": 2048 + ((16 * gib + 144 * mib) // 512),
                            "partn": 4,
                            "partuuid": winc_part_guid,
                            "partlabel": self.LABEL_C,
                            "parttype": self.GPT_TYPE_BASIC,
                        },
                    ],
                },
                {
                    "path": "/dev/sda",
                    "type": "disk",
                    "pkname": None,
                    "model": "Live ISO USB",
                    "serial": "SER-LIVE",
                    "size": 16 * gib,
                    "pttype": "gpt",
                    "ptuuid": live_guid,
                    "start": None,
                    "partn": None,
                    "partuuid": None,
                    "partlabel": None,
                    "parttype": None,
                    "children": [],
                },
                {
                    "path": "/dev/sdb",
                    "type": "disk",
                    "pkname": None,
                    "model": "Blank Raw Disk",
                    "serial": "SER-BLANK",
                    "size": 500 * gib,
                    "pttype": None,
                    "ptuuid": None,
                    "start": None,
                    "partn": None,
                    "partuuid": None,
                    "partlabel": None,
                    "parttype": None,
                },
            ]
        }
        lsblk_nodeps_disks = {
            "blockdevices": [
                {"path": d["path"], "type": "disk", "model": d["model"],
                 "serial": d["serial"], "size": d["size"]}
                for d in lsblk_tree["blockdevices"]
            ]
        }

        def fake_run_cmd(args, **_kw):
            cmd = list(args)
            if cmd[0] == "findmnt":
                if "--mountpoint" in cmd and cmd[cmd.index("--mountpoint") + 1] == "/":
                    return types.SimpleNamespace(
                        returncode=0,
                        stdout=json.dumps({"filesystems": [{"source": "/dev/mapper/locachy-crypt", "fstype": "ext4"}]}),
                        stderr="",
                    )
                if cmd == ["findmnt", "--json", "--list", "--output", "TARGET,SOURCE"]:
                    mounts = {"filesystems": [{"target": "/run/archiso/bootmnt", "source": "/dev/sda1"}]}
                    return types.SimpleNamespace(returncode=0, stdout=json.dumps(mounts), stderr="")
                return types.SimpleNamespace(returncode=1, stdout="", stderr="")
            if cmd[0] == "cryptsetup":
                return types.SimpleNamespace(returncode=1, stdout="", stderr="permission denied")
            if cmd[0] == "lsblk":
                if "--inverse" in cmd and cmd[-1] == "/dev/sda1":
                    return types.SimpleNamespace(returncode=0, stdout="/dev/sda1 part\n/dev/sda disk\n", stderr="")
                if "--inverse" in cmd:
                    # Nested children only come with --tree; without it lsblk lists flat rows.
                    if "--tree" not in cmd:
                        raise AssertionError(f"detect_root_layout must ask lsblk --inverse with --tree: {cmd}")
                    return types.SimpleNamespace(
                        returncode=0,
                        stdout=json.dumps({
                            "blockdevices": [{
                                "path": "/dev/mapper/locachy-crypt",
                                "type": "crypt",
                                "pkname": None,
                                "partn": None,
                                "partuuid": None,
                                "pttype": None,
                                "children": [{
                                    "path": "/dev/nvme0n1p2",
                                    "type": "part",
                                    "pkname": "/dev/nvme0n1",
                                    "partn": 2,
                                    "partuuid": root_part_guid,
                                    "pttype": "gpt",
                                }],
                            }]
                        }),
                        stderr="",
                    )
                if "--nodeps" in cmd and cmd[-1] == "/dev/nvme0n1p2":
                    # Non-root blkid-only probing yields no UUIDs; the fallback must ask for blkid,udev.
                    if cmd[cmd.index("--properties-by") + 1] != "blkid,udev":
                        raise AssertionError(f"fallback must probe with blkid,udev: {cmd}")
                    return types.SimpleNamespace(
                        returncode=0,
                        stdout=json.dumps({"blockdevices": [{"path": "/dev/nvme0n1p2", "type": "part",
                                                             "pkname": "/dev/nvme0n1", "partn": 2,
                                                             "partuuid": root_part_guid, "pttype": "gpt"}]}),
                        stderr="",
                    )
                if "--nodeps" in cmd:
                    return types.SimpleNamespace(returncode=0, stdout=json.dumps(lsblk_nodeps_disks), stderr="")
                if "--tree" in cmd:
                    if cmd[-1].startswith("/dev/"):
                        target = cmd[-1]
                        filtered = [d for d in lsblk_tree["blockdevices"] if d["path"] == target]
                        return types.SimpleNamespace(
                            returncode=0,
                            stdout=json.dumps({"blockdevices": filtered}),
                            stderr="",
                        )
                    return types.SimpleNamespace(returncode=0, stdout=json.dumps(lsblk_tree), stderr="")
            raise AssertionError(f"unexpected command in non-root mock: {cmd}")

        # State recorded with swapped device path (/dev/nvme0n1), while real GUID lives on /dev/nvme1n1.
        state = {
            "schema": 1,
            "disk": "/dev/nvme0n1",
            "disk_guid": nvme1_guid,
            "on_root_disk": False,
            "root_part_uuid": "",
            "partitions": {
                "esp": {"partn": 2, "part_guid": esp_part_guid, "type_guid": self.GPT_TYPE_ESP,
                        "start_lba": 2048 + (16 * gib // 512), "sectors": 128 * mib // 512, "name": self.LABEL_ESP},
                "msr": {"partn": 3, "part_guid": msr_part_guid, "type_guid": self.GPT_TYPE_MSR,
                        "start_lba": 2048 + ((16 * gib + 128 * mib) // 512), "sectors": 16 * mib // 512, "name": self.LABEL_MSR},
                "c": {"partn": 4, "part_guid": winc_part_guid, "type_guid": self.GPT_TYPE_BASIC,
                      "start_lba": 2048 + ((16 * gib + 144 * mib) // 512), "sectors": 64 * gib // 512, "name": self.LABEL_C},
            },
        }
        state_file = TMP / "r23-nonroot-state.json"
        wm.save_state(state, state_file)

        # Storage's default tool wrapper returns bytes; use its explicit output callback for this fixture.
        probe_live = wm.live_medium_disks
        with mock.patch.object(wm, "parse_gpt_disk", side_effect=PermissionError(13, "Permission denied")), \
             mock.patch.object(wm, "live_medium_disks", side_effect=lambda: probe_live(output=lambda a: fake_run_cmd(a).stdout)), \
             mock.patch.object(wm.locachy_sys, "capture_command", side_effect=fake_run_cmd), \
             mock.patch.object(subprocess, "run", side_effect=fake_run_cmd), \
             mock.patch.object(wm, "is_root", return_value=False), \
             mock.patch.object(wm, "STATE_FILE", state_file), \
             mock.patch.object(wm, "SHRINK_PLAN_FILE", TMP / "r23-no-plan"), \
             mock.patch.object(wm, "SHRINK_STATUS_VAR", TMP / "r23-no-status"), \
             mock.patch.object(wm, "LOCK_PATH", TMP / "r23-no.lock"):
            # Direct candidate_disks() works without raw block read permission.
            cands = wm.candidate_disks(root_disk="/dev/nvme0n1")
            self.assertEqual([c["path"] for c in cands], ["/dev/nvme0n1", "/dev/nvme1n1"])
            c0, c1 = cands
            self.assertTrue(c0["is_root"])
            self.assertEqual(c0["disk_guid"], nvme0_guid)
            self.assertEqual(c0["serial"], "SER-NVME0")
            self.assertEqual(c0["free_tail_gib"], 100.5)
            self.assertFalse(c0["has_maintenance_windows"])

            self.assertFalse(c1["is_root"])
            self.assertEqual(c1["disk_guid"], nvme1_guid)
            self.assertEqual(c1["serial"], "SER-NVME1")
            self.assertAlmostEqual(c1["free_tail_gib"], 47.86, places=2)
            self.assertTrue(c1["has_maintenance_windows"])

            # Unprivileged detect_root_layout() succeeds on LUKS root without cryptsetup/raw disk read.
            root_layout = wm.detect_root_layout(allow_lsblk_fallback=True)
            self.assertEqual(root_layout["disk"], "/dev/nvme0n1")
            self.assertEqual(root_layout["partn"], 2)
            self.assertEqual(root_layout["part_uuid"], root_part_guid)
            self.assertTrue(root_layout["is_luks"])

            # status --json populates candidate_disks (marking root), resolved_disk, and the GPT's origin: the
            # lsblk metadata is not a verified GPT, so gpt_verified is false and lsblk_matched is true.
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = wm.main(["status", "--json"])
            self.assertEqual(rc, 0)
            info = json.loads(out.getvalue())
            self.assertFalse(info["gpt_verified"], info)
            self.assertTrue(info["lsblk_matched"], info)
            self.assertEqual(info["resolved_disk"], "/dev/nvme1n1")
            self.assertEqual(info["esp_dev"], "/dev/nvme1n1p2")
            self.assertEqual(info["msr_dev"], "/dev/nvme1n1p3")
            self.assertEqual(info["c_dev"], "/dev/nvme1n1p4")
            self.assertEqual(info["win_c_gib"], 64.0)
            self.assertEqual([c["path"] for c in info["candidate_disks"]], ["/dev/nvme0n1", "/dev/nvme1n1"])
            self.assertTrue(info["candidate_disks"][0]["is_root"])
            self.assertFalse(info["candidate_disks"][1]["is_root"])
            # The fallback names the disk and says its GPT came from lsblk, never from the raw header.
            fallback_disk, fallback_gpt, triplet = wm.resolve_state_disk(state, allow_lsblk_fallback=True)
            self.assertEqual(fallback_disk, "/dev/nvme1n1")
            self.assertEqual(fallback_gpt["source"], "lsblk")
            self.assertEqual(triplet["c"]["part_guid"], state["partitions"]["c"]["part_guid"])

            # Privileged resolve_state_disk() MUST NOT fall back to lsblk when raw GPT open is denied.
            with self.assertRaisesRegex(RuntimeError, "Disk GUID mismatch"):
                wm.resolve_state_disk(state)
            # Duplicate Disk GUID still fails closed under lsblk fallback.
            dup_tree = json.loads(json.dumps(lsblk_tree))
            dup_tree["blockdevices"][0]["ptuuid"] = nvme1_guid
            with mock.patch.object(wm.locachy_sys, "lsblk_devices", side_effect=lambda _cols, *disks, **_kw: [
                    d for d in dup_tree["blockdevices"] if not disks or d["path"] in disks]):
                with self.assertRaisesRegex(RuntimeError, "Ambiguous disk GUID"):
                    wm.resolve_state_disk(state, allow_lsblk_fallback=True)
        print("PASS unprivileged lsblk GPT fallback populates candidate_disks, root is_root, resolved_disk and "
              "gpt_verified while privileged resolve_state_disk stays raw-only")

    def test_24_boot_default_state_status_guard_heal_and_boot_once(self):
        disk = self.make_phys_disk("bd-disk.img", size_gib=64, root_gib=8)
        gpt, triplet = wm.append_tail_triplet_sfdisk(disk, 48, is_image=True)
        state_file = TMP / "bd-state.json"
        wm.save_state(wm.state_from_gpt(gpt, disk, on_root_disk=False), state_file)
        p4 = triplet["esp"]["part_guid"]
        efi_path = str(wm.efi_helper_path())
        boot_id = TMP / "bd-boot-id"
        boot_id.write_text("boot-a\n")
        esp = TMP / "bd-esp"
        (esp / "EFI/locachy").mkdir(parents=True)
        (esp / "EFI/locachy/locachy.efi").write_bytes(b"MZ")
        efi_dir = TMP / "bd-efi"
        efi_dir.mkdir()
        calls = []
        replies = {}
        reboots = []

        def fake_run(args, **kw):
            args = list(args)
            calls.append(args)
            rc = 0
            if args[0] == efi_path and "--ensure-first" in args:
                rc = replies.get("ensure", 0)
            if args[0] == efi_path and "--windows-first" in args:
                rc = replies.get("windows-first", 0)
            if kw.get("check", True) and rc:
                raise RuntimeError(f"{' '.join(args)}: exit {rc}")
            return types.SimpleNamespace(returncode=rc, stdout="", stderr="")

        def run(argv):
            out, err = io.StringIO(), io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                rc = wm.main(argv)
            return rc, out.getvalue(), err.getvalue()

        def status():
            rc, out, _ = run(["status", "--json"])
            self.assertEqual(rc, 0)
            return json.loads(out)

        def efi_calls(option):
            return [c for c in calls if c[0] == efi_path and option in c]

        with contextlib.ExitStack() as stack:
            for target, value in (("LOCK_PATH", TMP / "bd.lock"), ("BOOT_ID_PATH", boot_id),
                                  ("SYSTEM_ROOT", TMP / "bd-root"),
                                  ("STATE_FILE", state_file), ("EFI_DIR", efi_dir),
                                  ("SHRINK_PLAN_FILE", TMP / "bd-no-plan"),
                                  ("SHRINK_STATUS_VAR", TMP / "bd-no-status")):
                stack.enter_context(mock.patch.object(wm, target, value))
            stack.enter_context(mock.patch.object(wm, "run_cmd", side_effect=fake_run))
            stack.enter_context(mock.patch.object(wm, "detect_root_layout", side_effect=RuntimeError("no root")))
            stack.enter_context(mock.patch.object(wm, "candidate_disks", return_value=[]))
            stack.enter_context(mock.patch.object(wm, "esp_boot_files",
                                                  return_value={"removed": [], "bootmgfw_present": True}))
            stack.enter_context(mock.patch.object(wm.os, "kill", side_effect=lambda *_: reboots.append(1)))
            real_is_file = Path.is_file
            stack.enter_context(mock.patch.object(Path, "is_file", lambda path:
                False if path == Path("/usr/local/bin/reboot") else real_is_file(path)))
            stack.enter_context(mock.patch.object(wm, "is_root", return_value=True))

            info = status()
            self.assertEqual((info["boot_default"], info["boot_default_pending_reboot"],
                              info["boot_default_overridden"]), ("locachy", False, False))

            # A failed firmware write records nothing.
            replies["windows-first"] = 1
            self.assertEqual(run(["boot-default", "windows", "--esp", str(esp)])[0], 1)
            self.assertNotIn("boot_default", wm.load_state(state_file))
            replies.pop("windows-first")

            calls.clear()
            self.assertEqual(run(["boot-default", "windows", "--esp", str(esp)])[0], 0)
            self.assertEqual(calls, [[efi_path, "--windows-first", "--disk", str(disk), "--part", "4",
                                      "--partuuid", p4, "--loader", wm.WIN_EFI_LOADER, "--esp", str(esp)]])
            saved = wm.load_state(state_file)
            self.assertEqual((saved["boot_default"], saved["boot_default_boot_id"]), ("windows", "boot-a"))
            info = status()
            self.assertEqual((info["boot_default"], info["boot_default_pending_reboot"],
                              info["boot_default_overridden"]), ("windows", True, False))

            # LOCachy picked in the firmware menu (another boot): status says so.
            boot_id.write_text("boot-b\n")
            info = status()
            self.assertEqual((info["boot_default_pending_reboot"], info["boot_default_overridden"]), (False, True))
            self.assertIn("picked in the firmware boot menu", run(["status"])[1])

            # LOCachy's boot-time guard and heal-boot keep Windows first; boot-once arms nothing.
            calls.clear()
            self.assertEqual(run(["boot-guard", "--esp", str(esp)])[0], 0)
            self.assertEqual(run(["heal-boot", "--esp", str(esp)])[0], 0)
            ensure = efi_calls("--ensure-first")
            self.assertEqual(len(ensure), 2)
            for c in ensure:
                self.assertEqual(c[c.index("--winmaint-guid") + 1], p4)
                self.assertIn("--keep-windows-first", c)
            self.assertEqual(efi_calls("--remove-entry"), [])
            calls.clear()
            rc, out, _ = run(["boot-once", "--esp", str(esp)])
            self.assertEqual((rc, calls), (0, []))
            self.assertIn("already starts first", out)
            self.assertEqual(wm.load_state(state_file)["boot_default"], "windows")

            # Return to LOCachy in Windows put LOCachy first: the next guard run ends the mode.
            replies["ensure"] = wm.EFI_RELEASED
            calls.clear()
            self.assertEqual(run(["boot-guard", "--esp", str(esp)])[0], 0)
            self.assertEqual(efi_calls("--remove-entry"),
                             [[efi_path, "--remove-entry", "--label", wm.WIN_FIRST_LABEL]])
            saved = wm.load_state(state_file)
            self.assertNotIn("boot_default", saved)
            self.assertNotIn("boot_default_boot_id", saved)
            self.assertEqual(status()["boot_default"], "locachy")
            replies.pop("ensure")

            # Switching back from LOCachy: plain ensure-first, the entry deleted, the mode cleared.
            self.assertEqual(run(["boot-default", "windows", "--esp", str(esp)])[0], 0)
            calls.clear()
            self.assertEqual(run(["boot-default", "locachy", "--esp", str(esp)])[0], 0)
            self.assertEqual(calls, [[efi_path, "--ensure-first", "--esp", str(esp), "--winmaint-guid", p4],
                                     [efi_path, "--remove-entry", "--label", wm.WIN_FIRST_LABEL]])
            self.assertNotIn("boot_default", wm.load_state(state_file))
            calls.clear()
            self.assertEqual(run(["heal-boot", "--esp", str(esp)])[0], 0)
            self.assertNotIn("--keep-windows-first", efi_calls("--ensure-first")[0])
            # Every removal names the Windows-first label: LOCachy's own entries are never removed.
            self.assertFalse(any(c[c.index("--label") + 1] != wm.WIN_FIRST_LABEL for c in efi_calls("--remove-entry")))

            # Reboot into Windows now.
            self.assertEqual(run(["boot-default", "windows", "--reboot", "--esp", str(esp)])[0], 0)
            self.assertEqual(reboots, [1])

            # The VM (or another disk operation) holding the lock refuses.
            with wm.winmaint_lock():
                rc, _, err = run(["boot-default", "locachy", "--esp", str(esp)])
            self.assertEqual(rc, 1)
            self.assertIn("lock is busy", err)
        print("PASS boot-default: firmware first then state, status pending/overridden, boot-guard/heal-boot keep "
              "Windows first, boot-once arms nothing, a release from Windows clears the mode, switching back")

    def test_25_windows_return_shortcut_and_guard_scripts(self):
        import re as _re
        import shutil
        ret, guard, cmd = wm.RETURN_PS1, wm.SHUTDOWN_PS1, wm.POSTINSTALL_CMD
        self.assertEqual(wm.WIN_FIRST_LABEL, efi.WINFIRST_LABEL)
        code = [line for line in ret.splitlines() if line.strip() and not line.lstrip().startswith("#")]
        self.assertEqual(code[0], "param([switch]$InstallShortcut)")
        for needle in ("$lines = bcdedit /enum firmware /v",
                       "$fwMgr = '{a5a30fa2-3d06-4e9f-b5f4-a01df9d1fcba}'",
                       "if ($val -ceq 'LOCachy') {",
                       "} elseif ($val -ceq 'LOCachy Maintenance Windows (default)') {",
                       "bcdedit /set '{fwbootmgr}' displayorder $fw.LOCachy /addfirst\n",
                       "foreach ($id in @($fw.WinFirst) + @($fw.WinMaint)) {",
                       "bcdedit /set '{fwbootmgr}' displayorder $id /remove | Out-Null",
                       "Join-Path $env:PUBLIC 'Desktop\\Return to LOCachy.lnk'",
                       "Join-Path $env:ProgramData 'Microsoft\\Windows\\Start Menu\\Programs\\Return to LOCachy.lnk'",
                       "[IO.Directory]::CreateDirectory($parent) | Out-Null",
                       "$link = $shell.CreateShortcut($shortcutPath)",
                       "Start-Process -FilePath $powershell -Verb RunAs",
                       "[Security.Principal.WindowsBuiltInRole]::Administrator",
                       "$guard = Join-Path $PSScriptRoot 'locachy-win-shutdown.ps1'",
                       "$alreadyFirst = ($fw.Order.Count -gt 0 -and $fw.Order[0] -eq $fw.LOCachy -and -not (Test-LOCachyWindowsFirst $fw))",
                       "Write-Host 'LOCachy is already first in the firmware boot order.'",
                       "Write-Host 'LOCachy starts first again.'",
                       "$answer = Read-Host 'Restart now? [Y/n]'",
                       "if ($null -ne $answer -and $answer -match '^\\s*(|y|yes)\\s*$') {",
                       "shutdown.exe /r /t 0"):
            self.assertIn(needle, ret)
        self.assertLess(ret.index("/addfirst"), ret.index("/remove"))  # LOCachy first, then the guard re-armed
        self.assertLess(ret.index("/remove"), ret.index("Restart now?"))
        # The guard: stands down while the (default) entry precedes LOCachy; storage still runs.
        for needle in ("if (-not (Test-LOCachyWindowsFirst $fw)) {",
                       "foreach ($wid in @($fw.WinMaint) + @($fw.WinFirst)) {",
                       "bcdedit /set '{fwbootmgr}' displayorder $wid /remove | Out-Null",
                       "bcdedit /set '{fwbootmgr}' displayorder $fw.LOCachy /addfirst | Out-Null",
                       "if ($i -ge 0 -and ($loc -lt 0 -or $i -lt $loc)) { return $true }"):
            self.assertIn(needle, guard)
        self.assertLess(guard.index("if (-not (Test-LOCachyWindowsFirst"), guard.index("& $storage"))
        self.assertGreater(guard.index("& $storage"), guard.rindex("\n}\n"))

        # Parser must never match localized English field labels (identifier/displayorder/description).
        fn_src = wm.FIRMWARE_PS_FUNCTIONS
        regexes = _re.findall(r"-match\s+'([^']+)'", fn_src)
        self.assertEqual(len(regexes), 7, regexes)
        for rx in regexes:
            for forbidden in ("identifier", "displayorder", "description"):
                self.assertNotIn(forbidden, rx.lower(), rx)

        # Mirror Get-LOCachyFirmware + Test-LOCachyWindowsFirst using the exact regexes extracted from PowerShell.
        rx_blank, rx_sep, rx_id, rx_ord0, rx_ord1, rx_val2, rx_val1 = [_re.compile(r) for r in regexes]

        def parse_fw(text):
            fw = {"Order": [], "LOCachy": None, "WinMaint": [], "WinFirst": []}
            fw_mgr = "{a5a30fa2-3d06-4e9f-b5f4-a01df9d1fcba}"
            current = None
            is_fw = False
            order_state = 0
            for line in text.splitlines():
                if rx_blank.search(line) or rx_sep.search(line):
                    current, is_fw, order_state = None, False, 0
                    continue
                if not current:
                    m = rx_id.search(line)
                    if m:
                        current = m.group(1).lower()
                        is_fw = current in ("{fwbootmgr}", fw_mgr)
                        order_state = 0
                    continue
                if is_fw:
                    if order_state == 0:
                        m = rx_ord0.search(line)
                        if m:
                            fw["Order"].append(m.group(1).lower())
                            order_state = 1
                        continue
                    if order_state == 1:
                        m = rx_ord1.search(line)
                        if m:
                            fw["Order"].append(m.group(1).lower())
                        else:
                            order_state = 2
                    continue
                m = rx_val2.search(line) or rx_val1.search(line)
                if not m:
                    continue
                val = m.group(1)
                if val == "LOCachy":
                    fw["LOCachy"] = current
                elif val == "LOCachy Maintenance Windows":
                    fw["WinMaint"].append(current)
                elif val == "LOCachy Maintenance Windows (default)":
                    fw["WinFirst"].append(current)
            return fw

        def win_first(fw):
            loc = fw["Order"].index(fw["LOCachy"]) if fw["LOCachy"] in fw["Order"] else -1
            for wid in fw["WinFirst"]:
                if wid in fw["Order"]:
                    i = fw["Order"].index(wid)
                    if loc < 0 or i < loc:
                        return True
            return False

        loc_id = "{11111111-2222-3333-4444-555555555501}"
        wf_id = "{11111111-2222-3333-4444-555555555502}"
        wm_id = "{11111111-2222-3333-4444-555555555503}"
        prev_id = "{11111111-2222-3333-4444-555555555504}"
        other_id = "{9dea862c-5cdd-4e70-acc1-f32b344d4795}"

        en_win_first = f"""
Firmware Boot Manager
---------------------
identifier              {{fwbootmgr}}
displayorder            {wf_id.upper()}
                        {loc_id}
                        {prev_id}
bootsequence            {other_id}
timeout                 2

Windows Boot Manager
--------------------
identifier              {other_id}
device                  partition=\\Device\\HarddiskVolume1
path                    \\EFI\\Microsoft\\Boot\\bootmgfw.efi
description             Windows Boot Manager

Firmware Application (101fffff)
-------------------------------
identifier              {loc_id.upper()}
device                  partition=\\Device\\HarddiskVolume1
path                    \\EFI\\LOCachy\\locachy.efi
description             LOCachy

Firmware Application (101fffff)
-------------------------------
identifier              {prev_id}
description             LOCachy (Previous)

Firmware Application (101fffff)
-------------------------------
identifier              {wf_id}
device                  partition=\\Device\\HarddiskVolume4
path                    \\EFI\\Microsoft\\Boot\\bootmgfw.efi
description             LOCachy Maintenance Windows (default)

Firmware Application (101fffff)
-------------------------------
identifier              {wm_id}
description             LOCachy Maintenance Windows
"""
        fw_en = parse_fw(en_win_first)
        self.assertEqual(fw_en["Order"], [wf_id, loc_id, prev_id])
        self.assertEqual(fw_en["LOCachy"], loc_id)
        self.assertEqual(fw_en["WinFirst"], [wf_id])
        self.assertEqual(fw_en["WinMaint"], [wm_id])
        self.assertTrue(win_first(fw_en))

        # Simulated Chinese Windows `bcdedit /enum firmware /v` with canonical {fwbootmgr} GUID.
        zh_win_first = f"""
固件启动管理器
--------------------
标识符                  {{A5A30FA2-3D06-4E9F-B5F4-A01DF9D1FCBA}}
显示顺序                {wf_id}
                        {loc_id}
                        {other_id}
超时                    0

固件应用程序 (101fffff)
-------------------------------
标识符                  {loc_id}
设备                    partition=\\Device\\HarddiskVolume1
路径                    \\EFI\\locachy\\locachy.efi
描述                    LOCachy

固件应用程序 (101fffff)
-------------------------------
标识符                  {wf_id}
描述                    LOCachy Maintenance Windows (default)

固件应用程序 (101fffff)
-------------------------------
标识符                  {wm_id}
描述                    LOCachy Maintenance Windows
"""
        fw_zh = parse_fw(zh_win_first)
        self.assertEqual(fw_zh["Order"], [wf_id, loc_id, other_id])
        self.assertEqual(fw_zh["LOCachy"], loc_id)
        self.assertEqual(fw_zh["WinFirst"], [wf_id])
        self.assertEqual(fw_zh["WinMaint"], [wm_id])
        self.assertTrue(win_first(fw_zh))

        # Chinese Windows after Return to LOCachy (LOCachy first): guard must re-arm (not Windows-first).
        zh_loc_first = zh_win_first.replace(
            f"显示顺序                {wf_id}\n                        {loc_id}",
            f"显示顺序                {loc_id}\n                        {wf_id}",
        )
        self.assertNotEqual(zh_loc_first, zh_win_first)  # the reordered fixture really differs
        fw_zh_back = parse_fw(zh_loc_first)
        self.assertEqual(fw_zh_back["Order"], [loc_id, wf_id, other_id])
        self.assertFalse(win_first(fw_zh_back))

        # Multi-word localized label (e.g. German/French) + single-space separator fallback.
        multi_word = f"""
Start-Manager fuer Firmware
---------------------------
Eindeutiger Bezeichner  {{a5a30fa2-3d06-4e9f-b5f4-a01df9d1fcba}}
Reihenfolge der Anzeige {loc_id}
Zeitlimit               1

Firmwareanwendung (101fffff)
----------------------------
Eindeutiger Bezeichner  {loc_id}
Beschreibung des Eintrags  LOCachy

Firmwareanwendung (101fffff)
----------------------------
Bezeichner {wf_id}
描述 LOCachy Maintenance Windows (default)
"""
        fw_mw = parse_fw(multi_word)
        self.assertEqual(fw_mw["Order"], [loc_id])
        self.assertEqual(fw_mw["LOCachy"], loc_id)
        self.assertEqual(fw_mw["WinFirst"], [wf_id])
        self.assertFalse(win_first(fw_mw))

        # A non-GUID line before displayorder (e.g. timeout) must not abort displayorder parsing.
        timeout_before_order = f"""
Firmware Boot Manager
---------------------
identifier              {{fwbootmgr}}
timeout                 2
displayorder            {wf_id}
                        {loc_id}

Firmware Application (101fffff)
-------------------------------
identifier              {loc_id}
description             LOCachy

Firmware Application (101fffff)
-------------------------------
identifier              {wf_id}
description             LOCachy Maintenance Windows (default)
"""
        fw_tbo = parse_fw(timeout_before_order)
        self.assertEqual(fw_tbo["Order"], [wf_id, loc_id])
        self.assertTrue(win_first(fw_tbo))

        self.assertIn('for %%s in (locachy-win-shutdown locachy-storage locachy-return locachy-register)', cmd)
        self.assertIn(r'copy /Y "%SEED%\%%s.ps1" "%LOCACHY%\%%s.ps1" >nul || exit /b 1', cmd)
        self.assertIn(r'-File "%LOCACHY%\locachy-register.ps1"', cmd)
        self.assertIn("-InstallShortcut", wm.REGISTER_PS1)
        self.assertIn("$gpupdate = Join-Path", wm.REGISTER_PS1)
        self.assertLess(wm.REGISTER_PS1.index("-InstallShortcut"), wm.REGISTER_PS1.index("gpupdate.exe"))
        self.assertLess(wm.REGISTER_PS1.index("-InstallShortcut"), wm.REGISTER_PS1.index("$gpupdate = Join-Path"))
        self.assertIn("Test-Path -LiteralPath $gpupdate", wm.REGISTER_PS1)
        self.assertNotIn("throw 'Could not refresh local computer policy.'", wm.REGISTER_PS1)
        for text in (ret, guard, cmd, wm.REGISTER_PS1, wm.STORAGE_PS1, (SRC / "link/locachy-winmaint").read_text(encoding="utf-8")):
            text.encode("ascii")
        seed = TMP / "r25-seed.img"
        wm.build_seed_image(seed)
        raw = subprocess.run(["mtype", "-i", f"{seed}@@{wm.SEED_PART_OFFSET_BYTES}", "::/locachy-return.ps1"],
                             capture_output=True, check=True).stdout
        self.assertIn(b"\r\n", raw)
        self.assertEqual(raw.decode("ascii").replace("\r\n", "\n"), ret)
        pwsh = shutil.which("pwsh")
        if pwsh:
            for name, text in (("return", ret), ("guard", guard),
                               ("register", wm.REGISTER_PS1), ("storage", wm.STORAGE_PS1)):
                path = TMP / f"r25-{name}.ps1"
                path.write_text(text)
                res = subprocess.run([pwsh, "-NoProfile", "-Command",
                                      "$e = $null; [void][System.Management.Automation.Language.Parser]::ParseFile("
                                      f"'{path}', [ref]$null, [ref]$e); if ($e.Count) {{ $e | % {{ $_.ToString() }}; exit 1 }}"],
                                     capture_output=True, text=True)
                self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
            print("PASS PowerShell parser accepts the Return to LOCachy and guard scripts")
        else:
            print("SKIP PowerShell parse of the Windows scripts (no pwsh on this host)")
        print("PASS static Windows checks: firmware parsing fixtures (English, Chinese, multi-word labels), "
              "Return to LOCachy shortcut and ASCII seed scripts")

    def test_26_driver_seed_image_holds_only_winpedriver(self):
        import shutil
        tree = TMP / "r26-virtio-tree"
        for drv in ("viostor", "NetKVM"):
            for os_dir in ("w11", "w10"):
                # Place the primary file under amd64/<os>/ and hard-link from <drv>/<os>/amd64/,
                # mirroring real virtio-win.iso's deduplicated ISO-9660 shared-extent hard links.
                prim = tree / "amd64" / os_dir
                prim.mkdir(parents=True, exist_ok=True)
                inf_p = prim / f"{drv.lower()}.inf"
                sys_p = prim / f"{drv.lower()}.sys"
                inf_p.write_text(f"; {drv} {os_dir}\n")
                sys_p.write_bytes(b"MZ-test")
                d = tree / drv / os_dir / "amd64"
                d.mkdir(parents=True)
                os.link(inf_p, d / f"{drv.lower()}.inf")
                os.link(sys_p, d / f"{drv.lower()}.sys")
        (tree / "viogpudo/w11/amd64").mkdir(parents=True)
        (tree / "viogpudo/w11/amd64/viogpudo.inf").write_text("not staged\n")
        out_img = TMP / "r26-out" / "drivers.img"
        if not shutil.which("xorriso") or not shutil.which("bsdtar"):
            self.skipTest("needs xorriso and bsdtar")
        iso = TMP / "r26-virtio-win.iso"
        subprocess.run(["xorriso", "-as", "mkisofs", "-quiet", "-r", "-J", "-o", str(iso), str(tree)], check=True)
        # Confirm the test ISO actually encodes hard links (matching real virtio-win.iso)
        tvf = subprocess.run(["bsdtar", "-tvf", str(iso)], capture_output=True, text=True, check=True).stdout
        self.assertIn(" link to ", tvf, "expected Rock Ridge hard links in test virtio-win ISO")
        sources = [iso]

        def mtext(path):
            return subprocess.run(["mtype", "-i", f"{out_img}@@{wm.SEED_PART_OFFSET_BYTES}", path],
                                  capture_output=True, text=True, check=True).stdout

        def listing(path):
            return subprocess.run(["mdir", "-b", "-i", f"{out_img}@@{wm.SEED_PART_OFFSET_BYTES}", path],
                                  capture_output=True, text=True, check=True).stdout.lower()

        for src in sources:
            for os_dir in ("w11", "w10"):
                buf = io.StringIO()
                with contextlib.redirect_stdout(buf):
                    rc = wm.main(["driver-seed", "--virtio-iso", str(src), "--out", str(out_img),
                                  "--virtio-os", os_dir])
                self.assertEqual(rc, 0)
                self.assertEqual(buf.getvalue(), f"{out_img}\n")
                self.assertEqual(out_img.stat().st_size, 16 * 1024 * 1024)
                with open(out_img, "rb") as f:
                    mbr = f.read(512)
                    self.assertEqual(mbr[510:512], b"\x55\xaa")
                    self.assertEqual(mbr[446 + 4], 0x0E)  # FAT16 LBA partition type
                    f.seek(wm.SEED_PART_OFFSET_BYTES)
                    self.assertEqual(f.read(62)[54:62], b"FAT16   ")
                top = [line for line in listing("::/").splitlines() if line.strip()]
                self.assertEqual(len(top), 1, top)
                self.assertIn("$winpedriver$", top[0])
                self.assertEqual(mtext("::/$WinPEDriver$/viostor/viostor.inf"), f"; viostor {os_dir}\n")
                self.assertEqual(mtext("::/$WinPEDriver$/NetKVM/netkvm.inf"), f"; NetKVM {os_dir}\n")
                drivers = listing("::/$WinPEDriver$")
                self.assertIn("viostor", drivers)
                self.assertIn("netkvm", drivers)
                self.assertNotIn("viogpudo", drivers)
        if shutil.which("fsck.fat"):
            part_copy = TMP / "r26-part.fat"
            with open(out_img, "rb") as src_f, open(part_copy, "wb") as dst_f:
                src_f.seek(wm.SEED_PART_OFFSET_BYTES)
                shutil.copyfileobj(src_f, dst_f)
            res = subprocess.run(["fsck.fat", "-n", str(part_copy)], capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        missing = TMP / "r26-missing.img"
        err = io.StringIO()
        with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(wm.main(["driver-seed", "--virtio-iso", str(TMP / "no-such.iso"), "--out", str(missing)]), 1)
        self.assertIn("virtio-win ISO not found", err.getvalue())
        self.assertFalse(missing.exists())
        for not_regular in (tree, Path("/dev/null")):  # a directory, a device
            err = io.StringIO()
            with contextlib.redirect_stderr(err), contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(wm.main(["driver-seed", "--virtio-iso", str(not_regular), "--out", str(missing)]), 1)
            self.assertIn("must be a regular file", err.getvalue())
            self.assertFalse(missing.exists())
        print("PASS driver-seed: FAT16 image with only $WinPEDriver$ viostor and NetKVM (amd64, w11/w10) from a "
              "virtio-win ISO, prints its absolute path; directories and devices refused")

    def test_27_vm_asks_locachy_winiso_only_without_options(self):
        disk_img = self.make_phys_disk("r27.img", size_gib=64, root_gib=8)
        gpt, _triplet = wm.append_tail_triplet_sfdisk(disk_img, 48, is_image=True)
        state_file = TMP / "r27-state.json"
        wm.save_state(wm.state_from_gpt(gpt, disk_img, on_root_disk=False), state_file)
        code = TMP / "r27-code.fd"
        code.write_bytes(b"c")
        vars_tpl = TMP / "r27-vars.fd"
        vars_tpl.write_bytes(b"v")
        win_iso = TMP / "r27-win11.iso"
        win_iso.write_bytes(b"iso")
        own_iso = TMP / "r27-own.iso"
        own_iso.write_bytes(b"iso")
        log = TMP / "r27-winiso.log"

        def stub(name, body):
            path = TMP / name
            path.write_text(f'#!/bin/sh\necho "$*" >> "{log}"\n{body}\n')
            path.chmod(0o755)
            return path

        helper = stub("r27-locachy-winiso",
                      f'[ "$1" = path ] || exit 2\ncase "$2" in\n  windows) echo "{win_iso}"; exit 0 ;;\n'
                      '  virtio-win) exit 3 ;;\nesac\nexit 2')

        def dry(extra, helper_path, installed=None):
            log.unlink(missing_ok=True)
            out = io.StringIO()
            with mock.patch.object(wm, "STATE_FILE", state_file), \
                 mock.patch.object(wm, "LOCK_PATH", TMP / "r27.lock"), \
                 mock.patch.object(wm.locachy_vm, "find_ovmf_pair", return_value=(str(code), str(vars_tpl))), \
                 mock.patch.object(wm.locachy_vm, "qemu_device_names", return_value={"virtio-vga"}), \
                 mock.patch.object(wm.locachy_vm, "choose_netdev", return_value="user"), \
                 mock.patch.object(wm, "winiso_helper_path", return_value=helper_path), \
                 mock.patch.object(wm, "esp_boot_files", return_value={"removed": [], "bootmgfw_present": installed}), \
                 contextlib.redirect_stdout(out):
                self.assertEqual(wm.main(["vm", "--dry-run", "--no-tpm", "--display", "none", *extra]), 0)
            asked = log.read_text().splitlines() if log.exists() else []
            return " ".join(json.loads(out.getvalue())["qemu_argv"]), asked

        argv, asked = dry([], None)  # no locachy-winiso: today's behaviour
        self.assertNotIn("id=cd0", argv)
        self.assertNotIn("id=seed0", argv)
        argv, asked = dry([], helper)
        self.assertEqual(asked, ["path windows", "path virtio-win"])
        self.assertIn(f"file={win_iso},format=raw,media=cdrom,readonly=on,if=none,id=cd0", argv)
        self.assertIn("id=seed0", argv)
        self.assertNotIn("id=cd1", argv)  # exit 3: no virtio-win ISO
        argv, asked = dry(["--iso", str(own_iso)], helper)  # an explicit option wins
        self.assertEqual(asked, ["path virtio-win"])
        self.assertIn(f"file={own_iso},format=raw,media=cdrom", argv)
        argv, asked = dry([], helper, installed=True)  # Windows installed: nothing attached unasked
        self.assertEqual(asked, [])
        self.assertNotIn("id=cd0", argv)

        with mock.patch.object(wm, "winiso_helper_path", return_value=helper):
            self.assertEqual(wm.winiso_path("windows"), str(win_iso))
            self.assertIsNone(wm.winiso_path("virtio-win"))
        for body in ('echo relative.iso; exit 0', f'echo "{TMP}/r27-absent.iso"; exit 0', 'echo broken >&2; exit 1',
                     f'echo "{win_iso}"; echo "{own_iso}"; exit 0'):
            bad = stub("r27-bad-winiso", body)
            err = io.StringIO()
            with mock.patch.object(wm, "winiso_helper_path", return_value=bad), contextlib.redirect_stderr(err):
                self.assertIsNone(wm.winiso_path("windows"))
            self.assertIn("locachy-winiso path windows", err.getvalue())
        print("PASS vm asks locachy-winiso path windows / virtio-win only without --iso / --virtio-iso and before "
              "Windows is installed; exit 3 and unusable answers attach nothing; absent command keeps today's behaviour")

    def test_28_root_disk_record_and_regular_file_iso_paths(self):
        # create --root --disk D where D holds the target root: recorded as this system's root.
        root_disk = self.make_phys_disk("r28-root.img", size_gib=64, root_gib=8)
        gpt0 = wm.parse_gpt_disk(root_disk)
        root_guid = gpt0["partitions"][2]["part_guid"]
        other = self.make_phys_disk("r28-other.img", size_gib=64, root_gib=8)
        target = TMP / "r28-installed"
        state_path = wm.state_path_for_root(target)
        seen = []

        def fake_detect(*, allow_lsblk_fallback=False, mountpoint="/"):
            seen.append(str(mountpoint))
            if str(mountpoint) != str(target):
                raise RuntimeError("no root here")
            return {"disk": str(root_disk), "partn": 3, "part_uuid": root_guid, "is_luks": False,
                    "root_fs_dev": "/dev/mapper/r28", "gpt": gpt0, "part_sectors": gpt0["partitions"][2]["sectors"],
                    "luks_payload_offset_sectors": 32768}

        real_append = wm.append_tail_triplet_sfdisk

        def append_image(disk_path, win_c_gib, **kw):
            return real_append(disk_path, win_c_gib, is_image=True)

        quiet = io.StringIO()
        with mock.patch.object(wm, "is_root", return_value=True), \
             mock.patch.object(wm, "LOCK_PATH", TMP / "r28.lock"), \
             mock.patch.object(wm, "SHRINK_PLAN_FILE", TMP / "r28-no-plan"), \
             mock.patch.object(wm, "live_medium_disks", return_value=set()), \
             mock.patch.object(wm, "detect_root_layout", side_effect=fake_detect), \
             mock.patch.object(wm, "append_tail_triplet_sfdisk", side_effect=append_image), \
             contextlib.redirect_stdout(quiet), contextlib.redirect_stderr(quiet):
            self.assertEqual(wm.main(["create", "--root", str(target), "--disk", str(root_disk), "--size-gib", "48"]), 0)
        self.assertEqual(seen, [str(target)])
        state = wm.load_state(state_path)
        self.assertTrue(state["on_root_disk"])
        self.assertEqual(state["root_part_uuid"], root_guid)
        # reclaim then grows that root partition into the freed space (the case that stayed unallocated).
        res = wm.reclaim_tail_triplet(root_disk, state, is_image=True, grow_root=True)
        self.assertTrue(res["grew_root"])

        # The same call with a disk that holds no root partition of the target stays a secondary disk.
        target2 = TMP / "r28-installed-2"
        with mock.patch.object(wm, "is_root", return_value=True), \
             mock.patch.object(wm, "LOCK_PATH", TMP / "r28b.lock"), \
             mock.patch.object(wm, "SHRINK_PLAN_FILE", TMP / "r28-no-plan-2"), \
             mock.patch.object(wm, "live_medium_disks", return_value=set()), \
             mock.patch.object(wm, "detect_root_layout", side_effect=RuntimeError("not this root")), \
             mock.patch.object(wm, "append_tail_triplet_sfdisk", side_effect=append_image), \
             contextlib.redirect_stdout(quiet), contextlib.redirect_stderr(quiet):
            self.assertEqual(wm.main(["create", "--root", str(target2), "--disk", str(other), "--size-gib", "48"]), 0)
        state2 = wm.load_state(wm.state_path_for_root(target2))
        self.assertFalse(state2["on_root_disk"])
        self.assertEqual(state2["root_part_uuid"], "")

        # --root never shrinks a root partition: a disk without the free tail is refused, nothing armed.
        small_root = self.make_phys_disk("r28-small-root.img", size_gib=20, root_gib=8)
        small_gpt = wm.parse_gpt_disk(small_root)
        target3 = TMP / "r28-installed-3"
        plan = TMP / "r28-plan-3"

        def fake_small(*, allow_lsblk_fallback=False, mountpoint="/"):
            return {"disk": str(small_root), "partn": 3, "part_uuid": small_gpt["partitions"][2]["part_guid"],
                    "is_luks": False, "root_fs_dev": "/dev/mapper/r28s", "gpt": small_gpt,
                    "part_sectors": small_gpt["partitions"][2]["sectors"], "luks_payload_offset_sectors": 32768}

        err = io.StringIO()
        with mock.patch.object(wm, "is_root", return_value=True), \
             mock.patch.object(wm, "LOCK_PATH", TMP / "r28c.lock"), \
             mock.patch.object(wm, "SHRINK_PLAN_FILE", plan), \
             mock.patch.object(wm, "live_medium_disks", return_value=set()), \
             mock.patch.object(wm, "detect_root_layout", side_effect=fake_small), \
             contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
            self.assertEqual(wm.main(["create", "--root", str(target3), "--disk", str(small_root), "--size-gib", "48"]), 1)
        self.assertIn("unallocated tail space", err.getvalue())
        self.assertFalse(plan.exists())
        self.assertFalse(wm.state_path_for_root(target3).exists())

        # ISO paths must be regular files: directories and devices are refused everywhere.
        iso_dir = TMP / "r28-iso-dir"
        iso_dir.mkdir()
        disk_img = self.make_phys_disk("r28-vm.img", size_gib=64, root_gib=8)
        gpt, _t = wm.append_tail_triplet_sfdisk(disk_img, 48, is_image=True)
        state_file = TMP / "r28-vm-state.json"
        wm.save_state(wm.state_from_gpt(gpt, disk_img, on_root_disk=False), state_file)
        code = TMP / "r28-code.fd"
        code.write_bytes(b"c")
        vars_tpl = TMP / "r28-vars.fd"
        vars_tpl.write_bytes(b"v")
        common = dict(STATE_FILE=state_file, LOCK_PATH=TMP / "r28v.lock")
        for extra in (["--iso", str(iso_dir)], ["--iso", "/dev/null"], ["--virtio-iso", str(iso_dir)],
                      ["--virtio-iso", "/dev/null"]):
            err = io.StringIO()
            with contextlib.ExitStack() as stack:
                for name, value in common.items():
                    stack.enter_context(mock.patch.object(wm, name, value))
                stack.enter_context(mock.patch.object(wm.locachy_vm, "find_ovmf_pair",
                                                      return_value=(str(code), str(vars_tpl))))
                stack.enter_context(mock.patch.object(wm.locachy_vm, "qemu_device_names", return_value={"virtio-vga"}))
                stack.enter_context(mock.patch.object(wm, "winiso_helper_path", return_value=None))
                stack.enter_context(mock.patch.object(wm, "esp_boot_files", return_value={"removed": [], "bootmgfw_present": True}))
                stack.enter_context(contextlib.redirect_stdout(io.StringIO()))
                stack.enter_context(contextlib.redirect_stderr(err))
                rc = wm.main(["vm", "--dry-run", "--no-tpm", "--display", "none", *extra])
            self.assertEqual(rc, 1, extra)
            self.assertIn("regular file", err.getvalue(), extra)

        # A locachy-winiso answer naming a directory is refused like any other unusable answer.
        helper = TMP / "r28-winiso"
        helper.write_text(f'#!/bin/sh\necho "{iso_dir}"\nexit 0\n')
        helper.chmod(0o755)
        err = io.StringIO()
        with mock.patch.object(wm, "winiso_helper_path", return_value=helper), contextlib.redirect_stderr(err):
            self.assertIsNone(wm.winiso_path("windows"))
        self.assertIn("locachy-winiso path windows", err.getvalue())
        print("PASS create --root --disk D records the root disk and its root partition when D holds the target root "
              "(reclaim then grows it); --root never shrinks; ISO paths must be regular files")

    def test_29_ext4_measure_fails_closed_unless_resize2fs_reports_a_minimum(self):
        dump = "Block size:               4096\nBlock count:              1000\nFree blocks:              400\n"

        def measure(result):
            def fake_run_cmd(args, **_kw):
                if args[:1] == ["dumpe2fs"]:
                    return types.SimpleNamespace(returncode=0, stdout=dump, stderr="")
                self.assertEqual(args[:2], ["resize2fs", "-P"])
                return result
            with mock.patch.object(wm, "run_cmd", side_effect=fake_run_cmd):
                return wm.measure_ext4_usage("/dev/fixture-root")

        # resize2fs -P fails: refused, never read as a shrink margin from the used blocks.
        with self.assertRaisesRegex(wm.WinMaintError, r"resize2fs -P failed on /dev/fixture-root: .*Bad magic"):
            measure(types.SimpleNamespace(returncode=1, stdout="", stderr="resize2fs: Bad magic number in super-block"))
        # Exit 0 without an estimate: refused, not guessed.
        with self.assertRaisesRegex(wm.WinMaintError, "did not report an estimated minimum"):
            measure(types.SimpleNamespace(returncode=0, stdout="Filesystem is already at its minimum\n", stderr=""))
        # A reported estimate is used, in filesystem blocks.
        self.assertEqual(
            measure(types.SimpleNamespace(returncode=0,
                                          stdout="Estimated minimum size of the filesystem: 200\n", stderr="")),
            (1000 * 4096, 600 * 4096, 200 * 4096))
        print("PASS ext4 measure: a failed resize2fs -P or a missing estimate is an error; a reported estimate is used")

    def test_30_vm_stop_reports_qmp_failures_and_a_monitor_that_still_answers(self):
        import socket as _sock
        import threading

        def qmp_double(replies, path):
            """A QMP monitor double: greeting, qmp_capabilities, then the reply in replies for each command
            name (success otherwise). Returns (command names seen, close)."""
            seen = []
            srv = _sock.socket(_sock.AF_UNIX, _sock.SOCK_STREAM)
            srv.bind(str(path))
            srv.listen(8)
            srv.settimeout(0.1)
            stop = threading.Event()

            def serve(conn):
                try:
                    with conn:
                        conn.sendall(b'{"QMP":{"version":{}}}\n')
                        for line in conn.makefile("r", encoding="utf-8"):
                            name = json.loads(line)["execute"]
                            seen.append(name)
                            reply = {"return": {}} if name == "qmp_capabilities" else replies.get(name, {"return": {}})
                            conn.sendall((json.dumps(reply) + "\n").encode())
                except OSError:
                    pass

            def accept():
                while not stop.is_set():
                    try:
                        conn, _ = srv.accept()
                    except OSError:  # the accept timeout
                        continue
                    conn.settimeout(5)
                    threading.Thread(target=serve, args=(conn,), daemon=True).start()

            thread = threading.Thread(target=accept, daemon=True)
            thread.start()

            def close():
                stop.set()
                thread.join(timeout=5)
                srv.close()
                path.unlink(missing_ok=True)
            return seen, close

        refused = {"error": {"class": "GenericError", "desc": "powerdown refused"}}
        sock = TMP / "r30-qmp.sock"

        # QMP answers system_powerdown with an error: not a clean stop, and no quit is sent after it.
        seen, close = qmp_double({"system_powerdown": refused}, sock)
        err = io.StringIO()
        try:
            with contextlib.redirect_stderr(err):
                rc = wm.main(["vm-stop", "--qmp-sock", str(sock), "--wait", "0.2", "--quit-after"])
        finally:
            close()
        self.assertNotEqual(rc, 0)
        self.assertIn("QMP system_powerdown failed", err.getvalue())
        self.assertNotIn("quit", seen)

        # The same refusal with --powerdown-only is the result.
        seen, close = qmp_double({"system_powerdown": refused}, sock)
        try:
            with contextlib.redirect_stderr(io.StringIO()):
                rc = wm.main(["vm-stop", "--qmp-sock", str(sock), "--powerdown-only"])
        finally:
            close()
        self.assertNotEqual(rc, 0)

        # The monitor still answers after system_powerdown (QEMU has not exited) and no quit is asked for.
        seen, close = qmp_double({}, sock)
        err = io.StringIO()
        try:
            with contextlib.redirect_stderr(err):
                rc = wm.main(["vm-stop", "--qmp-sock", str(sock), "--wait", "0.2"])
        finally:
            close()
        self.assertNotEqual(rc, 0)
        self.assertIn("did not exit within", err.getvalue())
        self.assertEqual(seen, ["qmp_capabilities", "system_powerdown"])

        # quit refused while the monitor still answers: the VM is not known to be stopped.
        seen, close = qmp_double({"quit": refused}, sock)
        err = io.StringIO()
        try:
            with contextlib.redirect_stderr(err):
                rc = wm.main(["vm-stop", "--qmp-sock", str(sock), "--wait", "0.2", "--quit-after"])
        finally:
            close()
        self.assertNotEqual(rc, 0)
        self.assertIn("QMP quit failed", err.getvalue())
        self.assertEqual(seen[-1], "quit")
        print("PASS vm-stop: QMP errors and a monitor that still answers are failures, never a clean stop")

    def vm_paths(self, tag):
        """The attach and VM paths under TMP/tag, patched into wm for one test."""
        base = TMP / tag
        base.mkdir()
        state_dir = base / "state"
        return {
            "STATE_DIR": state_dir, "VM_DIR": state_dir / "vm", "OVMF_VARS_STATE": state_dir / "vm/ovmf-vars.fd",
            "SWTPM_STATE_DIR": state_dir / "vm/swtpm",
            "LEGACY_VM_STATE": (state_dir / "ovmf-vars.fd", state_dir / "swtpm"),
            "RUN_DIR": base / "run/winmaint", "QMP_SOCK": base / "run/winmaint/qmp.sock",
            "ATTACH_DIR": base / "run/attach", "ATTACH_RECORD": base / "run/attach/attach.json",
            "HEAD_IMG": base / "run/attach/gpt-head.img", "TAIL_IMG": base / "run/attach/gpt-tail.img",
            "DM_DEV": base / "dev-mapper-disk", "LOCK_PATH": base / "winmaint.lock",
        }

    @staticmethod
    def vm_ids():
        """The uid and gid the VM runs as here: this user's; when the suite runs as root (whom
        vm-attach refuses as the VM's owner), a real non-root account's: nobody's."""
        if os.geteuid() != 0:
            return os.getuid(), os.getgid()
        nobody = pwd.getpwnam("nobody")
        return nobody.pw_uid, nobody.pw_gid

    def as_vm_uid(self, uid, gid, fn):
        """fn() as uid:gid. This process when it is not root (it already is that user); under root, a
        child that drops to uid:gid first, so the VM really runs as the VM's uid. Returns fn()'s result
        (a list, once it came back from the child); a failure in the child fails the test with its text."""
        if os.geteuid() != 0:
            return fn()
        read_end, write_end = os.pipe()
        pid = os.fork()
        if pid == 0:
            try:
                os.close(read_end)
                os.setgroups([])
                os.setgid(gid)
                os.setuid(uid)
                report = {"result": fn()}
            except BaseException as e:  # reported to the parent, which fails the test with it
                report = {"error": f"{type(e).__name__}: {e}"}
            try:
                with os.fdopen(write_end, "w") as out:
                    json.dump(report, out)
            finally:
                os._exit(0)
        os.close(write_end)
        with os.fdopen(read_end) as inp:
            report = json.loads(inp.read() or "{}")
        code = os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1])
        if "error" in report or "result" not in report or code != 0:
            self.fail(f"as uid {uid}: {report.get('error', 'no result from the process')} (exit {code})")
        return report["result"]

    def test_31_vm_attach_as_root_gives_the_disk_to_the_vm_uid_and_detach_unmaps_it(self):
        disk = self.make_phys_disk("r31.img", size_gib=64, root_gib=8)
        gpt, triplet = wm.append_tail_triplet_sfdisk(disk, 48, is_image=True)
        paths = self.vm_paths("r31")
        state_file = paths["STATE_DIR"] / "state.json"
        paths["STATE_DIR"].mkdir()
        wm.save_state(wm.state_from_gpt(gpt, disk, on_root_disk=False), state_file)
        legacy_vars = paths["STATE_DIR"] / "ovmf-vars.fd"
        legacy_vars.write_bytes(b"old-vars")  # a root VM's UEFI variables: kept, moved to the VM uid
        uid, gid = self.vm_ids()  # as root: the directories really change owner
        calls, opened, owned, sanitized = [], {"n": 0}, [], []

        def fake_run(args, input_data=None, check=True, timeout=120):
            args = [str(a) for a in args]
            calls.append((args, input_data))
            out, rc = "", 0
            if args[:2] == ["losetup", "--find"]:
                out = "/dev/loop%d\n" % (70 + sum(1 for c, _ in calls if c[:2] == ["losetup", "--find"]))
            elif args[:2] == ["dmsetup", "create"]:
                paths["DM_DEV"].write_text("")
            elif args[:2] == ["dmsetup", "remove"]:
                paths["DM_DEV"].unlink()
            elif args[:2] == ["dmsetup", "info"]:
                out = f"{opened['n']}\n"
            elif args[:2] == ["losetup", "--associated"]:
                out = f"/dev/loop7{1 if args[2].endswith('head.img') else 2}: []: ({args[2]})\n"
            elif args[0] == "findmnt":
                rc = 1
            if check and rc:
                raise RuntimeError("fake failure")
            return types.SimpleNamespace(returncode=rc, stdout=out, stderr="")

        def run(argv):
            err = io.StringIO()
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
                return wm.main(argv), err.getvalue()

        with contextlib.ExitStack() as stack:
            for name, value in paths.items():
                stack.enter_context(mock.patch.object(wm, name, value))
            stack.enter_context(mock.patch.object(wm, "STATE_FILE", state_file))
            stack.enter_context(mock.patch.object(wm, "run_cmd", side_effect=fake_run))
            stack.enter_context(mock.patch.object(wm, "own_dm_node", side_effect=lambda u, g: owned.append((u, g))))
            stack.enter_context(mock.patch.object(wm, "esp_boot_files",
                                                  side_effect=lambda dev, *, strip_fallback: sanitized.append((dev, strip_fallback)) or
                                                  {"removed": [], "bootmgfw_present": False}))
            is_root = stack.enter_context(mock.patch.object(wm, "is_root", return_value=False))
            rc, err = run(["vm-attach", "--owner", f"{uid}:{gid}"])
            self.assertEqual((rc, "must run as root" in err), (1, True), err)
            is_root.return_value = True
            rc, err = run(["vm-attach", "--owner", "0:0"])
            self.assertEqual((rc, "never runs as root" in err), (1, True), err)

            with mock.patch.object(wm, "_require_idle_partitions", side_effect=wm.WinMaintError("MSR is in use")):
                rc, err = run(["vm-attach", "--owner", f"{uid}:{gid}"])
            self.assertEqual((rc, "MSR is in use" in err), (1, True), err)
            self.assertFalse(any(c[:2] == ["dmsetup", "create"] for c, _ in calls))
            self.assertFalse(paths["ATTACH_RECORD"].exists())
            calls.clear()

            rc, err = run(["vm-attach", "--owner", f"{uid}:{gid}"])
            self.assertEqual(rc, 0, err)
            table = next(t for c, t in calls if c[:2] == ["dmsetup", "create"])
            esp, msr, c_dev = (wm.partition_child(str(disk), triplet[k]["partn"]) for k in ("esp", "msr", "c"))
            for dev in ("/dev/loop71", esp, msr, c_dev, "/dev/loop72"):
                self.assertIn(f" linear {dev} 0", table)
            # When /dev/loop-control or /dev/mapper/control is missing, vm-attach loads loop/dm_mod first.
            calls.clear()
            owned.clear()
            paths["DM_DEV"].unlink(missing_ok=True)
            real_exists = os.path.exists
            with mock.patch("os.path.exists", side_effect=lambda p: False if str(p) in ("/dev/loop-control", "/dev/mapper/control") else real_exists(p)):
                rc, err = run(["vm-attach", "--owner", f"{uid}:{gid}"])
            self.assertEqual(rc, 0, err)
            modprobes = [c for c, _ in calls if c[:1] == ["modprobe"]]
            self.assertEqual(modprobes, [["modprobe", "loop"], ["modprobe", "dm_mod"]])
            self.assertEqual(owned, [(uid, gid)])
            for d in (paths["VM_DIR"], paths["RUN_DIR"]):
                st = os.lstat(d)
                self.assertEqual((st.st_uid, stat.S_IMODE(st.st_mode)), (uid, 0o700), d)
            self.assertEqual(stat.S_IMODE(os.lstat(paths["STATE_DIR"]).st_mode), 0o711)
            self.assertEqual((paths["VM_DIR"] / "ovmf-vars.fd").read_bytes(), b"old-vars")
            self.assertFalse(legacy_vars.exists())
            record = json.loads(paths["ATTACH_RECORD"].read_text())
            self.assertEqual((record["dm_dev"], record["owner"], record["esp_offset_sectors"]),
                             (str(paths["DM_DEV"]), [uid, gid], wm.HEAD_SECTORS))
            self.assertEqual(stat.S_IMODE(os.lstat(paths["ATTACH_RECORD"]).st_mode), 0o644)

            # While QEMU holds the disk: a second attach, detach and the firmware/ESP commands refuse.
            opened["n"] = 1
            self.assertIn("is running", run(["vm-attach", "--owner", f"{uid}:{gid}"])[1])
            self.assertIn("still runs", run(["vm-detach"])[1])
            for argv in (["boot-once", "--skip-esp-check", "--state-file", str(state_file)],
                         ["boot-default", "windows", "--skip-esp-check", "--state-file", str(state_file)],
                         ["sanitize-esp", "--part", "/dev/null"], ["reclaim"]):
                rc, err = run(argv)
                self.assertEqual((rc, "VM disk is attached" in err), (1, True), (argv, err))
            self.assertEqual(sanitized, [])

            # The VM ended: detach unmaps, frees both loops, removes the images and record, strips the ESP.
            opened["n"] = 0
            calls.clear()
            rc, err = run(["vm-detach"])
            self.assertEqual(rc, 0, err)
            self.assertEqual([c for c, _ in calls if c[0] in ("dmsetup", "losetup") and c[1] != "info"],
                             [["dmsetup", "remove", wm.DM_NAME],
                              ["losetup", "--associated", str(paths["HEAD_IMG"])], ["losetup", "--detach", "/dev/loop71"],
                              ["losetup", "--associated", str(paths["TAIL_IMG"])], ["losetup", "--detach", "/dev/loop72"]])
            self.assertFalse(any(p.exists() for p in (paths["DM_DEV"], paths["HEAD_IMG"], paths["TAIL_IMG"],
                                                      paths["ATTACH_RECORD"])))
            self.assertEqual(sanitized, [(esp, True)])
            self.assertEqual(run(["vm-detach"])[0], 0)  # nothing attached: nothing to do

            # A disk a killed VM left (attached, no holder) is detached by the next attach.
            paths["DM_DEV"].write_text("")
            calls.clear()
            rc, err = run(["vm-attach", "--owner", f"{uid}:{gid}"])
            self.assertEqual(rc, 0, err)
            self.assertIn("left attached by a stopped VM", err)
            kinds = [c[:2] for c, _ in calls if c[0] == "dmsetup" and c[1] != "info"]
            self.assertEqual(kinds, [["dmsetup", "remove"], ["dmsetup", "create"]])
        print(f"PASS vm-attach (root only, never --owner 0): dm-linear of the verified triplet, node and VM/RUN "
              f"dirs to the VM uid ({uid}), old UEFI variables kept; refusals while QEMU holds the disk; vm-detach "
              f"unmaps, frees the loops and strips the ESP fallback; a disk left by a killed VM is detached first")

    def test_32_vm_runs_qemu_swtpm_as_the_vm_uid_with_the_seccomp_sandbox(self):
        disk = self.make_phys_disk("r32.img", size_gib=64, root_gib=8)
        gpt, _triplet = wm.append_tail_triplet_sfdisk(disk, 48, is_image=True)
        paths = self.vm_paths("r32")
        uid, gid = self.vm_ids()  # the VM's uid: nobody under root, this user otherwise
        for d in (paths["VM_DIR"], paths["RUN_DIR"], paths["ATTACH_DIR"]):
            d.mkdir(parents=True, mode=0o700)
        paths["DM_DEV"].write_bytes(b"\0" * 4096)
        code = TMP / "r32-code.fd"
        code.write_bytes(b"c")
        vars_tpl = TMP / "r32-vars.fd"
        vars_tpl.write_bytes(b"template-vars")
        bindir = TMP / "r32-bin"
        bindir.mkdir()
        log = TMP / "r32.log"
        (bindir / "qemu-system-x86_64").write_text(
            "#!/usr/bin/env python3\nimport json, os, sys\n"
            f"open({str(log)!r}, 'a').write(json.dumps(['qemu', os.getuid(), sys.argv[1:]]) + '\\n')\n")
        (bindir / "swtpm").write_text(
            "#!/usr/bin/env python3\nimport json, os, signal, socket, sys, time\n"
            f"open({str(log)!r}, 'a').write(json.dumps(['swtpm', os.getuid(), sys.argv[1:]]) + '\\n')\n"
            "path = sys.argv[sys.argv.index('--ctrl') + 1].split('path=', 1)[1]\n"
            "s = socket.socket(socket.AF_UNIX); s.bind(path); s.listen(1)\n"
            "signal.signal(signal.SIGTERM, lambda *a: sys.exit(0))\nwhile True: time.sleep(1)\n")
        (bindir / "passt").write_text(
            "#!/usr/bin/env python3\nimport json, os, signal, socket, sys, time\n"
            f"open({str(log)!r}, 'a').write(json.dumps(['passt', os.getuid(), sys.argv[1:]]) + '\\n')\n"
            "path = sys.argv[sys.argv.index('--socket') + 1]\n"
            "s = socket.socket(socket.AF_UNIX); s.bind(path); s.listen(1)\n"
            "signal.signal(signal.SIGTERM, lambda *a: sys.exit(0))\n"
            "with open(sys.argv[sys.argv.index('--pid') + 1], 'w') as marker: marker.write(f'{os.getpid()}\\n')\n"
            "while True: time.sleep(1)\n")
        for f in bindir.iterdir():
            f.chmod(0o755)

        if os.geteuid() == 0:
            # The part vm-attach plays for the VM's uid: its state and run directories and the mapped disk are
            # the VM's; the attach record stays root's (0644) in a directory the VM's uid may search.
            closed = [str(d) for d in TMP.parents if not d.stat().st_mode & stat.S_IXOTH]
            if closed:
                self.fail(f"{', '.join(closed)}: not searchable by other users, so uid {uid} cannot reach the "
                          "suite's files; give the scratch parent o+x")
            os.chmod(TMP, 0o711)  # searched, not listed
            for d in (paths["STATE_DIR"].parent, paths["RUN_DIR"].parent, paths["ATTACH_DIR"], bindir):
                d.chmod(0o755)
            paths["STATE_DIR"].chmod(0o711)  # as vm-attach leaves it
            for f in (code, vars_tpl):
                f.chmod(0o644)
            for d in (paths["VM_DIR"], paths["RUN_DIR"], paths["DM_DEV"]):
                os.chown(d, uid, gid)
            paths["DM_DEV"].chmod(0o600)
            log.touch()
            os.chown(log, uid, gid)

        def write_record(present=True):
            if present:
                paths["ATTACH_RECORD"].write_text(json.dumps({
                    "dm_dev": str(paths["DM_DEV"]), "owner": [uid, gid],
                    "esp_offset_sectors": wm.HEAD_SECTORS}))
                paths["ATTACH_RECORD"].chmod(0o644)  # as vm-attach writes it
            else:
                paths["ATTACH_RECORD"].unlink(missing_ok=True)

        def call(argv):
            """wm.main(argv) with its output kept: (status, stderr)."""
            err = io.StringIO()
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
                return wm.main(argv), err.getvalue()

        real_access = os.access

        def access_with_kvm(path, mode):
            if str(path) == "/dev/kvm":
                return True
            return real_access(path, mode)

        with contextlib.ExitStack() as stack:
            for name, value in paths.items():
                stack.enter_context(mock.patch.object(wm, name, value))
            stack.enter_context(mock.patch.object(wm.locachy_vm, "find_ovmf_pair",
                                                  return_value=(str(code), str(vars_tpl))))
            stack.enter_context(mock.patch.object(wm.os, "access", side_effect=access_with_kvm))
            esp_mock = stack.enter_context(
                mock.patch.object(wm, "esp_boot_files", return_value={"removed": [], "bootmgfw_present": True}))
            stack.enter_context(mock.patch.object(wm, "winiso_helper_path", return_value=None))
            stack.enter_context(mock.patch.object(wm.locachy_vm, "choose_netdev", return_value="passt"))
            stack.enter_context(mock.patch.dict(os.environ, {"PATH": f"{bindir}:{os.environ['PATH']}"}))
            stack.enter_context(mock.patch.dict(os.environ, {"LOCACHY_VM_QMP_SOCK": ""}))
            write_record()
            with mock.patch.object(wm, "is_root", return_value=True):
                rc, err = call(["vm", "--display", "none"])
            self.assertEqual((rc, "never runs QEMU as root" in err), (1, True), err)
            if os.geteuid() == 0:
                # The real root is refused as well, the record in place: the refusal is root's, nothing else.
                rc, err = call(["vm", "--display", "none"])
                self.assertEqual((rc, "never runs QEMU as root" in err), (1, True), err)
            # The rest runs as the VM's uid (under root: a child dropped to it, as locachy-app runs vm).
            write_record(present=False)
            rc, err = self.as_vm_uid(uid, gid, lambda: call(["vm", "--display", "none"]))
            self.assertEqual((rc, "not attached" in err), (1, True), err)
            write_record()
            # Uninstalled Windows without any ISO is refused before spawning helpers or QEMU.
            esp_mock.return_value = {"removed": [], "bootmgfw_present": False}
            rc, err = self.as_vm_uid(uid, gid, lambda: call(["vm", "--display", "none"]))
            self.assertEqual((rc, "Windows is not installed yet" in err), (1, True), err)
            self.assertFalse(log.exists() and log.read_text().strip())
            esp_mock.return_value = {"removed": [], "bootmgfw_present": True}
            rc, err = self.as_vm_uid(uid, gid, lambda: call(["vm", "--display", "none"]))
            self.assertEqual(rc, 0, err)
        runs = [json.loads(line) for line in log.read_text().splitlines()]
        self.assertEqual([r[0] for r in runs], ["swtpm", "passt", "qemu"])
        self.assertTrue(all(r[1] == uid != 0 for r in runs), runs)
        self.assertIn(f"dir={paths['SWTPM_STATE_DIR']}", runs[0][2])
        self.assertEqual(runs[1][2], ["-q", "-f", "--socket", f"{paths['RUN_DIR']}/passt.sock",
                                     "--pid", f"{paths['RUN_DIR']}/passt.pid"])
        argv = runs[2][2]
        s = " ".join(argv)
        self.assertEqual(argv[argv.index("-sandbox") + 1],
                         "on,obsolete=deny,elevateprivileges=deny,spawn=deny,resourcecontrol=deny")
        self.assertEqual(argv[argv.index("-netdev") + 1],
                         f"stream,id=net0,server=off,addr.type=unix,addr.path={paths['RUN_DIR']}/passt.sock")
        self.assertIn(f"file={paths['DM_DEV']},format=raw,if=none,id=disk0", s)
        self.assertIn(f"if=pflash,format=raw,unit=1,file={paths['OVMF_VARS_STATE']}", s)
        self.assertIn(f"unix:{paths['QMP_SOCK']},server=on,wait=off", s)  # the default monitor vm-stop finds
        self.assertIn(f"path={paths['RUN_DIR']}/swtpm.sock", s)
        self.assertEqual(paths["OVMF_VARS_STATE"].read_bytes(), b"template-vars")
        self.assertEqual(os.lstat(paths["OVMF_VARS_STATE"]).st_uid, uid)
        self.assertFalse((paths["RUN_DIR"] / "swtpm.sock").exists())
        self.assertFalse((paths["RUN_DIR"] / "passt.sock").exists())
        self.assertFalse((paths["RUN_DIR"] / "passt.pid").exists())
        passt_sibling = wm.build_qemu_argv("/dev/x", "/c", "/v", net="passt",
                                           passt_sock="/run/x/passt.sock", display="none")
        self.assertIn("spawn=deny", passt_sibling[passt_sibling.index("-sandbox") + 1])
        passt_legacy = wm.build_qemu_argv("/dev/x", "/c", "/v", net="passt", display="none")
        self.assertIn("spawn=allow", passt_legacy[passt_legacy.index("-sandbox") + 1])
        print("PASS vm: refuses root, unattached disk, and missing ISO when Windows is not installed; swtpm, sibling "
              "passt and QEMU run as the VM uid on the attached disk, QEMU under -sandbox with spawn=deny, "
              "private UEFI variables copied once, default QMP socket")

    def test_33_config_reads_layered_rc_and_writes_through_locked_transactions(self):
        cfg = wm.locachy_config
        rc_conf = TMP / "r33-rc.conf"
        machines = TMP / "r33-machines"
        machines.mkdir()
        (machines / "r33box.conf").write_text('winmaint_size_gib="64"\n')
        with mock.patch.object(wm, "RC_CONF_PATH", rc_conf), mock.patch.object(cfg, "MACHINES_DIR", str(machines)):
            rc_conf.write_text("")
            self.assertEqual(wm.read_rc_int("winmaint_size_gib", 48, 40, 4096), 48)
            rc_conf.write_text('machine="r33box"\n')
            self.assertEqual(wm.read_rc_int("winmaint_size_gib", 48, 40, 4096), 64)  # the profile's value
            rc_conf.write_text('machine="r33box"\nwinmaint_size_gib="80"\n')
            self.assertEqual(wm.read_rc_int("winmaint_size_gib", 48, 40, 4096), 80)
            rc_conf.write_text('winmaint_size_gib="12"\n')
            with self.assertRaisesRegex(wm.WinMaintError, "winmaint_size_gib=\"12\" is not"):
                wm.read_rc_int("winmaint_size_gib", 48, 40, 4096)
        root = TMP / "r33-root"
        conf = root / "etc/locachy/containers/winmaint.conf"
        self.assertTrue(wm.write_container_conf(root))
        self.assertTrue(Path(str(conf) + ".lock").is_file())  # the lock settings and locachy-app take
        with mock.patch.object(Path, "read_bytes", side_effect=lambda: wm.CONTAINER_CONF_TEXT.encode()):
            conf.write_text(wm.CONTAINER_CONF_TEXT + 'vm_memory="8192"\n')  # written in between
            with self.assertRaisesRegex(wm.WinMaintError, "changed while it was being removed"):
                wm.remove_container_conf(root)
        self.assertTrue(conf.exists())
        self.assertTrue(wm.remove_container_conf(root))
        # The generic VM keys locachy-app runs as root: in a new entry, added to an older one (its
        # other lines kept), never written into someone else's entry or over values already there.
        self.assertTrue(wm.write_container_conf(root))
        values = cfg.read_rc(str(conf))
        self.assertEqual((values["vm_attach"], values["vm_detach"]),
                         ("/usr/local/bin/locachy-winmaint vm-attach", "/usr/local/bin/locachy-winmaint vm-detach"))
        self.assertFalse(wm.write_container_conf(root))
        older = 'vm="1"\nvm_kind="winmaint"\nvm_freeze="qmp"\nnetwork="1"\nvm_memory="8192"\n'
        conf.write_text(older)
        self.assertTrue(wm.write_container_conf(root))
        text = conf.read_text()
        self.assertTrue(text.startswith(older), text)
        self.assertEqual({k: v for k, v in cfg.read_rc(str(conf)).items() if k.startswith("vm_")},
                         {"vm_kind": "winmaint", "vm_freeze": "qmp", "vm_memory": "8192", **wm.CONTAINER_HOOKS})
        conf.write_text('command="/usr/bin/custom"\n')
        self.assertFalse(wm.write_container_conf(root))
        self.assertEqual(conf.read_text(), 'command="/usr/bin/custom"\n')
        state = TMP / "r33-state.json"
        wm.save_state({"schema": 1}, state)
        self.assertTrue(Path(str(state) + ".lock").is_file())
        self.assertEqual(stat.S_IMODE(state.stat().st_mode), 0o600)
        print("PASS rc.conf read through locachy_config over the machine profile (invalid value is an error); "
              "winmaint.conf created and removed under its lock (a version written in between is kept); "
              "state.json through the locked transaction")

    def test_34_firmware_labels_come_from_locachy_efi_and_heal_boot_waits_for_the_lock(self):
        for text in (wm.SHUTDOWN_PS1, wm.RETURN_PS1):
            self.assertNotIn("@@", text)
            for label in (efi.LABEL, efi.WINMAINT_LABEL, efi.WINFIRST_LABEL):
                self.assertIn(f"-ceq '{label}'", text)
        self.assertEqual((wm.WIN_EFI_LABEL, wm.WIN_EFI_LOADER), (efi.WINMAINT_LABEL, efi.WINMAINT_LOADER))
        import time
        lock = TMP / "r34.lock"
        holder = subprocess.Popen([sys.executable, "-c",
                                   "import fcntl, os, sys, time; fd = os.open(sys.argv[1], os.O_RDWR | os.O_CREAT, 0o600); "
                                   "fcntl.flock(fd, fcntl.LOCK_EX); print('LOCKED', flush=True); time.sleep(1.0)",
                                   str(lock)], stdout=subprocess.PIPE, text=True)
        self.assertEqual(holder.stdout.readline().strip(), "LOCKED")
        start = time.monotonic()
        with mock.patch.object(wm, "LOCK_PATH", lock), mock.patch.object(wm, "is_root", return_value=True), \
             mock.patch.object(wm, "STATE_FILE", TMP / "r34-none.json"), \
             mock.patch.object(wm, "run_cmd", return_value=types.SimpleNamespace(returncode=0, stdout="", stderr="")), \
             contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(wm.main(["heal-boot", "--esp", str(TMP)]), 0)
        self.assertGreater(time.monotonic() - start, 0.5)
        holder.wait(timeout=5)
        print("PASS firmware entry descriptions in the Windows scripts are locachy-efi's; heal-boot waits for the "
              "mutation lock before it reads and writes state.json")

    def test_35_mutation_commands_read_state_under_the_lock(self):
        lock = TMP / "r35.lock"

        def absent_state():
            self.assertTrue(wm.is_lock_held(), "state was read before the mutation lock was taken")
            return None

        with mock.patch.object(wm, "LOCK_PATH", lock), \
             mock.patch.object(wm, "is_root", return_value=True), \
             mock.patch.object(wm, "load_state", side_effect=absent_state) as read_state, \
             mock.patch.object(wm, "vm_attached", return_value=False), \
             mock.patch.object(wm, "detach_vm_disk"):
            for argv, expected in ((["vm-attach", "--owner", "1000:1000"], 1),
                                   (["vm-detach"], 0), (["boot-guard"], 0)):
                with self.subTest(argv=argv), contextlib.redirect_stderr(io.StringIO()) as err:
                    read_state.reset_mock()
                    self.assertEqual(wm.main(argv), expected, err.getvalue())
                    read_state.assert_called_once_with()
                    self.assertFalse(wm.is_lock_held())
        print("PASS vm-attach, vm-detach and boot-guard read state under the mutation lock and release it on exit")

    def test_36_luks2_reclaim_defers_root_grow_and_finalize_expands_without_boot_rebuild(self):
        phys = self.make_phys_disk("r36-luks-reclaim.img", size_gib=64, root_gib=8)
        gpt0 = wm.parse_gpt_disk(phys)
        p3 = gpt0["partitions"][2]
        gpt1, _triplet = wm.append_tail_triplet_sfdisk(phys, 48, is_image=True)
        state = wm.state_from_gpt(gpt1, phys, on_root_disk=True, root_part_uuid=p3["part_guid"])
        state_file = TMP / "r36-state.json"
        grow_pending = TMP / "r36-grow.pending"
        stale_status = TMP / "r36-shrink-last.status"
        stale_status.write_text("status=error\nreason=old_failure\n")
        wm.save_state(state, state_file)
        root_info = {"root_fs_dev": "/dev/mapper/locachy-crypt", "disk": str(phys), "partn": 3,
                     "part_uuid": p3["part_guid"], "is_luks": True, "luks_mapper_name": "locachy-crypt"}
        calls = []

        def fake_run(cmd, **kw):
            calls.append(list(cmd))
            if cmd[:2] == ["sfdisk", "--no-reread"]:
                return subprocess.run(cmd, input=kw.get("input_data"), capture_output=True, text=True, check=True)
            if cmd[:2] == ["cryptsetup", "resize"]:
                return types.SimpleNamespace(returncode=1, stdout="", stderr="Nothing to read on input.\n")
            return types.SimpleNamespace(returncode=0, stdout="", stderr="")

        with mock.patch.object(wm, "is_root", return_value=True), \
             mock.patch.object(wm, "LOCK_PATH", TMP / "r36.lock"), \
             mock.patch.object(wm, "STATE_FILE", state_file), \
             mock.patch.object(wm, "GROW_PENDING_FILE", grow_pending), \
             mock.patch.object(wm, "SHRINK_PLAN_FILE", TMP / "r36-no-plan"), \
             mock.patch.object(wm, "SHRINK_STATUS_RUN", TMP / "r36-no-run-status"), \
             mock.patch.object(wm, "SHRINK_STATUS_VAR", stale_status), \
             mock.patch.object(wm, "SYSTEM_ROOT", TMP / "r36-sysroot"), \
             mock.patch.object(wm, "EFI_DIR", TMP / "r36-no-efi"), \
             mock.patch.object(wm, "vm_attached", return_value=False), \
             mock.patch.object(wm, "_settle_partitions"), \
             mock.patch.object(wm, "detect_root_layout", return_value=root_info), \
             mock.patch.object(wm, "run_cmd", side_effect=fake_run):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(wm.main(["reclaim", "--force-no-efi"]), 0)
            self.assertIn("expand automatically on next reboot", out.getvalue())
            self.assertFalse(state_file.exists())
            self.assertTrue(grow_pending.is_file())
            self.assertFalse(any(c[:1] == ["resize2fs"] for c in calls))

            # Next boot: finalize-create expands ext4 online without re-running stale shrink-last.status or locachy-boot.
            calls.clear()
            out2 = io.StringIO()
            with contextlib.redirect_stdout(out2):
                self.assertEqual(wm.main(["finalize-create"]), 0)
            self.assertEqual(calls, [["resize2fs", "/dev/mapper/locachy-crypt"]])
            self.assertFalse(grow_pending.exists())
            self.assertIn("expanded root filesystem", out2.getvalue())
        print("PASS LUKS2 reclaim defers root expansion cleanly and finalize-create expands online on next boot")

    def test_36b_reclaim_resumes_after_gpt_write_and_defers_firmware_until_safe(self):
        phys = self.make_phys_disk("r36b.img", size_gib=64, root_gib=8)
        gpt, triplet = wm.append_tail_triplet_sfdisk(phys, 48, is_image=True)
        state = wm.state_from_gpt(gpt, phys)
        base = TMP / "r36b"
        base.mkdir()
        state_file = base / "state.json"
        wm.save_state(state, state_file)
        calls = []
        busy = True
        interrupted = True
        efi_fail = True

        def fake_run(cmd, **kw):
            calls.append(list(cmd))
            if cmd[0] == "sfdisk":
                self.assertIn("--no-tell-kernel", cmd)
                self.assertEqual(held, {"7:4", "7:5", "7:6"})
                return subprocess.run([str(a) for a in cmd], input=kw.get("input_data"), capture_output=True, text=True, check=True)
            if "--remove-entry" in cmd and efi_fail:
                return subprocess.CompletedProcess(cmd, 1, stdout="", stderr="firmware unavailable")
            return subprocess.CompletedProcess(cmd, 0, stdout="", stderr="")

        def check_busy(nodes):
            if busy:
                raise wm.WinMaintError("MSR is in use")

        def sync(disk, removed, root):
            self.assertEqual(disk, str(phys))
            self.assertEqual(list(removed), list(triplet))
            self.assertFalse(held)
            if interrupted:
                raise wm.WinMaintError("kernel still has the old partition table")

        held = set()

        @contextlib.contextmanager
        def claim(dev, number):
            held.add(number)
            try:
                yield
            finally:
                held.remove(number)

        def block_path(path):
            return str(path) == str(phys)

        with mock.patch.object(wm, "is_root", return_value=True), \
             mock.patch.object(wm, "LOCK_PATH", base / "lock"), \
             mock.patch.object(wm, "STATE_FILE", state_file), \
             mock.patch.object(wm, "VM_DIR", base / "vm"), \
             mock.patch.object(wm, "LEGACY_VM_STATE", ()), \
             mock.patch.object(wm, "GROW_PENDING_FILE", base / "grow.pending"), \
             mock.patch.object(wm, "SHRINK_PLAN_FILE", base / "shrink.plan"), \
             mock.patch.object(wm, "FINALIZE_PENDING_FILE", base / "finalize.pending"), \
             mock.patch.object(wm, "SYSTEM_ROOT", base), \
             mock.patch.object(wm, "EFI_DIR", base), \
             mock.patch.object(wm, "vm_attached", return_value=False), \
             mock.patch.object(wm, "detect_root_layout", return_value={"disk": "/dev/other"}), \
             mock.patch.object(wm, "_is_block_device_path", side_effect=block_path), \
             mock.patch.object(wm, "_whole_disks", return_value=[]), \
             mock.patch.object(wm, "_verify_kernel_partitions_for_attach",
                               return_value={f"7:{n}": f"/dev/fixture{n}" for n in (4, 5, 6)}), \
             mock.patch.object(wm, "_exclusive_partition", side_effect=claim), \
             mock.patch.object(wm, "_reclaim_kernel_nodes", return_value={}), \
             mock.patch.object(wm, "_require_idle_partitions", side_effect=check_busy), \
             mock.patch.object(wm, "_sync_reclaimed_partitions", side_effect=sync), \
             mock.patch.object(wm, "run_cmd", side_effect=fake_run):
            with contextlib.redirect_stderr(io.StringIO()) as err:
                self.assertEqual(wm.main(["reclaim"]), 1)
            self.assertIn("MSR is in use", err.getvalue())
            self.assertEqual(calls, [], "neither GPT nor firmware may change on a busy refusal")
            self.assertTrue(state_file.exists())
            self.assertIsNotNone(wm.find_winmaint_triplet(wm.parse_gpt_disk(phys)))
            busy = False
            with contextlib.redirect_stderr(io.StringIO()) as err:
                self.assertEqual(wm.main(["reclaim"]), 1)
            self.assertIn("old partition table", err.getvalue())
            self.assertTrue(state_file.exists())
            self.assertIsNone(wm.find_winmaint_triplet(wm.parse_gpt_disk(phys)))
            self.assertEqual(len(calls), 1)
            interrupted = False
            with contextlib.redirect_stderr(io.StringIO()) as err:
                self.assertEqual(wm.main(["reclaim"]), 1)
            self.assertIn("firmware unavailable", err.getvalue())
            self.assertTrue(state_file.exists())
            efi_fail = False
            with contextlib.redirect_stdout(io.StringIO()) as out:
                self.assertEqual(wm.main(["reclaim"]), 0)
            self.assertIn("reclaimed partitions", out.getvalue())
            self.assertFalse(state_file.exists())
            self.assertEqual(sum(c[0] == "sfdisk" for c in calls), 1)
        print("PASS reclaim preserves firmware on refusal and retries kernel and EFI cleanup without deleting twice")

    def test_37_finalize_create_ok_and_partx_pending_recovery(self):
        # 1) status=ok: settles partitions, formats ESP/MSR, writes state.json & winmaint.conf,
        # strips fallback, runs locachy-boot, and removes finalize.pending / shrink-plan / run status.
        phys = self.make_phys_disk("r37-ok.img", size_gib=64, root_gib=8)
        gpt0 = wm.parse_gpt_disk(phys)
        p3 = gpt0["partitions"][2]
        gpt1, triplet = wm.append_tail_triplet_sfdisk(phys, 48, is_image=True)
        base = TMP / "r37-ok"
        base.mkdir()
        state_file = base / "state.json"
        plan_file = base / "shrink-plan.conf"
        run_status = base / "run-shrink.status"
        var_status = base / "var-shrink.status"
        fin_pending = base / "finalize.pending"
        sys_root = base / "sysroot"
        boot_stub = base / "locachy-boot"
        boot_stub.write_text("#!/bin/sh\nexit 0\n")
        boot_stub.chmod(0o755)
        plan_file.write_text("version=1\n")
        run_status.write_text(f"status=ok\ntriplet_created=1\ndisk={phys}\n")
        fin_pending.write_text("pending\n")
        root_info = {"root_fs_dev": "/dev/mapper/r37", "disk": str(phys), "partn": 3,
                     "part_uuid": p3["part_guid"], "is_luks": True, "gpt": gpt1,
                     "part_sectors": p3["sectors"], "part_end_lba": p3["end_lba"],
                     "luks_payload_offset_sectors": 32768}
        boot_calls = []
        real_run_cmd = wm.run_cmd

        def fake_run(cmd, **kw):
            if cmd and str(cmd[0]) == str(boot_stub):
                boot_calls.append(list(cmd))
                return types.SimpleNamespace(returncode=0, stdout="", stderr="")
            return real_run_cmd(cmd, **kw)

        with mock.patch.object(wm, "is_root", return_value=True), \
             mock.patch.object(wm, "LOCK_PATH", base / "wm.lock"), \
             mock.patch.object(wm, "STATE_FILE", state_file), \
             mock.patch.object(wm, "SYSTEM_ROOT", sys_root), \
             mock.patch.object(wm, "SHRINK_PLAN_FILE", plan_file), \
             mock.patch.object(wm, "SHRINK_STATUS_RUN", run_status), \
             mock.patch.object(wm, "SHRINK_STATUS_VAR", var_status), \
             mock.patch.object(wm, "FINALIZE_PENDING_FILE", fin_pending), \
             mock.patch.object(wm, "GROW_PENDING_FILE", base / "no-grow.pending"), \
             mock.patch.object(wm, "vm_attached", return_value=False), \
             mock.patch.object(wm, "detect_root_layout", return_value=root_info), \
             mock.patch.object(wm, "_helper_path", return_value=boot_stub), \
             mock.patch.object(wm, "run_cmd", side_effect=fake_run):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                self.assertEqual(wm.main(["finalize-create"]), 0)
        self.assertEqual(boot_calls, [[str(boot_stub)]])
        self.assertTrue(state_file.is_file())
        self.assertTrue((sys_root / wm.CONTAINER_CONF_REL).is_file())
        self.assertFalse(plan_file.exists())
        self.assertFalse(run_status.exists())
        self.assertFalse(fin_pending.exists())
        self.assertEqual(wm.load_state(state_file)["disk"], str(phys))

        # 2) status=partx_pending / triplet_created=1 when kernel partition nodes are NOT visible yet:
        # finalize-create must fail closed AND keep finalize.pending for the next boot.
        base2 = TMP / "r37-partx"
        base2.mkdir()
        state_file2 = base2 / "state.json"
        run_status2 = base2 / "run-shrink.status"
        var_status2 = base2 / "var-shrink.status"
        fin_pending2 = base2 / "finalize.pending"
        sys_root2 = base2 / "sysroot"
        run_status2.write_text("status=partx_pending\nreason=partx_failed_1\ntriplet_created=1\ndisk=/dev/fake0\n")
        var_status2.write_text(run_status2.read_text())
        fin_pending2.write_text("pending\n")
        root_info2 = dict(root_info, disk="/dev/fake0")
        err = io.StringIO()
        with mock.patch.object(wm, "is_root", return_value=True), \
             mock.patch.object(wm, "LOCK_PATH", base2 / "wm.lock"), \
             mock.patch.object(wm, "STATE_FILE", state_file2), \
             mock.patch.object(wm, "SYSTEM_ROOT", sys_root2), \
             mock.patch.object(wm, "SHRINK_PLAN_FILE", base2 / "no-plan"), \
             mock.patch.object(wm, "SHRINK_STATUS_RUN", run_status2), \
             mock.patch.object(wm, "SHRINK_STATUS_VAR", var_status2), \
             mock.patch.object(wm, "FINALIZE_PENDING_FILE", fin_pending2), \
             mock.patch.object(wm, "GROW_PENDING_FILE", base2 / "no-grow.pending"), \
             mock.patch.object(wm, "vm_attached", return_value=False), \
             mock.patch.object(wm, "detect_root_layout", return_value=root_info2), \
             mock.patch.object(wm, "parse_gpt_disk", return_value=gpt1), \
             mock.patch.object(wm, "run_cmd", return_value=types.SimpleNamespace(returncode=1, stdout="", stderr="no device")), \
             mock.patch.object(wm, "_settle_partitions"), \
             mock.patch.object(wm, "_helper_path", return_value=base2 / "no-boot"), \
             contextlib.redirect_stderr(err):
            self.assertEqual(wm.main(["finalize-create"]), 1)
        self.assertIn("not visible yet", err.getvalue())
        self.assertTrue(fin_pending2.is_file())
        self.assertTrue(run_status2.is_file())
        self.assertFalse(state_file2.exists())

        # On the next boot (after reboot, run_status gone, only finalize.pending + var_status remain),
        # nodes exist and finalize-create recovers cleanly and removes finalize.pending.
        run_status2.unlink()
        var_status2.write_text(f"status=partx_pending\nreason=partx_failed_1\ntriplet_created=1\ndisk={phys}\n")
        with mock.patch.object(wm, "is_root", return_value=True), \
             mock.patch.object(wm, "LOCK_PATH", base2 / "wm.lock"), \
             mock.patch.object(wm, "STATE_FILE", state_file2), \
             mock.patch.object(wm, "SYSTEM_ROOT", sys_root2), \
             mock.patch.object(wm, "SHRINK_PLAN_FILE", base2 / "no-plan"), \
             mock.patch.object(wm, "SHRINK_STATUS_RUN", run_status2), \
             mock.patch.object(wm, "SHRINK_STATUS_VAR", var_status2), \
             mock.patch.object(wm, "FINALIZE_PENDING_FILE", fin_pending2), \
             mock.patch.object(wm, "GROW_PENDING_FILE", base2 / "no-grow.pending"), \
             mock.patch.object(wm, "vm_attached", return_value=False), \
             mock.patch.object(wm, "detect_root_layout", return_value=root_info), \
             mock.patch.object(wm, "_settle_partitions"), \
             mock.patch.object(wm, "_helper_path", return_value=base2 / "no-boot"), \
             contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(wm.main(["finalize-create"]), 0)
        self.assertTrue(state_file2.is_file())
        self.assertFalse(fin_pending2.exists())
        print("PASS finalize-create handles status=ok and partx_pending/triplet_created=1, keeping finalize.pending until nodes appear")

    def test_38_create_adopts_existing_triplet_without_wiping_installed_windows(self):
        phys = self.make_phys_disk("r38-adopt.img", size_gib=64, root_gib=8)
        gpt0 = wm.parse_gpt_disk(phys)
        p3 = gpt0["partitions"][2]
        gpt1, triplet = wm.append_tail_triplet_sfdisk(phys, 48, is_image=True)
        wm.format_winmaint_esp_and_msr(phys, triplet)
        offset = triplet["esp"]["start_lba"] * 512
        spec = f"{phys}@@{offset}"
        subprocess.run(["mmd", "-i", spec, "::/EFI", "::/EFI/BOOT", "::/EFI/Microsoft", "::/EFI/Microsoft/Boot"], check=True)
        stub = TMP / "r38-boot.efi"
        stub.write_bytes(b"MZ-win-installed")
        subprocess.run(["mcopy", "-i", spec, str(stub), "::/EFI/Microsoft/Boot/bootmgfw.efi"], check=True)
        subprocess.run(["mcopy", "-i", spec, str(stub), "::/EFI/BOOT/BOOTX64.EFI"], check=True)

        base = TMP / "r38"
        base.mkdir()
        state_file = base / "state.json"
        fin_pending = base / "finalize.pending"
        fin_pending.write_text("pending\n")
        root_info = {"root_fs_dev": "/dev/mapper/r38", "disk": str(phys), "partn": 3,
                     "part_uuid": p3["part_guid"], "is_luks": True, "gpt": gpt1,
                     "part_sectors": p3["sectors"], "part_end_lba": p3["end_lba"],
                     "luks_payload_offset_sectors": 32768}
        formatted = []
        with mock.patch.object(wm, "is_root", return_value=True), \
             mock.patch.object(wm, "LOCK_PATH", base / "wm.lock"), \
             mock.patch.object(wm, "state_path_for_root", return_value=state_file), \
             mock.patch.object(wm, "write_container_conf") as write_conf, \
             mock.patch.object(wm, "SHRINK_PLAN_FILE", base / "no-plan"), \
             mock.patch.object(wm, "SHRINK_STATUS_RUN", base / "no-run"), \
             mock.patch.object(wm, "FINALIZE_PENDING_FILE", fin_pending), \
             mock.patch.object(wm, "GROW_PENDING_FILE", base / "no-grow"), \
             mock.patch.object(wm, "live_medium_disks", return_value=set()), \
             mock.patch.object(wm, "detect_root_layout", return_value=root_info), \
             mock.patch.object(wm, "vm_attached", return_value=False), \
             mock.patch.object(wm, "_settle_partitions"), \
             mock.patch.object(wm, "format_winmaint_esp_and_msr", side_effect=lambda *a, **kw: formatted.append(a)), \
             mock.patch.object(wm, "_helper_path", return_value=base / "no-boot"):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = wm.main(["create", "--size-gib", "48", "--no-boot-rebuild"])
        self.assertEqual(rc, 0)
        self.assertIn("finalized existing tail triplet", out.getvalue())
        self.assertEqual(formatted, [], "must not wipe ESP when bootmgfw.efi is already installed")
        self.assertTrue(state_file.is_file())
        self.assertFalse(fin_pending.exists())
        write_conf.assert_called_once()
        # Fallback BOOTX64.EFI was stripped while bootmgfw.efi remained intact.
        probe = wm.esp_boot_files(phys, offset_bytes=offset, strip_fallback=False)
        self.assertTrue(probe["bootmgfw_present"])
        boot_dir = subprocess.run(["mdir", "-a", "-b", "-i", spec, "::/EFI/BOOT"], capture_output=True, text=True)
        self.assertNotIn("bootx64.efi", boot_dir.stdout.lower())
        print("PASS create adopts an existing unfinalized tail triplet without wiping an installed Windows ESP")

    def test_39_create_still_refuses_unrelated_partition_after_root(self):
        img = TMP / "r39-extra.img"
        with open(img, "wb") as f:
            f.truncate(64 * 1024 * 1024 * 1024)
        subprocess.run(["sfdisk", "-q", str(img)],
                       input="label: gpt\n,512M,U\n,4G,S\n,40G,L\n,18G,L\n", text=True, check=True)
        gpt = wm.parse_gpt_disk(img)
        p3 = gpt["partitions"][2]
        base = TMP / "r39"
        base.mkdir()
        root_info = {"root_fs_dev": "/dev/mapper/r39", "disk": str(img), "partn": 3,
                     "part_uuid": p3["part_guid"], "is_luks": False, "gpt": gpt,
                     "part_sectors": p3["sectors"], "part_end_lba": p3["end_lba"],
                     "luks_payload_offset_sectors": None}
        err = io.StringIO()
        with mock.patch.object(wm, "is_root", return_value=True), \
             mock.patch.object(wm, "LOCK_PATH", base / "wm.lock"), \
             mock.patch.object(wm, "state_path_for_root", return_value=base / "no-state.json"), \
             mock.patch.object(wm, "live_medium_disks", return_value=set()), \
             mock.patch.object(wm, "detect_root_layout", return_value=root_info), \
             contextlib.redirect_stderr(err):
            rc = wm.main(["create", "--size-gib", "48", "--no-boot-rebuild"])
        self.assertEqual(rc, 1)
        self.assertIn("root partition 3 is not the last partition", err.getvalue())
        print("PASS create still refuses when an unrelated partition sits after root")

    def test_40_create_prechecks_mkfs_fat_and_mtools_before_arming_shrink(self):
        base = TMP / "r40"
        base.mkdir()
        plan = base / "shrink-plan.conf"
        real_which = wm.shutil.which
        for missing_tool in ("mkfs.fat", "mdir"):
            err = io.StringIO()
            with mock.patch.object(wm, "is_root", return_value=True), \
                 mock.patch.object(wm, "LOCK_PATH", base / "wm.lock"), \
                 mock.patch.object(wm, "SHRINK_PLAN_FILE", plan), \
                 mock.patch.object(wm, "detect_root_layout", side_effect=AssertionError("must fail before inspecting disk")), \
                 mock.patch.object(wm.shutil, "which", side_effect=lambda t: None if t == missing_tool else real_which(t)), \
                 contextlib.redirect_stderr(err):
                rc = wm.main(["create", "--size-gib", "48"])
            self.assertEqual(rc, 1)
            self.assertIn(missing_tool, err.getvalue())
            self.assertIn("winmaint", err.getvalue())
            self.assertFalse(plan.exists())
        print("PASS create fails closed before touching disk or arming shrink when mkfs.fat or mdir is missing")

    def test_41_status_reports_unfinalized_disk_and_last_shrink_error(self):
        base = TMP / "r41"
        base.mkdir()
        var_status = base / "shrink-last.status"
        var_status.write_text("status=error\nreason=partx_failed_1\n")
        cands = [{"path": "/dev/nvme0n1", "is_root": True, "has_maintenance_windows": True}]
        with mock.patch.object(wm, "STATE_FILE", base / "no-state.json"), \
             mock.patch.object(wm, "SHRINK_PLAN_FILE", base / "no-plan"), \
             mock.patch.object(wm, "SHRINK_STATUS_VAR", var_status), \
             mock.patch.object(wm, "LOCK_PATH", base / "wm.lock"), \
             mock.patch.object(wm, "vm_attached", return_value=False), \
             mock.patch.object(wm, "detect_root_layout", side_effect=RuntimeError("no root")), \
             mock.patch.object(wm, "candidate_disks", return_value=cands):
            out_json = io.StringIO()
            with contextlib.redirect_stdout(out_json):
                self.assertEqual(wm.main(["status", "--json"]), 0)
            info = json.loads(out_json.getvalue())
            self.assertFalse(info["configured"])
            self.assertEqual(info["unfinalized_disk"], "/dev/nvme0n1")
            self.assertEqual(info["last_shrink_error"], "partx_failed_1")

            out_txt = io.StringIO()
            with contextlib.redirect_stdout(out_txt):
                self.assertEqual(wm.main(["status"]), 0)
            self.assertIn("tail partitions present on /dev/nvme0n1", out_txt.getvalue())

        # Without an unfinalized triplet, text status surfaces last_shrink_error.
        with mock.patch.object(wm, "STATE_FILE", base / "no-state.json"), \
             mock.patch.object(wm, "SHRINK_PLAN_FILE", base / "no-plan"), \
             mock.patch.object(wm, "SHRINK_STATUS_VAR", var_status), \
             mock.patch.object(wm, "LOCK_PATH", base / "wm.lock"), \
             mock.patch.object(wm, "vm_attached", return_value=False), \
             mock.patch.object(wm, "detect_root_layout", side_effect=RuntimeError("no root")), \
             mock.patch.object(wm, "candidate_disks", return_value=[]):
            out_txt2 = io.StringIO()
            with contextlib.redirect_stdout(out_txt2):
                self.assertEqual(wm.main(["status"]), 0)
            self.assertIn("last offline shrink failed: partx_failed_1", out_txt2.getvalue())
        print("PASS status --json and text output report unfinalized_disk and last_shrink_error")

    def test_42_status_reports_tools_ready_and_windows_installed(self):
        base = TMP / "r42"
        base.mkdir()
        disk = self.make_phys_disk("r42-disk.img", size_gib=64, root_gib=8)
        gpt, triplet = wm.append_tail_triplet_sfdisk(disk, 48, is_image=True)
        wm.format_winmaint_esp_and_msr(disk, triplet)
        state_file = base / "state.json"
        wm.save_state(wm.state_from_gpt(gpt, disk, on_root_disk=False), state_file)
        esp_img = base / "esp.fat"
        esp_off = triplet["esp"]["start_lba"] * 512
        esp_len = triplet["esp"]["sectors"] * 512
        with open(disk, "rb") as src_f, open(esp_img, "wb") as dst_f:
            src_f.seek(esp_off)
            dst_f.write(src_f.read(esp_len))

        def probe_status(*, attached=False, have_tools=True, have_ovmf=True):
            real_which = wm.shutil.which
            with mock.patch.object(wm, "STATE_FILE", state_file), \
                 mock.patch.object(wm, "SHRINK_PLAN_FILE", base / "no-plan"), \
                 mock.patch.object(wm, "SHRINK_STATUS_VAR", base / "no-status"), \
                 mock.patch.object(wm, "LOCK_PATH", base / "wm.lock"), \
                 mock.patch.object(wm, "vm_attached", return_value=attached), \
                 mock.patch.object(wm, "detect_root_layout", side_effect=RuntimeError("no root")), \
                 mock.patch.object(wm, "candidate_disks", return_value=[]), \
                 mock.patch.object(wm, "triplet_devices", return_value=(str(esp_img), "/dev/null", "/dev/null")), \
                 mock.patch.object(wm.shutil, "which",
                                   side_effect=lambda t: (real_which(t) or f"/usr/bin/{t}") if have_tools else None), \
                 mock.patch.object(wm.locachy_vm, "find_ovmf_pair",
                                   return_value=("/code.fd", "/vars.fd") if have_ovmf else (None, None)):
                out = io.StringIO()
                with contextlib.redirect_stdout(out):
                    self.assertEqual(wm.main(["status", "--json"]), 0)
                return json.loads(out.getvalue())

        info_empty = probe_status(attached=False, have_tools=True, have_ovmf=True)
        self.assertTrue(info_empty["tools_ready"])
        self.assertIs(info_empty["windows_installed"], False)

        # Missing tools or OVMF sets tools_ready to False; attached VM skips ESP probe (windows_installed=None).
        self.assertFalse(probe_status(have_tools=False, have_ovmf=True)["tools_ready"])
        self.assertFalse(probe_status(have_tools=True, have_ovmf=False)["tools_ready"])
        self.assertIsNone(probe_status(attached=True)["windows_installed"])

        # Once bootmgfw.efi is present on the ESP, windows_installed reports True.
        subprocess.run(["mmd", "-i", str(esp_img), "::/EFI", "::/EFI/Microsoft", "::/EFI/Microsoft/Boot"], check=True)
        stub = base / "bootmgfw.efi"
        stub.write_bytes(b"MZ")
        subprocess.run(["mcopy", "-i", str(esp_img), str(stub), "::/EFI/Microsoft/Boot/bootmgfw.efi"], check=True)
        self.assertIs(probe_status()["windows_installed"], True)

        # choose_netdev checks for 'stream' netdev support when passt is on PATH.
        with mock.patch.object(wm.locachy_vm.shutil, "which", return_value="/usr/bin/passt"), \
             mock.patch.object(wm.locachy_vm, "_qemu_help_lines", return_value=["Available netdev backend types:", "stream", "user"]):
            self.assertEqual(wm.locachy_vm.choose_netdev(), "passt")
        with mock.patch.object(wm.locachy_vm.shutil, "which", return_value="/usr/bin/passt"), \
             mock.patch.object(wm.locachy_vm, "_qemu_help_lines", return_value=["Available netdev backend types:", "user"]):
            self.assertEqual(wm.locachy_vm.choose_netdev(), "user")
        print("PASS status --json reports tools_ready and windows_installed (True/False/None); choose_netdev checks stream netdev")

    def test_43_linux_ntfs_return_shortcut_injection(self):
        import errno as _errno
        import shutil
        import struct
        import uuid as _uuid

        # 1. Validate [MS-SHLLINK] binary structure and file(1) recognition.
        lnk = wm.build_windows_return_lnk()
        hdr_size, clsid, flags, attrs, _ct, _at, _wt, fsize, icon_idx, show_cmd, hotkey, r1, r2, r3 = struct.unpack_from(
            "<I16sIIQQQIiIHHII", lnk, 0)
        self.assertEqual(hdr_size, 0x4C)
        self.assertEqual(clsid, bytes.fromhex("0114020000000000c000000000000046"))
        expected_flags = 0x00000001 | 0x00000004 | 0x00000020 | 0x00000040 | 0x00000080 | 0x00000100 | 0x00000200 | 0x00002000 | 0x00004000
        self.assertEqual(flags, expected_flags)
        self.assertEqual((attrs, fsize, icon_idx, show_cmd, hotkey, r1, r2, r3), (0x20, 0, 0, 1, 0, 0, 0, 0))

        pos = 0x4C
        idlist_size = struct.unpack_from("<H", lnk, pos)[0]
        pos += 2
        idlist_end = pos + idlist_size
        items = []
        while pos < idlist_end:
            sz = struct.unpack_from("<H", lnk, pos)[0]
            if sz == 0:
                pos += 2
                break
            items.append(lnk[pos + 2:pos + sz])
            pos += sz
        self.assertEqual(pos, idlist_end)
        self.assertEqual(len(items), 5)
        self.assertEqual(items[0][:2], b"\x1f\x50")
        self.assertEqual(_uuid.UUID(bytes_le=items[0][2:18]), _uuid.UUID("20D04FE0-3AEA-1069-A2D8-08002B30309D"))
        self.assertEqual(items[1][:4], b"\x2fC:\\")
        self.assertEqual(items[2][0], 0x31)
        self.assertEqual(items[2][12:].rstrip(b"\x00"), b"Windows")
        self.assertEqual(items[3][0], 0x31)
        self.assertEqual(items[3][12:].rstrip(b"\x00"), b"System32")
        self.assertEqual(items[4][0], 0x32)
        self.assertEqual(items[4][12:].rstrip(b"\x00"), b"cmd.exe")

        def read_ustr(buf, off):
            n = struct.unpack_from("<H", buf, off)[0]
            off += 2
            return buf[off:off + 2 * n].decode("utf-16le"), off + 2 * n

        desc, pos = read_ustr(lnk, pos)
        args_str, pos = read_ustr(lnk, pos)
        icon_str, pos = read_ustr(lnk, pos)
        self.assertEqual(desc, wm.WINDOWS_RETURN_LNK_DESC)
        self.assertEqual(args_str, wm.WINDOWS_RETURN_LNK_ARGS)
        self.assertEqual(icon_str, wm.WINDOWS_RETURN_LNK_ICON_ENV)

        blocks = {}
        while pos + 4 <= len(lnk):
            bsz = struct.unpack_from("<I", lnk, pos)[0]
            if bsz < 4:
                pos += 4
                break
            sig = struct.unpack_from("<I", lnk, pos + 4)[0]
            ansi = lnk[pos + 8:pos + 268].split(b"\x00", 1)[0].decode("ascii")
            uni = lnk[pos + 268:pos + 788].decode("utf-16le").split("\x00", 1)[0]
            blocks[sig] = (bsz, ansi, uni)
            pos += bsz
        self.assertEqual(pos, len(lnk))
        self.assertEqual(blocks[0xA0000001], (0x314, wm.WINDOWS_RETURN_LNK_TARGET_ENV, wm.WINDOWS_RETURN_LNK_TARGET_ENV))
        self.assertEqual(blocks[0xA0000007], (0x314, wm.WINDOWS_RETURN_LNK_ICON_ENV, wm.WINDOWS_RETURN_LNK_ICON_ENV))

        if shutil.which("file"):
            lnk_path = TMP / "r43-return.lnk"
            lnk_path.write_bytes(lnk)
            magic = subprocess.run(["file", str(lnk_path)], capture_output=True, text=True, check=True).stdout
            for needle in ("MS Windows shortcut", "Item id list present", "RunAsUser",
                           'HasEnvironment "%SystemRoot%\\System32\\cmd.exe"', 'Volume "C:\\"'):
                self.assertIn(needle, magic, magic)

        # 2. Validate [MS-DTYP] self-relative SECURITY_DESCRIPTOR against ntfs3 is_sd_valid rules.
        for is_dir in (False, True):
            sd = wm.build_ntfs_security_descriptor(is_dir=is_dir)
            self.assertEqual(len(sd) % 4, 0)
            rev, sbz1, ctrl, off_own, off_grp, off_sacl, off_dacl = struct.unpack_from("<BBHIIII", sd, 0)
            self.assertEqual((rev, sbz1, ctrl, off_sacl, off_dacl), (1, 0, 0x9004, 0, 20))
            for off in (off_own, off_grp, off_dacl):
                self.assertEqual(off % 4, 0)
                self.assertLess(off, len(sd))
            def read_sid(off):
                srev, cnt = sd[off], sd[off + 1]
                self.assertEqual(srev, 1)
                self.assertLessEqual(cnt, 15)
                auth = int.from_bytes(sd[off + 2:off + 8], "big")
                subs = struct.unpack_from(f"<{cnt}I", sd, off + 8)
                self.assertLessEqual(off + 8 + 4 * cnt, len(sd))
                return (auth, subs)
            self.assertEqual(read_sid(off_own), (5, (32, 544)))   # BUILTIN\Administrators
            self.assertEqual(read_sid(off_grp), (5, (18,)))       # NT AUTHORITY\SYSTEM
            acl_rev, _, acl_sz, ace_cnt, _ = struct.unpack_from("<BBHHH", sd, off_dacl)
            self.assertEqual((acl_rev, ace_cnt), (2, 3))
            self.assertEqual(acl_sz % 4, 0)
            self.assertLessEqual(off_dacl + acl_sz, len(sd))
            apos = off_dacl + 8
            aces = []
            for _ in range(ace_cnt):
                atype, aflags, asz, amask = struct.unpack_from("<BBHI", sd, apos)
                self.assertEqual(atype, 0)
                self.assertEqual(aflags, 0x03 if is_dir else 0x00)
                aces.append((amask, read_sid(apos + 8)))
                apos += asz
            self.assertEqual(apos, off_dacl + acl_sz)
            self.assertEqual(aces, [
                (0x001F01FF, (5, (18,))),
                (0x001F01FF, (5, (32, 544))),
                (0x001200A9, (5, (32, 545))),
            ])

        # 3. Case-insensitive tree injection, in-place case replacement, symlink refusal, and ACL fail-closed.
        base = TMP / "r43"
        win_root = base / "win_c"
        (win_root / "WINDOWS" / "system32").mkdir(parents=True)
        (win_root / "USERS" / "public" / "DESKTOP").mkdir(parents=True)
        (win_root / "programdata" / "Microsoft" / "Windows" / "Start Menu" / "Programs").mkdir(parents=True)
        # Pre-existing differently cased shortcut must be replaced in place (no duplicate by case).
        old_lnk = win_root / "USERS" / "public" / "DESKTOP" / "return to locachy.lnk"
        old_lnk.write_bytes(b"stale")
        seen_sds = {}
        res = wm.inject_windows_return_tree(
            win_root, apply_security=lambda p, sd: seen_sds.__setitem__(Path(p).name, sd))
        self.assertEqual(len(res["scripts"]), 4)
        self.assertEqual(len(res["shortcuts"]), 2)
        self.assertEqual([p.name for p in (win_root / "USERS" / "public" / "DESKTOP").iterdir()],
                         ["return to locachy.lnk"])
        self.assertEqual(old_lnk.read_bytes(), lnk)
        sm_lnk = win_root / "programdata" / "Microsoft" / "Windows" / "Start Menu" / "Programs" / "Return to LOCachy.lnk"
        self.assertEqual(sm_lnk.read_bytes(), lnk)
        ret_ps1 = win_root / "WINDOWS" / "system32" / "LOCachy" / "locachy-return.ps1"
        self.assertEqual(ret_ps1.read_bytes(), wm.RETURN_PS1.replace("\n", "\r\n").encode("ascii"))
        self.assertEqual(seen_sds["LOCachy"], wm.build_ntfs_security_descriptor(is_dir=True))
        # All temp files received the file security descriptor before atomic os.replace.
        self.assertTrue(any(k.startswith(".locachy-") and v == wm.build_ntfs_security_descriptor(is_dir=False)
                            for k, v in seen_sds.items()))

        # Missing Windows\System32 fails closed without creating directories.
        empty_root = base / "empty_c"
        empty_root.mkdir()
        with self.assertRaises(wm.WinMaintError):
            wm.inject_windows_return_tree(empty_root, apply_security=lambda _p, _sd: None)
        self.assertEqual(list(empty_root.iterdir()), [])

        # Symlink directory and symlink target file are both refused.
        sym_root = base / "sym_c"
        (sym_root / "Windows").mkdir(parents=True)
        os.symlink("/tmp", sym_root / "Windows" / "System32")
        with self.assertRaises(wm.WinMaintError):
            wm.inject_windows_return_tree(sym_root, apply_security=lambda _p, _sd: None)
        sym_file_root = base / "sym_file_c"
        (sym_file_root / "Windows" / "System32" / "LOCachy").mkdir(parents=True)
        (sym_file_root / "Users" / "Public" / "Desktop").mkdir(parents=True)
        os.symlink("/etc/passwd", sym_file_root / "Windows" / "System32" / "LOCachy" / "locachy-return.ps1")
        with self.assertRaises(wm.WinMaintError):
            wm.inject_windows_return_tree(sym_file_root, apply_security=lambda _p, _sd: None)

        # Failed xattr write aborts cleanly and leaves no temp file or stale replacement.
        def fail_xattr(_p, _sd):
            raise OSError(_errno.EOPNOTSUPP, "no xattr")
        old_ret_bytes = ret_ps1.read_bytes()
        with self.assertRaises(OSError):
            wm.inject_windows_return_tree(win_root, apply_security=fail_xattr)
        self.assertEqual(ret_ps1.read_bytes(), old_ret_bytes)
        self.assertFalse(any(p.name.startswith(".locachy-") for p in (win_root / "WINDOWS" / "system32" / "LOCachy").iterdir()))

        # 4. Non-block-device and busy-partition refusals in inject_windows_return.
        disk = self.make_phys_disk("r43-disk.img", size_gib=64, root_gib=8)
        gpt, triplet = wm.append_tail_triplet_sfdisk(disk, 48, is_image=True)
        wm.format_winmaint_esp_and_msr(disk, triplet)
        with self.assertRaises(wm.WinMaintError):
            wm.inject_windows_return(str(disk), triplet, (str(disk), str(disk), str(disk)))
        with mock.patch.object(wm, "_is_block_device_path", return_value=True), \
             mock.patch.object(wm, "_verify_kernel_partitions_for_attach",
                               return_value={"259:4": "/dev/nvme0n1p4", "259:5": "/dev/nvme0n1p5", "259:6": "/dev/nvme0n1p6"}), \
             mock.patch.object(wm, "_require_idle_partitions", side_effect=wm.WinMaintError("/dev/nvme0n1p6 is in use")):
            with self.assertRaisesRegex(wm.WinMaintError, "in use"):
                wm.inject_windows_return("/dev/nvme0n1", triplet, ("/dev/nvme0n1p4", "/dev/nvme0n1p5", "/dev/nvme0n1p6"))

        # 5. CLI wiring: boot-default windows / boot-once warn non-fatally on dirty NTFS; inject-return fails hard.
        state_file = base / "state.json"
        wm.save_state(wm.state_from_gpt(gpt, disk, on_root_disk=False), state_file)
        esp = base / "esp"
        (esp / "EFI/locachy").mkdir(parents=True)
        (esp / "EFI/locachy/locachy.efi").write_bytes(b"UKI")
        efi_path = str(base / "fake-efi")
        (base / "fake-efi").write_text("#!/bin/sh\nexit 0\n")
        os.chmod(efi_path, 0o755)
        boot_id = base / "boot_id"
        boot_id.write_text("boot-43\n")

        def run_cli(argv):
            out, err = io.StringIO(), io.StringIO()
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
                rc = wm.main(argv)
            return rc, out.getvalue(), err.getvalue()

        with contextlib.ExitStack() as stack:
            stack.enter_context(mock.patch.object(wm, "LOCK_PATH", base / "wm.lock"))
            stack.enter_context(mock.patch.object(wm, "STATE_FILE", state_file))
            stack.enter_context(mock.patch.object(wm, "BOOT_ID_PATH", boot_id))
            stack.enter_context(mock.patch.object(wm, "efi_helper_path", return_value=Path(efi_path)))
            stack.enter_context(mock.patch.object(wm, "vm_attached", return_value=False))
            stack.enter_context(mock.patch.object(wm, "is_root", return_value=True))
            stack.enter_context(mock.patch.object(wm, "esp_boot_files",
                                                  return_value={"bootmgfw_present": True, "removed": []}))
            stack.enter_context(mock.patch.object(wm, "run_cmd", return_value=subprocess.CompletedProcess([], 0, "", "")))

            # Successful injection on boot-default windows and inject-return.
            injected = []
            def fake_inject(d, t, devs):
                injected.append((str(d), devs[2]))
                return {"scripts": ["Windows/System32/LOCachy/locachy-return.ps1"],
                        "shortcuts": ["Users/Public/Desktop/Return to LOCachy.lnk"]}
            with mock.patch.object(wm, "inject_windows_return", side_effect=fake_inject):
                rc, out, err = run_cli(["boot-default", "windows", "--esp", str(esp), "--state-file", str(state_file)])
                self.assertEqual((rc, err), (0, ""))
                self.assertIn("updated Windows return scripts and shortcuts", out)
                self.assertEqual(len(injected), 1)
                rc, out, err = run_cli(["inject-return", "--state-file", str(state_file)])
                self.assertEqual((rc, err), (0, ""))
                self.assertIn("wrote Windows return scripts and shortcuts", out)
                self.assertEqual(len(injected), 2)

            # Dirty/hibernated NTFS: boot-default windows & boot-once succeed with clear warning; inject-return exits 1.
            wm.save_state(wm.state_from_gpt(gpt, disk, on_root_disk=False), state_file)
            with mock.patch.object(wm, "inject_windows_return",
                                   side_effect=wm.WinMaintError("Volume is dirty; never forced")):
                rc, out, err = run_cli(["boot-once", "--esp", str(esp), "--state-file", str(state_file)])
                self.assertEqual(rc, 0)
                self.assertIn("warning: could not write Return to LOCachy shortcut", err)
                self.assertIn("never forced", err)
                rc, out, err = run_cli(["boot-default", "windows", "--esp", str(esp), "--state-file", str(state_file)])
                self.assertEqual(rc, 0)
                self.assertEqual(wm.load_state(state_file)["boot_default"], "windows")
                self.assertIn("warning: could not write Return to LOCachy shortcut", err)
                rc, out, err = run_cli(["inject-return", "--state-file", str(state_file)])
                self.assertEqual(rc, 1)
                self.assertIn("never forced", err)

            # inject-return refuses non-root and refuses while VM is attached.
            with mock.patch.object(wm, "is_root", return_value=False):
                rc, _, err = run_cli(["inject-return", "--state-file", str(state_file)])
                self.assertEqual(rc, 1)
                self.assertIn("must run as root", err)
            with mock.patch.object(wm, "vm_attached", return_value=True):
                rc, _, err = run_cli(["inject-return", "--state-file", str(state_file)])
                self.assertEqual(rc, 1)
                self.assertIn("attached", err.lower())

        # Verify _with_ntfs_mount never includes 'force' in its mount options.
        winmaint_src = (SRC / "link/locachy-winmaint").read_text(encoding="ascii")
        self.assertIn('"rw,noatime,nosuid,nodev,noexec,uid=0,gid=0"', winmaint_src)
        self.assertNotIn("ntfs3 -o force", winmaint_src)
        self.assertNotIn(",force", winmaint_src)
        print("PASS Linux NTFS injection: MS-SHLLINK .lnk (file(1) verified), MS-DTYP ACL, case-insensitive/symlink/xattr checks, and boot-default/boot-once/inject-return wiring")


suite = unittest.defaultTestLoader.loadTestsFromTestCase(WinmaintTests)
result = unittest.TextTestRunner(verbosity=0).run(suite)
sys.exit(0 if result.wasSuccessful() else 1)
PY

echo "=== [3/7] init.c shrink-plan parser & ESP disambiguation C unit test (gcc + musl-gcc) ==="
python3 -B - "$SRC" "$TMP" <<'PY'
import importlib.machinery
import importlib.util
from pathlib import Path
import subprocess
import sys

SRC = Path(sys.argv[1])
TMP = Path(sys.argv[2])

loader = importlib.machinery.SourceFileLoader("wm", str(SRC / "link/locachy-winmaint"))
spec = importlib.util.spec_from_loader(loader.name, loader)
wm = importlib.util.module_from_spec(spec)
loader.exec_module(wm)

init_src = (SRC / "init/init.c").read_text()

def extract(marker_start, marker_end):
    a = init_src.index(marker_start)
    b = init_src.index(marker_end, a)
    return init_src[a:b]

plan_code = extract("struct winmaint_shrink_plan {", "static int winmaint_step(")
esp_disk_code = extract("static char root_data_dev[64];", "static int switch_root(")
esp_mount_code = extract("/* The ESP at /efi", "/* Keep the kernel's log")

gib = 1024 ** 3
plan_luks = wm.locachy_sys.format_kv(wm.compute_shrink_plan(
    "11223344-5566-7788-99aa-bbccddeeff00", True,
    200 * 1024 * 2048, 199 * gib, 40 * gib, 42 * gib, 48,
))
plan_plain = wm.locachy_sys.format_kv(wm.compute_shrink_plan(
    "aabbccdd-1122-3344-5566-778899001122", False,
    200 * 1024 * 2048, 199 * gib, 40 * gib, 42 * gib, 64,
))

def c_escape(s):
    return '"' + s.replace('\\', '\\\\').replace('"', '\\"').replace('\n', '\\n') + '"'

test_c = f"""
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define MAX_ESP_CANDS 8
#define MS_NOATIME 0
#define MS_NOSUID 0
#define MS_NODEV 0
#define SWAP_FLAG_DISCARD 0
#define F_OK 0

static char swap_dev[64], esp_dev[64];
static char esp_cands[MAX_ESP_CANDS][64];
static int nesp_cands;
static int luks_only;

static void say(const char *fmt, ...) {{ (void)fmt; }}
static int is_mapper(const char *dev, const char *name) {{ (void)dev; (void)name; return 1; }}
static int swapon(const char *path, int flags) {{ (void)path; (void)flags; return 0; }}
static int mock_mkdir(const char *path, mode_t m) {{ (void)path; (void)m; return 0; }}
#define mkdir mock_mkdir

/* Scenario control for ESP disambiguation test. */
static int scenario;
static char mounted_efi_dev[512];

static int has_signature(const char *dev, off_t offset, const char *sig) {{
    if (offset == 82 && strcmp(sig, "FAT32   ") == 0) {{
        return strcmp(dev, "/dev/nvme0n1p4") == 0 || strcmp(dev, "/dev/nvme0n1p1") == 0;
    }}
    if (offset == 71 && strcmp(sig, "LOCACHY_EFI") == 0) {{
        if (scenario == 0) return strcmp(dev, "/dev/nvme0n1p1") == 0;
        return 0; /* scenario 1: neither ESP has LOCACHY_EFI FAT label */
    }}
    return 0;
}}
static int has_label(const char *dev, off_t offset, const char *label) {{
    (void)dev; (void)offset; (void)label; return 0;
}}
static int block_matches(const char *dev, off_t offset, const char *sig, int label) {{
    return label ? has_label(dev, offset, sig) : has_signature(dev, offset, sig);
}}
static int swap_matches(const char *dev, const char *sig) {{ return block_matches(dev, 0, sig, 0); }}
static void each_block_dev(int (*fn)(const char *)) {{
    /* Deliberately enumerate p4 (Windows ESP) BEFORE p1 (LOCachy ESP)! */
    fn("/dev/nvme0n1p4");
    fn("/dev/nvme0n1p1");
}}
static int mock_mount(const char *src, const char *tgt, const char *fs, unsigned long fl, const void *data) {{
    (void)fs; (void)fl; (void)data;
    if (strcmp(tgt, "/efi") == 0) {{
        snprintf(mounted_efi_dev, sizeof mounted_efi_dev, "%s", src);
        return 0;
    }}
    return -1;
}}
static int mock_umount(const char *tgt) {{
    if (strcmp(tgt, "/efi") == 0) mounted_efi_dev[0] = '\\0';
    return 0;
}}
static int mock_access(const char *path, int mode) {{
    (void)mode;
    if (strcmp(mounted_efi_dev, "/dev/nvme0n1p1") == 0) {{
        if (strcmp(path, "/efi/EFI/locachy/locachy.efi") == 0 ||
            strcmp(path, "/efi/EFI/locachy") == 0 ||
            strcmp(path, "/efi/EFI") == 0) return 0;
    }}
    if (strcmp(mounted_efi_dev, "/dev/nvme0n1p4") == 0) {{
        if (strcmp(path, "/efi/EFI") == 0) return 0;
    }}
    return -1;
}}
#define mount mock_mount
#define umount mock_umount
#define access mock_access

{plan_code}
{esp_disk_code}
{esp_mount_code}

int main(void) {{
    struct winmaint_shrink_plan p;
    assert(winmaint_parse_shrink_plan({c_escape(plan_luks)}, &p) == 1);
    assert(p.version == 1 && p.root_luks == 1 && p.win_esp_mib == 128 && p.win_msr_mib == 16 && p.win_c_mib == 48 * 1024);
    assert(strcasecmp(p.root_part_uuid, "11223344-5566-7788-99AA-BBCCDDEEFF00") == 0);

    assert(winmaint_parse_shrink_plan({c_escape(plan_plain)}, &p) == 1);
    assert(p.version == 1 && p.root_luks == 0 && p.win_c_mib == 64 * 1024);

    /* Reject malformed / unsafe plans */
    assert(winmaint_parse_shrink_plan("version=2\\naction=shrink-create\\n", &p) == 0);
    assert(winmaint_parse_shrink_plan("version=1\\naction=other\\nroot_part_uuid=11223344-5566-7788-99aa-bbccddeeff00\\n", &p) == 0);
    assert(winmaint_parse_shrink_plan(
        "version=1\\naction=shrink-create\\nroot_part_uuid=11223344-5566-7788-99aa-bbccddeeff00\\n"
        "root_luks=1\\nfs_target_kib=10485760\\nluks_target_sectors=20971520\\npart_target_sectors=20971520\\n"
        "win_esp_mib=128\\nwin_msr_mib=16\\nwin_c_mib=49152\\n", &p) == 0); /* missing LUKS2 header margin */
    assert(winmaint_parse_shrink_plan(
        "version=1\\naction=shrink-create\\nroot_part_uuid=11223344-5566-7788-99aa-bbccddeeff00\\n"
        "root_luks=0\\nfs_target_kib=10485760\\nluks_target_sectors=0\\npart_target_sectors=20971520\\n"
        "win_esp_mib=128\\nwin_msr_mib=16\\nwin_c_mib=20480\\n", &p) == 0); /* win_c_mib < 40 GiB */

    /* ESP disambiguation: p4 enumerated before p1, with LOCACHY_EFI FAT label */
    scenario = 0;
    mounted_efi_dev[0] = '\\0';
    disks();
    esp_mount();
    assert(strcmp(esp_dev, "/dev/nvme0n1p1") == 0);
    assert(strcmp(mounted_efi_dev, "/dev/nvme0n1p1") == 0);

    /* ESP disambiguation: p4 enumerated before p1, WITHOUT FAT label (probe /efi/EFI/locachy) */
    scenario = 1;
    mounted_efi_dev[0] = '\\0';
    disks();
    esp_mount();
    assert(strcmp(esp_dev, "/dev/nvme0n1p1") == 0);
    assert(strcmp(mounted_efi_dev, "/dev/nvme0n1p1") == 0);

    puts("PASS init.c winmaint_parse_shrink_plan and multi-ESP disambiguation");
    return 0;
}}
"""
c_path = TMP / "test-init-winmaint.c"
c_path.write_text(test_c)
subprocess.run(["gcc", "-O2", "-Wall", "-Wextra", "-Werror", str(c_path), "-o", str(TMP / "test-init-gcc")], check=True)
subprocess.run([str(TMP / "test-init-gcc")], check=True)
subprocess.run(["musl-gcc", "-static", "-O2", "-Wall", "-Wextra", "-Werror", str(c_path), "-o", str(TMP / "test-init-musl")], check=True)
subprocess.run([str(TMP / "test-init-musl")], check=True)
print("PASS init.c unit test compiled and passed with both gcc and musl-gcc -static")
PY

echo "=== [4/7] Full init.c + apps.c musl-gcc -static compilation (zero warnings) ==="
# Process 1 as make.sh links it: the musl build of the base library
# (tools/base-library.sh), every base/*.c.
src=$SRC
. "$SRC/tools/base-library.sh"
base_musl_for_tests "$TMP/base-musl"
# shellcheck disable=SC2086
$BASE_TEST_MUSL_CC -o "$TMP/init-static" "$SRC/init/init.c" "$SRC/init/apps.c" $HOOK_THEME $BASE_TEST_MUSL_LINK
echo "PASS full init binary compiled cleanly with musl-gcc -static -Wall -Wextra -Werror"

echo "=== [5/7] locachy-boot lean vs shrink-armed initramfs check ==="
python3 -B - "$SRC" "$TMP" <<'PY'
from pathlib import Path
import subprocess
import sys

SRC = Path(sys.argv[1])
TMP = Path(sys.argv[2])
boot = (SRC / "link/locachy-boot").read_text()

# Verify shrink tools are gated behind shrink-plan.conf / --winmaint-shrink.
assert "/var/lib/locachy/winmaint/shrink-plan.conf" in boot
assert "--winmaint-shrink" in boot
for tool in ("e2fsck", "resize2fs", "sfdisk", "partx"):
    assert tool in boot

# Simulate initramfs.list generation snippet both with and without shrink plan.
manifest_start = boot.index("manifest() {")
manifest_fn = boot[manifest_start:boot.index("\n}\n", manifest_start) + 3]
start = boot.index("want_winmaint_shrink=0")
end = boot.index("    ldd $bins", start)
snippet = boot[start:end]

def run_probe(plan_exists, arg1=""):
    root = TMP / f"boot-probe-{plan_exists}-{arg1 or 'none'}"
    root.mkdir(parents=True, exist_ok=True)
    plan_file = root / "shrink-plan.conf"
    if plan_exists:
        plan_file.write_text("version=1\n")
    out_list = root / "initramfs.list"
    out_list.write_text("")
    s = snippet.replace("/var/lib/locachy/winmaint/shrink-plan.conf", str(plan_file))
    # Only exercise the want_winmaint_shrink block.
    block_start = s.index("want_winmaint_shrink=0")
    if_start = s.index("if [ \"$want_winmaint_shrink\" = 1 ]; then")
    if_end = s.index("    fi", if_start) + len("    fi")
    prog = (
        "set -eu\n"
        f'work="{root}"\n'
        'bins=""\n'
        + manifest_fn
        + s[block_start:s.index("if [ -x /usr/bin/kmod")]
        + s[if_start:if_end]
        + '\nprintf "BINS=%s\\n" "$bins"\n'
    )
    res = subprocess.run(["sh", "-c", prog, "sh", arg1], capture_output=True, text=True, check=True)
    return out_list.read_text(), res.stdout

lean_list, lean_out = run_probe(False)
assert "e2fsck" not in lean_list and "sfdisk" not in lean_list and lean_out.strip() == "BINS="

armed_list, armed_out = run_probe(True)
for t in ("/sbin/e2fsck", "/sbin/resize2fs", "/sbin/sfdisk", "/sbin/partx"):
    assert t in armed_list, armed_list
assert "/usr/bin/sfdisk" in armed_out

flag_list, _ = run_probe(False, "--winmaint-shrink")
for t in ("/sbin/e2fsck", "/sbin/resize2fs", "/sbin/sfdisk", "/sbin/partx"):
    assert t in flag_list, flag_list
print("PASS locachy-boot keeps normal initramfs lean and packs shrink tools only when armed")
PY

echo "=== [6/7] Existing locachy-efi and locachy-boot test suites ==="
python3 -B "$SRC/tools/test-efi.py" "$TMP"
python3 -B "$SRC/tools/test-boot-kernel.py" "$TMP"
echo "PASS existing test-efi.py and test-boot-kernel.py suites"

echo "=== [7/7] Existing init unlock, storage & hardening unit suites ==="
python3 -B "$SRC/tools/test-init-unlock.py" "$TMP"
python3 -B "$SRC/tools/test-init-storage.py" "$TMP"
python3 -B "$SRC/tools/test-winmaint-hardening.py"
echo "PASS existing test-init-unlock.py, test-init-storage.py, and test-winmaint-hardening.py suites"

echo "ALL WINMAINT TESTS PASSED"
