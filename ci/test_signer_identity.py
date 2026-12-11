#!/usr/bin/env python3
"""Exercise the actual signer ABI and independently verify Mach-O signature hashes."""
import argparse
import ctypes
import hashlib
import json
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import sys


def run(*args):
    result = subprocess.run(list(map(str, args)), capture_output=True, text=True)
    if result.returncode:
        print(result.stdout, result.stderr, file=sys.stderr, flush=True)
        result.check_returncode()
    return result


def fixture(path, subtype=2):
    path.parent.mkdir(parents=True, exist_ok=True)
    if sys.platform == 'darwin':
        source = path.parent / (path.name + '.c')
        source.write_text('int main(void) { return 0; }\n')
        sdk = run('xcrun', '--sdk', 'iphoneos', '--show-sdk-path').stdout.strip()
        arch = 'arm64e' if subtype == 2 else 'arm64'
        run('xcrun', 'clang', '-target', arch + '-apple-ios17.0', '-isysroot', sdk, source, '-o', path)
        source.unlink()
        return
    # The Linux test does not execute this image; it signs a minimal ARM64 Mach-O.
    vm = 0x100000000
    text = struct.pack('<II16sQQQQiiII', 0x19, 152, b'__TEXT', vm, 8192, 0, 8192, 7, 5, 1, 0)
    text += struct.pack('<16s16sQQIIIIIIII', b'__text', b'__TEXT', vm + 1024, 4,
                        1024, 2, 0, 0, 0x80000400, 0, 0, 0)
    link = struct.pack('<II16sQQQQiiII', 0x19, 72, b'__LINKEDIT', vm + 8192, 4096,
                       8192, 0, 7, 1, 0, 0)
    main = struct.pack('<IIQQ', 0x80000028, 24, 1024, 0)
    version = struct.pack('<6I', 0x32, 24, 2, 17 << 16, 27 << 16, 0)
    commands = text + link + main + version
    blob = bytearray(8192)
    blob[:32] = struct.pack('<8I', 0xfeedfacf, 0x100000c, subtype, 2, 4, len(commands), 0x200085, 0)
    blob[32:32 + len(commands)] = commands
    struct.pack_into('<I', blob, 1024, 0xd65f03c0)
    path.write_bytes(blob)
    path.chmod(0o755)


