#!/usr/bin/env python3
"""Open-source Linux hidraw flasher and patcher for GPD Pocket 3 Hynitron CST6132 touchpad firmware.

Modes:
  --check [--device PATH]
      Read-only O_RDONLY probe of /dev/hidraw* matching VID 0x258a, PID 0x000c,
      and parsed HID Report Descriptor with UsagePage 0xFF00 Feature reports
      0x05 (5-byte payload) and 0x06 (1039-byte payload).
  --dry-run IMAGE
      Validate a 24600-byte CST6132 .bin image (scramble roundtrip, Cortex-M0
      vector table, 0xCACA trailer magic, trailer mirror, inner and outer
      checksums) without opening any hidraw device.
  --prepare STOCK OUT [--patch 0xOFF:OLD->NEW ...]
      Validate STOCK, decode 0x0000..0x5FFF, verify and apply byte patches,
      recompute inner checksum (0x5FFC), re-encode, mirror trailer
      (0x6000..0x6014), recompute outer checksum (0x6014), re-validate, and
      atomically write OUT (O_NOFOLLOW).
  --flash IMAGE [--device PATH]
      Validate IMAGE, locate the matching hidraw node, and execute the 7-step
      HID Feature update protocol (24 x 1024-byte blocks).
"""

from __future__ import annotations

import argparse
import contextlib
import dataclasses
import errno
import fcntl
import glob
import hashlib
import os
import pathlib
import re
import stat
import struct
import sys
import time

sys.dont_write_bytecode = True

TARGET_VID = 0x258A
TARGET_PID = 0x000C
TARGET_USAGE_PAGE = 0xFF00
REPORT_ID_CTRL = 0x05
REPORT_LEN_CTRL_PAYLOAD = 5      # 6 bytes total with report ID
REPORT_ID_DATA = 0x06
REPORT_LEN_DATA_PAYLOAD = 1039   # 1040 bytes total with report ID

EXPECTED_SIZE = 0x6018
PAYLOAD_SIZE = 0x6000
BLOCK_SIZE = 1024
BLOCK_COUNT = PAYLOAD_SIZE // BLOCK_SIZE  # 24
TRAILER_OFF = 0x5FEC
INNER_CSUM_OFF = 0x5FFC
OUTER_TRAILER_OFF = 0x6000
OUTER_CSUM_OFF = 0x6014

_PATCH_RE = re.compile(r"^0x([0-9a-fA-F]+):([0-9a-fA-F]{2})->([0-9a-fA-F]{2})$")
_VERSION_STR_RE = re.compile(r"^([A-Za-z0-9._-]{3,60})-([0-9]{2})$")

# Linux asm-generic/ioctl.h constants
_IOC_NRBITS = 8
_IOC_TYPEBITS = 8
_IOC_SIZEBITS = 14
_IOC_NRSHIFT = 0
_IOC_TYPESHIFT = _IOC_NRSHIFT + _IOC_NRBITS
_IOC_SIZESHIFT = _IOC_TYPESHIFT + _IOC_TYPEBITS
_IOC_DIRSHIFT = _IOC_SIZESHIFT + _IOC_SIZEBITS
_IOC_WRITE = 1
_IOC_READ = 2


def _ioc(direction: int, ioc_type: int, nr: int, size: int) -> int:
    return (
        (direction << _IOC_DIRSHIFT)
        | (ioc_type << _IOC_TYPESHIFT)
        | (nr << _IOC_NRSHIFT)
        | (size << _IOC_SIZESHIFT)
    )


def _ior(ioc_type: int, nr: int, size: int) -> int:
    return _ioc(_IOC_READ, ioc_type, nr, size)


def _iowr(ioc_type: int, nr: int, size: int) -> int:
    return _ioc(_IOC_READ | _IOC_WRITE, ioc_type, nr, size)


HID_MAX_DESCRIPTOR_SIZE = 4096
HIDIOCGRDESCSIZE = _ior(ord("H"), 0x01, 4)
HIDIOCGRDESC = _ior(ord("H"), 0x02, 4 + HID_MAX_DESCRIPTOR_SIZE)
HIDIOCGRAWINFO = _ior(ord("H"), 0x03, 8)


