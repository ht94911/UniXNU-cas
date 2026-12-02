#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Owner-signed VerifiedRoot policies for the cas userdata root, built on Linux.

Port of UniXNU scripts/build-owner-os-policy.py (macOS: hdiutil/diskutil and verified-root.dylib):

  * keys: the owner RSA-3072 pair stays outside every repository and build tree, in
    $NEZHA_VERIFIED_ROOT_KEYS (default /home/hua/nezha-work/private/verified-root-keys); it is created once;
  * host verifier: kits/VerifiedRoot's C parser and OpenSSL provider are built as build/verified-root-host/
    verified-root.so (instead of verified-root.dylib) by a Linux copy of kits/VerifiedRoot/tests/check.py,
    which also runs that kit's own signature/mutation self-test (with separate throwaway test keys);
  * OS policy: the raw OS disk is read directly from the OS window of userdata-root.img (offset 0x100000,
    6077580800 bytes = the TotalSize upstream expects; $NEZHA_USERDATA_IMAGE, default <out>/userdata/), i.e. the
    exact bytes written to the phone. kits/VerifiedRoot/tools/manifest.py signs it for volume
    04769D26-2CA0-4825-B443-E2E5F88300F2, then every block is verified again through the C library;
  * SystemOS policy: the same for the raw Cryptex1,SystemOS member (044-76034-038.dmg, volume
    8846FE78-2910-4297-AF97-D59BB6F8FC16), which is also the SystemOS window of userdata-root.img;
  * finally the unchanged upstream scripts/build-verified-root-probe.py --component os --include-systemos
    builds build/verified-root-os-xnu-bundle/libVerifiedRootProbe.a (CONFIG_XNU_VERIFIED_ROOT_ARCHIVE), the
    policy bundle that the UFS and verified VirtIO block transports select per window capacity.

