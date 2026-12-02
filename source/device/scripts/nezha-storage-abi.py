#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run UniXNU scripts/audit-storage-interface.py on Linux without its QEMU/gdb runtime record.

The upstream audit compiles the public Darwin 23 IOBlockStorageDevice.cpp with this kernel's compile record,
identifies the original IOStorageFamily dispatch table, protected constructor, base destructor and metaclass
in a prelinked reference kernel (build/xnu-prelink/native-apfs-load-positive.macho, see
nezha-reference-kernels.py) and writes build/storage-abi/interface-audit.json, which
build-virtio-mmio-bindings.py turns into the original-class bindings of RamBlock and VirtioMmioBlock.

Its last block reads build/darwinboot-storage-native-metadata/gdb-stop.json, a QEMU/gdb snapshot of the live
original metaclasses and TCR_EL1 that upstream does not distribute (and build/image4-ignition/
aes-interface-audit.json, used only for that block). umi bypasses exactly such runtime records in its
generated-tree copies of the audits; so does this script: it runs a copy of the upstream audit (in
build/storage-abi/, the shared checkout is untouched) with that block replaced by static facts, and marks
the record with runtime_metadata_bypassed. Every static check (public source revision, compiled class
size and dispatch shape, original executable hash, unique dispatch table, 176 kernel bindings, constructor
and destructor forms, metaclass getter) still runs, plus a static check of the original metaclass
construction (class size 0x90 passed to OSMetaClass::OSMetaClass) in place of the live readback.
"""
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
UPSTREAM = ROOT / 'scripts/audit-storage-interface.py'
OUT = ROOT / 'build/storage-abi'

LIVE_START = "d = json.loads((ROOT / 'build/darwinboot-storage-native-metadata/gdb-stop.json').read_text())"
LIVE_END = "'Live translation is not native 4K')\n"
STATIC = '''# cas: the QEMU/gdb live metadata record is not distributed (see scripts/nezha-storage-abi.py). Static substitute:
# the original IOStorageFamily static initializer must construct this metaclass with class size 0x90.
def callee_names(address):
    try:
        return thunk_names(address)
    except SystemExit:
        return exports.get(address, [])


def static_metaclass_size(meta):
    hits = []
    for at in range(text['va'], text['va'] + text['size'] - 4 * 24, 4):
        a, b = struct.unpack('<2I', read(at, 8))
        if a & 0x9f00001f != 0x90000000 or b & 0xffc003ff != 0x91000000:
            continue
        immediate = ((a >> 5 & 0x7ffff) << 2) | (a >> 29 & 3)
        if immediate & 0x100000:
            immediate -= 0x200000
        if (at & ~4095) + immediate * 4096 + (b >> 10 & 4095) != meta:
            continue
        window = struct.unpack('<20I', read(at + 8, 80))
        size = None
        for index, word in enumerate(window):
            if word & 0xffe0001f == 0x52800003:          # mov w3, #imm16
                size = word >> 5 & 0xffff
            if word & 0xfc000000 == 0x94000000 and size is not None:
                target = relative_branch(at + 8 + index * 4, word)
                hits.append((at, size, callee_names(target)))
                break
    return hits


static_hits = static_metaclass_size(meta)
require(any(size == 0x90 and '__ZN11OSMetaClassC2EPKcPKS_j' in names for _, size, names in static_hits),
        'Original metaclass is not statically constructed with class size 0x90')
r = {}
'''


def generate():
    text = UPSTREAM.read_text()
    start = text.index(LIVE_START)
    end = text.index(LIVE_END, start) + len(LIVE_END)
    text = text[:start] + STATIC + text[end:]
    replacements = [
        ("subprocess.check_output(['xcrun', 'dwarfdump', '--name=IOBlockStorageDevice', '--show-children', obj_path], text=True)",
         "subprocess.check_output(['llvm-dwarfdump', '--name=IOBlockStorageDevice', '--show-children', obj_path], text=True)"),
        ("ROOT = Path(__file__).resolve().parents[1]", f"ROOT = Path({str(ROOT)!r})"),
        ("live_instance_sizes=dict(IOBlockStorageDevice=0x90, IOService=0x88), live_native_4k=True,",
         "live_instance_sizes=dict(IOBlockStorageDevice=0x90, IOService=0x88), live_native_4k=True,\n"
         "              runtime_metadata_bypassed=True, runtime_bypass_reason='no distributed QEMU/gdb snapshot; '\n"
         "              'native 4 KiB comes from the BCM2837 kernel configuration, class size 0x90 from the original static initializer',\n"
         "              static_metaclass_constructions=[dict(at=hex(a), size=hex(s), callee=n) for a, s, n in static_hits],"),
    ]
    for old, new in replacements:
        if text.count(old) != 1:
            raise SystemExit(f'scripts/audit-storage-interface.py changed; cannot adapt: {old[:60]}...')
        text = text.replace(old, new)
    OUT.mkdir(parents=True, exist_ok=True)
    script = OUT / 'audit-storage-interface.cas.py'
    script.write_text(text)
    return script


def main():
    script = generate()
    subprocess.run([sys.executable, script], check=True)
    audit = json.loads((OUT / 'interface-audit.json').read_text())
    print('storage ABI audit:', OUT / 'interface-audit.json', 'candidate', audit['candidate_sha256'],
          'static metaclass constructions', audit['static_metaclass_constructions'])


if __name__ == '__main__':
    main()
