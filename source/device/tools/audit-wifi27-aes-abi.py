#!/usr/bin/env python3
"""Qualify the actual 24A446 AES superclass, constructor and authenticated slots.

This consumes local donor evidence. Its generated binding fixture contains only
interface addresses, PAC metadata and hashes, as the existing HID fixture does.
It neither emits a donor binary nor changes the original security extensions.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys

SHA = 'd99b7719ad4b367db264a7682806aecaf6e0621c6761d07325a58337319d4238'
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--kernelcache', type=Path, required=True)
p.add_argument('--map', type=Path, required=True)
p.add_argument('--prelink-tools', type=Path, required=True)
p.add_argument('--out', type=Path, required=True)
a = p.parse_args()
sys.path.insert(0, str(a.prelink_tools))
from kc_image import Image, scan, signed

def require(value, reason):
    if not value:
        raise SystemExit(reason)

data = a.kernelcache.read_bytes()
require(hashlib.sha256(data).hexdigest() == SHA, 'Unqualified original kernelcache')
image = Image(data)
fixups = image.fixups()
family_name = 'com.apple.iokit.IOCryptoAcceleratorFamily'
family = Image(data, image.entries[family_name][1])
mapping = json.loads(a.map.read_text())
names = {int(k, 16): v['name'] for kind in ('functions', 'data') for k, v in mapping[kind].items()}

def words(va, count):
    return struct.unpack('<' + 'I' * count, image.read(va, count * 4))

def branch(va):
    word, = words(va, 1)
    require(word & 0x7c000000 == 0x14000000, 'Expected original direct branch')
    return va + signed(word & 0x3ffffff, 26) * 4

def stub(va):
    # Exact original authenticated import: ADRP x17; ADD; LDR x16; BRAA.
    code = image.read(va, 16)
    w = words(va, 4)
    require(w[0] & 0x9f00001f == 0x90000011 and w[1] & 0xffc003ff == 0x91000231 and
            w[2:] == (0xf9400230, 0xd71f0a11), 'Unqualified original import stub')
    _, refs, _ = scan(code, va)
    require(len(refs) == 1 and refs[0][2] == 'add', 'Import GOT address is not unique')
    target, auth, key, diversity, addrdiv = fixups[refs[0][1]]
    require((auth, key, diversity, addrdiv) == (1, 0, 0, 1), 'Original import authentication changed')
    return target

def getter(va):
    code = image.read(va, 16)
    w = words(va, 4)
    require(w[0] == 0xd503245f and w[1] & 0x9f00001f == 0x90000000 and
            w[2] & 0xffc003ff == 0x91000000 and w[3] == 0xd65f03c0,
            'Expected original BTI/address getter')
    _, refs, _ = scan(code, va)
    require(len(refs) == 1, 'Ambiguous original getter address')
    return refs[0][1]

vp, cp = 0xfffffff007fcd190, 0xfffffff007fcdfa0
aes = [fixups[vp + i * 8] for i in range(181)]
crypto = [fixups[cp + i * 8] for i in range(169)]
require(image.read(vp - 16, 16) == bytes(16) and vp + 181 * 8 not in fixups,
        'Original AES table boundary changed')
require(image.read(cp - 16, 16) == bytes(16) and cp + 169 * 8 not in fixups,
        'Original crypto parent table boundary changed')
require(all((r[1], r[2], r[4]) == (1, 0, 1) for r in aes + crypto), 'Original virtual PAC policy changed')
require(getter(aes[168][0]) == 0xfffffff00780eea4 and
        image.read(getter(aes[168][0]), 8) == b'AES-CBC\0', 'Wrong AES algorithm/table')
require(aes[168][3] == crypto[168][3] == 25751,
        'getAlgorithmName must retain the IOCryptoAccelerator declaring-class discriminator')
overridden = [0, 1, 7, 86, 111, 117]
require([i for i in range(168) if aes[i][0] != crypto[i][0]] == overridden,
        'Unexpected AES override of IOService/crypto methods')
require(all(aes[i][1:] == crypto[i][1:] for i in range(169)), 'Inherited virtual authentication changed')
require(all(aes[i][0] in names for i in range(168) if i not in overridden),
        'Unidentified inherited IOService method')
meta, parent_meta = getter(aes[7][0]), getter(crypto[7][0])
require((meta, parent_meta) == (0xfffffff00af00b78, 0xfffffff00af00c00), 'Original metaclass identities changed')
# Original OSMetaClass constructors carry both concrete size and ancestry.
for start, size, parent in ((0xfffffff0098ab120, 0x120, parent_meta),
                            (0xfffffff0098ae02c, 0x88, 0xfffffff00ad78758)):
    w = words(start, 13)
    require(w[8] == (0x52800003 | size << 5), 'Original metaclass instance size changed')
    require(names.get(stub(branch(start + 36))) == '__ZN11OSMetaClassC2EPKcPKS_j',
            'Original metaclass does not call the measured source-compatible constructor')
    _, refs, _ = scan(image.read(start, 40), start)
    found = [fixups[v][0] if kind == 'ldst' and v in fixups else v for _, v, kind in refs]
    require(parent in found, 'Original metaclass superclass changed')

constructors = (0xfffffff0098ab174, 0xfffffff0098ab1ac)
for start in constructors:
    w = words(start, 14)
    require(w[:4] == (0xd503245f, 0xd503237f, 0xa9bf7bfd, 0x910003fd) and
            branch(start + 16) == 0xfffffff0098ae080 and
            w[7:] == (0x91004210, 0xaa0003f1, 0xf2f9b431, 0xdac10a30,
                       0xf9000010, 0xa8c17bfd, 0xd65f0fff), 'Original AES protected constructor changed')
    _, refs, _ = scan(image.read(start + 20, 8), start + 20)
    require(refs[0][1] + 16 == vp, 'Original AES constructor uses another vtable')
require(names.get(stub(branch(0xfffffff0098ae090))) == '__ZN9IOServiceC2EPK11OSMetaClass',
        'Original crypto constructor does not forward to source IOService')
require(branch(0xfffffff0098ab1e8) == branch(0xfffffff0098ab1f0) == 0xfffffff0098ae0f0 and
        names.get(stub(branch(0xfffffff0098ae0f4))) == '__ZN9IOServiceD2Ev',
        'Original destructor chain changed')

method_names = {
    0: '__ZN16IOAESAcceleratorD1Ev', 1: '__ZN16IOAESAcceleratorD0Ev',
    7: '__ZNK16IOAESAccelerator12getMetaClassEv',
    86: '__ZN16IOAESAccelerator5startEP9IOService',
    111: '__ZNK16IOAESAccelerator11getWorkLoopEv',
    117: '__ZN16IOAESAccelerator20callPlatformFunctionEPK8OSSymbolbPvS3_S3_S3_',
    168: '__ZN16IOAESAccelerator16getAlgorithmNameEv',
    169: '__ZN16IOAESAccelerator10performAESEPvS0_P4taskyP7IOAESIV14IOAESOperationP12IOAESKeyDataPFvS0_iES0_',
    170: '__ZN16IOAESAccelerator10performAESEP18IOMemoryDescriptorS1_yP7IOAESIV14IOAESOperationP12IOAESKeyDatayyPFvPviES7_',
    171: '__ZN16IOAESAccelerator14isKeySupportedEj',
    172: '__ZN16IOAESAccelerator19getSupportedOptionsEv',
    173: '__ZN16IOAESAccelerator17performAESQuantumEP23IOAESAcceleratorCommand',
    174: '__ZN16IOAESAccelerator18completeAESQuantumEP23IOAESAcceleratorCommand',
    175: '__ZN16IOAESAccelerator19performImmediateAESEP23IOAESAcceleratorCommand',
    176: '__ZN16IOAESAccelerator18disableHardwareKeyEj',
    177: '__ZN16IOAESAccelerator17createSpecialKeysEv',
    178: '__ZN16IOAESAccelerator12_queueLockedEP23IOAESAcceleratorCommand',
    179: '__ZN16IOAESAccelerator13_startCommandEv',
    180: '__ZN16IOAESAccelerator12_completeAESEP23IOAESAcceleratorCommand',
}
bindings = {name: hex(aes[i][0]) for i, name in method_names.items()}
bindings.update({'__ZN16IOAESAcceleratorC2EPK11OSMetaClass': hex(constructors[0]),
                 '__ZN16IOAESAcceleratorD2Ev': '0xfffffff0098ab1e4',
                 '__ZN16IOAESAccelerator10gMetaClassE': hex(meta),
                 '__ZN19IOCryptoAccelerator10gMetaClassE': hex(parent_meta)})
wait = {}
for site, expected in ((0xfffffff008c17b18, '__ZN9IOService15serviceMatchingEPKcP12OSDictionary'),
                       (0xfffffff008c17b24, '__ZN9IOService22waitForMatchingServiceEP12OSDictionaryy')):
    target = stub(branch(site))
    require(names.get(target) == expected, 'AppleImage4 wait import changed')
    wait[hex(site)] = dict(target=hex(target), name=expected,
                          mapping=mapping['functions'][hex(target)]['how'])
require(words(0xfffffff008c17b20, 1)[0] == 0x92800001, 'AppleImage4 no longer passes UINT64_MAX')
report = dict(kernelcache_sha256=SHA, family=family_name, instance_size=0x120,
              parent_instance_size=0x88, vptr=hex(vp), virtual_entries=181,
              slots=[[hex(t), hex(div)] for t, auth, key, div, addrdiv in aes],
              slot_names=[method_names.get(i, names.get(r[0])) for i, r in enumerate(aes)],
              bindings=bindings, constructors=[hex(v) for v in constructors],
              inherited_io_service_slots=162, original_wait=wait,
              original_text_sha256=hashlib.sha256(family.read(
                  next(s['va'] for s in family.segments if s['name'] == '__TEXT_EXEC'),
                  next(s['filesize'] for s in family.segments if s['name'] == '__TEXT_EXEC'))).hexdigest(),
              actual_runtime_metadata_checked=False, aes_runtime_tested=False,
              original_code_modified=False, phone_operations=False)
a.out.parent.mkdir(parents=True, exist_ok=True)
a.out.write_text(json.dumps(report, indent=2) + '\n')
print('PASS: actual iPhone AES 181 PAC slots, 162 inherited methods, 0x120/0x88 ancestry, genuine C2/D2 and Image4 infinite wait')