The image digests are the pins upstream build-verified-root-probe.py checks. A policy that is already
verified for the same key and image is kept (signing is deterministic).
"""
import ctypes
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import uuid

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
import nezha_inputs  # noqa: E402

KIT = ROOT / 'kits/VerifiedRoot'
HOST = ROOT / 'build/verified-root-host'
KEYS = Path(os.environ.get('NEZHA_VERIFIED_ROOT_KEYS', '/home/hua/nezha-work/private/verified-root-keys'))
USERDATA = Path(os.environ.get('NEZHA_USERDATA_IMAGE') or ROOT.parent / 'userdata/userdata-root.img')
# The host library links the distribution's OpenSSL; the kernel step puts the Darwin cross "cc" first in PATH.
HOST_CC = os.environ.get('NEZHA_HOST_CC', '/usr/bin/cc')
VOLUMES = {
    'os': dict(uuid='04769D26-2CA0-4825-B443-E2E5F88300F2', name=b'DawnUpdate21H461.J120J121J207J208OS',
               bytes=6077580800, blocks=1483785, sha256='e5634d04a8ac35f024845f583394e0a35deb26a04cb0c00286a8674e25a9a4f2',
               source_format='raw GPT disk: OS window of userdata-root.img (expanded from UDIF 044-76040-038.dmg)',
               compressed_sha256='3f99b859c9728379110b66657c7b15285bcb1925ad8b5726542e2cdcf8b1028d'),
    'systemos': dict(uuid='8846FE78-2910-4297-AF97-D59BB6F8FC16', name=b'DawnUpdate21H461.J120J121J207J208SystemCryptex',
                     bytes=3303014400, blocks=806400, sha256=nezha_inputs.SYSTEMOS_SHA256,
                     source_format='raw APFS container: Cryptex1,SystemOS member 044-76034-038.dmg',
                     compressed_sha256=None),
}


def sha(path):
    return nezha_inputs.sha256(path)


class Window:
    """Exactly `size` bytes of `path` from `offset`; reads past the end return b'' as manifest.make expects."""

    def __init__(self, path, offset, size):
        self.stream = open(path, 'rb', buffering=1 << 20)
        self.stream.seek(offset)
        self.left = size

    def read(self, count=-1):
        if count < 0 or count > self.left:
            count = self.left
        data = self.stream.read(count)
        self.left -= len(data)
        return data

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.stream.close()


def owner_keys():
    KEYS.mkdir(mode=0o700, parents=True, exist_ok=True)
    os.chmod(KEYS, 0o700)
    private, public = KEYS / 'owner.pem', KEYS / 'owner-public.pem'
    if not private.exists():
        descriptor = os.open(private, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
        os.close(descriptor)
        subprocess.run(['openssl', 'genpkey', '-algorithm', 'RSA', '-pkeyopt', 'rsa_keygen_bits:3072', '-out', private],
                       check=True, capture_output=True)
    os.chmod(private, 0o600)
    if not public.exists():
        subprocess.run(['openssl', 'pkey', '-in', private, '-pubout', '-out', public], check=True, capture_output=True)
    return private, public


def host_library():
    """Linux build of the kit's host verifier, through the kit's own self-test script (generated copy)."""
    HOST.mkdir(parents=True, exist_ok=True)
    library = HOST / 'verified-root.so'
    inputs = [KIT / 'src/verified_root.c', KIT / 'tests/openssl_provider.c', KIT / 'include/verified_root.h',
              KIT / 'tests/check.py', KIT / 'tools/manifest.py', Path(__file__)]
    identity = {str(p.relative_to(ROOT)) if p.is_relative_to(ROOT) else str(p): sha(p) for p in inputs}
    stamp = HOST / 'checks.json'
    if library.is_file() and stamp.is_file() and json.loads(stamp.read_text()).get('inputs') == identity:
        return library
    text = (KIT / 'tests/check.py').read_text()
    replacements = [
        ("ROOT = Path(__file__).resolve().parents[1]", f"ROOT = Path({str(KIT.resolve())!r})"),
        ("keys = out / 'keys'", "keys = out / 'test-keys'"),
        ("library = out / 'verified-root.dylib'", "library = out / 'verified-root.so'"),
        ("['xcrun', 'clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-dynamiclib',",
         f"[{HOST_CC!r}, '-std=c11', '-Wall', '-Wextra', '-Werror', '-shared', '-fPIC',"),
    ]
    for old, new in replacements:
        if text.count(old) != 1:
            raise SystemExit(f'kits/VerifiedRoot/tests/check.py changed: {old!r}')
        text = text.replace(old, new)
    script = HOST / 'check-linux.py'
    script.write_text(text)
    # Host tools only: the kernel step's PATH starts with the Darwin cross tools (cc, as, ld); xcrun keeps
    # finding them through XNU_TOOLCHAIN_BIN for the kit's arm64 compile check.
    env = dict(os.environ, PATH='/usr/local/bin:/usr/bin:/bin')
    subprocess.run([sys.executable, script, '--output', HOST, '--openssl-prefix', '/usr'], check=True, env=env)
    report = json.loads(stamp.read_text())
    report.update(inputs=identity, host='Linux shared object (cc -shared, system OpenSSL)', generated_check=str(script))
    stamp.write_text(json.dumps(report, indent=2) + '\n')
    return library


def volume_uuid(path, offset, name):
    """The APFS volume superblocks (APSB) of the container in this window: their UUIDs for the given volume name."""
    with open(path, 'rb') as stream:
        stream.seek(offset + 512)
        if stream.read(8) == b'EFI PART':
            stream.seek(offset + 512)
            header = stream.read(92)
            entries, count, size = struct.unpack_from('<QII', header, 72)
            stream.seek(offset + entries * 512)
            table = stream.read(count * size)
            starts = [struct.unpack_from('<Q', table, i * size + 32)[0] for i in range(count) if table[i * size:i * size + 16] != bytes(16)]
            offset += starts[0] * 512
        stream.seek(offset)
        if stream.read(36)[32:36] != b'NXSB':
            raise SystemExit(f'{path}: no APFS container at {offset:#x}')
        stream.seek(offset)
        found = set()
        for _ in range((256 << 20) // 4096):
            block = stream.read(4096)
            if len(block) < 4096:
                break
            if block[32:36] == b'APSB' and block[704:960].split(b'\0', 1)[0] == name:
                found.add(str(uuid.UUID(bytes=block[240:256])).upper())
    return found


class View(ctypes.Structure):
    _fields_ = [('hashes', ctypes.c_void_p), ('image_bytes', ctypes.c_uint64), ('block_count', ctypes.c_uint64),
                ('generation', ctypes.c_uint64), ('volume_uuid', ctypes.c_uint8 * 16), ('image_sha256', ctypes.c_uint8 * 32)]


def policy(component, path, offset, private, public, library):
    spec = VOLUMES[component]
    out = ROOT / ('build/verified-root-' + component)
    expected = uuid.UUID(spec['uuid'])
    anchor_sha = hashlib.sha256(load_manifest().public_anchor(public)).hexdigest()
    report_path = out / 'verification.json'
    if report_path.is_file():
        report = json.loads(report_path.read_text())
        if (report.get('image_sha256') == spec['sha256'] and report.get('blocks_verified') == spec['blocks'] and
                report.get('trusted_key_sha256') == anchor_sha and report.get('volume_uuid') == spec['uuid'] and
                (out / 'trusted-key.bin').is_file() and sha(out / 'trusted-key.bin') == anchor_sha and
                (out / 'manifest.bin').is_file() and (out / 'original-samples.bin').is_file()):
            print(f'{component}: owner policy already verified for this key ({out})')
            return report
    found = volume_uuid(path, offset, spec['name'])
    if found != {spec['uuid']}:
        raise SystemExit(f'{path}@{offset:#x}: volume {spec["name"].decode()} has UUIDs {sorted(found)}, expected {spec["uuid"]}')
    with Window(path, offset, spec['bytes']) as stream:
        record = load_manifest().make(stream, spec['bytes'], private, public, expected, 1, out)
    if record['image_sha256'] != spec['sha256'] or record['block_count'] != spec['blocks']:
        raise SystemExit(f'{component}: signed image {record["image_sha256"]} is not the pinned original {spec["sha256"]}')
    native = ctypes.CDLL(str(library))
    native.vr_host_open.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_uint64, ctypes.POINTER(View)]
    native.vr_host_block.argtypes = [ctypes.POINTER(View), ctypes.c_uint64, ctypes.c_void_p, ctypes.c_size_t]
    encoded = ctypes.create_string_buffer((out / 'manifest.bin').read_bytes())
    key = ctypes.create_string_buffer((out / 'trusted-key.bin').read_bytes())
    view = View()
    if native.vr_host_open(encoded, len(encoded) - 1, key, 1, ctypes.byref(view)) or bytes(view.volume_uuid) != expected.bytes:
        raise SystemExit('Real C signature/volume authentication failed')
    complete = hashlib.sha256()
    indices = [0, 1, view.block_count // 2, view.block_count - 1]
    samples, lengths = [], []
    with Window(path, offset, spec['bytes']) as stream:
        for index in range(view.block_count):
            block = stream.read(min(4096, view.image_bytes - index * 4096))
            if native.vr_host_block(ctypes.byref(view), index, block, len(block)) != 0:
                raise SystemExit(f'Actual C block verification failed at {index}')
            complete.update(block)
            if index in indices:
                samples.append(block.ljust(4096, b'\0'))
                lengths.append(len(block))
        if stream.read(1):
            raise SystemExit('Image exceeded its authenticated exact bounds')
    if complete.digest() != bytes(view.image_sha256) or complete.hexdigest() != record['image_sha256']:
        raise SystemExit('Actual complete original digest differs')
    (out / 'original-samples.bin').write_bytes(b''.join(samples))
    report = dict(image_bytes=view.image_bytes, blocks_verified=view.block_count, image_sha256=complete.hexdigest(),
                  volume_uuid=spec['uuid'], generation=view.generation, source=str(path), source_offset=offset,
                  source_compressed_sha256=spec['compressed_sha256'], source_format=spec['source_format'],
                  host_media_writable=False, trusted_key_sha256=record['trusted_key_sha256'],
                  actual_sample_indices=indices, actual_sample_lengths=lengths,
                  real_c_signature_and_block_verification=True, host_verifier=str(library),
                  owner_private_key_in_tree=False, original_image_modified=False, host_only=True,
                  boot_root_authenticated=False, qemu_tested=False, hardware_tested=False)
    report_path.write_text(json.dumps(report, indent=2) + '\n')
    print(f'PASS: {component} signature and every {view.block_count} block verified by real C/RSA')
    return report


_manifest = None


def load_manifest():
    global _manifest
    if _manifest is None:
        spec = importlib.util.spec_from_file_location('verified_manifest', KIT / 'tools/manifest.py')
        _manifest = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(_manifest)
    return _manifest


def main():
    private, public = owner_keys()
    library = host_library()
    if not USERDATA.is_file():
        raise SystemExit(f'{USERDATA} missing: run "unixnu build userdata" or set NEZHA_USERDATA_IMAGE')
    layout = json.loads(USERDATA.with_suffix('.json').read_text())
    window = {w['name']: w for w in layout['windows']}['OS']
    if (window['offset'], window['size'], window['sha256']) != (0x100000, VOLUMES['os']['bytes'], VOLUMES['os']['sha256']):
        raise SystemExit(f'{USERDATA}: the OS window is not the pinned original disk')
    policy('os', USERDATA, window['offset'], private, public, library)
    policy('systemos', nezha_inputs.systemos(), 0, private, public, library)
    # The probe replays bsd_init.o's compile record with its warning flags (-Weverything) plus -Werror. Upstream clang 24
    # has three -Weverything groups Apple's clang lacks (unsafe buffer usage, missing include directories: the record
    # names .../EXPORT_HDRS/libsa, shadowed headers). As the framework does for its own two (CCC_OVERRIDE_OPTIONS of the
    # kernel step), they are turned off through the clang driver for this one compile.
    env = dict(os.environ)
    env['CCC_OVERRIDE_OPTIONS'] = (env.get('CCC_OVERRIDE_OPTIONS', '#') +
                                   ' +-Wno-unsafe-buffer-usage +-Wno-missing-include-dirs +-Wno-shadow-header')
    subprocess.run([sys.executable, ROOT / 'scripts/build-verified-root-probe.py', '--component', 'os', '--include-systemos'],
                   check=True, env=env)
    inputs = json.loads((ROOT / 'build/verified-root-os-xnu-bundle/inputs.json').read_text())
    if inputs['signed_volume_uuid'] != VOLUMES['os']['uuid'] or [r['image_bytes'] for r in inputs['policy_records']] != \
            [VOLUMES['os']['bytes'], VOLUMES['systemos']['bytes']]:
        raise SystemExit('Unexpected owner policy bundle')
    print('owner policy bundle:', ROOT / 'build/verified-root-os-xnu-bundle/libVerifiedRootProbe.a')


if __name__ == '__main__':
    main()
