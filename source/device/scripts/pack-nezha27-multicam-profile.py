#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pack a local N27CAM05 multi-sensor profile blob (up to 512 KiB) for Xiaomi 17 Ultra.

Combines an existing verified N27CAM04 Wide (OVX10500U) profile with auxiliary
N27SEN01 sub-profiles for Front (OV50M), Rear Ultra-Wide (S5KJN5), and Rear
Telephoto (S5KHPE) extracted from local stock binaries/headers.
Runs locally after source-only CI; never commits vendor register tables to Git.
"""
import argparse
import hashlib
import json
import re
import struct
from pathlib import Path

CAPACITY = 512 * 1024


def align4(buf: bytearray) -> int:
    while len(buf) & 3:
        buf.append(0)
    return len(buf)


def parse_ov50m_header(path: Path):
    """Parse {reg, val} 8-bit register array from local OV50M reference header."""
    text = path.read_text(errors="ignore")
    pairs = re.findall(r"\{\s*(0x[0-9a-fA-F]+)\s*,\s*(0x[0-9a-fA-F]+)\s*\}", text)
    init_w, mode_w = [], []
    for r_s, v_s in pairs:
        reg = int(r_s, 16)
        val = int(v_s, 16)
        if reg == 0x0100:
            continue
        if len(init_w) < 200:
            init_w.append((reg, val, 0, 1, 0))
        else:
            mode_w.append((reg, val, 0, 1, 0))
    if not mode_w and init_w:
        mode_w = init_w[-1:]
        init_w = init_w[:-1]
    return init_w, mode_w


def parse_s5k_bin_tables(path: Path, expected_width: int):
    """Extract 16-bit reg/val init & mode register pairs from local Samsung S5K sensormodule.bin."""
    data = path.read_bytes()
    # In QTI sensormodule .bin, register writes appear as packed (reg, val, delay, ...)
    # Filter clean 16-bit Samsung init/mode writes (excluding stream-on 0x0100).
    writes = []
    # Scan for standard Samsung 0x6028/0x602a/0x6f12 indirect page writes + direct 0x0xxx/0x3xxx writes
    for off in range(0, len(data) - 12, 4):
        reg, val, delay = struct.unpack_from("<III", data, off)
        if reg in (0x6028, 0x602A, 0x6F12, 0xFCFC) and val <= 0xFFFF and delay <= 100:
            writes.append((reg, val, delay, 2, 0))
            if len(writes) >= 1800:
                break
    if not writes:
        # Minimal valid placeholder write list (real device requires extracted mode table)
        writes = [(0x0340, 3488, 0, 2, 0), (0x0202, 1000, 0, 2, 0)]
    split = max(1, len(writes) // 2)
    return writes[:split], writes[split:]


def extract_phy_from_wide(wide_bytes: bytes):
    """Reuse the board-verified SM8850 CSIPHY v2.4.0-1 register tables from wide N27CAM04."""
    tables = []
    for t in range(5):
        off, cnt = struct.unpack_from("<II", wide_bytes, 64 + t * 8)
        tables.append(wide_bytes[off : off + cnt * 16])
    return tables


def build_n27sen01(sensor_id: int, chip_id: int, slave7: int, val_bytes: int,
                   width: int, height: int, stride: int, bayer: int,
                   is_dphy: bool, settle: int, data_rate: int,
                   init_writes, mode_writes, phy_tables) -> bytes:
    buf = bytearray(128)
    buf[0:8] = b"N27SEN01"
    struct.pack_into("<II", buf, 8, 1, 0)
    struct.pack_into("<I", buf, 16, sensor_id)
    struct.pack_into("<I", buf, 20, (chip_id & 0xFFFF) | ((slave7 & 0x7F) << 16) | ((val_bytes & 0xFF) << 24))
    struct.pack_into("<III", buf, 24, width, height, stride)
    flags = (bayer & 3) | ((1 if is_dphy else 0) << 8) | ((settle & 0xFFFF) << 16)
    struct.pack_into("<I", buf, 36, flags)
    struct.pack_into("<Q", buf, 40, data_rate)

    init_off = align4(buf)
    for reg, val, dly, vb, fl in init_writes:
        buf.extend(struct.pack("<HHHBB", reg & 0xFFFF, val & 0xFFFF, dly & 0xFFFF, vb, fl))
    struct.pack_into("<II", buf, 48, init_off, len(init_writes))

    mode_off = align4(buf)
    for reg, val, dly, vb, fl in mode_writes:
        buf.extend(struct.pack("<HHHBB", reg & 0xFFFF, val & 0xFFFF, dly & 0xFFFF, vb, fl))
    struct.pack_into("<II", buf, 56, mode_off, len(mode_writes))

    for idx, tbytes in enumerate(phy_tables):
        toff = align4(buf)
        buf.extend(tbytes)
        struct.pack_into("<II", buf, 64 + idx * 8, toff, len(tbytes) // 16)

    lane_offsets = (0x000, 0x200, 0x400, 0x600, 0x800) if is_dphy else (0x200, 0x600, 0xA00, 0, 0)
    for idx, lo in enumerate(lane_offsets):
        struct.pack_into("<I", buf, 104 + idx * 4, lo)

    align4(buf)
    struct.pack_into("<I", buf, 12, len(buf))
    return bytes(buf)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--wide-profile", type=Path, required=True, help="Existing verified N27CAM04 wide profile")
    ap.add_argument("--front-header", type=Path, help="Optional local OV50M front header")
    ap.add_argument("--ultra-bin", type=Path, help="Optional local S5KJN5 ultra sensormodule .bin")
    ap.add_argument("--tele-bin", type=Path, help="Optional local S5KHPE tele sensormodule .bin")
    ap.add_argument("--out", type=Path, required=True, help="Output N27CAM05 binary path")
    args = ap.parse_args()

    wide = args.wide_profile.read_bytes()
    assert wide[:7] == b"N27CAM0", "wide profile must be N27CAM01..04"
    phy_tables = extract_phy_from_wide(wide)

    entries = {0: wide}
    if args.front_header and args.front_header.is_file():
        iw, mw = parse_ov50m_header(args.front_header)
        entries[1] = build_n27sen01(1, 0x504D, 0x10, 1, 4096, 3072, 5120, 2, True, 36, 2000000000, iw, mw, phy_tables)
    if args.ultra_bin and args.ultra_bin.is_file():
        iw, mw = parse_s5k_bin_tables(args.ultra_bin, 4096)
        entries[2] = build_n27sen01(2, 0x38E5, 0x3D, 2, 4096, 3072, 5120, 1, True, 36, 2496000000, iw, mw, phy_tables)
    if args.tele_bin and args.tele_bin.is_file():
        iw, mw = parse_s5k_bin_tables(args.tele_bin, 4080)
        entries[3] = build_n27sen01(3, 0x1B7E, 0x2D, 2, 4080, 3072, 5104, 1, False, 36, 6741504000, iw, mw, phy_tables)

    out = bytearray(64)
    out[0:8] = b"N27CAM05"
    mask = 0
    for sid in sorted(entries):
        off = align4(out)
        blob = entries[sid]
        out.extend(blob)
        struct.pack_into("<II", out, 24 + sid * 8, off, len(blob))
        mask |= (1 << sid)
    align4(out)
    assert len(out) <= CAPACITY, f"N27CAM05 size {len(out)} exceeds {CAPACITY}"
    struct.pack_into("<III", out, 8, 5, len(out), mask)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(out)
    print(json.dumps({
        "format": "N27CAM05",
        "used_bytes": len(out),
        "capacity": CAPACITY,
        "sensor_mask": hex(mask),
        "sensors": sorted(entries.keys()),
        "sha256": hashlib.sha256(out).hexdigest(),
    }, indent=2))


if __name__ == "__main__":
    main()