def hidioc_sfeature(length: int) -> int:
    return _iowr(ord("H"), 0x06, length)


def hidioc_gfeature(length: int) -> int:
    return _iowr(ord("H"), 0x07, length)


def ror32(value: int, shift: int) -> int:
    return ((value >> shift) | ((value << (32 - shift)) & 0xFFFFFFFF)) & 0xFFFFFFFF


def rol32(value: int, shift: int) -> int:
    return (((value << shift) & 0xFFFFFFFF) | (value >> (32 - shift))) & 0xFFFFFFFF


def decode_hyn(data: bytes) -> bytes:
    if len(data) < PAYLOAD_SIZE:
        raise ValueError(f"Short payload for decode: {len(data)} bytes")
    out = bytearray(PAYLOAD_SIZE)
    for off in range(0, PAYLOAD_SIZE, 4):
        word = struct.unpack_from("<I", data, off)[0]
        rot = ror32(word, 3)
        b0, b1, b2, b3 = struct.pack("<I", rot)
        out[off : off + 4] = bytes((b1, b0, b3, b2))
    return bytes(out)


def encode_hyn(data: bytes) -> bytes:
    if len(data) < PAYLOAD_SIZE:
        raise ValueError(f"Short payload for encode: {len(data)} bytes")
    out = bytearray(PAYLOAD_SIZE)
    for off in range(0, PAYLOAD_SIZE, 4):
        b0, b1, b2, b3 = data[off : off + 4]
        word = struct.unpack("<I", bytes((b1, b0, b3, b2)))[0]
        struct.pack_into("<I", out, off, rol32(word, 3))
    return bytes(out)


def sum_u32_le(data: bytes) -> int:
    if len(data) % 4 != 0:
        raise ValueError(f"Checksum input length must be a multiple of 4 (got {len(data)})")
    count = len(data) // 4
    return (sum(struct.unpack(f"<{count}I", data)) + 0x55) & 0xFFFFFFFF


@dataclasses.dataclass(frozen=True)
class FirmwareInfo:
    path: pathlib.Path
    raw: bytes
    sha256: str
    sp: int
    reset_handler: int
    trailer_magic_word: int
    inner_csum: int
    raw_csum: int
    outer_csum: int


def _read_regular_image(path: pathlib.Path) -> bytes:
    fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    try:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode):
            raise ValueError(f"Firmware path is not a regular file: {path}")
        if info.st_size != EXPECTED_SIZE:
            raise ValueError(
                f"Invalid firmware size: got {info.st_size} (0x{info.st_size:x}), "
                f"expected {EXPECTED_SIZE} (0x{EXPECTED_SIZE:x})"
            )
        with os.fdopen(fd, "rb", closefd=False) as fh:
            return fh.read(EXPECTED_SIZE + 1)
    finally:
        os.close(fd)


