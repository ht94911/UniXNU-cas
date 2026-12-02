#!/usr/bin/env python3
"""Fill the sensor input section locally before normal strict prelink and HMAC."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys

CAPACITY = 8 * 1024 * 1024


def require(ok, message):
    if not ok:
        raise ValueError(message)


def sha(raw):
    return hashlib.sha256(raw).hexdigest()


def finalize(raw, expected, bundle, manifest, image_type):
    require(sha(raw) == expected, 'native sensor input kernel changed')
    require(manifest['actual_C_parser_passed'] and manifest['section_bytes'] == CAPACITY and
            sha(bundle) == manifest['bundle_sha256'] and len(bundle) == manifest['bundle_bytes'],
            'private sensor bundle has no matching actual C parser qualification')
    require(len(bundle) <= CAPACITY and not len(bundle) % 512, 'sensor input exceeds ustar slot')
    magic, cpu, subtype, kind = struct.unpack_from('<4I', raw)
    require((magic, cpu, subtype & 0xffffff, kind) == (0xfeedfacf, 0x100000c, 2, 2),
            'sensor finalization requires a native arm64e MH_EXECUTE kernel')
    image = image_type(raw)
    slots = [s for s in image.sections if s['segment'] == '__DATA_CONST' and s['name'] == '__nezsensor']
    require(len(slots) == 1 and slots[0]['size'] == CAPACITY and not slots[0]['va'] % 4096,
            'native sensor section size or alignment differs')
    slot = slots[0]
    addresses = [address for address, names in image.symbols().items() if '_nezha_sensor_inputs' in names]
    require(addresses == [slot['va']], 'one exact native sensor section owner required')
    offset = image.offset(slot['va'], CAPACITY)
    require(raw[offset:offset + CAPACITY] == bytes(CAPACITY), 'sensor input section already filled')
    data = raw[:offset] + bundle.ljust(CAPACITY, b'\0') + raw[offset + CAPACITY:]
    require(len(data) == len(raw) and data[:offset] == raw[:offset] and data[offset + CAPACITY:] == raw[offset + CAPACITY:],
            'sensor finalization changed bytes outside its owned section')
    return data, dict(input_native_sha256=expected, output_native_sha256=sha(data),
                      bundle_sha256=sha(bundle), bundle_bytes=len(bundle), section_bytes=CAPACITY,
                      section_va=hex(slot['va']), non_input_bytes_unchanged=True, private_local_only=True,
                      actual_C_parser_passed=True, strict_prelink_and_HMAC_required=True,
                      hardware_verified=False, phone_operations=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--expected-native-sha256', required=True)
    parser.add_argument('--bundle', type=Path, required=True)
    parser.add_argument('--bundle-manifest', type=Path, required=True)
    parser.add_argument('--prelink-tools', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    report = args.out.with_suffix('.macho.sensor-inputs.json')
    require(not args.out.exists() and not report.exists() and args.out.resolve() != args.kernel.resolve(),
            'sensor finalized output and report must be new files')
    sys.path.insert(0, str(args.prelink_tools.resolve()))
    from kc_image import Image
    data, proof = finalize(args.kernel.read_bytes(), args.expected_native_sha256, args.bundle.read_bytes(),
                           json.loads(args.bundle_manifest.read_text()), Image)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(data)
    report.write_text(json.dumps(proof, indent=2) + '\n')
    print(json.dumps(proof, indent=2))


if __name__ == '__main__':
    main()
