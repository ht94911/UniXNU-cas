#!/usr/bin/env python3
"""Publish the board's existing Wi-Fi address under MobileGestalt's ADT key.

Use the existing UniXNU ADT reader and encoder. The address is a private build
input already consumed by the WCN7860 driver; it is never embedded in source.
"""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import sys


def prepare(adt, framework, checker, output):
    spec = importlib.util.spec_from_file_location('wifi_identity_adt_reader', checker)
    reader = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(reader)
    sys.path.insert(0, str(framework / 'scripts'))
    from unixnu.devicetree import node

    original = adt.read_bytes()
    before = reader.parse_adt(original)
    chosen = '/device-tree/chosen'
    properties = before[chosen]
    address = properties.get('nezha-wifi-mac')
    if not address or len(address) != 6 or address[0] & 1 or not any(address):
        raise ValueError('Require the existing six-byte nonzero unicast board Wi-Fi address')
    key = 'mac-address-wifi0'
    if key in properties and properties[key] != address:
        raise ValueError('The standard Wi-Fi address disagrees with the existing board input')
    repaired = original
    if key not in properties:
        # Replace only the chosen property prefix. Its children, including the
        # pinned-file maps, retain their exact original bytes and order.
        children = sum(path.startswith(chosen + '/') and
                       '/' not in path[len(chosen) + 1:] for path in before)
        values = [(name, value) for name, value in properties.items() if name != 'name']
        prefix = struct.pack('<2I', len(properties), children) + node('chosen', values)[8:]
        replacement = struct.pack('<2I', len(properties) + 1, children) + \
            node('chosen', [*values, (key, address)])[8:]
        if original.count(prefix) != 1:
            raise ValueError('The existing chosen property prefix is not unique')
        repaired = original.replace(prefix, replacement, 1)
    expected = dict(before)
    expected[chosen] = dict(properties, **{key: address})
    if reader.parse_adt(repaired) != expected:
        raise ValueError('Wi-Fi identity preparation changed another ADT property')
    with output.open('xb') as stream:
        stream.write(repaired)
    digest = lambda data: hashlib.sha256(data).hexdigest()
    return dict(passed=True, ADT_before_sha256=digest(original), ADT_sha256=digest(repaired),
                ADT_bytes=len(repaired), added_bytes=len(repaired) - len(original),
                changed_property=chosen + '/' + key, address_bytes=6,
                address_matches_existing_driver_input=True,
                all_other_nodes_and_properties_preserved=True,
                source='UniXNU-sheng WifiProbe.cpp publishMac; original iPhone24A446 MobileGestalt chosen lookup',
                phone_operations=False, hardware_improvement_verified=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('adt', 'framework', 'checker', 'output', 'report'):
        parser.add_argument('--' + name, type=Path, required=True)
    args = parser.parse_args()
    report = prepare(args.adt, args.framework, args.checker, args.output)
    with args.report.open('x') as stream:
        stream.write(json.dumps(report, indent=2) + '\n')
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    main()
