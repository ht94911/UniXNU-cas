#!/usr/bin/env python3
"""Fill a new native kernel's owned audio slot using the existing private-input convention.

Local only, before strict fileset prelink and the normal crypto-HMAC step.
Uses the same kc_image parser and file-backed section checks as A840 firmware.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys

CAPACITY = 34 * 1024 * 1024


def require(value, message):
    if not value:
        raise ValueError(message)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--kernel', type=Path, required=True)
    p.add_argument('--expected-native-sha256', required=True)
    p.add_argument('--input-pack', type=Path, required=True)
    p.add_argument('--input-lock', type=Path, required=True)
    p.add_argument('--prelink-tools', type=Path, required=True)
    p.add_argument('--out', type=Path, required=True)
    a = p.parse_args()
    report_path = a.out.with_suffix(a.out.suffix + '.audio-inputs.json')
    require(not a.out.exists() and not report_path.exists() and a.out.resolve() != a.kernel.resolve(), 'output and report must be new files')
    lock = json.loads(a.input_lock.read_text())
    pack = a.input_pack.read_bytes()
    require(lock['actual_C_parser_passed'] and lock['both_firmware_families_metadata_exact'], 'private input parser result missing')
    require(sha(pack) == lock['pack_sha256'] and len(pack) == lock['pack_bytes'] <= CAPACITY, 'input pack identity differs')
    require(pack[:8] == b'PANDFW01' and struct.unpack_from('<II', pack, 8) == (63, 0), 'expected complete audio input pack')
    require(len(lock['files']) == 63, 'incomplete file identities')
    previous = 4096
    for i, record in enumerate(lock['files']):
        name, at, size = struct.unpack_from('<48sQQ', pack, 16 + 64 * i)
        require(name == record['name'].encode().ljust(48, b'\0'), 'input file name mismatch')
        require(at == previous and size == record['bytes'] and size <= len(pack) - at, 'input file range mismatch')
        require(sha(pack[at:at + size]) == record['sha256'], 'input file identity differs')
        previous = (at + size + 4095) & ~4095
    require(previous == len(pack), 'input pack trailing layout differs')
    raw = a.kernel.read_bytes()
    require(sha(raw) == a.expected_native_sha256, 'native kernel identity differs')
    require(len(raw) >= 32, 'truncated kernel')
    magic, cpu, subtype, kind = struct.unpack_from('<4I', raw)
    require((magic, cpu, subtype & 0xffffff, kind) == (0xfeedfacf, 0x100000c, 2, 2), 'expected standalone arm64e native kernel')
    sys.path.insert(0, str(a.prelink_tools.resolve()))
    from kc_image import Image
    image = Image(raw)
    slots = [s for s in image.sections if s['segment'] == '__DATA_CONST' and s['name'] == '__nezaudio']
    require(len(slots) == 1 and slots[0]['size'] == CAPACITY and not slots[0]['va'] % 4096, 'audio section identity or alignment differs')
    slot = slots[0]
    symbols = {}
    for address, names in image.symbols().items():
        for name in names:
            symbols.setdefault(name, []).append(address)
    require(symbols.get('_nezha_audio_inputs') == [slot['va']], 'audio input section has no unique owner')
    sizes = symbols.get('_nezha_audio_inputs_size', [])
    require(len(sizes) == 1 and struct.unpack('<Q', image.read(sizes[0], 8))[0] == CAPACITY, 'runtime input capacity differs')
    offset = image.offset(slot['va'], CAPACITY)
    require(raw[offset:offset + CAPACITY] == bytes(CAPACITY), 'refuse an already-filled input section')
    data = raw[:offset] + pack.ljust(CAPACITY, b'\0') + raw[offset + CAPACITY:]
    require(len(data) == len(raw) and data[:offset] == raw[:offset] and data[offset + CAPACITY:] == raw[offset + CAPACITY:], 'non-input bytes changed')
    a.out.parent.mkdir(parents=True, exist_ok=True)
    with a.out.open('xb') as f:
        f.write(data)
    report = dict(input_native_sha256=sha(raw), output_native_sha256=sha(data), input_pack_sha256=sha(pack),
                  input_bytes=len(pack), section_bytes=CAPACITY, section_va=hex(slot['va']),
                  non_input_bytes_unchanged=True, private_local_only=True, strict_prelink_and_HMAC_required=True,
                  hardware_verified=False, phone_operations=False)
    with report_path.open('x') as f:
        f.write(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
