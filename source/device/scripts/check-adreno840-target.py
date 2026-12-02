#!/usr/bin/env python3
"""Qualify the ACTUAL arm64e A840 archive/native class, not a source model.

This gate does not exercise GPU hardware or qualify the private Apple userclient.
The empty CI resource remains explicitly nonbootable for a GPU test.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import sys


def require(value, why):
    if not value:
        raise ValueError(why)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--native', type=Path, required=True)
    parser.add_argument('--archive', type=Path, required=True)
    parser.add_argument('--build-report', type=Path, required=True)
    parser.add_argument('--original-abi-report', type=Path, required=True)
    parser.add_argument('--prelink-tools', type=Path, required=True)
    parser.add_argument('--firmware-dir', type=Path)
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    sys.path.insert(0, str(args.prelink_tools.resolve()))
    from kc_image import Image
    original = json.loads(args.original_abi_report.read_text())
    build = json.loads(args.build_report.read_text())
    require(build['target'] == 'arm64e-apple-ios27.0', 'wrong Apple target')
    require('Apple clang' in build['compiler'], 'not built with the selected Apple compiler')
    require(all(x['exit_code'] == 0 for x in build['records'] + build.get('optional_compilations', [])),
            'an actual target unit failed compilation')
    require(sha(args.archive.read_bytes()) == build['archive_sha256'], 'archive differs from actual build report')
    require(build['original_abi'] == original['profile'], 'archive uses another original base profile')
    raw = args.native.read_bytes()
    require(struct.unpack_from('<4I', raw)[:2] == (0xfeedfacf, 0x100000c) and
            struct.unpack_from('<I', raw, 8)[0] & 0xffffff == 2, 'native is not arm64e')
    image = Image(raw)
    fix = image.fixups()
    require(fix, 'actual native chained-fixup metadata is required')
    names = {}
    for address, symbols in image.symbols().items():
        for name in symbols:
            names.setdefault(name, []).append(address)
    def symbol(name):
        require(len(names.get(name, [])) == 1, 'missing or ambiguous native symbol: ' + name)
        return names[name][0]
    base = symbol('__ZTV9IOService') + 16
    owned = symbol('__ZTV14AGXAccelerator') + 16
    slots = [fix.get(owned + i * 8) for i in range(168)]
    parent = [fix.get(base + i * 8) for i in range(168)]
    require(all(slots) and all(parent), 'owned/base native vtable is incomplete')
    require(owned + 168 * 8 not in fix and image.read(owned + 168 * 8, 8) == bytes(8),
            'owned vtable is not exactly 168 entries')
    inherited_contract = [tuple(x[1:]) for x in original['slots']]
    require([x[1:] for x in slots] == inherited_contract, 'native-to-original virtual PAC contract mismatch')
    require([x[1:] for x in parent] == inherited_contract, 'native IOService PAC contract mismatch')
    changed = [i for i, (x, y) in enumerate(zip(slots, parent)) if x[0] != y[0]]
    require(len(changed) == 7 and {0, 1, 7}.issubset(changed), 'unexpected owned operational overrides')
    by_address = image.symbols()
    overrides = {}
    for i in changed:
        labels = by_address.get(slots[i][0], [])
        require(any(x.startswith(('__ZN14AGXAccelerator', '__ZNK14AGXAccelerator')) for x in labels),
                'owned override points outside the compiled AGXAccelerator class')
        overrides[str(i)] = labels
    size_at = symbol('_native_adreno_accelerator_instance_size')
    code = image.read(size_at, 16)
    require(struct.pack('<I', 0x52801100) in code and struct.pack('<I', 0xd65f03c0) in code,
            'compiled instance size is not 136')
    init = symbol('__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp')
    early = [fix[at][0] for s in image.sections if s['name'] == '__mod_init_func'
             for at in range(s['va'], s['va'] + s['size'], 8) if at in fix]
    require(init not in early, 'accelerator initializer still runs before original IOGPUFamily')
    absolute = image.absolute_symbols()
    branches = []
    for name, expected in build['bindings'].items():
        target = int(expected, 16)
        if name.endswith('gMetaClassE'):
            require(absolute.get(name) == target, 'original metaclass is not the fixed collection symbol')
            continue
        require(absolute.get(name + '.original') == target, 'original target is not N_ABS collection address')
        address = symbol(name)
        bti, branch = struct.unpack('<2I', image.read(address, 8))
        require(bti == 0xd503245f and branch & 0xfc000000 == 0x14000000, 'import must use BTI/B')
        immediate = branch & 0x3ffffff
        if immediate & 0x2000000:
            immediate -= 0x4000000
        require(address + 4 + immediate * 4 == target, 'native original import branch target differs')
        branches.append(dict(symbol=name, source=hex(address), target=hex(target)))
    slots_fw = [s for s in image.sections if s['name'] == '__nezgfw']
    require(len(slots_fw) == 1 and slots_fw[0]['size'] == 262144, 'firmware slot extent differs')
    resource = image.read(slots_fw[0]['va'], slots_fw[0]['size'])
    if args.firmware_dir:
        path = Path(__file__).with_name('finalize-adreno840-firmware.py')
        spec = importlib.util.spec_from_file_location('firmware', path)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        expected, _ = module.make_pack(args.firmware_dir)
        require(resource == expected, 'native private resource is not the exact qualified A840 pack')
    else:
        require(resource == bytes(262144), 'unaccounted-for firmware bytes in source-only native')
    report = dict(native_sha256=sha(raw), native_bytes=len(raw), archive_sha256=build['archive_sha256'],
                  target=build['target'], original_profile=original['profile'],
                  instance_bytes=136, native_and_original_authenticated_slots=168,
                  native_overrides=overrides, early_accelerator_initializer=False,
                  fixed_original_branches=branches, firmware_present=bool(args.firmware_dir),
                  firmware_sha256=sha(resource), trace_source_id=build['trace_source_id'],
                  strict_fileset_qualification_still_required=True, hardware_verified=False,
                  private_Apple_userclient_qualified=False)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    with args.out.open('x') as stream:
        stream.write(json.dumps(report, indent=2) + '\n')
    print('PASS: actual arm64e archive and 168-slot accelerator ABI; firmware present:', bool(args.firmware_dir))


if __name__ == '__main__':
    main()