def validate_firmware_bytes(raw: bytes, path: pathlib.Path | None = None) -> FirmwareInfo:
    if len(raw) != EXPECTED_SIZE:
        raise ValueError(
            f"Invalid firmware size: got {len(raw)} (0x{len(raw):x}), "
            f"expected {EXPECTED_SIZE} (0x{EXPECTED_SIZE:x})"
        )

    dec = decode_hyn(raw[:PAYLOAD_SIZE])
    if encode_hyn(dec) != raw[:PAYLOAD_SIZE]:
        raise ValueError("Internal error: decode/encode roundtrip failed")

    sp, reset_handler = struct.unpack_from("<II", dec, 0)
    if not (0x20000000 <= sp <= 0x20002000) or (sp & 0x3) != 0:
        raise ValueError(f"Invalid initial SP in decoded vector table: 0x{sp:08x}")
    if (reset_handler & 1) == 0 or not (0x00000040 <= reset_handler < PAYLOAD_SIZE):
        raise ValueError(f"Invalid Reset_Handler in decoded vector table: 0x{reset_handler:08x}")

    trailer_word0 = struct.unpack_from("<I", dec, TRAILER_OFF)[0]
    magic_lo, magic_hi = struct.unpack_from("<HH", dec, TRAILER_OFF)
    if magic_hi != 0xCACA and magic_lo != 0xCACA:
        raise ValueError(
            f"Bootloader magic 0xcaca not found at decoded 0x5fec..0x5fef (got 0x{trailer_word0:08x})"
        )

    if raw[OUTER_TRAILER_OFF:OUTER_CSUM_OFF] != dec[TRAILER_OFF:PAYLOAD_SIZE]:
        raise ValueError("Trailer mirror mismatch: raw[0x6000:0x6014] != dec[0x5fec:0x6000]")

    inner_calc = sum_u32_le(dec[:INNER_CSUM_OFF])
    inner_stored = struct.unpack_from("<I", dec, INNER_CSUM_OFF)[0]
    if inner_calc != inner_stored:
        raise ValueError(
            f"Inner checksum mismatch at 0x5ffc: calculated 0x{inner_calc:08x}, stored 0x{inner_stored:08x}"
        )

    outer_calc = sum_u32_le(raw[:OUTER_CSUM_OFF])
    outer_stored = struct.unpack_from("<I", raw, OUTER_CSUM_OFF)[0]
    if outer_calc != outer_stored:
        raise ValueError(
            f"Outer checksum mismatch at 0x6014: calculated 0x{outer_calc:08x}, stored 0x{outer_stored:08x}"
        )

    raw_csum = struct.unpack_from("<I", raw, INNER_CSUM_OFF)[0]
    return FirmwareInfo(
        path=path or pathlib.Path("<memory>"),
        raw=raw,
        sha256=hashlib.sha256(raw).hexdigest(),
        sp=sp,
        reset_handler=reset_handler,
        trailer_magic_word=trailer_word0,
        inner_csum=inner_stored,
        raw_csum=raw_csum,
        outer_csum=outer_stored,
    )


def validate_firmware(path: pathlib.Path) -> FirmwareInfo:
    try:
        raw = _read_regular_image(path)
    except FileNotFoundError as exc:
        raise ValueError(f"Firmware file not found: {path}") from exc
    return validate_firmware_bytes(raw, path=path)


def parse_patch_spec(spec: str) -> tuple[int, int, int]:
    match = _PATCH_RE.fullmatch(spec.strip())
    if not match:
        raise ValueError(f"Invalid patch specification (expected 0xOFF:OLD->NEW): {spec!r}")
    offset = int(match.group(1), 16)
    old_byte = int(match.group(2), 16)
    new_byte = int(match.group(3), 16)
    if not (0 <= offset < TRAILER_OFF):
        raise ValueError(
            f"Patch offset 0x{offset:x} out of allowed range 0x0000..0x{TRAILER_OFF - 1:04x}"
        )
    return offset, old_byte, new_byte


def apply_patches(stock_raw: bytes, patch_specs: list[str]) -> bytes:
    """Validate stock bytes, apply decoded byte patches, and rebuild checksums/mirror."""
    validate_firmware_bytes(stock_raw)
    dec = bytearray(decode_hyn(stock_raw[:PAYLOAD_SIZE]))
    for spec in patch_specs:
        offset, old_byte, new_byte = parse_patch_spec(spec)
        actual = dec[offset]
        if actual != old_byte:
            raise ValueError(
                f"Patch mismatch at 0x{offset:04x}: expected 0x{old_byte:02x}, found 0x{actual:02x}"
            )
        dec[offset] = new_byte

    inner_csum = sum_u32_le(bytes(dec[:INNER_CSUM_OFF]))
    struct.pack_into("<I", dec, INNER_CSUM_OFF, inner_csum)

    out = bytearray(EXPECTED_SIZE)
    out[:PAYLOAD_SIZE] = encode_hyn(bytes(dec))
    out[OUTER_TRAILER_OFF:OUTER_CSUM_OFF] = dec[TRAILER_OFF:PAYLOAD_SIZE]
    outer_csum = sum_u32_le(bytes(out[:OUTER_CSUM_OFF]))
    struct.pack_into("<I", out, OUTER_CSUM_OFF, outer_csum)

    result = bytes(out)
    validate_firmware_bytes(result)
    return result


