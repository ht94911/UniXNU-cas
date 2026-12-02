#!/usr/bin/env python3
"""Check the selected original IOAcceleratorES contract in the exact iPhone KC.

Addresses below are independently located through its named class initializer,
metaclass getter, constructor vptr stores, and authenticated import stubs.
No native slide or pre-existing native mapping is an input.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys

SHA = 'd99b7719ad4b367db264a7682806aecaf6e0621c6761d07325a58337319d4238'
ES_VTABLE = 0xfffffff007fe9e10
SERVICE_VTABLE = 0xfffffff007c60fc8
META = 0xfffffff00af02018
C2 = [0xfffffff009950cf0, 0xfffffff009950d28]
D2 = 0xfffffff009950d60
GET_META = 0xfffffff009950dd0


def require(value, why):
    if not value:
        raise ValueError(why)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--donor', type=Path, required=True)
    parser.add_argument('--prelink-tools', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    sys.path.insert(0, str(args.prelink_tools.resolve()))
    from kc_image import Image, scan
    raw = args.donor.read_bytes()
    require(hashlib.sha256(raw).hexdigest() == SHA, 'wrong iPhone14,4/24A446 donor')
    image = Image(raw)
    require(image.base == 0xfffffff007004000, 'unexpected collection coordinate system')
    gpu = Image(raw, image.entries['com.apple.iokit.IOGPUFamily'][1])
    fix = image.fixups()
    slots = [fix.get(ES_VTABLE + i * 8) for i in range(168)]
    parent = [fix.get(SERVICE_VTABLE + i * 8) for i in range(168)]
    require(all(slots) and all(parent), 'incomplete original base vtables')
    require(ES_VTABLE + 168 * 8 not in fix and image.read(ES_VTABLE + 168 * 8, 8) == bytes(8),
            'IOAcceleratorES table does not end at 168 entries')
    changes = [i for i, (a, b) in enumerate(zip(slots, parent)) if a[0] != b[0]]
    require(changes == [0, 1, 7], 'original accelerator has operational overrides')
    require(all(a[1:] == b[1:] for a, b in zip(slots, parent)), 'inherited PAC contract mismatch')
    require(all(a[1] == 1 and a[2] == 0 and a[4] == 1 for a in slots), 'unexpected virtual pointer authentication')
    require(slots[7][0] == GET_META, 'wrong metaclass getter slot')
    require(gpu.cstring(0xfffffff00782981d) == 'IOAcceleratorES', 'original class identity')
    require(fix[0xfffffff007fee4f8][0] == 0xfffffff00ad78758, 'wrong IOService parent metaclass')
    init = gpu.read(0xfffffff009955ac8, 0x78)
    require(struct.pack('<I', 0x52801103) in init, 'initializer does not register 0x88-byte instance')
    _, refs, _ = scan(init, 0xfffffff009955ac8)
    for target in [META, 0xfffffff00782981d, 0xfffffff007fee4f8]:
        require(any(ref[1] == target for ref in refs), 'class initializer lost identity/parent/owner')

    def imported(stub, target):
        code = image.read(stub, 16)
        _, refs, _ = scan(code, stub)
        require(len(refs) == 1 and refs[0][1] in fix, 'import stub not uniquely resolved')
        ptr = fix[refs[0][1]]
        require(ptr == (target, 1, 0, 0, 1), 'wrong authenticated base import')
        require(code[-4:] == bytes.fromhex('110a1fd7'), 'base import must tail-call through BRAA')

    imported(0xfffffff009964420, 0xfffffff00a908858)  # IOService::IOService(const OSMetaClass *)
    imported(0xfffffff009964430, 0xfffffff00a9088b0)  # IOService::~IOService()
    code_hashes = {}
    for address in C2:
        code = gpu.read(address, 56)
        calls, refs, _ = scan(code, address)
        require(len(calls) == 1 and calls[0][1:] == (0xfffffff009964420, True), 'wrong protected constructor call')
        require(any(r[1] == ES_VTABLE - 16 for r in refs), 'constructor installs another vtable')
        require(bytes.fromhex('10420091f10300aa31b4f9f2300ac1da100000f9') in code,
                'constructor vptr must use address point +16, DA key and cda1 diversity')
        code_hashes[hex(address)] = hashlib.sha256(code).hexdigest()
    calls, _, _ = scan(gpu.read(D2, 8), D2)
    require(calls == [(D2 + 4, 0xfffffff009964430, False)], 'wrong non-deleting destructor')
    _, refs, _ = scan(gpu.read(GET_META, 16), GET_META)
    require(refs == [(GET_META + 8, META, 'add')], 'metaclass getter owner differs')
    profile = {
        'kernelcache_sha256': SHA, 'product': 'iPhone14,4', 'build': '24A446',
        'collection_slide': '0x0', 'metaclass': hex(META), 'instance_bytes': 136,
        'virtual_entries': 168, 'operational_overrides': [], 'metadata_overrides': changes,
        'protected_compatible_constructor_aliases': [hex(v) for v in C2],
        'nondeleting_destructor': hex(D2), 'get_meta_class': hex(GET_META),
        'original_vtable_address_point': hex(ES_VTABLE),
        'native_class_and_link_qualification_required': True,
    }
    report = {'profile': profile, 'original_parent_slots_equal': 168,
              'original_operational_targets_equal': 165, 'constructor_sha256': code_hashes,
              'slots': [[hex(a[0]), *a[1:]] for a in slots],
              'raw_original_IOGPU_userclient_used': False,
              'request_path': 'NativeAdrenoABI through the source IOUserClient; no private Apple userclient layout',
              'IOSurface_path': 'prepared owner memory import; existing055 original Legacy adapter retained',
              'hardware_verified': False, 'native_compiled_verified': False}
    args.out.mkdir(parents=True, exist_ok=True)
    (args.out / 'report.json').write_text(json.dumps(report, indent=2) + '\n')
    (args.out / 'ioaccelerator-base-iphone-24A446.json').write_text(json.dumps(profile, indent=2) + '\n')
    print('PASS: actual iPhone base identity, constructor/destructor imports, vptr authentication and 168 original slots; native/runtime checks pending')


if __name__ == '__main__':
    main()
