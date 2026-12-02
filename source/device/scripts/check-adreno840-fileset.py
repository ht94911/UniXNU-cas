#!/usr/bin/env python3
"""Check actual original imports, GPU/Legacy PAC tables and firmware after fileset layout."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys


def require(v, why):
    if not v:
        raise ValueError(why)


def number(v):
    return int(v, 0) if isinstance(v, str) else v


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--kernel', type=Path, required=True)
    p.add_argument('--native', type=Path, required=True)
    p.add_argument('--prelink-report', type=Path, required=True)
    p.add_argument('--prelink-tools', type=Path, required=True)
    p.add_argument('--packaged', action='store_true', help='entry-probed/resealed copy; the raw prelink remains the fixed reference')
    p.add_argument('--out', type=Path, required=True)
    a = p.parse_args()
    sys.path.insert(0, str(a.prelink_tools.resolve()))
    from kc_image import Image
    raw, oldraw = a.kernel.read_bytes(), a.native.read_bytes()
    report = json.loads(a.prelink_report.read_text())
    require(report['inputs']['native_sha256'] == hashlib.sha256(oldraw).hexdigest(), 'new native identity')
    require(report['mapping_complete'] and not report['allow_missing'] and not report['missing'] and not report['stubbed']
            and report['stub_symbol'] is None, 'strict complete closure without error stubs')
    if not a.packaged:
        require(report['candidate_sha256'] == hashlib.sha256(raw).hexdigest(), 'actual strict fileset identity')
    outer, old = Image(raw), Image(oldraw)
    require(outer.kind == 12 and old.kind == 2, 'fileset and standalone inputs remain distinct')
    native = Image(raw, number(report['statistics']['native_fileoff']))
    require(struct.unpack_from('<I', raw, native.at + 8)[0] & 0xffffff == 2, 'embedded native stays arm64e')
    names = {n: va for va, labels in native.symbols().items() for n in labels}
    oldnames = {n: va for va, labels in old.symbols().items() for n in labels}
    layout = report['statistics']['segment_layout']
    native_segments = {s['name']: s for s in native.segments}
    for segment in old.segments:
        if not segment['size']:
            continue
        planned = layout[segment['name']]
        current = native_segments[segment['name']]
        require(number(planned['old']) == segment['va'] and number(planned['new']) == current['va'] and
                number(planned['size']) == segment['size'] and current['size'] >= segment['size'],
                'actual per-segment placement: ' + segment['name'])
    def relocate(address):
        matches = [s for s in old.segments if s['size'] and s['va'] <= address < s['va'] + s['size']]
        require(len(matches) == 1, 'unique original native segment for ' + hex(address))
        segment = matches[0]
        return native_segments[segment['name']]['va'] + address - segment['va']
    branches = []
    owners = {name: Image(raw, where[1]) for name, where in outer.entries.items()}
    for row in report['native_original_branches']:
        pc, target = number(row['source']), number(row['target'])
        bti, insn = struct.unpack('<2I', outer.read(pc - 4, 8))
        require(bti == 0xd503245f and insn & 0xfc000000 == 0x14000000, 'actual BTI/B import: ' + row['symbol'])
        imm = insn & 0x3ffffff
        if imm & 0x2000000:
            imm -= 0x4000000
        require(pc + imm * 4 == target, 'actual original branch target: ' + row['symbol'])
        owner = owners.get(row['owner'])
        require(owner and row['owner'] in report['closure'] and any(s['name'] == '__TEXT_EXEC' and
                s['va'] <= target < s['va'] + s['filesize'] for s in owner.segments), 'selected original code owner: ' + row['symbol'])
        branches.append(row)
    before, after = old.fixups(), outer.fixups()
    tables = []
    expected_tables = [('__ZTV14AGXAccelerator', 168), ('__ZTV19NativeLegacyDisplay', 379)]
    hid_selected = 'com.apple.iokit.IOHIDFamily' in report['closure']
    require(hid_selected == ('__ZTV14NativeHidInput' in names), 'selected iPhone HID closure and adapter agree')
    if hid_selected:
        # The inherited061 adapter binds the separately audited iPhone207-slot
        # IOHIDDevice table. Verify its final placements along with GPU/GOP.
        expected_tables.append(('__ZTV14NativeHidInput', 207))
    for name, count in expected_tables:
        start, oldstart = names[name] + 16, oldnames[name] + 16
        require(start == relocate(oldstart), 'native table placement: ' + name)
        for i in range(count):
            b, c = before.get(oldstart + i * 8), after.get(start + i * 8)
            require(b and c and b[1:] == c[1:] and c[0] == relocate(b[0]), 'final authenticated table: ' + name + ':' + str(i))
        require(start + count * 8 not in after and outer.read(start + count * 8, 8) == bytes(8), 'final table extent')
        tables.append({'name': name, 'entries': count, 'address': hex(start), 'PAC_and_targets_preserved': True})
    oldslot = [s for s in old.sections if s['name'] == '__nezgfw']
    newslot = [s for s in native.sections if s['name'] == '__nezgfw']
    require(len(oldslot) == len(newslot) == 1 and oldslot[0]['size'] == newslot[0]['size'] == 262144, 'firmware section extent')
    firmware = outer.read(newslot[0]['va'], 262144)
    require(firmware == old.read(oldslot[0]['va'], 262144) and firmware != bytes(262144), 'exact real firmware after prelink')
    result = {'kernel_sha256': hashlib.sha256(raw).hexdigest(), 'kernel_bytes': len(raw),
              'native_sha256': report['inputs']['native_sha256'], 'strict_source_sha256': report['candidate_sha256'],
              'closure': report['closure'], 'zero_missing': True, 'zero_stubs': True,
              'original_branches_checked': len(branches), 'original_branch_owners': sorted({x['owner'] for x in branches}),
              'native_segment_placements': layout, 'collection_slide': report['collection_slide'],
              'tables': tables, 'firmware_sha256': hashlib.sha256(firmware).hexdigest(),
              'packaged_copy': a.packaged, 'hardware_verified': False}
    a.out.parent.mkdir(parents=True, exist_ok=True)
    with a.out.open('x') as f:
        f.write(json.dumps(result, indent=2) + '\n')
    print('PASS:', len(result['closure']), 'strict components;', len(branches),
          'original imports;', '/'.join(str(t['entries']) for t in tables), 'PAC slots and firmware preserved')


if __name__ == '__main__':
    main()
