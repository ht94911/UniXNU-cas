#!/usr/bin/env python3
"""Assemble the GPU-derived AppSync addon from sealed tools and the local 24A446 OS."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib


def sha(data):
    return hashlib.sha256(data).hexdigest()


def code_signature(data):
    """Return the ad-hoc SHA-256 CodeDirectory and its position in a thin image."""
    if struct.unpack_from('<II', data) != (0xfeedfacf, 0x0100000c):
        raise ValueError('expected a thin ARM64 Mach-O')
    commands, command_size = struct.unpack_from('<II', data, 16)
    cursor = 32
    signatures = []
    for _ in range(commands):
        cmd, size = struct.unpack_from('<II', data, cursor)
        if size < 8 or cursor + size > 32 + command_size:
            raise ValueError('invalid load command')
        if cmd == 0x1d:
            if size != 16:
                raise ValueError('invalid LC_CODE_SIGNATURE')
            signatures.append(struct.unpack_from('<II', data, cursor + 8))
        cursor += size
    if cursor != 32 + command_size or len(signatures) != 1:
        raise ValueError('expected one code signature')
    offset, capacity = signatures[0]
    magic, size, count = struct.unpack_from('>III', data, offset)
    if magic != 0xfade0cc0 or size > capacity or offset + capacity > len(data) or 12 + 8 * count > size:
        raise ValueError('invalid signature container')

    blobs = {}
    for i in range(count):
        slot, relative = struct.unpack_from('>II', data, offset + 12 + 8 * i)
        position = offset + relative
        kind, length = struct.unpack_from('>II', data, position)
        if relative < 12 + 8 * count or relative + length > size or length < 8 or slot in blobs:
            raise ValueError('invalid code signature slot')
        blobs[slot] = (position, data[position:position + length])
    pos, cd = blobs[0]
    magic, _, _, flags, digest_off, name_off, special, pages, limit = struct.unpack_from('>9I', cd)
    if (magic != 0xfade0c02 or not flags & 2 or cd[36:40] != bytes((32, 2, 0, 12)) or
        limit != offset or pages != (limit + 4095) // 4096 or
        not 44 <= name_off < digest_off - 32 * special or digest_off + pages * 32 > len(cd) or
        any(slot in range(0x1000, 0x1006) for slot in blobs)):
        raise ValueError('expected one ad-hoc SHA-256 CodeDirectory with 4 KiB pages')
    if 0x10000 in blobs and blobs[0x10000][1] != struct.pack('>II', 0xfade0b01, 8):
        raise ValueError('refusing to change a nonempty CMS signature')

    for slot in (2, 5, 7):
        if slot in blobs:
            start = digest_off - slot * 32
            if slot > special or hashlib.sha256(blobs[slot][1]).digest() != cd[start:start + 32]:
                raise ValueError('invalid embedded code signature slot ' + str(slot))
    return dict(position=pos, directory=cd, digest_off=digest_off, special=special, pages=pages, limit=limit,
                identifier=cd[name_off:].split(b'\0', 1)[0].decode(), cdhash=sha(cd)[:40])


def check_pages(data, signature):
    limit = signature['limit']
    cd = signature['directory']
    start = signature['digest_off']
    for i, off in enumerate(range(0, limit, 4096)):
        digest = hashlib.sha256(data[off:min(off + 4096, limit)]).digest()
        if digest != cd[start + i * 32:start + (i + 1) * 32]:
            raise ValueError(f'code-page hash mismatch on page {i}')


def patch_donor(path, target, dependency, pin, add_dylib):
    data = path.read_bytes()
    patched = bytearray(add_dylib(data, dependency, pin))
    info = code_signature(data)
    check_pages(data, info)
    changed = []
    for i, off in enumerate(range(0, info['limit'], 4096)):
        end = min(off + 4096, info['limit'])
        if data[off:end] != patched[off:end]:
            at = info['position'] + info['digest_off'] + i * 32
            patched[at:at + 32] = hashlib.sha256(patched[off:end]).digest()
            changed.append(i)
    if len(changed) != 1 or len(data) != len(patched):
        raise ValueError('expected the dependency edit on a single code page')
    after = code_signature(patched)
    check_pages(patched, after)
    target.write_bytes(patched)
    target.chmod(0o755)
    return dict(original_sha256=pin, original_cdhash=info['cdhash'], sha256=sha(patched),
                identifier=after['identifier'], cdhash=after['cdhash'], pages=after['pages'],
                rewritten_pages=changed)


def addon_files(path):
    data = path.read_bytes()
    magic, count, _, size = struct.unpack_from('<8sIIQ', data)
    if magic != b'NGPUADD2' or size != len(data):
        raise ValueError('invalid addon header')
    files = {}
    at = 24
    for _ in range(count):
        length, mode, size, packed = struct.unpack_from('<IIQQ', data, at)
        at += 24
        if not 2 <= length <= 160 or data[at + length - 1] != 0:
            raise ValueError('invalid addon name')
        name = data[at:at + length - 1].decode()
        at += (length + 7) & ~7
        content = zlib.decompress(data[at:at + packed])
        if len(content) != size or name in files:
            raise ValueError('invalid or duplicate addon member: ' + name)
        files[name] = (mode, content)
        at += (packed + 7) & ~7
    if at != len(data):
        raise ValueError('invalid addon end')
    return files


def trust_modules(path):
    data = path.read_bytes()
    count, = struct.unpack_from('<I', data)
    offsets = (*struct.unpack_from(f'<{count}I', data, 4), len(data))
    if offsets[0] != 4 * (count + 1) or offsets != tuple(sorted(set(offsets))):
        raise ValueError('invalid trust bundle offsets')
    return [data[left:right] for left, right in zip(offsets, offsets[1:])]


def preserve_donor_launch_metadata(trust, baseline, files):
    # XNU trust-cache v2 stores hash type, flags, launch-constraint category,
    # and a reserved byte after each 20-byte CodeDirectory hash.
    source = {}
    modules = trust_modules(baseline)
    for module in modules:
        version, _, count = struct.unpack_from('<I16sI', module)
        if version != 2 or len(module) != 24 + count * 24:
            raise ValueError('expected the iPhone 24A446 trust-cache v2 layout')
        for at in range(24, len(module), 24):
            cdhash, metadata = module[at:at + 20], module[at + 20:at + 24]
            if source.setdefault(cdhash, metadata) != metadata:
                raise ValueError('conflicting source trust-cache metadata')

    for info in files.values():
        original = info.get('original_cdhash')
        metadata = source.get(bytes.fromhex(original)) if original else bytes((2, 0, 0, 0))
        if metadata is None or metadata[0] != 2 or metadata[3] != 0:
            raise ValueError('missing or invalid donor trust metadata: ' + info['identifier'])
        info['trust_metadata'] = metadata.hex()

    entries = sorted(bytes.fromhex(info['cdhash'] + info['trust_metadata']) for info in files.values())
    if len({entry[:20] for entry in entries}) != len(entries):
        raise ValueError('duplicate signed runtime CDHash')
    generated = trust_modules(trust)
    if generated[:-1] != modules or len(generated[-1]) != 24 + 24 * len(entries):
        raise ValueError('trust append failed to preserve the base modules')
    tail = generated[-1]
    if [tail[i:i + 20] for i in range(24, len(tail), 24)] != [e[:20] for e in entries]:
        raise ValueError('trust append produced unexpected runtime CDHashes')
    # The existing builder preserves all original module bytes and lays out
    # the append module. Only the reviewed metadata of its new entries differs.
    result = trust.read_bytes()[:-len(tail)] + tail[:24] + b''.join(entries)
    trust.write_bytes(result)
    final = trust_modules(trust)
    if final[:-1] != modules or final[-1][24:] != b''.join(entries):
        raise ValueError('AppSync trust cache failed metadata verification')
    return len(modules)


def run(args):
    sys.path.insert(0, str(args.source.resolve()))
    from build import DYLIB, HELPER, PINS, SPRINGBOARD, SPRINGBOARD_COPY, add_dylib

    if args.output.exists():
        raise FileExistsError(args.output)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    runtime = json.loads((args.runtime / 'report.json').read_text())
    if (runtime['target'], runtime['build']) != ('ios27', '24A446'):
        raise ValueError('wrong AppSync runtime target')
    actual_runtime = {p.relative_to(args.runtime).as_posix(): sha(p.read_bytes())
                      for p in args.runtime.rglob('*') if p.is_file() and p != args.runtime / 'report.json'}
    if runtime['files'] != actual_runtime:
        raise ValueError('AppSync runtime manifest mismatch')

    baseline = addon_files(args.addon)
    if any(name.startswith('appsync/') for name in baseline):
        raise ValueError('expected a base addon without AppSync')
    payload_parts = ('lib', 'libexec', 'helper', 'coreservices')
    with tempfile.TemporaryDirectory(prefix='.appsync-pack-', dir=args.output.parent) as tmp:
        work = Path(tmp)
        for part in ('lib', 'libexec'):
            shutil.copytree(args.runtime / part, work / part)
        installer_build = None
        if args.installer_runtime:
            installer = 'appsync/unixnu-appinst'
            artifact = json.loads((args.installer_runtime / 'manifest.json').read_text())
            binary = (args.installer_runtime / installer).read_bytes()
            entry = next(item for item in artifact['files'] if item['path'] == installer)
            if len(binary) != entry['bytes'] or sha(binary) != entry['sha256']:
                raise ValueError('installer differs from the sealed build')
            if code_signature(binary)['identifier'] != 'org.unixnu.appinst':
                raise ValueError('unexpected standalone installer identity')
            (work / 'libexec/unixnu-appinst').write_bytes(binary)
            installer_build = artifact['run']
        for source, dest in ((HELPER, 'helper'), (SPRINGBOARD, SPRINGBOARD_COPY)):
            shutil.copytree(args.os_root / source, work / dest, symlinks=True)
            (work / dest / 'UniXNUAppSync.runtime').write_text('24A446\n')
        probe = None
        replaced_base_paths = {}
        new_daemons = {}
        executable_paths = ['lib/UniXNUAppSync.dylib', 'lib/libunixnu-ldid.dylib', 'libexec/unixnu-appinst']
        if args.probe_runtime:
            probe = json.loads((args.probe_runtime / 'probe.json').read_text())
            runner = 'libexec/unixnu-appsync-probe'
            inputs = {'xpc/launchd.plist', 'xpc/launchd.plist.sig', runner,
                      *('probe/' + name for name in probe['fixtures'])}
            if probe.get('wifi'):
                inputs.add('probe/wifi-install.plist')
            daemon = probe.get('daemon')
            if daemon:
                expected_daemon = 'daemons/' + probe['job']['Label'] + '.plist'
                if daemon != expected_daemon or daemon in baseline:
                    raise ValueError('unexpected launchd job path')
                inputs.add(daemon)
            persistent_install = bool(probe.get('wifi', {}).get('persistent'))
            if (bool(probe['volatile_data']) == persistent_install or set(probe['members']) != inputs):
                raise ValueError('unexpected staging or Data profile for the AppSync task')
            if inputs != {path.relative_to(args.probe_runtime).as_posix()
                          for path in args.probe_runtime.rglob('*')
                          if path.is_file() and path.name != 'probe.json'}:
                raise ValueError('probe runtime has unexpected members')
            for name in sorted(inputs):
                source = args.probe_runtime / name
                if sha(source.read_bytes()) != probe['members'][name]:
                    raise ValueError(f'probe member changed: {name}')
                target = work / name
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(source, target)
            payload_parts += ('probe',)
            if probe.get('cache_route') == 'bluetooth':
                if sha(baseline['xpc/launchd.plist'][1]) != probe['source_cache_sha256']:
                    raise ValueError('probe must extend the selected Bluetooth cache')
                replaced_base_paths = {name: (0o644, (work / name).read_bytes())
                                       for name in ('xpc/launchd.plist', 'xpc/launchd.plist.sig')}
                if probe.get('bluetooth_entry'):
                    if probe['job']['ProgramArguments'] != ['/usr/sbin/BlueTool', '-R']:
                        raise ValueError('expected the existing root BlueTool launch path')
                    replaced_base_paths['bluetooth-bin/BlueTool'] = (0o755, (work / runner).read_bytes())
                if daemon:
                    new_daemons[daemon] = (0o644, (work / daemon).read_bytes())
            else:
                payload_parts += ('xpc',)
            executable_paths.append(runner)
        files = {dest: patch_donor(args.os_root / name, work / dest, DYLIB, pin, add_dylib)
                 for name, (dest, pin) in PINS.items()}
        for name in executable_paths:
            path = work / name
            data = path.read_bytes()
            info = code_signature(data)
            check_pages(data, info)
            path.chmod(0o755)
            files[name] = dict(sha256=sha(data), cdhash=info['cdhash'], identifier=info['identifier'],
                               pages=info['pages'])
        copied = [p for part in payload_parts for p in (work / part).rglob('*')]
        if any(p.is_symlink() for p in copied):
            raise ValueError('addon format cannot preserve a symlink in the selected runtime')
        addon = work / 'appsync.gpuaddon'
        paths = [value for part in payload_parts for value in ('appsync/' + part, str(work / part))]
        if replaced_base_paths:
            paths.extend(('xpc', str(work / 'xpc')))
            if 'bluetooth-bin/BlueTool' in replaced_base_paths:
                target = work / 'bluetooth-bin/BlueTool'
                target.parent.mkdir()
                shutil.copy2(work / runner, target)
                paths.extend(('bluetooth-bin', str(target.parent)))
        if new_daemons:
            paths.extend(('daemons', str(work / 'daemons')))
        subprocess.run([sys.executable, args.framework / 'scripts/addon-add-dir.py',
                        args.addon, addon, *paths], check=True)
        merged = addon_files(addon)
        expected = {'appsync/' + p.relative_to(work).as_posix(): p.read_bytes() for p in copied if p.is_file()}
        if ({k: v for k, v in merged.items() if not k.startswith('appsync/')} !=
                {**baseline, **replaced_base_paths, **new_daemons} or
            {k: v[1] for k, v in merged.items() if k.startswith('appsync/')} != expected or
            any(merged['appsync/' + p][0] != 0o755 for p in files)):
            raise ValueError('addon preservation or executable mode check failed')
        trust = work / 'appsync.trustcache'
        trusted = dict(files)
        if probe:
            trusted['xpc/launchd.plist'] = dict(cdhash=probe['cache_cdhash'], identifier='launchd service cache')
        hashes = sorted({f['cdhash'] for f in trusted.values()})
        subprocess.run([sys.executable, args.framework / 'scripts/trust-append-module.py',
                        args.trust, trust, *hashes], check=True)
        original_trust_modules = preserve_donor_launch_metadata(trust, args.trust, trusted)
        report = dict(scope='all-user-bundles', files=files, added_paths=sorted(expected),
                      addon_sha256=sha(addon.read_bytes()), trust_sha256=sha(trust.read_bytes()),
                      original_addon_entries=len(baseline), original_trust_modules=original_trust_modules,
                      replaced_base_paths=sorted(replaced_base_paths),
                      hardware_verified=False)
        if probe:
            report['probe'] = probe
        if installer_build:
            report['installer_build'] = installer_build
        staged = work / 'complete'
        staged.mkdir()
        addon.rename(staged / addon.name)
        trust.rename(staged / trust.name)
        (staged / 'appsync-service.json').write_text(json.dumps(report, indent=2) + '\n')
        staged.rename(args.output)
    print(json.dumps(report, indent=2))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ('source', 'framework', 'os-root', 'runtime', 'addon', 'trust', 'output'):
        parser.add_argument('--' + option, required=True, type=Path)
    parser.add_argument('--probe-runtime', type=Path)
    parser.add_argument('--installer-runtime', type=Path)
    run(parser.parse_args())
