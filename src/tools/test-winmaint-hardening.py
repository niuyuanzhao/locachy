#!/usr/bin/env python3
"""Adversarial unit tests for locachy-winmaint GPT/state validation and mtools hardening."""
import copy
import importlib.machinery
import importlib.util
import os
from pathlib import Path
import stat
import struct
import sys
import tempfile
import unittest
from unittest import mock
import uuid
import zlib

sys.dont_write_bytecode = True
SRC = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SRC / "link"))
_loader = importlib.machinery.SourceFileLoader("locachy_winmaint_sec", str(SRC / "link/locachy-winmaint"))
_spec = importlib.util.spec_from_loader(_loader.name, _loader)
wm = importlib.util.module_from_spec(_spec)
_loader.exec_module(wm)


def _write_gpt_image(path: Path, *, total_sectors: int = 20480, entries: list[tuple] = (),
                     first_lba: int = 34, last_lba: int | None = None) -> str:
    disk_guid = uuid.uuid4()
    last = (total_sectors - 34) if last_lba is None else last_lba
    img = bytearray(total_sectors * wm.SECTOR_SIZE)
    table = bytearray(128 * 128)
    for idx, (type_guid, part_guid, start_lba, end_lba, name) in enumerate(entries):
        off = idx * 128
        struct.pack_into(
            "<16s16sQQQ", table, off,
            uuid.UUID(type_guid).bytes_le, uuid.UUID(part_guid).bytes_le,
            start_lba, end_lba, 0,
        )
        table[off + 56:off + 128] = name.encode("utf-16le")[:72].ljust(72, b"\x00")
    entries_crc = zlib.crc32(table) & 0xFFFFFFFF
    hdr = bytearray(wm.SECTOR_SIZE)
    struct.pack_into(
        "<8sIIIIQQQQ16sQIII", hdr, 0,
        b"EFI PART", 0x00010000, 92, 0, 0,
        1, total_sectors - 1, first_lba, last,
        disk_guid.bytes_le, 2, 128, 128, entries_crc,
    )
    struct.pack_into("<I", hdr, 16, zlib.crc32(hdr[:92]) & 0xFFFFFFFF)
    img[wm.SECTOR_SIZE:2 * wm.SECTOR_SIZE] = hdr
    img[2 * wm.SECTOR_SIZE:2 * wm.SECTOR_SIZE + len(table)] = table
    path.write_bytes(img)
    return str(disk_guid).lower()


class WinMaintHardeningTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="winmaint-sec-")
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)

    def _triplet_entries(self):
        t_esp = wm.WINMAINT_PARTITIONS["LOCACHY_WIN_ESP"][1]
        t_msr = wm.WINMAINT_PARTITIONS["LOCACHY_WIN_MSR"][1]
        t_c = wm.WINMAINT_PARTITIONS["LOCACHY_WIN_C"][1]
        return [
            (t_esp, str(uuid.uuid4()), 2048, 4095, "LOCACHY_WIN_ESP"),
            (t_msr, str(uuid.uuid4()), 4096, 6143, "LOCACHY_WIN_MSR"),
            (t_c, str(uuid.uuid4()), 6144, 16383, "LOCACHY_WIN_C"),
        ]

    def test_verify_state_against_gpt_rejects_start_lba_and_sector_tampering(self):
        img = self.root / "disk.img"
        _write_gpt_image(img, entries=self._triplet_entries())
        gpt = wm.parse_gpt_disk(img)
        state = wm.state_from_gpt(gpt, img)
        wm.verify_state_against_gpt(state, gpt)

        for field in ("start_lba", "sectors", "partn"):
            tampered = copy.deepcopy(gpt)
            tampered["partitions"][0][field] += 1
            with self.subTest(field=field), self.assertRaisesRegex(RuntimeError, "mismatch"):
                wm.verify_state_against_gpt(state, tampered)

    def test_parse_gpt_disk_rejects_out_of_bounds_and_overlapping_partitions(self):
        t_c = wm.WINMAINT_PARTITIONS["LOCACHY_WIN_C"][1]
        oob = self.root / "oob.img"
        _write_gpt_image(oob, entries=[(t_c, str(uuid.uuid4()), 10, 100, "LOCACHY_WIN_C")])
        with self.assertRaisesRegex(RuntimeError, "outside usable GPT bounds"):
            wm.parse_gpt_disk(oob)

        overlap = self.root / "overlap.img"
        _write_gpt_image(overlap, entries=[
            (t_c, str(uuid.uuid4()), 2048, 4095, "P1"),
            (t_c, str(uuid.uuid4()), 4000, 6000, "P2"),
        ])
        with self.assertRaisesRegex(RuntimeError, "overlapping GPT partitions"):
            wm.parse_gpt_disk(overlap)

    def test_find_winmaint_triplet_rejects_duplicate_triplet_names(self):
        img = self.root / "dup.img"
        entries = self._triplet_entries()
        t_c = wm.WINMAINT_PARTITIONS["LOCACHY_WIN_C"][1]
        entries.append((t_c, str(uuid.uuid4()), 16384, 18431, "LOCACHY_WIN_C"))
        _write_gpt_image(img, entries=entries)
        gpt = wm.parse_gpt_disk(img)
        with self.assertRaisesRegex(RuntimeError, "duplicate Maintenance Windows GPT partition label"):
            wm.find_winmaint_triplet(gpt)

    def test_busy_partition_stops_adoption_before_any_write(self):
        disk = self.root / "disk.img"
        _write_gpt_image(disk, entries=self._triplet_entries())
        gpt = wm.parse_gpt_disk(disk)
        triplet = wm.find_winmaint_triplet(gpt)
        devices = [self.root / name for name in ("esp", "msr", "data")]
        nodes = {f"7:{i}": str(p) for i, p in enumerate(devices, 1)}
        sys_block = self.root / "sys"
        for num in nodes:
            (sys_block / num / "holders").mkdir(parents=True)
        ns_mount = self.root / "mountinfo"
        ns_mount.write_text("35 23 7:1 / /mnt/private rw - vfat /dev/alias rw\n")
        swap_alias = self.root / "swap alias"
        dev_stat = mock.Mock(st_mode=stat.S_IFBLK, st_rdev=os.makedev(7, 2))
        real_stat = os.stat
        real_read = Path.read_text
        real_mounts = wm.locachy_sys.mountinfo_entries
        swap_active = False

        def swaps(path, *args, **kwargs):
            if path == Path("/proc/swaps"):
                return "Filename Type Size Used Priority\n" + (
                    str(swap_alias).replace(" ", r"\040") + " partition 1024 0 -2\n" if swap_active else "")
            return real_read(path, *args, **kwargs)

        def stat_alias(path, *args, **kw):
            if path == str(swap_alias):
                return dev_stat
            return real_stat(path, *args, **kw)

        holder = sys_block / "7:3" / "holders" / "dm-3"
        with mock.patch.object(wm, "_verify_kernel_partitions_for_attach", return_value=nodes), \
             mock.patch.object(wm.locachy_storage, "SYS_DEV_BLOCK", sys_block), \
             mock.patch.object(wm, "vm_attached", return_value=False), \
             mock.patch.object(wm, "_settle_partitions"), \
             mock.patch.object(wm.os, "stat", side_effect=stat_alias), \
             mock.patch.object(Path, "read_text", swaps), \
             mock.patch.object(wm.locachy_sys, "mountinfo_entries", side_effect=lambda p: real_mounts(ns_mount)), \
             mock.patch.object(wm, "run_cmd") as command, mock.patch.object(wm, "save_state") as saved:
            for reason in ("mounted at /mnt/private", "active swap", "held by dm-3"):
                with self.subTest(reason=reason), self.assertRaisesRegex(wm.WinMaintError, reason):
                    wm._finalize_triplet(str(disk), gpt, triplet, None, root_arg=self.root,
                                         state_path=self.root / "state.json", check_existing_esp=True)
                ns_mount.write_text("")
                swap_active = reason.startswith("mounted")
                if reason == "active swap":
                    holder.touch()
            command.assert_not_called()
            saved.assert_not_called()

    def test_reclaim_retry_refuses_reused_slots_and_false_tails(self):
        disk = self.root / "disk.img"
        entries = self._triplet_entries()
        _write_gpt_image(disk, entries=entries)
        gpt = wm.parse_gpt_disk(disk)
        state = wm.state_from_gpt(gpt, disk)
        remaining = dict(gpt, partitions=[])
        basic_type = entries[-1][0]
        other = dict(partn=1, type_guid=basic_type, part_guid=str(uuid.uuid4()),
                     name="DATA", start_lba=1024, end_lba=2047, sectors=1024)
        for parts, error in (([other], "slot, GUID or label"),
                             ([dict(other, partn=4, start_lba=15000, end_lba=17000)], "not at the tail"),
                             (gpt["partitions"][:-1], "slot, GUID or label")):
            with self.subTest(parts=parts), mock.patch.object(wm, "parse_gpt_disk", return_value=dict(remaining, partitions=parts)), \
                 mock.patch.object(wm, "run_cmd") as cmd, self.assertRaisesRegex(wm.WinMaintError, error):
                wm.reclaim_tail_triplet(disk, state, is_image=True)
            cmd.assert_not_called()
        with mock.patch.object(wm, "parse_gpt_disk", return_value=dict(remaining, disk_guid=str(uuid.uuid4()))), \
             self.assertRaisesRegex(RuntimeError, "Disk GUID mismatch"):
            wm.reclaim_tail_triplet(disk, state, is_image=True)

    def test_reclaim_kernel_checks_deletion_and_exact_root_size(self):
        disk = "/dev/testdisk"
        stale = self.root / "testdisk4"
        root = self.root / "testdisk3"
        for node, start, size in ((stale, 2048, 1024), (root, 512, 1536)):
            node.mkdir()
            (node / "start").write_text(str(start))
            (node / "size").write_text(str(size))
        old = {"esp": dict(partn=4, start_lba=2048, sectors=1024)}
        grown = dict(partn=3, start_lba=512, sectors=2560)
        nodes = {3: root, 4: stale}
        with mock.patch.object(wm, "_reclaim_kernel_nodes", return_value=nodes), mock.patch.object(wm, "run_cmd") as cmd:
            with self.assertRaisesRegex(wm.WinMaintError, "partition 4 was not removed.*reclaim again"):
                wm._sync_reclaimed_partitions(disk, old, grown)
            cmd.assert_called_once_with(["partx", "--delete", "--nr", "4", disk])
            del nodes[4]  # the deletion is already reflected in the kernel on the next attempt
            cmd.reset_mock()
            with self.assertRaisesRegex(wm.WinMaintError, "partition 3 did not reach the new size.*reclaim again"):
                wm._sync_reclaimed_partitions(disk, old, grown)
            cmd.assert_called_once_with(["partx", "--update", "--nr", "3", disk])
            cmd.reset_mock()
            (root / "size").write_text("2560")
            wm._sync_reclaimed_partitions(disk, old, grown)
            cmd.assert_not_called()

    def test_esp_boot_files_rejects_unsafe_part_spec(self):
        for bad in ("-evil", "/dev/sda1@@0", ""):
            with self.subTest(bad=bad), self.assertRaises(wm.WinMaintError):
                wm.esp_boot_files(bad)


if __name__ == "__main__":
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(WinMaintHardeningTests)
    res = unittest.TextTestRunner(verbosity=2).run(suite)
    print(f"{'PASS' if res.wasSuccessful() else 'FAIL'} winmaint hardening unit tests: {res.testsRun}")
    raise SystemExit(0 if res.wasSuccessful() else 1)
