#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""n5-metal: the staged AGXAccelerator (UniXNU drivers/Adreno740/NativeAdrenoAccelerator.cpp, ae68700) for nezha.

Same recipe as UniXNU scripts/build-adreno740-accelerator.py: compiled from the IOPlatformExpert compile record against the
audited original IOAcceleratorES base (scripts/data/ioaccelerator-base-abi.json: exact constructor, destructor and metaclass
addresses), static initializer staged out of __mod_init_func (nezha_macho_late.py instead of brew llvm-objcopy), so
NezhaAdrenoGpu.cpp (nezha_metal_publish, port of UniXNU-sheng GpuPowerProbe.cpp publishMetal) runs it after loading the
original IOGPUFamily. Its newUserClient calls native_adreno_new_user_client, which NezhaAdrenoGpu.cpp provides over
data-a-live's AGXDeviceUserClient (same open type 0x4147 and NTNL tunnel as upstream's). Writes
build/nezha-gpu/accelerator/{NativeAdrenoAccelerator.late.o,original-bindings.o}; nezha-gpu.py archives them.
"""
import json
from pathlib import Path
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/nezha-gpu/accelerator'
FW = Path('/home/hua/nezha-work/UniXNU')   # drivers/Adreno740, AdrenoMetal, scripts/data are not linked into the tree
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))
sys.path.insert(0, str(ROOT / 'scripts'))
from native_prelink import macho  # noqa: E402
import nezha_macho_late  # noqa: E402


def build():
    OUT.mkdir(parents=True, exist_ok=True)
    plan = json.loads((FW / 'scripts/data/ioaccelerator-base-abi.json').read_text())
    if plan['operational_overrides'] or plan['instance_bytes'] != 136 or plan['virtual_entries'] != 168:
        raise SystemExit('The audited original base is not the expected 136-byte, 168-entry class without operational overrides')
    text = (FW / 'drivers/Adreno740/NativeAdrenoAccelerator.cpp').read_text()
    old = '#include "../NativeMetal/OriginalAcceleratorABI.h"'
    if text.count(old) != 1:
        raise SystemExit('NativeAdrenoAccelerator.cpp changed: ABI include')
    source = OUT / 'NativeAdrenoAccelerator.cpp'
    source.write_text(text.replace(old, '#include "%s"' % (FW / 'drivers/AdrenoMetal/OriginalAcceleratorABI.h')))
    record = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
                        .read_text().strip().rstrip(','))
    obj = OUT / 'NativeAdrenoAccelerator.o'
    cmd, i, args = [], 0, record['arguments']
    while i < len(args):
        v = args[i]
        if v == record['file']:
            cmd.append(str(source))
        elif v == '-o':
            cmd += ['-o', str(obj)]
            i += 1
        elif v in ('-MF', '-MJ'):
            i += 1
        elif v == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not v.startswith('-W') and v not in ('-MD', '-MP'):
            cmd.append(v)
        i += 1
    cmd += ['-Wall', '-Wno-unused-parameter', '-Wno-unnecessary-virtual-specifier', '-Wno-overloaded-virtual',
            '-I', str(ROOT / '.cache/xnu-work/osfmk')]
    subprocess.run(cmd, cwd=record['directory'], check=True)
    raw = obj.read_bytes()
    im = macho(raw)
    st = next(p for c, p, _ in im['commands'] if c == 2)
    at, count, strings, _ = struct.unpack_from('<4I', raw, st + 8)
    undefined = set()
    for k in range(count):
        ix, kind, _, _, _ = struct.unpack_from('<IBBHQ', raw, at + k * 16)
        name = raw[strings + ix:raw.index(b'\0', strings + ix)].decode()
        if kind == 1 and 'IOAcceleratorES' in name:
            undefined.add(name)
    bindings = {'__ZN15IOAcceleratorESC2EPK11OSMetaClass': int(plan['protected_compatible_constructor_aliases'][0], 16),
                '__ZN15IOAcceleratorESD2Ev': int(plan['nondeleting_destructor'], 16),
                '__ZN15IOAcceleratorES10gMetaClassE': int(plan['metaclass'], 16)}
    if undefined - set(bindings) or not undefined & set(bindings):
        raise SystemExit('Unexpected original-base imports: %s' % sorted(undefined - set(bindings)))
    asm = OUT / 'original-bindings.S'
    asm.write_text(''.join(f'.globl {n}\n.set {n}, {a:#x}\n' for n, a in sorted(bindings.items()) if n in undefined))
    sdk = subprocess.check_output(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
    subprocess.run(['xcrun', 'clang', '-target', 'arm64-apple-ios17.0', '-isysroot', sdk, '-c', str(asm), '-o',
                    str(OUT / 'original-bindings.o')], check=True)
    late = OUT / 'NativeAdrenoAccelerator.late.o'
    nezha_macho_late.stage(obj, late, '__GLOBAL__sub_I_NativeAdrenoAccelerator.cpp')
    return [late, OUT / 'original-bindings.o']


if __name__ == '__main__':
    print(build())