def inspect(path, native_verify=True):
    blob = path.read_bytes()
    if struct.unpack_from('>I', blob)[0] == 0xcafebabe:
        count = struct.unpack_from('>I', blob, 4)[0]
        slices = [struct.unpack_from('>IIIII', blob, 8 + i * 20)[2:4] for i in range(count)]
    else:
        slices = [(0, len(blob))]
    results = []
    for base, size in slices:
        assert struct.unpack_from('<I', blob, base)[0] == 0xfeedfacf
        count = struct.unpack_from('<I', blob, base + 16)[0]
        offset = base + 32
        signature = None
        for _ in range(count):
            cmd, length = struct.unpack_from('<II', blob, offset)
            if cmd == 0x1d:
                at, length_sig = struct.unpack_from('<II', blob, offset + 8)
                signature = blob[base + at:base + at + length_sig]
            offset += length
        assert signature and struct.unpack_from('>I', signature)[0] == 0xfade0cc0
        slots = {}
        for i in range(struct.unpack_from('>I', signature, 8)[0]):
            kind, at = struct.unpack_from('>II', signature, 12 + i * 8)
            length = struct.unpack_from('>I', signature, at + 4)[0]
            slots[kind] = signature[at:at + length]
        entitlements = plistlib.loads(slots[5][8:]) if 5 in slots else {}
        cds = []
        for kind, cd in slots.items():
            if kind != 0 and not 0x1000 <= kind <= 0x1005:
                continue
            assert struct.unpack_from('>I', cd)[0] == 0xfade0c02
            version, flags, hash_at, ident_at, special, count, limit = struct.unpack_from('>7I', cd, 8)
            hash_size, hash_type, _, page_shift = struct.unpack_from('4B', cd, 36)
            team_at = struct.unpack_from('>I', cd, 48)[0] if version >= 0x20200 else 0
            identifier = cd[ident_at:].split(b'\0', 1)[0].decode()
            team = cd[team_at:].split(b'\0', 1)[0].decode() if team_at else ''
            algorithm = {1: hashlib.sha1, 2: hashlib.sha256}[hash_type]
            page_size = 1 << page_shift
            assert count == (limit + page_size - 1) // page_size
            assert hash_size == algorithm().digest_size
            assert flags & 2, 'Ad-hoc classification must remain explicit'
            for i in range(count):
                data = blob[base + i * page_size:base + min(limit, (i + 1) * page_size)]
                assert algorithm(data).digest() == cd[hash_at + i * hash_size:hash_at + (i + 1) * hash_size], (path, 'code page', i)
            for special_slot in (2, 5, 7):
                if special_slot in slots and special_slot <= special:
                    digest = cd[hash_at - special_slot * hash_size:hash_at - (special_slot - 1) * hash_size]
                    assert algorithm(slots[special_slot]).digest() == digest, (path, 'special slot', special_slot)
            cds.append(dict(identifier=identifier, team=team, flags=flags, code_pages=count))
        assert cds
        results.append(dict(code_directories=cds, entitlements=entitlements))
    if sys.platform == 'darwin' and native_verify:
        run('codesign', '--verify', '--strict', path)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--library', type=Path, required=True)
    parser.add_argument('--tool', type=Path, required=True)
    parser.add_argument('--work', type=Path, required=True)
    args = parser.parse_args()
    work = args.work.resolve()
    work.mkdir(parents=True, exist_ok=False)
    library = ctypes.CDLL(str(args.library.resolve()))
    sign = library.unixnu_ldid_sign_bundle
    sign.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]
    sign.restype = ctypes.c_int
    report = []

    def prepare(name, identifier, team='', entitlements=None, subtype=2):
        target = work / name
        fixture(target, subtype)
        entitlements = entitlements or {}
        ent = target.parent / (target.name + '.ent.plist')
        ent.write_bytes(plistlib.dumps(entitlements))
        run(args.tool, '-Hsha256', '-I' + identifier, *(('-t' + team,) if team else ()), '-S' + str(ent), target)
        ent.unlink()
        # During fixture construction an enclosing .app is not resource-sealed
        # yet. Verify hashes now, then native codesign after the actual signer
        # has sealed the complete bundle in expect() below.
        inspect(target, native_verify=False)
        return target

    def sign_ok(target):
        message = ctypes.create_string_buffer(512)
        assert sign(str(target).encode(), message, len(message)) == 0, message.value.decode()

    def expect(target, identifier, team, entitlements):
        value = inspect(target)
        for item in value:
            assert item['entitlements'] == entitlements, (target, item['entitlements'], entitlements)
            for cd in item['code_directories']:
                assert (cd['identifier'], cd['team']) == (identifier, team), (target, cd)
        return value

    ent = {'application-identifier': 'TEAMONE001.org.unixnu.identity',
           'com.apple.developer.team-identifier': 'TEAMONE001', 'aps-environment': 'production'}
    original = prepare('Original', 'org.unixnu.identity', 'TEAMONE001', ent)
    temporary = work / 'Original.fpdec.123.1.tmp'
    original.rename(temporary)
    sign_ok(temporary)
    expect(temporary, 'org.unixnu.identity', 'TEAMONE001', ent)
    report.append('temporary filename preserves original identifier, TeamID, APNs entitlements and all signature hashes')

    missing = prepare('NoTeam', 'org.unixnu.identity', entitlements=ent)
    assert all(not c['team'] for v in inspect(missing) for c in v['code_directories'])
    sign_ok(missing)
    expect(missing, 'org.unixnu.identity', 'TEAMONE001', ent)
    report.append('missing CodeDirectory TeamID is recovered from the preserved developer-team entitlement')

    legacy = prepare('Legacy', 'discover.fpdec.940.1.tmp', entitlements=ent)
    sign_ok(legacy)
    expect(legacy, 'org.unixnu.identity', 'TEAMONE001', ent)
    report.append('observed legacy fpdec temporary identifier is repaired from the original application entitlement')

    only_app = {'application-identifier': 'TEAMTWO002.org.unixnu.second', 'aps-environment': 'production'}
    second = prepare('Second', 'org.unixnu.second', entitlements=only_app)
    sign_ok(second)
    expect(second, 'org.unixnu.second', 'TEAMTWO002', only_app)
    report.append('application-identifier TeamID fallback preserves the original entitlement set')

    plain = prepare('Library', 'org.unixnu.library')
    sign_ok(plain)
    expect(plain, 'org.unixnu.library', '', {})
    report.append('a following library call inherits no other application TeamID or APNs entitlement')

    message = ctypes.create_string_buffer(512)
    assert sign(str(work / 'Missing.app').encode(), message, len(message)) != 0
    sign_ok(second)
    expect(second, 'org.unixnu.second', 'TEAMTWO002', only_app)
    report.append('a failed signing request returns to the caller and later requests retain their own identity')

    arm64 = prepare('arm64', 'org.unixnu.identity', 'TEAMONE001', ent, subtype=0)
    arm64e = prepare('arm64e', 'org.unixnu.identity', 'TEAMONE001', ent)
    universal = work / 'Universal.fpdec.124.2.tmp'
    if sys.platform == 'darwin':
        run('xcrun', 'lipo', '-create', arm64, arm64e, '-output', universal)
    else:
        a, b = arm64.read_bytes(), arm64e.read_bytes()
        off_a = 0x4000
        off_b = (off_a + len(a) + 0x3fff) & ~0x3fff
        fat = bytearray(off_b + len(b))
        struct.pack_into('>II', fat, 0, 0xcafebabe, 2)
        struct.pack_into('>IIIII', fat, 8, 0x100000c, 0, off_a, len(a), 14)
        struct.pack_into('>IIIII', fat, 28, 0x100000c, 2, off_b, len(b), 14)
        fat[off_a:off_a + len(a)] = a
        fat[off_b:] = b
        universal.write_bytes(fat)
    sign_ok(universal)
    assert len(expect(universal, 'org.unixnu.identity', 'TEAMONE001', ent)) == 2
    report.append('both ARM64 and ARM64e slices preserve identity with valid independent page hashes')

    bundle = work / 'Nested.app'
    locations = [('', 'Main', 'org.unixnu.main', 'TEAMONE001'),
                 ('PlugIns/Widget.appex', 'Widget', 'org.unixnu.widget', 'TEAMTWO002'),
                 ('Extensions/Capture.appex', 'Capture', 'org.unixnu.capture', 'TEAMTHR003')]
    for relative, executable, identifier, team in locations:
        folder = bundle / relative
        folder.mkdir(parents=True, exist_ok=True)
        (folder / 'Info.plist').write_bytes(plistlib.dumps(dict(CFBundleExecutable=executable,
            CFBundleIdentifier=identifier, CFBundleVersion='1', CFBundleShortVersionString='1.0',
            CFBundlePackageType='APPL' if not relative else 'XPC!')))
        values = {'application-identifier': team + '.' + identifier,
                  'com.apple.developer.team-identifier': team, 'aps-environment': 'production'}
        prepare(str((folder / executable).relative_to(work)), identifier, team, values)
    sign_ok(bundle)
    for relative, executable, identifier, team in locations:
        expect(bundle / relative / executable, identifier, team,
            {'application-identifier': team + '.' + identifier,
             'com.apple.developer.team-identifier': team, 'aps-environment': 'production'})
        if sys.platform == 'darwin':
            run('codesign', '--verify', '--strict', bundle / relative)
    report.append('nested app, PlugIns and ExtensionKit bundles retain distinct TeamIDs and resource seals')

    unsigned = work / 'Unsigned.app'
    unsigned.mkdir()
    (unsigned / 'Info.plist').write_bytes(plistlib.dumps(dict(CFBundleExecutable='Main',
        CFBundleIdentifier='org.unixnu.unsigned', CFBundleVersion='1', CFBundlePackageType='APPL')))
    fixture(unsigned / 'Main')
    sign_ok(unsigned)
    assert inspect(unsigned / 'Main')[0]['entitlements']['application-identifier'] == 'UNIXNULOC0.org.unixnu.unsigned'
    report.append('unsigned local-app installation still receives its existing stable local application identifier')

    result = dict(passed=len(report), cases=report, platform=sys.platform,
                  native_codesign_verified=sys.platform == 'darwin', library_sha256=hashlib.sha256(args.library.read_bytes()).hexdigest())
    (work / 'result.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps(result, indent=2), flush=True)


if __name__ == '__main__':
    main()
