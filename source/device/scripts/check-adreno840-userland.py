#!/usr/bin/env python3
"""Audit the fixed iOS27 plugin outputs locally, without executing them.

Reuses the CodeDirectory/page checks of UniXNU audit-target-userspace.py for
owner-built arm64e objects. This is neither a shader nor a phone test.
"""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import struct


def require(value, message):
    if not value:
        raise ValueError(message)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def signature(path, expected, special_files=None):
    data = path.read_bytes()
    require(sha(data) == expected['sha256'] and len(data) == expected['bytes'], 'CI file identity: ' + path.name)
    require(len(data) >= 32, 'Mach-O header')
    magic, cpu, subtype, kind, count, command_bytes = struct.unpack_from('<6I', data)
    require((magic, cpu, subtype & 0xffffff) == (0xfeedfacf, 0x100000c, 2), 'actual arm64e Mach-O')
    require(kind in (2, 6, 8) and command_bytes <= len(data) - 32 and count <= 4096, 'Mach-O command bounds')
    offset, sig, dependencies, image_uuid, deployment = 32, None, [], None, None
    for _ in range(count):
        require(offset + 8 <= 32 + command_bytes, 'load command header')
        command, size = struct.unpack_from('<II', data, offset)
        require(size >= 8 and size % 8 == 0 and offset + size <= 32 + command_bytes, 'load command size')
        if command == 0x19:
            require(size >= 72, 'segment command')
            va, vmsize, fileoff, filesize = struct.unpack_from('<4Q', data, offset + 24)
            require(va % 4096 == 0 and vmsize % 4096 == 0 and fileoff % 4096 == 0 and
                    fileoff <= len(data) and filesize <= len(data) - fileoff and filesize <= vmsize,
                    '4K mappable segment')
        elif command == 0x32:
            require(size >= 24 and deployment is None, 'unique build version')
            deployment = struct.unpack_from('<3I', data, offset + 8)
            require(deployment[:2] == (2, 27 << 16), 'iOS27 deployment')
        elif command == 0x1b:
            require(size == 24 and image_uuid is None, 'unique UUID')
            image_uuid = data[offset + 8:offset + 24].hex()
        elif command == 0x1d:
            require(size == 16 and sig is None, 'unique code signature')
            sigoff, sigsize = struct.unpack_from('<2I', data, offset + 8)
            require(sigoff <= len(data) and sigsize <= len(data) - sigoff, 'code signature range')
            sig = data[sigoff:sigoff + sigsize]
        elif command in (0xc, 0x80000018, 0x8000001f, 0x80000023):
            require(size >= 24, 'dylib command')
            start = struct.unpack_from('<I', data, offset + 8)[0]
            require(24 <= start < size, 'dylib name offset')
            name = data[offset + start:offset + size].split(b'\0', 1)[0].decode()
            dependencies.append({'path': name, 'weak': command == 0x80000018})
        offset += size
    require(offset == 32 + command_bytes and deployment and sig and image_uuid, 'complete signed Mach-O')
    require(image_uuid == expected['macho']['uuid'], 'actual LC_UUID differs')
    smagic, slength, entries = struct.unpack_from('>3I', sig)
    require(smagic == 0xfade0cc0 and 12 + entries * 8 <= slength <= len(sig), 'signature superblob')
    directories = []
    for index in range(entries):
        slot, start = struct.unpack_from('>2I', sig, 12 + index * 8)
        require(12 + entries * 8 <= start <= slength - 8, 'signature entry offset')
        blob_magic, length = struct.unpack_from('>2I', sig, start)
        require(8 <= length <= slength - start, 'signature entry length')
        if blob_magic != 0xfade0c02:
            continue
        directory = sig[start:start + length]
        require(length >= 44, 'CodeDirectory header')
        version, flags, hashoff, identoff, special, codeslots, limit = struct.unpack_from('>7I', directory, 8)
        hashsize, hashtype, _, pageshift = struct.unpack_from('4B', directory, 36)
        if version >= 0x20300:
            require(length >= 64, 'CodeDirectory 64-bit limit')
            limit = struct.unpack_from('>Q', directory, 56)[0] or limit
        require(hashtype == 2 and hashsize == 32 and pageshift == 12 and flags & 2,
                'owner ad-hoc SHA256 / 4K CodeDirectory')
        require(limit <= sigoff and codeslots == (limit + 4095) // 4096 and
                special * hashsize <= hashoff and hashoff + codeslots * hashsize <= length,
                'CodeDirectory code and special-slot bounds')
        for page in range(codeslots):
            actual = hashlib.sha256(data[page * 4096:min((page + 1) * 4096, limit)]).digest()
            require(actual == directory[hashoff + page * 32:hashoff + (page + 1) * 32], 'signed page ' + str(page))
        for number, content in (special_files or {}).items():
            require(number <= special and hashlib.sha256(content).digest() ==
                    directory[hashoff - number * 32:hashoff - (number - 1) * 32], 'signed special slot ' + str(number))
        require(44 <= identoff < length, 'CodeDirectory identifier')
        identifier = directory[identoff:].split(b'\0', 1)[0].decode()
        digest = sha(directory)[:40]
        require(digest == expected['signature']['cdhash'], 'reported CodeDirectory identity')
        require(identifier == expected['signature']['identifier'], 'CodeDirectory identifier differs')
        directories.append({'slot': slot, 'cdhash': digest, 'pages_verified': codeslots,
                            'page_bytes': 4096, 'identifier': identifier})
    require(len(directories) == 1, 'one qualified SHA256 CodeDirectory')
    return {'path': str(path), 'sha256': sha(data), 'bytes': len(data), 'kind': kind,
            'uuid': image_uuid, 'deployment': list(deployment), 'code_directories': directories,
            'dependencies': dependencies}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--result', type=Path, required=True)
    p.add_argument('--run', type=int, required=True)
    p.add_argument('--head', required=True)
    p.add_argument('--cache-index', type=Path, required=True)
    p.add_argument('--out', type=Path, required=True)
    a = p.parse_args()
    info = json.loads((a.result / 'run-info.json').read_text())
    require(info['run']['GITHUB_REPOSITORY'] == 'ht94911/UniXNU-cas' and
            info['run']['GITHUB_SHA'] == a.head and int(info['run']['GITHUB_RUN_ID']) == a.run and
            info['run']['GITHUB_RUN_ATTEMPT'] == '1', 'fixed CI identity')
    require(info['outcomes']['plugin'] == info['outcomes']['turnip_ios27'] == 'success' and not info['problems'],
            'target build/collector qualifications')
    require(info['abi']['sha256'] == 'd1c8a27d6e61787073c2c56a779ff4d5c43d86f2d23ac0c0fba0368af8dcdeae',
            'actual user-client ABI differs from A840 core')
    bundle = a.result / 'adreno-metal-plugin/NativeAdrenoMetal.bundle'
    metadata = plistlib.loads((bundle / 'Info.plist').read_bytes())
    require(metadata['MinimumOSVersion'] == '27.0' and metadata['NSPrincipalClass'] == 'NativeAdrenoMetalDevice',
            'iPhone27 Metal plugin discovery metadata')
    sealed_resources = (bundle / '_CodeSignature/CodeResources').read_bytes()
    files = []
    for name in ('NativeAdrenoMetal', 'libvulkan_freedreno.dylib'):
        expected = info['checks'][name]
        require(expected['ok'] and not expected['turnip_replay_compiled_in'], 'no A740 replay in target plugin')
        special = {1: (bundle / 'Info.plist').read_bytes(), 3: sealed_resources} if name == 'NativeAdrenoMetal' else None
        files.append(signature(bundle / name, expected, special))
    resources = plistlib.loads(sealed_resources)
    resource_checks = []
    for name, rule in resources['files2'].items():
        path = Path(name)
        require(not path.is_absolute() and '..' not in path.parts, 'resource path escape')
        target = bundle / path
        require(target.is_file() and not target.is_symlink(), 'declared resource is absent or indirect')
        if isinstance(rule, dict) and 'cdhash' in rule:
            require(name == 'libvulkan_freedreno.dylib' and rule['cdhash'].hex() ==
                    info['checks'][name]['signature']['cdhash'], 'nested Turnip code identity')
        elif isinstance(rule, dict) and 'hash2' in rule:
            require(hashlib.sha256(target.read_bytes()).digest() == rule['hash2'], 'bundle resource hash: ' + name)
        elif isinstance(rule, bytes):
            require(hashlib.sha1(target.read_bytes()).digest() == rule, 'legacy resource hash: ' + name)
        else:
            raise ValueError('unreviewed resource seal: ' + name)
        resource_checks.append(name)
    cache = json.loads(a.cache_index.read_text())
    dependencies = sorted({d['path'] for f in files for d in f['dependencies'] if not d['weak']})
    require(all(name in cache for name in dependencies), 'strong dependency absent from actual iPhone cache: ' +
            ', '.join(name for name in dependencies if name not in cache))
    build = json.loads((bundle / 'gpu-build.json').read_text())
    require(build['target'] == 'ios27', 'GPU source build metadata')
    report = {'target_binary_integrity_passed': True, 'run': a.run, 'head': a.head, 'files': files,
              'sealed_resources_verified': resource_checks, 'strong_dylib_paths_in_actual_iPhone_cache': dependencies,
              'cache_index_sha256': sha(a.cache_index.read_bytes()), 'gpu_build': build,
              'host_sdk': info['host']['iphoneos_sdk'], 'host_outcome_separate': info['outcomes']['frontend_host'],
              'private_Metal_API_complete': False, 'GPU_execution': False, 'hardware_verified': False,
              'probe_daemon_staged': False}
    a.out.parent.mkdir(parents=True, exist_ok=True)
    with a.out.open('x') as output:
        output.write(json.dumps(report, indent=2) + '\n')
    print('PASS: fixed arm64e/iOS27 binaries, every 4K signed page, bundle resources and actual iPhone dylib paths')


if __name__ == '__main__':
    main()
