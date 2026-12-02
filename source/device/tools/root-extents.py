#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Turn `pinfile extents PATH --json` into the /chosen properties of a pinned-file root.

Output: a JSON object {property: hex} for UNIXNU_ADT_CHOSEN (scripts/unixnu/devicetree.py):
  unixnu-root-extents  u64 LE triples {file block, partition block, blocks}, 4 KiB units,
                       partition-relative, in file order, adjacent runs merged
  unixnu-root-blocks   u64 LE: blocks of the file the kernel may read (the root image)
Same layout as pandora's fuxi-root-extents (tools/mkadt_pandora.py). The kernel checks
everything again; this script refuses anything it would refuse.

  tools/root-extents.py extents.json --out root-extents.adt.json [--root-bytes N]
  UNIXNU_ADT_CHOSEN=$PWD/root-extents.adt.json ./unixnu payload

N5 Data persistence: --data DATA_EXTENTS_JSON (pinfile extents /data/unixnu/data.img --json) adds
  unixnu-data-extents  same layout, the whole Data store file: the ONLY blocks XNU may write
  unixnu-data-blocks   u64 LE: blocks of the Data store file
The two files must not share a partition block. --data-seed-bytes N refuses a file smaller than
the RamBlock store window for a seed of N logical bytes (1 + bitmap + pages, PersistOverlay.h).

N5 log: --log LOG_EXTENTS_JSON (pinfile extents /data/unixnu/log.img --json) adds
  unixnu-log-extents   same layout, the whole log file (package/ShengUfs/pinned-file-log.patch)
  unixnu-log-blocks    u64 LE: blocks of the log file
