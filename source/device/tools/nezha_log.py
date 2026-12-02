#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Decode /data/unixnu/log.img read raw with `pinfile rawread` (package/input/NezhaLog.c).

  nezha_log.py RAW OUT_DIR        -> OUT_DIR/log.txt, OUT_DIR/diag.txt, OUT_DIR/frame-<n>.png

From data-a-live tools/pandora_log.py + tools/fbdump.py, for the NEZHALOG / NEZHAFB1 layout:
block 0 header, blocks 1..1024 a 4 MiB text ring, then frame slots (header block + BGRA pixels).
Frames from another boot (boot_id differs) are skipped. Standard library only (runs on Windows).
"""
import os
import struct
import sys
import zlib

BLOCK = 4096
REASONS = {0: 'running (no reset seen)', 1: 'nezha-reboot-after', 2: 'panic', 3: 'iOS restart', 4: 'iOS halt'}


def png(path, w, h, bgra):
    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data) & 0xffffffff)
    rows = []
    for y in range(h):
        r = bgra[y * w * 4:(y + 1) * w * 4]
        rgb = bytearray(w * 3)
        rgb[0::3], rgb[1::3], rgb[2::3] = r[2::4], r[1::4], r[0::4]
        rows.append(b'\0' + bytes(rgb))
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) +
                chunk(b'IDAT', zlib.compress(b''.join(rows), 6)) + chunk(b'IEND', b''))


def main():
    raw = open(sys.argv[1], 'rb').read()
    out = sys.argv[2]
    os.makedirs(out, exist_ok=True)
    if raw[:8] != b'NEZHALOG':
        sys.exit('nezha_log: no NEZHALOG header (log never flushed: no nezha-log=, no unixnu-log-extents, or UFS not up)')
    ver, size, total, seq, boot_id, up = struct.unpack_from('<IIQQQQ', raw, 8)
    reason, fb_first, slot_blocks, slots, fb_count, flags = struct.unpack_from('<6I', raw, 48)
    tag = raw[72:104].split(b'\0')[0].decode(errors='replace')
    why = raw[104:168].split(b'\0')[0].decode(errors='replace')
    ring = raw[BLOCK:BLOCK + size]
    text = ring[:total] if total <= size else ring[total % size:] + ring[:total % size]
    head = (f'# nezha-log v{ver} tag={tag} boot_id={boot_id:016x} flush#{seq} uptime={up / 1000:.1f}s '
            f'reason={REASONS.get(reason, reason)} panic={flags & 1} bytes={total}'
            + (f' (oldest {total - size} lost)' if total > size else '') + (f' why={why}' if why else '') + '\n')
    open(os.path.join(out, 'log.txt'), 'wb').write(head.encode() + text)
    diag = [l for l in text.decode(errors='replace').splitlines() if '] D' in l or '==== DIAG' in l or 'PANIC' in l]
    open(os.path.join(out, 'diag.txt'), 'w', encoding='utf-8').write(head + '\n'.join(diag) + '\n')
    print(head.strip())
    frames = []
    for s in range(slots):
        off = (fb_first + s * slot_blocks) * BLOCK
        h = raw[off:off + BLOCK]
        if h[:8] != b'NEZHAFB1':
            continue
        bid, fup, fseq, w, ht, k, sw, sh, fmt, fwhy = struct.unpack_from('<QQ8I', h, 8)
        if bid != boot_id:
            continue
        frames.append((fseq, fup, w, ht, k, fwhy, off + BLOCK))
    for fseq, fup, w, ht, k, fwhy, start in sorted(frames):
        pix = raw[start:start + w * ht * 4]
        if len(pix) < w * ht * 4:
            continue
        name = os.path.join(out, f'frame-{fseq:02d}-{fup // 1000}s.png')
        png(name, w, ht, pix)
        print(f'frame {fseq} at {fup / 1000:.1f}s ({w}x{ht}, 1/{k}, why {["timer", "reset", "panic"][fwhy] if fwhy < 3 else fwhy}) -> {name}')


if __name__ == '__main__':
    main()
