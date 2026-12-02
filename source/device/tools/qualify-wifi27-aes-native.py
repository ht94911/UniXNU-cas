#!/usr/bin/env python3
"""Check actual linked AES dispatch and its existing original-adapter relocation."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--native', type=Path, required=True)
p.add_argument('--artifacts', type=Path, required=True)
p.add_argument('--prelink-tools', type=Path, required=True)
p.add_argument('--prelinked', type=Path)
p.add_argument('--link-report', type=Path)
p.add_argument('--out', type=Path, required=True)
a = p.parse_args()
sys.path.insert(0, str(a.prelink_tools))
from kc_image import Image, signed

def require(value, reason):
    if not value:
        raise SystemExit(reason)

def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

root = Path(__file__).resolve().parents[1]
fixture = root / 'scripts/aes-iphone-24A446.json'
abi = json.loads(fixture.read_text())
record = json.loads((a.artifacts / 'iphone-build-report.json').read_text())
require(record['fixture_sha256'] == sha(fixture) and record['compiled_PAC_slots'] == 181 and
        record['compiled_symbols_match'] and record['late_no_mod_init'], 'Incomplete compiled AES qualification')
require(record['native_object_sha256'] == sha(a.artifacts / 'NativeAES.o') and
        record['bootstrap_object_sha256'] == sha(a.artifacts / 'NativeAESBootstrap.o') and
        record['archive_sha256'] == sha(a.artifacts / 'libSoftwareAES.a'), 'AES artifact hash mismatch')
native = Image(a.native.read_bytes())
symbols = {name: address for address, names in native.symbols().items() for name in names}
absolute = native.absolute_symbols()
fixups = native.fixups()
table = symbols['__ZTV9NativeAES'] + 16
image = native
translate = lambda x: x
if a.prelinked:
    require(a.link_report is not None, 'Final dispatch needs its strict prelink report')
    link = json.loads(a.link_report.read_text())
    require(link['mapping_complete'] and not link['allow_missing'] and not link['missing'] and not link['stubbed'],
            'AES candidate has unresolved/stubbed prelink imports')
    # The final package may add its separately qualified POST/observer data;
    # pointer checking below uses its actual bytes rather than the old SHA.
    layout = list(link['statistics']['segment_layout'].values())
    def translate(x):
        owners = [s for s in layout if int(s['old'], 16) <= x < int(s['old'], 16) + int(s['size'], 16)]
        require(len(owners) == 1, 'Native address has no unique final segment')
        s = owners[0]
        return x - int(s['old'], 16) + int(s['new'], 16)
    image = Image(a.prelinked.read_bytes())
    fixups = image.fixups()
    table = translate(table)
overrides = {0, 1, 7, 86, 111, 117, 168, 169, 170, 171, 172}
for i in range(181):
    pointer = fixups[table + 8 * i]
    require(pointer[1:] == (1, 0, int(abi['slots'][i][1], 16), 1), f'Linked AES slot {i} authentication differs')
    name = abi['slot_names'][i]
    if i in overrides:
        name = name.replace('16IOAESAccelerator', '9NativeAES')
    require(pointer[0] == translate(symbols[name]), f'Linked AES slot {i} target differs: {name}')
checked = []
for name, value in record['bindings'].items():
    target = int(value, 16)
    require(abi['bindings'].get(name) == value, 'Unqualified original AES binding')
    if name.endswith('10gMetaClassE'):
        require(absolute.get(name) == target, 'Native original metaclass alias differs')
        continue
    require(absolute.get(name + '.original') == target, 'Original adapter target does not match its N_ABS symbol')
    start = translate(symbols[name])
    bti, branch = struct.unpack('<II', image.read(start, 8))
    require(bti == 0xd503245f and branch & 0xfc000000 == 0x14000000 and
            start + 4 + signed(branch & 0x3ffffff, 26) * 4 == target,
            'Native original adapter relocation changed: ' + name)
    checked.append(name)
superclass = translate(symbols['__ZN9NativeAES10superClassE'])
expected_superclass = int(abi['bindings']['__ZN16IOAESAccelerator10gMetaClassE'], 16)
# ld resolves the original N_ABS data alias as a fixed literal, which does
# not need a native slide. Accept its exact full address, never a masked or
# guessed pointer; check the same value again after final file compaction.
superclass_encoding = 'chained' if superclass in fixups else 'fixed-N_ABS-literal'
actual_superclass = fixups[superclass][0] if superclass in fixups else struct.unpack('<Q', image.read(superclass, 8))[0]
require(actual_superclass == expected_superclass,
        'NativeAES does not inherit the genuine original AES metaclass')
required = ['_native_aes_bootstrap_stage', '_native_aes_bootstrap_status', '_native_aes_kat_status',
            '_native_aes_interface_status', '_native_aes_registered', '_native_aes_completed',
            '_native_aes_unsupported_key', '__ZN18NativeAESBootstrap5startEP9IOService',
            '__ZN9NativeAES5startEP9IOService']
require(all(n in symbols for n in required), 'AES initialization or runtime self-tests are missing')
report = dict(passed=True, native_sha256=sha(a.native),
              examined_sha256=sha(a.prelinked or a.native), compiled_PAC_slots=181,
              actual_dispatch_targets_checked=181, actual_original_branches_checked=checked,
              source_superclass_is_original=True, fixture_sha256=sha(fixture),
              superclass_encoding=superclass_encoding,
              phase='fileset' if a.prelinked else 'native',
              runtime_symbols={n: hex(translate(symbols[n])) for n in required},
              runtime_crypto_passed=False, phone_operations=False)
a.out.parent.mkdir(parents=True, exist_ok=True)
a.out.write_text(json.dumps(report, indent=2) + '\n')
print('PASS: actual linked AES181-slot PAC/targets, genuine original superclass and ' + str(len(checked)) + ' relocated adapters')