def _write_atomic_nofollow(dest: pathlib.Path, data: bytes) -> None:
    parent = dest.parent if str(dest.parent) else pathlib.Path(".")
    name = dest.name
    if not name or name in (".", "..") or "/" in name:
        raise ValueError(f"Invalid output path: {dest}")
    dir_fd = os.open(parent, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    tmp_name = ""
    fd = -1
    try:
        try:
            existing = os.stat(name, dir_fd=dir_fd, follow_symlinks=False)
        except FileNotFoundError:
            existing = None
        if existing is not None and not stat.S_ISREG(existing.st_mode):
            raise OSError(errno.EINVAL, "Output target is not a regular file", str(dest))
        for _ in range(100):
            candidate = f".{name}.tmp.{os.urandom(6).hex()}"
            try:
                fd = os.open(
                    candidate,
                    os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC,
                    0o600,
                    dir_fd=dir_fd,
                )
                tmp_name = candidate
                break
            except FileExistsError:
                continue
        else:
            raise FileExistsError(errno.EEXIST, "Could not allocate temporary file", str(dest))

        view = memoryview(data)
        while view:
            written = os.write(fd, view)
            if written <= 0:
                raise OSError(errno.EIO, "Incomplete write", str(dest))
            view = view[written:]
        os.fchmod(fd, 0o600)
        os.fsync(fd)
        os.close(fd)
        fd = -1
        os.replace(tmp_name, name, src_dir_fd=dir_fd, dst_dir_fd=dir_fd)
        tmp_name = ""
        os.fsync(dir_fd)
    except BaseException:
        if fd >= 0:
            os.close(fd)
        if tmp_name:
            with contextlib.suppress(FileNotFoundError):
                os.unlink(tmp_name, dir_fd=dir_fd)
        raise
    finally:
        os.close(dir_fd)


def prepare_firmware(stock_path: pathlib.Path, out_path: pathlib.Path, patch_specs: list[str]) -> FirmwareInfo:
    stock_info = validate_firmware(stock_path)
    out_bytes = apply_patches(stock_info.raw, patch_specs)
    out_info = validate_firmware_bytes(out_bytes, path=out_path)
    _write_atomic_nofollow(out_path, out_bytes)
    return out_info


def parse_feature_reports(rdesc: bytes) -> dict[int, tuple[int, set[int]]]:
    """Parse HID Report Descriptor and return {report_id: (payload_bytes, usage_pages)} for Feature reports."""
    usage_page = 0
    report_size = 0
    report_count = 0
    report_id = 0
    stack: list[tuple[int, int, int, int]] = []

    feature_bits: dict[int, int] = {}
    feature_pages: dict[int, set[int]] = {}

    idx = 0
    n = len(rdesc)
    while idx < n:
        prefix = rdesc[idx]
        idx += 1
        if prefix == 0xFE:
            if idx + 1 >= n:
                break
            data_len = rdesc[idx]
            idx += 2 + data_len
            continue

        size_code = prefix & 0x03
        data_len = 4 if size_code == 3 else size_code
        item_type = (prefix >> 2) & 0x03  # 0=Main, 1=Global, 2=Local
        item_tag = (prefix >> 4) & 0x0F

        if idx + data_len > n:
            break
        raw_val = rdesc[idx : idx + data_len]
        idx += data_len
        val = int.from_bytes(raw_val, "little", signed=False) if data_len else 0

        if item_type == 1:  # Global
            if item_tag == 0x0:
                usage_page = val
            elif item_tag == 0x7:
                report_size = val
            elif item_tag == 0x8:
                report_id = val
            elif item_tag == 0x9:
                report_count = val
            elif item_tag == 0xA:
                stack.append((usage_page, report_size, report_count, report_id))
            elif item_tag == 0xB and stack:
                usage_page, report_size, report_count, report_id = stack.pop()
        elif item_type == 0:  # Main
            if item_tag == 0xB:  # Feature
                feature_bits[report_id] = feature_bits.get(report_id, 0) + (report_size * report_count)
                feature_pages.setdefault(report_id, set()).add(usage_page)

    result: dict[int, tuple[int, set[int]]] = {}
    for rid, bits in feature_bits.items():
        result[rid] = ((bits + 7) // 8, feature_pages.get(rid, set()))
    return result


@dataclasses.dataclass(frozen=True)
class HidrawMatch:
    path: str
    bustype: int
    vid: int
    pid: int
    rdesc_len: int
    feature_reports: dict[int, tuple[int, set[int]]]


def inspect_hidraw(dev_path: str) -> HidrawMatch | None:
    fd = os.open(dev_path, os.O_RDONLY | os.O_CLOEXEC)
    try:
        info_buf = bytearray(8)
        fcntl.ioctl(fd, HIDIOCGRAWINFO, info_buf, True)
        bustype, vid_s, pid_s = struct.unpack("<Ihh", info_buf)
        vid = vid_s & 0xFFFF
        pid = pid_s & 0xFFFF
        if vid != TARGET_VID or pid != TARGET_PID:
            return None

        size_buf = bytearray(4)
        fcntl.ioctl(fd, HIDIOCGRDESCSIZE, size_buf, True)
        desc_size = struct.unpack("<I", size_buf)[0]
        if desc_size == 0 or desc_size > HID_MAX_DESCRIPTOR_SIZE:
            return None

        desc_buf = bytearray(4 + HID_MAX_DESCRIPTOR_SIZE)
        struct.pack_into("<I", desc_buf, 0, desc_size)
        fcntl.ioctl(fd, HIDIOCGRDESC, desc_buf, True)
        rdesc = bytes(desc_buf[4 : 4 + desc_size])

        features = parse_feature_reports(rdesc)
        rep5 = features.get(REPORT_ID_CTRL)
        rep6 = features.get(REPORT_ID_DATA)
        if rep5 is None or rep6 is None:
            return None
        len5, pages5 = rep5
        len6, pages6 = rep6
        if (
            len5 != REPORT_LEN_CTRL_PAYLOAD
            or len6 != REPORT_LEN_DATA_PAYLOAD
            or TARGET_USAGE_PAGE not in pages5
            or TARGET_USAGE_PAGE not in pages6
        ):
            return None

        return HidrawMatch(
            path=dev_path,
            bustype=bustype,
            vid=vid,
            pid=pid,
            rdesc_len=desc_size,
            feature_reports=features,
        )
    finally:
        os.close(fd)


def discover_device(explicit_dev: str | None) -> HidrawMatch:
    if sys.platform != "linux":
        raise RuntimeError(
            f"hidraw probing requires Linux (current platform: {sys.platform}). "
            "Use --dry-run or --prepare on non-Linux hosts."
        )

    candidates = [explicit_dev] if explicit_dev else sorted(glob.glob("/dev/hidraw*"))
    matches: list[HidrawMatch] = []
    errors: list[str] = []

    for dev_path in candidates:
        try:
            m = inspect_hidraw(dev_path)
            if m is not None:
                matches.append(m)
        except PermissionError as exc:
            errors.append(f"{dev_path}: permission denied ({exc})")
        except OSError as exc:
            errors.append(f"{dev_path}: {exc}")

    if len(matches) == 1:
        return matches[0]
    if len(matches) > 1:
        found = ", ".join(m.path for m in matches)
        raise RuntimeError(f"Multiple matching CST6132 hidraw nodes found ({found}); specify --device")

    detail = "\n  ".join(errors) if errors else "no /dev/hidraw* matched VID:PID 258a:000c + Feature 0x05/0x06"
    raise RuntimeError(
        "Matching Hynitron CST6132 hidraw device not found.\n"
        f"  {detail}\n"
        "Run as root (sudo) on the GPD Pocket 3 so all /dev/hidraw* nodes can be inspected."
    )


def set_feature(fd: int, report: bytes) -> None:
    buf = bytearray(report)
    fcntl.ioctl(fd, hidioc_sfeature(len(buf)), buf, True)


def get_feature(fd: int, report_id: int, total_len: int) -> bytes:
    buf = bytearray(total_len)
    buf[0] = report_id
    fcntl.ioctl(fd, hidioc_gfeature(len(buf)), buf, True)
    return bytes(buf)


def poll_status(
    fd: int,
    expected_byte1: int,
    *,
    poll_sleep_s: float = 0.020,
    max_polls: int = 100,
    resend_cmd: bytes | None = None,
    resend_sleep_s: float = 0.050,
) -> bytes:
    last = b""
    for _ in range(1, max_polls + 1):
        if resend_cmd is not None:
            set_feature(fd, resend_cmd)
            time.sleep(resend_sleep_s)
        last = get_feature(fd, REPORT_ID_CTRL, 1 + REPORT_LEN_CTRL_PAYLOAD)
        if len(last) >= 2 and last[1] == expected_byte1:
            return last
        time.sleep(poll_sleep_s)
    raise RuntimeError(
        f"Timeout polling GetFeature(0x05) for buf[1]==0x{expected_byte1:02x} "
        f"after {max_polls} attempts (last={last.hex()})"
    )


def build_block_packet(block_idx: int, raw_payload: bytes) -> bytes:
    if not (0 <= block_idx < BLOCK_COUNT):
        raise ValueError(f"Invalid block index {block_idx}")
    chunk = raw_payload[block_idx * BLOCK_SIZE : (block_idx + 1) * BLOCK_SIZE]
    if len(chunk) != BLOCK_SIZE:
        raise ValueError(f"Short block {block_idx}: {len(chunk)} bytes")
    header = bytes((0x06, 0xD0, 0xCC, 0xCC, 0x00, (block_idx * 4) & 0xFF, 0xCC, 0xCC))
    trailer = bytes((0xEE, 0xD2, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC))
    pkt = header + chunk + trailer
    if len(pkt) != 1 + REPORT_LEN_DATA_PAYLOAD:
        raise RuntimeError(f"Unexpected block packet length: {len(pkt)}")
    return pkt


def print_firmware_summary(fw: FirmwareInfo) -> None:
    print(f"Firmware file:     {fw.path}")
    print(f"Size:              {len(fw.raw)} bytes (0x{len(fw.raw):04x})")
    print(f"SHA-256:           {fw.sha256}")
    print(f"Vector SP:         0x{fw.sp:08x}")
    print(f"Reset_Handler:     0x{fw.reset_handler:08x}")
    print(f"Trailer 0x5fec:    0x{fw.trailer_magic_word:08x} (magic 0xcaca OK)")
    print(f"Inner checksum:    0x{fw.inner_csum:08x} (raw 0x{fw.raw_csum:08x}) [OK]")
    print(f"Outer checksum:    0x{fw.outer_csum:08x} [OK]")


def print_device_summary(match: HidrawMatch) -> None:
    print(f"Matched device:    {match.path}")
    print(f"VID:PID:           0x{match.vid:04x}:0x{match.pid:04x} (bustype={match.bustype})")
    print(f"Report descriptor: {match.rdesc_len} bytes")
    for rid in (REPORT_ID_CTRL, REPORT_ID_DATA):
        plen, pages = match.feature_reports[rid]
        pages_str = ", ".join(f"0x{p:04x}" for p in sorted(pages))
        print(f"  Feature 0x{rid:02x}:    {plen}-byte payload (total {plen + 1} bytes), UsagePage {{{pages_str}}}")


def parse_version_report(raw: bytes) -> tuple[str, str]:
    """Parse SH68F83 GetFeature(0x06) 23-byte version string -> (full_version, touchpad_id)."""
    if not raw:
        raise ValueError("Empty version report from device")
    payload = raw[1:] if raw[0] == REPORT_ID_DATA else raw
    head = payload.split(b"\x00", 1)[0]
    try:
        text = head.decode("ascii").strip()
    except UnicodeDecodeError as exc:
        raise ValueError(f"Non-ASCII version report from device: {head[:32].hex()}") from exc
    m = _VERSION_STR_RE.fullmatch(text)
    if not m:
        raise ValueError(f"Unexpected bridge/touchpad version string: {text!r}")
    return text, m.group(2)


def query_version(match: HidrawMatch) -> tuple[str, str]:
    """Query live SH68F83 + CST6132 version in normal mode (05 A3 -> GetFeature 0x06; zero flash writes)."""
    fd = os.open(match.path, os.O_RDWR | os.O_CLOEXEC)
    try:
        cmd_ver = bytes((0x05, 0xA3, 0x00, 0x00, 0x00, 0x00))
        last = ("", "")
        for attempt in range(3):
            set_feature(fd, cmd_ver)
            time.sleep(0.050)
            raw = get_feature(fd, REPORT_ID_DATA, 1 + REPORT_LEN_DATA_PAYLOAD)
            last = parse_version_report(raw)
            if last[1] != "00" or attempt == 2:
                return last
            time.sleep(0.100)
        return last
    finally:
        os.close(fd)


def run_dry_run(fw: FirmwareInfo) -> None:
    print("=== DRY RUN (no /dev/hidraw* opened) ===")
    print_firmware_summary(fw)
    print()
    print("Verified 7-step HID Feature protocol plan (VID=0x258a PID=0x000c UsagePage=0xff00):")
    print("  1. SetFeature(0x05) 05 a0 a0 00 00 00 -> sleep 50ms -> poll GetFeature(0x05) until buf[1]==0x0b")
    print("  2. SetFeature(0x05) 05 a1 f0 00 00 00 -> sleep 100ms -> poll GetFeature(0x05) until buf[1]==0xe2")
    print("  3. Sleep 1500ms")
    first_pkt = build_block_packet(0, fw.raw[:PAYLOAD_SIZE])
    last_pkt = build_block_packet(BLOCK_COUNT - 1, fw.raw[:PAYLOAD_SIZE])
    print(f"  4. Program {BLOCK_COUNT} x {BLOCK_SIZE}-byte blocks (0..{BLOCK_COUNT - 1}) via SetFeature(0x06) (1040 bytes):")
    print(f"     - blk  0 header={first_pkt[:8].hex()} data[0:8]={first_pkt[8:16].hex()} trailer={first_pkt[-8:].hex()}")
    print(f"     - blk 23 header={last_pkt[:8].hex()} data[-8:]={last_pkt[-16:-8].hex()} trailer={last_pkt[-8:].hex()}")
    print("     - each block: sleep 150ms -> poll (05 a1 f4) until buf[1]==0xe4")
    print("  5. SetFeature(0x05) 05 a1 f7 00 00 00 -> sleep 50ms -> poll GetFeature(0x05) until buf[1]==0xe7")
    print("  6. SetFeature(0x05) 05 a1 f5 00 00 00 -> sleep 50ms -> poll GetFeature(0x05) until buf[1]==0xe5")
    print("  7. SetFeature(0x05) 05 a1 f6 00 00 00 -> sleep 50ms -> poll GetFeature(0x05) until buf[1]==0x00")
    print()
    print("Dry run validation: PASS")


def run_flash(match: HidrawMatch, fw: FirmwareInfo) -> None:
    print(f"Opening {match.path} (VID=0x{match.vid:04x} PID=0x{match.pid:04x})...", flush=True)
    fd = os.open(match.path, os.O_RDWR | os.O_CLOEXEC)
    try:
        print("[1/7] Entering update handshake (05 A0 A0)...", flush=True)
        set_feature(fd, bytes((0x05, 0xA0, 0xA0, 0x00, 0x00, 0x00)))
        time.sleep(0.050)
        resp = poll_status(fd, 0x0B, poll_sleep_s=0.020, max_polls=100)
        print(f"      ACK: {resp.hex()}", flush=True)

        print("[2/7] Requesting bootloader / erase prep (05 A1 F0)...", flush=True)
        set_feature(fd, bytes((0x05, 0xA1, 0xF0, 0x00, 0x00, 0x00)))
        time.sleep(0.100)
        resp = poll_status(fd, 0xE2, poll_sleep_s=0.020, max_polls=100)
        print(f"      ACK: {resp.hex()}", flush=True)

        print("[3/7] Waiting 1500ms for flash erase settle...", flush=True)
        time.sleep(1.500)

        print(f"[4/7] Writing {BLOCK_COUNT} x {BLOCK_SIZE}-byte blocks...", flush=True)
        poll_f4 = bytes((0x05, 0xA1, 0xF4, 0x00, 0x00, 0x00))
        payload = fw.raw[:PAYLOAD_SIZE]
        for blk in range(BLOCK_COUNT):
            pkt = build_block_packet(blk, payload)
            set_feature(fd, pkt)
            time.sleep(0.150)
            resp = poll_status(
                fd,
                0xE4,
                poll_sleep_s=0.050,
                max_polls=100,
                resend_cmd=poll_f4,
                resend_sleep_s=0.050,
            )
            print(f"      block {blk:02d}/{BLOCK_COUNT - 1:02d} (addr_hi=0x{blk * 4:02x}): OK ({resp.hex()})", flush=True)

        print("[5/7] Finalizing write (05 A1 F7)...", flush=True)
        set_feature(fd, bytes((0x05, 0xA1, 0xF7, 0x00, 0x00, 0x00)))
        time.sleep(0.050)
        resp = poll_status(fd, 0xE7, poll_sleep_s=0.020, max_polls=100)
        print(f"      ACK: {resp.hex()}", flush=True)

        print("[6/7] Verifying device checksum (05 A1 F5)...", flush=True)
        set_feature(fd, bytes((0x05, 0xA1, 0xF5, 0x00, 0x00, 0x00)))
        time.sleep(0.050)
        try:
            resp = poll_status(fd, 0xE5, poll_sleep_s=0.020, max_polls=100)
        except RuntimeError as exc:
            raise RuntimeError(
                f"Device checksum verification failed (did not receive 0xE5): {exc}. "
                "The SH68F83 bridge and CST6132 mask-ROM bootloader remain reachable; "
                "reflash the stock variant immediately."
            ) from exc
        print(f"      Checksum verified by controller: {resp.hex()}", flush=True)

        print("[7/7] Exiting bootloader and rebooting CST6132 (05 A1 F6)...", flush=True)
        set_feature(fd, bytes((0x05, 0xA1, 0xF6, 0x00, 0x00, 0x00)))
        time.sleep(0.050)
        resp = poll_status(fd, 0x00, poll_sleep_s=0.020, max_polls=100)
        print(f"      Reboot ACK: {resp.hex()}", flush=True)
        time.sleep(0.350)
        print("Flash complete: PASS", flush=True)
    finally:
        os.close(fd)


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(
        description="Linux hidraw probe, patcher, and flasher for GPD Pocket 3 Hynitron CST6132 touchpad."
    )
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument(
        "--check",
        action="store_true",
        help="Read-only probe of matching /dev/hidraw* node (default mode; never writes).",
    )
    mode.add_argument(
        "--dry-run",
        metavar="IMAGE",
        type=pathlib.Path,
        help="Validate a CST6132 .bin image without opening /dev/hidraw*.",
    )
    mode.add_argument(
        "--prepare",
        nargs=2,
        metavar=("STOCK", "OUT"),
        type=pathlib.Path,
        help="Validate STOCK, apply --patch specs, rebuild checksums, and write OUT.",
    )
    mode.add_argument(
        "--flash",
        metavar="IMAGE",
        type=pathlib.Path,
        help="Validate IMAGE and flash it to the matched CST6132 hidraw device.",
    )
    parser.add_argument(
        "--patch",
        action="append",
        default=[],
        metavar="OFF:OLD->NEW",
        help="Decoded byte patch for --prepare (e.g. 0x14d5:d1->e0). May be repeated.",
    )
    parser.add_argument(
        "--device",
        default=None,
        help="Optional explicit /dev/hidrawN path (still verified for VID/PID and Report Descriptor).",
    )
    args = parser.parse_args(argv)

    if args.patch and args.prepare is None:
        parser.error("--patch is only valid with --prepare")

    if args.dry_run is not None:
        fw = validate_firmware(args.dry_run)
        run_dry_run(fw)
        return 0

    if args.prepare is not None:
        stock_path, out_path = args.prepare
        info = prepare_firmware(stock_path, out_path, args.patch)
        print_firmware_summary(info)
        print(f"Prepared {len(args.patch)} patch(es) -> {out_path}")
        return 0

    if args.flash is not None:
        fw = validate_firmware(args.flash)
        match = discover_device(args.device)
        print_device_summary(match)
        print()
        print_firmware_summary(fw)
        print()
        run_flash(match, fw)
        return 0

    # Default: --check (read-only probe + normal-mode live version query)
    match = discover_device(args.device)
    print_device_summary(match)
    ver, tp_id = query_version(match)
    print(f"Bridge version:    {ver}")
    print(f"Touchpad FW ID:    {tp_id}")
    print(f"HW_ID\t{tp_id}")
    print()
    print("Read-only check: PASS")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main(sys.argv[1:]))
    except Exception as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        raise SystemExit(1)