No two of the root, Data and log files may share a partition block; the log file must hold at
least the header, the 4 MiB text ring and one frame slot (LOG_MIN_BYTES).
"""
import argparse
import hashlib
import json
import struct
import sys

BLOCK = 4096
MAX_EXTENTS = 16384
# nezha userdata (sda34): 2,030,342,104 512-byte sectors (docs/HARDWARE.md).
NEZHA_USERDATA_BYTES = 2030342104 * 512
LOG_MIN_BYTES = 16 << 20
LOG_MAX_EXTENTS = 4096


def triples(table, root_bytes, part_bytes):
    if root_bytes <= 0 or root_bytes % BLOCK or root_bytes > table['size']:
        raise ValueError('root size must be 4 KiB aligned, nonzero and inside the pinned file')
    runs, pos = [], 0
    for logical, physical, length, _flags in table['extents']:
        if logical != pos or physical % BLOCK or length % BLOCK or not length:
            raise ValueError(f'extent at file offset {logical:#x} is not a contiguous 4 KiB run')
        if physical + length > part_bytes:
            raise ValueError(f'extent at {physical:#x}+{length:#x} leaves the partition')
        f, p, n = logical // BLOCK, physical // BLOCK, length // BLOCK
        if runs and runs[-1][0] + runs[-1][2] == f and runs[-1][1] + runs[-1][2] == p:
            runs[-1][2] += n
        else:
            runs.append([f, p, n])
        pos += length
    if pos < root_bytes:
        raise ValueError('extents do not cover the root')
    # Only the runs the kernel may read: cut at the root size.
    blocks, kept = root_bytes // BLOCK, []
    for f, p, n in runs:
        if f >= blocks:
            break
        kept.append([f, p, min(n, blocks - f)])
    ordered = sorted(kept, key=lambda r: r[1])
    for a, b in zip(ordered, ordered[1:]):
        if a[1] + a[2] > b[1]:
            raise ValueError(f'extents overlap on the partition at block {b[1]:#x}')
    if len(kept) > MAX_EXTENTS:
        raise ValueError(f'{len(kept)} extents; the kernel accepts {MAX_EXTENTS}')
    return kept, blocks


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('extents', help='output of pinfile extents PATH --json')
    ap.add_argument('--out', required=True)
    ap.add_argument('--root-bytes', type=lambda v: int(v, 0), help='bytes of the root image (default: file size)')
    ap.add_argument('--partition-bytes', type=lambda v: int(v, 0), default=NEZHA_USERDATA_BYTES)
    ap.add_argument('--data', help='output of pinfile extents /data/unixnu/data.img --json')
    ap.add_argument('--data-seed-bytes', type=lambda v: int(v, 0), help='logical bytes of the Data seed')
    ap.add_argument('--log', help='output of pinfile extents /data/unixnu/log.img --json')
    a = ap.parse_args()
    table = json.load(open(a.extents))
    kept, blocks = triples(table, a.root_bytes or table['size'], a.partition_bytes)
    raw = struct.pack(f'<{3 * len(kept)}Q', *[w for r in kept for w in r])
    out = {'unixnu-root-extents': raw.hex(), 'unixnu-root-blocks': struct.pack('<Q', blocks).hex()}
    if a.data:
        dtable = json.load(open(a.data))
        dkept, dblocks = triples(dtable, dtable['size'], a.partition_bytes)
        # Whole root file (not only the cut map) against the data file: no shared block.
        everything = sorted([(p, n, 'root') for _f, p, n in triples(table, table['size'], a.partition_bytes)[0]] +
                            [(p, n, 'data') for _f, p, n in dkept])
        for (p0, n0, w0), (p1, _n1, w1) in zip(everything, everything[1:]):
            if p0 + n0 > p1:
                raise ValueError(f'{w0} and {w1} files overlap at partition block {p1:#x}')
        if a.data_seed_bytes:
            pages = a.data_seed_bytes // BLOCK
            need = 1 + (pages + 8 * BLOCK - 1) // (8 * BLOCK) + pages
            if need > dblocks:
                raise ValueError(f'data file has {dblocks} blocks; the store window needs {need}')
        draw = struct.pack(f'<{3 * len(dkept)}Q', *[w for r in dkept for w in r])
        out['unixnu-data-extents'] = draw.hex()
        out['unixnu-data-blocks'] = struct.pack('<Q', dblocks).hex()
        print(f'data: {len(dkept)} extents, {dblocks} blocks ({dblocks * BLOCK >> 20} MiB), '
              f'map sha256 {hashlib.sha256(draw).hexdigest()[:16]}')
    if a.log:
        ltable = json.load(open(a.log))
        if ltable['size'] < LOG_MIN_BYTES:
            raise ValueError(f'log file has {ltable["size"]} bytes; at least {LOG_MIN_BYTES}')
        lkept, lblocks = triples(ltable, ltable['size'], a.partition_bytes)
        if len(lkept) > LOG_MAX_EXTENTS:
            raise ValueError(f'log file has {len(lkept)} extents; the kernel accepts {LOG_MAX_EXTENTS}')
        files = [(p, n, 'root') for _f, p, n in triples(table, table['size'], a.partition_bytes)[0]]
        files += [(p, n, 'log') for _f, p, n in lkept]
        if a.data:
            files += [(p, n, 'data') for _f, p, n in dkept]
        files.sort()
        for (p0, n0, w0), (p1, _n1, w1) in zip(files, files[1:]):
            if p0 + n0 > p1:
                raise ValueError(f'{w0} and {w1} files overlap at partition block {p1:#x}')
        lraw = struct.pack(f'<{3 * len(lkept)}Q', *[w for r in lkept for w in r])
        out['unixnu-log-extents'] = lraw.hex()
        out['unixnu-log-blocks'] = struct.pack('<Q', lblocks).hex()
        print(f'log: {len(lkept)} extents, {lblocks} blocks ({lblocks * BLOCK >> 20} MiB), '
              f'map sha256 {hashlib.sha256(lraw).hexdigest()[:16]}')
    with open(a.out, 'w') as f:
        json.dump(out, f)
        f.write('\n')
    print(f'{len(kept)} extents, {blocks} blocks ({blocks * BLOCK >> 20} MiB), '
          f'first partition byte {kept[0][1] * BLOCK:#x}, map sha256 {hashlib.sha256(raw).hexdigest()[:16]}')


if __name__ == '__main__':
    try:
        main()
    except ValueError as error:
        sys.exit(f'root-extents: {error}')
