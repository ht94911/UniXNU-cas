#!/usr/bin/env python3
"""Qualify the actual linked GPU/CPU GOP class against the fixed iPhone Legacy ABI."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys


def require(value, message):
    if not value:
        raise ValueError(message)


def branch_target(pc, word):
    immediate = word & 0x3ffffff
    if immediate & 0x2000000:
        immediate -= 0x4000000
    return pc + immediate * 4


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--native', type=Path, required=True)
    p.add_argument('--archive', type=Path, required=True)
    p.add_argument('--build-report', type=Path, required=True)
    p.add_argument('--abi', type=Path, required=True)
    p.add_argument('--prelink-tools', type=Path, required=True)
    p.add_argument('--out', type=Path, required=True)
    a = p.parse_args()
    sys.path.insert(0, str(a.prelink_tools.resolve()))
    from kc_image import Image
    build, abi = json.loads(a.build_report.read_text()), json.loads(a.abi.read_text())
    require(build['kernelcache_sha256'] == abi['kernelcache_sha256'] ==
            'd99b7719ad4b367db264a7682806aecaf6e0621c6761d07325a58337319d4238', 'actual iPhone ABI identity')
    require(hashlib.sha256(a.archive.read_bytes()).hexdigest() == build['archive_sha256'], 'actual GOP archive')
    require(build['virtual_entries'] == len(abi['slots']) == 379, '379-slot original contract')
    im = Image(a.native.read_bytes())
    by_address, names = im.symbols(), {}
    for address, labels in by_address.items():
        for name in labels:
            names.setdefault(name, []).append(address)
    def symbol(name):
        require(len(names.get(name, [])) == 1, 'missing or ambiguous native symbol: ' + name)
        return names[name][0]
    fixups = im.fixups()
    vtable = symbol('__ZTV19NativeLegacyDisplay') + 16
    service = symbol('__ZTV9IOService') + 16
    owned, inherited = set(build['owned_entries']), set(build['inherited_native_entries'])
    rows = []
    for index, (_, diversity) in enumerate(abi['slots']):
        entry = fixups.get(vtable + 8 * index)
        require(entry and entry[1:] == (1, 0, int(diversity, 16), 1), 'slot authentication ' + str(index))
        labels = by_address.get(entry[0], [])
        if index in owned:
            require(any(n.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')) for n in labels),
                    'owned override target ' + str(index))
        elif index in inherited:
            require(index < 168 and entry == fixups.get(service + 8 * index), 'native IOService inheritance ' + str(index))
        else:
            require(any(n in build['bindings'] for n in labels), 'original dispatch adapter ' + str(index))
        rows.append({'slot': index, 'target': hex(entry[0]), 'names': labels, 'diversity': diversity})
    require(vtable + 379 * 8 not in fixups and im.read(vtable + 379 * 8, 8) == bytes(8), 'exact vtable extent')
    absolute, branches = im.absolute_symbols(), []
    for name, value in build['bindings'].items():
        expected = int(value, 16)
        if name.endswith('gMetaClassE') or name.startswith('__ZTV'):
            require(absolute.get(name) == expected, 'fixed original metadata binding ' + name)
            continue
        require(absolute.get(name + '.original') == expected, 'fixed N_ABS original function ' + name)
        address = symbol(name)
        bti, branch = struct.unpack('<2I', im.read(address, 8))
        require(bti == 0xd503245f and branch & 0xfc000000 == 0x14000000 and
                branch_target(address + 4, branch) == expected, 'BTI/B original function target ' + name)
        branches.append({'name': name, 'native_adapter': hex(address), 'original_target': value})
    def argument_before_call(name, register, target):
        start, value = symbol(name), None
        for offset in range(0, 64, 4):
            word = struct.unpack('<I', im.read(start + offset, 4))[0]
            if word & 0xffe0001f == 0x52800000 | register:
                value = (word >> 5) & 0xffff
            if word & 0xfc000000 == 0x94000000:
                require(branch_target(start + offset, word) == symbol(target) and value is not None,
                        'actual size argument and callee: ' + name)
                return value
        raise ValueError('size-bearing call absent: ' + name)
    sizes = [argument_before_call('__ZN19NativeLegacyDisplay9MetaClassC' + version + 'Ev', 3,
                                  '__ZN11OSMetaClassC2EPKcPKS_j') for version in ('1', '2')]
    sizes.append(argument_before_call('__ZNK19NativeLegacyDisplay9MetaClass5allocEv', 1, '_OSObject_typed_operator_new'))
    require(len(set(sizes)) == 1 and int(abi['instance_size'], 16) <= sizes[0] < 16384,
            'metaclass and allocator instance sizes agree')
    init = symbol('__GLOBAL__sub_I_NativeLegacyDisplay.cpp')
    early = [fixups[at][0] for s in im.sections if s['name'] == '__mod_init_func'
             for at in range(s['va'], s['va'] + s['size'], 8) if at in fixups]
    require(init not in early, 'Legacy initializer runs before original family initialization')
    providers = {name: hex(symbol(name)) for name in
                 ('_native_adreno_fences', '_native_adreno_gpu_rendering_active', '_native_legacy_display_late_probe')}
    require(build['absent_optional_providers'] == ['native_ufs_dpu_map', 'native_ufs_dpu_state'],
            'only unselected SM8550 DPU providers may be removed')
    report = {'native_sha256': hashlib.sha256(a.native.read_bytes()).hexdigest(), 'archive_sha256': build['archive_sha256'],
              'authenticated_slots': 379, 'original_base_bytes': int(abi['instance_size'], 16),
              'actual_derived_bytes': sizes[0], 'allocator_matches_metaclass': True, 'owned_slots': sorted(owned),
              'late_initialization': True, 'providers': providers, 'bindings': branches, 'slots': rows,
              'GPU_to_display_hardware_verified': False, 'new_strict_prelink_still_required': True}
    a.out.parent.mkdir(parents=True, exist_ok=True)
    with a.out.open('x') as f:
        f.write(json.dumps(report, indent=2) + '\n')
    print('PASS: 379 authenticated Legacy slots,', sizes[0], 'byte actual subclass, fixed original bindings and A840 providers')


if __name__ == '__main__':
    main()
